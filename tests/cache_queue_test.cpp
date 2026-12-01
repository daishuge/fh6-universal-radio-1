// Host-side tests for the queue reorder arithmetic and the YouTube audio
// cache (never shipped; built with -DFH6_BUILD_TESTS=ON).
//
// usage: cache_queue_test <fake_ytdlp.exe> <media file> <work_dir>
//   (without arguments only the pure tests run)

#include "fh6/log.hpp"
#include "fh6/lyrics_page_opener.hpp"
#include "fh6/sources/queue_ops.hpp"
#include "fh6/sources/youtube_audio_cache.hpp"
#include "fh6/subprocess.hpp"
#include "fh6/worker/worker_client.hpp"

#include <nlohmann/json.hpp>

#include <winsock2.h>
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
namespace qo = fh6::sources::queue_ops;
using fh6::sources::YouTubeAudioCache;

namespace {

int g_fail = 0, g_checks = 0;
void check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) {
        ++g_fail;
        std::printf("  [FAIL] %s\n", what.c_str());
    }
}

bool wait_for(const std::function<bool()>& pred, std::chrono::milliseconds limit) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(50ms);
    }
    return pred();
}

void test_queue_ops() {
    std::printf("queue_ops\n");
    for (std::size_t n = 1; n <= 7; ++n) {
        for (std::size_t from = 0; from < n; ++from) {
            for (std::size_t to = 0; to < n; ++to) {
                std::vector<int> v(n);
                for (std::size_t i = 0; i < n; ++i) v[i] = static_cast<int>(i);
                check(qo::move_entry(v, from, to), "move_entry in range");
                for (std::size_t i = 0; i < n; ++i) {
                    const auto j = qo::moved_index(i, from, to);
                    check(j < n && v[j] == static_cast<int>(i),
                          "moved_index n=" + std::to_string(n) + " from=" + std::to_string(from) +
                              " to=" + std::to_string(to) + " i=" + std::to_string(i));
                }
            }
            // play next: the picked entry lands right after the (moved) cursor.
            for (std::size_t cursor = 0; cursor < n; ++cursor) {
                std::vector<int> v(n);
                for (std::size_t i = 0; i < n; ++i) v[i] = static_cast<int>(i);
                const auto to = qo::play_next_target(from, cursor, n);
                qo::move_entry(v, from, to);
                const auto c = qo::moved_index(cursor, from, to);
                check(v[c] == static_cast<int>(cursor), "play_next keeps the current entry");
                if (from != cursor)
                    check(c + 1 < n && v[c + 1] == static_cast<int>(from),
                          "play_next n=" + std::to_string(n) + " idx=" + std::to_string(from) +
                              " cursor=" + std::to_string(cursor));
            }
        }
    }
    std::vector<int> v{0, 1, 2};
    check(!qo::move_entry(v, 3, 0) && !qo::move_entry(v, 0, 3), "out of range rejected");
    check((v == std::vector<int>{0, 1, 2}), "rejected move leaves the queue alone");
}

void test_lru_plan() {
    std::printf("plan_cache_eviction\n");
    using fh6::sources::CacheLruItem;
    std::vector<CacheLruItem> items{
        {"played_old", 100, 1000, 10}, {"played_new", 100, 5000, 20}, {"never_a", 100, 0, 30},
        {"never_b", 100, 0, 5},        {"pinned", 100, 0, 1},
    };
    auto out = fh6::sources::plan_cache_eviction(items, 500, {});
    check(out.empty(), "at limit: nothing evicted");
    out = fh6::sources::plan_cache_eviction(items, 300, {"pinned"});
    check((out == std::vector<std::string>{"never_b", "never_a"}),
          "never-played first (oldest download first), pinned skipped");
    out = fh6::sources::plan_cache_eviction(items, 200, {"pinned"});
    check((out == std::vector<std::string>{"never_b", "never_a", "played_old"}),
          "then least recently played");
    out = fh6::sources::plan_cache_eviction(items, 0, {"pinned", "played_new"});
    check(out.size() == 3, "pinned entries survive even over the limit");
    check(fh6::sources::is_cacheable_video_id("dQw4w9WgXcQ") &&
              !fh6::sources::is_cacheable_video_id("..\\x") &&
              !fh6::sources::is_cacheable_video_id(""),
          "video id filter");
}

void test_cache(const std::filesystem::path& fake, const std::filesystem::path& media,
                const std::filesystem::path& work) {
    std::printf("YouTubeAudioCache round trip\n");
    const auto dir = work / "cache";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir / ".partial");
    { std::ofstream{dir / ".partial" / "stale.webm.part"} << "x"; }
    { std::ofstream{dir / "orphanVideo.webm"} << "x"; }
    const auto media_size = std::filesystem::file_size(media);

    YouTubeAudioCache::Settings s;
    s.dir            = dir;
    s.limit_bytes    = 1ull << 30;
    s.yt_dlp         = fake;
    s.background_gap = 300ms;
    {
        YouTubeAudioCache cache{s, nullptr};
        check(wait_for([&] { return !std::filesystem::exists(dir / "orphanVideo.webm"); }, 3s),
              "startup scan removes orphan audio");
        check(!std::filesystem::exists(dir / ".partial" / "stale.webm.part"),
              "startup scan clears .partial");

        const auto t0 = std::chrono::steady_clock::now();
        cache.set_foreground({"fakeVideo01"});
        check(wait_for([&] { return cache.lookup("fakeVideo01").has_value(); }, 10s),
              "foreground download installs fakeVideo01");
        std::printf("  foreground download+install: %lld ms\n",
                    (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count());
        fh6::sources::CachedTrackMeta m;
        auto file = cache.lookup("fakeVideo01", &m);
        check(file && std::filesystem::file_size(*file) == media_size, "audio size matches");
        check(m.title == "Fake Track One (resolved)" && m.artist == "Fake Uploader" &&
                  m.duration_ms == 120000 && m.ext == "webm",
              "sidecar metadata: " + m.title + " / " + m.artist);
        check(std::filesystem::exists(dir / "fakeVideo01.json"), "sidecar written");
        check(std::filesystem::is_empty(dir / ".partial"), ".partial empty after install");

        // Background: the rest of the queue, one at a time after the gap;
        // the failing id is skipped and does not stall the crawl.
        cache.set_queue({"fakeVideo01", "fakeFail", "fakeVideo02"}, 0);
        check(wait_for([&] { return cache.lookup("fakeVideo02").has_value(); }, 15s),
              "background crawl caches fakeVideo02");
        check(wait_for([&] { return !cache.stats().bg_running; }, 5s),
              "crawl stops when only failures remain");
        const auto st = cache.stats();
        check(st.files == 2 && st.bg_done == 2 && st.bg_total == 3 &&
                  st.bytes == 2 * media_size,
              "stats: files=" + std::to_string(st.files) + " done=" + std::to_string(st.bg_done) +
                  "/" + std::to_string(st.bg_total));
        check(!cache.lookup("fakeFail"), "failed id not cached");

        // LRU: fakeVideo02 is played later than fakeVideo01.
        std::this_thread::sleep_for(20ms);
        cache.mark_played("fakeVideo02");
        check(wait_for(
                  [&] {
                      std::ifstream is{dir / "fakeVideo02.json"};
                      auto j = nlohmann::json::parse(is, nullptr, false);
                      return j.is_object() && j.value("last_played_ms", 0ll) > 0;
                  },
                  5s),
              "mark_played persisted to the sidecar");
    }

    // Restart with room for one file: the scan keeps the most recently played.
    s.limit_bytes = media_size + media_size / 2;
    {
        YouTubeAudioCache cache{s, nullptr};
        check(wait_for([&] { return cache.stats().files == 1; }, 5s), "restart scan evicts to limit");
        check(cache.lookup("fakeVideo02") && !cache.lookup("fakeVideo01"),
              "LRU kept the most recently played track");
        check(!std::filesystem::exists(dir / "fakeVideo01.webm") &&
                  !std::filesystem::exists(dir / "fakeVideo01.json"),
              "evicted files deleted");
    }

    // Shutdown while a download is in flight must not hang, and the killed
    // child must not finish the file afterwards.
    {
        SetEnvironmentVariableA("FAKE_YTDLP_SLOW", "1");
        auto t0 = std::chrono::steady_clock::now();
        {
            YouTubeAudioCache cache{s, nullptr};
            cache.set_foreground({"fakeVideo03"});
            check(wait_for([&] { return cache.stats().downloading == "fakeVideo03"; }, 3s),
                  "slow download running");
            std::this_thread::sleep_for(200ms);
            t0 = std::chrono::steady_clock::now();
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        std::printf("  destructor with a download in flight: %lld ms\n", (long long)ms);
        check(ms < 2000, "destructor returns promptly (" + std::to_string(ms) + " ms)");
        SetEnvironmentVariableA("FAKE_YTDLP_SLOW", nullptr);
        std::this_thread::sleep_for(1500ms);
        bool leftovers = false;
        for (const auto& de : std::filesystem::recursive_directory_iterator{dir})
            if (de.path().filename().string().starts_with("fakeVideo03")) leftovers = true;
        check(!leftovers, "cancelled download left no files");
    }
}

void test_page_opener_helpers() {
    std::printf("LyricsPageOpener helpers\n");
    using fh6::LyricsPageOpener;
    check(LyricsPageOpener::port_from_url("http://localhost:3022/", 1) == 3022, "port from url");
    check(LyricsPageOpener::port_from_url("http://127.0.0.1:8080", 1) == 8080, "port, no path");
    check(LyricsPageOpener::port_from_url("http://localhost/", 3022) == 3022, "no port -> fallback");
    check(LyricsPageOpener::port_from_url("http://[::1]:3022/x?y", 1) == 3022, "ipv6 literal");
    check(LyricsPageOpener::port_from_url("http://[::1]/", 7) == 7, "ipv6 without port");
    check(LyricsPageOpener::port_from_url("http://h:99999/", 7) == 7, "bad port -> fallback");

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = 0;
    bind(l, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    listen(l, 4);
    int len = sizeof(a);
    getsockname(l, reinterpret_cast<sockaddr*>(&a), &len);
    const auto port = ntohs(a.sin_port);
    check(LyricsPageOpener::tcp_port_open(port, 500), "probe sees a listening port");
    closesocket(l);
    const auto t0 = std::chrono::steady_clock::now();
    check(!LyricsPageOpener::tcp_port_open(port, 500), "probe sees a closed port");
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    check(ms <= 700, "closed-port probe bounded (" + std::to_string(ms) + " ms)");
    WSACleanup();
}

// Optional live check (network): CQT_REAL_YTDLP=<yt-dlp.exe> CQT_REAL_ID=<public video id>
// [CQT_FFMPEG=<ffmpeg.exe>] [CQT_WORKER=<fh6-radio-worker.exe>] downloads one real
// track through the same code path the game uses (worker mode when given).
void test_real(const std::filesystem::path& work) {
    char yt[MAX_PATH] = {}, id[64] = {}, ff[MAX_PATH] = {}, wk[MAX_PATH] = {};
    if (!GetEnvironmentVariableA("CQT_REAL_YTDLP", yt, MAX_PATH) ||
        !GetEnvironmentVariableA("CQT_REAL_ID", id, sizeof(id)))
        return;
    GetEnvironmentVariableA("CQT_FFMPEG", ff, MAX_PATH);
    GetEnvironmentVariableA("CQT_WORKER", wk, MAX_PATH);
    std::printf("real yt-dlp download (%s)\n", wk[0] ? "worker" : "direct");
    fh6::worker::WorkerClient worker;
    const bool use_worker = wk[0] && worker.start(wk);
    check(!wk[0] || use_worker, "worker started");

    YouTubeAudioCache::Settings s;
    s.dir         = work / "real-cache";
    s.limit_bytes = 1ull << 30;
    s.background  = false;
    s.yt_dlp      = yt;
    s.ffmpeg      = ff;
    std::error_code ec;
    std::filesystem::remove_all(s.dir, ec);
    YouTubeAudioCache cache{s, use_worker ? &worker : nullptr};
    const auto t0 = std::chrono::steady_clock::now();
    cache.set_foreground({id});
    const bool ok = wait_for([&] { return cache.lookup(id).has_value(); }, 120s);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    check(ok, std::string{"real download of "} + id);
    fh6::sources::CachedTrackMeta m;
    if (auto f = cache.lookup(id, &m))
        std::printf("  %lld ms: %s (%llu KB) title=\"%s\" artist=\"%s\" duration=%llu ms\n",
                    (long long)ms, f->filename().string().c_str(),
                    (unsigned long long)(std::filesystem::file_size(*f) >> 10), m.title.c_str(),
                    m.artist.c_str(), (unsigned long long)m.duration_ms);
    check(std::filesystem::is_empty(s.dir / ".partial"), "real: .partial empty");

    // The cached restart / seek chain exactly as YouTubeMusicSource builds it
    // (worker pipeline when available): time to the first PCM bytes.
    if (auto f = cache.lookup(id); f && use_worker && ff[0]) {
        for (const wchar_t* ss : {L"", L"-ss 120.000 "}) {
            long long first_ms[5] = {};
            for (auto& out : first_ms) {
                const std::wstring cmd = fh6::subprocess::quote(fh6::subprocess::widen(ff)) +
                                         L" -loglevel error -nostdin " + ss + L"-i " +
                                         fh6::subprocess::quote(f->wstring()) +
                                         L" -vn -f s16le -af loudnorm=I=-14:TP=-2:LRA=11 "
                                         L"-acodec pcm_s16le -ar 48000 -ac 2 pipe:1";
                const auto t = std::chrono::steady_clock::now();
                auto r       = worker.spawn_pipeline({cmd});
                out          = -1;
                if (!r.ok) continue;
                char buf[4096];
                DWORD got = 0;
                if (ReadFile(r.pcm_pipe, buf, sizeof(buf), &got, nullptr) && got > 0)
                    out = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t)
                              .count();
                CloseHandle(r.pcm_pipe);
                if (r.meta_pipe) CloseHandle(r.meta_pipe);
                worker.kill_pipeline(r.pipeline_id);
            }
            std::printf("  worker ffmpeg %sloudnorm -> first PCM: %lld %lld %lld %lld %lld ms\n",
                        *ss ? "-ss 120 " : "", first_ms[0], first_ms[1], first_ms[2], first_ms[3],
                        first_ms[4]);
            check(first_ms[2] >= 0 && first_ms[2] < 500, "cached chain first PCM < 500 ms");
        }
    }
    if (use_worker) worker.stop();
}

} // namespace

int main(int argc, char** argv) {
    test_queue_ops();
    test_lru_plan();
    test_page_opener_helpers();
    if (argc >= 4) {
        const std::filesystem::path work = argv[3];
        std::filesystem::create_directories(work);
        fh6::log::init(work / "cache_queue_test.log");
        SetEnvironmentVariableA("FAKE_YTDLP_MEDIA", argv[2]);
        test_cache(argv[1], argv[2], work);
        test_real(work);
    }
    std::printf("%d checks, %d failures\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}

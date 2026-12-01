// Offline end-to-end check of GET /api/lyrics-bridge and POST .../seek
// (never shipped; built with -DFH6_BUILD_TESTS=ON).
//
// Runs the real YouTubeMusicSource (fake_ytdlp.exe in place of yt-dlp, real
// ffmpeg with loudnorm), the real AudioSourceManager ring, the real
// DSPBridge::read_callback driven at 48 kHz real-time pace by a thread that
// plays the role of FMOD's mixer, and the real HttpServer on a test port.
//
// The test media carries 1 kHz tone bursts at known track times. When the
// simulated mixer sees a burst start, the position the bridge reports right
// after that block is compared with the burst's true track time -- i.e. the
// clock is checked against the audio the "game" actually consumed.
//
// usage: lyrics_bridge_e2e <fake_ytdlp.exe> <ffmpeg.exe> <media> <work_dir> <port>

#include "fh6/audio_source_manager.hpp"
#include "fh6/config.hpp"
#include "fh6/config_store.hpp"
#include "fh6/deps.hpp"
#include "fh6/fmod/dsp_bridge.hpp"
#include "fh6/http/http_server.hpp"
#include "fh6/log.hpp"
#include "fh6/sources/vanilla_radio_source.hpp"
#include "fh6/sources/youtube_music_source.hpp"

#include <nlohmann/json.hpp>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;
using namespace std::chrono_literals;
using steady = std::chrono::steady_clock;

namespace {

int g_fail = 0, g_checks = 0;
void check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) ++g_fail;
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what.c_str());
}

uint16_t g_port = 0;

struct Resp {
    int code = 0;
    std::string body;
};

Resp http(const char* method, const std::string& path, const std::string& body = {}) {
    Resp r;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port   = htons(g_port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        closesocket(s);
        return r;
    }
    std::string req = std::string{method} + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" +
                      "Content-Type: application/json\r\nContent-Length: " +
                      std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    send(s, req.data(), static_cast<int>(req.size()), 0);
    std::string raw;
    char buf[4096];
    for (int n; (n = recv(s, buf, sizeof(buf), 0)) > 0;) raw.append(buf, static_cast<size_t>(n));
    closesocket(s);
    if (raw.size() > 12) r.code = std::atoi(raw.c_str() + 9);
    if (auto p = raw.find("\r\n\r\n"); p != std::string::npos) r.body = raw.substr(p + 4);
    return r;
}

json get_bridge() {
    auto r = http("GET", "/api/lyrics-bridge");
    return r.code == 200 ? json::parse(r.body) : json{};
}

// ---- simulated FMOD mixer -------------------------------------------------

struct Onset {
    uint64_t onset_frame; // mixer-consumed frame count where the burst starts
    uint64_t after_frame; // consumed frame count after the block
    uint64_t reported_ms; // bridge position right after the block
};

std::mutex g_onset_mu;
std::vector<Onset> g_onsets;
std::atomic<bool> g_mixing{true};
std::atomic<bool> g_quit{false};

void mixer(fh6::AudioSourceManager& mgr, fh6::sources::YouTubeMusicSource& yt) {
    constexpr uint32_t kBlock = 1024; // FMOD's default DSP block at 48 kHz
    constexpr int kWin        = 240;  // 5 ms detector window (exactly 5 cycles of 1 kHz)
    std::vector<float> out(kBlock * 8);
    std::vector<float> acc; // mono samples not yet analysed
    uint64_t consumed = 0, analysed = 0;
    bool in_burst     = false;
    double cw[kWin], sw[kWin];
    for (int i = 0; i < kWin; ++i) {
        cw[i] = std::cos(2 * 3.14159265358979 * 1000.0 * i / 48000.0);
        sw[i] = std::sin(2 * 3.14159265358979 * 1000.0 * i / 48000.0);
    }

    auto t0           = steady::now();
    uint64_t paced    = 0; // frames pulled since t0
    bool was_mixing   = true;
    while (!g_quit.load()) {
        if (!g_mixing.load()) {
            was_mixing = false;
            std::this_thread::sleep_for(2ms);
            continue;
        }
        if (!was_mixing) { // resume without a catch-up burst
            t0         = steady::now();
            paced      = 0;
            was_mixing = true;
        }
        const double el = std::chrono::duration<double>(steady::now() - t0).count();
        while (paced + kBlock <= static_cast<uint64_t>(el * 48000.0)) {
            int32_t ch = 0;
            fh6::fmod_bridge::DSPBridge::read_callback(nullptr, nullptr, out.data(), kBlock, 2,
                                                       &ch);
            paced += kBlock;
            const auto snap = yt.lyrics_snapshot(mgr.ring());
            for (uint32_t f = 0; f < kBlock; ++f) {
                float m = 0;
                for (int c = 0; c < ch; ++c) m += out[static_cast<size_t>(f) * ch + c];
                acc.push_back(m / static_cast<float>(ch));
            }
            consumed += kBlock;
            while (acc.size() >= static_cast<size_t>(kWin)) {
                double re = 0, im = 0, e = 0;
                for (int i = 0; i < kWin; ++i) {
                    re += acc[i] * cw[i];
                    im += acc[i] * sw[i];
                    e += static_cast<double>(acc[i]) * acc[i];
                }
                const double ratio = e > 1e-9 ? (re * re + im * im) / (kWin / 2.0 * e) : 0.0;
                if (!in_burst && ratio > 0.5) {
                    in_burst = true;
                    std::scoped_lock lk{g_onset_mu};
                    g_onsets.push_back({analysed, consumed, snap.position_ms});
                } else if (in_burst && ratio < 0.2) {
                    in_burst = false;
                }
                acc.erase(acc.begin(), acc.begin() + kWin);
                analysed += kWin;
            }
        }
        std::this_thread::sleep_for(1ms);
    }
}

// Waits for the next burst onset and checks the reported position against
// the burst's true track time.
void expect_burst(std::size_t& seen, double burst_ms, const char* label) {
    const auto deadline = steady::now() + 20s;
    while (steady::now() < deadline) {
        {
            std::scoped_lock lk{g_onset_mu};
            if (g_onsets.size() > seen) {
                const Onset o   = g_onsets[seen];
                seen            = g_onsets.size();
                // The bridge sampled after the block: the true position then is
                // the burst time plus the frames consumed since the onset.
                const double expected = burst_ms + (o.after_frame - o.onset_frame) / 48.0;
                const double err      = static_cast<double>(o.reported_ms) - expected;
                char msg[256];
                std::snprintf(msg, sizeof(msg),
                              "%s: burst heard, bridge says %llu ms, truth %.1f ms (err %+.1f ms, "
                              "|err| <= 15 required)",
                              label, static_cast<unsigned long long>(o.reported_ms), expected, err);
                check(std::fabs(err) <= 15.0, msg);
                return;
            }
        }
        std::this_thread::sleep_for(5ms);
    }
    check(false, std::string{label} + ": no burst heard within 20 s");
}

// Onsets recorded before an action (e.g. a second trigger on the tail of a
// burst in pink noise) must not be matched against the next expected burst.
void drop_stale_onsets(std::size_t& seen) {
    std::scoped_lock lk{g_onset_mu};
    seen = g_onsets.size();
}

// Time from `t0` until the consumer-side position has moved 20 ms past
// `target`, minus those 20 ms: how long the game hears silence after a
// seek / restart. -1 if it never moves within 5 s.
long long audible_after(steady::time_point t0, uint64_t target) {
    const auto deadline = steady::now() + 5s;
    while (steady::now() < deadline) {
        auto j = get_bridge();
        if (j.contains("position_ms") && j["position_ms"].get<uint64_t>() >= target + 20)
            return std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - t0)
                       .count() -
                   20;
        std::this_thread::sleep_for(2ms);
    }
    return -1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 6) {
        std::fprintf(stderr, "usage: %s fake_ytdlp ffmpeg media work_dir port\n", argv[0]);
        return 2;
    }
    const std::filesystem::path fake = argv[1], ffmpeg = argv[2], media = argv[3], work = argv[4];
    g_port = static_cast<uint16_t>(std::atoi(argv[5]));
    std::filesystem::create_directories(work);
    fh6::log::init(work / "e2e.log");
    SetEnvironmentVariableA("FAKE_YTDLP_MEDIA", media.string().c_str());
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    fh6::AudioSourceManager mgr{4u << 20}; // production default ring_buffer_mb = 4

    fh6::YouTubeMusicConfig yc;
    yc.enabled        = true;
    yc.yt_dlp_path    = fake;
    yc.shuffle        = false;
    yc.stations       = {{"e2e", "https://www.youtube.com/playlist?list=PLfakefakefake"}};
    yc.active_station = "e2e";
    // argv[6] == "nocache" exercises the v1 streaming paths (no audio cache).
    const bool no_cache = argc > 6 && std::string{argv[6]} == "nocache";
    yc.cache_dir = no_cache ? std::filesystem::path{} : work / "cache"; // never the real cache
    {
        std::error_code ec;
        std::filesystem::remove_all(yc.cache_dir, ec);
    }
    auto yt_owned    = std::make_unique<fh6::sources::YouTubeMusicSource>(yc, ffmpeg, nullptr);
    auto* yt          = yt_owned.get();
    yt->initialize();
    fh6::PlaybackConfig pc;
    pc.volume_normalization = true; // keep loudnorm in the chain, as users run it
    yt->set_playback_options(pc);
    mgr.register_source(std::move(yt_owned));
    mgr.register_source(std::make_unique<fh6::sources::VanillaRadioSource>());

    fh6::fmod_bridge::FMODFns fns{};
    fh6::fmod_bridge::DSPBridge bridge{mgr, fns};
    bridge.set_station_selected(true);
    fh6::ConfigStore store{work / "config.toml", fh6::Config{}};
    fh6::DependencyManager deps{work / "bin"};
    fh6::http::HttpServer server{mgr, bridge, store, g_port, {}, deps};
    std::this_thread::sleep_for(300ms);

    std::printf("idle endpoint\n");
    {
        auto r = http("GET", "/api/lyrics-bridge");
        check(r.code == 200, "GET /api/lyrics-bridge -> 200 (" + std::to_string(r.code) + ")");
        auto j = json::parse(r.body);
        check(j["v"] == 1 && j["source"] == "" && j["track"].is_null() && j["on_air"] == false,
              "no active source: v=1, source \"\", track null, on_air false: " + r.body);
    }

    std::thread pump{[&] {
        while (!g_quit.load()) {
            mgr.pump_once();
            std::this_thread::sleep_for(20ms);
        }
    }};
    std::thread mix{[&] { mixer(mgr, *yt); }};

    std::printf("start youtube_music\n");
    mgr.switch_to("youtube_music");
    std::size_t seen = 0;
    expect_burst(seen, 5000, "track 1, burst at 5 s");

    std::printf("JSON shape\n");
    {
        auto r = http("GET", "/api/lyrics-bridge");
        std::printf("  body: %s\n", r.body.c_str());
        auto j = json::parse(r.body);
        check(j["v"] == 1, "v == 1");
        check(j["source"] == "youtube_music", "source == youtube_music");
        check(j["on_air"] == true, "on_air == true while the mixer pulls");
        check(j["state"] == "playing", "state == playing");
        check(j["track_seq"].is_number_unsigned() && j["seek_seq"] == 0, "track_seq number, seek_seq 0");
        check(j["track"].is_object() && j["track"]["video_id"] == "fakeVideo01",
              "track.video_id == fakeVideo01");
        check(j["track"]["title"] == "Fake Track One (resolved)" && j["track"]["artist"] == "Fake Uploader",
              "track title/artist from the resolver");
        check(j["track"]["duration_ms"] == 120000, "track.duration_ms == 120000");
        check(j["track"].contains("album") && j["track"].contains("artwork_url"), "album + artwork_url present");
        check(j["position_ms"].is_number_unsigned() && j["sampled_at_ms"].is_number_integer(),
              "position_ms / sampled_at_ms numbers");
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch()).count();
        check(std::llabs(j["sampled_at_ms"].get<long long>() - now_ms) < 2000,
              "sampled_at_ms is system_clock epoch ms");
        check(j["up_next"].is_object() && j["up_next"]["video_id"] == "fakeVideo02" &&
                  j["up_next"]["title"] == "Fake Track Two" && j["up_next"].contains("duration_ms"),
              "up_next = next queue entry");
        check(j["capabilities"]["seek"] == true && j["capabilities"]["previous"] == true,
              "capabilities.seek/previous true");
        check(j["queue_version"].is_number_unsigned(), "queue_version present");
    }

    std::printf("audio cache + queue API (contract v2)%s\n", no_cache ? ": skipped (nocache)" : "");
    if (!no_cache) {
        auto cache_stats = [] {
            auto r = http("GET", "/api/source/youtube_music/cache");
            return r.code == 200 ? json::parse(r.body) : json{};
        };
        // Current (fakeVideo01) first, then the next one; fake downloads are instant.
        const auto t0 = steady::now();
        bool both     = false;
        while (!both && steady::now() - t0 < 15s) {
            both = cache_stats().value("files", 0) >= 2;
            std::this_thread::sleep_for(50ms);
        }
        auto c = cache_stats();
        std::printf("  cache: %s\n", c.dump().c_str());
        check(both, "current + next cached within 15 s");
        check(c["enabled"] == true && c["dir"].is_string() && c["bytes"].is_number_unsigned() &&
                  c["limit_bytes"] == 4096ull << 20 && c["background"]["total"] == 2 &&
                  c["background"]["done"] == 2 && c["background"]["running"].is_boolean(),
              "GET cache shape");

        auto r = http("GET", "/api/source/youtube_music/queue");
        check(r.code == 200, "GET queue -> 200");
        auto q = json::parse(r.body);
        std::printf("  queue: %s\n", q.dump().c_str());
        check(q["cursor"] == 0 && q["version"].is_number_unsigned() && q["tracks"].size() == 2,
              "queue cursor 0, version, 2 tracks");
        const auto& t0j = q["tracks"][0];
        const auto& t1j = q["tracks"][1];
        check(t0j["index"] == 0 && t0j["video_id"] == "fakeVideo01" &&
                  t0j["url"] == "https://www.youtube.com/watch?v=fakeVideo01" &&
                  t0j["title"] == "Fake Track One" && t0j["artist"] == "Fake Artist" &&
                  t0j["duration_ms"] == 120000 &&
                  t0j["thumbnail_url"] == "https://i.ytimg.com/vi/fakeVideo01/mqdefault.jpg" &&
                  t0j["cached"] == true,
              "track 0 from the flat listing (artist without \" - Topic\"), cached");
        check(t1j["video_id"] == "fakeVideo02" && t1j["artist"] == "Fake Uploader" &&
                  t1j["duration_ms"] == 120000 && t1j["cached"] == true,
              "track 1: artist/duration filled from resolver or sidecar");
        const auto v0 = q["version"].get<uint64_t>();
        check(get_bridge()["queue_version"] == v0, "lyrics-bridge queue_version == queue version");

        const auto seq0 = get_bridge()["track_seq"];
        r = http("POST", "/api/source/youtube_music/queue/move", R"({"from": 1, "to": 0})");
        auto m = json::parse(r.body);
        check(r.code == 200 && m["ok"] == true && m["cursor"] == 1 && m["version"] == v0 + 1,
              "move 1 -> 0: cursor follows the current track (" + r.body + ")");
        auto b = get_bridge();
        check(b["track"]["video_id"] == "fakeVideo01" && b["track_seq"] == seq0 &&
                  b["queue_version"] == v0 + 1,
              "current track and track_seq unchanged by a reorder");
        q = json::parse(http("GET", "/api/source/youtube_music/queue").body);
        check(q["tracks"][0]["video_id"] == "fakeVideo02" && q["tracks"][1]["video_id"] == "fakeVideo01" &&
                  q["tracks"][0]["index"] == 0,
              "queue order after the move");
        r = http("POST", "/api/source/youtube_music/queue/move", R"({"from": 0, "to": 1})");
        check(r.code == 200 && json::parse(r.body)["cursor"] == 0, "move back: cursor 0");
        r = http("POST", "/api/source/youtube_music/queue/move", R"({"from": 0, "to": 2})");
        check(r.code == 400, "move out of range -> 400 " + r.body);
        r = http("POST", "/api/source/youtube_music/queue/move", R"({"from": -1, "to": 0})");
        check(r.code == 400, "negative index -> 400 " + r.body);
        r = http("POST", "/api/source/youtube_music/queue/play_next", R"({"index": 7})");
        check(r.code == 400, "play_next out of range -> 400 " + r.body);
        const auto v2 = json::parse(http("GET", "/api/source/youtube_music/queue").body)["version"];
        r = http("POST", "/api/source/youtube_music/queue/play_next", R"({"index": 1})");
        m = json::parse(r.body);
        check(r.code == 200 && m["cursor"] == 0 && m["version"] == v2,
              "play_next of the entry already next: no change (" + r.body + ")");
    }

    std::printf("clock rate vs wall clock\n");
    {
        auto a = get_bridge();
        std::this_thread::sleep_for(3s);
        auto b              = get_bridge();
        const double dpos   = b["position_ms"].get<double>() - a["position_ms"].get<double>();
        const double dwall  = b["sampled_at_ms"].get<double>() - a["sampled_at_ms"].get<double>();
        char msg[160];
        std::snprintf(msg, sizeof(msg), "position advanced %.0f ms over %.0f ms wall (diff %.0f, <= 60)",
                      dpos, dwall, dpos - dwall);
        check(std::fabs(dpos - dwall) <= 60.0, msg);
    }

    std::printf("game stops pulling (menu)\n");
    {
        g_mixing = false;
        std::this_thread::sleep_for(700ms);
        auto a = get_bridge();
        std::this_thread::sleep_for(1000ms);
        auto b = get_bridge();
        check(a["position_ms"] == b["position_ms"], "position frozen while not pulled (" +
                                                        a["position_ms"].dump() + " / " +
                                                        b["position_ms"].dump() + ")");
        check(b["on_air"] == false, "on_air false after >500 ms without pulls");
        check(b["state"] == "playing", "source state still playing");
        g_mixing = true;
        std::this_thread::sleep_for(300ms);
        auto c = get_bridge();
        check(c["on_air"] == true, "on_air true again after pulls resume");
    }

    drop_stale_onsets(seen);
    std::printf("seek forward to 93 s (burst at 95 s)\n");
    {
        auto before      = get_bridge();
        const auto tpost = steady::now();
        auto r = http("POST", "/api/source/youtube_music/seek", R"({"position_ms": 93000})");
        const auto treply = steady::now();
        const auto post_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(treply - tpost).count();
        check(r.code == 200, "POST seek -> 200: " + r.body);
        // Guards the socket-inheritance fix: the reply must not wait for the
        // spawned yt-dlp to exit.
        check(post_ms < 1500, "POST seek returned in " + std::to_string(post_ms) + " ms (< 1500)");
        auto j = json::parse(r.body);
        check(j["ok"] == true && j["seek_seq"] == 1 && j["position_ms"] == 93000,
              "seek reply ok, seek_seq 1, position 93000");
        auto after           = get_bridge();
        const auto since_ms  = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  steady::now() - treply).count();
        const auto after_pos = after["position_ms"].get<uint64_t>();
        check(after["seek_seq"] == 1 && after["track_seq"] == before["track_seq"],
              "seek bumps seek_seq, not track_seq");
        check(after_pos >= 93000 && after_pos <= 93000 + static_cast<uint64_t>(since_ms) + 30,
              "position right after the reply = 93000 + at most the real time since (" +
                  after["position_ms"].dump() + ", " + std::to_string(since_ms) + " ms later)");
        check(after["state"] == "playing", "state stays playing");
        check(after["track"]["title"] == "Fake Track One (resolved)", "metadata kept across seek");
        const auto audible = audible_after(tpost, 93000);
        std::printf("  cached seek: audio flowing again %lld ms after the POST\n", audible);
        if (!no_cache)
            check(audible >= 0 && audible < 500,
                  "cached seek audible within 500 ms (" + std::to_string(audible) + " ms)");
        expect_burst(seen, 95000, "after seek (input-side -ss on the cached file), burst at 95 s");
    }

    drop_stale_onsets(seen);
    std::printf("seek backwards to 18 s (burst at 20 s)\n");
    {
        auto r = http("POST", "/api/source/youtube_music/seek", R"({"position_ms": 18000.7})");
        check(r.code == 200, "POST seek (fractional ms) -> 200: " + r.body);
        expect_burst(seen, 20000, "after seek back, burst at 20 s");
        check(get_bridge()["seek_seq"] == 2, "seek_seq == 2");
    }

    drop_stale_onsets(seen);
    std::printf("restart current (F8 path) from the cache\n");
    {
        auto before   = get_bridge();
        const auto t0 = steady::now();
        check(yt->restart_current(), "restart_current() accepted");
        mgr.ring().drain(); // what the control loop does after a restart
        const auto call_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - t0).count();
        auto j = get_bridge();
        check(j["track_seq"].get<uint64_t>() == before["track_seq"].get<uint64_t>() + 1 &&
                  j["seek_seq"] == before["seek_seq"],
              "restart bumps track_seq only");
        check(j["track"]["title"] == "Fake Track One (resolved)" && j["track"]["duration_ms"] == 120000,
              "no (loading) phase after restart: " + j["track"]["title"].dump());
        const auto audible = audible_after(t0, 0);
        std::printf("  restart_current() took %lld ms; audio flowing %lld ms after the call\n",
                    call_ms, audible);
        if (!no_cache)
            check(audible >= 0 && audible < 500,
                  "cached restart audible within 500 ms (" + std::to_string(audible) + " ms)");
        expect_burst(seen, 5000, "after restart, burst at 5 s");
    }

    drop_stale_onsets(seen);
    std::printf("next track\n");
    {
        auto before = get_bridge();
        auto r      = http("POST", "/api/source/youtube_music/next");
        check(r.code == 200, "POST next -> 200");
        auto j = get_bridge();
        check(j["track_seq"].get<uint64_t>() == before["track_seq"].get<uint64_t>() + 1,
              "track_seq incremented");
        check(j["track"]["video_id"] == "fakeVideo02", "video_id == fakeVideo02");
        check(j["position_ms"].get<uint64_t>() < 300, "position reset: " + j["position_ms"].dump());
        check(j["up_next"]["video_id"] == "fakeVideo01", "up_next wraps to fakeVideo01");
        expect_burst(seen, 5000, "track 2, burst at 5 s");
    }

    std::printf("seek on a source without seek\n");
    {
        auto r = http("POST", "/api/source/vanilla_radio/seek", R"({"position_ms": 1000})");
        check(r.code == 409 && json::parse(r.body) == json{{"error", "seek unsupported"}},
              "vanilla_radio seek -> 409 " + r.body);
        auto r2 = http("POST", "/api/source/youtube_music/seek", R"({"pos": 1})");
        check(r2.code == 400, "missing position_ms -> 400 " + r2.body);
        auto r3 = http("POST", "/api/source/youtube_music/bogus");
        check(r3.code == 404, "unknown action still 404");
    }

    std::printf("stop\n");
    {
        auto r = http("POST", "/api/source/youtube_music/stop");
        check(r.code == 200, "POST stop -> 200");
        auto j = get_bridge();
        check(j["track"].is_null() && j["state"] == "stopped" && j["up_next"].is_null(),
              "stopped: track null, state stopped, up_next null: " + j.dump());
        auto r2 = http("POST", "/api/source/youtube_music/seek", R"({"position_ms": 1000})");
        check(r2.code == 409, "seek with nothing loaded -> 409 " + r2.body);
    }

    g_quit = true;
    mix.join();
    pump.join();
    mgr.shutdown();
    std::printf("%d checks, %d failures\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}

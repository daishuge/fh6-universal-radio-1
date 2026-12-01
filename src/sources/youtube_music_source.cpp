#include "fh6/sources/youtube_music_source.hpp"
#include "fh6/log.hpp"
#include "fh6/sources/queue_ops.hpp"
#include "fh6/subprocess.hpp"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace fh6::sources {

namespace {

using subprocess::create_kill_on_close_job;
using subprocess::describe_launch_failure;
using subprocess::drain_to_eof;
using subprocess::open_nul;
using subprocess::open_stderr_log;
using subprocess::quote;
using subprocess::spawn_in_job;
using subprocess::stderr_log_path;
using subprocess::widen;

// PCM contract written by ffmpeg: 48000 Hz * 2 ch * 2 bytes.
constexpr std::uint64_t kPcmBytesPerSec = 48000ull * 2ull * 2ull;

bool is_playlist_url(std::string_view url) {
    return url.find("playlist?") != std::string_view::npos ||
           url.find("list=") != std::string_view::npos;
}

std::string watch_url_for_id(std::string_view id) {
    std::string s = "https://www.youtube.com/watch?v=";
    s.append(id);
    return s;
}

// YouTube video id from a watch / youtu.be / shorts / embed / live URL;
// "" when the URL doesn't name a single video.
std::string video_id_from_url(std::string_view url) {
    if (url.find("youtube.com") == std::string_view::npos &&
        url.find("youtu.be/") == std::string_view::npos)
        return {}; // other yt-dlp extractors: no YouTube id to report
    auto take = [](std::string_view rest) {
        std::size_t n = 0;
        while (n < rest.size()) {
            const char c  = rest[n];
            const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                            (c >= '0' && c <= '9') || c == '-' || c == '_';
            if (!ok) break;
            ++n;
        }
        return std::string{rest.substr(0, n)};
    };
    for (std::size_t p = url.find("v="); p != std::string_view::npos; p = url.find("v=", p + 1)) {
        if (p > 0 && (url[p - 1] == '?' || url[p - 1] == '&')) {
            if (auto id = take(url.substr(p + 2)); !id.empty()) return id;
        }
    }
    for (std::string_view marker : {"youtu.be/", "/shorts/", "/embed/", "/live/"}) {
        if (auto p = url.find(marker); p != std::string_view::npos) {
            if (auto id = take(url.substr(p + marker.size())); !id.empty()) return id;
        }
    }
    return {};
}

// "12.345" -- locale-independent seconds for ffmpeg -ss.
std::wstring seconds_arg(std::uint64_t ms) {
    std::wstring frac = std::to_wstring(ms % 1000);
    while (frac.size() < 3) frac.insert(frac.begin(), L'0');
    return std::to_wstring(ms / 1000) + L"." + frac;
}

constexpr std::string_view kLoadingTitle = "(loading)";
constexpr std::string_view kPlaceholderArtist = "YouTube Music";

// "Artist - Topic" is YouTube's auto-generated channel name for an artist.
std::string clean_artist(std::string a) {
    constexpr std::string_view kTopic = " - Topic";
    if (a.size() > kTopic.size() && a.ends_with(kTopic)) a.resize(a.size() - kTopic.size());
    return a;
}

std::uint64_t parse_duration_ms(const std::string& s) {
    if (s.empty() || s == "NA") return 0;
    try {
        const double d = std::stod(s);
        return d > 0 ? static_cast<std::uint64_t>(d * 1000.0) : 0;
    } catch (...) {
        return 0;
    }
}

} // namespace

struct YouTubeMusicSource::Pipe {
    // -- worker mode: worker manages child processes --
    worker::WorkerClient* worker = nullptr;
    uint32_t pipeline_id = 0;

    // -- direct mode: DLL manages child processes (fallback) --
    HANDLE job        = nullptr;
    HANDLE proc_yt    = nullptr;
    HANDLE proc_ff    = nullptr;
    HANDLE proc_title = nullptr;

    // -- shared: data pipe handles (named pipe client or anonymous pipe read end) --
    HANDLE read_pipe  = nullptr;
    HANDLE title_pipe = nullptr;
    std::string title_buf;
    std::uint64_t bytes_written = 0;
    bool ended                  = false;
    // Track offset this pipeline starts at (ffmpeg -ss); 0 unless seeking.
    std::uint64_t start_ms = 0;

    // Identity + metadata travel with the pipeline so prefetch promotion
    // carries the (already-resolved) title without a "(loading)" flash.
    std::size_t for_queue_idx = 0;
    std::string url;         // queue URL this pipeline plays
    bool from_cache = false; // local file from the audio cache
    TrackInfo info{};

    ~Pipe() {
        if (read_pipe) { CloseHandle(read_pipe); read_pipe = nullptr; }
        if (title_pipe) { CloseHandle(title_pipe); title_pipe = nullptr; }
        // Worker mode: ask worker to terminate the child tree.
        if (worker && pipeline_id) worker->kill_pipeline(pipeline_id);
        // Direct mode: terminate each child tree (no-op in worker mode).
        subprocess::reap(proc_yt);
        subprocess::reap(proc_ff);
        subprocess::reap(proc_title);
        if (job) CloseHandle(job);
    }
};

YouTubeMusicSource::YouTubeMusicSource(YouTubeMusicConfig cfg, std::filesystem::path ffmpeg_path,
                                       worker::WorkerClient* worker)
    : cfg_{std::move(cfg)}, ffmpeg_path_{std::move(ffmpeg_path)}, worker_{worker} {
    if (!cfg_.cache_dir.empty()) {
        YouTubeAudioCache::Settings cs;
        cs.dir         = cfg_.cache_dir;
        cs.limit_bytes = static_cast<std::uint64_t>(cfg_.cache_limit_mb) << 20;
        cs.background  = cfg_.background_cache;
        cs.yt_dlp      = cfg_.yt_dlp_path;
        cs.ffmpeg      = ffmpeg_path_;
        cs.cookies     = cfg_.cookies_path;
        cache_         = std::make_unique<YouTubeAudioCache>(std::move(cs), worker_);
    }
}

YouTubeMusicSource::~YouTubeMusicSource() { stop_pipe_locked(); }

const YouTubeStation* YouTubeMusicSource::active_station_locked() const noexcept {
    if (cfg_.stations.empty()) return nullptr;
    for (const auto& s : cfg_.stations)
        if (s.name == cfg_.active_station) return &s;
    return &cfg_.stations.front();
}

void YouTubeMusicSource::set_config(YouTubeMusicConfig cfg) {
    {
        std::scoped_lock lk{mu_};
        const auto* old_st = active_station_locked();
        std::string old_url = old_st ? old_st->url : "";
        
        // preserve resolved path
        if (cfg.yt_dlp_path.empty() && !cfg_.yt_dlp_path.empty()) {
            cfg.yt_dlp_path = cfg_.yt_dlp_path;
        }

        cfg_ = std::move(cfg);
        if (cache_) {
            // cache_dir itself is fixed for the source's lifetime (restart to move it).
            cache_->set_tools(cfg_.yt_dlp_path, ffmpeg_path_, cfg_.cookies_path);
            cache_->set_limit(static_cast<std::uint64_t>(cfg_.cache_limit_mb) << 20,
                              cfg_.background_cache);
        }

        const auto* new_st = active_station_locked();
        std::string new_url = new_st ? new_st->url : "";

        if (old_url != new_url && target_url_.empty()) {
            discard_prefetch_locked();
            stop_pipe_locked();
            queue_.clear();
            queue_idx_ = 0;
            queue_built_for_.clear();
            queue_dirty_ = true;
            publish_locked();
        }
    }
}

void YouTubeMusicSource::set_active_station(std::string name) {
    std::scoped_lock lk{mu_};
    if (cfg_.active_station == name && target_url_.empty()) return;
    cfg_.active_station = std::move(name);
    target_url_.clear(); // clear temporary cast target
    discard_prefetch_locked();
    stop_pipe_locked();
    queue_.clear();
    queue_idx_ = 0;
    queue_built_for_.clear();
    queue_dirty_ = true;
    publish_locked();
}

std::size_t YouTubeMusicSource::station_count() const noexcept {
    std::scoped_lock lk{mu_};
    return cfg_.stations.size();
}

std::string YouTubeMusicSource::active_station_name() const {
    std::scoped_lock lk{mu_};
    const YouTubeStation* st = active_station_locked();
    return st ? st->name : std::string{};
}

bool YouTubeMusicSource::initialize() {
    if (!cfg_.enabled) return false;

    std::scoped_lock lk{mu_};
    if (cfg_.active_station.empty() && !cfg_.stations.empty()) {
        cfg_.active_station = cfg_.stations.front().name;
    }

    auth_ = cfg_.cookies_path.empty() ? AuthState::none_required : AuthState::authenticated;
    return true;
}

void YouTubeMusicSource::shutdown() noexcept {
    std::scoped_lock lk{mu_};
    discard_prefetch_locked();
    stop_pipe_locked();
}

void YouTubeMusicSource::set_target(std::string url) {
    std::scoped_lock lk{mu_};
    target_url_ = std::move(url);
    // Invalidate queue so the next play() re-resolves against the new URL.
    queue_.clear();
    queue_idx_ = 0;
    queue_built_for_.clear();
    discard_prefetch_locked();
    queue_dirty_ = true;
    publish_locked();
}

void YouTubeMusicSource::set_ffmpeg_path(std::filesystem::path p) {
    std::scoped_lock lk{mu_};
    ffmpeg_path_ = std::move(p);
    if (cache_) cache_->set_tools(cfg_.yt_dlp_path, ffmpeg_path_, cfg_.cookies_path);
}

void YouTubeMusicSource::set_yt_dlp_path(std::filesystem::path p) {
    std::scoped_lock lk{mu_};
    cfg_.yt_dlp_path = std::move(p);
    if (cache_) cache_->set_tools(cfg_.yt_dlp_path, ffmpeg_path_, cfg_.cookies_path);
}

void YouTubeMusicSource::set_shuffle(bool shuffle) {
    std::scoped_lock lk{mu_};
    cfg_.shuffle = shuffle;
    // The next-queue-index URL is about to change; any prefetched pipeline
    // would now be playing the wrong track.
    discard_prefetch_locked();

    std::string effective_url = target_url_;
    if (effective_url.empty()) {
        const auto* st = active_station_locked();
        if (st) effective_url = st->url;
    }

    if (!queue_.empty() && queue_built_for_ == effective_url) {
        // Re-shuffle or re-sort the remaining queue (preserve current track)
        if (shuffle) {
            static thread_local std::mt19937 rng{std::random_device{}()};
            auto start = queue_.begin() + static_cast<std::ptrdiff_t>(queue_idx_ + 1);
            if (start < queue_.end()) {
                std::shuffle(start, queue_.end(), rng);
            }
        } else {
            // Re-sort the remaining queue (by URL, which is roughly chronological for playlists)
            auto start = queue_.begin() + static_cast<std::ptrdiff_t>(queue_idx_ + 1);
            if (start < queue_.end()) {
                std::sort(start, queue_.end(), [](const auto& a, const auto& b) { 
                    return a.original_index < b.original_index;
                });
            }
        }
        queue_dirty_ = true;
    }
    publish_locked();
}

YouTubeMusicSource::QueueSnapshot YouTubeMusicSource::queue_snapshot() const {
    std::scoped_lock lk{mu_};
    QueueSnapshot snap;
    snap.cursor = queue_idx_;
    snap.entries.reserve(queue_.size());
    for (std::size_t i = 0; i < queue_.size(); ++i) {
        snap.entries.push_back({i, queue_[i].url, queue_[i].title, queue_[i].artist});
    }
    return snap;
}

bool YouTubeMusicSource::jump_to(std::size_t index) {
    std::scoped_lock lk{mu_};
    if (index >= queue_.size()) return false;
    consecutive_failed_ = 0;
    queue_idx_ = index;
    if (!promote_prefetch_locked(queue_idx_)) start_pipe_locked();
    if (pipe_) state_.store(PlaybackState::playing, std::memory_order_release);
    return true;
}

void YouTubeMusicSource::resolve_queue_locked() {
    std::string effective_url = target_url_;
    if (effective_url.empty()) {
        const auto* st = active_station_locked();
        if (st) effective_url = st->url;
    }

    if (effective_url.empty()) {
        if (!queue_.empty()) queue_dirty_ = true;
        queue_.clear();
        queue_idx_ = 0;
        queue_built_for_.clear();
        return;
    }

    if (queue_built_for_ == effective_url && !queue_.empty()) return;

    queue_.clear();
    queue_idx_   = 0;
    queue_dirty_ = true;

    if (!is_playlist_url(effective_url)) {
        // add a 0 at the end for the original_index
        queue_.push_back({effective_url, "", "", 0, 0});
        queue_built_for_ = effective_url;
        return;
    }

    // Playlist URL: enumerate IDs via --flat-playlist.
    const auto yt  = cfg_.yt_dlp_path.empty() ? L"yt-dlp" : cfg_.yt_dlp_path.wstring();
    std::wstring cmd = quote(yt) + L" --ignore-config --no-warnings --flat-playlist --skip-download "
                                   L"--encoding UTF-8 "
                                   L"--print \"%(id)s\t%(title)s\t%(uploader,channel|)s\t%(duration|)s\" ";
    if (!cfg_.cookies_path.empty())
        cmd += L"--cookies " + quote(cfg_.cookies_path.wstring()) + L" ";
    cmd += L"-- " + quote(widen(effective_url));

    // Prefer the worker (no fork of the game process); fall back to a direct
    // spawn when it's absent or returns nothing.
    std::string raw;
    if (worker_ && worker_->alive()) raw = worker_->run_capture(cmd);

    if (raw.empty()) {
        HANDLE job = create_kill_on_close_job();
        if (!job) {
            log::warn("[yt] resolve_queue: CreateJobObject failed ({})", GetLastError());
            return;
        }
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE rd = nullptr, wr = nullptr;
        if (!CreatePipe(&rd, &wr, &sa, 1 << 16)) { CloseHandle(job); return; }
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        HANDLE nul_in  = open_nul(GENERIC_READ);
        HANDLE err_log = open_stderr_log();
        HANDLE proc = spawn_in_job(job, cmd, nul_in, wr, err_log);
        const DWORD ec_yt = proc ? 0u : GetLastError();
        CloseHandle(wr);
        if (nul_in)  CloseHandle(nul_in);
        if (err_log) CloseHandle(err_log);
        if (!proc) {
            CloseHandle(rd); CloseHandle(job);
            log::warn("[yt] resolve_queue: failed to launch yt-dlp -- {}",
                      describe_launch_failure(std::wstring{yt}, ec_yt, !cfg_.yt_dlp_path.empty()));
            return;
        }
        raw = drain_to_eof(rd);
        CloseHandle(rd); CloseHandle(proc); CloseHandle(job);
    }
    std::size_t og_idx = 0;
    for (std::size_t pos = 0; pos < raw.size();) {
        auto nl   = raw.find('\n', pos);
        auto end  = (nl == std::string::npos) ? raw.size() : nl;
        auto line = raw.substr(pos, end - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.pop_back();
        if (!line.empty() && line != "NA") {
            // id \t title \t uploader \t duration. The last two fields are
            // split off the end so a tab inside a title can't shift them.
            std::vector<std::string> f;
            for (std::size_t a = 0;;) {
                const auto t = line.find('\t', a);
                f.push_back(line.substr(a, t == std::string::npos ? std::string::npos : t - a));
                if (t == std::string::npos) break;
                a = t + 1;
            }
            const std::string& id = f[0];
            if (!id.empty() && id != "NA") {
                std::string title, artist;
                std::uint64_t dur = 0;
                if (f.size() >= 4) {
                    dur    = parse_duration_ms(f.back());
                    artist = f[f.size() - 2] == "NA" ? std::string{} : clean_artist(f[f.size() - 2]);
                    for (std::size_t k = 1; k + 2 < f.size(); ++k) {
                        if (k > 1) title += '\t';
                        title += f[k];
                    }
                } else if (f.size() >= 2) {
                    title = f[1];
                }
                if (title == "NA") title.clear();
                queue_.push_back({watch_url_for_id(id), title, artist, og_idx++, dur});
            }
        }
        pos = (nl == std::string::npos) ? raw.size() : nl + 1;
    }

    if (cfg_.shuffle && queue_.size() > 1) {
        static thread_local std::mt19937 rng{std::random_device{}()};
        std::shuffle(queue_.begin(), queue_.end(), rng);
    }

    queue_built_for_ = effective_url;
    if (queue_.empty() && is_playlist_url(effective_url)) {
        log::warn("[yt] resolved 0 tracks from {} -- check {} for yt-dlp errors "
                  "(private/deleted/geo-blocked playlist?)",
                  effective_url, stderr_log_path().string());
    } else {
        log::info("[yt] resolved {} track(s) from {}", queue_.size(), effective_url);
    }
}

std::unique_ptr<YouTubeMusicSource::Pipe>
YouTubeMusicSource::spawn_pipe_locked(std::string_view url, std::size_t for_idx,
                                      std::uint64_t start_ms, bool with_meta) {
    const std::string play_url{url};

    if (cache_) {
        CachedTrackMeta meta;
        if (const auto vid = video_id_from_url(play_url); !vid.empty()) {
            if (auto file = cache_->lookup(vid, &meta)) {
                if (auto p = spawn_cached_locked(*file, meta, play_url, for_idx, start_ms)) return p;
                log::warn("[yt] cached playback failed for {} -- streaming instead", vid);
            }
        }
    }

    auto pipe           = std::make_unique<Pipe>();
    pipe->for_queue_idx = for_idx;
    pipe->url           = play_url;
    pipe->start_ms      = start_ms;
    pipe->info.title    = std::string{kLoadingTitle};
    pipe->info.artist   = "YouTube Music";
    pipe->info.video_id = video_id_from_url(play_url);

    const auto yt = cfg_.yt_dlp_path.empty() ? L"yt-dlp" : cfg_.yt_dlp_path.wstring();
    const auto ff = ffmpeg_path_.empty() ? L"ffmpeg" : ffmpeg_path_.wstring();

    std::wstring yt_cmd = quote(yt) + L" --ignore-config --no-warnings --no-progress "
                                      L"--no-write-thumbnail "
                                      L"--format bestaudio/best --no-playlist -o - ";
    if (!cfg_.cookies_path.empty())
        yt_cmd += L"--cookies " + quote(cfg_.cookies_path.wstring()) + L" ";
    yt_cmd += L"-- " + quote(widen(play_url));

    std::wstring ff_cmd = quote(ff) + L" -loglevel error -i pipe:0 ";
    // Output-side -ss: ffmpeg decodes the (non-seekable) stdin stream from the
    // start and discards output before the mark, so the cut is sample-exact
    // and loudnorm sees the same audio as a normal play.
    if (start_ms > 0) ff_cmd += L"-ss " + seconds_arg(start_ms) + L" ";
    ff_cmd += L"-f s16le ";
    if (volume_norm_.load(std::memory_order_acquire))
        ff_cmd += L"-af loudnorm=I=-14:TP=-2:LRA=11 ";
    ff_cmd += L"-acodec pcm_s16le -ar 48000 -ac 2 pipe:1";

    std::wstring tl_cmd;
    if (with_meta)
        tl_cmd = quote(yt) + L" --ignore-config --skip-download --no-warnings --no-playlist "
                                      L"--no-write-thumbnail "
                                      L"--encoding UTF-8 "
                                      L"--print \"%(title)s\" "
                                      L"--print \"%(uploader)s\" "
                                      L"--print \"%(duration)s\" "
                                      L"--print \"%(thumbnail)s\" ";
    if (with_meta && !cfg_.cookies_path.empty())
        tl_cmd += L"--cookies " + quote(cfg_.cookies_path.wstring()) + L" ";
    if (with_meta) tl_cmd += L"-- " + quote(widen(play_url));

    // Worker path: delegate every CreateProcess to the worker. Falls through to
    // the direct path below if the worker is absent or the spawn fails.
    if (worker_ && worker_->alive()) {
        if (auto result = worker_->spawn_pipeline({yt_cmd, ff_cmd}, tl_cmd); result.ok) {
            pipe->worker      = worker_;
            pipe->pipeline_id = result.pipeline_id;
            pipe->read_pipe   = result.pcm_pipe;
            pipe->title_pipe  = result.meta_pipe;
            log::info("[yt] pipe started via worker for {} (track {}/{})", play_url, for_idx + 1,
                      queue_.size());
            return pipe;
        }
        log::warn("[yt] worker spawn failed for {} -- falling back to direct spawn", play_url);
    }

    // Direct path: spawn the yt-dlp | ffmpeg chain + title resolver ourselves.
    pipe->job = create_kill_on_close_job();
    if (!pipe->job) {
        log::warn("[yt] CreateJobObject failed ({})", GetLastError());
        return nullptr;
    }

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE yt_out_r = nullptr, yt_out_w = nullptr;
    HANDLE ff_out_r = nullptr, ff_out_w = nullptr;
    HANDLE tl_out_r = nullptr, tl_out_w = nullptr;

    auto bail = [&] {
        if (yt_out_r) CloseHandle(yt_out_r);
        if (yt_out_w) CloseHandle(yt_out_w);
        if (ff_out_r) CloseHandle(ff_out_r);
        if (ff_out_w) CloseHandle(ff_out_w);
        if (tl_out_r) CloseHandle(tl_out_r);
        if (tl_out_w) CloseHandle(tl_out_w);
    };

    if (!CreatePipe(&yt_out_r, &yt_out_w, &sa, 1 << 20)) {
        bail();
        return nullptr;
    }
    SetHandleInformation(yt_out_r, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    if (!CreatePipe(&ff_out_r, &ff_out_w, &sa, 1 << 20)) {
        bail();
        return nullptr;
    }
    SetHandleInformation(ff_out_r, HANDLE_FLAG_INHERIT, 0);
    if (!CreatePipe(&tl_out_r, &tl_out_w, &sa, 1 << 16)) {
        bail();
        return nullptr;
    }
    SetHandleInformation(tl_out_r, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul_in  = open_nul(GENERIC_READ);
    HANDLE err_log = open_stderr_log();

    pipe->proc_yt = spawn_in_job(pipe->job, yt_cmd, nul_in, yt_out_w, err_log);
    const DWORD ec_yt = pipe->proc_yt ? 0u : GetLastError();
    CloseHandle(yt_out_w); yt_out_w = nullptr;
    if (!pipe->proc_yt) {
        log::warn("[yt] failed to launch yt-dlp -- {}",
                  describe_launch_failure(std::wstring{yt}, ec_yt, !cfg_.yt_dlp_path.empty()));
        bail();
        if (nul_in) CloseHandle(nul_in);
        if (err_log) CloseHandle(err_log);
        return nullptr;
    }

    pipe->proc_ff     = spawn_in_job(pipe->job, ff_cmd, yt_out_r, ff_out_w, err_log);
    const DWORD ec_ff = pipe->proc_ff ? 0u : GetLastError();
    CloseHandle(yt_out_r);
    yt_out_r = nullptr;
    CloseHandle(ff_out_w);
    ff_out_w = nullptr;
    if (!pipe->proc_ff) {
        log::warn("[yt] failed to launch ffmpeg -- {}",
                  describe_launch_failure(std::wstring{ff}, ec_ff, !ffmpeg_path_.empty()));
        if (ff_out_r) CloseHandle(ff_out_r);
        if (tl_out_r) CloseHandle(tl_out_r);
        if (tl_out_w) CloseHandle(tl_out_w);
        if (nul_in)   CloseHandle(nul_in);
        if (err_log)  CloseHandle(err_log);
        return nullptr;
    }

    pipe->proc_title =
        with_meta ? spawn_in_job(pipe->job, tl_cmd, nul_in, tl_out_w, err_log) : nullptr;
    CloseHandle(tl_out_w); tl_out_w = nullptr;
    if (pipe->proc_title) {
        pipe->title_pipe = tl_out_r; tl_out_r = nullptr;
    } else if (tl_out_r) {
        CloseHandle(tl_out_r); tl_out_r = nullptr;
    }

    if (nul_in) CloseHandle(nul_in);
    if (err_log) CloseHandle(err_log);

    pipe->read_pipe = ff_out_r;

    log::info("[yt] pipe started for {} (track {}/{}; child stderr -> {})", play_url, for_idx + 1,
              queue_.size(), stderr_log_path().string());
    return pipe;
}

void YouTubeMusicSource::start_pipe_locked() {
    stop_pipe_locked();
    resolve_queue_locked();
    if (queue_.empty()) {
        publish_locked(); // the (now empty) queue
        return;
    }
    if (queue_idx_ >= queue_.size()) queue_idx_ = 0;

    pipe_ = spawn_pipe_locked(queue_[queue_idx_].url, queue_idx_);
    if (!pipe_) return;
    position_ms_.store(0, std::memory_order_release);
    state_.store(PlaybackState::buffering, std::memory_order_release);
    publish_locked(ClockOp::track_start);
}

std::size_t YouTubeMusicSource::next_queue_idx_locked() const noexcept {
    if (queue_.empty()) return 0;
    return (queue_idx_ + 1) % queue_.size();
}

void YouTubeMusicSource::discard_prefetch_locked() noexcept {
    // ~Pipe closes the job; KILL_ON_JOB_CLOSE reaps yt-dlp+ffmpeg+title.
    prefetch_.reset();
}

bool YouTubeMusicSource::promote_prefetch_locked(std::size_t expected_idx) {
    if (!prefetch_ || prefetch_->for_queue_idx != expected_idx) {
        discard_prefetch_locked();
        return false;
    }
    pipe_ = std::move(prefetch_);
    // Ring still drains leftover PCM from the previous track; the new pipe's
    // OS pipe buffer (~1 MB) already holds ~5 s of decoded audio, so PCM
    // continuity is preserved and the "(loading)" label never appears.
    position_ms_.store(0, std::memory_order_release);
    state_.store(PlaybackState::buffering, std::memory_order_release);
    publish_locked(ClockOp::track_start);
    return true;
}

void YouTubeMusicSource::maybe_spawn_prefetch_locked() {
    if (!prebuffer_next_.load(std::memory_order_acquire)) return;
    if (prefetch_ || !pipe_ || queue_.size() < 2) return;
    // Only commit a second yt-dlp once the current pipe has proven viable
    // (~0.5 s of PCM = 96 KB). Saves spawning a prefetch we'll throw away if
    // the current track turns out to be unfetchable.
    constexpr std::uint64_t kViableBytes = 96 * 1024;
    if (pipe_->bytes_written < kViableBytes) return;

    const std::size_t idx = next_queue_idx_locked();
    prefetch_             = spawn_pipe_locked(queue_[idx].url, idx);
}

void YouTubeMusicSource::stop_pipe_locked() {
    // Note: prefetch_ is intentionally NOT touched here -- start_pipe_locked()
    // calls stop_pipe_locked() before promotion, and we'd lose the prefetched
    // pipeline. Callers that want a clean shutdown call discard_prefetch_locked()
    // explicitly (stop(), shutdown()).
    pipe_.reset();
    state_.store(PlaybackState::stopped, std::memory_order_release);
    publish_locked(ClockOp::clear);
}

void YouTubeMusicSource::play() {
    std::scoped_lock lk{mu_};
    if (!pipe_) start_pipe_locked();
    if (pipe_) state_.store(PlaybackState::playing, std::memory_order_release);
}

void YouTubeMusicSource::pause() { state_.store(PlaybackState::paused, std::memory_order_release); }

bool YouTubeMusicSource::restart_current() {
    std::scoped_lock lk{mu_};
    if (queue_.empty()) return false;
    consecutive_failed_ = 0;
    if (pipe_ && pipe_->for_queue_idx == queue_idx_ && queue_idx_ < queue_.size()) {
        // Same track again: keep the resolved metadata (no "(loading)" phase)
        // and play the cached file when there is one. Prefetch stays valid.
        const bool have_meta = pipe_->info.title != kLoadingTitle;
        if (auto np = spawn_pipe_locked(queue_[queue_idx_].url, queue_idx_, 0, !have_meta)) {
            if (have_meta) np->info = pipe_->info;
            pipe_ = std::move(np); // reaps the old pipeline
            position_ms_.store(0, std::memory_order_release);
            state_.store(PlaybackState::playing, std::memory_order_release);
            publish_locked(ClockOp::track_start);
            log::info("[yt] restart track {}/{}{}", queue_idx_ + 1, queue_.size(),
                      pipe_->from_cache ? " (cache)" : "");
            return true;
        }
    }
    start_pipe_locked(); // re-pipe from t=0 at the same queue_idx_; prefetch is still valid
    if (!pipe_) return false;
    state_.store(PlaybackState::playing, std::memory_order_release);
    return true;
}

bool YouTubeMusicSource::seek(uint64_t ms) {
    std::scoped_lock lk{mu_};
    if (!pipe_ || queue_.empty()) return false;
    const std::size_t idx = pipe_->for_queue_idx;
    if (idx >= queue_.size()) return false;

    // Past the end would yield an empty pipe, which on_eof counts as a failed
    // track; land just before the end instead so the track finishes normally.
    if (const auto dur = pipe_->info.duration_ms; dur > 0 && ms + 1000 > dur)
        ms = dur > 1000 ? dur - 1000 : 0;

    // Reuse the metadata the current pipe already resolved; only run the
    // title resolver again if it never finished.
    const bool have_meta = pipe_->info.title != kLoadingTitle;
    auto np              = spawn_pipe_locked(queue_[idx].url, idx, ms, !have_meta);
    if (!np) return false; // keep the current pipe playing
    if (have_meta) np->info = pipe_->info;

    pipe_               = std::move(np); // reaps the old yt-dlp/ffmpeg
    consecutive_failed_ = 0;
    position_ms_.store(ms, std::memory_order_release);
    // Any prefetch targets idx+1 and stays valid. A paused source stays
    // paused; otherwise playback continues from the new mark.
    if (state_.load(std::memory_order_acquire) != PlaybackState::paused)
        state_.store(PlaybackState::playing, std::memory_order_release);
    publish_locked(ClockOp::seek, ms);
    log::info("[yt] seek to {} ms (track {}/{}{})", ms, idx + 1, queue_.size(),
              pipe_->from_cache ? ", cache" : "");
    return true;
}

bool YouTubeMusicSource::skip_next() {
    std::scoped_lock lk{mu_};
    if (queue_.empty()) return false;
    consecutive_failed_ = 0;
    queue_idx_          = next_queue_idx_locked();
    if (!promote_prefetch_locked(queue_idx_)) start_pipe_locked();
    if (!pipe_) return false;
    state_.store(PlaybackState::playing, std::memory_order_release);
    return true;
}

void YouTubeMusicSource::stop() {
    std::scoped_lock lk{mu_};
    discard_prefetch_locked();
    stop_pipe_locked();
    target_url_.clear(); // allow falling back to active station next play
}

void YouTubeMusicSource::next() {
    std::scoped_lock lk{mu_};
    if (queue_.empty()) return;
    consecutive_failed_ = 0; // user override clears the give-up state
    queue_idx_          = next_queue_idx_locked();
    if (!promote_prefetch_locked(queue_idx_)) start_pipe_locked();
    if (pipe_) state_.store(PlaybackState::playing, std::memory_order_release);
}

void YouTubeMusicSource::previous() {
    std::scoped_lock lk{mu_};
    if (queue_.empty()) return;
    consecutive_failed_ = 0;
    const auto n        = static_cast<std::ptrdiff_t>(queue_.size());
    auto i              = static_cast<std::ptrdiff_t>(queue_idx_) - 1;
    queue_idx_          = static_cast<std::size_t>(((i % n) + n) % n);
    // Prefetch targets idx+1; previous() rewinds, so it's stale.
    discard_prefetch_locked();
    start_pipe_locked();
    if (pipe_) state_.store(PlaybackState::playing, std::memory_order_release);
}

TrackInfo YouTubeMusicSource::current_track() const {
    std::scoped_lock lk{mu_};
    TrackInfo t;
    if (pipe_) t = pipe_->info;
    t.position_ms = position_ms_.load(std::memory_order_acquire);
    return t;
}

void YouTubeMusicSource::set_playback_options(const PlaybackConfig& opts) {
    // 48 kHz matches the ffmpeg pipe.
    eq_.set_options(opts.equalizer_enabled, opts.equalizer_bands, 48000.0f);
    // loudnorm is in the ffmpeg argv; the new state is picked up on the next
    // start_pipe_locked() (track change). Same per-track granularity as
    // local-files ReplayGain -- not re-fetching the current YT track.
    volume_norm_.store(opts.volume_normalization, std::memory_order_release);
    // Toggling prebuffer off mid-playback drops any in-flight prefetch
    // process so we don't hold an orphan yt-dlp for the whole track.
    const bool prev =
        prebuffer_next_.exchange(opts.prebuffer_next_track, std::memory_order_acq_rel);
    if (prev && !opts.prebuffer_next_track) {
        std::scoped_lock lk{mu_};
        discard_prefetch_locked();
    }
}

std::string YouTubeMusicSource::auth_instructions() const {
    return "Export your YouTube cookies to a Netscape cookies.txt and set "
           "[youtube_music].cookies_path in config.toml. Public content works "
           "without cookies.";
}

bool YouTubeMusicSource::drain_title_pipe_locked(Pipe* p) {
    // yt-dlp --print closes its stdout last; the Peek right after may go
    // ERROR_BROKEN_PIPE before we've drained the buffered "title\nuploader\n
    // duration\n", so we finalise on broken-pipe too.
    if (!p || !p->title_pipe) return false;

    bool finalise = false;
    for (int safety = 0; safety < 8; ++safety) {
        DWORD tavail = 0;
        BOOL ok      = PeekNamedPipe(p->title_pipe, nullptr, 0, nullptr, &tavail, nullptr);
        if (!ok) {
            finalise = true;
            break;
        }
        if (tavail == 0) {
            DWORD ec = STILL_ACTIVE;
            if (p->proc_title && GetExitCodeProcess(p->proc_title, &ec) && ec != STILL_ACTIVE)
                finalise = true;
            break;
        }
        char tbuf[1024];
        DWORD got = 0;
        if (!ReadFile(p->title_pipe, tbuf, sizeof(tbuf), &got, nullptr) || got == 0) {
            finalise = true;
            break;
        }
        p->title_buf.append(tbuf, got);
    }
    if (!finalise) return false;

    auto& s        = p->title_buf;
    auto take_line = [&] {
        auto nl          = s.find('\n');
        std::string line = (nl == std::string::npos) ? s : s.substr(0, nl);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        s.erase(0, nl == std::string::npos ? s.size() : nl + 1);
        return line;
    };
    auto title    = take_line();
    auto uploader = take_line();
    auto duration = take_line();
    auto thumb    = take_line();
    if (!title.empty() && title != "NA") p->info.title = std::move(title);
    if (!uploader.empty() && uploader != "NA") p->info.artist = std::move(uploader);
    try {
        if (!duration.empty() && duration != "NA")
            p->info.duration_ms = static_cast<std::uint64_t>(std::stod(duration) * 1000.0);
    } catch (...) {}
    // yt-dlp's %(thumbnail)s is a public i.ytimg.com URL the browser loads directly.
    if (!thumb.empty() && thumb != "NA") p->info.artwork_url = std::move(thumb);
    // Fill what the flat-playlist listing lacked, for the queue view.
    if (p->for_queue_idx < queue_.size() && queue_[p->for_queue_idx].url == p->url) {
        auto& qe = queue_[p->for_queue_idx];
        if (qe.artist.empty() && p->info.artist != kPlaceholderArtist) {
            qe.artist    = clean_artist(p->info.artist);
            queue_dirty_ = true;
        }
        if (qe.duration_ms == 0 && p->info.duration_ms) {
            qe.duration_ms = p->info.duration_ms;
            queue_dirty_   = true;
        }
    }
    CloseHandle(p->title_pipe);
    p->title_pipe = nullptr;
    return true;
}

void YouTubeMusicSource::pump(RingBuffer& ring) {
    {
        auto st = state_.load(std::memory_order_acquire);
        if (st != PlaybackState::playing && st != PlaybackState::buffering) return;
    }

    std::scoped_lock lk{mu_};
    Pipe* p = pipe_.get();
    if (!p) return;

    // Resolve titles on both the current pipe and the (silently buffering)
    // prefetch so promotion picks up an already-resolved TrackInfo.
    const bool cur_meta  = drain_title_pipe_locked(p);
    const bool next_meta = drain_title_pipe_locked(prefetch_.get());
    if (cur_meta || next_meta) publish_locked();

    // ---- PCM drain ----
    auto advance_to_next = [&] {
        if (queue_.empty()) {
            stop_pipe_locked();
            return;
        }
        queue_idx_ = next_queue_idx_locked();
        if (!promote_prefetch_locked(queue_idx_)) start_pipe_locked();
        if (pipe_) state_.store(PlaybackState::playing, std::memory_order_release);
    };

    auto update_position = [&] {
        const std::size_t r        = ring.readable();
        const std::uint64_t played = p->bytes_written > r ? p->bytes_written - r : 0;
        position_ms_.store(p->start_ms + played * 1000ull / kPcmBytesPerSec,
                           std::memory_order_release);
    };

    if (p->ended) {
        update_position();
        if (ring.readable() == 0) advance_to_next();
        return;
    }

    if (!p->read_pipe) return;

    auto on_eof = [&] {
        if (p->bytes_written == 0) {
            if (++consecutive_failed_ >= 3) {
                log::warn("[yt] giving up after {} consecutive empty tracks", consecutive_failed_);
                stop_pipe_locked();
                return;
            }
            advance_to_next();
            return;
        }

        consecutive_failed_ = 0;
        p->ended            = true;
        if (p->read_pipe) {
            CloseHandle(p->read_pipe);
            p->read_pipe = nullptr;
        }
    };

    DWORD avail = 0;
    if (!PeekNamedPipe(p->read_pipe, nullptr, 0, nullptr, &avail, nullptr)) {
        on_eof();
        return;
    }
    while (avail > 0) {
        const std::size_t writable = ring.writable();
        if (writable < 4) break;
        std::size_t want = std::min<std::size_t>(writable, avail);
        if (want > 4096) want = 4096;
        // Force whole stereo S16 frames so the EQ never sees half a sample;
        // the next iteration picks up the byte(s) we left in the pipe.
        want &= ~std::size_t{3};
        if (!want) break;
        std::byte buf[4096];
        DWORD got = 0;
        if (!ReadFile(p->read_pipe, buf, (DWORD)want, &got, nullptr) || got == 0) {
            on_eof();
            return;
        }
        const DWORD aligned = (got / 4u) * 4u;
        if (aligned) eq_.process(reinterpret_cast<int16_t*>(buf), aligned / 4u);
        // The first bytes of a new pipeline pin its timeline segment at the
        // current write offset. pending() is only mutated under mu_ (held).
        if (aligned && clock_.pending()) {
            std::scoped_lock pl{pub_mu_};
            clock_.before_write(ring.write_position());
        }
        ring.write(buf, aligned);
        p->bytes_written += aligned;
        update_position();
        avail = avail > got ? avail - got : 0;
        if (state_.load(std::memory_order_acquire) == PlaybackState::buffering &&
            ring.readable() > 32 * 1024)
            state_.store(PlaybackState::playing, std::memory_order_release);
    }
    // Even when the read loop didn't run (e.g. ring was full), keep position
    // moving as the mixer drains the ring.
    update_position();
    // Spawn the next-track pipeline once the current pipe has proven viable;
    // its OS pipe buffer fills silently in the background (~5 s of PCM) and is
    // promoted on the next transition.
    maybe_spawn_prefetch_locked();
}

void YouTubeMusicSource::publish_locked(ClockOp op, std::uint64_t base_ms) {
    LyricsSnapshot m;
    if (pipe_) {
        m.has_track = true;
        m.track     = pipe_->info;
        // Until the title resolver finishes, fall back to the playlist listing.
        if (m.track.title == kLoadingTitle && pipe_->for_queue_idx < queue_.size()) {
            const auto& qe = queue_[pipe_->for_queue_idx];
            if (!qe.title.empty()) m.track.title = qe.title;
            if (!qe.artist.empty() && m.track.artist == kPlaceholderArtist)
                m.track.artist = qe.artist;
            if (!m.track.duration_ms) m.track.duration_ms = qe.duration_ms;
        }
        if (!queue_.empty()) {
            const std::size_t idx = next_queue_idx_locked();
            const auto& e         = queue_[idx];
            m.has_up_next         = true;
            m.up_next_video_id    = video_id_from_url(e.url);
            m.up_next_title       = e.title;
            if (prefetch_ && prefetch_->for_queue_idx == idx) {
                if (m.up_next_title.empty() && prefetch_->info.title != kLoadingTitle)
                    m.up_next_title = prefetch_->info.title;
                m.up_next_duration_ms = prefetch_->info.duration_ms;
            }
            if (!m.up_next_duration_ms) m.up_next_duration_ms = e.duration_ms;
            if (cache_ && !m.up_next_video_id.empty() &&
                (!m.up_next_duration_ms || m.up_next_title.empty())) {
                CachedTrackMeta cm;
                if (cache_->lookup(m.up_next_video_id, &cm)) {
                    if (!m.up_next_duration_ms) m.up_next_duration_ms = cm.duration_ms;
                    if (m.up_next_title.empty()) m.up_next_title = cm.title;
                }
            }
        }
    }

    // Queue view: republish (and bump the version) when the order/content
    // changed or the cursor moved.
    const bool queue_changed = queue_dirty_ || queue_idx_ != pub_queue_.cursor;
    std::shared_ptr<const std::vector<PubQueueEntry>> qv;
    if (queue_dirty_) {
        auto v = std::make_shared<std::vector<PubQueueEntry>>();
        v->reserve(queue_.size());
        for (const auto& e : queue_)
            v->push_back({e.url, video_id_from_url(e.url), e.title, e.artist, e.duration_ms});
        qv           = std::move(v);
        queue_dirty_ = false;
    }

    {
        std::scoped_lock pl{pub_mu_};
        switch (op) {
            case ClockOp::none: break;
            case ClockOp::track_start: clock_.begin_track(0); break;
            case ClockOp::seek: clock_.begin_seek(base_ms); break;
            case ClockOp::clear: clock_.clear(); break;
        }
        pub_ = std::move(m);
        if (queue_changed) {
            if (qv) pub_queue_.entries = std::move(qv);
            pub_queue_.cursor = queue_idx_;
            ++pub_queue_.version;
        }
    }

    sync_cache_locked(queue_changed);
    if (op == ClockOp::track_start && cache_ && pipe_) cache_->mark_played(pipe_->info.video_id);
}

void YouTubeMusicSource::sync_cache_locked(bool queue_changed) {
    if (!cache_) return;
    // Foreground priority: current > next 2 (queue order) > previous.
    std::vector<std::string> fg;
    const std::size_t n = queue_.size();
    auto add = [&](std::size_t i) {
        auto id = video_id_from_url(queue_[i].url);
        if (!id.empty() && std::find(fg.begin(), fg.end(), id) == fg.end()) fg.push_back(std::move(id));
    };
    if (n > 0) {
        const std::size_t cur = queue_idx_ < n ? queue_idx_ : 0;
        add(cur);
        if (n > 1) add((cur + 1) % n);
        if (n > 2) add((cur + 2) % n);
        if (n > 1) add((cur + n - 1) % n);
    }
    cache_->set_foreground(std::move(fg));
    if (queue_changed) {
        std::vector<std::string> ids;
        ids.reserve(n);
        for (const auto& e : queue_) ids.push_back(video_id_from_url(e.url));
        cache_->set_queue(std::move(ids), queue_idx_);
    }
}

YouTubeMusicSource::QueueView YouTubeMusicSource::queue_view() const {
    std::scoped_lock pl{pub_mu_};
    return pub_queue_;
}

std::uint64_t YouTubeMusicSource::queue_version() const {
    std::scoped_lock pl{pub_mu_};
    return pub_queue_.version;
}

void YouTubeMusicSource::remap_after_move_locked(std::size_t from, std::size_t to) {
    const std::size_t n = queue_.size();
    if (queue_idx_ < n) queue_idx_ = queue_ops::moved_index(queue_idx_, from, to);
    if (pipe_ && pipe_->for_queue_idx < n)
        pipe_->for_queue_idx = queue_ops::moved_index(pipe_->for_queue_idx, from, to);
    if (prefetch_) {
        if (prefetch_->for_queue_idx < n)
            prefetch_->for_queue_idx = queue_ops::moved_index(prefetch_->for_queue_idx, from, to);
        // The prefetched pipeline must still be the entry right after the cursor.
        if (prefetch_->for_queue_idx != next_queue_idx_locked()) {
            log::info("[yt] queue reorder changed the next track; dropping its prefetch");
            discard_prefetch_locked();
        }
    }
}

std::optional<YouTubeMusicSource::QueueView> YouTubeMusicSource::move_queue(std::size_t from,
                                                                            std::size_t to) {
    {
        std::scoped_lock lk{mu_};
        if (from >= queue_.size() || to >= queue_.size()) return std::nullopt;
        if (from != to) {
            queue_ops::move_entry(queue_, from, to);
            remap_after_move_locked(from, to);
            queue_dirty_ = true;
            publish_locked();
            log::info("[yt] queue move {} -> {} (cursor {})", from, to, queue_idx_);
        }
    }
    return queue_view();
}

std::optional<YouTubeMusicSource::QueueView> YouTubeMusicSource::play_next(std::size_t index) {
    {
        std::scoped_lock lk{mu_};
        const std::size_t n = queue_.size();
        if (index >= n) return std::nullopt;
        const std::size_t cursor = queue_idx_ < n ? queue_idx_ : 0;
        const std::size_t to     = queue_ops::play_next_target(index, cursor, n);
        if (to != index) {
            queue_ops::move_entry(queue_, index, to);
            remap_after_move_locked(index, to);
            queue_dirty_ = true;
            publish_locked();
            log::info("[yt] play next: {} -> {} (cursor {})", index, to, queue_idx_);
        }
    }
    return queue_view();
}

std::unique_ptr<YouTubeMusicSource::Pipe>
YouTubeMusicSource::spawn_cached_locked(const std::filesystem::path& file,
                                        const CachedTrackMeta& meta, std::string_view url,
                                        std::size_t for_idx, std::uint64_t start_ms) {
    auto pipe           = std::make_unique<Pipe>();
    pipe->for_queue_idx = for_idx;
    pipe->start_ms      = start_ms;
    pipe->url           = std::string{url};
    pipe->from_cache    = true;
    pipe->info.video_id = video_id_from_url(url);
    // The sidecar carries the metadata, so there is no "(loading)" phase.
    pipe->info.title = meta.title;
    if (pipe->info.title.empty() && for_idx < queue_.size()) pipe->info.title = queue_[for_idx].title;
    if (pipe->info.title.empty()) pipe->info.title = std::string{kPlaceholderArtist};
    pipe->info.artist      = meta.artist.empty() ? std::string{kPlaceholderArtist} : meta.artist;
    pipe->info.duration_ms = meta.duration_ms;
    pipe->info.artwork_url = meta.thumbnail_url;

    const auto ff = ffmpeg_path_.empty() ? L"ffmpeg" : ffmpeg_path_.wstring();
    // Input-side -ss on a seekable local file: ffmpeg jumps via the container
    // index and decodes from the nearest packet before the mark (accurate
    // seek is ffmpeg's default when transcoding), so a seek costs tens of ms.
    std::wstring ff_cmd = quote(ff) + L" -loglevel error -nostdin ";
    if (start_ms > 0) ff_cmd += L"-ss " + seconds_arg(start_ms) + L" ";
    ff_cmd += L"-i " + quote(file.wstring()) + L" -vn -f s16le ";
    if (volume_norm_.load(std::memory_order_acquire))
        ff_cmd += L"-af loudnorm=I=-14:TP=-2:LRA=11 ";
    ff_cmd += L"-acodec pcm_s16le -ar 48000 -ac 2 pipe:1";

    if (worker_ && worker_->alive()) {
        if (auto result = worker_->spawn_pipeline({ff_cmd}); result.ok) {
            pipe->worker      = worker_;
            pipe->pipeline_id = result.pipeline_id;
            pipe->read_pipe   = result.pcm_pipe;
            if (result.meta_pipe) CloseHandle(result.meta_pipe);
            log::info("[yt] cached pipe via worker for {} at {} ms (track {}/{})",
                      pipe->info.video_id, start_ms, for_idx + 1, queue_.size());
            return pipe;
        }
        log::warn("[yt] worker spawn failed for cached {} -- falling back to direct spawn",
                  pipe->info.video_id);
    }

    pipe->job = create_kill_on_close_job();
    if (!pipe->job) return nullptr;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE ff_out_r = nullptr, ff_out_w = nullptr;
    if (!CreatePipe(&ff_out_r, &ff_out_w, &sa, 1 << 20)) return nullptr;
    SetHandleInformation(ff_out_r, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul_in  = open_nul(GENERIC_READ);
    HANDLE err_log = open_stderr_log();
    pipe->proc_ff  = spawn_in_job(pipe->job, ff_cmd, nul_in, ff_out_w, err_log);
    const DWORD ec = pipe->proc_ff ? 0u : GetLastError();
    CloseHandle(ff_out_w);
    if (nul_in) CloseHandle(nul_in);
    if (err_log) CloseHandle(err_log);
    if (!pipe->proc_ff) {
        CloseHandle(ff_out_r);
        log::warn("[yt] failed to launch ffmpeg -- {}",
                  describe_launch_failure(std::wstring{ff}, ec, !ffmpeg_path_.empty()));
        return nullptr;
    }
    pipe->read_pipe = ff_out_r;
    log::info("[yt] cached pipe for {} at {} ms (track {}/{})", pipe->info.video_id, start_ms,
              for_idx + 1, queue_.size());
    return pipe;
}

YouTubeMusicSource::LyricsSnapshot
YouTubeMusicSource::lyrics_snapshot(const RingBuffer& ring) const {
    std::scoped_lock pl{pub_mu_};
    LyricsSnapshot s = pub_;
    s.has_track      = s.has_track && clock_.active();
    s.track_seq      = clock_.track_seq();
    s.seek_seq       = clock_.seek_seq();
    s.position_ms    = s.has_track ? clock_.position_ms(ring.read_position()) : 0;
    s.sampled_at_ms  = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
    return s;
}

} // namespace fh6::sources

#include "fh6/sources/youtube_audio_cache.hpp"
#include "fh6/log.hpp"
#include "fh6/subprocess.hpp"

#include <nlohmann/json.hpp>

#include <windows.h>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <system_error>

namespace fh6::sources {

namespace {

using json = nlohmann::json;
using steady = std::chrono::steady_clock;
using subprocess::narrow;
using subprocess::quote;
using subprocess::widen;

std::int64_t now_epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// Extensions yt-dlp's bestaudio produces; only these are ever deleted as
// orphans, so a stray user file in the cache dir is left alone.
bool is_audio_ext(std::string_view ext) {
    for (std::string_view e : {".webm", ".m4a", ".mp4", ".opus", ".ogg", ".mp3", ".aac", ".weba",
                               ".mka"})
        if (ext == e) return true;
    return false;
}

std::string clean_artist(std::string a) {
    constexpr std::string_view kTopic = " - Topic";
    if (a.size() > kTopic.size() && a.ends_with(kTopic)) a.resize(a.size() - kTopic.size());
    return a;
}

std::string str_field(const json& j, const char* key) {
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string{};
}

std::uint64_t ms_field(const json& j, const char* key) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return 0;
    const double v = it->get<double>();
    return v > 0 ? static_cast<std::uint64_t>(v) : 0;
}

bool write_file_atomic(const std::filesystem::path& dest, const std::string& bytes) {
    auto tmp = dest;
    tmp += L".tmp";
    {
        std::ofstream os{tmp, std::ios::binary | std::ios::trunc};
        if (!os) return false;
        os.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!os) return false;
    }
    if (!MoveFileExW(tmp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

} // namespace

bool is_cacheable_video_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64) return false;
    for (char c : id) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        c == '-' || c == '_';
        if (!ok) return false;
    }
    return true;
}

std::vector<std::string> plan_cache_eviction(std::vector<CacheLruItem> items,
                                             std::uint64_t limit_bytes,
                                             const std::unordered_set<std::string>& pinned) {
    std::uint64_t total = 0;
    for (const auto& it : items) total += it.bytes;
    std::vector<std::string> out;
    if (total <= limit_bytes) return out;
    std::sort(items.begin(), items.end(), [](const CacheLruItem& a, const CacheLruItem& b) {
        if (a.last_played_ms != b.last_played_ms) return a.last_played_ms < b.last_played_ms;
        if (a.cached_at_ms != b.cached_at_ms) return a.cached_at_ms < b.cached_at_ms;
        return a.id < b.id;
    });
    for (const auto& it : items) {
        if (total <= limit_bytes) break;
        if (pinned.contains(it.id)) continue;
        out.push_back(it.id);
        total -= it.bytes;
    }
    return out;
}

YouTubeAudioCache::YouTubeAudioCache(Settings s, worker::WorkerClient* worker)
    : dir_{s.dir}, worker_{worker}, cfg_{std::move(s)} {
    std::error_code ec;
    std::filesystem::create_directories(dir_ / ".partial", ec);
    usable_ = !ec && std::filesystem::is_directory(dir_ / ".partial", ec);
    if (!usable_) {
        log::warn("[cache] audio cache disabled: cannot create {} ({})", dir_.string(),
                  ec.message());
        return;
    }
    thr_ = std::thread{[this] { thread_main(); }};
}

YouTubeAudioCache::~YouTubeAudioCache() {
    stop_.store(true, std::memory_order_release);
    cv_.notify_all();
    if (thr_.joinable()) thr_.join();
}

std::optional<std::filesystem::path> YouTubeAudioCache::lookup(std::string_view id,
                                                               CachedTrackMeta* meta) const {
    std::scoped_lock lk{mu_};
    auto it = index_.find(std::string{id});
    if (it == index_.end()) return std::nullopt;
    if (meta) *meta = it->second.meta;
    return it->second.audio;
}

std::vector<YouTubeAudioCache::Lookup>
YouTubeAudioCache::lookup_many(const std::vector<std::string>& ids) const {
    std::vector<Lookup> out(ids.size());
    std::scoped_lock lk{mu_};
    for (std::size_t i = 0; i < ids.size(); ++i) {
        if (auto it = index_.find(ids[i]); it != index_.end()) {
            out[i].cached = true;
            out[i].meta   = it->second.meta;
        }
    }
    return out;
}

void YouTubeAudioCache::mark_played(std::string_view id) {
    if (!is_cacheable_video_id(id)) return;
    const auto now = now_epoch_ms();
    std::scoped_lock lk{mu_};
    touched_[std::string{id}] = now;
    if (auto it = index_.find(std::string{id}); it != index_.end()) it->second.last_played_ms = now;
}

void YouTubeAudioCache::set_foreground(std::vector<std::string> ids) {
    std::erase_if(ids, [](const std::string& s) { return !is_cacheable_video_id(s); });
    {
        std::scoped_lock lk{mu_};
        if (ids == fg_) return;
        fg_ = std::move(ids);
    }
    cv_.notify_all();
}

void YouTubeAudioCache::set_queue(std::vector<std::string> ids, std::size_t cursor) {
    {
        std::scoped_lock lk{mu_};
        queue_        = std::move(ids);
        queue_cursor_ = cursor;
        if (!bg_armed_ && !queue_.empty()) {
            bg_armed_   = true;
            next_bg_at_ = steady::now() + cfg_.background_gap;
        }
    }
    cv_.notify_all();
}

void YouTubeAudioCache::set_tools(std::filesystem::path yt_dlp, std::filesystem::path ffmpeg,
                                  std::filesystem::path cookies) {
    std::scoped_lock lk{mu_};
    cfg_.yt_dlp  = std::move(yt_dlp);
    cfg_.ffmpeg  = std::move(ffmpeg);
    cfg_.cookies = std::move(cookies);
}

void YouTubeAudioCache::set_limit(std::uint64_t limit_bytes, bool background) {
    {
        std::scoped_lock lk{mu_};
        cfg_.limit_bytes = limit_bytes;
        cfg_.background  = background;
    }
    cv_.notify_all();
}

YouTubeAudioCache::Stats YouTubeAudioCache::stats() const {
    Stats s;
    s.dir = dir_.string();
    std::scoped_lock lk{mu_};
    s.bytes       = total_bytes_;
    s.limit_bytes = cfg_.limit_bytes;
    s.files       = index_.size();
    s.bg_total    = queue_.size();
    std::size_t candidates = 0;
    for (const auto& id : queue_) {
        if (index_.contains(id))
            ++s.bg_done;
        else if (is_cacheable_video_id(id) && !failed_.contains(id))
            ++candidates;
    }
    const bool room = total_bytes_ < cfg_.limit_bytes / 10 * 9;
    s.bg_running    = usable_ && cfg_.background && bg_armed_ && candidates > 0 && room;
    s.downloading   = running_id_;
    return s;
}

// ---------------------------------------------------------------------------
// Cache thread
// ---------------------------------------------------------------------------

void YouTubeAudioCache::thread_main() {
    scan_dir();
    while (!stop_.load(std::memory_order_acquire)) {
        flush_touches();
        std::optional<Job> job;
        {
            std::unique_lock lk{mu_};
            job = pick_job_locked(steady::now());
            if (!job) {
                cv_.wait_for(lk, std::chrono::seconds{1});
                continue;
            }
            running_id_ = job->id;
            running_bg_ = job->background;
        }
        const auto outcome = download(*job);
        std::scoped_lock lk{mu_};
        running_id_.clear();
        running_bg_ = false;
        if (outcome == RunOutcome::cancelled) continue; // preempted / unwanted / shutdown
        // At least one gap between any download and the next background one.
        next_bg_at_ = steady::now() + cfg_.background_gap;
        if (outcome == RunOutcome::failed) {
            auto& f = failed_[job->id];
            ++f.attempts;
            // Foreground retries after a while (network blips); background
            // gives up on this id for the session.
            f.retry_after = steady::now() + (job->background ? std::chrono::hours{24 * 365}
                                                             : std::chrono::minutes{2});
        } else {
            failed_.erase(job->id);
        }
    }
}

void YouTubeAudioCache::scan_dir() {
    std::error_code ec;
    // yt-dlp's working dir: anything there is from an interrupted session.
    for (const auto& de : std::filesystem::directory_iterator{dir_ / ".partial", ec}) {
        std::error_code rm;
        if (de.is_regular_file(rm)) std::filesystem::remove(de.path(), rm);
    }

    std::unordered_map<std::string, Entry> found;
    std::uint64_t total = 0;
    std::vector<std::filesystem::path> audio_files;
    for (const auto& de : std::filesystem::directory_iterator{dir_, ec}) {
        std::error_code fe;
        if (!de.is_regular_file(fe)) continue;
        const auto p   = de.path();
        const auto ext = p.extension().string();
        const auto id  = p.stem().string();
        if (ext == ".tmp") {
            std::filesystem::remove(p, fe); // half-written sidecar
            continue;
        }
        if (ext != ".json") {
            if (is_audio_ext(ext) && is_cacheable_video_id(id)) audio_files.push_back(p);
            continue;
        }
        if (!is_cacheable_video_id(id)) continue;
        try {
            std::ifstream is{p, std::ios::binary};
            const json j = json::parse(is);
            Entry e;
            e.meta.title         = str_field(j, "title");
            e.meta.artist        = str_field(j, "artist");
            e.meta.thumbnail_url = str_field(j, "thumbnail_url");
            e.meta.ext           = str_field(j, "ext");
            e.meta.duration_ms   = ms_field(j, "duration_ms");
            e.bytes              = ms_field(j, "bytes");
            e.last_played_ms     = static_cast<std::int64_t>(ms_field(j, "last_played_ms"));
            e.cached_at_ms       = static_cast<std::int64_t>(ms_field(j, "cached_at_ms"));
            e.audio              = dir_ / widen(id + "." + e.meta.ext);
            std::error_code se;
            const auto size = std::filesystem::file_size(e.audio, se);
            if (se || size == 0 || (e.bytes && size != e.bytes)) {
                // Sidecar without its (complete) audio: forget both.
                std::filesystem::remove(p, se);
                continue;
            }
            e.bytes = size;
            total += size;
            found.emplace(id, std::move(e));
        } catch (...) {
            std::error_code se;
            std::filesystem::remove(p, se);
        }
    }
    // Audio without a sidecar never finished installing (or its sidecar was
    // evicted while the file was still open): reclaim the space.
    std::size_t orphans = 0;
    for (const auto& p : audio_files) {
        if (found.contains(p.stem().string())) continue;
        std::error_code se;
        if (std::filesystem::remove(p, se)) ++orphans;
    }

    std::vector<std::filesystem::path> doomed;
    std::size_t files = 0;
    {
        std::scoped_lock lk{mu_};
        for (auto& [id, e] : found) {
            if (index_.contains(id)) continue;
            total_bytes_ += e.bytes;
            index_.emplace(id, std::move(e));
        }
        evict_locked_and_collect(doomed);
        files = index_.size();
        total = total_bytes_;
    }
    for (const auto& p : doomed) {
        std::error_code se;
        std::filesystem::remove(p, se);
    }
    log::info("[cache] {}: {} cached track(s), {} MB; removed {} orphan file(s)", dir_.string(),
              files, total >> 20, orphans);
}

bool YouTubeAudioCache::foreground_pending_locked() const {
    const auto now = steady::now();
    for (const auto& id : fg_) {
        if (index_.contains(id)) continue;
        auto f = failed_.find(id);
        if (f == failed_.end() || now >= f->second.retry_after) return true;
    }
    return false;
}

bool YouTubeAudioCache::still_wanted_locked(const std::string& id) const {
    if (std::find(fg_.begin(), fg_.end(), id) != fg_.end()) return true;
    return std::find(queue_.begin(), queue_.end(), id) != queue_.end();
}

std::optional<YouTubeAudioCache::Job>
YouTubeAudioCache::pick_job_locked(steady::time_point now) {
    for (const auto& id : fg_) {
        if (index_.contains(id)) continue;
        if (auto f = failed_.find(id); f != failed_.end() && now < f->second.retry_after) continue;
        return Job{id, false};
    }
    if (!cfg_.background || !bg_armed_ || now < next_bg_at_ || queue_.empty()) return std::nullopt;
    // Background never evicts: stop crawling at 90 % so played tracks keep
    // their place and the crawl can't thrash the LRU.
    if (total_bytes_ >= cfg_.limit_bytes / 10 * 9) return std::nullopt;
    const std::size_t n = queue_.size();
    for (std::size_t k = 0; k < n; ++k) {
        const auto& id = queue_[(queue_cursor_ + k) % n];
        if (!is_cacheable_video_id(id) || index_.contains(id) || failed_.contains(id)) continue;
        return Job{id, true};
    }
    return std::nullopt;
}

YouTubeAudioCache::RunOutcome YouTubeAudioCache::download(const Job& job) {
    Settings tools;
    {
        std::scoped_lock lk{mu_};
        tools = cfg_;
    }
    const auto partial = dir_ / ".partial";
    auto cleanup       = [&] {
        std::error_code ec;
        const std::string prefix = job.id + ".";
        for (const auto& de : std::filesystem::directory_iterator{partial, ec}) {
            if (de.path().filename().string().starts_with(prefix)) {
                std::error_code rm;
                std::filesystem::remove(de.path(), rm);
            }
        }
    };
    auto cancelled = [&] {
        if (stop_.load(std::memory_order_acquire)) return true;
        std::scoped_lock lk{mu_};
        if (job.background && foreground_pending_locked()) return true; // preempt
        return !still_wanted_locked(job.id);
    };

    const std::wstring yt = tools.yt_dlp.empty() ? L"yt-dlp" : tools.yt_dlp.wstring();
    const auto out_tmpl   = (partial / widen(job.id)).wstring() + L".%(ext)s";
    const auto started    = steady::now();

    // Without cookies first: a public track needs none, and every cookie'd
    // request counts against the account. Cookies only as the fallback.
    const bool have_cookies = !tools.cookies.empty();
    for (int pass = 0; pass < (have_cookies ? 2 : 1); ++pass) {
        const bool with_cookies = pass == 1;
        std::wstring cmd = quote(yt) +
                           L" --ignore-config --no-warnings --no-progress --no-playlist "
                           L"--no-write-thumbnail --no-mtime --no-continue --encoding UTF-8 "
                           L"--socket-timeout 20 --format bestaudio/best -o " +
                           quote(out_tmpl) +
                           L" --no-simulate --print "
                           L"\"after_move:%(.{id,title,artist,uploader,channel,duration,"
                           L"thumbnail,ext,filepath})j\" ";
        if (!tools.ffmpeg.empty()) cmd += L"--ffmpeg-location " + quote(tools.ffmpeg.wstring()) + L" ";
        if (with_cookies) cmd += L"--cookies " + quote(tools.cookies.wstring()) + L" ";
        cmd += L"-- " + quote(widen("https://www.youtube.com/watch?v=" + job.id));

        std::string out;
        const auto r = run_capture(cmd, out, cancelled);
        if (r == RunOutcome::cancelled) {
            cleanup();
            return RunOutcome::cancelled;
        }
        if (r == RunOutcome::ok && install(job.id, out, job.background)) {
            const auto secs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  steady::now() - started)
                                  .count();
            log::info("[cache] {} {} in {} ms{}", job.background ? "bg" : "fg", job.id, secs,
                      with_cookies ? " (with cookies)" : "");
            return RunOutcome::ok;
        }
        cleanup();
        if (stop_.load(std::memory_order_acquire)) return RunOutcome::cancelled;
        if (!with_cookies && have_cookies)
            log::info("[cache] {} failed without cookies; retrying with cookies", job.id);
    }
    log::warn("[cache] {} download failed ({}); see {}", job.id,
              job.background ? "skipped for this session" : "will retry in 2 min",
              subprocess::stderr_log_path().string());
    return RunOutcome::failed;
}

YouTubeAudioCache::RunOutcome
YouTubeAudioCache::run_capture(const std::wstring& cmd, std::string& out,
                               const std::function<bool()>& cancelled) {
    constexpr std::size_t kMaxOut = 64 * 1024;
    const auto deadline           = steady::now() + std::chrono::minutes{10};

    // Read the child's stdout until EOF, polling so cancellation is prompt.
    // Returns false on cancel / timeout.
    auto pump_until_eof = [&](HANDLE h) {
        char buf[4096];
        for (;;) {
            if (cancelled() || steady::now() > deadline) return false;
            DWORD avail = 0;
            if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) return true; // EOF
            if (avail == 0) {
                Sleep(50);
                continue;
            }
            DWORD got = 0;
            if (!ReadFile(h, buf, std::min<DWORD>(avail, sizeof(buf)), &got, nullptr) || got == 0)
                return true;
            if (out.size() < kMaxOut) out.append(buf, got);
        }
    };

    // Worker path: the download runs as a one-stage pipeline owned by the
    // worker, so the game process never forks and a game crash reaps it.
    if (worker_ && worker_->alive()) {
        auto r = worker_->spawn_pipeline({cmd}, {}, false, -1, 1u << 16);
        if (r.ok) {
            const bool eof = pump_until_eof(r.pcm_pipe);
            CloseHandle(r.pcm_pipe);
            if (r.meta_pipe) CloseHandle(r.meta_pipe);
            worker_->kill_pipeline(r.pipeline_id); // reap (or free the finished entry)
            if (!eof) return RunOutcome::cancelled;
            return RunOutcome::ok; // success is judged by install()
        }
        log::warn("[cache] worker spawn failed -- falling back to direct spawn");
    }

    HANDLE job = subprocess::create_kill_on_close_job();
    if (!job) return RunOutcome::failed;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 16)) {
        CloseHandle(job);
        return RunOutcome::failed;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul_in  = subprocess::open_nul(GENERIC_READ);
    HANDLE err_log = subprocess::open_stderr_log();
    HANDLE proc    = subprocess::spawn_in_job(job, cmd, nul_in, wr, err_log);
    CloseHandle(wr);
    if (nul_in) CloseHandle(nul_in);
    if (err_log) CloseHandle(err_log);
    if (!proc) {
        CloseHandle(rd);
        CloseHandle(job);
        return RunOutcome::failed;
    }
    const bool eof = pump_until_eof(rd);
    CloseHandle(rd);
    DWORD ec = 1;
    if (eof && WaitForSingleObject(proc, 5000) == WAIT_OBJECT_0) GetExitCodeProcess(proc, &ec);
    subprocess::reap(proc);
    CloseHandle(job); // KILL_ON_JOB_CLOSE reaps anything left
    if (!eof) return RunOutcome::cancelled;
    return ec == 0 ? RunOutcome::ok : RunOutcome::failed;
}

bool YouTubeAudioCache::install(const std::string& id, const std::string& out, bool background) {
    // The last JSON line is yt-dlp's after_move print.
    json j;
    bool parsed = false;
    for (std::size_t end = out.size(); end > 0 && !parsed;) {
        const auto nl    = out.rfind('\n', end - 1);
        const auto start = nl == std::string::npos ? 0 : nl + 1;
        std::string line = out.substr(start, end - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (!line.empty() && line.front() == '{') {
            try {
                j      = json::parse(line);
                parsed = j.is_object();
            } catch (...) {}
        }
        if (nl == std::string::npos) break;
        end = nl;
    }
    if (!parsed) return false;

    std::string ext = str_field(j, "ext");
    if (ext.empty() || ext.size() > 8 ||
        !std::all_of(ext.begin(), ext.end(), [](char c) { return std::isalnum((unsigned char)c); }))
        return false;
    const std::filesystem::path src = widen(str_field(j, "filepath"));
    std::error_code ec;
    // Only ever adopt a file from our own working dir.
    if (src.empty() || !std::filesystem::equivalent(src.parent_path(), dir_ / ".partial", ec))
        return false;
    const auto size = std::filesystem::file_size(src, ec);
    if (ec || size == 0) return false;

    const auto dest = dir_ / widen(id + "." + ext);
    if (!MoveFileExW(src.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        log::warn("[cache] {}: rename into cache failed ({})", id, GetLastError());
        return false;
    }

    Entry e;
    e.audio        = dest;
    e.bytes        = size;
    e.cached_at_ms = now_epoch_ms();
    e.meta.ext     = ext;
    e.meta.title   = str_field(j, "title");
    std::string artist = str_field(j, "artist");
    if (artist.empty()) artist = str_field(j, "uploader");
    if (artist.empty()) artist = str_field(j, "channel");
    e.meta.artist        = clean_artist(std::move(artist));
    e.meta.thumbnail_url = str_field(j, "thumbnail");
    if (auto it = j.find("duration"); it != j.end() && it->is_number()) {
        const double d     = it->get<double>();
        e.meta.duration_ms = d > 0 ? static_cast<std::uint64_t>(d * 1000.0) : 0;
    }
    {
        std::scoped_lock lk{mu_};
        if (auto t = touched_.find(id); t != touched_.end()) e.last_played_ms = t->second;
        else if (!background && !fg_.empty() && fg_.front() == id) e.last_played_ms = e.cached_at_ms;
    }
    try {
        write_sidecar(id, e);
    } catch (...) {
        DeleteFileW(dest.c_str());
        return false;
    }

    std::vector<std::filesystem::path> doomed;
    std::size_t files = 0, done = 0, total_q = 0;
    std::uint64_t bytes = 0;
    {
        std::scoped_lock lk{mu_};
        if (auto old = index_.find(id); old != index_.end()) {
            total_bytes_ -= old->second.bytes;
            index_.erase(old);
        }
        total_bytes_ += e.bytes;
        index_.emplace(id, std::move(e));
        evict_locked_and_collect(doomed);
        files   = index_.size();
        bytes   = total_bytes_;
        total_q = queue_.size();
        for (const auto& q : queue_) done += index_.contains(q) ? 1 : 0;
    }
    for (const auto& p : doomed) {
        std::error_code rm;
        std::filesystem::remove(p, rm);
    }
    log::info("[cache] cached {} ({} KB); queue {}/{} cached, {} file(s), {} MB", id, size >> 10,
              done, total_q, files, bytes >> 20);
    return true;
}

void YouTubeAudioCache::write_sidecar(const std::string& id, const Entry& e) const {
    const json j{
        {"v", 1},
        {"video_id", id},
        {"title", e.meta.title},
        {"artist", e.meta.artist},
        {"duration_ms", e.meta.duration_ms},
        {"thumbnail_url", e.meta.thumbnail_url},
        {"ext", e.meta.ext},
        {"bytes", e.bytes},
        {"cached_at_ms", e.cached_at_ms},
        {"last_played_ms", e.last_played_ms},
    };
    if (!write_file_atomic(dir_ / widen(id + ".json"),
                           j.dump(2, ' ', false, json::error_handler_t::replace)))
        throw std::runtime_error("sidecar write failed");
}

void YouTubeAudioCache::evict_locked_and_collect(std::vector<std::filesystem::path>& doomed) {
    if (total_bytes_ <= cfg_.limit_bytes) return;
    std::vector<CacheLruItem> items;
    items.reserve(index_.size());
    for (const auto& [id, e] : index_)
        items.push_back({id, e.bytes, e.last_played_ms, e.cached_at_ms});
    std::unordered_set<std::string> pinned(fg_.begin(), fg_.end());
    if (!running_id_.empty()) pinned.insert(running_id_);
    for (const auto& id : plan_cache_eviction(std::move(items), cfg_.limit_bytes, pinned)) {
        auto it = index_.find(id);
        if (it == index_.end()) continue;
        // Sidecar first: if the audio is still open somewhere the orphan is
        // reclaimed by the next startup scan, never served half-indexed.
        doomed.push_back(dir_ / widen(id + ".json"));
        doomed.push_back(it->second.audio);
        total_bytes_ -= it->second.bytes;
        index_.erase(it);
        log::info("[cache] evicted {} (LRU)", id);
    }
}

void YouTubeAudioCache::flush_touches() {
    std::vector<std::pair<std::string, Entry>> dirty;
    {
        std::scoped_lock lk{mu_};
        if (touched_.empty()) return;
        for (auto it = touched_.begin(); it != touched_.end();) {
            if (auto e = index_.find(it->first); e != index_.end()) {
                dirty.emplace_back(it->first, e->second);
                it = touched_.erase(it);
            } else {
                ++it; // not cached yet; install() picks the time up
            }
        }
        // Bound the pending set (ids that never get cached).
        if (touched_.size() > 64) touched_.clear();
    }
    for (const auto& [id, e] : dirty) {
        try {
            write_sidecar(id, e);
        } catch (...) {}
    }
}

} // namespace fh6::sources

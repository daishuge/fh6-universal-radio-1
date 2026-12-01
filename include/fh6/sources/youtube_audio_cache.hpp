#pragma once

// On-disk audio cache for the YouTube Music source.
//
// Layout (all inside `dir`):
//   <video_id>.<ext>   the bestaudio container exactly as yt-dlp downloaded it
//   <video_id>.json    sidecar: title / artist / duration / thumbnail / LRU data
//   .partial\          yt-dlp's working dir; anything left there is garbage
//
// A track counts as cached only once both files exist; the audio file is
// renamed into place before its sidecar is written, so a partial download is
// never visible. One download process runs at a time (through the worker when
// it is up), foreground wants first (current > next 2 > previous), then a
// slow background crawl of the whole queue.

#include "fh6/worker/worker_client.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fh6::sources {

struct CachedTrackMeta {
    std::string title;
    std::string artist;
    std::string thumbnail_url;
    std::string ext;
    std::uint64_t duration_ms = 0;
};

// Pure LRU planning, exposed for the unit test. Entries are evicted oldest
// last-played first (never-played ones by download time), skipping pinned
// ids, until the total is at or below `limit_bytes`.
struct CacheLruItem {
    std::string id;
    std::uint64_t bytes          = 0;
    std::int64_t last_played_ms  = 0;
    std::int64_t cached_at_ms    = 0;
};
std::vector<std::string> plan_cache_eviction(std::vector<CacheLruItem> items,
                                             std::uint64_t limit_bytes,
                                             const std::unordered_set<std::string>& pinned);

// True for ids that are safe as file names ([A-Za-z0-9_-], 1..64 chars).
bool is_cacheable_video_id(std::string_view id) noexcept;

class YouTubeAudioCache {
public:
    struct Settings {
        std::filesystem::path dir;
        std::uint64_t limit_bytes = 0;
        bool background           = true;
        std::filesystem::path yt_dlp;  // empty = `yt-dlp` on PATH
        std::filesystem::path ffmpeg;  // passed as --ffmpeg-location when set
        std::filesystem::path cookies; // fallback only; empty = never
        // Pacing for the background crawl (overridable by tests).
        std::chrono::milliseconds background_gap{20'000};
    };

    YouTubeAudioCache(Settings s, worker::WorkerClient* worker);
    ~YouTubeAudioCache(); // cancels the running download and joins (bounded)

    YouTubeAudioCache(const YouTubeAudioCache&)            = delete;
    YouTubeAudioCache& operator=(const YouTubeAudioCache&) = delete;

    // Complete cached file for `id`, or nullopt. Fills `meta` when given.
    std::optional<std::filesystem::path> lookup(std::string_view id,
                                                CachedTrackMeta* meta = nullptr) const;

    struct Lookup {
        bool cached = false;
        CachedTrackMeta meta;
    };
    // One lock for a whole queue's worth of ids (GET queue).
    std::vector<Lookup> lookup_many(const std::vector<std::string>& ids) const;

    // LRU touch; persisted to the sidecar by the cache thread.
    void mark_played(std::string_view id);

    // Foreground wants in priority order (current, next, next+1, previous).
    // They are also pinned against eviction.
    void set_foreground(std::vector<std::string> ids);
    // Whole queue in play order plus the cursor, for the background crawl.
    // A changed queue cancels a running job whose id is no longer wanted.
    void set_queue(std::vector<std::string> ids, std::size_t cursor);

    void set_tools(std::filesystem::path yt_dlp, std::filesystem::path ffmpeg,
                   std::filesystem::path cookies);
    void set_limit(std::uint64_t limit_bytes, bool background);

    struct Stats {
        std::string dir;
        std::uint64_t bytes       = 0;
        std::uint64_t limit_bytes = 0;
        std::size_t files         = 0;
        bool bg_running           = false;
        std::size_t bg_done       = 0;
        std::size_t bg_total      = 0;
        std::string downloading; // video id of the running job, "" if idle
    };
    Stats stats() const;

private:
    struct Entry {
        std::filesystem::path audio;
        std::uint64_t bytes         = 0;
        std::int64_t last_played_ms = 0;
        std::int64_t cached_at_ms   = 0;
        CachedTrackMeta meta;
    };
    struct Failure {
        int attempts = 0;
        std::chrono::steady_clock::time_point retry_after{};
    };
    struct Job {
        std::string id;
        bool background = false;
    };
    enum class RunOutcome { ok, failed, cancelled };

    void thread_main();
    void scan_dir();
    std::optional<Job> pick_job_locked(std::chrono::steady_clock::time_point now);
    bool foreground_pending_locked() const;
    bool still_wanted_locked(const std::string& id) const;
    RunOutcome download(const Job& job);
    RunOutcome run_capture(const std::wstring& cmd, std::string& out,
                           const std::function<bool()>& cancelled);
    bool install(const std::string& id, const std::string& json_line, bool background);
    void write_sidecar(const std::string& id, const Entry& e) const;
    void evict_locked_and_collect(std::vector<std::filesystem::path>& doomed);
    void flush_touches();

    const std::filesystem::path dir_;
    worker::WorkerClient* const worker_;
    bool usable_ = false;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    Settings cfg_; // tools / limit / background under mu_
    std::unordered_map<std::string, Entry> index_;
    std::uint64_t total_bytes_ = 0;
    std::vector<std::string> fg_;
    std::vector<std::string> queue_;
    std::size_t queue_cursor_ = 0;
    std::unordered_map<std::string, Failure> failed_;
    std::unordered_map<std::string, std::int64_t> touched_; // pending LRU writes
    std::chrono::steady_clock::time_point next_bg_at_{};
    bool bg_armed_ = false; // first set_queue arms the crawl after one gap
    std::string running_id_;
    bool running_bg_ = false;
    std::atomic<bool> stop_{false};
    std::thread thr_;
};

} // namespace fh6::sources

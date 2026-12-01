#pragma once

#include "fh6/audio_source.hpp"
#include "fh6/config.hpp"
#include "fh6/worker/worker_client.hpp"
#include "fh6/playback_dsp.hpp"
#include "fh6/sources/youtube_audio_cache.hpp"
#include "fh6/track_clock.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace fh6::sources {

// Streams audio via `yt-dlp | ffmpeg -f s16le -ar 48000 -ac 2`. The PCM pipe
// is drained into the ring buffer by pump(). For playlist URLs we resolve the
// item list up front (via --flat-playlist) so next() / previous() can walk it.
class YouTubeMusicSource final : public IAudioSource {
public:
    YouTubeMusicSource(YouTubeMusicConfig cfg, std::filesystem::path ffmpeg_path,
                        worker::WorkerClient* worker = nullptr);
    ~YouTubeMusicSource() override;

    std::string_view name() const noexcept override { return "youtube_music"; }
    std::string_view display_name() const noexcept override { return "YouTube Music"; }

    bool initialize() override;
    void shutdown() noexcept override;

    void play() override;
    void pause() override;
    void stop() override;
    void next() override;
    void previous() override;
    bool skip_next() override;
    bool restart_current() override;
    // Restart the current track's pipeline at `ms` (ffmpeg -ss). The caller
    // drains the ring when this source is active, as for next()/previous().
    bool seek(uint64_t ms) override;
    void pump(RingBuffer& ring) override;

    // URL / playlist to play next.
    void set_target(std::string url);

    void set_shuffle(bool shuffle);
    void set_ffmpeg_path(std::filesystem::path p);
    void set_yt_dlp_path(std::filesystem::path p);
    void set_playback_options(const PlaybackConfig& opts) override;

    void set_config(YouTubeMusicConfig cfg);
    void set_active_station(std::string name);

    std::size_t station_count() const noexcept;
    std::string active_station_name() const;

    struct QueueEntry {
        std::size_t index;
        std::string url;
        std::string title;
        std::string artist;
    };
    struct QueueSnapshot {
        std::size_t cursor;
        std::vector<QueueEntry> entries;
    };

    QueueSnapshot queue_snapshot() const;
    bool jump_to(std::size_t index);

    // Published queue for GET .../queue: never takes mu_ (held across yt-dlp
    // resolution and spawns), only the short publish mutex. `version` bumps on
    // every change of order, content or cursor.
    struct PubQueueEntry {
        std::string url;
        std::string video_id; // "" for non-YouTube URLs
        std::string title;
        std::string artist;
        std::uint64_t duration_ms = 0;
    };
    struct QueueView {
        std::size_t cursor    = 0;
        std::uint64_t version = 0;
        std::shared_ptr<const std::vector<PubQueueEntry>> entries;
    };
    QueueView queue_view() const;
    std::uint64_t queue_version() const;

    // Splice-move one queue entry; the current track stays current. nullopt
    // when an index is out of range. Returns the view after the change.
    std::optional<QueueView> move_queue(std::size_t from, std::size_t to);
    // Place `index` directly after the current track.
    std::optional<QueueView> play_next(std::size_t index);

    // On-disk audio cache (null when cache_dir is empty or unusable).
    const YouTubeAudioCache* cache() const noexcept { return cache_.get(); }

    TrackInfo current_track() const override;
    PlaybackState playback_state() const noexcept override {
        return state_.load(std::memory_order_acquire);
    }
    AuthState auth_state() const noexcept override { return auth_; }
    std::string auth_instructions() const override;
    SourceCapabilities capabilities() const noexcept override { return {true, true, true}; }

    bool shuffle() const {
        std::scoped_lock lk{mu_};
        return cfg_.shuffle;
    }

    // State for GET /api/lyrics-bridge. Never takes mu_ (which is held across
    // yt-dlp resolution and process spawns), only the short publish mutex.
    struct LyricsSnapshot {
        bool has_track = false;
        TrackInfo track; // position_ms unused; see below
        std::uint64_t position_ms = 0;   // consumer side, see TrackClock
        std::int64_t sampled_at_ms = 0;  // system_clock epoch ms
        std::uint64_t track_seq    = 0;
        std::uint64_t seek_seq     = 0;
        bool has_up_next           = false;
        std::string up_next_video_id;
        std::string up_next_title;
        std::uint64_t up_next_duration_ms = 0;
    };
    LyricsSnapshot lyrics_snapshot(const RingBuffer& ring) const;

private:
    struct Pipe;

    // mu_ held for all *_locked helpers.
    // start_ms > 0 adds an output-side ffmpeg -ss; with_meta=false skips the
    // yt-dlp title resolver (seek reuses the metadata already resolved).
    // A cached track plays from the local file with input-side -ss instead.
    std::unique_ptr<Pipe> spawn_pipe_locked(std::string_view url, std::size_t for_idx,
                                            std::uint64_t start_ms = 0, bool with_meta = true);
    std::unique_ptr<Pipe> spawn_cached_locked(const std::filesystem::path& file,
                                              const CachedTrackMeta& meta, std::string_view url,
                                              std::size_t for_idx, std::uint64_t start_ms);
    void start_pipe_locked(); // (re)spawn pipe_ for queue_[queue_idx_]
    void stop_pipe_locked();  // drop pipe_ only
    void discard_prefetch_locked() noexcept;
    void resolve_queue_locked(); // populates queue_ from target_url_
    std::size_t next_queue_idx_locked() const noexcept;
    bool promote_prefetch_locked(std::size_t expected_idx);
    void maybe_spawn_prefetch_locked(); // called from pump() once current is healthy
    bool drain_title_pipe_locked(Pipe* p); // true once metadata was finalised

    // Lyrics-bridge publication. All take pub_mu_ and are called with mu_
    // held, so the clock change and the metadata it belongs to land in one
    // critical section.
    enum class ClockOp { none, track_start, seek, clear };
    void publish_locked(ClockOp op = ClockOp::none, std::uint64_t base_ms = 0);
    // Index shift of pipe_/prefetch_ after a queue splice; drops a prefetch
    // that no longer matches the entry after the cursor.
    void remap_after_move_locked(std::size_t from, std::size_t to);
    void sync_cache_locked(bool queue_changed); // foreground wants + crawl list

    YouTubeMusicConfig cfg_;
    std::filesystem::path ffmpeg_path_;
    worker::WorkerClient* worker_;
    std::unique_ptr<Pipe> pipe_;
    std::unique_ptr<Pipe> prefetch_; // pre-spawned next-track pipeline (or null)

    const YouTubeStation* active_station_locked() const noexcept;

    mutable std::mutex mu_;
    std::string target_url_;
    struct InternalQueueEntry {
        std::string url;
        std::string title;
        std::string artist;
        std::size_t original_index = 0;
        std::uint64_t duration_ms  = 0; // 0 = unknown
    };
    std::vector<InternalQueueEntry> queue_; // canonical watch URLs in playback order
    std::size_t queue_idx_ = 0;
    std::string queue_built_for_; // value of target_url_ when queue_ was resolved
    std::atomic<uint64_t> position_ms_{0};
    int consecutive_failed_ = 0; // tracks-in-a-row that produced 0 PCM bytes
    AuthState auth_         = AuthState::none_required;
    std::atomic<PlaybackState> state_{PlaybackState::stopped};

    EqualizerStage eq_;
    std::atomic<bool> volume_norm_{true};
    std::atomic<bool> prebuffer_next_{true};

    // Guarded by pub_mu_; written only while mu_ is also held.
    mutable std::mutex pub_mu_;
    TrackClock clock_;
    LyricsSnapshot pub_;
    QueueView pub_queue_;

    // mu_: queue_ content/order changed since the last publish.
    bool queue_dirty_ = true;
    std::unique_ptr<YouTubeAudioCache> cache_;
};

} // namespace fh6::sources

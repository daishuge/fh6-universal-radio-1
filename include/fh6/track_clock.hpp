#pragma once

// Consumer-side playback clock for ring-fed sources.
//
// The ring's read/write cursors are absolute byte offsets into one endless
// PCM stream (see RingBuffer::read_position / write_position). A track (or a
// seek inside a track) starts a new "timeline segment" at a fixed stream
// offset -- the write offset of the first byte the new pipeline produces. The
// position the game is hearing is then
//
//     base + (read_offset - segment_start) / bytes_per_frame
//
// Everything that moves the read cursor counts: frames FMOD pulled through the
// DSP callback and frames thrown away by RingBuffer::drain() (those frames of
// the new track are skipped, so the audible position really is past them).
// When the game stops pulling, the read cursor stops and so does the clock.
// Bytes of the previous track still in the ring sit before segment_start and
// clamp the position to `base` until the reader reaches the new segment.
//
// Not thread-safe: the owner serializes every call (the YouTube source holds
// its publish mutex). Nothing here runs on FMOD's mixer thread; the mixer only
// advances the ring's atomic read cursor.

#include <cstdint>

namespace fh6 {

class TrackClock {
public:
    // ffmpeg / miniaudio contract for every ring-fed source: s16le stereo 48 kHz.
    static constexpr std::uint64_t kSampleRate    = 48000;
    static constexpr std::uint64_t kBytesPerFrame = 4;

    // A new pipeline for a different track (or a restart from 0) starts.
    // The segment start is pinned by the first before_write() that follows.
    void begin_track(std::uint64_t base_ms) noexcept {
        ++track_seq_;
        start_segment(base_ms);
    }

    // The current track's pipeline was restarted at `base_ms`.
    void begin_seek(std::uint64_t base_ms) noexcept {
        ++seek_seq_;
        start_segment(base_ms);
    }

    // Nothing loaded (stopped, or the pipeline failed to spawn).
    void clear() noexcept {
        active_  = false;
        pending_ = false;
    }

    // True between begin_*() and the first byte of the new pipeline reaching
    // the ring. Lets the producer skip the call on the hot path.
    bool pending() const noexcept { return pending_; }

    // Producer: call immediately before writing a chunk of the current
    // pipeline's PCM, with the ring's write offset at that moment.
    void before_write(std::uint64_t write_offset) noexcept {
        if (!pending_) return;
        segment_start_ = write_offset;
        pending_       = false;
    }

    bool active() const noexcept { return active_; }
    std::uint64_t track_seq() const noexcept { return track_seq_; }
    std::uint64_t seek_seq() const noexcept { return seek_seq_; }
    std::uint64_t base_ms() const noexcept { return base_frames_ * 1000 / kSampleRate; }

    // Frames of the current track at or before the ring's read cursor.
    std::uint64_t position_frames(std::uint64_t read_offset) const noexcept {
        if (!active_) return 0;
        if (pending_ || read_offset <= segment_start_) return base_frames_;
        return base_frames_ + (read_offset - segment_start_) / kBytesPerFrame;
    }

    std::uint64_t position_ms(std::uint64_t read_offset) const noexcept {
        return position_frames(read_offset) * 1000 / kSampleRate;
    }

private:
    void start_segment(std::uint64_t base_ms) noexcept {
        active_        = true;
        pending_       = true;
        base_frames_   = base_ms * kSampleRate / 1000;
        segment_start_ = 0;
    }

    bool active_                 = false;
    bool pending_                = false;
    std::uint64_t base_frames_   = 0;
    std::uint64_t segment_start_ = 0;
    std::uint64_t track_seq_     = 0;
    std::uint64_t seek_seq_      = 0;
};

} // namespace fh6

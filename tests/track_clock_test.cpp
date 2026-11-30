// Host-side test for the lyrics-bridge position accounting (TrackClock over
// RingBuffer). Not part of the shipped DLL; built only with
// -DFH6_BUILD_TESTS=ON.
//
// Every PCM frame the simulated producer writes encodes its own identity:
//   L = frame index bits 0..15, R = (track tag << 8) | frame index bits 16..23
// so after the simulated FMOD callback consumes a block, the last frame it got
// tells us the ground-truth position (index + 1) of the audio the game is
// playing. The test asserts TrackClock reports exactly that.

#include "fh6/ring_buffer.hpp"
#include "fh6/track_clock.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

using fh6::RingBuffer;
using fh6::TrackClock;

namespace {

int g_failures = 0;
int g_checks   = 0;

#define CHECK_EQ(a, b)                                                                            \
    do {                                                                                          \
        ++g_checks;                                                                               \
        const auto va_ = (a);                                                                     \
        const auto vb_ = (b);                                                                     \
        if (!(va_ == vb_)) {                                                                      \
            ++g_failures;                                                                         \
            std::printf("  FAIL %s:%d  %s == %s  (%llu vs %llu)\n", __FILE__, __LINE__, #a, #b,  \
                        static_cast<unsigned long long>(va_),                                     \
                        static_cast<unsigned long long>(vb_));                                    \
        }                                                                                         \
    } while (0)

#define CHECK(c)                                                                                  \
    do {                                                                                          \
        ++g_checks;                                                                               \
        if (!(c)) {                                                                               \
            ++g_failures;                                                                         \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c);                            \
        }                                                                                         \
    } while (0)

constexpr std::uint64_t kRate = 48000;

struct Frame {
    unsigned tag;
    std::uint64_t index;
};

Frame decode(const int16_t* f) {
    const auto l = static_cast<uint16_t>(f[0]);
    const auto r = static_cast<uint16_t>(f[1]);
    return {static_cast<unsigned>(r >> 8), (static_cast<std::uint64_t>(r & 0xFF) << 16) | l};
}

// One yt-dlp|ffmpeg pipeline: emits frames tag/index starting at start_index.
struct Pipeline {
    unsigned tag;
    std::uint64_t next_index;
};

// Mirrors YouTubeMusicSource::pump: 4 KiB reads, whole frames, pin the clock
// segment right before writing, never a partial ring write.
// Returns frames written.
std::uint64_t pump(RingBuffer& ring, TrackClock& clock, Pipeline& p, std::uint64_t max_frames,
                   std::mutex* clock_mu = nullptr) {
    std::uint64_t written = 0;
    int16_t buf[1024 * 2];
    while (written < max_frames) {
        const std::size_t writable = ring.writable();
        std::size_t want           = std::min<std::size_t>(writable, 4096);
        want &= ~std::size_t{3};
        want = std::min<std::size_t>(want, static_cast<std::size_t>((max_frames - written) * 4));
        if (!want) break;
        const std::size_t frames = want / 4;
        for (std::size_t i = 0; i < frames; ++i) {
            const std::uint64_t idx = p.next_index + i;
            buf[i * 2 + 0]          = static_cast<int16_t>(static_cast<uint16_t>(idx & 0xFFFF));
            buf[i * 2 + 1] = static_cast<int16_t>(static_cast<uint16_t>((p.tag << 8) | ((idx >> 16) & 0xFF)));
        }
        if (clock.pending()) {
            if (clock_mu) {
                std::scoped_lock lk{*clock_mu};
                clock.before_write(ring.write_position());
            } else {
                clock.before_write(ring.write_position());
            }
        }
        if (ring.write(buf, want) != want) {
            std::printf("  unexpected partial write\n");
            ++g_failures;
            break;
        }
        p.next_index += frames;
        written += frames;
    }
    return written;
}

// Mirrors DSPBridge::read_callback: pulls `length` frames in <=1024-frame
// chunks, stops on underrun. Returns frames consumed and the last frame seen.
struct Pulled {
    std::uint64_t frames = 0;
    bool any             = false;
    Frame last{};
};
Pulled fmod_pull(RingBuffer& ring, std::uint32_t length) {
    Pulled out;
    int16_t scratch[1024 * 2];
    for (std::uint32_t produced = 0; produced < length;) {
        const std::uint32_t want = std::min<std::uint32_t>(length - produced, 1024);
        const std::size_t got    = ring.read(scratch, want * 4);
        const auto got_frames    = static_cast<std::uint32_t>(got / 4);
        if (got_frames) {
            out.any  = true;
            out.last = decode(&scratch[(got_frames - 1) * 2]);
        }
        produced += got_frames;
        out.frames += got_frames;
        if (got_frames < want) break;
    }
    return out;
}

std::uint64_t ms_to_frames(std::uint64_t ms) { return ms * kRate / 1000; }

// ---------------------------------------------------------------------------

void test_steady_and_stall() {
    std::printf("steady playback + consumer stall\n");
    RingBuffer ring{256 * 1024};
    TrackClock clock;
    Pipeline p{1, 0};

    CHECK(!clock.active());
    clock.begin_track(0);
    CHECK_EQ(clock.track_seq(), 1u);
    CHECK_EQ(clock.position_ms(ring.read_position()), 0u); // pending, nothing consumed

    pump(ring, clock, p, 1u << 30); // fill the ring
    CHECK_EQ(clock.position_frames(ring.read_position()), 0u);

    std::mt19937 rng{1};
    const std::uint32_t blocks[] = {256, 512, 1024, 2048};
    for (int i = 0; i < 2000; ++i) {
        const auto r = fmod_pull(ring, blocks[rng() % 4]);
        if (r.any) {
            CHECK_EQ(r.last.tag, 1u);
            CHECK_EQ(clock.position_frames(ring.read_position()), r.last.index + 1);
        }
        if (i % 3 == 0) pump(ring, clock, p, 1u << 30);
    }
    const auto frozen = clock.position_ms(ring.read_position());
    // Game stops pulling (pause menu): producer keeps topping up, clock frozen.
    for (int i = 0; i < 50; ++i) pump(ring, clock, p, 1u << 30);
    CHECK_EQ(clock.position_ms(ring.read_position()), frozen);
    CHECK(frozen > 10'000); // ~2000 blocks of avg ~950 frames = ~40 s
}

void test_natural_boundary() {
    std::printf("natural track boundary (ring empties, prefetch promoted)\n");
    RingBuffer ring{1u << 20};
    TrackClock clock;
    Pipeline a{1, 0};
    clock.begin_track(0);
    pump(ring, clock, a, ms_to_frames(1500)); // a 1.5 s "track", fits the ring
    CHECK_EQ(a.next_index, ms_to_frames(1500));
    while (fmod_pull(ring, 1024).any) {}
    CHECK_EQ(clock.position_frames(ring.read_position()), ms_to_frames(1500));

    // pump(): p->ended && readable()==0 -> promote_prefetch -> begin_track.
    clock.begin_track(0);
    CHECK_EQ(clock.track_seq(), 2u);
    CHECK_EQ(clock.position_ms(ring.read_position()), 0u);
    Pipeline b{2, 0};
    pump(ring, clock, b, 1u << 30);
    CHECK_EQ(clock.position_ms(ring.read_position()), 0u); // written, not yet pulled
    for (int i = 0; i < 100; ++i) {
        const auto r = fmod_pull(ring, 512);
        CHECK_EQ(r.last.tag, 2u);
        CHECK_EQ(clock.position_frames(ring.read_position()), r.last.index + 1);
    }
}

void test_skip_with_drain(std::uint64_t frames_written_before_drain) {
    std::printf("skip: old track in ring, %llu new frames written before drain\n",
                static_cast<unsigned long long>(frames_written_before_drain));
    RingBuffer ring{4u << 20}; // production default ring_buffer_mb = 4
    TrackClock clock;
    Pipeline a{1, 0};
    clock.begin_track(0);
    pump(ring, clock, a, 1u << 30); // ~22 s of track 1 buffered
    for (int i = 0; i < 300; ++i) fmod_pull(ring, 1024);
    CHECK_EQ(clock.position_frames(ring.read_position()), 300u * 1024u);

    // next(): new pipeline (begin_track), then the HTTP route / control loop
    // drains. The pump thread may slip writes in between (race window).
    clock.begin_track(0);
    CHECK_EQ(clock.position_ms(ring.read_position()), 0u);
    Pipeline b{2, 0};
    if (frames_written_before_drain) {
        // Ring is full of track 1; make room the way the consumer would.
        while (ring.writable() < frames_written_before_drain * 4) fmod_pull(ring, 1024);
        CHECK_EQ(clock.position_ms(ring.read_position()), 0u); // still hearing track 1
        pump(ring, clock, b, frames_written_before_drain);
    }
    ring.drain();
    // Frames of track 2 thrown away by the drain are skipped audio: the next
    // frame the game hears is index frames_written_before_drain.
    CHECK_EQ(clock.position_frames(ring.read_position()), frames_written_before_drain);
    pump(ring, clock, b, 1u << 30);
    for (int i = 0; i < 200; ++i) {
        const auto r = fmod_pull(ring, 1024);
        CHECK_EQ(r.last.tag, 2u);
        CHECK_EQ(clock.position_frames(ring.read_position()), r.last.index + 1);
    }
}

void test_old_tail_without_drain() {
    std::printf("new pipeline while the old track's tail is still in the ring (no drain)\n");
    RingBuffer ring{256 * 1024};
    TrackClock clock;
    Pipeline a{1, 0};
    clock.begin_track(0);
    pump(ring, clock, a, 20000);
    fmod_pull(ring, 4096);
    clock.begin_track(0);
    Pipeline b{2, 0};
    pump(ring, clock, b, 30000);
    int crossed = 0;
    for (int i = 0; i < 60; ++i) {
        const auto r = fmod_pull(ring, 512);
        if (!r.any) break;
        if (r.last.tag == 1) {
            // Still the old track's tail: the new track hasn't started.
            CHECK_EQ(clock.position_frames(ring.read_position()), 0u);
        } else {
            ++crossed;
            CHECK_EQ(clock.position_frames(ring.read_position()), r.last.index + 1);
        }
    }
    CHECK(crossed > 0);
}

void test_seek() {
    std::printf("seek: restart at 90 s, drain, then a second seek backwards\n");
    RingBuffer ring{4u << 20};
    TrackClock clock;
    Pipeline a{3, 0};
    clock.begin_track(0);
    pump(ring, clock, a, 1u << 30);
    for (int i = 0; i < 100; ++i) fmod_pull(ring, 1024);

    clock.begin_seek(90'000);
    CHECK_EQ(clock.track_seq(), 1u);
    CHECK_EQ(clock.seek_seq(), 1u);
    ring.drain();
    CHECK_EQ(clock.position_ms(ring.read_position()), 90'000u); // before ffmpeg delivers
    Pipeline s{3, ms_to_frames(90'000)}; // ffmpeg -ss 90: first frame is index 4'320'000
    pump(ring, clock, s, 1u << 30);
    CHECK_EQ(clock.position_ms(ring.read_position()), 90'000u);
    for (int i = 0; i < 150; ++i) {
        const auto r = fmod_pull(ring, 1024);
        CHECK_EQ(clock.position_frames(ring.read_position()), r.last.index + 1);
    }
    CHECK_EQ(clock.position_ms(ring.read_position()), 90'000u + 150u * 1024u * 1000u / 48000u);

    clock.begin_seek(12'345);
    ring.drain();
    CHECK_EQ(clock.seek_seq(), 2u);
    CHECK_EQ(clock.position_ms(ring.read_position()), 12'345u);
    Pipeline s2{3, ms_to_frames(12'345)};
    pump(ring, clock, s2, 1u << 30);
    const auto r = fmod_pull(ring, 480); // 10 ms
    CHECK_EQ(clock.position_frames(ring.read_position()), r.last.index + 1);
    CHECK_EQ(clock.position_ms(ring.read_position()), 12'355u);

    clock.clear();
    CHECK(!clock.active());
    CHECK_EQ(clock.position_ms(ring.read_position()), 0u);
}

void test_drain_is_forward_only() {
    std::printf("drain never moves the read cursor backwards\n");
    RingBuffer ring{64 * 1024};
    std::vector<std::byte> data(16 * 1024);
    ring.write(data.data(), data.size());
    ring.drain();
    const auto after = ring.read_position();
    CHECK_EQ(after, ring.write_position());
    ring.drain();
    CHECK_EQ(ring.read_position(), after);
}

// Real threads: FMOD mixer (consumer), pump (producer) and HTTP/control-loop
// (skip, seek, drain, sample) all racing. A side log maps every stream offset
// to the frame written there, so any sampled position can be checked against
// the frame just before the read cursor.
void test_threaded() {
    std::printf("threaded: mixer + pump + transport/drain + sampler racing\n");
    RingBuffer ring{256 * 1024};
    TrackClock clock;
    std::mutex clock_mu; // YouTubeMusicSource::pub_mu_
    std::mutex src_mu;   // YouTubeMusicSource::mu_ (pipeline swaps + pump)

    struct Chunk {
        unsigned gen; // pipeline generation (a seek keeps the tag, not the gen)
        std::uint64_t first_index;
        std::uint64_t frames;
    };
    std::mutex log_mu;
    std::map<std::uint64_t, Chunk> log; // stream offset -> chunk

    Pipeline cur{1, 0};
    unsigned cur_gen  = 1;
    unsigned next_tag = 2;
    {
        std::scoped_lock a{src_mu, clock_mu};
        clock.begin_track(0);
    }

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> consumed_frames{0};
    std::atomic<int> regressions{0};

    std::thread mixer{[&] {
        std::uint64_t last = 0;
        while (!stop.load()) {
            const auto pulled = fmod_pull(ring, 512);
            const auto rp     = ring.read_position();
            if (rp < last) regressions.fetch_add(1);
            last = rp;
            consumed_frames.fetch_add(pulled.frames);
            std::this_thread::yield();
        }
    }};

    std::thread producer{[&] {
        int16_t buf[1024 * 2];
        while (!stop.load()) {
            std::this_thread::yield(); // let transports take src_mu
            std::scoped_lock lk{src_mu};
            for (int k = 0; k < 4; ++k) {
                std::size_t want = std::min<std::size_t>(ring.writable(), 4096) & ~std::size_t{3};
                if (!want) break;
                const std::size_t frames = want / 4;
                for (std::size_t i = 0; i < frames; ++i) {
                    const std::uint64_t idx = cur.next_index + i;
                    buf[i * 2 + 0] = static_cast<int16_t>(static_cast<uint16_t>(idx & 0xFFFF));
                    buf[i * 2 + 1] = static_cast<int16_t>(
                        static_cast<uint16_t>((cur.tag << 8) | ((idx >> 16) & 0xFF)));
                }
                if (clock.pending()) {
                    std::scoped_lock pl{clock_mu};
                    clock.before_write(ring.write_position());
                }
                {
                    std::scoped_lock ll{log_mu};
                    log[ring.write_position()] = Chunk{cur_gen, cur.next_index, frames};
                }
                ring.write(buf, want);
                cur.next_index += frames;
            }
        }
    }};

    std::mt19937 rng{7};
    int samples = 0, transports = 0;
    // Run until enough racing has happened (bounded by a generous timeout).
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < deadline && (samples < 20000 || transports < 1000)) {
        // Sampler (GET /api/lyrics-bridge): position vs the frame before the cursor.
        {
            std::scoped_lock pl{clock_mu};
            const auto rp  = ring.read_position();
            const auto pos = clock.position_frames(rp);
            if (rp > 0 && clock.active()) {
                std::scoped_lock ll{log_mu};
                auto it = log.upper_bound(rp - 1);
                if (it != log.begin()) {
                    --it;
                    const auto off = rp - 1 - it->first;
                    if (off < it->second.frames * 4) {
                        const unsigned gen      = it->second.gen;
                        const std::uint64_t idx = it->second.first_index + off / 4;
                        ++samples;
                        if (gen == cur_gen && !clock.pending()) {
                            CHECK_EQ(pos, idx + 1);
                        } else {
                            // Cursor still in the previous pipeline's bytes.
                            CHECK_EQ(pos, clock.base_ms() * 48u);
                        }
                    }
                    // Keep the side log bounded.
                    if (rp > (2u << 20)) log.erase(log.begin(), log.lower_bound(rp - (2u << 20)));
                }
            }
        }
        // Transport (next / seek), then drain, like the HTTP route.
        if (rng() % 8 == 0) {
            {
                std::scoped_lock lk{src_mu};
                std::scoped_lock pl{clock_mu};
                ++cur_gen;
                if (rng() % 2) {
                    cur = Pipeline{next_tag++ % 200 + 1, 0};
                    clock.begin_track(0);
                } else {
                    const std::uint64_t ms = rng() % 200'000;
                    cur                    = Pipeline{cur.tag, ms_to_frames(ms)};
                    clock.begin_seek(ms);
                }
            }
            if (rng() % 4) ring.drain(); // sometimes no drain (old tail plays out)
            ++transports;
        }
        // ~100 us busy wait (sleep_for granularity on Windows is ~1-15 ms).
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(100);
        while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
    }
    stop.store(true);
    mixer.join();
    producer.join();
    std::printf("  %d samples, %d transports, %llu frames pulled\n", samples, transports,
                static_cast<unsigned long long>(consumed_frames.load()));
    CHECK(samples >= 20000);
    CHECK(transports >= 1000);
    CHECK_EQ(regressions.load(), 0);
}

} // namespace

int main() {
    test_steady_and_stall();
    test_natural_boundary();
    test_skip_with_drain(0);
    test_skip_with_drain(1024);
    test_skip_with_drain(48000);
    test_old_tail_without_drain();
    test_seek();
    test_drain_is_forward_only();
    test_threaded();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

#pragma once

#include "fh6/fmod/pe_image.hpp"
#include "fh6/fmod/radio_discovery.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>

namespace fh6 {
class AudioSourceManager;
} // namespace fh6

namespace fh6::fmod_bridge {

enum class DSPMode : uint32_t { off = 0, passthrough = 1, silence = 2, pcm = 3 };

// FMOD trampolines resolved from the game image (stdcall, C linkage).
struct FMODFns {
    using SystemCreateDSP_t = uint32_t (*)(void* system, const void* desc, void** out);
    using DSPRelease_t      = uint32_t (*)(void* dsp);

    using ChannelControlAddDSP_t = uint32_t (*)(uint64_t channel_handle, int32_t index, void* dsp);
    using ChannelControlRemDSP_t = uint32_t (*)(uint64_t channel_handle, void* dsp);

    using HandleResolver_t = uint32_t (*)(uint32_t handle, void** out_inst, uint64_t* out_kind);
    // Handle::unlock. Must pair every open or the handle table leaks a
    // slot and the game thread eventually freezes contending on it.
    using HandleUnlock_t = uint32_t (*)(uint64_t lock_state);

    SystemCreateDSP_t system_create_dsp            = nullptr;
    DSPRelease_t dsp_release                       = nullptr;
    ChannelControlAddDSP_t channel_control_add_dsp = nullptr;
    ChannelControlRemDSP_t channel_control_rem_dsp = nullptr;
    HandleResolver_t handle_resolver               = nullptr;
    HandleUnlock_t handle_unlock                   = nullptr;

    // Game module base, kept so the bridge can re-scan for createDSP at
    // install time if the LEA wasn't resident at DLL load.
    std::byte* host_base = nullptr;

    // system_create_dsp is lazy-resolved on first install. handle_unlock is
    // best-effort: install proceeds without it (missing unlock just leaks
    // resolver slots).
    bool ready() const noexcept {
        return host_base && dsp_release && channel_control_add_dsp && channel_control_rem_dsp &&
               handle_resolver;
    }
};

bool resolve_fmod_signatures(const PEImage& img, FMODFns& out) noexcept;

// Holds the FMOD DSP handle and the read callback that feeds PCM from the
// AudioSourceManager's ring buffer into FMOD's mixer. Pinned as a global so
// the C-linkage callback can find it.
class DSPBridge {
public:
    DSPBridge(AudioSourceManager& mgr, const FMODFns& fns);
    ~DSPBridge();

    DSPBridge(const DSPBridge&)            = delete;
    DSPBridge& operator=(const DSPBridge&) = delete;

    void set_target(const RadioInstance& inst, void* fmod_system) noexcept;

    // Re-attach if the game stored a new channel handle on the RadioStream
    // (station changed, race ended, etc.). Cheap to call every tick.
    void retarget_if_needed() noexcept;

    // True when `radio_stream`+0x20 holds a live, resolvable FMOD channel
    // handle. Lets the control loop prefer the instance actually carrying
    // audio when several share the placeholder SoundName.
    bool channel_handle_alive(std::byte* radio_stream) const noexcept {
        return read_live_handle(radio_stream) != 0;
    }

    DSPMode mode() const noexcept { return mode_.load(std::memory_order_acquire); }
    void set_mode(DSPMode m) noexcept;

    // [0, 1]. Pure linear multiplier on the S16->float conversion; 1.0 is
    // unity (bit-perfect).
    float gain() const noexcept { return gain_.load(std::memory_order_acquire); }
    void set_gain(float g) noexcept { gain_.store(g, std::memory_order_release); }

    bool force_stereo_audio() const noexcept {
        return force_stereo_audio_.load(std::memory_order_acquire);
    }
    // Only steers the read callback's channel count (1 = mono, 2 = stereo);
    // FMOD re-queries *out_channels every callback, so no channel-mode touch.
    void set_force_stereo_audio(bool v) noexcept {
        force_stereo_audio_.store(v, std::memory_order_release);
    }

    uint64_t underruns() const noexcept { return underruns_.load(std::memory_order_relaxed); }
    uint64_t call_count() const noexcept { return calls_.load(std::memory_order_relaxed); }
    uint32_t last_buffer_len() const noexcept { return last_len_.load(std::memory_order_relaxed); }
    uint32_t last_out_channels() const noexcept {
        return last_out_ch_.load(std::memory_order_relaxed);
    }

    AudioSourceManager& manager() noexcept { return mgr_; }

    // Lyrics bridge "on air": the game is selecting our station and FMOD's
    // mixer invoked the PCM read callback within `window`. The control loop
    // feeds station_selected from the game-state probe each tick.
    void set_station_selected(bool v) noexcept {
        station_selected_.store(v, std::memory_order_relaxed);
    }
    bool station_selected() const noexcept {
        return station_selected_.load(std::memory_order_relaxed);
    }
    // Milliseconds since the mixer last pulled in PCM mode; -1 if never.
    int64_t ms_since_last_pull() const noexcept {
        const int64_t last = last_pull_ms_.load(std::memory_order_relaxed);
        if (last < 0) return -1;
        return steady_ms() - last;
    }
    bool on_air(int64_t window_ms = 500) const noexcept {
        if (mode() != DSPMode::pcm || !station_selected()) return false;
        const int64_t age = ms_since_last_pull();
        return age >= 0 && age <= window_ms;
    }

    static uint32_t __stdcall read_callback(void* dsp_state, float* in_buf, float* out_buf,
                                            uint32_t length, int32_t in_channels,
                                            int32_t* out_channels);

private:
    // True if the resolver accepts the handle (the channel is still live).
    bool validate_handle(uint32_t handle) const noexcept;
    // Returns the live channel handle at radio_stream+0x20, or 0 if absent
    // or dead, validating it through the resolver.
    uint32_t read_live_handle(std::byte* radio_stream) const noexcept;
    void release_current_dsp_locked() noexcept;

    static int64_t steady_ms() noexcept {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    void install_dsp_locked(uint32_t handle) noexcept;

    AudioSourceManager& mgr_;
    FMODFns fns_;

    void* fmod_system_ = nullptr;
    void* current_dsp_ = nullptr;
    // Channel handle the DSP is installed on. Mutated from the control-loop
    // thread via install/release/retarget; read from the same thread.
    std::atomic<uint32_t> current_handle_{0};
    mutable uint32_t last_bad_handle_ =
        0; // suppress repeated rc=3 / SEH warnings for the same handle
    std::byte* radio_stream_ = nullptr;

    std::atomic<DSPMode> mode_{DSPMode::pcm};
    std::atomic<float> gain_{1.0f};
    std::atomic<bool> force_stereo_audio_{false};

    std::atomic<uint64_t> underruns_{0};
    std::atomic<uint64_t> calls_{0};
    std::atomic<uint32_t> last_len_{0};
    std::atomic<uint32_t> last_out_ch_{0};
    std::atomic<int64_t> last_pull_ms_{-1}; // steady_clock ms, PCM-mode callbacks only
    std::atomic<bool> station_selected_{false};
};

} // namespace fh6::fmod_bridge

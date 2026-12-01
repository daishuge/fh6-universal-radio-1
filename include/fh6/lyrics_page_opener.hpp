#pragma once

// Opens the lyrics/player page (an Edge app window) once per game session,
// the first time the YouTube Music source goes on air. Starts the lyrics
// service first when its port is closed. Runs on its own thread with bounded
// waits, so neither the audio path nor the HTTP thread ever waits on it.

#include "fh6/config.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace fh6 {

class AudioSourceManager;
namespace fmod_bridge {
class DSPBridge;
} // namespace fmod_bridge

class LyricsPageOpener {
public:
    // `config` is read when the trigger fires, so edits made before the
    // first on-air moment apply.
    LyricsPageOpener(AudioSourceManager& mgr, fmod_bridge::DSPBridge& bridge,
                     std::function<LyricsPageConfig()> config);
    ~LyricsPageOpener();

    LyricsPageOpener(const LyricsPageOpener&)            = delete;
    LyricsPageOpener& operator=(const LyricsPageOpener&) = delete;

    // Helpers, exposed for reuse/tests.
    static bool tcp_port_open(std::uint16_t port, int timeout_ms);
    // Player pages this PC already has open, as counted by the lyrics service
    // (GET /api/fh6/page-clients); -1 when it cannot be asked.
    static int local_page_clients(std::uint16_t port, int timeout_ms);
    static std::uint16_t port_from_url(const std::string& url, std::uint16_t fallback);

private:
    void thread_main();
    void open_page(const LyricsPageConfig& cfg);
    bool wait_or_stop(int ms); // true if asked to stop

    AudioSourceManager& mgr_;
    fmod_bridge::DSPBridge& bridge_;
    std::function<LyricsPageConfig()> config_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{false};
    std::thread thr_;
};

} // namespace fh6

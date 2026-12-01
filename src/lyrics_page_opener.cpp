#include "fh6/lyrics_page_opener.hpp"
#include "fh6/audio_source_manager.hpp"
#include "fh6/fmod/dsp_bridge.hpp"
#include "fh6/log.hpp"
#include "fh6/subprocess.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <vector>
#include <cwchar>
#include <filesystem>
#include <string_view>

namespace fh6 {

namespace {

std::wstring find_edge() {
    // App Paths is what `start msedge` uses; then the default install dirs.
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        wchar_t buf[MAX_PATH * 2];
        DWORD size = sizeof(buf);
        if (RegGetValueW(root, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\msedge.exe",
                         nullptr, RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS) {
            std::wstring p{buf};
            std::error_code ec;
            if (!p.empty() && std::filesystem::exists(p, ec)) return p;
        }
    }
    for (const wchar_t* var : {L"ProgramFiles(x86)", L"ProgramFiles", L"LOCALAPPDATA"}) {
        wchar_t base[MAX_PATH];
        const DWORD n = GetEnvironmentVariableW(var, base, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) continue;
        std::filesystem::path p = std::filesystem::path{base} / L"Microsoft" / L"Edge" /
                                  L"Application" / L"msedge.exe";
        std::error_code ec;
        if (std::filesystem::exists(p, ec)) return p.wstring();
    }
    return {};
}

// Start a process outside our job (so it outlives the game) without
// inheriting any of the game's handles. Returns false on failure.
bool launch_detached(const std::wstring& cmd, WORD show, bool no_window) {
    STARTUPINFOW si{};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESHOWWINDOW;
    si.wShowWindow = show;
    PROCESS_INFORMATION pi{};
    DWORD flags = CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT;
    if (no_window) flags |= CREATE_NO_WINDOW;
    for (int attempt = 0; attempt < 2; ++attempt) {
        // Breakaway first; a job that forbids it answers ACCESS_DENIED.
        const DWORD f    = attempt == 0 ? (flags | CREATE_BREAKAWAY_FROM_JOB) : flags;
        std::wstring mut = cmd;
        if (CreateProcessW(nullptr, mut.data(), nullptr, nullptr, FALSE, f, nullptr,
                           subprocess::safe_spawn_cwd(), &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return true;
        }
        if (GetLastError() != ERROR_ACCESS_DENIED) break;
    }
    log::warn("[page] launch failed ({}): {}", GetLastError(), subprocess::narrow(cmd));
    return false;
}

bool is_edge_window(HWND h) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!pid || pid == GetCurrentProcessId()) return false;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    wchar_t buf[MAX_PATH * 2];
    DWORD n       = static_cast<DWORD>(std::size(buf));
    const bool ok = QueryFullProcessImageNameW(p, 0, buf, &n) != 0;
    CloseHandle(p);
    if (!ok) return false;
    const std::wstring_view path{buf, n};
    const auto slash = path.find_last_of(L"\\/");
    const auto file  = slash == std::wstring_view::npos ? path : path.substr(slash + 1);
    return _wcsicmp(std::wstring{file}.c_str(), L"msedge.exe") == 0;
}

// The game is our own process; while its window was foreground we may hand
// the foreground back. AttachThreadInput covers the case where Windows has
// already given the activation to Edge.
void bring_back(HWND game) {
    if (SetForegroundWindow(game)) return;
    const DWORD fg_tid = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    const DWORD me     = GetCurrentThreadId();
    if (fg_tid && fg_tid != me && AttachThreadInput(me, fg_tid, TRUE)) {
        SetForegroundWindow(game);
        BringWindowToTop(game);
        AttachThreadInput(me, fg_tid, FALSE);
    }
}

struct EdgeWindows {
    std::vector<HWND> list;
};

BOOL CALLBACK collect_edge(HWND h, LPARAM lp) {
    if (IsWindowVisible(h) && !GetWindow(h, GW_OWNER) && is_edge_window(h))
        reinterpret_cast<EdgeWindows*>(lp)->list.push_back(h);
    return TRUE;
}

std::vector<HWND> visible_edge_windows() {
    EdgeWindows w;
    EnumWindows(collect_edge, reinterpret_cast<LPARAM>(&w));
    return w.list;
}

struct MonitorPick {
    HMONITOR avoid = nullptr;
    HMONITOR found = nullptr;
};

BOOL CALLBACK pick_other_monitor(HMONITOR m, HDC, LPRECT, LPARAM lp) {
    auto* p = reinterpret_cast<MonitorPick*>(lp);
    if (m != p->avoid && !p->found) p->found = m;
    return TRUE;
}

// Keep the page out of the game's way without activating it: on a
// multi-monitor setup it fills a monitor the game is not on; with a single
// monitor it goes to the bottom of the z-order (behind the game).
// Edge keeps placing a fresh --app window for a moment after it appears
// (observed: it ended minimised at -48000,-48000 after an early move), so the
// caller re-applies this every tick until the window holds still.
// Returns true when the window already sat where it belongs.
bool park_page_window(HWND page, HWND game, bool log_it) {
    if (IsIconic(page)) ShowWindow(page, SW_SHOWNOACTIVATE);
    MonitorPick pick;
    pick.avoid = MonitorFromWindow(game ? game : page, MONITOR_DEFAULTTONEAREST);
    EnumDisplayMonitors(nullptr, nullptr, pick_other_monitor, reinterpret_cast<LPARAM>(&pick));
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (pick.found && GetMonitorInfoW(pick.found, &mi)) {
        // Fill the other monitor's work area. Not SW_MAXIMIZE: every
        // maximise show-command activates the window.
        const RECT& r = mi.rcWork;
        RECT cur{};
        GetWindowRect(page, &cur);
        if (EqualRect(&cur, &r)) return true;
        SetWindowPos(page, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        if (log_it) log::info("[page] moved the page window to another monitor");
        return false;
    }
    SetWindowPos(page, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (log_it) log::info("[page] single monitor: page window sent behind the game");
    return false;
}

} // namespace

LyricsPageOpener::LyricsPageOpener(AudioSourceManager& mgr, fmod_bridge::DSPBridge& bridge,
                                   std::function<LyricsPageConfig()> config)
    : mgr_{mgr}, bridge_{bridge}, config_{std::move(config)} {
    thr_ = std::thread{[this] { thread_main(); }};
}

LyricsPageOpener::~LyricsPageOpener() {
    stop_.store(true, std::memory_order_release);
    cv_.notify_all();
    if (thr_.joinable()) thr_.join();
}

bool LyricsPageOpener::wait_or_stop(int ms) {
    std::unique_lock lk{mu_};
    return cv_.wait_for(lk, std::chrono::milliseconds{ms},
                        [this] { return stop_.load(std::memory_order_acquire); });
}

std::uint16_t LyricsPageOpener::port_from_url(const std::string& url, std::uint16_t fallback) {
    auto p = url.find("://");
    std::string_view rest{url};
    if (p != std::string::npos) rest.remove_prefix(p + 3);
    rest = rest.substr(0, rest.find_first_of("/?#"));
    if (const auto at = rest.rfind('@'); at != std::string_view::npos) rest.remove_prefix(at + 1);
    const auto colon = rest.rfind(':');
    if (colon == std::string_view::npos || (rest.front() == '[' && rest.find(']') > colon))
        return fallback;
    unsigned v = 0;
    std::size_t digits = 0;
    for (char c : rest.substr(colon + 1)) {
        if (c < '0' || c > '9' || ++digits > 5) return fallback;
        v = v * 10 + static_cast<unsigned>(c - '0');
    }
    return (digits && v > 0 && v < 65536) ? static_cast<std::uint16_t>(v) : fallback;
}

bool LyricsPageOpener::tcp_port_open(std::uint16_t port, int timeout_ms) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0);
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port   = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    bool open = false;
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
        open = true;
    } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set w, e;
        FD_ZERO(&w);
        FD_ZERO(&e);
        FD_SET(s, &w);
        FD_SET(s, &e);
        timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        if (select(0, nullptr, &w, &e, &tv) > 0 && FD_ISSET(s, &w)) {
            int err = 0;
            int len = sizeof(err);
            getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
            open = err == 0;
        }
    }
    closesocket(s);
    return open;
}

void LyricsPageOpener::thread_main() {
    WSADATA wsa;
    const bool wsa_ok = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    while (!wait_or_stop(500)) {
        auto* a = mgr_.active();
        if (!a || a->name() != "youtube_music" || !bridge_.on_air() ||
            a->playback_state() != PlaybackState::playing)
            continue;
        const auto cfg = config_ ? config_() : LyricsPageConfig{};
        if (!cfg.auto_open || cfg.url.empty()) continue; // may be enabled later this session
        open_page(cfg);
        break; // once per game session
    }
    if (wsa_ok) WSACleanup();
}

void LyricsPageOpener::open_page(const LyricsPageConfig& cfg) {
    const auto port = port_from_url(cfg.url, 3022);
    if (!tcp_port_open(port, 500)) {
        if (!cfg.server_start_cmd.empty()) {
            log::info("[page] port {} closed; starting the lyrics service", port);
            launch_detached(subprocess::widen(cfg.server_start_cmd), SW_HIDE, true);
            bool up = false;
            for (int i = 0; i < 60 && !up; ++i) { // 15 s
                if (wait_or_stop(250)) return;
                up = tcp_port_open(port, 250);
            }
            if (!up) log::warn("[page] port {} still closed after 15 s; opening the page anyway", port);
        } else {
            log::warn("[page] port {} closed and no server_start_cmd; opening the page anyway", port);
        }
    }
    if (stop_.load(std::memory_order_acquire)) return;

    const std::wstring edge = find_edge();
    if (edge.empty()) {
        log::warn("[page] msedge.exe not found; not opening {}", cfg.url);
        return;
    }

    // Only steer the foreground if the game owns it right now; if the user
    // is in another window, leave their focus alone.
    HWND fg       = GetForegroundWindow();
    DWORD fg_pid  = 0;
    if (fg) GetWindowThreadProcessId(fg, &fg_pid);
    HWND game     = (fg && fg_pid == GetCurrentProcessId()) ? GetAncestor(fg, GA_ROOTOWNER) : nullptr;
    const bool locked = game && LockSetForegroundWindow(LSFW_LOCK);

    const auto before = visible_edge_windows();
    const std::wstring cmd = subprocess::quote(edge) + L" " +
                             subprocess::quote(L"--app=" + subprocess::widen(cfg.url));
    const bool launched = launch_detached(cmd, SW_SHOWNOACTIVATE, false);
    int restored        = 0;
    HWND page           = nullptr;
    if (launched) {
        // Edge may still activate its window a few seconds later (cold start).
        for (int i = 0; i < 80; ++i) {
            if (wait_or_stop(100)) break;
            if (!page) {
                for (HWND h : visible_edge_windows()) {
                    if (std::find(before.begin(), before.end(), h) == before.end()) {
                        page = h;
                        park_page_window(page, game, true);
                        break;
                    }
                }
            } else if (IsWindow(page)) {
                park_page_window(page, game, false); // re-apply while Edge settles
            }
            if (!game) continue;
            HWND cur = GetForegroundWindow();
            if (cur && cur != game && is_edge_window(cur)) {
                bring_back(game);
                ++restored;
            }
        }
    }
    if (locked) LockSetForegroundWindow(LSFW_UNLOCK);
    if (launched)
        log::info("[page] opened {} in an Edge app window (game {}foreground, refocused {}x)", cfg.url,
                  game ? "" : "not ", restored);
}

} // namespace fh6

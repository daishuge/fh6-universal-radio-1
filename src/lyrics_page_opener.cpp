#include "fh6/lyrics_page_opener.hpp"
#include "fh6/audio_source_manager.hpp"
#include "fh6/fmod/dsp_bridge.hpp"
#include "fh6/log.hpp"
#include "fh6/subprocess.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
// WIN32_LEAN_AND_MEAN leaves OLE out of windows.h; shlobj.h pulls it in and
// must come before exdisp.h.
#include <ole2.h>
#include <shlobj.h>
#include <exdisp.h>
#include <oleauto.h>
#include <servprov.h>
#include <shldisp.h>
#include <shlguid.h>

#include <algorithm>
#include <chrono>
#include <utility>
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

// Steam tracks a game through a job object that every child of the game
// process lands in, and breakaway from it is refused. Anything we start
// directly therefore counts as "the game": Steam keeps showing it as running
// after the game exits and kills it on the next launch (observed with Edge).
// Asking the desktop shell to start the program makes explorer.exe its
// parent, exactly as if the user had launched it, outside the game's job.
// See "How can I launch an unelevated process from my elevated process"
// (Raymond Chen) for the ShellWindows -> IShellDispatch2 walk.
template <class T> struct ComPtr {
    T* p = nullptr;
    ~ComPtr() { if (p) p->Release(); }
    T** put() { return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

bool shell_execute_via_explorer(const std::wstring& file, const std::wstring& args, int show) {
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool ok            = false;
    {
        ComPtr<IShellWindows> windows;
        ComPtr<IDispatch> desktop_disp;
        ComPtr<IServiceProvider> sp;
        ComPtr<IShellBrowser> browser;
        ComPtr<IShellView> view;
        ComPtr<IDispatch> view_disp;
        ComPtr<IShellFolderViewDual> folder_view;
        ComPtr<IDispatch> app_disp;
        ComPtr<IShellDispatch2> shell;
        VARIANT loc;
        VariantInit(&loc);
        loc.vt   = VT_I4;
        loc.lVal = CSIDL_DESKTOP;
        VARIANT empty;
        VariantInit(&empty);
        long hwnd = 0;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER,
                                       IID_PPV_ARGS(windows.put()))) &&
            windows->FindWindowSW(&loc, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH,
                                  desktop_disp.put()) == S_OK &&
            desktop_disp &&
            SUCCEEDED(desktop_disp->QueryInterface(IID_PPV_ARGS(sp.put()))) &&
            SUCCEEDED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(browser.put()))) &&
            SUCCEEDED(browser->QueryActiveShellView(view.put())) &&
            SUCCEEDED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(view_disp.put()))) &&
            SUCCEEDED(view_disp->QueryInterface(IID_PPV_ARGS(folder_view.put()))) &&
            SUCCEEDED(folder_view->get_Application(app_disp.put())) &&
            SUCCEEDED(app_disp->QueryInterface(IID_PPV_ARGS(shell.put())))) {
            BSTR b_file = SysAllocString(file.c_str());
            VARIANT v_args, v_dir, v_op, v_show;
            VariantInit(&v_args);
            VariantInit(&v_dir);
            VariantInit(&v_op);
            VariantInit(&v_show);
            v_args.vt      = VT_BSTR;
            v_args.bstrVal = SysAllocString(args.c_str());
            v_dir.vt       = VT_BSTR;
            v_dir.bstrVal  = SysAllocString(L"");
            v_op.vt        = VT_BSTR;
            v_op.bstrVal   = SysAllocString(L"open");
            v_show.vt      = VT_I4;
            v_show.lVal    = show;
            ok = b_file && SUCCEEDED(shell->ShellExecute(b_file, v_args, v_dir, v_op, v_show));
            SysFreeString(b_file);
            VariantClear(&v_args);
            VariantClear(&v_dir);
            VariantClear(&v_op);
        }
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return ok;
}

// Split "exe args..." the way CreateProcess would read it: a quoted or bare
// first token, the rest verbatim.
std::pair<std::wstring, std::wstring> split_command(const std::wstring& cmd) {
    std::size_t i = 0;
    while (i < cmd.size() && iswspace(cmd[i])) ++i;
    std::wstring exe;
    if (i < cmd.size() && cmd[i] == L'"') {
        const auto end = cmd.find(L'"', i + 1);
        exe = cmd.substr(i + 1, end == std::wstring::npos ? std::wstring::npos : end - i - 1);
        i   = end == std::wstring::npos ? cmd.size() : end + 1;
    } else {
        const auto start = i;
        while (i < cmd.size() && !iswspace(cmd[i])) ++i;
        exe = cmd.substr(start, i - start);
    }
    while (i < cmd.size() && iswspace(cmd[i])) ++i;
    return {exe, cmd.substr(i)};
}

// Prefer the shell; fall back to a direct (job-bound) launch so the page
// still opens if explorer is not running.
bool launch_outside_game(const std::wstring& cmd, WORD show, bool no_window) {
    const auto [exe, args] = split_command(cmd);
    if (!exe.empty() && shell_execute_via_explorer(exe, args, show)) return true;
    log::warn("[page] shell launch unavailable; starting directly (Steam will count it as part "
              "of the game): {}", subprocess::narrow(cmd));
    return launch_detached(cmd, show, no_window);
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

// A normal Edge tab can arrive in a window that Edge shows on top of the
// game without activating it (observed: game still foreground, Edge window
// above it in the z-order, covering it). The user's browser window is never
// moved; instead the game, which owns the foreground, is raised back above it.
bool raise_game_over_edge(HWND game) {
    for (HWND h = GetWindow(game, GW_HWNDPREV); h; h = GetWindow(h, GW_HWNDPREV)) {
        if (IsWindowVisible(h) && !IsIconic(h) && !GetWindow(h, GW_OWNER) && is_edge_window(h)) {
            SetWindowPos(game, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            return true;
        }
    }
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

int LyricsPageOpener::local_page_clients(std::uint16_t port, int timeout_ms) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return -1;
    SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0);
    const DWORD tmo = static_cast<DWORD>(timeout_ms);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port   = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    std::string body;
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
        static constexpr char req[] =
            "GET /api/fh6/page-clients HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        if (send(s, req, static_cast<int>(sizeof(req) - 1), 0) == static_cast<int>(sizeof(req) - 1)) {
            char buf[1024];
            for (int n; body.size() < 8192 && (n = recv(s, buf, sizeof(buf), 0)) > 0;)
                body.append(buf, static_cast<std::size_t>(n));
        }
    }
    closesocket(s);
    if (body.rfind("HTTP/1.", 0) != 0 || body.find(" 200 ") == std::string::npos) return -1;
    const auto key = body.find("\"local\":");
    if (key == std::string::npos) return -1;
    int v = 0;
    bool any = false;
    for (std::size_t i = key + 8; i < body.size() && body[i] >= '0' && body[i] <= '9' && v < 10000; ++i) {
        v   = v * 10 + (body[i] - '0');
        any = true;
    }
    return any ? v : -1;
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
            launch_outside_game(subprocess::widen(cfg.server_start_cmd), SW_HIDE, true);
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

    // A player page that is still open from an earlier game session keeps its
    // event stream connected; reuse it instead of piling up another tab.
    if (const int open_pages = local_page_clients(port, 1500); open_pages > 0) {
        log::info("[page] {} player page(s) already open on this PC; not opening another",
                  open_pages);
        return;
    }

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

    // "tab" (default): hand the URL to the running Edge, which adds a normal
    // tab to the user's last-active window. That window belongs to the user,
    // so it is never moved; only the focus is handed back to the game.
    // "app": a separate --app window that is parked out of the game's way.
    const bool app_mode = cfg.open_mode == "app";
    const auto before   = visible_edge_windows();
    const std::wstring target = subprocess::widen(cfg.url);
    const std::wstring cmd    = subprocess::quote(edge) + L" " +
                             (app_mode ? subprocess::quote(L"--app=" + target)
                                       : subprocess::quote(target));
    const bool launched = launch_outside_game(cmd, SW_SHOWNOACTIVATE, false);
    int restored        = 0;
    int raised          = 0;
    HWND page           = nullptr;
    if (launched) {
        // Edge may still activate its window a few seconds later (cold start).
        for (int i = 0; i < 80; ++i) {
            if (wait_or_stop(100)) break;
            if (!app_mode) {
                if (game && IsWindow(game) && raise_game_over_edge(game)) ++raised;
            } else if (!page) {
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
        log::info("[page] opened {} in {} (game {}foreground, refocused {}x, raised {}x)",
                  cfg.url, app_mode ? "an Edge app window" : "a regular Edge tab",
                  game ? "" : "not ", restored, raised);
}

} // namespace fh6

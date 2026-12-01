// Offline stand-in for yt-dlp, used only by the host-side tests (never shipped).
// Recognises the invocations YouTubeMusicSource / YouTubeAudioCache make:
//   --flat-playlist  -> "<id>\t<title>\t<uploader>\t<duration>" lines for a
//                       fixed two-track playlist
//   --skip-download  -> title / uploader / duration / thumbnail lines
//   after_move print -> cache download: copies FAKE_YTDLP_MEDIA to the -o
//                       template (ext "webm") and prints yt-dlp's JSON line.
//                       Video id "fakeFail" (or FAKE_YTDLP_FAIL set) fails
//                       without output, like a blocked download.
//   otherwise        -> streams the file named by FAKE_YTDLP_MEDIA to stdout
// Output depends only on the arguments and the environment.

#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <string>

namespace {

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::string json_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '\\' || c == '"') o += '\\';
        o += c;
    }
    return o;
}

int fake_download() {
    int argc     = 0;
    wchar_t** av = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!av) return 4;
    std::wstring tmpl, url;
    for (int i = 1; i < argc; ++i) {
        if (std::wcscmp(av[i], L"-o") == 0 && i + 1 < argc) tmpl = av[i + 1];
        if (std::wcscmp(av[i], L"--") == 0 && i + 1 < argc) url = av[i + 1];
    }
    LocalFree(av);
    const auto v = url.find(L"v=");
    const std::wstring id = v == std::wstring::npos ? L"" : url.substr(v + 2);
    char fail[8] = {};
    if (id == L"fakeFail" || GetEnvironmentVariableA("FAKE_YTDLP_FAIL", fail, sizeof(fail))) {
        std::fputs("ERROR: [youtube] fake failure\n", stderr);
        return 1;
    }
    char slow[8] = {};
    if (GetEnvironmentVariableA("FAKE_YTDLP_SLOW", slow, sizeof(slow))) Sleep(30000);
    const auto ext_pos = tmpl.find(L"%(ext)s");
    if (tmpl.empty() || ext_pos == std::wstring::npos) return 5;
    std::wstring out = tmpl;
    out.replace(ext_pos, 7, L"webm");

    char media[1024] = {};
    if (!GetEnvironmentVariableA("FAKE_YTDLP_MEDIA", media, sizeof(media))) return 2;
    if (!CopyFileA(media, narrow(out).c_str(), FALSE)) return 3;

    const bool second = id == L"fakeVideo02";
    std::printf("{\"id\": \"%s\", \"title\": \"%s\", \"uploader\": \"Fake Uploader\", "
                "\"channel\": \"Fake Uploader\", \"duration\": 120.0, "
                "\"thumbnail\": \"https://i.ytimg.com/vi/%s/hqdefault.jpg\", \"ext\": \"webm\", "
                "\"filepath\": \"%s\"}\n",
                narrow(id).c_str(), second ? "Fake Track Two (resolved)" : "Fake Track One (resolved)",
                narrow(id).c_str(), json_escape(narrow(out)).c_str());
    std::fflush(stdout);
    return 0;
}

} // namespace

int main() {
    const std::wstring cmd = GetCommandLineW();
    auto has               = [&](const wchar_t* s) { return cmd.find(s) != std::wstring::npos; };
    _setmode(_fileno(stdout), _O_BINARY);

    if (has(L"--flat-playlist")) {
        std::fputs("fakeVideo01\tFake Track One\tFake Artist - Topic\t120\n"
                   "fakeVideo02\tFake Track Two\tNA\tNA\n",
                   stdout);
        return 0;
    }
    if (has(L"--skip-download")) {
        const bool second = has(L"fakeVideo02");
        std::fputs(second ? "Fake Track Two (resolved)\n" : "Fake Track One (resolved)\n", stdout);
        std::fputs("Fake Uploader\n120\n", stdout);
        std::fputs(second ? "https://i.ytimg.com/vi/fakeVideo02/hqdefault.jpg\n"
                          : "https://i.ytimg.com/vi/fakeVideo01/hqdefault.jpg\n",
                   stdout);
        return 0;
    }
    if (has(L"after_move:")) return fake_download();

    char media[1024] = {};
    if (!GetEnvironmentVariableA("FAKE_YTDLP_MEDIA", media, sizeof(media))) return 2;
    FILE* f = std::fopen(media, "rb");
    if (!f) return 3;
    char buf[64 * 1024];
    std::size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        if (std::fwrite(buf, 1, n, stdout) != n) break; // reader went away
    }
    std::fclose(f);
    std::fflush(stdout);
    return 0;
}

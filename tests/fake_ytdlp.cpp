// Offline stand-in for yt-dlp, used only by lyrics_bridge_e2e (never shipped).
// Recognises the three invocations YouTubeMusicSource makes:
//   --flat-playlist  -> "<id>\t<title>" lines for a fixed two-track playlist
//   --skip-download  -> title / uploader / duration / thumbnail lines
//   otherwise        -> streams the file named by FAKE_YTDLP_MEDIA to stdout
// Output depends only on the arguments and that environment variable.

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <string>

int main() {
    const std::wstring cmd = GetCommandLineW();
    auto has               = [&](const wchar_t* s) { return cmd.find(s) != std::wstring::npos; };
    _setmode(_fileno(stdout), _O_BINARY);

    if (has(L"--flat-playlist")) {
        std::fputs("fakeVideo01\tFake Track One\nfakeVideo02\tFake Track Two\n", stdout);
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

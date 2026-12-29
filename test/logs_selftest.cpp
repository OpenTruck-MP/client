// Offline test of the log bundle and uploads (docs/17) without the game, e.g. against a local copy of web/:
//   cd web; PORT=3679 DATA_DIR=<scratch> LIVE_MIN_INTERVAL_S=1 bun start
//   logs_selftest zip <data dir> <out.zip>                     bundle %LOCALAPPDATA%-style <data dir> into a zip, check redaction
//   logs_selftest report <url> <data dir> [category title note] F2 "Send logs" (no category) or "Report problem"
//   logs_selftest live <url> <data dir> <seconds>              the live upload/ping loop (fast timings: 1 s first check-in,
//                                                              4 s check-ins, 10 s between uploads); X-OT-Update is logged
// Built with OT_LOGS_SELFTEST (fast live timings). The updater runs too (an X-OT-Update starts a real check against <url>).
#include <windows.h>
#include <shellapi.h>  // CommandLineToArgvW
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <string>
#include "../src/core/net/logpack.h"
#include "../src/core/net/logsend.h"
#include "../src/core/net/update.h"
#include "../src/common/otupd.h"

static void log_line(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    putchar('\n');
    fflush(stdout);
}

static int fails;
static void expect(bool ok, const char *what) {
    printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fails++;
}

static void redaction_checks() {
    char profile[MAX_PATH] = "", user[128] = "", pc[128] = "";
    GetEnvironmentVariableA("USERPROFILE", profile, sizeof profile);
    GetEnvironmentVariableA("USERNAME", user, sizeof user);
    GetEnvironmentVariableA("COMPUTERNAME", pc, sizeof pc);
    std::string forward = profile;
    for (char &c : forward)
        if (c == '\\') c = '/';
    std::string in = std::string("path ") + profile + "\\AppData x " + forward + "/Documents user " + user + " pc " + pc +
                     " player key 0123456789abcdef. key 0123456789abcdef0 keep";
    std::string out = logpack::redact(in);
    printf("redact: %s\n     -> %s\n", in.c_str(), out.c_str());
    expect(out.find(profile) == std::string::npos && out.find(forward) == std::string::npos, "user folder removed (both slash styles)");
    expect(strlen(user) < 3 || out.find(user) == std::string::npos, "user name removed");
    expect(strlen(pc) < 3 || out.find(pc) == std::string::npos, "PC name removed");
    expect(out.find("key 0123....") != std::string::npos, "key id shortened");
    expect(out.find("key 0123456789abcdef0") != std::string::npos, "17 hex digits left alone");
}

int main(int argc, char **argv) {
    static std::string utf8_args[16];  // UTF-8 arguments (the in-game text from ImGui is UTF-8; argv is the ANSI code page)
    static char *utf8_argv[16];
    int wide_argc = 0;
    wchar_t **wide_argv = CommandLineToArgvW(GetCommandLineW(), &wide_argc);
    for (int i = 0; wide_argv && i < wide_argc && i < 16; i++) {
        char utf8[4096];
        WideCharToMultiByte(CP_UTF8, 0, wide_argv[i], -1, utf8, sizeof utf8, nullptr, nullptr);
        utf8_args[i] = utf8;
        utf8_argv[i] = &utf8_args[i][0];
    }
    if (wide_argv && wide_argc == argc && argc <= 16) argv = utf8_argv;
    if (argc < 3) {
        printf("usage: logs_selftest zip <data dir> <out.zip> | report <url> <data dir> [category title note] | live <url> <data dir> <s>\n");
        return 2;
    }
    const char *mode = argv[1];
    if (!strcmp(mode, "zip") && argc >= 4) {
        static char dir[MAX_PATH];
        snprintf(dir, sizeof dir, "%s\\", argv[2]);
        redaction_checks();
        std::string big;  // deflate round trip is checked by the reader (python zipfile / Expand-Archive); here: size sanity
        for (int i = 0; i < 20000; i++) big += "12:00:00.000 [core] some repeated log line number " + std::to_string(i % 50) + "\r\n";
        std::string packed = logpack::deflate_fixed((const uint8_t *)big.data(), big.size());
        printf("deflate: %zu -> %zu bytes\n", big.size(), packed.size());
        expect(packed.size() < big.size() / 4, "deflate shrinks a log at least 4x");
        logpack::bundle first;
        ULONGLONG started = GetTickCount64();
        logpack::collect(dir, &first);
        printf("bundle: %s, %zu bytes, %llu ms\n", first.summary, first.zip.size(), GetTickCount64() - started);
        logpack::bundle second;
        logpack::collect(dir, &second);
        expect(!memcmp(first.hash, second.hash, 32), "same logs = same hash");
        expect(otupd::write_file(argv[3], first.zip), "zip written");
        return fails ? 1 : 0;
    }
    if (argc < 4) return 2;
    static char dir[MAX_PATH];
    snprintf(dir, sizeof dir, "%s\\", argv[3]);
    CreateDirectoryA(argv[3], nullptr);
    char core[MAX_PATH + 8];
    snprintf(core, sizeof core, "%score", dir);
    CreateDirectoryA(core, nullptr);
    ot_host host = {sizeof host, OT_API_VERSION, log_line, dir};
    upd::configure(argv[2], false);
    upd::init(&host);
    if (!strcmp(mode, "report")) {
        logsend::configure(argv[2], false, "selftest \xc3\xa9", "0123456789abcdef");
        logsend::init(&host);
        bool is_report = argc >= 7;
        bool logs = !GetEnvironmentVariableA("OT_NOLOGS", nullptr, 0);  // OT_NOLOGS=1: a report without logs (text body)
        expect(logsend::send(is_report ? argv[4] : nullptr, is_report ? argv[5] : nullptr, is_report ? argv[6] : nullptr, logs),
               "send started");
        logsend::report_state report = {};
        for (int i = 0; i < 300; i++) {
            Sleep(100);
            logsend::report_status(&report);
            if (report.state == logsend::S_SENT || report.state == logsend::S_FAILED) break;
        }
        printf("result: %s\n", report.text);
        expect(report.state == logsend::S_SENT, "report sent");
    } else if (!strcmp(mode, "live") && argc >= 5) {
        logsend::configure(argv[2], true, "selftest-live", "0123456789abcdef");
        logsend::init(&host);
        double secs = atof(argv[4]);
        char status[200], last[200] = "";
        for (ULONGLONG started = GetTickCount64(); GetTickCount64() - started < secs * 1000;) {
            Sleep(250);
            upd::tick(false);
            logsend::live_status(status, sizeof status);
            if (strcmp(status, last)) {
                printf("live: %s\n", status);
                snprintf(last, sizeof last, "%s", status);
            }
        }
    } else {
        return 2;
    }
    logsend::shutdown();
    upd::shutdown();
    return fails ? 1 : 0;
}

// Offline test of the self-updater (docs/16) against an update folder served over HTTP, without the game:
//   python -m http.server 8765 -d build\alpha\site      then
//   build\client\Release\update_selftest.exe http://127.0.0.1:8765/ <scratch data dir> [api]
// Runs one check with install on, then the "off a server" tick, and prints what happened. The plugin isn't loaded here, so
// only the core is updated (into <data dir>\core\opentruck_core.dll). Built with OT_UPDATE_ALLOW_DIRTY.
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include "../src/core/net/update.h"

static void log_line(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    putchar('\n');
}

int main(int argc, char **argv) {
    if (argc < 3) {
        printf("usage: update_selftest <update url> <data dir> [api]\n");
        return 2;
    }
    static char dir[MAX_PATH];
    snprintf(dir, sizeof dir, "%s\\", argv[2]);
    char core[MAX_PATH + 32];
    snprintf(core, sizeof core, "%score", dir);
    CreateDirectoryA(argv[2], nullptr);
    CreateDirectoryA(core, nullptr);
    ot_host host = {sizeof host, argc > 3 ? (uint32_t)atoi(argv[3]) : OT_API_VERSION, log_line, dir};
    upd::configure(argv[1], true);
    upd::init(&host);
    upd::command("check");
    char status[200] = "";
    for (int i = 0; i < 300; i++) {  // 30 s
        Sleep(100);
        upd::status(status, sizeof status);
        if (strstr(status, "downloaded") || strstr(status, "up to date") || strstr(status, "failed") || strstr(status, "rejected") ||
            strstr(status, "installed") || strstr(status, "reinstall") || strstr(status, "can't")) break;
    }
    upd::tick(false);
    upd::status(status, sizeof status);
    upd::shutdown();
    printf("final: %s\n", status);
    return 0;
}

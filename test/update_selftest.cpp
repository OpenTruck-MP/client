// Offline test of the self-updater (docs/16) against an update folder served over HTTP, without the game:
//   python -m http.server 8765 -d build\alpha\site      then
//   build\client\Release\update_selftest.exe http://127.0.0.1:8765/ <scratch data dir> [api]
// Runs one check with install on, then the "off a server" tick, and prints what happened. The plugin isn't loaded here, so
// only the core is updated (into <data dir>\core\opentruck_core.dll). Built with OT_UPDATE_ALLOW_DIRTY.
// Without [api] it then tests a player who is on a server the whole time, in folders of their own under <data dir>: the core
// waits, goes in at the next start (otupd::install_staged) or with `update install`, and a changed one is refused.
// test/update_test.py runs it with sites and a throwaway key it makes itself, and then:
//   update_selftest.exe --downgrade <url> <scratch data dir>    <url> has the folders new/, middle/, before/ and none/
// Exit code 0 = all passed.
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <string>
#include "../src/core/net/update.h"
#include "../src/common/otupd.h"

static int g_failed;
static std::string g_log;
static void log_line(const char *fmt, ...) {
    char text[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    puts(text);
    g_log += std::string(text) + "\n";
}
static void expect(bool ok, const char *what) {
    printf("  %s: %s\n", ok ? "ok" : "FAILED", what);
    if (!ok) g_failed++;
}
static bool exists(const std::string &path) { return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

static std::string wait_result() {
    char status[200] = "";
    for (int i = 0; i < 300; i++) {  // 30 s
        Sleep(100);
        upd::status(status, sizeof status);
        for (const char *done : {"downloaded", "up to date", "failed", "rejected", "installed", "reinstall", "can't"})
            if (strstr(status, done)) return status;
    }
    return status;
}

struct session {  // one game start: an empty "old" core unless there is one already
    std::string dir, core, staged, manifest;
    ot_host host;
    session(const std::string &data_dir) : dir(data_dir + "\\") {
        core = dir + "core\\opentruck_core.dll";
        staged = dir + "update\\opentruck_core.dll";
        manifest = dir + "update\\manifest.txt";
        CreateDirectoryA(data_dir.c_str(), nullptr);
        CreateDirectoryA((dir + "core").c_str(), nullptr);
        otupd::remove_staged(dir.c_str());
        otupd::write_file(core.c_str(), "old");
        host = {sizeof host, OT_API_VERSION, log_line, dir.c_str()};
    }
    void start(const std::string &url, bool autoinstall = true) {
        g_log.clear();
        upd::configure(url.c_str(), autoinstall);
        upd::init(&host);
    }
    void stop() {
        upd::shutdown();
        upd::configure("", true);  // forget the state, a new game process has none
    }
    bool old_core() const {
        std::string data;
        return otupd::read_file(core.c_str(), &data) && data == "old";
    }
    otupd::staged_result next_start(const char *release_core = "") {
        char text[300] = "";
        otupd::staged_result result = otupd::install_staged(dir.c_str(), OT_API_VERSION, release_core, text, sizeof text);
        printf("next start: %s\n", text);
        return result;
    }
};

static void on_server_tests(const char *url, const std::string &base) {
    session player(base + "\\on_server");
    std::string good, manifest_text;
    printf("\non a server the whole time:\n");
    player.start(url);
    upd::command("check");
    wait_result();
    upd::tick(true);
    expect(player.old_core() && exists(player.staged) && exists(player.manifest), "downloaded, waits while on the server");
    player.stop();
    otupd::read_file(player.staged.c_str(), &good);
    otupd::read_file(player.manifest.c_str(), &manifest_text);
    expect(player.next_start() == otupd::STAGED_INSTALLED && !player.old_core() && !exists(player.staged) && !exists(player.manifest),
           "the next start installs it");
    expect(player.next_start() == otupd::STAGED_NONE, "nothing left for the start after that");
    player.start(url);
    upd::command("check");
    expect(wait_result().find("up to date") != std::string::npos, "up to date after the restart");
    player.stop();

    printf("\nstaged by an older updater (no manifest):\n");
    session older(base + "\\older");
    uint8_t hash[32];
    char hex_hash[65];
    otupd::sha256(good.data(), good.size(), hash);
    for (int i = 0; i < 32; i++) snprintf(hex_hash + i * 2, 3, "%02x", hash[i]);
    CreateDirectoryA((older.dir + "update").c_str(), nullptr);
    otupd::write_file(older.staged.c_str(), good);
    expect(older.next_start(hex_hash) == otupd::STAGED_INSTALLED && !older.old_core(), "the core of this plugin's release goes in");
    otupd::write_file(older.core.c_str(), "old");
    otupd::write_file(older.staged.c_str(), good + "x");
    expect(older.next_start(hex_hash) == otupd::STAGED_REJECTED && older.old_core() && !exists(older.staged), "any other core is refused");

    printf("\nchanged files:\n");
    session changed(base + "\\changed");
    CreateDirectoryA((changed.dir + "update").c_str(), nullptr);
    otupd::write_file(changed.staged.c_str(), good + "x");
    otupd::write_file(changed.manifest.c_str(), manifest_text);
    expect(changed.next_start(hex_hash) == otupd::STAGED_REJECTED && changed.old_core(), "a changed core is refused");
    std::string forged = manifest_text;
    forged.replace(forged.find("\nbuild ") + 7, 1, "X");
    otupd::write_file(changed.staged.c_str(), good);
    otupd::write_file(changed.manifest.c_str(), forged);
    expect(changed.next_start(hex_hash) == otupd::STAGED_REJECTED && changed.old_core(), "a changed manifest is refused");

    printf("\n`update install` on a server:\n");
    session asked(base + "\\asked");
    asked.start(url);
    upd::command("check");
    wait_result();
    upd::command("install");  // already downloaded
    upd::tick(true);
    expect(!asked.old_core() && g_log.find("you asked for an update: installed") != std::string::npos, "installs a waiting core at once");
    g_log.clear();
    upd::command("install");
    for (int i = 0; i < 100 && g_log.find("you asked") == std::string::npos; i++) Sleep(100);
    expect(g_log.find("you asked for an update: already up to date") != std::string::npos, "answers when there is nothing to do");
    asked.stop();
    otupd::write_file(asked.core.c_str(), "old");
    asked.start(url);
    upd::command("install");  // not downloaded yet
    for (int i = 0; i < 300 && asked.old_core(); i++) {
        Sleep(100);
        upd::tick(true);
    }
    expect(!asked.old_core(), "downloads and installs in one go");
    otupd::write_file((asked.dir + "core\\dev").c_str(), "");
    otupd::write_file(asked.core.c_str(), "old");
    g_log.clear();
    upd::command("install");
    for (int i = 0; i < 100 && g_log.find("you asked") == std::string::npos; i++) Sleep(100);
    upd::tick(true);
    expect(asked.old_core() && g_log.find("not installing over a dev deploy") != std::string::npos, "says why it won't (dev deploy)");
    DeleteFileA((asked.dir + "core\\dev").c_str());
    asked.stop();
}

static bool wait_log(const char *text) {
    for (int i = 0; i < 100 && g_log.find(text) == std::string::npos; i++) Sleep(100);
    return g_log.find(text) != std::string::npos;
}
static void allow_request() { SetEnvironmentVariableA("OPENTRUCK_LAST_UPDATE_REQUEST", nullptr); }

// Every site is signed with the same key. new/: serial now, middle/: a bit older, before/: older than this build, none/: no serial.
static void downgrade_tests(const std::string &url, const std::string &base) {
    session player(base + "\\player");
    DeleteFileA((player.dir + "update\\serial").c_str());
    auto check = [&](const char *site) {
        player.start(url + site);
        upd::command("install");
        wait_log("you asked for an update:");
        upd::tick(true);
        player.stop();
        std::string core;
        otupd::read_file(player.core.c_str(), &core);
        return core;
    };
    expect(check("before/") == "old" && g_log.find("older build") != std::string::npos, "refuses a manifest from before this build");
    expect(check("none/") == "old" && g_log.find("older build") != std::string::npos, "refuses a manifest without a serial");
    expect(check("middle/") == "middle core", "installs a newer one");
    expect(check("new/") == "new core", "installs the next one");
    expect(check("middle/") == "new core" && g_log.find("older build") != std::string::npos, "refuses to go back to the one before");
    otupd::write_file((player.dir + "update\\serial").c_str(), "garbage");
    expect(check("before/") == "new core", "still refuses one from before this build when the stored serial is broken");

    printf("\nstaged files:\n");
    session staged(base + "\\staged");
    DeleteFileA((staged.dir + "update\\serial").c_str());
    staged.start(url + "middle/");
    upd::command("check");
    wait_result();
    staged.stop();
    otupd::write_file((staged.dir + "update\\serial").c_str(), "999999999999");
    expect(staged.next_start() == otupd::STAGED_REJECTED && staged.old_core(), "the next start refuses an old one too");
    std::string next = staged.dir + "core\\opentruck_core.next.dll";
    char text[300], hex_hash[65];
    uint8_t hash[32];
    otupd::sha256("for this plugin", 15, hash);
    for (int i = 0; i < 32; i++) snprintf(hex_hash + i * 2, 3, "%02x", hash[i]);
    otupd::write_file(next.c_str(), "something else");
    expect(otupd::install_next(staged.dir.c_str(), hex_hash, text, sizeof text) == otupd::STAGED_REJECTED && staged.old_core() &&
               !exists(next), "a .next core of another plugin is refused");
    otupd::write_file(next.c_str(), "for this plugin");
    expect(otupd::install_next(staged.dir.c_str(), hex_hash, text, sizeof text) == otupd::STAGED_INSTALLED && !staged.old_core(),
           "the .next core of this plugin goes in");

    printf("\nasked by a server:\n");
    session asked(base + "\\asked");
    DeleteFileA((asked.dir + "update\\serial").c_str());
    allow_request();
    asked.start(url + "new/", false);
    upd::server_request("");
    expect(wait_log("automatic updates are off"), "auto_update = 0: only says there is one");
    upd::tick(true);
    expect(asked.old_core() && !exists(asked.staged), "auto_update = 0: downloads and installs nothing");
    g_log.clear();
    asked.stop();
    asked.start(url + "new/", true);  // like a core reload: the variables are gone, the limit isn't
    upd::server_request("");
    Sleep(1500);
    expect(asked.old_core() && g_log.find("asks us to update") == std::string::npos, "a second request right after it is ignored");
    allow_request();
    upd::server_request("");
    for (int i = 0; i < 100 && asked.old_core(); i++) {
        Sleep(100);
        upd::tick(true);
    }
    expect(!asked.old_core(), "auto_update = 1: installs at once");
    asked.stop();
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 4 && !strcmp(argv[1], "--downgrade")) {
        CreateDirectoryA(argv[3], nullptr);
        downgrade_tests(argv[2], argv[3]);
        printf("\n%s\n", g_failed ? "FAILED" : "all passed");
        return g_failed ? 1 : 0;
    }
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
    std::string result = wait_result();
    upd::tick(false);
    char status[200];
    upd::status(status, sizeof status);
    upd::shutdown();
    printf("final: %s\n", status);
    if (argc > 3) return 0;
    upd::configure("", true);
    expect(strstr(status, "installing the new core") || strstr(status, "up to date"), "off a server: installed or up to date");
    if (!g_failed) on_server_tests(argv[1], argv[2]);
    printf("\n%s\n", g_failed ? "FAILED" : "all passed");
    return g_failed ? 1 : 0;
}

// Self-updater (docs/16-updates.md).
// A worker thread fetches <update_url>/manifest.txt 15 s after the core loads and every 30 min (or on `update check`):
//   opentruck-manifest 1
//   build <git describe>
//   api <OT_API_VERSION the release was built with>
//   serial <Unix time of signing>
//   file <opentruck.dll|opentruck_core.dll> <sha256 hex> <size> <path relative to update_url>
//   sig <EdDSA signature, 128 hex digits, over every byte before this line>
// The signature is checked against the release public key built in from client/update_pubkey.txt (tools/make_alpha.ps1 signs
// with the matching secret key, kept outside the repo). Files whose SHA-256 differs from the installed copy are downloaded and
// checked (a manifest with a lower serial than this build or than one we saw before is refused: otupd::too_old), then:
//   - opentruck.dll: the running plugin is renamed aside (opentruck-old-<n>.bak, deleted on a later start) and the new one is
//     moved into its place. It runs from the next game start.
//   - opentruck_core.dll, same plugin API: staged in <data>\update\ with its manifest. tick() moves it over
//     core\opentruck_core.dll once you're off a server and the host hot-reloads it, or the plugin checks it again and
//     installs it at the next game start (otupd::install_staged). `update install` puts it in at once, on a server too.
//   - opentruck_core.dll, different API: written as core\opentruck_core.next.dll; the new plugin moves it in at the next start.
// A dev build (OT_GIT_REV ends in -dirty) or a dev deploy (core\dev, written by tools\deploy_client.ps1) only reports
// updates, it never installs one. No update_url line in config.ini = OT_DEFAULT_UPDATE_URL; an empty value = off.
// The game server (CLIENT_UPDATE, docs/04) and the web admin ("Update active users": X-OT-Update on a live log reply, docs/17)
// can push an update (docs/16 "Pushed updates"). Both go through request_update(): check at once and swap the core right away,
// on a server too (the network session survives the reload: core.cpp persist_save_net / persist_restore_net rejoin with the
// same nonce). With auto_update = 0 they only tell the player about it. `update install` does the same, whatever auto_update
// is. Every check above still applies.
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <string>
#include <vector>
#include "update.h"
#include "../../common/otupd.h"
#include "ot_rev.h"  // OT_GIT_REV (generated, cmake/git_rev.cmake)

namespace upd {
namespace {

const ot_host *g_host;
SRWLOCK g_lock = SRWLOCK_INIT;  // g_status
char g_status[200] = "off (no update_url in config.ini)";
char g_url[512];  // base URL with a trailing '/'; only changed while the worker is stopped
volatile bool g_auto_install = true;
HANDLE g_thread, g_wake;  // g_wake (auto-reset): shutdown, `update check`, `update install`
volatile LONG g_stop, g_available;
volatile LONG g_core_ready;          // <data>\update\opentruck_core.dll is verified and waits for tick() or the next game start
volatile LONG g_update_requested;    // an update was requested (request_update): the next check installs and reports back
volatile LONG g_apply_now;           // install the staged core on the next tick() even on a server (set before g_core_ready)
char g_requested_build[96];          // the build the request named ("" = whatever is published); written before g_update_requested
char g_requested_by[32] = "server";  // who asked: "server" (CLIENT_UPDATE), "web admin" (X-OT-Update) or "you" (`update install`)
char g_ready_build[160];             // build id of the staged core, for the report in tick()
otupd::cancel g_cancel;              // stop() aborts a download in progress

const DWORD FIRST_CHECK_MS = 15000, RECHECK_MS = 30 * 60 * 1000;

void set_status(const char *fmt, ...) {
    char text[sizeof g_status];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    AcquireSRWLockExclusive(&g_lock);
    bool same = !strcmp(text, g_status);
    memcpy(g_status, text, sizeof text);
    ReleaseSRWLockExclusive(&g_lock);
    if (!same && g_host) g_host->log("[update] %s", text);
}

using manifest_file = otupd::file;
using otupd::manifest;

bool file_matches(const char *path, const manifest_file &file) {
    std::string data;
    return otupd::read_file(path, &data) && otupd::matches(data, file);
}

void plugin_path(char *out, size_t out_size) {  // "" when the plugin isn't loaded as opentruck.dll (tests)
    out[0] = 0;
    HMODULE plugin = GetModuleHandleA("opentruck.dll");
    if (!plugin || !GetModuleFileNameA(plugin, out, (DWORD)out_size) || GetLastError() == ERROR_INSUFFICIENT_BUFFER) out[0] = 0;
}

void dir_of(const char *path, char *out, size_t out_size) {
    snprintf(out, out_size, "%s", path);
    char *slash = strrchr(out, '\\');
    if (slash) slash[1] = 0;
}

// Deletes old plugins renamed aside by earlier updates. True if one is still loaded (this game session runs an old plugin).
bool cleanup_old_plugins(const char *plugin) {
    if (!*plugin) return false;
    char dir[MAX_PATH], pattern[MAX_PATH + 32], path[MAX_PATH + 64];
    dir_of(plugin, dir, sizeof dir);
    snprintf(pattern, sizeof pattern, "%sopentruck-old-*.bak", dir);
    bool busy = false;
    WIN32_FIND_DATAA found;
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) return false;
    do {
        snprintf(path, sizeof path, "%s%s", dir, found.cFileName);
        if (!DeleteFileA(path)) busy = true;
    } while (FindNextFileA(search, &found));
    FindClose(search);
    return busy;
}

// The game keeps the running plugin mapped, but a mapped file can still be renamed: move it aside, put the new one in place.
bool replace_plugin(const char *plugin, const std::string &data, char *err, size_t err_size) {
    char dir[MAX_PATH], fresh[MAX_PATH + 8], old[MAX_PATH + 64];
    dir_of(plugin, dir, sizeof dir);
    snprintf(fresh, sizeof fresh, "%s.new", plugin);
    snprintf(old, sizeof old, "%sopentruck-old-%llu.bak", dir, (unsigned long long)GetTickCount64());
    if (!otupd::write_file(fresh, data)) {
        snprintf(err, err_size, "can't write %s (%lu)", fresh, GetLastError());
        return false;
    }
    if (!MoveFileExA(plugin, old, 0)) {
        snprintf(err, err_size, "can't move the old plugin aside (%lu)", GetLastError());
        DeleteFileA(fresh);
        return false;
    }
    if (!MoveFileExA(fresh, plugin, 0)) {
        snprintf(err, err_size, "can't put the new plugin in place (%lu)", GetLastError());
        MoveFileExA(old, plugin, 0);
        DeleteFileA(fresh);
        return false;
    }
    return true;
}

// The answer to a pushed update, for the player's log: "[update] server asked for an update: <what happened>".
void reply(bool requested, const char *fmt, ...) {
    if (!requested || !g_host) return;
    char text[240];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    g_host->log("[update] %s asked for an update: %s", g_requested_by, text);
}

// install: download and stage/replace what changed. requested: an update was pushed (request_update) or the player typed
// `update install`: swap the core at once and report the outcome with reply().
void check(bool install, bool requested) {
    char err[200] = "";
    std::string manifest_text;
    if (!otupd::http_get(std::string(g_url) + "manifest.txt", otupd::MAX_MANIFEST, &manifest_text, err, sizeof err, &g_cancel)) {
        if (!g_stop) {
            set_status("check failed: %s", err);
            reply(requested, "check failed: %s", err);
        }
        return;
    }
    manifest release;
    if (!otupd::parse(manifest_text, &release, err, sizeof err)) {
        set_status("rejected the update manifest: %s", err);
        reply(requested, "rejected the update manifest: %s", err);
        return;
    }
    if (requested && g_requested_build[0] && strcmp(g_requested_build, release.build))
        g_host->log("[update] the %s named build %s; the update site has %s (installing that)", g_requested_by, g_requested_build,
                    release.build);

    char plugin[MAX_PATH], core[MAX_PATH], staged[MAX_PATH], next[MAX_PATH];
    plugin_path(plugin, sizeof plugin);
    snprintf(core, sizeof core, "%score\\opentruck_core.dll", g_host->data_dir);
    snprintf(staged, sizeof staged, "%supdate\\opentruck_core.dll", g_host->data_dir);
    snprintf(next, sizeof next, "%score\\opentruck_core.next.dll", g_host->data_dir);
    const manifest_file *new_plugin = nullptr, *new_core = nullptr;
    for (const manifest_file &file : release.files) {
        if (!strcmp(file.name, "opentruck.dll")) {
            if (*plugin && !file_matches(plugin, file)) new_plugin = &file;
        } else if (!file_matches(core, file)) {
            new_core = &file;
        }
    }
    if (otupd::too_old(g_host->data_dir, release)) {
        if (new_plugin || new_core || g_core_ready) {
            g_available = 0;
            set_status("the update site has an older build (%s); keeping this one", release.build);
            reply(requested, "the update site has an older build (%s); keeping this one", release.build);
            return;
        }
    } else {
        otupd::remember_serial(g_host->data_dir, release);
    }
    bool restart = cleanup_old_plugins(plugin);
    bool live = release.api == (int)g_host->api_version;  // same plugin API: the running plugin can load the new core
    if (new_core && ((live && g_core_ready && file_matches(staged, *new_core)) || (!live && file_matches(next, *new_core)))) {
        if (requested && live && install) {  // already downloaded: tick() puts it in now and reports
            InterlockedExchange(&g_apply_now, 1);
            set_status("build %s downloaded; installing it now (%s asked)", release.build, g_requested_by);
            return;
        }
        set_status(live ? "build %s downloaded; it installs when you leave the server or restart the game"
                        : "build %s downloaded; restart the game to finish", release.build);
        reply(requested, "build %s is downloaded; restart the game to finish", release.build);
        return;  // already waiting for tick() / the next start
    }
    if (!new_core && InterlockedExchange(&g_core_ready, 0)) {  // the site went back to the build we run: drop the other one
        InterlockedExchange(&g_apply_now, 0);
        otupd::remove_staged(g_host->data_dir);
    }
    if (!new_plugin && !new_core) {
        g_available = 0;
        set_status(restart ? "build %s installed; restart the game to finish" : "up to date (build %s)", release.build);
        if (restart) reply(requested, "build %s is installed; restart the game to finish", release.build);
        else reply(requested, "already up to date (build %s)", release.build);
        return;
    }
    g_available = 1;
#ifndef OT_UPDATE_ALLOW_DIRTY  // test/update_selftest.cpp
    if (strstr(OT_GIT_REV, "-dirty")) {
        set_status("build %s available; not installing over a dev build (%s)", release.build, OT_GIT_REV);
        reply(requested, "build %s available; not installing over a dev build (%s)", release.build, OT_GIT_REV);
        return;
    }
#endif
    char dev_marker[MAX_PATH];
    snprintf(dev_marker, sizeof dev_marker, "%score\\dev", g_host->data_dir);  // tools\deploy_client.ps1 writes it; the installers remove it
    if (GetFileAttributesA(dev_marker) != INVALID_FILE_ATTRIBUTES) {
        set_status("build %s available; not installing over a dev deploy (core\\dev)", release.build);
        reply(requested, "build %s available; not installing over a dev deploy (core\\dev)", release.build);
        return;
    }
    if (!install) {
        set_status("build %s available", release.build);
        reply(requested, "build %s available; automatic updates are off (F2, Settings, Updates)", release.build);
        return;
    }
    if (new_core && !live && !new_plugin) {
        set_status("build %s needs a reinstall (plugin API %u -> %d): run install.cmd", release.build, g_host->api_version, release.api);
        reply(requested, "build %s needs a reinstall (plugin API %u -> %d): run install.cmd", release.build, g_host->api_version,
              release.api);
        return;
    }

    set_status("downloading build %s", release.build);
    std::string plugin_data, core_data;
    if ((new_plugin && !otupd::download(g_url, *new_plugin, &plugin_data, err, sizeof err, &g_cancel)) ||
        (new_core && !otupd::download(g_url, *new_core, &core_data, err, sizeof err, &g_cancel))) {
        if (!g_stop) {
            set_status("download failed: %s", err);
            reply(requested, "download failed: %s", err);
        }
        return;
    }
    if (new_plugin && !replace_plugin(plugin, plugin_data, err, sizeof err)) {
        set_status("plugin update failed: %s (close the game and run install.cmd)", err);
        reply(requested, "plugin update failed: %s (close the game and run install.cmd)", err);
        return;
    }
    if (new_core) {
        char dir[MAX_PATH];
        snprintf(dir, sizeof dir, "%supdate", g_host->data_dir);
        CreateDirectoryA(dir, nullptr);
        if (live) InterlockedExchange(&g_core_ready, 0);  // tick() must not take the older staged core halfway through
        if (!otupd::write_file(live ? staged : next, core_data)) {
            DWORD error = GetLastError();
            set_status("can't save the new core (%lu)", error);
            reply(requested, "can't save the new core (%lu)", error);
            return;
        }
        if (live) {
            char staged_manifest[MAX_PATH];
            snprintf(staged_manifest, sizeof staged_manifest, "%supdate\\manifest.txt", g_host->data_dir);
            if (!otupd::write_file(staged_manifest, manifest_text)) {  // install_staged checks the core against it
                DWORD error = GetLastError();
                set_status("can't save the manifest of the new core (%lu)", error);
                reply(requested, "can't save the manifest of the new core (%lu)", error);
                return;
            }
            snprintf(g_ready_build, sizeof g_ready_build, "%s%s", release.build,
                     new_plugin ? "; the new plugin runs from the next game start" : "");
            if (requested) InterlockedExchange(&g_apply_now, 1);
            InterlockedExchange(&g_core_ready, 1);
        }
    }
    g_available = 0;
    if (new_core && live) {
        if (requested)
            set_status("build %s downloaded; installing it now (%s asked)", release.build, g_requested_by);
        else
            set_status("build %s downloaded; it installs when you leave the server or restart the game", release.build);
    } else {
        set_status("build %s installed; restart the game to finish", release.build);
        reply(requested, "installed %s; restart the game to finish", release.build);
    }
}

DWORD WINAPI worker(void *) {
    DWORD wait = FIRST_CHECK_MS;
    for (;;) {
        WaitForSingleObject(g_wake, wait);
        if (g_stop) break;
        bool requested = InterlockedExchange(&g_update_requested, 0) != 0;
        bool by_player = requested && !strcmp(g_requested_by, "you");
        check(g_auto_install || by_player, requested);
        wait = RECHECK_MS;
    }
    return 0;
}

void start() {
    if (!g_host || g_thread) return;
    if (!g_url[0]) {
        set_status("off (no update_url in config.ini)");
        return;
    }
    if (!otupd::have_release_key()) {
        set_status("off (this build has no release key)");
        return;
    }
    g_stop = 0;
    g_cancel.stop = 0;
    g_wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
    if (!g_thread) {
        CloseHandle(g_wake);
        g_wake = nullptr;
        set_status("off (no worker thread)");
        return;
    }
    set_status("first check in %u s (%smanifest.txt)", FIRST_CHECK_MS / 1000, g_url);
}

void stop() {
    if (!g_thread) return;
    g_stop = 1;
    SetEvent(g_wake);
    g_cancel.abort();
    WaitForSingleObject(g_thread, INFINITE);  // the thread runs code in this dll: it must be gone before the unload
    CloseHandle(g_thread);
    CloseHandle(g_wake);
    g_thread = g_wake = nullptr;
}

}  // namespace

void configure(const char *url, bool autoinstall) {
    char new_url[sizeof g_url];
    size_t url_len = strlen(url);
    snprintf(new_url, sizeof new_url, "%s%s", url, url_len && url[url_len - 1] != '/' ? "/" : "");
    g_auto_install = autoinstall;
    if (!strcmp(new_url, g_url)) return;
    stop();
    memcpy(g_url, new_url, sizeof new_url);
    InterlockedExchange(&g_core_ready, 0);
    start();  // no-op before init()
}

void init(const ot_host *host) {
    g_host = host;
    start();
}

void shutdown() {
    stop();
    g_host = nullptr;
}

void tick(bool on_server) {
    if (!g_core_ready || (on_server && !g_apply_now) || !g_host) return;
    bool requested = InterlockedExchange(&g_apply_now, 0) != 0;
    InterlockedExchange(&g_core_ready, 0);
    char text[300] = "the downloaded core is gone";
    if (otupd::install_staged(g_host->data_dir, (int)g_host->api_version, "", text, sizeof text) != otupd::STAGED_INSTALLED) {
        set_status("%s", text);
        reply(requested, "%s", text);
        return;
    }
    set_status("installing the new core (the plugin reloads it now)");
    reply(requested, "installed %s (the core reloads now%s)", g_ready_build, on_server ? "; you stay on the server" : "");
    if (requested) {  // the next core checks in with the web server right away, so the admin page sees the new build
        char checkin_path[MAX_PATH];
        snprintf(checkin_path, sizeof checkin_path, "%supdate\\checkin", g_host->data_dir);
        otupd::write_file(checkin_path, "1");
    }
}

bool take_checkin() {
    if (!g_host) return false;
    char checkin_path[MAX_PATH];
    snprintf(checkin_path, sizeof checkin_path, "%supdate\\checkin", g_host->data_dir);
    return DeleteFileA(checkin_path) != 0;
}

void request_update(const char *from, const char *build) {
    if (!g_host) return;
    // One request per 15 s: the game server sends CLIENT_UPDATE 3 times (UDP), and a bad one could send it all day. Kept in the
    // process environment, because a core that was just installed starts with fresh variables.
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    char last[32] = "";
    GetEnvironmentVariableA("OPENTRUCK_LAST_UPDATE_REQUEST", last, sizeof last);
    unsigned long long now = GetTickCount64(), previous = strtoull(last, nullptr, 10);
    bool too_soon = previous && now - previous < 15000;
    if (!too_soon) {
        snprintf(last, sizeof last, "%llu", now);
        SetEnvironmentVariableA("OPENTRUCK_LAST_UPDATE_REQUEST", last);
    }
    ReleaseSRWLockExclusive(&lock);
    if (too_soon || g_update_requested) return;  // (or one is pending already)
    snprintf(g_requested_by, sizeof g_requested_by, "%s", from);
    if (!g_thread) {
        char current[sizeof g_status];
        status(current, sizeof current);
        reply(true, "can't, the updater is %s", current);
        return;
    }
    g_host->log("[update] the %s asks us to update%s%s; checking now", from, *build ? " to " : "", build);
    snprintf(g_requested_build, sizeof g_requested_build, "%s", build);
    InterlockedExchange(&g_update_requested, 1);
    SetEvent(g_wake);
}

void server_request(const char *build) { request_update("server", build); }

void command(const char *args) {
    while (*args == ' ') args++;
    char current[sizeof g_status];
    if (!*args) {
        status(current, sizeof current);
        g_host->log("[update] %s; build %s, url '%s', auto %s", current, OT_GIT_REV, g_url, g_auto_install ? "on" : "off");
    } else if (!strcmp(args, "check") || !strcmp(args, "install")) {
        if (!g_thread) {
            status(current, sizeof current);
            g_host->log("[update] %s", current);
            return;
        }
        if (args[0] == 'i') {
            if (g_update_requested) {
                g_host->log("[update] an install is already on its way (%s asked)", g_requested_by);
                return;
            }
            snprintf(g_requested_by, sizeof g_requested_by, "you");
            g_requested_build[0] = 0;
            if (g_core_ready) {  // downloaded and checked: the next tick() installs it and says so
                InterlockedExchange(&g_apply_now, 1);
                return;
            }
            g_host->log("[update] checking now; a new core goes in as soon as it is downloaded");
            InterlockedExchange(&g_update_requested, 1);
        }
        SetEvent(g_wake);
    } else {
        g_host->log("[update] usage: update | update check | update install");
    }
}

bool enabled() { return g_thread != nullptr; }
bool available() { return g_available != 0; }
bool autoinstall() { return g_auto_install; }

void status(char *out, size_t out_size) {
    AcquireSRWLockShared(&g_lock);
    snprintf(out, out_size, "%s", g_status);
    ReleaseSRWLockShared(&g_lock);
}

}  // namespace upd

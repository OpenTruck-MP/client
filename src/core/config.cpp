// config.ini (server, name, remote mode, sync, traffic, updates, log uploads) and auto-connect: join while a profile is
// loaded, leave on the main menu. Game thread.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core_internal.h"
#include "world/traffic.h"
#include "net/identity.h"
#include "net/update.h"
#include "net/logsend.h"
#include "net/stats.h"
#include "net/srv.h"
#include "../common/otupd.h"  // OT_DEFAULT_UPDATE_URL
#include "../common/ini.h"

using namespace game;

// ---- config.ini + auto-connect ----
// %LOCALAPPDATA%\opentruck\config.ini, `key = value` lines, `#` comments. Written with defaults when missing. Read at core init
// and on `config reload`. With autoconnect on and a server set, the client joins whenever a profile is loaded (you're driving)
// and leaves when you go back to the menu. `net disconnect` pauses that until `net connect` or `config reload`.
client_config g_config;
// How network remotes are shown (docs/05 step 5). rv (native convoy remote_vehicle_u, with trailers) is the default; clone stays
// as the fallback. Effective mode: a `remote mode` command, else the joined server's choice (TRAFFIC_OWNER byte 3, server
// --remote, default rv), else config.ini remote_mode (default rv).
bool g_remote_rv = true;         // the effective mode (net_tick)
bool g_config_remote_rv = true;  // config.ini remote_mode
bool g_remote_override;          // the mode was set by command (kept across core reloads until `config reload`)
bool g_auto_paused;   // `net disconnect`, or a refusal we shouldn't retry
bool g_auto_session;  // the current session was started by auto-connect (so leaving the game ends it)
double g_auto_next_try;
static double g_out_of_game_since;

static void config_path(char *out, size_t out_size) { snprintf(out, out_size, "%sconfig.ini", g_host->data_dir); }

static void config_default_name(char *out, size_t out_size) {
    char computer[64] = "player";
    DWORD size = sizeof computer;
    GetComputerNameA(computer, &size);
    snprintf(out, out_size, "%.*s", otp::MAX_NAME, computer);
}

void config_load() {
    memset(&g_config, 0, sizeof g_config);
    snprintf(g_config.host, sizeof g_config.host, "%s", otp::DEFAULT_SERVER);  // no server line = ours; empty value = don't connect
    g_config.port = 0;  // none given: an SRV record of the domain, or 42870
    g_config.autoconnect = true;
    g_remote_rv = g_config_remote_rv = true;
    g_remote_override = false;
    traffic_set_config(TRAFFIC_OFF);
    fatigue_set_config_hold(-1);
    config_default_name(g_config.name, sizeof g_config.name);
    char account_url[200] = "";
    char update_url[512] = OT_DEFAULT_UPDATE_URL;  // no update_url line = our host; an empty value turns updates off
    bool auto_update = true, upload_logs = true;   // upload_logs: on by default for the alpha (docs/17)
    bool on_map = true, counted = true;            // public_map: on = both, minimal = only counted, off = neither
    char stats_url[256] = OT_DEFAULT_STATS_URL;
    char key_id[17] = "";
    net::my_key_id(key_id);
    char path[MAX_PATH];
    config_path(path, sizeof path);
    FILE *file = fopen(path, "rt");
    if (!file) {
        file = fopen(path, "wt");
        if (file) {
            fprintf(file,
                    "# opentruck client settings (docs/04 \"Client\"). Edit, then `config reload` in cmd.txt (or restart).\n"
                    "# server: IPv4 address or hostname of an opentruck server (empty = don't connect)\n"
                    "server = %s\n"
                    "# port: only if the host told you one\n"
                    "port =\n"
                    "# name shown to other players (1..%d bytes)\n"
                    "name = %s\n"
                    "# 1 = join when you're in the game (a profile is loaded), leave on the main menu\n"
                    "autoconnect = 1\n"
                    "# how remote players are shown: rv (default: the game's own convoy remote vehicles, with trailers;\n"
                    "# lighter, pushable) or clone (a full copy of a player vehicle). A server that sets a mode overrides this.\n"
                    "remote_mode = rv\n"
                    "# remote smoothing: 2 = adaptive buffer + smoothed corrections (default), 1 = fixed 150 ms buffer (docs/04)\n"
                    "sync = 2\n"
                    "# AI traffic: off (default for the alpha: the game's traffic is held at 0; your own setting comes back\n"
                    "# with local) or local (each player sees their own unsynced traffic). A server set to off overrides local.\n"
                    "# Only applies on a server: offline (no internet, not connected) you get the game's normal traffic.\n"
                    "traffic = off\n"
                    "# self-updater (docs/16): folder URL that holds manifest.txt (empty = no updates); auto_update 1 = install\n"
                    "# new builds by itself, 0 = only tell me (F2 -> Settings has an Install button)\n"
                    "update_url = " OT_DEFAULT_UPDATE_URL "\n"
                    "auto_update = 1\n"
                    "# 1 = send your opentruck and ATS log to the update server every few minutes (names and paths removed)\n"
                    "upload_logs = 1\n"
                    "# on = your name and truck are on opentruck.xyz/map and you count in its stats, minimal = only counted,\n"
                    "# without a name or position, off = nothing is sent\n"
                    "public_map = on\n",
                    otp::DEFAULT_SERVER, otp::MAX_NAME, g_config.name);
            fclose(file);
            g_host->log("[core] config: wrote defaults to %s", path);
        }
        upd::configure(update_url, auto_update);
        logsend::configure(update_url, upload_logs, g_config.name, key_id);
        net::set_map_share(on_map);
        stats::configure(counted, stats_url);
        return;
    }
    char line[256];
    while (fgets(line, sizeof line, file)) {
        char *key, *value;
        if (!ini::split(line, &key, &value)) continue;
        if (!_stricmp(key, "server")) {
            snprintf(g_config.host, sizeof g_config.host, "%s", value);
        } else if (!_stricmp(key, "port")) {
            int port = atoi(value);
            if (port > 0 && port < 65536) g_config.port = (uint16_t)port;
        } else if (!_stricmp(key, "name") && *value) {
            snprintf(g_config.name, sizeof g_config.name, "%s", value);
        } else if (!_stricmp(key, "autoconnect")) {
            g_config.autoconnect = atoi(value) != 0;
        } else if (!_stricmp(key, "remote_mode")) {
            g_remote_rv = g_config_remote_rv = _stricmp(value, "clone") != 0;
        } else if (!_stricmp(key, "sync")) {
            net::set_sync_mode(atoi(value));
        } else if (!_stricmp(key, "traffic")) {
            traffic_set_config(!_stricmp(value, "local") || !_stricmp(value, "on") ? TRAFFIC_LOCAL : TRAFFIC_OFF);
        } else if (!_stricmp(key, "fatigue_hold")) {
            fatigue_set_config_hold(*value ? atoi(value) : -1);  // minutes awake to pin (0 = never tired); empty/-1 = off
        } else if (!_stricmp(key, "account_url")) {
            snprintf(account_url, sizeof account_url, "%s", value);
        } else if (!_stricmp(key, "update_url")) {
            snprintf(update_url, sizeof update_url, "%s", value);
        } else if (!_stricmp(key, "auto_update")) {
            auto_update = atoi(value) != 0;
        } else if (!_stricmp(key, "upload_logs")) {
            upload_logs = atoi(value) != 0;
        } else if (!_stricmp(key, "public_map")) {  // a typo must not show someone who wanted to hide
            on_map = !_stricmp(value, "on") || !strcmp(value, "1");
            counted = on_map || !_stricmp(value, "minimal");
        } else if (!_stricmp(key, "stats_url")) {
            snprintf(stats_url, sizeof stats_url, "%s", value);
        }
    }
    fclose(file);
    identity::set_site(account_url);
    upd::configure(update_url, auto_update);
    logsend::configure(update_url, upload_logs, g_config.name, key_id);
    net::set_map_share(on_map);
    stats::configure(counted, stats_url);
    g_host->log("[core] config: server '%s' name '%s' autoconnect %s remote_mode %s (a server's setting wins) sync %d",
                srv::address(g_config.host, g_config.port).c_str(), g_config.name, g_config.autoconnect ? "on" : "off", g_config_remote_rv ? "rv" : "clone",
                net::sync_mode());
    if (!g_config_remote_rv) clone_mode_warn();
}

// Every frame: join when in the game, leave when not. "In the game" = a profile with a truck is loaded; on a wrong game build we
// can't read that, so the game running counts.
void autoconnect_tick(double now) {
    static uint32_t seen_removal;  // kicked/banned by the admin (docs/04 "Admin"): stay offline until `net connect`/`config reload`
    net::removal removal;
    if (net::removed(&removal) && removal.seq != seen_removal) {
        seen_removal = removal.seq;
        g_auto_paused = true;
        g_auto_session = false;
        g_host->log("[core] %s from the server%s%s; auto-connect paused", removal.kind == otp::RM_BANNED ? "banned" : "kicked",
                    removal.reason[0] ? ": " : "", removal.reason);
    }
    if (!g_config.autoconnect || !g_config.host[0]) return;
    bool in_game = build_ok() ? (game_ctrl() && local_truck()) : true;
    if (in_game) g_out_of_game_since = 0;
    else if (!g_out_of_game_since) g_out_of_game_since = now;
    if (net::active()) {
        // back on the main menu for 3 s (not just a loading screen blip): leave
        if (!in_game && g_auto_session && now - g_out_of_game_since > 3) {
            g_host->log("[core] auto: left the game; disconnecting");
            net::disconnect(true);
            g_auto_session = false;
        }
        return;
    }
    if (!in_game || g_auto_paused || now < g_auto_next_try) return;
    uint8_t refused = net::refused();
    if (refused == net::REFUSED_UNTRUSTED) {
        g_host->log("[core] auto: not joining, %s %s; auto-connect paused until `net trust`", srv::address(g_config.host, g_config.port).c_str(),
                    net::old_server() ? "is an old server" : "isn't the server we know");
        g_auto_paused = true;
        return;
    }
    if (refused == otp::RF_PASSWORD) {
        g_host->log("[core] auto: %s wants a password; auto-connect paused until you join it from F2", srv::address(g_config.host, g_config.port).c_str());
        g_auto_paused = true;
        return;
    }
    if (refused && refused != otp::RF_FULL) {  // wrong protocol version or bad name: retrying won't help
        g_host->log("[core] auto: the server refused us (%u); auto-connect paused until `config reload` or `net connect`", refused);
        g_auto_paused = true;
        return;
    }
    if (refused == otp::RF_FULL && g_auto_session) {  // full: try again in 30 s
        g_auto_session = false;
        g_auto_next_try = now + 30;
        g_host->log("[core] auto: server full; retrying in 30 s");
        return;
    }
    g_auto_next_try = now + 5;
    g_host->log("[core] auto: connecting to %s as '%s'", srv::address(g_config.host, g_config.port).c_str(), g_config.name);
    g_auto_session = net::connect(g_config.host, g_config.port, g_config.name, 0, now);
}

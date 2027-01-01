// opentruck_core.dll: hot-reloadable client logic. Rebuild + run tools\deploy_client.ps1 -CoreOnly while the game runs.
//
//   state.json   overwritten 4x per second with the truck placement (read by tooling / Claude)
//   cmd.txt      one command per line, consumed (deleted) each poll:
//                  help (this list, short) | ping | pos | build | threads | local | defdump [trailer] [file]   (read-only; file: accessory entries, one per line)
//                  move circle [r] [speed] | move follow [dist] | move park [right] [fwd] | move stop
//                  hook on|off (draw + shadow detours) | shadow on|off | spawnmode clone|share
//                  spawn [metres right] | despawn | info | tick on|off      (calls game code, docs/03 recipe)
//                  spawnlist <file> [metres right]   (definition built from an accessory entry list, docs/03)
//                  trailer | trailer off   (clone of the player's coupled trailer behind the spawned truck, docs/03 "Trailers")
//                  net connect <host> [port] [name] | net disconnect | net status | net info [host] [port]   (OTP v1, docs/04)
//                  config | config reload | config refresh   (%LOCALAPPDATA%\opentruck\config.ini: server, port, name, autoconnect)
//                  net trailers on|off (remote trailers, built from their trailer list) | net record <file.csv> | net record off
//                  net sync [1|2] (remote smoothing; config.ini sync) | net hz [n|server] (our STATE rate; the server's by default)
//                  update | update check | update install   (self-updater; config.ini update_url, auto_update, docs/16)
//                  logs | logs send   (live log upload status / send the logs now; config.ini upload_logs, docs/17)
//                  collide on|off (alias net collide): collision of our spawned vehicles; off = ghost
//                  weather | weather sync on|off | weather set <0|1> [i|f] | weather apply <idx> <p0> <p1> <n0> <n1> <mix> <wt> <ct>   (docs/08)
//                  clock | clock sync on|off | clock set HH:MM   (shared time of day from the server, docs/08)
//                  roadevents | roadevents defs | roadevents near | roadevents apply ... | roadevents remove <uid>   (docs/08)
//                  rvspawn [peek|a|b|c] | rvdespawn [slot|all] | rvinfo   (native convoy remote_vehicle_u 20 m ahead, docs/05)
//                  rvmove circle [r] [speed] | rvmove net [pid] | rvmove stop | rvstep auto|on|off | rvclock on|off | rvvel on|off | rvsteer on|off
//                  rvghost [auto|on|off]   (auto, the default: paused players are ghosts; on: every rv; off: none)
//                  rvhide on|off   (on: the game hides an rv whose spot is blocked; off, the default: drawn as a ghost)
//                  remote | remote mode rv|clone   (how network remotes are shown, with trailers in rv; default rv: command > server --remote > config.ini; clone is marked for removal)
//                  traffic [dump] | traffic off|on|local|mode | traffic remote | traffic net on|off   (AI traffic: dump the game's
//                  cars; hold g_traffic at 0 / give it back; the owner's cars; sending, docs/09)
//                  job status | job cancel [yes] | job get <src_city> <dst_city> [tp] | job take <src_co> <src_city> <dst_co> <dst_city> [cargo|-] [trailer|-] [tp]
//                                                                         (put a job into the game via the convoy take path, docs/11)
//                  damage | repair [truck|trailer|cargo|all] [fixable]   (wear of truck, trailer chain, cargo; repair zeroes it, docs/12)
//                  fatigue | fatigue <min> | fatigue break <min> | fatigue reset | fatigue hold [min]|off | fatigue [break] sim on|off
//                                         (sleep and mandatory-break counters: 0 = rested / break taken; hold pins both;
//                                          sim = the game's g_fatigue / g_mandatory_break switches, docs/19)
//                  gps | gps to <x> <z> | gps to <x> <y> <z> | gps add ... | gps mark | gps to mark | gps clear | gps watch on|off   (route, docs/10)
//                  status (one JSON line) | shot [name] [scale] [png|jpg] [crop fx fy fw fh] | shot at <me|id|name> [metres] ...
//                  input set|pulse|release|status|list ... | quit   (test tools in the plugin host, docs/21; "@<id> cmd" = reply file)
//                  model spawn <path.pmd> [look] [variant] [ahead] | model list | model despawn <id>|all | model nudge <id> dx dy dz [yaw] | model draw on|off   (docs/07)
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include <stdarg.h>

#include "../common/ot_api.h"
#include "game.h"
#include "quat.h"
#include "hook.h"
#include "net/device_key.h"
#include "net/identity.h"
#include "net/net.h"
#include "world/props.h"
#include "world/traffic.h"
#include "world/jobs.h"
#include "world/job_events.h"
#include "net/server_menu.h"
#include "vehicle/warp.h"
#include "vehicle/damage.h"
#include "ui/nametags.h"
#include "ui/mapdots.h"
#include "ui/ui.h"
#include "ui/chat_ui.h"
#include "plugins/plugins.h"
#include "net/chat.h"
#include "net/update.h"
#include "net/logsend.h"
#include "net/stats.h"
#include "../common/otupd.h"  // OT_DEFAULT_UPDATE_URL
#include "shared/otp.h"
#include "../common/ini.h"
#include "core_internal.h"
#include "ot_rev.h"  // OT_GIT_REV (generated, cmake/git_rev.cmake)

using namespace game;
uintptr_t game::module_base;

const ot_host *g_host;
static double g_next_state_write, g_next_cmd_poll;
DWORD g_init_thread;


// Every game VA in this core is written for amtrucks.exe 1.61.3.1 (build da49adfbbbdb); game_addr() translates it for the
// other builds in addrmap/addrmap.cpp (1.61.3.18). On an unknown build (e.g. the next Steam hotfix) those addresses point at
// unrelated code, so everything that touches game memory is refused; telemetry and the network (telemetry pose) still work.
static int g_build_state = -1;  // -1 unknown, 0 mismatch, 1 ok
bool build_ok() {
    if (g_build_state < 0) g_build_state = detect_build(module_base) ? 1 : 0;
    return g_build_state == 1;
}

void log_build() {
    if (const build_t *b = build_ok() ? current_build() : nullptr) {
        g_host->log("[core] game build %s %s (%s)%s", games::get(b->game).short_name, b->version, b->hash,
                    b->map ? " -- VAs translated through its addrmap table" : "");
        return;
    }
    size_t count;
    const build_t *builds = known_builds(&count);
    for (size_t i = 0; i < count; i++) {
        if (builds[i].game != games::running().id) continue;
        const char *game_hash = (const char *)(module_base + (uintptr_t)(builds[i].hash_va - 0x140000000ull));
        char hash[13] = {0};
        if (!IsBadReadPtr(game_hash, 12)) memcpy(hash, game_hash, 12);
        for (char &c : hash)
            if (c && (c < 32 || c > 126)) c = '?';
        g_host->log("[core] build hash at 0x%llx: '%s' (not %s's %s)", (unsigned long long)builds[i].hash_va, hash,
                    builds[i].version, builds[i].hash);
    }
    g_host->log("[core] WRONG GAME BUILD (%s, exe %s): game-memory features are OFF (telemetry + network only)",
                games::running().name, games::running().exe);
}

void log_pos(const ot_state *s) {
    g_host->log("[core] telemetry pos x=%.3f y=%.3f z=%.3f heading=%.4f pitch=%.4f roll=%.4f speed=%.2f paused=%d",
                s->x, s->y, s->z, s->heading, s->pitch, s->roll, s->speed, s->paused);
}

void log_place(const char *what, const placement_t &p) {
    g_host->log("[core] %s: local(%.3f, %.3f, %.3f) sector(%d, %d) -> world(%.3f, %.3f, %.3f) q(w=%.4f x=%.4f y=%.4f z=%.4f)",
                what, p.x, p.y, p.z, p.sx, p.sz, world_x(p), p.y, world_z(p), p.qw, p.qx, p.qy, p.qz);
}

// (a) local truck placement from game memory, compared with telemetry.
bool read_local(placement_t *out) {
    void *truck = local_truck();
    if (!truck) {
        g_host->log("[core] no local truck (game_ctrl=%p)", game_ctrl());
        return false;
    }
    memset(out, 0, sizeof *out);
    bool ok = vcall<bool>(truck, V_GET_PLACEMENT, out);
    if (!ok) g_host->log("[core] get_placement returned false");
    return ok;
}

void cmd_local(const ot_state *s) {
    placement_t local;
    g_host->log("[core] game_ctrl=%p truck=%p def=%p", game_ctrl(), local_truck(),
                local_truck() ? field<void *>(local_truck(), VEH_DEF) : nullptr);
    if (!read_local(&local)) return;
    log_place("local truck (game)", local);
    log_pos(s);
    g_host->log("[core] diff game-telemetry: dx=%.3f dy=%.3f dz=%.3f", world_x(local) - s->x, local.y - s->y,
                world_z(local) - s->z);
}

// Read-only diagnostics on the spawned vehicle.
void cmd_info() {
    if (g_spawn_state == SP_NONE) {
        g_host->log("[core] info: nothing spawned");
        return;
    }
    placement_t place;
    memset(&place, 0, sizeof place);
    bool ok = vcall<bool>(g_vehicle, V_GET_PLACEMENT, &place);
    g_host->log("[core] info: veh=%p state=%d load=%u refword=%08x flags2a0=%08x def=%p (local def %p) chassis=%p cabin=%p",
                g_vehicle, (int)g_spawn_state, field<uint32_t>(g_vehicle, VEH_LOAD_STATE), field<uint32_t>(g_vehicle, UNIT_REFWORD),
                field<uint32_t>(g_vehicle, VEH_LAMPS), field<void *>(g_vehicle, VEH_DEF), g_vehicle_def,
                field<void *>(g_vehicle, VEH_CHASSIS), field<void *>(g_vehicle, VEH_CABIN));
    if (ok) log_place("info: get_placement", place);
    else g_host->log("[core] info: get_placement returned false");
    placement_t chassis;
    memset(&chassis, 0, sizeof chassis);
    vcall<void>(g_vehicle, V_CHASSIS_PLACEMENT, &chassis);
    log_place("info: chassis body placement (+0xf8)", chassis);
    trailer_info();
}

static void write_state(const ot_state *s) {
    char path[MAX_PATH], tmp[MAX_PATH];
    snprintf(path, sizeof path, "%sstate.json", g_host->data_dir);
    snprintf(tmp, sizeof tmp, "%sstate.json.tmp", g_host->data_dir);
    FILE *out = fopen(tmp, "wt");
    if (!out) return;
    fprintf(out,
            "{\"frame\":%llu,\"time\":%.3f,\"paused\":%d,\"x\":%.3f,\"y\":%.3f,\"z\":%.3f,"
            "\"heading\":%.5f,\"pitch\":%.5f,\"roll\":%.5f,\"speed\":%.3f,\"spawn_state\":%d,\"rev\":\"%s\",\"net_id\":%u,"
            "\"fps\":%.1f}\n",
            (unsigned long long)s->frame, s->time_s, s->paused, s->x, s->y, s->z, s->heading, s->pitch, s->roll, s->speed,
            (int)g_spawn_state, OT_GIT_REV, net::my_id(), devcmd_fps());
    fclose(out);
    MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING);
}


// ---- shared time of day (docs/08 "Game time") ----
// economy+0x19c u32 game minutes (day*1440 + minute of day), economy+0x1a0 f32 seconds into the minute, game_ctrl+0x31bc f32
// time scale (game s per real s). economy_update_time (0x14049bfd0) advances both every frame and copies them to the env
// clock, so writing them is all it takes. Only the time of day is shared; the day counter just keeps ticking locally.
// `clock` (local vs server) | `clock sync on|off` (default on) | `clock set HH:MM` (local only, tests the write path)
// The game changes its own scale all the time (20 on open roads, 3 in cities), the server's rate is fixed. So every frame the
// seconds are moved to the server's time (clock_follow): small steps, never backwards, and the game's own update carries the
// minutes. Only a big difference (join, unpause, sleep, `time`) is a jump.
constexpr double CLOCK_JUMP = 120.0;     // game seconds of disagreement that are jumped instead of followed
constexpr double CLOCK_CATCH_UP = 10.0;  // most game seconds added in one frame (covers rate 100 at 10 fps)
static bool g_clock_sync = true;
static double g_clock_next, g_clock_report_next;
static bool clock_read(double *day_secs, float *rate, uint32_t *minutes) {
    void *ctrl = game_ctrl();
    uint8_t *econ = economy();
    if (!ctrl || !econ) return false;
    __try {
        *minutes = field<uint32_t>(econ, ECON_MINUTES);
        float seconds = field<float>(econ, ECON_SECONDS);
        *day_secs = (*minutes % 1440) * 60.0 + seconds;
        *rate = field<float>(ctrl, CTRL_TIME_SCALE);
        return seconds >= 0 && seconds < 600 && *rate > 0 && *rate <= 1000;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// Move the game clock by `delta` game seconds (either way). Crossing midnight changes the day like normal ticking would;
// a step before day 0 goes forward a whole day instead.
static bool clock_shift(double delta) {
    uint8_t *econ = economy();
    if (!econ) return false;
    __try {
        double total = field<uint32_t>(econ, ECON_MINUTES) * 60.0 + field<float>(econ, ECON_SECONDS) + delta;
        if (total < 0) total += otp::DAY_SECS;
        if (total < 0) return false;
        uint32_t minutes = (uint32_t)(total / 60);
        field<uint32_t>(econ, ECON_MINUTES) = minutes;
        field<float>(econ, ECON_SECONDS) = (float)(total - minutes * 60.0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
static const char *hms(double secs) {
    static char ring[4][16];  // a few results can be used in one log line
    static int next;
    char *out = ring[next++ & 3];
    int whole = (int)secs;
    snprintf(out, 16, "%02d:%02d:%02d", whole / 3600 % 24, whole / 60 % 60, whole % 60);
    return out;
}
static double wrap_day(double delta) {  // to [-12 h, +12 h)
    delta = fmod(delta, otp::DAY_SECS);
    if (delta >= otp::DAY_SECS / 2) delta -= otp::DAY_SECS;
    if (delta < -otp::DAY_SECS / 2) delta += otp::DAY_SECS;
    return delta;
}
static bool clock_server_now(double now, double *secs, float *rate) {
    double day_secs, received_at;
    if (!net::world_time(&day_secs, rate, &received_at)) return false;
    *secs = fmod(day_secs + (now - received_at) * *rate, otp::DAY_SECS);
    return true;
}

static void clock_follow(double now, bool paused) {
    static double last_total = -1;  // the clock as we left it last frame (game seconds since day 0)
    double local, server;
    float rate, server_rate;
    uint32_t minutes;
    if (paused || !g_clock_sync || !build_ok() || !net::active() || !net::my_id() || !clock_read(&local, &rate, &minutes) ||
        !clock_server_now(now, &server, &server_rate)) {
        last_total = -1;
        return;
    }
    double diff = wrap_day(server - local);
    if (fabs(diff) > CLOCK_JUMP) {
        if (clock_shift(diff)) g_host->log("[core] clock: %s -> %s (%+.0f game s) to match the server", hms(local), hms(server), diff);
        last_total = -1;
        return;
    }
    uint8_t *econ = economy();
    __try {
        float seconds = field<float>(econ, ECON_SECONDS);
        double total = minutes * 60.0 + seconds;
        // Ahead: take back at most what the game added since the last frame, and stay inside this minute.
        double back = last_total >= 0 && total > last_total ? total - last_total : 0;
        if (back > seconds) back = seconds;
        double step = diff > CLOCK_CATCH_UP ? CLOCK_CATCH_UP : diff < -back ? -back : diff;
        field<float>(econ, ECON_SECONDS) = (float)(seconds + step);
        last_total = total + step;
        fatigue_clock_extra(step);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        last_total = -1;
    }
}

static void clock_tick(double now) {
    if (now < g_clock_next || !build_ok()) return;
    g_clock_next = now + 1.0;
    if (!net::active() || !net::my_id()) return;
    weather_tick();
    double local;
    float rate;
    uint32_t minutes;
    if (!clock_read(&local, &rate, &minutes)) return;  // no profile loaded
    if (now >= g_clock_report_next) {  // the server adopts this only while it has no time of day yet
        g_clock_report_next = now + 5;
        net::send_world_time(local, rate);
    }
}
void cmd_clock(const char *args, double now) {
    while (*args == ' ') args++;
    double local, server;
    float rate, server_rate;
    uint32_t minutes;
    if (!strcmp(args, "sync on")) {
        g_clock_sync = true;
        g_clock_next = 0;
        g_host->log("[core] clock sync on");
        return;
    }
    if (!strcmp(args, "sync off")) {
        g_clock_sync = false;
        g_host->log("[core] clock sync off");
        return;
    }
    if (!clock_read(&local, &rate, &minutes)) {
        g_host->log("[core] clock: no economy (profile not loaded?)");
        return;
    }
    if (!strncmp(args, "set ", 4)) {
        int set_hours = 0, set_minutes = 0;
        if (sscanf(args + 4, "%d:%d", &set_hours, &set_minutes) < 1 || set_hours < 0 || set_hours > 23 || set_minutes < 0 ||
            set_minutes > 59) {
            g_host->log("[core] clock set HH:MM");
            return;
        }
        double diff = wrap_day(set_hours * 3600.0 + set_minutes * 60.0 - local);
        if (clock_shift(diff))
            g_host->log("[core] clock: %s -> %02d:%02d (%+.0f game s)%s", hms(local), set_hours, set_minutes, diff,
                        g_clock_sync && net::my_id() ? "; sync is on, the server time will win again" : "");
        return;
    }
    bool have = clock_server_now(now, &server, &server_rate);
    char server_text[64] = "no server time";
    if (have) snprintf(server_text, sizeof(server_text), "server %s (rate %.3f, %+.1f s)", hms(server), server_rate, wrap_day(server - local));
    g_host->log("[core] clock: local %s day %u (game's own rate %.3f), %s, sync %s", hms(local), minutes / 1440, rate, server_text,
                g_clock_sync ? "on" : "off");
}

// `memrec <secs> <file>`: dump the local slot (player object, 0x20000 bytes) and its vehicle (0x4000 bytes) 10x per
// second into <data_dir><file>. Header [u32 slot bytes][u32 veh bytes], then records [f64 time][slot][veh];
// unreadable bytes are 0. Offline diff with tools/re/memrec_diff.py to find which bytes follow an input (horn, etc.).
constexpr uint32_t MEMREC_SLOT_BYTES = 0x20000, MEMREC_VEHICLE_BYTES = 0x4000;
static FILE *g_memrec;
static double g_memrec_end, g_memrec_next;
static void copy_readable(uint8_t *dst, uintptr_t src, size_t len) {
    for (size_t i = 0; i < len; i += 8) {
        uint64_t value = 0;
        peek_u64(src + i, &value);
        memcpy(dst + i, &value, 8);
    }
}
void cmd_memrec(const ot_state *s, const char *args) {
    double secs = 0;
    char name[128] = {0};
    if (sscanf(args, "%lf %127s", &secs, name) != 2 || secs <= 0 || strpbrk(name, "\\/:")) {
        g_host->log("[core] memrec: usage memrec <secs> <file name>");
        return;
    }
    if (g_memrec) fclose(g_memrec);
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s%s", g_host->data_dir, name);
    g_memrec = fopen(path, "wb");
    if (!g_memrec) {
        g_host->log("[core] memrec: cannot open %s", path);
        return;
    }
    uint32_t header[2] = {MEMREC_SLOT_BYTES, MEMREC_VEHICLE_BYTES};
    fwrite(header, 4, 2, g_memrec);
    g_memrec_end = s->time_s + secs;
    g_memrec_next = 0;
    g_host->log("[core] memrec: recording %.0f s to %s", secs, path);
}
static void tick_memrec(const ot_state *s) {
    if (!g_memrec) return;
    if (s->time_s >= g_memrec_end) {
        fclose(g_memrec);
        g_memrec = nullptr;
        g_host->log("[core] memrec: done");
        return;
    }
    if (s->time_s < g_memrec_next) return;
    g_memrec_next = s->time_s + 0.1;
    void *ctrl = game_ctrl();
    uint64_t slot = 0, vehicle = 0;
    if (ctrl) peek_u64((uintptr_t)ctrl + CTRL_LOCAL_SLOT, &slot);
    if (slot) peek_u64(slot + SLOT_TRUCK, &vehicle);
    static uint8_t record[MEMREC_SLOT_BYTES + MEMREC_VEHICLE_BYTES];
    memset(record, 0, sizeof record);
    if (slot) copy_readable(record, slot, MEMREC_SLOT_BYTES);
    if (vehicle) copy_readable(record + MEMREC_SLOT_BYTES, vehicle, MEMREC_VEHICLE_BYTES);
    fwrite(&s->time_s, 8, 1, g_memrec);
    fwrite(record, 1, sizeof record, g_memrec);
}

// Reply capture (docs/21): while an "@<id> <command>" line runs, every core log line is also collected here, then written to
// replies\<id>.json as {"id","cmd","frame","time","lines":[...]}. Lines logged later (async results) are only in the log.
static char g_capture[32768];
static size_t g_capture_len;
static bool g_capturing;
static void capture_line(const char *line) {
    if (!g_capturing) return;
    size_t len = strlen(line);
    if (g_capture_len + len + 2 >= sizeof g_capture) return;
    memcpy(g_capture + g_capture_len, line, len);
    g_capture_len += len;
    g_capture[g_capture_len++] = '\n';
    g_capture[g_capture_len] = 0;
}
static void json_append(FILE *out, const char *text, size_t len) {
    fputc('"', out);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == '"' || c == '\\') fprintf(out, "\\%c", c);
        else if (c < 0x20) fprintf(out, "\\u%04x", c);
        else fputc(c, out);
    }
    fputc('"', out);
}
static void write_reply(const char *id, const char *command, const ot_state *s) {
    char path[MAX_PATH], tmp[MAX_PATH];
    snprintf(path, sizeof path, "%sreplies", g_host->data_dir);
    CreateDirectoryA(path, NULL);
    snprintf(path, sizeof path, "%sreplies\\%s.json", g_host->data_dir, id);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *out = fopen(tmp, "wb");
    if (!out) return;
    fprintf(out, "{\"id\":");
    json_append(out, id, strlen(id));
    fprintf(out, ",\"cmd\":");
    json_append(out, command, strlen(command));
    fprintf(out, ",\"frame\":%llu,\"time\":%.3f,\"lines\":[", (unsigned long long)s->frame, s->time_s);
    const char *line = g_capture;
    bool first = true;
    while (*line) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        if (!first) fputc(',', out);
        first = false;
        json_append(out, line, len);
        line += len + (end ? 1 : 0);
    }
    fprintf(out, "]}\n");
    fclose(out);
    MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING);
}

static void poll_commands(const ot_state *s) {
    char path[MAX_PATH], taken[MAX_PATH];
    snprintf(path, sizeof path, "%scmd.txt", g_host->data_dir);
    snprintf(taken, sizeof taken, "%scmd.txt.taken", g_host->data_dir);
    DeleteFileA(taken);
    if (!MoveFileA(path, taken)) return;  // no command file
    FILE *in = fopen(taken, "rt");
    if (!in) return;
    char line[512];
    while (fgets(line, sizeof line, in)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0]) continue;
        char id[48] = {0};
        char *command = line;
        if (line[0] == '@') {  // "@<id> <command>": reply in replies\<id>.json (tools/otlib.py)
            int used = 0;
            sscanf(line + 1, "%47s%n", id, &used);
            command = line + 1 + used;
            while (*command == ' ') command++;
            for (char *c = id; *c; c++)
                if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_' || *c == '-')) *c = '_';
        }
        if (!id[0]) {
            run_command(s, command);
            continue;
        }
        char saved[512];
        snprintf(saved, sizeof saved, "%s", command);
        g_capture_len = 0;
        g_capture[0] = 0;
        g_capturing = true;
        g_cmd_reply_id = id;
        run_command(s, command);
        g_cmd_reply_id = nullptr;
        g_capturing = false;
        write_reply(id, saved, s);
    }
    fclose(in);
    DeleteFileA(taken);
}

static bool g_restore_net_pending;

// Every core log line also goes to the F2 console (ui.h console_push): modules get a copy of the host with this log.
static ot_host g_wrapped_host;
static void (*g_original_log)(const char *fmt, ...);
static void core_log(const char *fmt, ...) {
    static char line[8192];  // `status` lines are long; the game thread logs, other threads rarely (they share it: keep short)
    char local[1024];
    bool game_thread = GetCurrentThreadId() == g_init_thread;
    char *buffer = game_thread ? line : local;
    size_t size = game_thread ? sizeof line : sizeof local;
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, size, fmt, args);
    va_end(args);
    g_original_log("%s", buffer);
    console_push(buffer);
    if (game_thread) capture_line(buffer);
}

extern "C" __declspec(dllexport) int ot_core_init(const ot_host *host) {
    if (!host || host->api_version != OT_API_VERSION) return 0;
    g_wrapped_host = *host;
    g_original_log = host->log;
    g_wrapped_host.log = core_log;
    host = &g_wrapped_host;
    g_host = host;
    g_next_state_write = g_next_cmd_poll = 0;
    g_init_thread = GetCurrentThreadId();
    module_base = (uintptr_t)GetModuleHandleA(NULL);
    g_addr_log = g_host->log;
    g_build_state = -1;
    build_ok();  // selects the VA table before anything touches game memory
    g_host->log("[core] init (build " OT_GIT_REV ", compiled " __DATE__ " " __TIME__ ")");
    net::set_log(g_host->log);
    identity::init(g_host);  // player key for roles and bans (docs/04 "Player keys and roles")
    device_key::init(g_host);
    config_load();
    persist_open();
    persist_restore();
    props_init(host);
    net::set_raycast_handler(props_ground);  // the server's raycasts for plugins (docs/18 "Raycast")
    traffic_init(host);
    rules_init();
    jobs_init(host);
    job_events::init(host);
    server_menu::init(host);
    warp_init(host);
    damage_init(host);
    ui_init(host);  // before modules that register UI callbacks
    nametags_init(host);
    mapdots_init(host);  // players on the world map / minimap (docs/15 "Map dots")
    chat::init(host);  // text chat (docs/04 "Chat")
    chat_ui_init();
    cplugins_init(host);  // client plugins from the joined server (docs/18 "Client plugins")
    upd::init(host);      // after config_load (update_url)
    logsend::init(host);  // after config_load (update_url, upload_logs)
    stats::init(host);    // after config_load (public_map)
    net::set_update_handler(upd::server_request);  // CLIENT_UPDATE from the server admin (docs/16 "Pushed updates")
    g_restore_net_pending = true;  // needs the host clock: done on the first frame
    return 1;
}

// Where a frame fault happened: logged by the filter, then the host disables the core as before.
static const char *g_frame_stage = "?";
static int frame_fault_filter(EXCEPTION_POINTERS *info) {
    uintptr_t ip = (uintptr_t)info->ExceptionRecord->ExceptionAddress;
    uintptr_t addr =
        info->ExceptionRecord->NumberParameters >= 2 ? (uintptr_t)info->ExceptionRecord->ExceptionInformation[1] : 0;
    HMODULE module = NULL;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)ip, &module) &&
        module) {
        GetModuleFileNameA(module, path, sizeof path);
    }
    const char *file_name = strrchr(path, '\\');
    file_name = file_name ? file_name + 1 : path;
    unsigned long long offset = module ? ip - (uintptr_t)module : 0;
    if (module == GetModuleHandleA(NULL)) offset += 0x140000000ull;  // game: log as a VA like our docs
    if (g_host)
        g_host->log("[core] FRAME FAULT 0x%08lx in '%s' at %s+0x%llx, data addr %p (veh %p, trl %p, sp %d)",
                    info->ExceptionRecord->ExceptionCode, g_frame_stage, file_name, offset, (void *)addr, g_vehicle, g_trailer,
                    (int)g_spawn_state);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void core_frame_body(const ot_state *s);
extern "C" __declspec(dllexport) void ot_core_frame(const ot_state *s) {
    __try {
        core_frame_body(s);
    } __except (frame_fault_filter(GetExceptionInformation())) {
    }
}

static void core_frame_body(const ot_state *s) {
    g_frame_stage = "start";
    if (g_next_state_write == 0) log_build();  // once per load
    if (g_restore_net_pending) {
        g_restore_net_pending = false;
        persist_restore_net(s->time_s);
    }
    g_frame_stage = "rv_restore";
    rv_restore_once();  // before net_tick: the rv network glue needs its restored slots
    g_frame_stage = "net_tick";
    net_tick(s);  // before tick_spawn: may spawn/release, and move_net samples the freshest packets
    g_frame_stage = "stats";
    stats::tick(s, net::my_id() != 0);
    g_frame_stage = "job_events";
    job_events::tick(s, net::my_id());
    g_frame_stage = "server_menu";
    server_menu::frame(s);
    g_frame_stage = "clock";
    clock_tick(s->time_s);
    clock_follow(s->time_s, s->paused != 0);
    g_frame_stage = "rules";
    rules_frame(s);
    g_frame_stage = "traffic";
    traffic_frame(s);
    g_frame_stage = "tick_spawn";
    tick_spawn(s);
    g_frame_stage = "rv";
    tick_rv(s);
    g_frame_stage = "props";
    static bool props_hook_tried;  // server props can arrive without a "model" command; try once per core load
    if (props_frame() && !g_draw_hook.target && !props_hook_tried) {
        props_hook_tried = true;
        hook_on();
    }
    g_frame_stage = "trace";
    trace_frame(s);
    g_frame_stage = "watch";
    tick_watch();
    tick_gps_watch();
    tick_fatigue();
    tick_memrec(s);
    devcmd_frame(s);
    g_frame_stage = "stats";
    if (g_draw_fault && g_draw_on) {
        g_draw_on = false;
        g_host->log("[core] draw call faulted; drawing disabled (hook stays)");
    }
    static bool shadow_fault_logged, trailer_draw_fault_logged, trailer_shadow_fault_logged;
    if (g_shadow_fault && !shadow_fault_logged) {
        shadow_fault_logged = true;
        g_host->log("[core] shadow call faulted; shadows disabled");
    }
    if (g_trailer_draw_fault && !trailer_draw_fault_logged) {
        trailer_draw_fault_logged = true;
        g_host->log("[core] trailer draw faulted; trailer drawing disabled");
    }
    if (g_trailer_shadow_fault && !trailer_shadow_fault_logged) {
        trailer_shadow_fault_logged = true;
        g_host->log("[core] trailer shadow faulted; trailer shadow disabled");
    }
    static unsigned last_calls;
    static double next_stat;
    if (g_draw_on && s->time_s >= next_stat) {
        next_stat = s->time_s + 5;
        if (g_draw_calls != last_calls)
            g_host->log("[core] draw calls: %u, shadow calls: %u, trailer draw/shadow: %u/%u", g_draw_calls, g_shadow_calls,
                        g_trailer_draw_calls, g_trailer_shadow_calls);
        last_calls = g_draw_calls;
    }
    if (s->time_s >= g_next_state_write) {
        g_frame_stage = "write_state";
        g_next_state_write = s->time_s + 0.25;
        write_state(s);
    }
    if (s->time_s >= g_next_cmd_poll) {
        g_frame_stage = "poll_commands";
        g_next_cmd_poll = s->time_s + 0.2;
        poll_commands(s);
    }
    g_frame_stage = "nametags";
    nametags_frame(s);  // camera + roster snapshot for the tag overlay (docs/15)
    g_frame_stage = "mapdots";
    mapdots_frame(s);
    g_frame_stage = "chat";
    chat::frame(s);  // resends, chat key on/off
    g_frame_stage = "plugins";
    cplugins_frame(s);
    g_frame_stage = "ui";
    ui_frame(s, run_command);  // UI snapshot + commands posted by the UI (docs/14)
    g_frame_stage = "warp";
    warp_tick(s);  // a `tp` / `move` that waited for F2 to close and the game to unpause
    g_frame_stage = "update";
    upd::tick(net::active());  // a downloaded core goes in once we're off a server (the host then hot-reloads it)
    g_frame_stage = "done";
}

// Render thread, once per presented frame (docs/14): the host has stopped calling this before ot_core_shutdown.
extern "C" __declspec(dllexport) void ot_core_ui(const ot_ui_ctx *ui) {
    ui_draw(ui);
}

// After a core fault the host calls only this (no game calls): take the code hooks out before the DLL is unloaded.
extern "C" __declspec(dllexport) void ot_core_unhook(void) {
    g_draw_on = false;
    if (g_shadow_hook.target) g_shadow_hook.remove();
    if (g_draw_hook.target) g_draw_hook.remove();
    jobs_unhook();
    traffic_gate_unhook();
    teardown_unhook();
    ai_step_unhook();
    mapdots_unhook();
}

extern "C" __declspec(dllexport) void ot_core_shutdown(void) {
    net::set_update_handler(nullptr);
    stats::shutdown();    // joins its worker
    logsend::shutdown();  // joins the log upload workers (one may be asking upd:: for an update)
    upd::shutdown();      // joins the worker thread before the dll goes
    nametags_shutdown();
    mapdots_shutdown();
    cplugins_shutdown();  // onUnload while the net and UI are still up
    chat_ui_shutdown();
    chat::shutdown();
    ui_shutdown();
    persist_save();  // before hook_off clears g_draw_on
    persist_save_net();
    net::shutdown();  // no LEAVE (the next core rejoins with the same nonce and keeps the player id); cancels a pending lookup
    trace_close();
    if (g_record) {
        fclose(g_record);
        g_record = nullptr;
        if (g_host) g_host->log("[core] net: recording stopped by the reload");
    }
    rules_shutdown();
    hook_off();        // must go before the DLL unloads (runs on the game thread)
    net::set_raycast_handler(nullptr);
    props_shutdown();  // props stay in the world and are picked up again by the next core
    traffic_shutdown();
    jobs_unhook();  // before the DLL unloads (game thread)
    job_events::shutdown();
    server_menu::shutdown();
    // Leave a spawned vehicle in the world (leaked): despawn crashed the game once (docs/03). It just stops being re-placed.
    if (g_spawn_state != SP_NONE && g_host) g_host->log("[core] leaving spawned vehicle %p in the world", g_vehicle);
    if (g_trailer_state != SP_NONE && g_host) g_host->log("[core] leaving trailer %p in the world", g_trailer);
    for (int i = 0; i < RV_MAX && g_host; i++)
        if (g_rv_slots[i].netobj)
            g_host->log("[core] leaving native rv[%d] netobj %p in the world (the next core picks it up)", i, g_rv_slots[i].netobj);
    if (g_host) g_host->log("[core] shutdown");
    g_host = NULL;
}

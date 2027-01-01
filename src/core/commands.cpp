// The command console: run_command (one line from cmd.txt or the F2 UI; the list is at the top of core.cpp) and the
// commands that have no better home (`net`, `peek`, `watch`, `cmp`, `threads`, `help`). Game thread.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core_internal.h"
#include "world/props.h"
#include "world/traffic.h"
#include "world/jobs.h"
#include "vehicle/warp.h"
#include "vehicle/damage.h"
#include "ui/nametags.h"
#include "ui/mapdots.h"
#include "net/chat.h"
#include "net/update.h"
#include "net/logsend.h"
#include "net/identity.h"
#include "net/srv.h"
#include "plugins/plugins.h"

using namespace game;

static BOOL CALLBACK find_window(HWND window, LPARAM out) {
    DWORD pid;
    DWORD thread = GetWindowThreadProcessId(window, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(window)) {
        *(DWORD *)out = thread;
        return FALSE;
    }
    return TRUE;
}

static void log_threads() {
    DWORD window_thread = 0;
    EnumWindows(find_window, (LPARAM)&window_thread);
    g_host->log("[core] threads: frame_end=%lu, core init=%lu, game window owner=%lu", GetCurrentThreadId(), g_init_thread,
                window_thread);
}

// Read-only: compare animation-related fields of the local truck and ours.
static void log_vehicle_fields(const char *who, void *vehicle) {
    void *wheels = field<void *>(vehicle, VEH_WHEELS);
    float *spin = wheels ? field<float *>(wheels, WHEELS_SPIN) : nullptr;
    uint64_t count = wheels ? field<uint64_t>(wheels, WHEELS_SPIN_COUNT) : 0;
    g_host->log("[core] %s %p: flags2a0=%08x steer690=%.3f f238=%.4f wheels=%llu spin=%.3f,%.3f,%.3f 0x25b=%u 0x698=%p 0x6a0=%p",
                who, vehicle, field<uint32_t>(vehicle, VEH_LAMPS), field<float>(vehicle, VEH_STEER),
                field<float>(vehicle, VEH_SPIN_DIVISOR), (unsigned long long)count, count > 0 ? spin[0] : 0.f,
                count > 1 ? spin[1] : 0.f, count > 2 ? spin[2] : 0.f, field<uint8_t>(vehicle, VEH_PRE_ADD_BYTE),
                field<void *>(vehicle, VEH_STEER_HELPER), field<void *>(vehicle, VEH_LIGHT_HELPER));
}
static void cmd_cmp() {
    if (local_truck()) log_vehicle_fields("local", local_truck());
    if (g_spawn_state == SP_LIVE) log_vehicle_fields("ours ", g_vehicle);
}

static void cmd_net(const ot_state *s, const char *args) {
    char verb[64] = {0}, arg1[MAX_PATH] = {0}, arg2[64] = {0}, arg3[64] = {0};
    int count = sscanf(args, "%63s %259s %63s %63s", verb, arg1, arg2, arg3);
    if (count >= 2 && !strcmp(verb, "connect")) {  // connect <host> [port] [name]
        int port = count >= 3 ? atoi(arg2) : 0;  // 0 = none given
        if (port < 0 || port > 65535 || (count >= 3 && !port && strcmp(arg2, "0"))) {
            g_host->log("[core] net: bad port");
            return;
        }
        g_auto_paused = false;  // a manual connect is wanted; auto-connect may take over again after a disconnect
        g_auto_session = false;
        net::connect(arg1, (uint16_t)port, count >= 4 ? arg3 : g_config.name, 0, s->time_s);
    } else if (count >= 1 && !strcmp(verb, "disconnect")) {
        net::disconnect(true);
        net_release("disconnect");
        g_auto_paused = true;
        g_auto_session = false;
        if (g_config.autoconnect && g_config.host[0])
            g_host->log("[core] net: auto-connect paused (`net connect` or `config reload` resumes it)");
    } else if (count >= 1 && !strcmp(verb, "trust")) {  // the server has another key than before or is an old one, and that's fine
        bool old = net::old_server(), trusted = net::trust_server();
        if (trusted && old) {
            g_auto_paused = false;
            g_host->log("[core] net: ok, the old login is fine on this server");
            net::join_again(s->time_s);
        } else if (trusted) {
            g_auto_paused = false;
            g_host->log("[core] net: ok, join it again");
        } else {
            g_host->log("[core] net: nothing to trust, no server had another key than before or the old login");
        }
    } else if (count >= 1 && !strcmp(verb, "info")) {  // info [host] [port]
        const char *host = count >= 2 ? arg1 : g_config.host;
        int port = count >= 3 ? atoi(arg2) : count >= 2 ? 0 : g_config.port;
        if (!port) port = otp::DEFAULT_PORT;
        if (!host[0]) {
            g_host->log("[core] net: info <host> [port] (no server in config.ini)");
            return;
        }
        net::query_info(host, (uint16_t)port, s->time_s);
    } else if (count >= 1 && !strcmp(verb, "status")) {
        g_host->log("[core] net: %s", net::status_text());
        net::status(s->time_s);
        g_host->log("[core] net: slot -> player %u, vehicle %p state %d mode %d%s, trailers %s, recording %s", g_net_player, g_vehicle,
                    (int)g_spawn_state, (int)g_move, g_net_hidden ? " HIDDEN" : "", g_net_trailers ? "on" : "off",
                    g_record ? "yes" : "no");
    } else if (count >= 1 && !strcmp(verb, "sync")) {  // net sync [1|2]: remote smoothing mode (docs/04 "Sync quality")
        if (count >= 2) net::set_sync_mode(atoi(arg1));
        net::sync_counters counters;
        net::get_sync_counters(&counters);
        g_host->log("[core] net: sync mode %d (config `sync` keeps it across reloads); %llu frames, %.1f%% extrapolated, %.1f%% held, "
                    "%llu teleports, mean delay %.0f ms",
                    net::sync_mode(), (unsigned long long)counters.frames,
                    counters.frames ? 100.0 * counters.extrapolated / counters.frames : 0.0,
                    counters.frames ? 100.0 * counters.held / counters.frames : 0.0, (unsigned long long)counters.teleports,
                    counters.frames ? 1000.0 * counters.delay_sum / counters.frames : 0.0);
    } else if (count >= 1 && !strcmp(verb, "hz")) {  // net hz [n|server]: override our STATE rate (testing), or follow the server
        if (count >= 2) {
            int hz = !strcmp(arg1, "server") ? 0 : atoi(arg1);
            g_send_hz_override = hz <= 0 ? 0 : hz > otp::MAX_STATE_HZ ? otp::MAX_STATE_HZ : hz;
        }
        g_host->log("[core] net: sending STATE at %d Hz (%s; server asks for %d)", send_hz(),
                    g_send_hz_override ? "`net hz` override, `net hz server` to follow the server" : "the server's", net::server_state_hz());
    } else if (count >= 2 && !strcmp(verb, "trailers")) {
        g_net_trailers = !strcmp(arg1, "on");
        g_host->log("[core] net: remote trailers %s", g_net_trailers ? "ON" : "off");
    } else if (count >= 2 && !strcmp(verb, "record")) {  // record <file>|off
        if (g_record) {
            fclose(g_record);
            g_record = nullptr;
            g_host->log("[core] net: recording stopped (%u rows)", g_record_rows);
        }
        if (!strcmp(arg1, "off")) return;
        char path[MAX_PATH];
        if (strchr(arg1, ':') || arg1[0] == '\\' || arg1[0] == '/') snprintf(path, sizeof path, "%s", arg1);
        else snprintf(path, sizeof path, "%s%s", g_host->data_dir, arg1);
        g_record = fopen(path, "wt");
        g_record_rows = 0;
        if (!g_record) {
            g_host->log("[core] net: can't open %s", path);
            return;
        }
        fprintf(g_record, "t,pid,flags,x,y,z,qw,qx,qy,qz,vx,vy,vz,steer,speed,rpm,tx,ty,tz,tqw,tqx,tqy,tqz\n");
        g_host->log("[core] net: recording the local truck at %u Hz to %s (replay: tools/fake_client.py replay <file> in the server repo)", otp::STATE_HZ,
                    path);
    } else {
        g_host->log("[core] net: connect <host> [port] [name] | disconnect | status | info [host] [port] | trailers on|off | record "
                    "<file>|off");
    }
}

// Read-only: `peek <game va> [+off ...]` follows the pointer chain (*p + off for each +off) and dumps 8 qwords at the end.
static void cmd_peek(const char *args) {
    char *end;
    uint64_t va = strtoull(args, &end, 16);
    if (va < 0x140000000ull) {
        g_host->log("[core] peek: give a game VA (0x14...)");
        return;
    }
    uintptr_t addr = (uintptr_t)game_addr(va);
    while (*end == ' ') end++;
    while (*end == '+') {
        uint64_t offset = strtoull(end + 1, &end, 16), value;
        if (!peek_u64(addr, &value)) {
            g_host->log("[core] peek: unreadable at %p", (void *)addr);
            return;
        }
        g_host->log("[core] peek: *%p = %016llx", (void *)addr, (unsigned long long)value);
        if (!value) {
            g_host->log("[core] peek: null, stop");
            return;
        }
        addr = (uintptr_t)value + offset;
        while (*end == ' ') end++;
    }
    for (int i = 0; i < 8; i++) {
        uint64_t value;
        if (!peek_u64(addr + 8 * i, &value)) {
            g_host->log("[core] peek: unreadable at %p", (void *)(addr + 8 * i));
            return;
        }
        g_host->log("[core] peek: %p +%02x: %016llx", (void *)addr, 8 * i, (unsigned long long)value);
    }
}

// `watch on|off`: log the player's light/horn state words whenever they change (docs/05 "Local writer").
// veh+0x2a0 = light mask (synced as-is), slot+0x248 = horn bits (0x14 -> lights bit 6, 0x18 -> bit 7),
// veh+0x6a0 -> +0x3c = light helper byte, slot+0x234/+0x1bc and +0x438/+0x450 = the other replicated inputs.
constexpr size_t LIGHT_HELPER_BYTE = 0x3c;
constexpr actor_off SLOT_HORN_BITS{0x248}, SLOT_INPUT_234{0x234}, SLOT_INPUT_1BC{0x1bc}, SLOT_INPUT_438{0x438}, SLOT_INPUT_450{0x450}, SLOT_SOUND_3{0x1e8e0};
static bool g_watch;
void tick_watch() {
    if (!g_watch) return;
    void *ctrl = game_ctrl();
    uint64_t slot = 0, vehicle = 0, helper = 0, horn_word = 0, lamp_word = 0, input_438 = 0, input_450 = 0;
    uint8_t input_234 = 0, input_1bc = 0, helper_byte = 0;
    if (!ctrl || !peek_u64((uintptr_t)ctrl + CTRL_LOCAL_SLOT, &slot) || !slot) return;
    if (!peek_u64(slot + SLOT_TRUCK, &vehicle) || !vehicle) return;
    peek_u64(vehicle + VEH_LAMPS, &lamp_word);
    peek_u64(slot + SLOT_HORN_BITS, &horn_word);
    peek_u8(slot + SLOT_INPUT_234, &input_234);
    peek_u8(slot + SLOT_INPUT_1BC, &input_1bc);
    peek_u64(slot + SLOT_INPUT_438, &input_438);
    peek_u64(slot + SLOT_INPUT_450, &input_450);
    if (peek_u64(vehicle + VEH_LIGHT_HELPER, &helper) && helper) peek_u8(helper + LIGHT_HELPER_BYTE, &helper_byte);
    // "state == 2" of three sound objects hanging off the slot (horn candidates).
    uint8_t sounds[3] = {0, 0, 0};
    const size_t SOUND_SLOTS[3] = {SLOT_HORN_SOUND, SLOT_AIR_HORN_SOUND, SLOT_SOUND_3};  // not static: build-mapped offsets
    for (int i = 0; i < 3; i++) {
        uint64_t sound = 0, state = 0;
        if (peek_u64(slot + SOUND_SLOTS[i], &sound) && sound && peek_u64(sound + SOUND_STATE, &state)) sounds[i] = (uint8_t)state;
    }
    static uint8_t prev_sounds[3] = {0xff, 0xff, 0xff};
    if (memcmp(sounds, prev_sounds, 3)) {
        g_host->log("[core] watch: sound objs +1e730=%u +1e740=%u +1e8e0=%u", sounds[0], sounds[1], sounds[2]);
        memcpy(prev_sounds, sounds, 3);
    }
    uint32_t lights = (uint32_t)lamp_word, horn = (uint32_t)horn_word;
    float value_438 = 0, value_450 = 0;
    memcpy(&value_438, &input_438, 4);
    memcpy(&value_450, &input_450, 4);
    static uint32_t prev_lights = 0xffffffff, prev_horn = 0xffffffff;
    static uint8_t prev_helper_byte = 0xff, prev_234 = 0xff, prev_1bc = 0xff;
    static float prev_438 = -1, prev_450 = -1;
    if (lights == prev_lights && horn == prev_horn && helper_byte == prev_helper_byte && input_234 == prev_234 &&
        input_1bc == prev_1bc && value_438 == prev_438 && value_450 == prev_450)
        return;
    g_host->log("[core] watch: veh+2a0=%08x (chg %08x)  slot+248=%08x (chg %08x)  helper+3c=%02x  slot+234=%02x +1bc=%02x  +438=%.3f "
                "+450=%.3f",
                lights, prev_lights == 0xffffffff ? 0 : lights ^ prev_lights, horn, prev_horn == 0xffffffff ? 0 : horn ^ prev_horn,
                helper_byte, input_234, input_1bc, value_438, value_450);
    prev_lights = lights;
    prev_horn = horn;
    prev_helper_byte = helper_byte;
    prev_234 = input_234;
    prev_1bc = input_1bc;
    prev_438 = value_438;
    prev_450 = value_450;
}

// `help`: the command list (short form of the one at the top of this file), for the F2 console.
static void cmd_help() {
    static const char *const lines[] = {
        "ping | pos | build | threads | info | local | config | config reload",
        "net connect <host> [port] [name] | net disconnect | net status | net trust | net info [host] [port] | net sync [1|2]",
        "net trailers on|off | net record <file.csv>|off | collide on|off | remote [mode clone|rv]",
        "update | update check | update install | logs | logs send | key | key export | key import <file> | key link",
        "spawn [m right] | despawn | trailer | trailer off | spawnmode clone|share | move circle|follow|park|stop",
        "weather | weather sync on|off | clock | clock sync on|off | clock set HH:MM",
        "gps | gps to <x> <z> | gps add ... | gps mark | gps clear | damage | repair [truck|trailer|cargo|all] [fixable]",
        "rules | money | money add <n> | money set <n> | trace <file>|off",
        "fatigue | fatigue <min> | fatigue break <min> | fatigue reset | fatigue hold [min]|off | fatigue [break] sim on|off",
        "job status | job cancel [yes] | job get <src_city> <dst_city> | job take ... | move [m] | tp <user>|at <x> <y> <z> [heading]|cancel | users | traffic [dump|off|on|local|net on|off]",
        "nametags on|off | cam ... | model spawn|list|despawn ... | roadevents ... | watch on|off",
        "chat <text> | chat say <text> | chat clear | chat key <key|off>",
        "test: status | shot [name] [scale] [png|jpg] | shot at <me|id|name> [m] | input set|pulse|release|status|list | quit",
        "debug: hook on|off | peek <va> [+off ...] | defdump [trailer] [file] | cargodump | memrec <s> <file> | rvspawn | rvinfo",
    };
    g_host->log("[core] commands (same as cmd.txt):");
    for (const char *line : lines) g_host->log("  %s", line);
}

// One command line (from cmd.txt, or posted by the UI with ui_post_command). Game thread.
void run_command(const ot_state *s, char *line) {
    for (size_t n = strlen(line); n && (line[n - 1] == ' ' || line[n - 1] == '\t'); n--) line[n - 1] = 0;  // (cmd's `echo x & y` adds one)
    g_host->log("[core] cmd: %s", line);
    if (!build_ok() && strcmp(line, "ping") && strcmp(line, "pos") && strcmp(line, "build") && strcmp(line, "threads") &&
        strcmp(line, "help") && strncmp(line, "net", 3) && strncmp(line, "config", 6) && strncmp(line, "update", 6) &&
        strncmp(line, "logs", 4) && strcmp(line, "key") && strncmp(line, "key ", 4) && strcmp(line, "status") && strncmp(line, "shot", 4) && strncmp(line, "input", 5) &&
        strcmp(line, "quit")) {
        g_host->log("[core] refused on this game build (only help, ping, pos, build, threads, net, config, update, logs, key, status, "
                    "shot, input, quit)");
        return;
    }
    if (!strcmp(line, "ping")) {
        g_host->log("[core] pong");
    } else if (!strcmp(line, "help")) {
        cmd_help();
    } else if (!strcmp(line, "status")) {
        cmd_status(s);
    } else if (!strncmp(line, "shot", 4) && (line[4] == 0 || line[4] == ' ')) {
        cmd_shot(s, line + 4);
    } else if ((!strncmp(line, "input", 5) && (line[5] == 0 || line[5] == ' ')) || !strcmp(line, "quit")) {
        cmd_host(line);
    } else if (!strcmp(line, "pos")) {
        log_pos(s);
    } else if (!strcmp(line, "build")) {
        log_build();
    } else if (!strncmp(line, "update", 6) && (line[6] == 0 || line[6] == ' ')) {
        upd::command(line + 6);
    } else if (!strncmp(line, "logs", 4) && (line[4] == 0 || line[4] == ' ')) {
        logsend::command(line + 4);
    } else if (!strncmp(line, "key", 3) && (line[3] == 0 || line[3] == ' ')) {
        identity::command(line + 3);
    } else if (!strcmp(line, "threads")) {
        log_threads();
    } else if (!strcmp(line, "local")) {
        cmd_local(s);
    } else if (!strncmp(line, "spawn", 5) && (line[5] == 0 || line[5] == ' ')) {
        cmd_spawn(line[5] ? (float)atof(line + 6) : 6.0f);
    } else if (!strcmp(line, "despawn")) {
        cmd_despawn();
    } else if (!strcmp(line, "trailer")) {
        cmd_trailer();
    } else if (!strcmp(line, "trailer off")) {
        if (g_trailer_state == SP_NONE) g_host->log("[core] trailer: none");
        else trailer_remove("trailer off");
    } else if (!strcmp(line, "info")) {
        cmd_info();
    } else if (!strcmp(line, "config reload")) {
        config_load();
        g_auto_paused = false;
        g_auto_next_try = 0;
    } else if (!strcmp(line, "config refresh")) {  // the UI changed config.ini: re-read, keep auto-connect's pause and `remote mode`
        bool remote_rv = g_remote_rv, overridden = g_remote_override;
        config_load();
        if (overridden) {
            g_remote_rv = remote_rv;
            g_remote_override = true;
        }
    } else if (!strcmp(line, "config")) {
        g_host->log("[core] config: server '%s' name '%s' autoconnect %s%s; %s", srv::address(g_config.host, g_config.port).c_str(), g_config.name,
                    g_config.autoconnect ? "on" : "off", g_auto_paused ? " (paused)" : "", net::status_text());
    } else if (!strcmp(line, "cargodump")) {
        cmd_cargodump();
    } else if (!strncmp(line, "peek ", 5)) {
        cmd_peek(line + 5);
    } else if (!strncmp(line, "traffic", 7) && (line[7] == 0 || line[7] == ' ')) {
        traffic_cmd(s, line + 7);
    } else if (!strncmp(line, "rvspawn", 7) && (line[7] == 0 || line[7] == ' ')) {
        cmd_rvspawn(line + 7);
    } else if (!strncmp(line, "rvdespawn", 9) && (line[9] == 0 || line[9] == ' ')) {
        cmd_rvdespawn(line + 9);
    } else if (!strcmp(line, "rvinfo")) {
        rv_info_all();
    } else if (!strncmp(line, "rvvel", 5)) {
        g_rv_vel = strstr(line + 5, "on") != nullptr;
        g_host->log("[core] rv: velocity %s", g_rv_vel ? "on" : "off");
    } else if (!strncmp(line, "rvsteer", 7) && (line[7] == 0 || line[7] == ' ')) {
        cmd_rvsteer(line + 7);
    } else if (!strncmp(line, "remote", 6) && (line[6] == 0 || line[6] == ' ')) {
        cmd_remote(line + 6);
    } else if (!strncmp(line, "rvmove", 6)) {
        cmd_rvmove(line + 6);
    } else if (!strncmp(line, "rvstep", 6)) {
        cmd_rvstep(line + 6);
    } else if (!strncmp(line, "rvghost", 7)) {
        cmd_rvghost(line + 7);
    } else if (!strncmp(line, "rvhide", 6)) {
        if (strstr(line + 6, "on")) g_rv_hide_blocked = true;
        else if (strstr(line + 6, "off")) g_rv_hide_blocked = false;
        g_host->log("[core] rv: blocked spot %s", g_rv_hide_blocked ? "hides the rv (the game's way)" : "keeps it drawn, as a ghost");
    } else if (!strncmp(line, "rvclock", 7)) {
        g_rv_clock = strstr(line + 7, "off") == nullptr;
        g_host->log("[core] rv: clock %s", g_rv_clock ? "on" : "off");
    } else if (!strncmp(line, "weather", 7) && (line[7] == 0 || line[7] == ' ')) {
        cmd_weather(line + 7);
    } else if (!strncmp(line, "roadevents", 10) && (line[10] == 0 || line[10] == ' ')) {
        cmd_roadevents(s, line + 10);
    } else if (!strncmp(line, "clock", 5) && (line[5] == 0 || line[5] == ' ')) {
        cmd_clock(line + 5, s->time_s);
    } else if (!strncmp(line, "memrec ", 7)) {
        cmd_memrec(s, line + 7);
    } else if (!strncmp(line, "model", 5) && (line[5] == 0 || line[5] == ' ')) {
        props_cmd(line + 5);
        if (props_any() && !g_draw_hook.target) hook_on();
    } else if (!strncmp(line, "gps", 3) && (line[3] == 0 || line[3] == ' ')) {
        cmd_gps(s, line + 3);
    } else if (!strncmp(line, "cam", 3) && (line[3] == 0 || line[3] == ' ')) {
        nametags_cmd(line + 3);
    } else if (!strncmp(line, "mapdots", 7) && (line[7] == 0 || line[7] == ' ')) {
        mapdots_cmd(line + 7);
    } else if (!strncmp(line, "nametags", 8) && (line[8] == 0 || line[8] == ' ')) {
        nametags_tags_cmd(line + 8);
    } else if (!strncmp(line, "chat", 4) && (line[4] == 0 || line[4] == ' ')) {
        chat::command(line + 4);  // chat <text> | chat say <text> | chat clear | chat key <key|off> (docs/04 "Chat")
    } else if (!strncmp(line, "plugins", 7) && (line[7] == 0 || line[7] == ' ')) {
        cplugins_cmd(line + 7);  // plugins [list] | accept | decline | reload | forget (docs/18 "Client plugins")
    } else if (!strncmp(line, "job", 3) && (line[3] == 0 || line[3] == ' ')) {
        jobs_cmd(line + 3, s);
    } else if (!strncmp(line, "fatigue", 7) && (line[7] == 0 || line[7] == ' ')) {
        cmd_fatigue(line + 7);
    } else if (!strcmp(line, "rules")) {
        cmd_rules();
    } else if (!strncmp(line, "money", 5) && (line[5] == 0 || line[5] == ' ')) {
        cmd_money(line + 5);
    } else if (!strncmp(line, "trace", 5) && (line[5] == 0 || line[5] == ' ')) {
        cmd_trace(line + 5, s->time_s);
    } else if (!strcmp(line, "damage") || (!strncmp(line, "repair", 6) && (line[6] == 0 || line[6] == ' '))) {
        damage_cmd(line);
    } else if (!strcmp(line, "watch on")) {
        g_watch = true;
        g_host->log("[core] watch on");
    } else if (!strcmp(line, "watch off")) {
        g_watch = false;
        g_host->log("[core] watch off");
    } else if (!strcmp(line, "cmp")) {
        cmd_cmp();
    } else if (!strncmp(line, "flags ", 6) && strcmp(line, "flags off") && g_spawn_state == SP_LIVE) {
        g_forced_lamps = (uint32_t)strtoul(line + 6, nullptr, 16);
        g_force_lamps = true;
        g_host->log("[core] forcing veh+0x2a0 = %08x", g_forced_lamps);
    } else if (!strcmp(line, "flags off")) {
        g_force_lamps = false;
        g_host->log("[core] flags no longer forced");
    } else if (!strcmp(line, "wheeldbg")) {
        g_wheel_debug_frames = 5;
    } else if (!strcmp(line, "update off")) {
        g_update_tick = false;
        g_host->log("[core] per-frame update OFF");
    } else if (!strcmp(line, "steer flip")) {
        g_steer_sign = -g_steer_sign;
        g_host->log("[core] steering sign %+.0f", g_steer_sign);
    } else if (!strcmp(line, "move") || (!strncmp(line, "move ", 5) && line[5] && strchr("0123456789-+.", line[5]))) {
        warp_jump(line + 4, s);  // the player
    } else if (!strncmp(line, "move", 4) && (line[4] == 0 || line[4] == ' ')) {
        cmd_move(line[4] ? line + 5 : "");  // the spawned truck
    } else if (!strncmp(line, "tp ", 3) || !strcmp(line, "tp")) {
        warp_tp(line + 2, s);
    } else if (!strcmp(line, "users")) {
        warp_users(s);
    } else if (!strcmp(line, "hook on")) {
        hook_on();
    } else if (!strcmp(line, "hook off")) {
        hook_off();
    } else if (!strcmp(line, "shadow on")) {
        g_shadow_off = false;
        g_host->log("[core] shadow ON");
    } else if (!strcmp(line, "shadow off")) {
        g_shadow_off = true;
        g_host->log("[core] shadow OFF");
    } else if (!strncmp(line, "defdump", 7) && (line[7] == 0 || line[7] == ' ')) {
        cmd_defdump(line[7] ? line + 8 : nullptr);
    } else if (!strncmp(line, "spawnlist ", 10)) {
        cmd_spawnlist(line + 10);
    } else if (!strcmp(line, "spawnmode clone")) {
        g_spawn_clone = true;
        g_host->log("[core] spawn mode: clone");
    } else if (!strcmp(line, "spawnmode share")) {
        g_spawn_clone = false;
        g_host->log("[core] spawn mode: share");
    } else if (!strcmp(line, "collide on") || !strcmp(line, "net collide on")) {
        g_collision = true;
        apply_collision("command");
    } else if (!strcmp(line, "collide off") || !strcmp(line, "net collide off")) {
        g_collision = false;
        apply_collision("command");
    } else if (!strcmp(line, "tick on")) {
        g_update_tick = true;
        g_host->log("[core] per-frame update ON");
    } else if (!strcmp(line, "tick off")) {
        g_update_tick = false;
        g_host->log("[core] per-frame update OFF");
    } else if (!strncmp(line, "net", 3) && (line[3] == 0 || line[3] == ' ')) {
        cmd_net(s, line[3] ? line + 4 : "");
    } else {
        g_host->log("[core] unknown command");
    }
}

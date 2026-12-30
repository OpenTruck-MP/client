// AI traffic: read the game's own cars (docs/09 "Car fields"), lock the game's traffic off, the `traffic` commands.
// Sending our cars: traffic_send.cpp; receiving and drawing other players' cars: traffic_recv.cpp.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>

#include "traffic.h"
#include "traffic_cars.h"
#include "../game.h"
#include "../net/net.h"
#include "shared/otp.h"

using namespace game;

static const ot_host *g_host;

// ---- reading the game's cars ----
// traffic_u *(0x1436b8dc0): own cars at +0xf8 (16-byte {veh*, flags}), count +0x100. traffic_ai_vehicle_t (vtable 0x1422da610):
// +0x28 placement_t, +0x48/+0x54 per-model vec3 (bounding box by the look of it), +0x70 type index, +0x210 traffic chassis
// model (lights u32 +0x1c0: 0x20 brake, 0x40/0x80 blinkers, 0x03 headlights; flags +0x1b8), +0x389 MP mode,
// +0x410 traffic_vehicle definition (anonymous clone: `accessories` +0x10 = body + wheel data_paths, `color` palette +0x1f8),
// +0x420 id (reused after a despawn).
constexpr uint64_t TRAFFIC_PTR = 0x1436b8dc0, VT_TRAFFIC_AI_VEH = 0x1422da610;
constexpr size_t TRAFFIC_ENTRY_SIZE = 16;
constexpr traffic_off TRAFFIC_CARS{0xf8}, TRAFFIC_CAR_COUNT{0x100};
constexpr size_t TM_LIGHTS = 0x1c0, TM_FLAGS = 0x1b8, TD_ACCS = 0x10, TD_COLORS = 0x1f8;
constexpr car_off TV_PLACE{0x28}, TV_BOX{0x48}, TV_TYPE{0x70}, TV_MODEL{0x210}, TV_MODE{0x389}, TV_DEF{0x410}, TV_ID{0x420};

bool traffic_read_car(void *vehicle, game_car *car) {
    __try {
        uint8_t *v = (uint8_t *)vehicle;
        if (*(void **)v != (void *)game_addr(VT_TRAFFIC_AI_VEH)) return false;
        car->vehicle = vehicle;
        car->id = *(uint32_t *)(v + TV_ID);
        car->mode = v[TV_MODE];
        car->type = *(int32_t *)(v + TV_TYPE);
        memcpy(&car->place, v + TV_PLACE, sizeof car->place);
        memcpy(car->box, v + TV_BOX, sizeof car->box);
        car->model = *(void **)(v + TV_MODEL);
        car->def = *(void **)(v + TV_DEF);
        car->lights = car->model ? *(uint32_t *)((uint8_t *)car->model + TM_LIGHTS) : 0;
        car->model_flags = car->model ? *(uint32_t *)((uint8_t *)car->model + TM_FLAGS) : 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// All own cars of the traffic manager; -1 when there is no manager (no profile loaded) or the list looks wrong.
int traffic_read_cars(game_car *out, int max) {
    uint64_t manager, entries, count;
    if (!peek_u64((uintptr_t)game_addr(TRAFFIC_PTR), &manager) || !manager) return -1;
    if (!peek_u64(manager + TRAFFIC_CARS, &entries) || !peek_u64(manager + TRAFFIC_CAR_COUNT, &count) || count > 1000 ||
        (count && !entries))
        return -1;
    int found = 0;
    for (uint64_t i = 0; i < count && found < max; i++) {
        uint64_t vehicle, flags;
        if (!peek_u64(entries + TRAFFIC_ENTRY_SIZE * i, &vehicle) || !peek_u64(entries + TRAFFIC_ENTRY_SIZE * i + 8, &flags) ||
            !vehicle)
            continue;
        if (!traffic_read_car((void *)vehicle, &out[found])) continue;
        out[found].entry_flags = flags;
        found++;
    }
    return found;
}
static void def_desc(void *def, bool with_accessories, char *out, size_t out_size) {
    __try {
        void *accs = (uint8_t *)def + TD_ACCS, *colors = (uint8_t *)def + TD_COLORS;
        int len = snprintf(out, out_size, "class=%s colors=%llu", desc_name(unit_desc(def)), (unsigned long long)arr_size(colors));
        const float *color = field<const float *>(colors, ARR_DATA);
        for (uint64_t i = 0; with_accessories && color && i < arr_size(colors) && i < 8 && len > 0 && (size_t)len < out_size; i++)
            len += snprintf(out + len, out_size - len, " (%.3f %.3f %.3f)", color[3 * i], color[3 * i + 1], color[3 * i + 2]);
        for (uint64_t i = 0; with_accessories && i < arr_size(accs) && i < 16 && len > 0 && (size_t)len < out_size; i++) {
            void *acc = arr_get(accs, i);
            if (acc) len += snprintf(out + len, out_size - len, " [%s %s]", desc_name(unit_desc(acc)), str_get((uint8_t *)acc + ACC_PATH));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        snprintf(out, out_size, "(fault reading definition)");
    }
}
void traffic_car_world(const game_car &car, double world[3]) {
    world[0] = world_x(car.place);
    world[1] = car.place.y;
    world[2] = world_z(car.place);
}

// ---- `traffic dump` (phase 0): one line per car; speed from the position change since the previous dump ----
static void dump(const ot_state *s) {
    struct sample {
        void *vehicle;
        uint32_t id;
        double time, x, y, z;
    };
    static sample previous[MAX_CARS], current[MAX_CARS];
    static int previous_count;
    static game_car cars[MAX_CARS];
    int count = traffic_read_cars(cars, MAX_CARS);
    if (count < 0) {
        g_host->log("[traffic] no traffic manager (or unreadable)");
        return;
    }
    g_host->log("[traffic] own cars %d, player at (%.1f, %.1f, %.1f)", count, s->x, s->y, s->z);
    int current_count = 0;
    for (int i = 0; i < count; i++) {
        const game_car &car = cars[i];
        double world[3];
        traffic_car_world(car, world);
        double dist = sqrt((world[0] - s->x) * (world[0] - s->x) + (world[1] - s->y) * (world[1] - s->y) +
                           (world[2] - s->z) * (world[2] - s->z));
        char speed_text[32] = "-";
        for (int k = 0; k < previous_count; k++)
            if (previous[k].vehicle == car.vehicle && previous[k].id == car.id && s->time_s > previous[k].time &&
                s->time_s - previous[k].time < 30) {
                double dx = world[0] - previous[k].x, dy = world[1] - previous[k].y, dz = world[2] - previous[k].z;
                snprintf(speed_text, sizeof speed_text, "%.1f",
                         sqrt(dx * dx + dy * dy + dz * dz) / (s->time_s - previous[k].time) * 3.6);
                break;
            }
        char def_text[1536] = "";
        if (car.def) def_desc(car.def, dist < 150, def_text, sizeof def_text);
        g_host->log("[traffic] [%d] %p fl=%llx id=%u type=%d mode=%u world(%.1f, %.1f, %.1f) dist=%.0f q(%.3f %.3f %.3f %.3f) "
                    "speed=%s km/h lights=%08x mflags=%08x model=%p def=%p %s",
                    i, car.vehicle, (unsigned long long)car.entry_flags, car.id, car.type, car.mode, world[0], world[1], world[2],
                    dist, car.place.qw, car.place.qx, car.place.qy, car.place.qz, speed_text, car.lights, car.model_flags,
                    car.model, car.def, def_text);
        if (current_count < MAX_CARS) current[current_count++] = {car.vehicle, car.id, s->time_s, world[0], world[1], world[2]};
    }
    memcpy(previous, current, sizeof(current[0]) * current_count);
    previous_count = current_count;
}

// `traffic chain`: read-only. The spawn spec a car keeps (1.61.3.18, from the convoy receive path 0x14097b240 that fills them on a
// remote car, docs/09 "Convoy's ai_vehicle path"): +0x510 vehicle chain string, +0x530 trailer chain string, +0x508 u32,
// +0x55c u16 variant, +0x560 f32, +0x564 u8, +0x568 ptr. Do the game's own cars fill them too?
constexpr size_t TD_BASE = 0x290;
constexpr car_off TV_CHAIN{0x510}, TV_TRAILER_CHAIN{0x530}, TV_SPEC_U32{0x508}, TV_VARIANT{0x55c}, TV_SPEC_F{0x560}, TV_SPEC_B{0x564}, TV_SPEC_P{0x568};
static void chain_text(void *str, char *out, size_t size) {
    const char *data = *(const char **)((uint8_t *)str + 8);
    uint32_t len = *(uint32_t *)((uint8_t *)str + 0x10);
    if (!data || IsBadReadPtr(data, 1) || len > 400) {
        snprintf(out, size, "<%p len %u>", data, len);
        return;
    }
    snprintf(out, size, "'%.*s'", (int)len, data);
}
static void dump_chains(const ot_state *s) {
    static game_car cars[MAX_CARS];
    int count = traffic_read_cars(cars, MAX_CARS);
    if (count < 0) {
        g_host->log("[traffic] no traffic manager (or unreadable)");
        return;
    }
    for (int i = 0; i < count; i++) {
        uint8_t *v = (uint8_t *)cars[i].vehicle;
        char chain[440], trailers[440];
        __try {
            chain_text(v + TV_CHAIN, chain, sizeof chain);
            chain_text(v + TV_TRAILER_CHAIN, trailers, sizeof trailers);
            void *def = cars[i].def, *base = def ? *(void **)((uint8_t *)def + TD_BASE) : nullptr;
            g_host->log("[traffic] chain [%d] id=%u mode=%u chain=%s trailers=%s u32=%08x variant=%u f=%.3f b=%u p=%p base=%p (%s) %s",
                        i, cars[i].id, cars[i].mode, chain, trailers, *(uint32_t *)(v + TV_SPEC_U32), *(uint16_t *)(v + TV_VARIANT),
                        *(float *)(v + TV_SPEC_F), v[TV_SPEC_B], *(void **)(v + TV_SPEC_P), base,
                        base && !IsBadReadPtr(base, 16) ? desc_name(unit_desc(base)) : "-",
                        cars[i].def ? "" : "(no def)");
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_host->log("[traffic] chain [%d] %p: fault while reading", i, cars[i].vehicle);
        }
    }
    g_host->log("[traffic] chain: %d cars, player at (%.0f, %.0f)", count, s->x, s->z);
}

// ---- `g_traffic` lock (docs/09 "Turning traffic off"): the game's own density cvar, held at 0 ----
// cvar_t (static, 0x142d4eab0; lookup by name 0x1401caff0): +0 vtable 0x142223c00 (+8 = set(cvar, str) 0x14031eb40), +8 name,
// +0x90 type (2 = float), +0x98 on-change callback (set stores the string only when it returns true; g_traffic's own
// 0x14041c080 range-checks and pushes the density to the traffic manager via 0x14056c040), +0xa1 forced-default flag,
// +0xb1 value string (what config.cfg saves), +0x116 cached-value valid, +0x118 cached value (float getter 0x1401dc850),
// +0x120 redirect. Off = callback -> a game `return false` stub (menu/console changes are refused), cache = 0, push 0 (the
// manager despawns its cars at once). The value string stays the user's, so local = original callback, drop the cache,
// push the re-parsed value. Only game addresses are written, so the lock survives a core reload or fault unchanged.
constexpr uint64_t CVAR_TRAFFIC = 0x142d4eab0, VT_CVAR = 0x142223c00, FN_TRAFFIC_CB = 0x14041c080,
                   FN_CVAR_FLOAT = 0x1401dc850, FN_TRAFFIC_DENSITY = 0x14056c040;
constexpr size_t CV_NAME = 0x8, CV_TYPE = 0x90, CV_CB = 0x98, CV_VALUE_TEXT = 0xb1, CV_CACHED = 0x116, CV_VALUE = 0x118,
                 CV_REDIRECT = 0x120;
static int g_config_mode = TRAFFIC_OFF;  // config.ini `traffic`
static int g_command_mode = -1;          // `traffic off|on|local` (until `config reload`)
static int g_server_mode = -1;           // the server's setting while joined (-1 = none)
static bool g_offline = true;            // not on a server (or still joining after OFFLINE_GRACE): plain single player
static double g_unjoined_since = -1;     // when we stopped being joined (-1 = joined / not seen yet)
constexpr double OFFLINE_GRACE = 20;     // joining (no internet keeps retrying) or a dropped session for this long = offline
static int g_rule_density = -1;          // the server's rule: held at this instead of 0 while traffic is on (-1 = none)
static void *g_pushed_manager;           // traffic manager we last pushed the density to
static float g_pushed_density;
static double g_next_lock_check;

static uint8_t *traffic_cvar() {
    __try {
        uint8_t *cvar = game_addr(CVAR_TRAFFIC);
        if (*(void **)cvar != game_addr(VT_CVAR) || strcmp((char *)cvar + CV_NAME, "g_traffic") || *(int *)(cvar + CV_TYPE) != 2 ||
            *(void **)(cvar + CV_REDIRECT) || memcmp(game_addr(FN_RET_FALSE), "\x32\xc0\xc3", 3))  // xor al, al; ret
            return nullptr;
        return cvar;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
static void push_density(void *manager, float density) {
    __try {
        game_fn<void(void *, float)>(FN_TRAFFIC_DENSITY)(manager, density);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[traffic] fault pushing density %.2f to the manager %p", density, manager);
    }
}
static int effective_mode() {
    if (g_server_mode == TRAFFIC_OFF) return TRAFFIC_OFF;  // the server decides while we're joined
    if (g_command_mode >= 0) return g_command_mode;        // `traffic off` still works on a server that allows traffic
    if (g_offline) return TRAFFIC_LOCAL;                   // config `off` is for multiplayer; offline = the game's own traffic
    return g_server_mode == TRAFFIC_LOCAL ? TRAFFIC_LOCAL : g_config_mode;  // server "local" (or --traffic auto) beats config off
}
static void lock_tick(double now, bool force) {
    if (!force && now < g_next_lock_check) return;
    g_next_lock_check = now + 0.5;
    static bool warned;
    uint8_t *cvar = traffic_cvar();
    if (!cvar) {
        if (!warned) g_host->log("[traffic] g_traffic cvar not recognised (game build?); traffic lock unavailable");
        warned = true;
        return;
    }
    void **callback = (void **)(cvar + CV_CB);
    bool locked = *callback == game_addr(FN_RET_FALSE);
    uint64_t manager_addr = 0;
    peek_u64((uintptr_t)game_addr(TRAFFIC_PTR), &manager_addr);
    void *manager = (void *)manager_addr;
    float target = effective_mode() == TRAFFIC_OFF ? 0.0f : (float)g_rule_density;  // < 0: the player's own
    if (target >= 0) {
        if (!locked) {
            if (*callback && *callback != game_addr(FN_TRAFFIC_CB)) {
                if (!warned) g_host->log("[traffic] g_traffic has a foreign callback %p; not locking", *callback);
                warned = true;
                return;
            }
            *callback = game_addr(FN_RET_FALSE);
            g_pushed_manager = nullptr;
            g_host->log("[traffic] g_traffic locked at %.0f (your setting '%s' is kept)", target, (char *)cvar + CV_VALUE_TEXT);
        }
        *(float *)(cvar + CV_VALUE) = target;
        cvar[CV_CACHED] = 1;
        if (manager && (manager != g_pushed_manager || target != g_pushed_density)) {
            uint64_t cars = 0;
            peek_u64(manager_addr + TRAFFIC_CAR_COUNT, &cars);
            push_density(manager, target);
            g_pushed_manager = manager;
            g_pushed_density = target;
            g_host->log("[traffic] traffic manager %p: density %.0f (it had %llu cars)", manager, target, (unsigned long long)cars);
        }
    } else if (locked) {
        *callback = game_addr(FN_TRAFFIC_CB);
        cvar[CV_CACHED] = 0;
        float density = game_fn<float(void *)>(FN_CVAR_FLOAT)(cvar);
        if (manager) push_density(manager, density);
        g_pushed_manager = nullptr;
        g_host->log("[traffic] AI traffic local: g_traffic unlocked, back to your %.2f", density);
    }
}
// `traffic density <0..10>`: this session only. Writes the cached value, so the user's own setting (the string) stays in config.cfg.
static void density_cmd(const char *arg) {
    float density = 0;
    if (sscanf(arg, "%f", &density) != 1 || !(density >= 0 && density <= 10)) {
        g_host->log("[traffic] density: want 0..10");
        return;
    }
    uint8_t *cvar = traffic_cvar();
    if (!cvar || *(void **)(cvar + CV_CB) == game_addr(FN_RET_FALSE)) {
        g_host->log("[traffic] density: %s", cvar ? "traffic is off, or the server decides" : "g_traffic not recognised");
        return;
    }
    *(float *)(cvar + CV_VALUE) = density;
    cvar[CV_CACHED] = 1;
    uint64_t manager = 0;
    peek_u64((uintptr_t)game_addr(TRAFFIC_PTR), &manager);
    if (manager) push_density((void *)manager, density);
    g_host->log("[traffic] density %.2f for this session (your setting '%s' is kept)", density, (char *)cvar + CV_VALUE_TEXT);
}
static const char *mode_name(int mode) { return mode == TRAFFIC_OFF ? "off" : mode == TRAFFIC_LOCAL ? "local" : "-"; }
void traffic_set_config(int mode) {
    g_config_mode = mode;
    g_command_mode = -1;
    g_next_lock_check = 0;
}
void traffic_set_rule_density(int density) {
    if (density == g_rule_density) return;
    g_rule_density = density;
    g_next_lock_check = 0;
}
void traffic_set_server(int mode) {
    if (mode == g_server_mode) return;
    g_server_mode = mode;
    g_next_lock_check = 0;
    g_host->log("[traffic] server traffic setting: %s", mode_name(mode));
}

// ---- entry points ----
void traffic_init(const ot_host *host) {
    g_host = host;
    traffic_recv_init();
    traffic_handover_init();
    traffic_tags_init();
}
void traffic_shutdown() {
    traffic_tags_shutdown();
    traffic_gate_unhook();  // before the DLL unloads: the patched gate calls into it
    teardown_unhook();
    ai_step_unhook();
    traffic_handover_shutdown();
    traffic_ai_shutdown();
    traffic_recv_shutdown();
}

void traffic_frame(const ot_state *s) {
    int server_mode = net::server_traffic_mode();  // otp::TM_OFF/TM_LOCAL match TRAFFIC_OFF/TRAFFIC_LOCAL
    traffic_set_server(server_mode == otp::TM_OFF ? TRAFFIC_OFF : server_mode == otp::TM_LOCAL ? TRAFFIC_LOCAL : -1);
    bool joined = net::my_id() != 0;
    if (joined) g_unjoined_since = -1;
    else if (g_unjoined_since < 0) g_unjoined_since = s->time_s;
    bool offline = !joined && (!net::active() || s->time_s - g_unjoined_since > OFFLINE_GRACE);
    if (offline != g_offline) {
        g_offline = offline;
        g_next_lock_check = 0;
        g_host->log("[traffic] %s", offline ? "offline: single-player traffic rules" : "on a server: multiplayer traffic rules");
    }
    lock_tick(s->time_s, false);
    traffic_gate_tick(s);
    teardown_hook_tick();
    ai_step_hook_tick();
    traffic_send_frame(s, joined, effective_mode() == TRAFFIC_LOCAL);
    traffic_recv_frame(s);
    traffic_ai_frame(s);
    traffic_handover_frame(s);
    traffic_cleanup_frame(s, joined && effective_mode() == TRAFFIC_LOCAL);
    traffic_tags_frame(s);
    traffic_trailer_frame();
}

void traffic_cmd(const ot_state *s, const char *args) {
    while (*args == ' ') args++;
    if (!*args || !strcmp(args, "dump")) {
        dump(s);
    } else if (!strcmp(args, "lane") || !strncmp(args, "adopt", 5) || !strncmp(args, "handover", 8)) {
        traffic_handover_cmd(s, args);
    } else if (!strncmp(args, "trailers", 8) || !strncmp(args, "aitrailer", 9)) {
        traffic_trailer_cmd(s, args);
    } else if (!strncmp(args, "ai", 2)) {
        traffic_ai_cmd(s, args);
    } else if (!strcmp(args, "chain")) {
        dump_chains(s);
    } else if (!strcmp(args, "remote")) {
        traffic_recv_list(s);
        traffic_send_status();
    } else if (!strncmp(args, "tags", 4)) {
        traffic_tags_cmd(args + 4);
    } else if (!strncmp(args, "cleanup", 7)) {
        traffic_cleanup_cmd(args + 7);
    } else if (!strncmp(args, "suppress", 8)) {
        traffic_gate_cmd(args + 8);
    } else if (!strcmp(args, "draw on") || !strcmp(args, "draw off")) {
        traffic_recv_draw(!strcmp(args, "draw on"));
    } else if (!strcmp(args, "off") || !strcmp(args, "on") || !strcmp(args, "local")) {
        g_command_mode = !strcmp(args, "off") ? TRAFFIC_OFF : TRAFFIC_LOCAL;
        lock_tick(s->time_s, true);
        g_host->log("[traffic] mode %s by command (config %s, server %s, in effect %s)", mode_name(g_command_mode),
                    mode_name(g_config_mode), mode_name(g_server_mode), mode_name(effective_mode()));
    } else if (!strncmp(args, "density ", 8)) {
        density_cmd(args + 8);
    } else if (!strcmp(args, "mode")) {
        uint8_t *cvar = traffic_cvar();
        g_host->log("[traffic] mode: config %s, command %s, server %s%s, in effect %s; g_traffic %s value '%s' cached %u/%.2f",
                    mode_name(g_config_mode), mode_name(g_command_mode), mode_name(g_server_mode), g_offline ? " (offline)" : "",
                    mode_name(effective_mode()), !cvar ? "unknown" : *(void **)(cvar + CV_CB) == game_addr(FN_RET_FALSE) ? "locked" : "free",
                    cvar ? (char *)cvar + CV_VALUE_TEXT : "", cvar ? cvar[CV_CACHED] : 0, cvar ? *(float *)(cvar + CV_VALUE) : 0.0f);
    } else if (!strncmp(args, "net ", 4) && traffic_send_cmd(args)) {
    } else {
        g_host->log("[traffic] usage: traffic [dump] | traffic off|on|local|mode | traffic density <0..10> | traffic remote | traffic net on|off|auto | "
                    "traffic draw on|off | traffic chain | traffic lane | traffic adopt test|info | traffic handover [on|off] | traffic cleanup [on|off] | traffic tags on|off|dist <m> | "
                    "traffic aispawn <chain> | aidespawn | aiinfo");
    }
}

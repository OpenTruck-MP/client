// The game world shared through the server (docs/08): weather (`weather` commands, the server's WEATHER applied by
// weather_tick) and road events (`roadevents`). The time of day stays in core.cpp (clock_tick, inlined in the frame loop).
// Game thread.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "../core_internal.h"

using namespace game;

// ---- world weather (docs/08 "Weather") ----
// `weather`                       dump the environment's weather fields (read-only, one line)
// `weather set <0|1> [i|f]`        game's set_weather(env, idx, forced) 0x1404f20f0 (i = interpolated, f = forced, default)
// `weather apply <idx> <p0> <p1> <n0> <n1> <mix> <wtimer> <ctimer>`
//                                  forced set_weather, then copy the profile pair/next pair/mix/timers from another PC's
//                                  `weather` line and refresh the environment (0x1404e71e0)
// `weather sky`                    the server's sky seed, what is applied and the variant on screen (world/sky.cpp)
// environment (game_ctrl+0x998, docs/08 table)
constexpr size_t ENV_SEED = 0x2a38, ENV_CLIMATE = 0x2ab8, ENV_CLIMATE_TARGET = 0x2ac0, ENV_WEATHER = 0x3e78,
                 ENV_WEATHER_TARGET = 0x3e7c, ENV_CLOCK_MINUTES = 0x3e80, ENV_CLOCK_SECONDS = 0x3e84, ENV_PROFILE_MIX = 0x3f28,
                 ENV_PROFILE_A = 0x4568, ENV_PROFILE_B = 0x456c, ENV_NEXT_PROFILE_A = 0x4570, ENV_NEXT_PROFILE_B = 0x4574,
                 ENV_WEATHER_TIMER = 0x4578, ENV_TRANSITION = 0x457c, ENV_CHANGE_TIMER = 0x4588, ENV_CLOCK_LOCK = 0x4714;
static bool g_weather_sync = true;  // follow the server's WEATHER (weather_tick)
static uint8_t *env_obj() {
    void *ctrl = game_ctrl();
    return ctrl ? field<uint8_t *>(ctrl, CTRL_ENVIRONMENT) : nullptr;
}
static void weather_dump(const char *why) {
    uint8_t *env = env_obj();
    if (!env) {
        g_host->log("[core] weather: no environment (profile not loaded?)");
        return;
    }
    __try {
        uint8_t *econ = economy();
        uint32_t game_minutes = econ ? field<uint32_t>(econ, ECON_MINUTES) : 0;
        uint32_t day_minutes = field<uint32_t>(env, ENV_CLOCK_MINUTES) % 1440;
        g_host->log("[core] weather(%s): idx %d/%d pair %d %d next %d %d mix %.3f wtimer %.2f ctimer %.2f trans %d rain %.3f "
                    "seed %08x envlock %d clock %02u:%02u+%.1fs econ %u (day %u %02u:%02u) climate %p/%p",
                    why, field<int32_t>(env, ENV_WEATHER), field<int32_t>(env, ENV_WEATHER_TARGET), field<int32_t>(env, ENV_PROFILE_A),
                    field<int32_t>(env, ENV_PROFILE_B), field<int32_t>(env, ENV_NEXT_PROFILE_A), field<int32_t>(env, ENV_NEXT_PROFILE_B),
                    field<float>(env, ENV_PROFILE_MIX), field<float>(env, ENV_WEATHER_TIMER), field<float>(env, ENV_CHANGE_TIMER),
                    field<int32_t>(env, ENV_TRANSITION), field<float>(env, ENV_RAIN), field<uint32_t>(env, ENV_SEED),
                    field<int32_t>(env, ENV_CLOCK_LOCK), day_minutes / 60, day_minutes % 60, field<float>(env, ENV_CLOCK_SECONDS),
                    game_minutes, game_minutes / 1440, game_minutes % 1440 / 60, game_minutes % 60, field<void *>(env, ENV_CLIMATE),
                    field<void *>(env, ENV_CLIMATE_TARGET));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] weather: read fault");
    }
}
static bool weather_call_set(uint8_t *env, int index, bool forced) {
    __try {
        game_fn<void(void *, int, char)>(FN_ENV_SET_WEATHER)(env, index, forced ? 1 : 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] weather: set_weather faulted");
        return false;
    }
}
void cmd_weather(const char *args) {
    uint8_t *env = env_obj();
    if (!env) {
        g_host->log("[core] weather: no environment (profile not loaded?)");
        return;
    }
    while (*args == ' ') args++;
    if (!*args) {
        weather_dump("now");
        uint8_t bad, seq;
        float remaining;
        if (net::weather(&bad, &seq, &remaining))
            g_host->log("[core] weather: server %s (roll %u, next in %.0f s), sync %s", bad ? "bad" : "normal", seq, remaining,
                        g_weather_sync ? "on" : "off");
        else
            g_host->log("[core] weather: no server weather, sync %s", g_weather_sync ? "on" : "off");
        return;
    }
    if (!strcmp(args, "sync on")) {
        g_weather_sync = true;
        g_host->log("[core] weather sync on");
        return;
    }
    if (!strcmp(args, "sync off")) {
        g_weather_sync = false;
        g_host->log("[core] weather sync off (the game rolls its own again once its timer runs out)");
        return;
    }
    if (!strncmp(args, "set ", 4)) {  // set <0|1> [i|f]
        int index = atoi(args + 4) & 1;
        const char *mode = strchr(args + 4, ' ');
        bool forced = !(mode && mode[1] == 'i');
        weather_dump("before");
        if (weather_call_set(env, index, forced)) weather_dump("after");
        return;
    }
    if (!strncmp(args, "apply ", 6)) {
        int index, p0, p1, n0, n1;
        float mix, weather_timer, change_timer;
        if (sscanf(args + 6, "%d %d %d %d %d %f %f %f", &index, &p0, &p1, &n0, &n1, &mix, &weather_timer, &change_timer) != 8) {
            g_host->log("[core] weather apply: need <idx> <p0> <p1> <n0> <n1> <mix> <wtimer> <ctimer>");
            return;
        }
        weather_dump("before");
        if (!weather_call_set(env, index & 1, true)) return;
        __try {
            field<int32_t>(env, ENV_PROFILE_A) = p0;
            field<int32_t>(env, ENV_PROFILE_B) = p1;
            field<int32_t>(env, ENV_NEXT_PROFILE_A) = n0;
            field<int32_t>(env, ENV_NEXT_PROFILE_B) = n1;
            field<float>(env, ENV_PROFILE_MIX) = mix;
            field<float>(env, ENV_WEATHER_TIMER) = weather_timer;
            field<float>(env, ENV_CHANGE_TIMER) = change_timer;
            game_fn<void(void *)>(FN_ENV_REFRESH)(env);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_host->log("[core] weather apply: fault");
            return;
        }
        weather_dump("after");
        return;
    }
    if (!strcmp(args, "sky")) {
        sky_dump();
        return;
    }
    g_host->log("[core] weather: usage weather | weather sky | weather set <0|1> [i|f] | weather apply <idx> <p0> <p1> <n0> <n1> <mix> <wt> <ct>");
}

// ---- road events (docs/08 "Road events") ----
// `roadevents`                     read-only: journey_events_manager_u's active records (jm+0x220, count jm+0x228, stride 0x90)
//                                  + the world-controller pointer apply registers with (*(session+0x2d0))
// `roadevents defs`                read-only: every road event definition name (jm+0x16e8 -> +0x38, array +0x18, count +0x20)
// `roadevents near`                read-only: each event's road item centre (bbox, item_center) and distance from our truck
// (no "spawn": 0x14057c6f0's 2nd arg is the console's parsed arg list {+0x18 -> +0x28 strings, +0x20 count}, not a token)
// `roadevents apply <name> <seed> <b0> <b1> <b2> <road uid> <event uid>`   (b0..b2 = the 12 B block as 3 hex u32, uids hex)
//                                  remote-spawn path 0x1408e3830(jm, item, &token, seed, &block, uid), item = 0x14048dfb0(core, road uid)
// `roadevents remove <event uid>`  0x1408e3b80(jm, uid)
constexpr uint64_t JM_PTR = 0x1436b8dc8, TOKEN_TABLES = 0x1430517a0;
constexpr uint64_t FN_RE_APPLY = 0x1408e3830, FN_RE_REMOVE = 0x1408e3b80, FN_MAP_ITEM_BY_UID = 0x14048dfb0;
constexpr size_t JM_EVENTS = 0x220, JM_COUNT = 0x228, JM_NEXT_UID = 0x240, JM_DEFS = 0x16e8, RE_STRIDE = 0x90;
constexpr size_t DEFS_LIBRARY = 0x38, LIBRARY_DEFS = 0x18, LIBRARY_COUNT = 0x20;  // jm+0x16e8 -> +0x38 -> {defs, count}
// one active road event record (RE_STRIDE bytes)
constexpr size_t RE_ITEM = 0x00, RE_BLOCK = 0x08 /* u32[3]; +0 also read as f32 */, RE_DEF = 0x18, RE_SET = 0x74, RE_SEED = 0x78,
                 RE_UID = 0x80, RE_FLAG = 0x88;
// map item: type byte, bounding box (f32 min x,y,z / max x,y,z, in-game 2026-10-11), uid, flags (bit 0 = loaded)
constexpr size_t ITEM_TYPE = 0x0a, ITEM_BOX_MIN = 0x0c, ITEM_BOX_MAX = 0x20, ITEM_UID = 0x40, ITEM_FLAGS = 0x5f;
constexpr uint8_t ITEM_TYPE_ROAD = 3;
constexpr size_t TOKEN_TABLE_DATA = 0x00, TOKEN_TABLE_STRIDE = 0x88;
// Name token of a journey_events_road_event_u, same as 0x14012be90(&out, def+0xc, def) for a non-zero string id (plain reads,
// no game call): tables[(id >> 20) & 0x7ff] -> {u64 *data, ..., u8 stride at +0x88}; token = data[(id & 0xffff) * stride + stride - 1].
static uint64_t re_def_token(uint8_t *def) {
    uint32_t id = field<uint32_t>(def, UNIT_NAME_ID);
    if (!id) return 0;
    uint8_t *table = ((uint8_t **)game_addr(TOKEN_TABLES))[(id >> 20) & 0x7ff];
    if (!table) return 0;
    uint32_t stride = field<uint8_t>(table, TOKEN_TABLE_STRIDE);
    return field<uint64_t *>(table, TOKEN_TABLE_DATA)[(uint64_t)(id & 0xffff) * stride + stride - 1];
}
static uint8_t *jm_obj() { return *(uint8_t **)game_addr(JM_PTR); }
static void re_log_fault(const char *what) {
    g_host->log("[core] roadevents %s: FAULT 0x%08x at %p (game VA 0x%llx), data %p", what, g_fault_code, (void *)g_fault_ip,
                (unsigned long long)(g_fault_ip - module_base + 0x140000000ull), (void *)g_fault_addr);
}
static void roadevents_list() {
    uint8_t *jm = jm_obj(), *world = world_ctrl();
    if (!jm) {
        g_host->log("[core] roadevents: no journey events manager (profile not loaded?)");
        return;
    }
    __try {
        uint8_t *events = field<uint8_t *>(jm, JM_EVENTS);
        uint64_t count = field<uint64_t>(jm, JM_COUNT);
        g_host->log("[core] roadevents: jm %p, %llu active, next uid %llu, session %p, wc (session+0x2d0) %p", jm,
                    (unsigned long long)count, (unsigned long long)field<uint64_t>(jm, JM_NEXT_UID), world,
                    world ? field<void *>(world, WC_GRID) : nullptr);
        for (uint64_t i = 0; i < count && i < 64; i++) {
            uint8_t *event = events + i * RE_STRIDE, *item = field<uint8_t *>(event, RE_ITEM), *def = field<uint8_t *>(event, RE_DEF);
            char name[13] = "?";
            uint64_t token = def ? re_def_token(def) : 0;
            if (token) otp::token_str(token, name);
            g_host->log("[core] roadevent %llu: '%s' (token %016llx) road %llu (type %u, loaded %u) seed %08x block %08x %08x %08x "
                        "(f %.3f) uid %llu set %d flag %u",
                        (unsigned long long)i, name, (unsigned long long)token,
                        item ? (unsigned long long)field<uint64_t>(item, ITEM_UID) : 0ull, item ? field<uint8_t>(item, ITEM_TYPE) : 0,
                        item ? field<uint8_t>(item, ITEM_FLAGS) & 1 : 0, field<uint32_t>(event, RE_SEED),
                        field<uint32_t>(event, RE_BLOCK), field<uint32_t>(event, RE_BLOCK + 4), field<uint32_t>(event, RE_BLOCK + 8),
                        field<float>(event, RE_BLOCK), (unsigned long long)field<uint64_t>(event, RE_UID),
                        field<int32_t>(event, RE_SET), field<uint8_t>(event, RE_FLAG));
            g_host->log("[core] roadevent %llu: as command: roadevents apply %s %x %x %x %x %llx %llx", (unsigned long long)i, name,
                        field<uint32_t>(event, RE_SEED), field<uint32_t>(event, RE_BLOCK), field<uint32_t>(event, RE_BLOCK + 4),
                        field<uint32_t>(event, RE_BLOCK + 8), item ? (unsigned long long)field<uint64_t>(item, ITEM_UID) : 0ull,
                        (unsigned long long)field<uint64_t>(event, RE_UID));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] roadevents: read fault");
    }
}
static void roadevents_defs() {
    uint8_t *jm = jm_obj();
    if (!jm) {
        g_host->log("[core] roadevents: no journey events manager");
        return;
    }
    __try {
        uint8_t *library = field<uint8_t *>(field<uint8_t *>(jm, JM_DEFS), DEFS_LIBRARY);
        uint8_t **defs = field<uint8_t **>(library, LIBRARY_DEFS);
        uint64_t count = field<uint64_t>(library, LIBRARY_COUNT);
        char line[1024];
        int len = 0;
        for (uint64_t i = 0; i < count && i < 256; i++) {
            char name[13] = "?";
            uint64_t token = re_def_token(defs[i]);
            if (token) otp::token_str(token, name);
            len += snprintf(line + len, sizeof line - len, " %s", name);
            if (len > 900 || i + 1 == count) {
                g_host->log("[core] roadevents defs (%llu):%s", (unsigned long long)count, line);
                len = 0;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] roadevents defs: read fault");
    }
}
static void item_center(uint8_t *item, float *x, float *y, float *z) {
    *x = (field<float>(item, ITEM_BOX_MIN) + field<float>(item, ITEM_BOX_MAX)) / 2;
    *y = (field<float>(item, ITEM_BOX_MIN + 4) + field<float>(item, ITEM_BOX_MAX + 4)) / 2;
    *z = (field<float>(item, ITEM_BOX_MIN + 8) + field<float>(item, ITEM_BOX_MAX + 8)) / 2;
}
static void roadevents_near(const ot_state *s) {
    uint8_t *jm = jm_obj();
    if (!jm) {
        g_host->log("[core] roadevents: no journey events manager");
        return;
    }
    __try {
        uint8_t *events = field<uint8_t *>(jm, JM_EVENTS);
        uint64_t count = field<uint64_t>(jm, JM_COUNT);
        for (uint64_t i = 0; i < count && i < 64; i++) {
            uint8_t *event = events + i * RE_STRIDE, *item = field<uint8_t *>(event, RE_ITEM), *def = field<uint8_t *>(event, RE_DEF);
            if (!item) continue;
            char name[13] = "?";
            uint64_t token = def ? re_def_token(def) : 0;
            if (token) otp::token_str(token, name);
            float x, y, z;
            item_center(item, &x, &y, &z);
            g_host->log("[core] roadevent %llu '%s' uid %llu road %llx: centre %.0f %.0f %.0f, %.0f m from us (box %.0f x %.0f m)",
                        (unsigned long long)i, name, (unsigned long long)field<uint64_t>(event, RE_UID),
                        (unsigned long long)field<uint64_t>(item, ITEM_UID), x, y, z,
                        sqrtf((x - s->x) * (x - s->x) + (z - s->z) * (z - s->z)),
                        field<float>(item, ITEM_BOX_MAX) - field<float>(item, ITEM_BOX_MIN),
                        field<float>(item, ITEM_BOX_MAX + 8) - field<float>(item, ITEM_BOX_MIN + 8));
        }
        g_host->log("[core] our truck: %.1f %.1f %.1f", s->x, s->y, s->z);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] roadevents near: read fault");
    }
}
void cmd_roadevents(const ot_state *s, const char *args) {
    while (*args == ' ') args++;
    if (!*args) {
        roadevents_list();
        return;
    }
    if (!strcmp(args, "defs")) {
        roadevents_defs();
        return;
    }
    if (!strcmp(args, "near")) {
        roadevents_near(s);
        return;
    }
    uint8_t *jm = jm_obj();
    if (!jm) {
        g_host->log("[core] roadevents: no journey events manager");
        return;
    }
    if (!strncmp(args, "apply ", 6)) {
        char name[16];
        uint32_t seed, block[3];
        unsigned long long road, uid;
        uint64_t token;
        if (sscanf(args + 6, "%15s %x %x %x %x %llx %llx", name, &seed, &block[0], &block[1], &block[2], &road, &uid) != 7 ||
            !otp::token_exact(name, &token)) {
            g_host->log("[core] roadevents apply: need <name> <seed> <b0> <b1> <b2> <road uid> <event uid> (hex, as `roadevents` prints)");
            return;
        }
        __try {
            uint8_t *world = world_ctrl();
            void *item = game_fn<void *(void *, uint64_t)>(FN_MAP_ITEM_BY_UID)(game_ctrl(), road);
            g_host->log("[core] roadevents apply: road %llx -> item %p (type %u, loaded %u), wc %p", road, item,
                        item ? field<uint8_t>(item, ITEM_TYPE) : 0, item ? field<uint8_t>(item, ITEM_FLAGS) & 1 : 0,
                        world ? field<void *>(world, WC_GRID) : nullptr);
            if (!item || field<uint8_t>(item, ITEM_TYPE) != ITEM_TYPE_ROAD) {
                g_host->log("[core] roadevents apply: road item not found / not a road (not loaded here?)");
                return;
            }
            char result = game_fn<char(void *, void *, uint64_t *, uint32_t, uint32_t *, uint64_t)>(FN_RE_APPLY)(jm, item, &token,
                                                                                                                  seed, block, uid);
            g_host->log("[core] roadevents apply: returned %d", result);
        } __except (fault_filter(GetExceptionInformation())) {
            re_log_fault("apply");
            return;
        }
        roadevents_list();
        return;
    }
    if (!strncmp(args, "remove ", 7)) {
        uint64_t uid = strtoull(args + 7, nullptr, 16);
        __try {
            game_fn<void(void *, uint64_t)>(FN_RE_REMOVE)(jm, uid);
        } __except (fault_filter(GetExceptionInformation())) {
            re_log_fault("remove");
            return;
        }
        g_host->log("[core] roadevents remove %llx: done", (unsigned long long)uid);
        roadevents_list();
        return;
    }
    g_host->log("[core] roadevents: usage roadevents | defs | near | apply <name> <seed> <b0> <b1> <b2> <road> <uid> | remove <uid>");
}

// Server-rolled weather (OTP WEATHER): apply the server's index with the game's set_weather (forced for the first value of a
// session, a normal transition after that), and keep the game's own weather timer (env+0x4578, seconds) far from 0 so it
// never rolls locally. Climate (env+0x2ab8, by region) is left to the game.
static int g_weather_applied = -1;  // server seq applied this session (-1 = none yet)
void weather_tick() {
    uint8_t bad, seq;
    float remaining;
    sky_tick(g_weather_sync);
    if (!g_weather_sync || !net::weather(&bad, &seq, &remaining)) {
        g_weather_applied = -1;
        return;
    }
    uint8_t *env = env_obj();
    if (!env) return;
    int target;
    __try {
        target = field<int32_t>(env, ENV_WEATHER_TARGET);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    if (target != bad) {
        bool forced = g_weather_applied < 0;
        g_host->log("[core] weather: server says %s; %s change", bad ? "bad" : "normal", forced ? "forced" : "interpolated");
        if (!weather_call_set(env, bad, forced)) {
            g_weather_sync = false;
            g_host->log("[core] weather sync off after a fault");
            return;
        }
    }
    g_weather_applied = seq;
    __try {
        if (field<float>(env, ENV_WEATHER_TIMER) < 600.0f) field<float>(env, ENV_WEATHER_TIMER) = 3600.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

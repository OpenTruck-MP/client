// The server's rules (RULES, docs/04 "Rules"): fatigue, fines, fuel, speed limiter and the amount of AI traffic, the same for
// everyone on a server. Each one is one of the game's own switches, held at the server's value like g_traffic in traffic.cpp:
// the callback refuses menu changes and only the cached value is written. The player's own setting stays in config.cfg and
// comes back when they leave, also after a crash.
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <initializer_list>

#include "../core_internal.h"
#include "../net/chat.h"
#include "../net/net.h"
#include "../plugins/plugins.h"
#include "../ui/mapzones.h"
#include "job_market.h"
#include "rules_state.h"
#include "traffic.h"

using namespace game;

// ---- game (1.61.3.1) ----
// Int cvars without a callback, read through FN_CVAR_INT every time (layout in traffic.cpp): g_police = offences cost money (the fine
// gate 0x14082e340), g_use_speed_limiter. The limiter is on (0x1405ea1b0) when its cvar is, or the truck
// forces it; the engine (0x1409ec8a0), cruise control (0x1409f63f0) and gearbox (0x1409e5ed0) read the cap from the slot each frame,
// in km/h. Only a truck being set up writes it (0x1405d8dac).
// Fuel has no off switch: g_fuel_simulation 0 only means a simpler use, by distance (0x14064aec0). So "no fuel use" holds the
// level itself, the vehicle unit's fuel_relative (0..1), which the physics lowers each step (0x1406461e0). On = the game as it is.
struct held_switch {
    uint64_t va;
    const char *name;
    otp::rule_id rule;
    bool failed;
};
static held_switch g_switches[] = {
    {0x142d3f910, "g_fatigue", otp::RULE_FATIGUE},
    {0x142d3fa50, "g_mandatory_break", otp::RULE_FATIGUE},
    {0x142d3f7d0, "g_police", otp::RULE_FINES},
    {0x142d52570, "g_use_speed_limiter", otp::RULE_SPEED_LIMIT},
};
constexpr uint64_t VT_CVAR = 0x142223c00;
constexpr size_t CV_NAME = 0x8, CV_TYPE = 0x90, CV_CB = 0x98, CV_VALUE_TEXT = 0xb1, CV_CACHED = 0x116, CV_VALUE = 0x118, CV_REDIRECT = 0x120;
constexpr actor_off SLOT_LIMITER_KMH{0x1f8};
constexpr vdef_off VH_FUEL{0x1b8};
constexpr float FUEL_STEP = 0.02f;  // driving takes far less than this per frame; a bigger drop is a loaded save

static rules_state g_rules;
static limit_notice g_limit_notice;
static int g_zone_limit;  // of the host's zones where the truck is (docs/04 "Host zones"), 0 = none
static double g_now;
static ULONGLONG g_next_hold;
static void *g_capped_slot;       // the player's slot whose cap we changed
static float g_own_cap, g_our_cap;
static void *g_fuel_unit;         // the truck whose level we hold
static float g_fuel;

static uint8_t *find_switch(const held_switch &s) {
    if (!build_ok()) return nullptr;
    __try {
        uint8_t *cv = game_addr(s.va);
        void *callback = *(void **)(cv + CV_CB);
        if (*(void **)cv != game_addr(VT_CVAR) || strcmp((char *)cv + CV_NAME, s.name) || *(int *)(cv + CV_TYPE) != 1 ||
            *(void **)(cv + CV_REDIRECT) || (callback && callback != game_addr(FN_RET_FALSE)) ||
            memcmp(game_addr(FN_RET_FALSE), "\x32\xc0\xc3", 3))  // xor al, al; ret
            return nullptr;
        return cv;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
static void hold(held_switch &s, int value) {
    if (s.failed) return;
    uint8_t *cv = find_switch(s);
    if (!cv) {
        if (value == rules_state::PLAYER) return;  // nothing to do, and nothing to complain about
        s.failed = true;
        g_host->log("[rules] %s not recognised (game build?), can't follow that rule", s.name);
        return;
    }
    bool held = *(void **)(cv + CV_CB) != nullptr;
    if (value == rules_state::PLAYER) {
        if (!held) return;
        *(void **)(cv + CV_CB) = nullptr;
        cv[CV_CACHED] = 0;  // the next read takes the player's own text again
        g_host->log("[rules] %s is yours again: '%s'", s.name, (char *)cv + CV_VALUE_TEXT);
        return;
    }
    if (!held) g_host->log("[rules] %s held at %d (your '%s' is kept)", s.name, value, (char *)cv + CV_VALUE_TEXT);
    *(void **)(cv + CV_CB) = game_addr(FN_RET_FALSE);
    *(int *)(cv + CV_VALUE) = value;
    cv[CV_CACHED] = 1;
}
static void hold_cap(int kmh) {  // <= 0: give the truck its own back
    if (!build_ok()) return;
    __try {
        void *ctrl = game_ctrl();
        void *slot = ctrl ? field<void *>(ctrl, CTRL_LOCAL_SLOT) : nullptr;
        if (slot != g_capped_slot) g_capped_slot = nullptr;  // that one is gone, or another profile
        if (!slot || !field<void *>(slot, SLOT_TRUCK)) return;
        float &cap = field<float>(slot, SLOT_LIMITER_KMH);
        if (kmh <= 0) {
            if (g_capped_slot && cap == g_our_cap) cap = g_own_cap;
            g_capped_slot = nullptr;
            return;
        }
        if (g_capped_slot && cap == (float)kmh) return;
        if (!g_capped_slot || cap != g_our_cap) {  // the first time, or the game set up another truck
            if (!(cap > 0)) return;                // not a cap: the game changed
            g_own_cap = cap;
        }
        g_capped_slot = slot;
        g_our_cap = cap = (float)kmh;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_capped_slot = nullptr;
    }
}
static void hold_fuel(bool on) {  // every frame. Filling up counts, using it up doesn't
    if (!on || !build_ok()) {
        g_fuel_unit = nullptr;
        return;
    }
    __try {
        void *truck = local_truck();
        void *unit = truck ? field<void *>(truck, VEH_DEF) : nullptr;
        if (!unit || unit_desc(unit) != game_addr(DESC_VEHICLE)) {
            g_fuel_unit = nullptr;
            return;
        }
        float &level = field<float>(unit, VH_FUEL);
        if (!(level >= 0 && level <= 1)) return;  // not a fuel level: the game changed
        if (unit == g_fuel_unit && level < g_fuel && g_fuel - level < FUEL_STEP) level = g_fuel;
        g_fuel_unit = unit;
        g_fuel = level;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_fuel_unit = nullptr;
    }
}
// The lowest of the server's limit and the zone's. A zone also counts when the server says "no limiter"
static int speed_limit() {
    int rule = g_rules.value[otp::RULE_SPEED_LIMIT];
    for (int zone : {g_zone_limit, g_rules.value[otp::RULE_ZONE_LIMIT]})  // the host's zones, a plugin's
        if (zone > 0 && (rule <= 0 || zone < rule)) rule = zone;
    return rule;
}
static void apply() {
    int limit = speed_limit();
    for (auto &s : g_switches) {
        int value = s.rule == otp::RULE_SPEED_LIMIT ? limit : g_rules.value[s.rule];
        hold(s, s.rule == otp::RULE_SPEED_LIMIT && value > 0 ? 1 : value);
    }
    hold_cap(limit);
    job_market_hide(g_rules.value[otp::RULE_GAME_JOBS] == 0);
    traffic_set_rule_density(g_rules.value[otp::RULE_TRAFFIC_DENSITY]);
}

static void describe(char *out, size_t size) {
    static const struct { otp::rule_id id; const char *off, *on; } words[] = {
        {otp::RULE_FATIGUE, "no fatigue", "fatigue"}, {otp::RULE_FINES, "no fines", "fines"}, {otp::RULE_FUEL, "no fuel use", "fuel use"},
        {otp::RULE_GAME_JOBS, "only this server's jobs", "the game's own jobs"}};
    size_t n = 0;
    out[0] = 0;
    for (auto &w : words)
        if (int v = g_rules.value[w.id]; v != rules_state::PLAYER) n += snprintf(out + n, size - n, "%s%s", n ? ", " : "", v ? w.on : w.off);
    int limit = g_rules.value[otp::RULE_SPEED_LIMIT], density = g_rules.value[otp::RULE_TRAFFIC_DENSITY];
    if (limit > 0) n += snprintf(out + n, size - n, "%strucks up to %d km/h (%.0f mph)", n ? ", " : "", limit, limit / 1.609344);
    if (limit == 0) n += snprintf(out + n, size - n, "%sno speed limiter", n ? ", " : "");
    if (density != rules_state::PLAYER) snprintf(out + n, size - n, "%sAI traffic %d of 10", n ? ", " : "", density);
}
static void changed() {
    char list[160], text[200];
    describe(list, sizeof list);
    g_host->log("[rules] %s", list[0] ? list : "none, your own settings");
    if (list[0]) snprintf(text, sizeof text, "This server's rules: %s", list);
    else snprintf(text, sizeof text, "No server rules any more, your own settings are back");
    chat::note(text);
    g_next_hold = 0;
}
static void on_rules(const uint8_t *body, int body_len) {
    if (g_rules.take(body, body_len, g_now)) changed();
}

void rules_init() { net::set_rules_handler(on_rules); }
void rules_frame(const ot_state *s) {
    g_now = s->time_s;
    if (g_rules.tick(net::active(), net::my_id(), g_now)) changed();
    hold_fuel(g_rules.value[otp::RULE_FUEL] == 0);
    int limit = speed_limit();
    if (g_limit_notice.tick(limit, fabs(s->speed) * 3.6, g_now)) {
        char text[100];
        bool zone = limit != g_rules.value[otp::RULE_SPEED_LIMIT];
        snprintf(text, sizeof text, zone ? "The speed limit in this zone is %d km/h (%.0f mph)" : "This server limits trucks to %d km/h (%.0f mph)", limit, limit / 1.609344);
        hud_notice(text, 6);
    }
    ULONGLONG now = GetTickCount64();
    if (now < g_next_hold) return;
    g_next_hold = now + 250;
    int zone = net::my_id() ? mapzones_limit(s->x, s->z) : g_zone_limit;  // a short dropout changes nothing
    if (!net::active()) zone = 0;
    if (zone != g_zone_limit) g_host->log("[rules] zone speed limit %d km/h", zone);
    g_zone_limit = zone;
    apply();
}
void rules_shutdown() {  // the next core gets the rules again within 5 s
    net::set_rules_handler(nullptr);
    g_rules.clear();
    g_zone_limit = 0;
    apply();
}
void cmd_rules() {
    char list[160];
    describe(list, sizeof list);
    g_host->log("[rules] %s", list[0] ? list : "none");
    for (auto &s : g_switches) {
        uint8_t *cv = find_switch(s);
        if (!cv) g_host->log("[rules] %s: not recognised", s.name);
        else g_host->log("[rules] %s: %s, the game reads %d, your own '%s'", s.name, *(void **)(cv + CV_CB) ? "held" : "free",
                         game_fn<int(void *)>(FN_CVAR_INT)(cv), (char *)cv + CV_VALUE_TEXT);
    }
    void *ctrl = build_ok() ? game_ctrl() : nullptr;
    void *slot = ctrl ? field<void *>(ctrl, CTRL_LOCAL_SLOT) : nullptr;
    if (slot) g_host->log("[rules] limiter speed %.1f km/h%s", field<float>(slot, SLOT_LIMITER_KMH), g_capped_slot ? " (ours)" : "");
    if (g_fuel_unit) g_host->log("[rules] fuel held at %.1f%%", 100 * g_fuel);
}

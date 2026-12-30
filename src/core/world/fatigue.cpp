// Fatigue ("you need to sleep") and the mandatory break: plain minute counters on the player, not in the telemetry plugin
// (docs/19).
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "../core_internal.h"

using namespace game;

// ---- game (1.61.3.1) ----
// economy (ECONOMY_PTR) +0x08 i32 (sign bit = loaded; the cheats check it), +0x18 player, +0x170 -> economy config
// (+0xc0 u32 limit, 840 min = 14 h on a default profile; both checks below use it). player (all u32 minutes, all saved):
// +0x50 fatigue = awake, +0x54 sleep_time, +0x58 time since the mandatory break, +0x5c time on break so far. Console cheats
// `fatigue` 0x1405c20f0, `sleep_time` 0x1405c23e0, `mandatory_break` 0x1405c21e0, `on_break_time` 0x1405c22e0 write them.
// Tired effects (0x1409bc970): fatigue / limit > 0.85 "getting tired", > 1.2 "you are tired" + dozing.
// Break warning (0x14088a780): limit - since_break <= 120 "mandatory_break_soon", < 0 "mandatory_break_overdue".
// Switches (cvars, int, default "1", no on-change callback; layout as in traffic.cpp): g_fatigue 0x142d3f910 = Gameplay
// "Fatigue simulation" (read each time via FN_CVAR_INT in 0x140896a20), g_mandatory_break 0x142d3fa50 = "Mandatory break
// simulation".
constexpr uint64_t CVAR_FATIGUE = 0x142d3f910, CVAR_BREAK = 0x142d3fa50, VT_CVAR = 0x142223c00;
constexpr size_t EC_LOADED = 0x08, EC_PLAYER = 0x18, EC_CONFIG = 0x170, CFG_LIMIT = 0xc0;
constexpr size_t PL_FATIGUE = 0x50, PL_SLEEP_TIME = 0x54, PL_SINCE_BREAK = 0x58, PL_ON_BREAK = 0x5c;
constexpr size_t CV_NAME = 0x8, CV_TYPE = 0x90, CV_CB = 0x98, CV_VALUE_TEXT = 0xb1, CV_VALUE_TEXT_SIZE = 0x65, CV_CACHED = 0x116,
                 CV_REDIRECT = 0x120;

static int g_config_hold = -1;   // config.ini `fatigue_hold`
static int g_command_hold = -2;  // `fatigue hold ...` (-2 = none: the config decides; -1 = off)
static ULONGLONG g_next_hold;

static uint8_t *player() {
    if (!build_ok()) return nullptr;
    __try {
        uint8_t *economy = *(uint8_t **)game_addr(ECONOMY_PTR);
        if (!economy || *(int32_t *)(economy + EC_LOADED) >= 0) return nullptr;
        return *(uint8_t **)(economy + EC_PLAYER);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
static uint32_t limit() {
    __try {
        uint8_t *config = *(uint8_t **)(*(uint8_t **)game_addr(ECONOMY_PTR) + EC_CONFIG);
        return config ? *(uint32_t *)(config + CFG_LIMIT) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
static bool held_by_server(const uint8_t *cv) { return *(void **)(cv + CV_CB) == game_addr(FN_RET_FALSE); }  // rules.cpp
static uint8_t *cvar(uint64_t va, const char *name) {
    if (!build_ok()) return nullptr;
    __try {
        uint8_t *cv = game_addr(va);
        if (*(void **)cv != game_addr(VT_CVAR) || strcmp((char *)cv + CV_NAME, name) || *(int *)(cv + CV_TYPE) != 1 ||
            (*(void **)(cv + CV_CB) && !held_by_server(cv)) || *(void **)(cv + CV_REDIRECT))
            return nullptr;
        return cv;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
static bool set_counter(size_t offset, uint32_t minutes) {
    uint8_t *p = player();
    if (!p) return false;
    __try {
        *(uint32_t *)(p + offset) = minutes;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
static int hold() { return g_command_hold != -2 ? g_command_hold : g_config_hold; }

static void status() {
    uint8_t *p = player();
    uint8_t *fat = cvar(CVAR_FATIGUE, "g_fatigue"), *brk = cvar(CVAR_BREAK, "g_mandatory_break");
    const char *fat_sim = fat ? (char *)fat + CV_VALUE_TEXT : "?", *brk_sim = brk ? (char *)brk + CV_VALUE_TEXT : "?";
    if (!p) {
        g_host->log("[fatigue] no profile loaded; g_fatigue '%s', g_mandatory_break '%s'", fat_sim, brk_sim);
        return;
    }
    uint32_t lim = limit(), awake = *(uint32_t *)(p + PL_FATIGUE), since = *(uint32_t *)(p + PL_SINCE_BREAK);
    g_host->log("[fatigue] sleep: awake %u min of %u (%.0f%%; tired over 85%%, dozing over 120%%), sleep_time %u; g_fatigue '%s'",
                awake, lim, lim ? 100.0 * awake / lim : 0.0, *(uint32_t *)(p + PL_SLEEP_TIME), fat_sim);
    g_host->log("[fatigue] break: %u min since the mandatory break, %d left (warns at 120, overdue below 0), on break %u; "
                "g_mandatory_break '%s'",
                since, (int)lim - (int)since, *(uint32_t *)(p + PL_ON_BREAK), brk_sim);
    g_host->log(hold() < 0 ? "[fatigue] hold off" : "[fatigue] both held at %d min", hold());
}

static void set_sim(uint64_t va, const char *name, bool on) {
    uint8_t *cv = cvar(va, name);
    if (!cv) {
        g_host->log("[fatigue] %s cvar not recognised (game build?)", name);
        return;
    }
    if (held_by_server(cv)) {
        g_host->log("[fatigue] the server decides %s, see `rules`", name);
        return;
    }
    snprintf((char *)cv + CV_VALUE_TEXT, CV_VALUE_TEXT_SIZE, "%d", on ? 1 : 0);  // what config.cfg saves, like the menu
    cv[CV_CACHED] = 0;                                                           // the getter re-parses the text
    g_host->log("[fatigue] %s %d (saved with your game settings, same as the Gameplay menu)", name,
                game_fn<int(void *)>(FN_CVAR_INT)(cv));
}
static bool parse_on_off(const char *v, bool *on) {
    while (*v == ' ') v++;
    if (strcmp(v, "on") && strcmp(v, "off")) return false;
    *on = !strcmp(v, "on");
    return true;
}

void fatigue_set_config_hold(int minutes) { g_config_hold = minutes < 0 ? -1 : minutes; }

// For the plugin API (plugins/api_fatigue.cpp).
bool fatigue_read(fatigue_info *out) {
    uint8_t *p = player();
    if (!p) return false;
    uint8_t *fat = cvar(CVAR_FATIGUE, "g_fatigue"), *brk = cvar(CVAR_BREAK, "g_mandatory_break");
    __try {
        out->awake = *(uint32_t *)(p + PL_FATIGUE);
        out->since_break = *(uint32_t *)(p + PL_SINCE_BREAK);
        out->on_break = *(uint32_t *)(p + PL_ON_BREAK);
        out->sleep_sim = !fat || game_fn<int(void *)>(FN_CVAR_INT)(fat) != 0;  // unrecognised = the default "1"
        out->break_sim = !brk || game_fn<int(void *)>(FN_CVAR_INT)(brk) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    out->limit = limit();
    out->hold = hold();
    return true;
}
bool fatigue_set(int awake, int since_break) {
    if (!player()) return false;
    return (awake < 0 || set_counter(PL_FATIGUE, (uint32_t)awake)) &&
           (since_break < 0 || set_counter(PL_SINCE_BREAK, (uint32_t)since_break));
}

// The shared clock runs at the server's rate everywhere (20), the game's own is 3 in cities. The counters follow the clock, so on a
// server the 14 h limit would be up after 42 real minutes, parked or not. clock_follow reports the game seconds it added to (or took
// from) what the game itself would have counted; every whole minute of them is taken out of the counters again.
void fatigue_clock_extra(double game_seconds) {
    static double extra;
    extra += game_seconds;
    int minutes = (int)(extra / 60);
    if (!minutes) return;
    extra -= minutes * 60.0;
    static constexpr size_t counters[] = {PL_FATIGUE, PL_SINCE_BREAK};
    uint8_t *p = player();
    if (!p) return;
    __try {
        for (size_t offset : counters) {
            int64_t value = (int64_t)*(uint32_t *)(p + offset) - minutes;
            *(uint32_t *)(p + offset) = value > 0 ? (uint32_t)value : 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void tick_fatigue() {
    if (hold() < 0) return;
    ULONGLONG now = GetTickCount64();
    if (now < g_next_hold) return;
    g_next_hold = now + 1000;
    set_counter(PL_FATIGUE, (uint32_t)hold());
    set_counter(PL_SINCE_BREAK, (uint32_t)hold());
}

// `fatigue` | `fatigue <min>` | `fatigue break <min>` | `fatigue reset` | `fatigue hold [min]|off` | `fatigue sim on|off` |
// `fatigue break sim on|off`
void cmd_fatigue(const char *args) {
    static const char usage[] = "[fatigue] usage: fatigue | fatigue <min> | fatigue break <min> | fatigue reset | "
                                "fatigue hold [min]|off | fatigue sim on|off | fatigue break sim on|off";
    bool on;
    while (*args == ' ') args++;
    if (!*args) {
        status();
    } else if (!strncmp(args, "sim", 3)) {
        if (parse_on_off(args + 3, &on)) set_sim(CVAR_FATIGUE, "g_fatigue", on);
        else g_host->log(usage);
    } else if (!strncmp(args, "break", 5)) {
        const char *v = args + 5;
        while (*v == ' ') v++;
        if (!strncmp(v, "sim", 3)) {
            if (parse_on_off(v + 3, &on)) set_sim(CVAR_BREAK, "g_mandatory_break", on);
            else g_host->log(usage);
        } else if (*v >= '0' && *v <= '9') {
            uint32_t minutes = (uint32_t)strtoul(v, nullptr, 10);
            if (set_counter(PL_SINCE_BREAK, minutes)) g_host->log("[fatigue] time since the mandatory break set to %u min", minutes);
            else g_host->log("[fatigue] no profile loaded");
        } else {
            g_host->log(usage);
        }
    } else if (!strcmp(args, "reset")) {
        if (set_counter(PL_FATIGUE, 0) && set_counter(PL_SINCE_BREAK, 0)) g_host->log("[fatigue] rested and break taken (both 0)");
        else g_host->log("[fatigue] no profile loaded");
    } else if (!strncmp(args, "hold", 4)) {
        const char *v = args + 4;
        while (*v == ' ') v++;
        g_command_hold = !strcmp(v, "off") ? -1 : *v ? atoi(v) : 0;
        if (g_command_hold < -1) g_command_hold = -1;
        g_next_hold = 0;
        tick_fatigue();
        g_host->log(g_command_hold < 0 ? "[fatigue] hold off" : "[fatigue] holding sleep and break at %d min", g_command_hold);
    } else if (*args >= '0' && *args <= '9') {
        uint32_t minutes = (uint32_t)strtoul(args, nullptr, 10);
        if (set_counter(PL_FATIGUE, minutes)) g_host->log("[fatigue] awake time set to %u min (0 = fully rested)", minutes);
        else g_host->log("[fatigue] no profile loaded");
    } else {
        g_host->log(usage);
    }
}

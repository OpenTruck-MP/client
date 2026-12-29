// ot.fatigue for client plugins (docs/18 "Client fatigue API"): the driver's sleep and mandatory break timers
// (world/fatigue.cpp, docs/19). get() and onFatigueChange need "telemetry" or "fatigue"; set() / reset() need "fatigue".
// The levels are the game's own warning thresholds; fatigue_frame checks them once a second.
#include <string.h>

#include "plugins_internal.h"
#include "../core_internal.h"

namespace cplug {
namespace {
constexpr double CHECK_SECS = 1;
constexpr int MAX_MINUTES = 10000;

fatigue_info g_info;              // the last reading
const char *g_sleep, *g_brk;       // the levels as of the last check, nullptr = none yet
double g_next_check;

const char *sleep_level(const fatigue_info &f) {  // thresholds: 0x1409bc970 (docs/19)
    if (!f.sleep_sim) return "off";
    if (!f.limit) return "rested";
    double ratio = (double)f.awake / f.limit;
    return ratio > 1.2 ? "tired" : ratio > 0.85 ? "tiredSoon" : "rested";
}
const char *break_level(const fatigue_info &f) {  // thresholds: 0x14088a780
    if (!f.break_sim) return "off";
    int left = (int)f.limit - (int)f.since_break;
    return left < 0 ? "overdue" : left <= 120 ? "soon" : "ok";
}

void push(lua_State *L, const fatigue_info &f) {
    lua_createtable(L, 0, 8);
    lua_pushinteger(L, f.awake);
    lua_setfield(L, -2, "awake");
    lua_pushinteger(L, f.limit);
    lua_setfield(L, -2, "limit");
    lua_pushstring(L, sleep_level(f));
    lua_setfield(L, -2, "sleep");
    lua_pushinteger(L, f.since_break);
    lua_setfield(L, -2, "sinceBreak");
    lua_pushinteger(L, (int)f.limit - (int)f.since_break);
    lua_setfield(L, -2, "breakLeft");
    lua_pushinteger(L, f.on_break);
    lua_setfield(L, -2, "onBreak");
    lua_pushstring(L, break_level(f));
    lua_setfield(L, -2, "brk");
    if (f.hold >= 0) {
        lua_pushinteger(L, f.hold);
        lua_setfield(L, -2, "held");
    }
}

int l_get(lua_State *L) {  // get() -> Fatigue?
    fatigue_info f;
    if (fatigue_read(&f)) push(L, f);
    else lua_pushnil(L);
    return 1;
}
int check_minutes(lua_State *L, const char *field) {  // values.<field>: -1 = not given
    lua_getfield(L, 1, field);
    int out = -1;
    if (!lua_isnil(L, -1)) {
        double v = luaL_checknumber(L, -1);
        if (!(v >= 0 && v <= MAX_MINUTES)) luaL_error(L, "%s: 0..%d game minutes", field, MAX_MINUTES);
        out = (int)v;
    }
    lua_pop(L, 1);
    return out;
}
int l_set(lua_State *L) {  // set({ awake?, sinceBreak? }) -> (boolean, string?)
    luaL_checktype(L, 1, LUA_TTABLE);
    int awake = check_minutes(L, "awake"), since = check_minutes(L, "sinceBreak");
    if (fatigue_set(awake, since)) {
        g_host->log("[plugin %s] fatigue set: awake %d, since break %d (-1 = unchanged)", plugin_of(L)->id.c_str(), awake, since);
        g_next_check = 0;  // onFatigueChange right away
        lua_pushboolean(L, 1);
        return 1;
    }
    lua_pushboolean(L, 0);
    lua_pushstring(L, "no profile loaded");
    return 2;
}
int l_reset(lua_State *L) {  // reset() -> boolean
    bool ok = fatigue_set(0, 0);
    if (ok) {
        g_host->log("[plugin %s] fatigue reset (rested, break taken)", plugin_of(L)->id.c_str());
        g_next_check = 0;
    }
    lua_pushboolean(L, ok);
    return 1;
}

const binding BINDINGS[] = {
    {"fatigue", "get", l_get},
    {"fatigue", "set", l_set},
    {"fatigue", "reset", l_reset},
};
}  // namespace

const binding_list FATIGUE_BINDINGS = {BINDINGS, sizeof BINDINGS / sizeof *BINDINGS};

int fatigue_frame(const char *changed[2]) {
    double now = runtime_now();
    if (now < g_next_check) return 0;
    g_next_check = now + CHECK_SECS;
    if (!fatigue_read(&g_info)) return 0;  // menus / loading: keep the old levels, so a profile reload reports only real moves
    const char *sleep = sleep_level(g_info), *brk = break_level(g_info);
    int n = 0;
    if (g_sleep && strcmp(sleep, g_sleep)) changed[n++] = "sleep";
    if (g_brk && strcmp(brk, g_brk)) changed[n++] = "brk";
    g_sleep = sleep;
    g_brk = brk;
    return n;
}

void fatigue_push(lua_State *L) { push(L, g_info); }

void fatigue_reset() {
    g_sleep = g_brk = nullptr;
    g_next_check = 0;
}
}  // namespace cplug

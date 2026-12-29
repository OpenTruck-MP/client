// What a client plugin sees: the opentruck module, built from the shared table in common/plugin_client_api.h (the same
// table the server's --api-stub turns into opentruck_client.luau). Each entry is bound to a C function by name here; an
// entry whose permission the plugin lacks is left out (nil). Every binding checks its arguments: a script must never reach
// game code that can crash, and nothing here touches game memory directly. The world / input / net parts have their own
// files (api_world.cpp, api_input.cpp, api_net.cpp, api_camera.cpp, api_fatigue.cpp) with their own binding lists.
#include <stdio.h>
#include <string.h>

#include "plugins_internal.h"
#include "shared/plugin_client_api.h"
#include "../core_internal.h"

namespace cplug {
std::string clean(const char *text, size_t len, size_t max) {
    std::string out(text, len < max ? len : max);
    for (char &ch : out)
        if ((unsigned char)ch < 0x20) ch = ' ';
    return out;
}
namespace {
struct me_state {
    ot_state s;
    bool have;
    const char *ghost_why;
};
me_state g_me;

hud_kind check_kind(lua_State *L, int arg) {
    if (lua_isnoneornil(L, arg)) return HK_INFO;
    hud_kind kind;
    if (!hud_kind_parse(luaL_checkstring(L, arg), &kind)) luaL_argerror(L, arg, "kind: \"info\", \"good\", \"warn\" or \"bad\"");
    return kind;
}

int l_log(lua_State *L) {
    std::string line;
    for (int i = 1, n = lua_gettop(L); i <= n; i++) {
        size_t len;
        const char *piece = luaL_tolstring(L, i, &len);
        if (i > 1) line += ' ';
        line.append(piece, len);
        lua_pop(L, 1);
    }
    g_host->log("[plugin %s] %s", plugin_of(L)->id.c_str(), clean(line.data(), line.size(), 400).c_str());
    return 0;
}
int l_now(lua_State *L) {
    lua_pushnumber(L, runtime_now());
    return 1;
}
int add_timer(lua_State *L, bool repeat) {
    double seconds = luaL_checknumber(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (!(seconds >= 0 && seconds < 1e7)) luaL_argerror(L, 1, "seconds: 0..1e7");
    if (repeat && seconds < 0.05) seconds = 0.05;
    plugin *p = plugin_of(L);
    lua_pushvalue(L, 2);
    int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    uint32_t id = timer_add(*p, seconds, repeat ? seconds : 0, ref);
    if (!id) {
        lua_unref(L, ref);
        luaL_error(L, "too many timers (%d)", (int)MAX_TIMERS);
    }
    lua_pushinteger(L, id);
    return 1;
}
int l_after(lua_State *L) { return add_timer(L, false); }
int l_every(lua_State *L) { return add_timer(L, true); }
int l_cancel(lua_State *L) {
    timer_cancel(*plugin_of(L), (uint32_t)luaL_checkinteger(L, 1));
    return 0;
}
int l_has(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    uint16_t perms = plugin_of(L)->perms;
    bool has = false;
    for (int i = 0; i < otp::PLUGIN_PERM_COUNT; i++)
        if (!strcmp(name, otp::PLUGIN_PERM_NAMES[i])) has = (perms >> i) & 1;
    lua_pushboolean(L, has);
    return 1;
}
int l_me(lua_State *L) {
    net::persist session = {};
    bool joined = net::get_persist(&session) && net::my_id();
    lua_createtable(L, 0, 15);
    lua_pushinteger(L, joined ? net::my_id() : 0);
    lua_setfield(L, -2, "id");
    lua_pushstring(L, joined ? session.name : "");
    lua_setfield(L, -2, "name");
    lua_pushboolean(L, g_me.ghost_why != nullptr);
    lua_setfield(L, -2, "ghost");
    if (g_me.ghost_why) {
        lua_pushstring(L, g_me.ghost_why);
        lua_setfield(L, -2, "ghostWhy");
    }
    lua_pushboolean(L, g_me.have && g_me.s.paused);
    lua_setfield(L, -2, "paused");
    lua_pushnumber(L, g_me.s.x);
    lua_setfield(L, -2, "x");
    lua_pushnumber(L, g_me.s.y);
    lua_setfield(L, -2, "y");
    lua_pushnumber(L, g_me.s.z);
    lua_setfield(L, -2, "z");
    lua_pushnumber(L, g_me.s.speed);
    lua_setfield(L, -2, "speed");
    // Driver inputs (0 with a plugin dll older than 2026-10-17: g_me.s is zero-filled past its ot_state)
    const std::pair<const char *, float> inputs[] = {
        {"throttle", g_me.s.throttle}, {"brake", g_me.s.brake}, {"clutch", g_me.s.clutch}, {"rpm", g_me.s.rpm}};
    for (auto &[name, value] : inputs) {
        lua_pushnumber(L, value);
        lua_setfield(L, -2, name);
    }
    lua_pushinteger(L, g_me.s.gear);
    lua_setfield(L, -2, "gear");
    return 1;
}
int l_toast(lua_State *L) {
    size_t len;
    const char *text = luaL_checklstring(L, 1, &len);
    double seconds = 5;
    hud_kind kind = HK_INFO;
    if (!lua_isnoneornil(L, 2)) {
        luaL_checktype(L, 2, LUA_TTABLE);
        lua_getfield(L, 2, "seconds");
        if (!lua_isnil(L, -1)) seconds = luaL_checknumber(L, -1);
        lua_getfield(L, 2, "kind");
        kind = check_kind(L, lua_gettop(L));
        lua_pop(L, 2);
    }
    if (!(seconds >= 1)) seconds = 1;
    if (seconds > 30) seconds = 30;
    hud_toast(plugin_of(L)->id, clean(text, len, 160).c_str(), seconds, kind);
    return 0;
}
int l_banner(lua_State *L) {
    size_t key_len, len = 0;
    const char *key = luaL_checklstring(L, 1, &key_len);
    const char *text = lua_isnoneornil(L, 2) ? nullptr : luaL_checklstring(L, 2, &len);
    hud_kind kind = check_kind(L, 3);
    std::string line = text ? clean(text, len, 120) : "";
    if (!hud_banner(plugin_of(L)->id, std::string(key, key_len < 32 ? key_len : 32), text ? line.c_str() : nullptr, kind))
        luaL_error(L, "too many banners (4 per plugin)");
    return 0;
}

const binding BINDINGS[] = {
    {"", "log", l_log},     {"", "now", l_now}, {"", "after", l_after},     {"", "every", l_every},
    {"", "cancel", l_cancel}, {"", "has", l_has}, {"", "me", l_me},       {"ui", "toast", l_toast},
    {"ui", "banner", l_banner},
};

// ot.onX(handler): handlers are kept by event index (plugin_client::EVENTS order = event_id).
int l_on_event(lua_State *L) {
    int event = (int)lua_tointeger(L, lua_upvalueindex(1));
    luaL_checktype(L, 1, LUA_TFUNCTION);
    lua_pushvalue(L, 1);
    plugin_of(L)->handlers[event].push_back(lua_ref(L, -1));
    lua_pop(L, 1);
    return 0;
}
}  // namespace

void build_api(plugin &p) {
    using namespace plugin_client;
    static_assert(sizeof EVENTS / sizeof *EVENTS == EV_COUNT, "plugin_client::EVENTS must match event_id");
    lua_State *L = p.L;
    lua_newtable(L);  // the opentruck module
    for (auto &table : TABLES)
        if (!table.perm || (p.perms & table.perm)) {
            lua_newtable(L);
            lua_setfield(L, -2, table.name);
        }
    for (auto &fn : FUNCTIONS) {
        if (fn.perm && !(p.perms & fn.perm)) continue;
        lua_CFunction impl = nullptr;
        const binding_list lists[] = {{BINDINGS, sizeof BINDINGS / sizeof *BINDINGS}, WORLD_BINDINGS, INPUT_BINDINGS, NET_BINDINGS,
                                     CAMERA_BINDINGS, FATIGUE_BINDINGS};
        for (auto &list : lists)
            for (size_t i = 0; i < list.count; i++)
                if (!strcmp(list.items[i].table, fn.table) && !strcmp(list.items[i].name, fn.name)) impl = list.items[i].fn;
        if (!impl) {
            g_host->log("[plugins] API entry %s%s%s has no binding (client/src/core/plugins/api.cpp)", fn.table,
                        fn.table[0] ? "." : "", fn.name);
            continue;
        }
        if (fn.table[0]) lua_getfield(L, -1, fn.table);
        else lua_pushvalue(L, -1);
        lua_pushcfunction(L, impl, fn.name);
        lua_setfield(L, -2, fn.name);
        lua_pop(L, 1);
    }
    for (int i = 0; i < EV_COUNT; i++) {
        if (EVENTS[i].perm && !(p.perms & EVENTS[i].perm)) continue;
        lua_pushinteger(L, i);
        lua_pushcclosure(L, l_on_event, EVENTS[i].name, 1);
        lua_setfield(L, -2, EVENTS[i].name);
    }
    for (auto &table : TABLES) {  // freeze the sub-tables and the module: plugins can't swap API functions under each other
        lua_getfield(L, -1, table.name);
        if (lua_istable(L, -1)) lua_setreadonly(L, -1, true);
        lua_pop(L, 1);
    }
    lua_setreadonly(L, -1, true);
    p.module_ref = lua_ref(L, -1);
    lua_pop(L, 1);
}

const char *self_ghost(const ot_state *s) {
    uint16_t me = net::my_id();
    if (!me) return nullptr;
    int server = net::server_ghost(me);
    if (server == 1) return "server";
    if (server < 0 && s->paused) return "paused";  // no server policy: every client's `rvghost auto` ghosts paused players
    // A remote held because THEY are ghosted (paused / server ghosts them) doesn't make us one: only the leftover hold does.
    for (int i = 1; i < RV_PLAYERS; i++)
        if (rv_ghost_clearing(g_rv_slots[i])) return "clearing";
    return nullptr;
}

void api_frame(const ot_state *s) {
    memset(&g_me.s, 0, sizeof g_me.s);
    memcpy(&g_me.s, s, s->size < sizeof g_me.s ? s->size : sizeof g_me.s);  // an older plugin dll's ot_state ends earlier
    g_me.have = true;
    g_me.ghost_why = self_ghost(s);
}
const char *api_ghost_why() { return g_me.ghost_why; }

void api_plugin_gone(const plugin &p) {
    hud_drop(p.id);
    world_plugin_gone(p);
    input_plugin_gone(p);
    netmsg_plugin_gone(p);
    camera_plugin_gone(p);
}
}  // namespace cplug

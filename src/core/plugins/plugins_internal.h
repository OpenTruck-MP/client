// Shared by the client plugin files:
//   session.cpp  manifest, consent, downloads, cache, the `plugins` command, cplugins_* entry points
//   runtime.cpp  one sandboxed Luau VM per plugin: load, calls with a CPU budget, memory cap, faults, timers, events, require
//   api.cpp      what a plugin sees (the opentruck module, built from common/plugin_client_api.h), the local ghost state
//   hud.cpp      toasts, banners and the consent prompt (render thread, from ui_shared snapshots)
//   api_world.cpp  ot.world: aim ray, camera, the local preview model      (permission "world")
//   api_input.cpp  ot.input: capture like chat, reserved keys, onKey      (permission "input")
//   api_net.cpp    ot.net: PLUGIN_MSG with the plugin's own server part   (permission "net")
//   api_camera.cpp ot.camera: the camera mode, force / allow, onCameraSwitch (permission "camera")
//   api_fatigue.cpp ot.fatigue: sleep and break timers, onFatigueChange   (read "telemetry" or "fatigue", change "fatigue")
#pragma once
#include <stdint.h>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "lua.h"
#include "lualib.h"

#include "../../common/ot_api.h"
#include "shared/otp.h"
#include "../ui/ui.h"

namespace cplug {
extern const ot_host *g_host;

// ---- runtime.cpp ----
constexpr size_t MEM_CAP = 32u << 20;              // bytes per VM
constexpr double CALL_BUDGET_MS = 4, LOAD_BUDGET_MS = 100;
constexpr size_t MAX_FAULTS = 3;                   // then disabled until the server changes it or `plugins reload`
constexpr size_t MAX_TIMERS = 200;
constexpr double TICK_SECS = 0.1;                  // onTick rate

enum event_id { EV_LOAD, EV_UNLOAD, EV_TICK, EV_GHOST_CHANGE, EV_KEY, EV_CAPTURE_END, EV_MESSAGE, EV_CAMERA_SWITCH, EV_FATIGUE_CHANGE,
               EV_COUNT };  // = plugin_client::EVENTS order

struct timer {
    uint32_t id;
    double due, every;  // every 0 = once
    int ref;
};
struct plugin {
    std::string id, name, version;
    uint16_t perms = 0;
    std::map<std::string, std::string> files;  // "client/main.luau" -> source
    std::string status = "not loaded", last_error;
    lua_State *L = nullptr, *T = nullptr;      // T: the sandboxed thread every chunk and handler runs on
    size_t mem_used = 0, mem_peak = 0;
    bool mem_limited = false;
    int64_t deadline = 0;                      // QueryPerformanceCounter ticks while a call runs
    double budget_ms = 0;
    std::vector<int> handlers[EV_COUNT];
    std::vector<timer> timers;
    uint32_t next_timer = 1;
    int module_ref = LUA_NOREF;
    std::map<std::string, int> modules;        // require cache
    std::vector<std::string> loading;          // require cycle check
    size_t faults = 0;
    bool disabled = false;
    double cpu_ms = 0;
    uint64_t calls = 0;
};
inline plugin *plugin_of(lua_State *L) { return (plugin *)lua_callbacks(L)->userdata; }

bool bundle_parse(const std::vector<uint8_t> &data, std::map<std::string, std::string> *files, std::string *err);
bool runtime_load(plugin &p);                 // false: p.status says why (VM closed)
void runtime_unload(plugin &p, const char *why, bool run_on_unload);
void runtime_tick(plugin &p, double now);     // timers + onTick when due
template <class Push> void runtime_fire(plugin &p, event_id event, Push push);
bool runtime_call(plugin &p, int nargs, const char *what, double budget_ms = CALL_BUDGET_MS);  // fn + args on p.T
double runtime_now();                          // seconds, monotonic
uint32_t timer_add(plugin &p, double delay, double every, int ref);
void timer_cancel(plugin &p, uint32_t id);

template <class Push> void runtime_fire(plugin &p, event_id event, Push push) {
    if (!p.L) return;
    for (int ref : std::vector<int>(p.handlers[event])) {  // a copy: handlers may add handlers
        if (!p.L) break;
        lua_settop(p.T, 0);
        lua_getref(p.T, ref);
        runtime_call(p, push(p.T), "event");
        if (p.L) lua_settop(p.T, 0);
    }
}

// ---- session.cpp ----
plugin *running_plugin(const std::string &id);  // loaded (has a VM) and running, else null

// ---- api.cpp ----
// A C function for one plugin_client::FUNCTIONS entry, by table + name. Each api_*.cpp file has its own list.
struct binding {
    const char *table, *name;
    lua_CFunction fn;
};
struct binding_list {
    const binding *items;
    size_t count;
};
void build_api(plugin &p);  // the opentruck module + require, before luaL_sandbox
// Our own ghost state as other players see it: why = "server" / "paused" / "clearing", nullptr = solid.
const char *self_ghost(const ot_state *s);
void api_frame(const ot_state *s);  // keeps the state ot.me() reads
const char *api_ghost_why();        // self_ghost() as of the last api_frame
void api_plugin_gone(const plugin &p);  // its banners, preview, capture and message link go
std::string clean(const char *text, size_t len, size_t max);  // one line of printable text for the HUD

// ---- api_world.cpp ----
extern const binding_list WORLD_BINDINGS;
void world_frame();                         // every game frame: previews follow the aim / ground
void world_plugin_gone(const plugin &p);

// ---- api_input.cpp ----
extern const binding_list INPUT_BINDINGS;
void input_init();                          // registers the render-thread callback
void input_shutdown();
void input_frame(const ot_state *s);        // every game frame: key events -> onKey, capture end -> onCaptureEnd
void input_plugin_gone(const plugin &p);
bool input_cursor(const plugin &p, float *sx, float *sy);  // p holds the input: cursor in -1..1 (+y up)

// ---- api_net.cpp ----
extern const binding_list NET_BINDINGS;
void netmsg_packet(uint8_t type, const uint8_t *body, int body_len);  // PLUGIN_MSG / PLUGIN_ACK from the server
void netmsg_frame();                        // resends, gap skips
void netmsg_reset();                        // a new session: every link starts over
void netmsg_plugin_gone(const plugin &p);

// ---- api_camera.cpp ----
extern const binding_list CAMERA_BINDINGS;
struct camera_switch {
    const char *now, *before;  // mode names ("other" for an empty slot)
    bool by_plugin;            // a force / allow put us there
};
bool camera_frame(const ot_state *s, camera_switch *out);  // every game frame: enforce, true = the mode changed
void camera_plugin_gone(const plugin &p);
void camera_reset();                        // a new session: nothing forced, the next mode isn't a switch

// ---- api_fatigue.cpp ----
extern const binding_list FATIGUE_BINDINGS;
// Once a second: which level moved since the last check ("sleep" / "brk", nullptr = none; both = two calls). The table
// for onFatigueChange is pushed with fatigue_push.
int fatigue_frame(const char *changed[2]);
void fatigue_push(lua_State *L);            // the Fatigue table as of the last fatigue_frame
void fatigue_reset();                       // a new session: the next reading isn't a change

// ---- hud.cpp ----
enum hud_kind : uint8_t { HK_INFO, HK_GOOD, HK_WARN, HK_BAD };
bool hud_kind_parse(const char *name, hud_kind *out);
void hud_toast(const std::string &plugin_id, const char *text, double seconds, hud_kind kind);
bool hud_banner(const std::string &plugin_id, const std::string &key, const char *text, hud_kind kind);  // text null = remove
void hud_drop(const std::string &plugin_id);
void hud_frame();  // game thread: expire toasts, publish the snapshot
struct consent_view {
    bool active;
    char server[80];
    int count;
    struct entry {
        char name[otp::MAX_PLUGIN_NAME + 1], version[otp::MAX_PLUGIN_VERSION + 1], id[otp::MAX_PLUGIN_ID + 1];
        uint16_t perms;
    } entries[otp::MAX_CLIENT_PLUGINS];
};
void hud_consent(const consent_view &view);  // active = false hides it
void hud_init();
void hud_shutdown();
}  // namespace cplug

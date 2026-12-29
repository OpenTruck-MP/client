// ot.camera for client plugins (permission "camera", docs/18 "Client camera API"): the game camera mode (world/camera_mode.cpp),
// force(mode) to keep the player in one, allow(modes) to limit which ones they can pick, and onCameraSwitch. Each plugin
// keeps its own policy; the effective one combines them (allowed = in every list, force = the latest call). camera_frame
// enforces it every game frame by requesting a switch the way the game's own camera keys do, so the game still decides
// whether a camera can activate; a request that doesn't take is repeated once a second. Nothing is enforced while the
// game is paused or an override camera (photo mode, cutscenes) is drawn.
#include <map>
#include <string>

#include "plugins_internal.h"
#include "../world/camera_mode.h"

namespace cplug {
namespace {
constexpr double RETRY_SECS = 1;
constexpr int MAX_LISTED = 16;

struct policy {
    int force = -1;          // mode, -1 = none
    uint64_t force_seq = 0;  // the latest force wins
    uint32_t allow = 0;      // mode bits, 0 = all
    int prefer = -1;         // the first mode in the allow list
    uint64_t allow_seq = 0;
};
struct effective {
    uint32_t allow = ~0u;  // every list ANDed
    int force = -1, prefer = -1;
};
std::map<std::string, policy> g_policies;
uint64_t g_seq;
int g_last_mode = -1;     // the mode last frame, -1 = no camera
int g_last_allowed = -1;  // the last driving camera the player was in that is allowed now
int g_target = -1;        // what we requested last, until it shows up
double g_requested_at;

const char *mode_name(int mode) {
    const char *name = cammode::name(mode);
    return name ? name : "other";
}
bool allowed(uint32_t mask, int mode) { return mode >= 0 && mode < 32 && (mask >> mode) & 1; }

// The policies combined, with `id`'s own replaced by *mine (nullptr: as stored).
effective combine(const std::string *id = nullptr, const policy *mine = nullptr) {
    effective out;
    uint64_t force_seq = 0, allow_seq = 0;
    auto add = [&](const policy &p) {
        if (p.allow) {
            out.allow &= p.allow;
            if (p.allow_seq > allow_seq) allow_seq = p.allow_seq, out.prefer = p.prefer;
        }
        if (p.force >= 0 && p.force_seq > force_seq) force_seq = p.force_seq, out.force = p.force;
    };
    for (auto &[key, p] : g_policies)
        if (!id || key != *id) add(p);
    if (mine) add(*mine);
    return out;
}
// Where to send the player from a camera that isn't allowed: back where they were, else the newest list's first entry,
// else the first allowed driving camera.
int fallback(const effective &e) {
    if (allowed(e.allow, g_last_allowed) && cammode::driving(g_last_allowed)) return g_last_allowed;
    if (allowed(e.allow, e.prefer)) return e.prefer;
    for (int mode = 0; mode < cammode::count(); mode++)
        if (cammode::driving(mode) && allowed(e.allow, mode)) return mode;
    return -1;
}
void store(const std::string &id, const policy &p) {
    if (p.force < 0 && !p.allow) g_policies.erase(id);
    else g_policies[id] = p;
    if (g_policies.empty()) g_target = -1;
}
int fail(lua_State *L, const std::string &why) {
    lua_pushboolean(L, 0);
    lua_pushstring(L, why.c_str());
    return 2;
}

int l_get(lua_State *L) {  // get() -> CameraMode?
    int mode = cammode::current();
    if (mode < 0) lua_pushnil(L);
    else lua_pushstring(L, mode_name(mode));
    return 1;
}
int l_force(lua_State *L) {  // force(mode?) -> (boolean, string?)
    plugin &p = *plugin_of(L);
    policy mine = g_policies.count(p.id) ? g_policies[p.id] : policy{};
    if (lua_isnoneornil(L, 1)) {
        mine.force = -1;
        store(p.id, mine);
        lua_pushboolean(L, 1);
        return 1;
    }
    const char *name = luaL_checkstring(L, 1);
    int mode = cammode::by_name(name);
    if (!cammode::driving(mode)) return fail(L, std::string("not a driving camera: ") + name);
    mine.force = mode;
    mine.force_seq = ++g_seq;
    if (!allowed(combine(&p.id, &mine).allow, mode)) return fail(L, std::string(name) + " isn't allowed (ot.camera.allow)");
    store(p.id, mine);
    lua_pushboolean(L, 1);
    return 1;
}
int l_allow(lua_State *L) {  // allow(modes?) -> (boolean, string?)
    plugin &p = *plugin_of(L);
    policy mine = g_policies.count(p.id) ? g_policies[p.id] : policy{};
    if (lua_isnoneornil(L, 1)) {
        mine.allow = 0;
        mine.prefer = -1;
        store(p.id, mine);
        lua_pushboolean(L, 1);
        return 1;
    }
    luaL_checktype(L, 1, LUA_TTABLE);
    int n = lua_objlen(L, 1);
    if (n < 1 || n > MAX_LISTED) luaL_argerror(L, 1, "a list of 1..16 camera names");
    uint32_t mask = 0;
    int prefer = -1;
    for (int i = 1; i <= n; i++) {
        lua_rawgeti(L, 1, i);
        const char *name = lua_tostring(L, -1);
        if (!name) luaL_argerror(L, 1, "camera names (strings)");
        int mode = cammode::by_name(name);
        if (mode < 0) {
            std::string why = std::string("unknown camera: ") + name;
            lua_pop(L, 1);
            return fail(L, why);
        }
        lua_pop(L, 1);
        mask |= 1u << mode;
        if (prefer < 0) prefer = mode;
    }
    mine.allow = mask;
    mine.prefer = prefer;
    mine.allow_seq = ++g_seq;
    effective e = combine(&p.id, &mine);
    if (fallback(e) < 0) return fail(L, "no driving camera would be left (other plugins' lists)");
    if (e.force >= 0 && !allowed(e.allow, e.force)) return fail(L, std::string("the forced camera isn't in it: ") + mode_name(e.force));
    store(p.id, mine);
    lua_pushboolean(L, 1);
    return 1;
}

const binding BINDINGS[] = {
    {"camera", "get", l_get},
    {"camera", "force", l_force},
    {"camera", "allow", l_allow},
};
}  // namespace

const binding_list CAMERA_BINDINGS = {BINDINGS, sizeof BINDINGS / sizeof *BINDINGS};

bool camera_frame(const ot_state *s, camera_switch *out) {
    int mode = cammode::current();
    if (mode < 0) {
        g_last_mode = g_target = -1;
        return false;
    }
    bool switched = false;
    if (mode != g_last_mode) {
        if (g_last_mode >= 0) {
            *out = {mode_name(mode), mode_name(g_last_mode), g_target == mode};
            switched = true;
        }
        g_last_mode = mode;
        if (g_target == mode) g_target = -1;
    }
    if (g_policies.empty()) return switched;
    effective e = combine();
    if (cammode::driving(mode) && allowed(e.allow, mode)) g_last_allowed = mode;
    if (s->paused || cammode::overridden()) return switched;
    int want = e.force >= 0 ? e.force : cammode::name(mode) && !allowed(e.allow, mode) ? fallback(e) : -1;
    // A camera key pressed this frame that the game hasn't applied yet: drop it if it isn't allowed (or a force is on).
    int req = cammode::requested();
    if (req >= 0 && req != cammode::NONE && req != want && cammode::name(req) && (e.force >= 0 || !allowed(e.allow, req)))
        cammode::cancel();
    if (want < 0 || want == mode) return switched;
    double now = runtime_now();
    if ((g_target != want || now - g_requested_at >= RETRY_SECS) && cammode::request(want)) {
        g_target = want;
        g_requested_at = now;
    }
    return switched;
}

void camera_plugin_gone(const plugin &p) {
    g_policies.erase(p.id);
    if (g_policies.empty()) g_target = -1;
}

void camera_reset() {
    g_policies.clear();
    g_last_mode = g_last_allowed = g_target = -1;
}
}  // namespace cplug

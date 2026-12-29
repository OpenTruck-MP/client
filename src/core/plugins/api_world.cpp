// ot.world for client plugins (permission "world", docs/18 "Client world API"): aim rays from the camera, the camera pose,
// and one local preview model per plugin (the prop editor's ghost). The preview is a local-only prop (world/props.cpp
// props_local_*): never sent to the server, no collider, so the aim and ground rays pass through it (and the ground filter
// misses vehicles, our truck included). Every game frame world_frame() moves it to the aim point (or its fixed pose),
// applies the offsets and rests it on the ground like `model level`.
#include <windows.h>
#include <math.h>
#include <string.h>

#include "plugins_internal.h"
#include "../quat.h"
#include "../ui/nametags.h"
#include "../world/props.h"

namespace cplug {
namespace {
constexpr double DEG = 3.14159265358979 / 180;
constexpr double AIM_DEFAULT = 300, AIM_MAX = 1000, OFFSET_MAX = 100;
enum ground_mode { G_TILT, G_UPRIGHT, G_NONE };
const char *const GROUND_NAMES[] = {"tilt", "upright", "none"};

struct preview {
    unsigned prop = 0;          // props_local_* id
    std::string model, path;    // as the plugin asked for it, and the /path.pmd it resolved to
    bool aim = true;            // anchor "aim", else "fixed" at `at`
    double at[3] = {}, pitch = 0, roll = 0;  // fixed pose (pitch/roll only with ground "none")
    double heading = 0, lift = 0, right = 0, ahead = 0;
    int ground = G_TILT;
    bool have = false;          // pos/q valid (the aim has hit something at least once)
    double base[3] = {};        // the anchor point of the last update (aim hit or `at`)
    double pos[3] = {};
    float q[4] = {1, 0, 0, 0};
};
std::map<std::string, preview> g_previews;

void angles_to_quat(double heading, double pitch, double roll, float q[4]) {  // = server api_props.cpp: yaw * pitch * roll
    float yaw_q[4] = {(float)cos(heading * DEG / 2), 0, (float)sin(heading * DEG / 2), 0};
    float pitch_q[4] = {(float)cos(pitch * DEG / 2), (float)sin(pitch * DEG / 2), 0, 0};
    float roll_q[4] = {(float)cos(roll * DEG / 2), 0, 0, (float)-sin(roll * DEG / 2)};
    float yp[4];
    quat_mul(yaw_q, pitch_q, yp);
    quat_mul(yp, roll_q, q);
}
void quat_to_angles(const float q[4], double *heading, double *pitch, double *roll) {  // the inverse of angles_to_quat
    double w = q[0], x = q[1], y = q[2], z = q[3];
    double fx = -2 * (x * z + w * y), fy = -2 * (y * z - w * x), fz = -(1 - 2 * (x * x + y * y));  // R*(0,0,-1)
    double ry = 2 * (x * y + w * z), uy = 1 - 2 * (x * x + z * z);                                  // R*(1,0,0).y, R*(0,1,0).y
    *heading = atan2(-fx, -fz) / DEG;
    *pitch = asin(fy < -1 ? -1 : fy > 1 ? 1 : fy) / DEG;
    *roll = atan2(-ry, uy) / DEG;
}

// The camera ray through screen point (sx, sy), -1..1 with +y up.
bool aim_ray(double sx, double sy, double max_dist, double hit[3], float normal[3], double *dist) {
    camera_view cam;
    if (!camera_get(&cam)) return false;
    float dir[3];
    for (int i = 0; i < 3; i++) dir[i] = cam.forward[i] + cam.right[i] * (float)sx * cam.tan_h + cam.up[i] * (float)sy * cam.tan_v;
    return props_ray(cam.pos, dir, max_dist, hit, normal, dist);
}
bool aim_for(const plugin &p, double max_dist, double hit[3], float normal[3], double *dist) {
    float sx = 0, sy = 0;
    input_cursor(p, &sx, &sy);  // the cursor while p holds the input, else the screen centre
    return aim_ray(sx, sy, max_dist, hit, normal, dist);
}

// This frame's pose of a preview (v.have stays false until the aim first hits something).
void update(const plugin &p, preview &v) {
    double base[3];
    if (v.aim) {
        float normal[3];
        double dist;
        if (!aim_for(p, AIM_DEFAULT, base, normal, &dist)) {
            if (!v.have) return;  // the cursor points at the sky: stay at the last aim point
            memcpy(base, v.base, sizeof base);
        }
    } else memcpy(base, v.at, sizeof base);
    memcpy(v.base, base, sizeof base);
    double h = v.heading * DEG;
    double pos[3] = {base[0] + cos(h) * v.right - sin(h) * v.ahead, base[1], base[2] - sin(h) * v.right - cos(h) * v.ahead};
    float q[4];
    angles_to_quat(v.heading, v.ground == G_NONE && !v.aim ? v.pitch : 0, v.ground == G_NONE && !v.aim ? v.roll : 0, q);
    if (v.ground != G_NONE) {
        float leveled[4] = {q[0], q[1], q[2], q[3]};
        if (props_local_level(v.prop, pos, leveled) && v.ground == G_TILT) memcpy(q, leveled, sizeof q);
    }
    pos[1] += v.lift;
    memcpy(v.pos, pos, sizeof pos);
    memcpy(v.q, q, sizeof q);
    v.have = true;
    if (!props_local_move(v.prop, v.pos, v.q)) v.prop = 0;  // removed under us (`model despawn all`)
}

double opt_num(lua_State *L, int t, const char *key, double def, double lo, double hi) {
    lua_getfield(L, t, key);
    double v = def;
    if (!lua_isnil(L, -1)) {
        v = luaL_checknumber(L, -1);
        if (!(v >= lo && v <= hi)) luaL_error(L, "%s: %g..%g", key, lo, hi);
    }
    lua_pop(L, 1);
    return v;
}
// Options -> v (only the fields given). Model tokens go to *look / *variant when asked for.
void read_options(lua_State *L, int t, preview &v, std::string *look, std::string *variant) {
    luaL_checktype(L, t, LUA_TTABLE);
    lua_getfield(L, t, "anchor");
    if (!lua_isnil(L, -1)) {
        const char *anchor = luaL_checkstring(L, -1);
        if (!strcmp(anchor, "aim")) v.aim = true;
        else if (!strcmp(anchor, "fixed")) v.aim = false;
        else luaL_error(L, "anchor: \"aim\" or \"fixed\"");
    }
    lua_pop(L, 1);
    lua_getfield(L, t, "pose");
    if (!lua_isnil(L, -1)) {
        int pose = lua_gettop(L);
        luaL_checktype(L, pose, LUA_TTABLE);
        for (int i = 0; i < 3; i++) {
            lua_getfield(L, pose, i == 0 ? "x" : i == 1 ? "y" : "z");
            v.at[i] = luaL_checknumber(L, -1);
            lua_pop(L, 1);
            if (!isfinite(v.at[i]) || fabs(v.at[i]) > 1e7) luaL_error(L, "pose: x/y/z out of range");
        }
        v.heading = opt_num(L, pose, "heading", v.heading, -1e6, 1e6);
        v.pitch = opt_num(L, pose, "pitch", 0, -90, 90);
        v.roll = opt_num(L, pose, "roll", 0, -180, 180);
    }
    lua_pop(L, 1);
    v.heading = fmod(opt_num(L, t, "heading", v.heading, -1e6, 1e6), 360);
    v.lift = opt_num(L, t, "lift", v.lift, -OFFSET_MAX, OFFSET_MAX);
    v.right = opt_num(L, t, "right", v.right, -OFFSET_MAX, OFFSET_MAX);
    v.ahead = opt_num(L, t, "ahead", v.ahead, -OFFSET_MAX, OFFSET_MAX);
    lua_getfield(L, t, "ground");
    if (!lua_isnil(L, -1)) {
        const char *ground = luaL_checkstring(L, -1);
        int mode = -1;
        for (int i = 0; i < 3; i++)
            if (!strcmp(ground, GROUND_NAMES[i])) mode = i;
        if (mode < 0) luaL_error(L, "ground: \"tilt\", \"upright\" or \"none\"");
        v.ground = mode;
    }
    lua_pop(L, 1);
    for (auto [key, out] : {std::make_pair("look", look), std::make_pair("variant", variant)}) {
        lua_getfield(L, t, key);
        if (!lua_isnil(L, -1) && out) *out = luaL_checkstring(L, -1);
        lua_pop(L, 1);
    }
}

void push_vec(lua_State *L, double x, double y, double z) {
    lua_createtable(L, 0, 3);
    lua_pushnumber(L, x);
    lua_setfield(L, -2, "x");
    lua_pushnumber(L, y);
    lua_setfield(L, -2, "y");
    lua_pushnumber(L, z);
    lua_setfield(L, -2, "z");
}
void push_pose(lua_State *L, const preview &v) {
    double heading, pitch, roll;
    quat_to_angles(v.q, &heading, &pitch, &roll);
    push_vec(L, v.pos[0], v.pos[1], v.pos[2]);
    lua_pushnumber(L, heading);
    lua_setfield(L, -2, "heading");
    lua_pushnumber(L, pitch);
    lua_setfield(L, -2, "pitch");
    lua_pushnumber(L, roll);
    lua_setfield(L, -2, "roll");
}

int l_aim(lua_State *L) {  // aim(maxDistance?) -> Hit?
    double max_dist = luaL_optnumber(L, 1, AIM_DEFAULT);
    if (!(max_dist > 0)) max_dist = AIM_DEFAULT;
    if (max_dist > AIM_MAX) max_dist = AIM_MAX;
    double hit[3], dist;
    float normal[3];
    if (!aim_for(*plugin_of(L), max_dist, hit, normal, &dist)) {
        lua_pushnil(L);
        return 1;
    }
    push_vec(L, hit[0], hit[1], hit[2]);
    push_vec(L, normal[0], normal[1], normal[2]);
    lua_setfield(L, -2, "normal");
    lua_pushnumber(L, dist);
    lua_setfield(L, -2, "distance");
    return 1;
}
int l_camera(lua_State *L) {  // camera() -> Camera?
    camera_view cam;
    if (!camera_get(&cam)) {
        lua_pushnil(L);
        return 1;
    }
    double fy = cam.forward[1];
    push_vec(L, cam.pos[0], cam.pos[1], cam.pos[2]);
    lua_pushnumber(L, atan2(-cam.forward[0], -cam.forward[2]) / DEG);
    lua_setfield(L, -2, "heading");
    lua_pushnumber(L, asin(fy < -1 ? -1 : fy > 1 ? 1 : fy) / DEG);
    lua_setfield(L, -2, "pitch");
    return 1;
}
int l_preview(lua_State *L) {  // preview(model, options?) -> (boolean, string?)
    size_t len;
    const char *model = luaL_checklstring(L, 1, &len);
    if (len == 0 || len > 160 || strlen(model) != len) luaL_argerror(L, 1, "a model name, token or /path.pmd (<= 160 bytes)");
    plugin &p = *plugin_of(L);
    preview next = g_previews.count(p.id) ? g_previews[p.id] : preview{};
    std::string look = "default", variant = "default";
    if (!lua_isnoneornil(L, 2)) read_options(L, 2, next, &look, &variant);
    preview &v = g_previews[p.id];
    bool reload = !v.prop || v.model != model;
    if (reload) {
        if (v.prop) props_local_remove(v.prop);
        double pos[3] = {next.pos[0], next.pos[1], next.pos[2]};
        if (!next.have) {  // load it somewhere near: the camera (it moves to the aim point this frame)
            camera_view cam;
            if (camera_get(&cam)) memcpy(pos, cam.pos, sizeof pos);
        }
        const char *err;
        LARGE_INTEGER t0, t1;  // loading a model takes the game several ms: not the script's CPU budget
        QueryPerformanceCounter(&t0);
        next.prop = props_local_create(model, look.c_str(), variant.c_str(), pos, next.q, &err, &next.path);
        QueryPerformanceCounter(&t1);
        if (p.deadline) p.deadline += t1.QuadPart - t0.QuadPart;
        next.model = model;
        if (!next.prop) {
            g_previews.erase(p.id);
            lua_pushboolean(L, 0);
            lua_pushstring(L, err);
            return 2;
        }
    }
    v = next;
    update(p, v);
    lua_pushboolean(L, 1);
    lua_pushstring(L, v.path.c_str());
    return 2;
}
int l_preview_set(lua_State *L) {  // previewSet(options) -> boolean
    plugin &p = *plugin_of(L);
    auto it = g_previews.find(p.id);
    if (it == g_previews.end() || !it->second.prop) {
        luaL_checktype(L, 1, LUA_TTABLE);
        lua_pushboolean(L, 0);
        return 1;
    }
    preview next = it->second;
    read_options(L, 1, next, nullptr, nullptr);
    it->second = next;
    update(p, it->second);
    lua_pushboolean(L, 1);
    return 1;
}
int l_preview_pose(lua_State *L) {  // previewPose() -> Pose?
    auto it = g_previews.find(plugin_of(L)->id);
    if (it == g_previews.end() || !it->second.prop || !it->second.have) lua_pushnil(L);
    else push_pose(L, it->second);
    return 1;
}
int l_preview_ground(lua_State *L) {  // previewGround(upright?) -> Pose?
    bool upright = lua_toboolean(L, 1) != 0;
    plugin &p = *plugin_of(L);
    auto it = g_previews.find(p.id);
    if (it == g_previews.end() || !it->second.prop || !it->second.have) {
        lua_pushnil(L);
        return 1;
    }
    preview &v = it->second;
    double pos[3] = {v.pos[0], v.pos[1] - v.lift, v.pos[2]};
    float q[4];
    angles_to_quat(v.heading, 0, 0, q);
    if (!props_local_level(v.prop, pos, q)) {
        lua_pushnil(L);
        return 1;
    }
    double h = v.heading * DEG;  // the fixed anchor is before the offsets
    v.at[0] = pos[0] - (cos(h) * v.right - sin(h) * v.ahead);
    v.at[1] = pos[1];
    v.at[2] = pos[2] - (-sin(h) * v.right - cos(h) * v.ahead);
    v.aim = false;
    v.lift = 0;
    v.ground = upright ? G_UPRIGHT : G_TILT;
    update(p, v);
    push_pose(L, v);
    return 1;
}
int l_preview_clear(lua_State *L) {
    world_plugin_gone(*plugin_of(L));
    return 0;
}

const binding BINDINGS[] = {
    {"world", "aim", l_aim},
    {"world", "camera", l_camera},
    {"world", "preview", l_preview},
    {"world", "previewSet", l_preview_set},
    {"world", "previewPose", l_preview_pose},
    {"world", "previewGround", l_preview_ground},
    {"world", "previewClear", l_preview_clear},
};
}  // namespace

const binding_list WORLD_BINDINGS = {BINDINGS, sizeof BINDINGS / sizeof *BINDINGS};

void world_frame() {
    for (auto it = g_previews.begin(); it != g_previews.end();) {
        plugin *p = running_plugin(it->first);
        if (!p || !it->second.prop) {  // its plugin stopped without telling us, or `model despawn all` took the model
            if (it->second.prop) props_local_remove(it->second.prop);
            it = g_previews.erase(it);
            continue;
        }
        update(*p, it->second);
        ++it;
    }
}

void world_plugin_gone(const plugin &p) {
    auto it = g_previews.find(p.id);
    if (it == g_previews.end()) return;
    if (it->second.prop) props_local_remove(it->second.prop);
    g_previews.erase(it);
}
}  // namespace cplug

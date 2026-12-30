// Standalone world props (docs/07 "Recipe: spawn and draw a standalone model"). The steps for
// one object:
//   m = create_unit(model_object) + owner ref; vcall(m,+0x108)(m, &path, &look, &variant, 0)   (load; m+0x118 = descriptor)
//   shader parameter packet (required, see attach_params)
//   placement_t at m+0x30, then 0x1413cdd70(m+0x10, parent) to invalidate the scene node's world matrix
//   draw: vcall(m,+0x90)(m, ctx) with *(*(core+0x960)+0x10) = 1 around it, from our main-pass draw detour
// Also the model-loaded step (hookups: lights, flares; docs/07 "Lights"), ticked every frame. Not done: shadows.
//
// While joined to a server (docs/04 PROP_*), props are the server's: "model spawn" sends a create request and the prop appears
// when the server echoes it (with its id); despawn/nudge send requests too. Offline, everything is local.
//
// Commands (after "model"):
//   search <words>        model catalog (tools/model_catalog.py -> %LOCALAPPDATA%\opentruck\models.txt)
//   spawn <name|token|/path.pmd> [ahead] [right] [look] [variant]   e.g. model spawn plastic barrier02, model spawn 0102r
//   here <id> [ahead] [right] | move <id> <ahead> [right] [up] | rot <id> <deg> | nudge <id> <dx> <dy> <dz> [yaw deg]
//   list | despawn <id> | despawn all | draw on|off
//   level <id> (= snap) | autosnap on|off: spawn/here rest the prop on the ground: 4 corner raycasts + plane fit (default on)
//   collide on|off   static colliders from each model's .pmc (local only, off by default)
//   ray [ahead] | bounds <id> | raymask <hex>   (diagnostics)
//   save <name> | load <name> | layouts | delete <name>   (named layouts on the server; load replaces all server props)
//   attach <id> truck|cabin|roof|trailer[@player] [ahead right up [yaw]] | detach <id>   (follows our truck/trailer; docs/07 "Attachment";
//     no offsets = stays where it is; move/rot then shift the offset on the part)
//   light <id> on|off|headlights|!headlights|beacons|!beacons|default   (blinking flares; docs/07 "Lights") | hookups <id>
//   exists <path>   (is it a file in the game's data filesystem? spawns and server props are checked: docs/07 "Path guard")
//   (<id>: "last", the server id for server props, or the local id; "model list" shows both)
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <string>
#include <vector>

#include "../game.h"
#include "../net/net.h"
#include "props.h"
#include "shared/otp.h"

using namespace game;

namespace {

constexpr uint64_t DESC_MODEL_OBJECT = 0x141e796f0;  // model_object (0x380 B), vtable 0x14243e518
constexpr uint64_t VT_MODEL_OBJECT = 0x14243e518;
constexpr uint64_t FN_NODE_SET_PARENT = 0x1413cdd70;   // (node, parent): same parent -> just invalidates the subtree
// model_object: vfuncs load/draw, its scene node, placement, descriptor (null when the load failed), flags (MODEL_LOADED)
constexpr size_t V_MODEL_LOAD = 0x108, V_MODEL_DRAW = 0x90, MODEL_NODE = 0x10, MODEL_PLACE = 0x30, MODEL_DESC = 0x118,
                 MODEL_FLAGS = 0x13c;
constexpr uint32_t MODEL_LOADED = 0x100;  // MODEL_FLAGS bit 8
constexpr size_t NODE_PARENT = 0x40;      // scene node: parent node
constexpr size_t V_ACTOR_SET_PLACEMENT = 0x110;  // static physics actor: set_placement

const ot_host *g_host;
constexpr int PROP_SLOTS = 64;

// array_dyn_t<physics_shape_t*> as the game lays it out (a static actor's own list at actor+0x08, in-game 2026-10-12):
// vtable 0x1421d7208, data, size, capacity, allocator scope. A copy of the actor's header with data/size/capacity cleared.
struct shape_array {
    void *vtable;
    void **data;
    uint64_t size, capacity;
    void *scope;
};
struct prop_t {
    void *model;              // owner ref, 0 = free slot
    int state;                // 0 free, 1 live, 2 pending release (no longer drawn)
    unsigned id;              // local id
    uint32_t server_id;       // 0 = local-only prop
    uint16_t owner;           // server props: the player who created it
    uint64_t look, variant;
    placement_t place;
    char path[161];
    void *actor;              // static PhysX actor when collision is on (docs/07 "Collision"), else 0
    shape_array shapes;
    uint8_t attach_part;      // PART_*: attached to a vehicle part (docs/07 "Attachment"); `place` is then recomputed every drawn frame
    uint8_t hidden;           // attached but the vehicle part isn't there this frame (no trailer, ...): not drawn
    uint16_t attach_player;   // whose vehicle: 0 (local props) or our player id = ours; else a remote player's spawned vehicle
    placement_t attach_off;   // pose in the parent model's frame (x right, y up, -z forward)
    uint8_t light;            // otp::prop_light: the model's blinking flares (docs/07 "Lights"); 0 = left as the model loads
    int8_t lit;               // last state written (-1 = never)
    uint8_t hookups;          // 1: the model's hookups (lights, flares) were created (make_hookups) and are ticked; 2: tick faulted
    uint8_t solid;            // the server's otp::PF_SOLID: a collider whatever `model collide` says (in the old padding: same layout)
};
enum { PART_NONE, PART_TRUCK, PART_CABIN, PART_TRAILER, PART_COUNT };
const char *const PART_NAMES[PART_COUNT] = {"none", "truck", "cabin", "trailer"};

// Survives a core hot reload (named shared memory, handle never closed), like core.cpp's saved_*_state. The layout is
// versioned: change it only together with PROPS_VERSION.
struct saved_props {
    uint32_t magic, version;
    void *ctrl;
    unsigned next_id;
    int draw_on;
    prop_t props[PROP_SLOTS];
};
constexpr uint32_t PROPS_MAGIC = 0x50525053, PROPS_VERSION = 7;  // 3: + actor/shapes; 4: full shape array header; 5: + attachment; 6: + light; 7: + hooks
saved_props *g_state;
saved_props g_local_state;  // fallback when the mapping fails
volatile bool g_draw_fault;
bool g_collision;  // every prop gets a static collider from its .pmc; "model collide on|off" (local). Solid props always do
bool g_collision_broken;  // add_collision faulted once: no more colliders this core load
bool add_collision(prop_t &prop);
void remove_collision(prop_t &prop);
bool wants_collision(const prop_t &prop) { return !g_collision_broken && !prop.attach_part && (g_collision || prop.solid); }
void sync_collision(prop_t &prop) {
    if (wants_collision(prop)) add_collision(prop);
    else remove_collision(prop);
}
unsigned g_draws;

bool joined() { return net::my_id() != 0; }
bool readable(const void *ptr, size_t len) { return ptr && !IsBadReadPtr(ptr, len); }

bool is_model(void *model) {
    return model && !IsBadReadPtr(model, 0x380) && *(void **)model == (void *)game_addr(VT_MODEL_OBJECT);
}

placement_t from_world(const double pos[3], const float q[4]) {
    placement_t place = {};
    place.sx = (int16_t)floor(pos[0] / 512.0);
    place.sz = (int16_t)floor(pos[2] / 512.0);
    place.x = (float)(pos[0] - place.sx * 512.0);
    place.y = (float)pos[1];
    place.z = (float)(pos[2] - place.sz * 512.0);
    place.qw = q[0];
    place.qx = q[1];
    place.qy = q[2];
    place.qz = q[3];
    return place;
}
void to_msg(const prop_t &prop, net::prop_msg &msg) {
    memset(&msg, 0, sizeof msg);
    msg.id = prop.server_id;
    msg.pos[0] = world_x(prop.place);
    msg.pos[1] = prop.place.y;
    msg.pos[2] = world_z(prop.place);
    msg.q[0] = prop.place.qw;
    msg.q[1] = prop.place.qx;
    msg.q[2] = prop.place.qy;
    msg.q[3] = prop.place.qz;
    msg.look = prop.look;
    msg.variant = prop.variant;
    strncpy(msg.path, prop.path, sizeof msg.path - 1);
    msg.attach_part = prop.attach_part;
    msg.light = prop.light;
    msg.attach_player = prop.attach_player;
    msg.attach_off[0] = prop.attach_off.x;
    msg.attach_off[1] = prop.attach_off.y;
    msg.attach_off[2] = prop.attach_off.z;
    msg.attach_q[0] = prop.attach_off.qw;
    msg.attach_q[1] = prop.attach_off.qx;
    msg.attach_q[2] = prop.attach_off.qy;
    msg.attach_q[3] = prop.attach_off.qz;
}

// Shader parameter packet, set right after every successful load. Without it the queued draw crashed the game in the render graph
// (in-game 2026-10-12: null parameter source at *(item+0x18)+0x98 in 0x1403ef370, ~1 s after the first draw).
//   block = alloc(0x110); param_packet ctor(block) (fills slots 0x10, 0x12-0x14 from globals); unit = 0x14039c6f0(&unit) (new
//   unit); block.set(1, unit); model.set_params(block, unit) (model owns block, takes its own ref on unit); drop our ref on unit.
constexpr uint64_t FN_ALLOC = 0x1413f4830, FN_PARAM_PACKET_INIT = 0x140659400, FN_PARAM_UNIT_NEW = 0x14039c6f0,
                   FN_PARAM_PACKET_SET = 0x1406594e0, FN_MODEL_SET_PARAMS = 0x1415e3200;
constexpr size_t PARAM_PACKET_SIZE = 0x110;
void attach_params(void *model) {
    void *block = game_fn<void *(size_t)>(FN_ALLOC)(PARAM_PACKET_SIZE);
    if (!block) return;
    game_fn<void(void *)>(FN_PARAM_PACKET_INIT)(block);
    void *unit = nullptr;
    game_fn<void(void **)>(FN_PARAM_UNIT_NEW)(&unit);
    game_fn<void(void *, uint32_t, void *)>(FN_PARAM_PACKET_SET)(block, 1, unit);
    game_fn<void(void *, void *, void *)>(FN_MODEL_SET_PARAMS)(model, block, unit);
    if (unit) release_plain(unit);
}

void place(prop_t &prop) {
    memcpy((uint8_t *)prop.model + MODEL_PLACE, &prop.place, sizeof prop.place);
    void *node = (uint8_t *)prop.model + MODEL_NODE;
    game_fn<void(void *, void *)>(FN_NODE_SET_PARENT)(node, field<void *>(node, NODE_PARENT));  // keep the parent, invalidate
    if (prop.actor) vcall<void>(prop.actor, V_ACTOR_SET_PLACEMENT, &prop.place);  // the collider follows
}

prop_t *find_prop(unsigned id) {  // a server id first (what "model list" shows for server props), then a local id
    for (auto &prop : g_state->props)
        if (prop.state == 1 && prop.server_id && prop.server_id == id) return &prop;
    for (auto &prop : g_state->props)
        if (prop.state == 1 && prop.id == id) return &prop;
    return nullptr;
}
prop_t *find_by_server_id(uint32_t server_id) {
    for (auto &prop : g_state->props)
        if (prop.state == 1 && prop.server_id == server_id) return &prop;
    return nullptr;
}

int live_count() {
    int count = 0;
    for (auto &prop : g_state->props) count += prop.state == 1;
    return count;
}

// Does the file exist in the game's data filesystem (base archives, DLCs, mods)? The game's file open 0x140112a40(out, path,
// kind) picks a device by kind: 1 = fs device 4 (0x140154a70(4): table data 0x14273d228, count 0x14273d230; rooted '/' paths),
// 2 = *(0x143055778) (the home/Documents device: our first try, it answered "no" for real model files). Device vtable +0x20 =
// exists(const char **path) (0x1400f2e10 asks it before +0x08 open; the path is a string_dyn_t's buffer field).
// A missing .pmd must never reach the loader: in-game 2026-10-12 a server prop "/model/sign/a.pmd" passed load (descriptor
// set) and then the game's async loader asserted on a worker thread (0x1415ed8ef -> assert 0x1400fcda1) and the game quit.
constexpr uint64_t FS_DEVICES = 0x14273d228, FS_DEVICE_COUNT = 0x14273d230;
constexpr size_t FS_DATA_DEVICE = 4, FS_EXISTS = 0x20;
}  // namespace (file_exists is shared: props.h)
bool file_exists(const char *path) {
    if (*(uint64_t *)game_addr(FS_DEVICE_COUNT) <= FS_DATA_DEVICE) return false;
    void **devices = *(void ***)game_addr(FS_DEVICES);
    void *device = readable(devices, 8 * (FS_DATA_DEVICE + 1)) ? devices[FS_DATA_DEVICE] : nullptr;
    if (!readable(device, 8)) return false;
    __try {
        const char *path_ref = path;
        return vcall<bool>(device, FS_EXISTS, &path_ref);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
namespace {
bool path_ok(const char *path) {  // a rooted .pmd that exists
    size_t len = strlen(path);
    return path[0] == '/' && len > 4 && !_stricmp(path + len - 4, ".pmd") && !strstr(path, "..") && file_exists(path);
}

// Create, load and place one prop. server_id 0 = local. Returns null (logged) on failure.
prop_t *make_prop(const char *path, uint64_t look, uint64_t variant, const placement_t &place_at, uint32_t server_id, uint16_t owner) {
    if (!game_ctrl()) return nullptr;  // no world (main menu); server props come again with the next resend
    if (!path_ok(path)) {
        static uint32_t refused[32];  // server props are resent every 5 s: log each refused one once
        bool seen = false;
        for (uint32_t id : refused) seen |= server_id && id == server_id;
        if (!seen) {
            g_host->log("[props] %s isn't a .pmd in the game's files; not loaded%s", path, server_id ? " (server prop)" : "");
            if (server_id) {
                memmove(refused + 1, refused, sizeof refused - sizeof refused[0]);
                refused[0] = server_id;
            }
        }
        return nullptr;
    }
    prop_t *slot = nullptr;
    for (auto &prop : g_state->props)
        if (prop.state == 0) {
            slot = &prop;
            break;
        }
    if (!slot) {
        g_host->log("[props] all %d slots used; despawn some", PROP_SLOTS);
        return nullptr;
    }
    void *model = create_unit(DESC_MODEL_OBJECT);
    if (!model) {
        g_host->log("[props] create_unit(model_object) returned null");
        return nullptr;
    }
    addref(model);  // owner ref
    const char *path_ref = path;
    vcall<void>(model, V_MODEL_LOAD, &path_ref, &look, &variant, (uint64_t)0);
    void *desc = field<void *>(model, MODEL_DESC);
    if (!desc) {
        char look_name[13], variant_name[13];
        otp::token_str(look, look_name);
        otp::token_str(variant, variant_name);
        g_host->log("[props] missing model descriptor: %s (look %s, variant %s); released", path, look_name, variant_name);
        release(model);
        return nullptr;
    }
    attach_params(model);
    memset(slot, 0, sizeof *slot);
    slot->model = model;
    slot->id = ++g_state->next_id;
    slot->server_id = server_id;
    slot->owner = owner;
    slot->look = look;
    slot->variant = variant;
    slot->place = place_at;
    slot->lit = -1;
    strncpy(slot->path, path, sizeof slot->path - 1);
    place(*slot);
    slot->state = 1;  // last: the draw detour only touches live slots
    if (g_collision) add_collision(*slot);
    return slot;
}

void despawn(prop_t &prop) {
    prop.state = 2;  // stop drawing now; released on a later frame (props_frame) in case the render pass is mid-draw
}

// ---- model catalog: %LOCALAPPDATA%\opentruck\models.txt from tools/model_catalog.py (token \t name \t category \t path \t archive) ----
struct catalog_entry {
    std::string token, name, category, path;
};
std::vector<catalog_entry> g_catalog;
bool g_catalog_loaded;

bool load_catalog() {
    if (g_catalog_loaded) return !g_catalog.empty();
    g_catalog_loaded = true;
    char path[MAX_PATH];
    if (!GetEnvironmentVariableA("LOCALAPPDATA", path, MAX_PATH)) return false;
    strncat(path, "\\opentruck\\models.txt", MAX_PATH - strlen(path) - 1);
    FILE *in = fopen(path, "r");
    if (!in) {
        g_host->log("[props] no model catalog at %s: run python -I tools/model_catalog.py", path);
        return false;
    }
    char line[1024];
    while (fgets(line, sizeof line, in)) {
        char *columns[5] = {line};
        int count = 1;
        for (char *c = line; *c && count < 5; c++)
            if (*c == '\t') {
                *c = 0;
                columns[count++] = c + 1;
            }
        if (count < 4) continue;
        columns[3][strcspn(columns[3], "\t\r\n")] = 0;
        g_catalog.push_back({columns[0], columns[1], columns[2], columns[3]});
    }
    fclose(in);
    g_host->log("[props] model catalog: %zu models", g_catalog.size());
    return !g_catalog.empty();
}
bool icontains(const std::string &haystack, const std::string &needle) {
    if (needle.size() > haystack.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); i++)
        if (!_strnicmp(haystack.c_str() + i, needle.c_str(), needle.size())) return true;
    return false;
}
// Every word must appear in the token, name or path.
std::vector<const catalog_entry *> search(const char *query) {
    std::vector<const catalog_entry *> matches;
    if (!load_catalog()) return matches;
    std::vector<std::string> words;
    for (const char *s = query; *s;) {
        while (*s == ' ') s++;
        size_t len = strcspn(s, " ");
        if (len) words.emplace_back(s, len);
        s += len;
    }
    if (words.empty()) return matches;
    for (auto &entry : g_catalog) {
        bool all = true;
        for (auto &word : words)
            if (!icontains(entry.token, word) && !icontains(entry.name, word) && !icontains(entry.path, word)) {
                all = false;
                break;
            }
        if (all) matches.push_back(&entry);
    }
    return matches;
}
void cmd_search(const char *query) {
    auto matches = search(query);
    g_host->log("[props] search '%s': %zu match(es)%s", query, matches.size(),
                matches.size() > 25 ? " (first 25; add words to narrow)" : "");
    for (size_t i = 0; i < matches.size() && i < 25; i++)
        g_host->log("[props]   %-12s %-40s %s", matches[i]->token.c_str(), matches[i]->name.c_str(), matches[i]->path.c_str());
}
// A path, a catalog token, or search words that match exactly one model -> path. Logs why not.
bool resolve_model(const char *what, std::string *path) {
    if (what[0] == '/') {
        *path = what;
        return true;
    }
    if (!load_catalog()) return false;
    for (auto &entry : g_catalog)
        if (!_stricmp(entry.token.c_str(), what)) {
            *path = entry.path;
            return true;
        }
    auto matches = search(what);
    if (matches.size() == 1) {
        *path = matches[0]->path;
        return true;
    }
    if (matches.empty()) {
        g_host->log("[props] no model matches '%s' (model search <words>)", what);
        return false;
    }
    g_host->log("[props] '%s' matches %zu models; spawn one by its token:", what, matches.size());
    for (size_t i = 0; i < matches.size() && i < 10; i++)
        g_host->log("[props]   %-12s %-40s %s", matches[i]->token.c_str(), matches[i]->name.c_str(), matches[i]->path.c_str());
    return false;
}

// ---- placement relative to the player's truck ----
// Point `ahead` m along the truck's full forward axis (local -Z, so it follows the slope the truck stands on), `right` m along
// its right axis (+X) and `up` m straight up; rotation = the truck's (tilted like the road). No raycast yet: on a road this
// lands on the surface within a few cm for short distances (docs/07 "Placement").
bool truck_relative(double ahead, double right, double up, double pos[3], float q[4]) {
    void *truck = local_truck();
    placement_t truck_place;
    if (!truck || !vcall<bool>(truck, V_GET_PLACEMENT, &truck_place)) {
        g_host->log("[props] no local truck placement (load a profile first)");
        return false;
    }
    double w = truck_place.qw, x = truck_place.qx, y = truck_place.qy, z = truck_place.qz;
    double forward_x = -2 * (x * z + w * y), forward_y = -2 * (y * z - w * x), forward_z = -(1 - 2 * (x * x + y * y));  // R*(0,0,-1)
    double right_x = 1 - 2 * (y * y + z * z), right_y = 2 * (x * y + w * z), right_z = 2 * (x * z - w * y);            // R*(1,0,0)
    pos[0] = world_x(truck_place) + forward_x * ahead + right_x * right;
    pos[1] = truck_place.y + forward_y * ahead + right_y * right + up;
    pos[2] = world_z(truck_place) + forward_z * ahead + right_z * right;
    q[0] = truck_place.qw;
    q[1] = truck_place.qx;
    q[2] = truck_place.qy;
    q[3] = truck_place.qz;
    return true;
}
void yaw_by(float q[4], float degrees) {  // pre-multiply by a yaw about world +Y (positive = counter-clockwise seen from above)
    float half = degrees * 3.14159265f / 360.0f, c = cosf(half), s = sinf(half);
    float w = c * q[0] - s * q[2], x = c * q[1] + s * q[3], y = c * q[2] + s * q[0], z = c * q[3] - s * q[1];
    q[0] = w;
    q[1] = x;
    q[2] = y;
    q[3] = z;
}

// ---- ground raycast (docs/07 "Raycast") ----
// physics_scene_physx_t (vtable 0x14244f028): +0x110 origin (placement-style pos + sector), +0x178 PxScene*.
// vtable +0xb0 = 0x141667310(scene, result*, u32 filter word0, const pos16 *origin, const float dir[3], float distance,
// void *filter_cb): normalizes dir, calls PxScene::raycast (PxScene vtable +0x2f0, hit flags 0x407) with a collector
// (vtable 0x14244f108) whose finalize (0x1416682e0) fills `result` only on a hit.
constexpr uint64_t VT_PHYS_SCENE = 0x14244f028;
constexpr size_t CTRL_PHYS_SERVER = 0x2d90, V_SCENE_RAYCAST = 0xb0;
#pragma pack(push, 1)
struct pos16 {  // the first 16 bytes of placement_t
    float x, y, z;
    int16_t sx, sz;
};
struct ray_result {  // 0x30 B, written by 0x1416682e0 on a hit
    pos16 pos;
    float normal[3];
    uint32_t pad;
    void *actor;
    uint32_t substance;
    float fraction;  // hit distance / ray length
};
#pragma pack(pop)
static_assert(sizeof(ray_result) == 0x30, "ray_result");
uint32_t g_ray_filter = 0xffffffff;  // PxQueryFilterData word0; "model raymask <hex>"

// The scene isn't at a known field yet: look for a pointer whose vtable is the scene's, in the physics server object
// (game_ctrl+0x2d90) or one array level below it. Cached by address; logged once.
void *find_scene() {
    static void *cached;
    static uint8_t *cached_server;
    uint8_t *ctrl = (uint8_t *)game_ctrl();
    uint8_t *server = ctrl ? field<uint8_t *>(ctrl, CTRL_PHYS_SERVER) : nullptr;
    if (!readable(server, 0x400)) return nullptr;
    if (server == cached_server && cached) return cached;
    void *want = game_addr(VT_PHYS_SCENE);
    for (size_t offset = 8; offset < 0x400; offset += 8) {
        uint8_t *candidate = field<uint8_t *>(server, offset);
        if (!readable(candidate, 8)) continue;
        if (*(void **)candidate == want) {
            g_host->log("[props] physics scene %p at server+0x%zx", candidate, offset);
            cached = candidate;
            cached_server = server;
            return candidate;
        }
        for (int i = 0; i < 8; i++) {  // an array of pointers
            uint8_t *element = ((uint8_t **)candidate)[i];
            if (readable(element, 8) && *(void **)element == want) {
                g_host->log("[props] physics scene %p at *(server+0x%zx)[%d]", element, offset, i);
                cached = element;
                cached_server = server;
                return element;
            }
        }
    }
    return nullptr;
}

// `model scenes`: every physics scene object under the physics server (vtable match), with its origin (+0x110) and PxScene.
static void cmd_scenes() {
    uint8_t *ctrl = (uint8_t *)game_ctrl();
    uint8_t *server = ctrl ? field<uint8_t *>(ctrl, CTRL_PHYS_SERVER) : nullptr;
    if (!readable(server, 0x400)) {
        g_host->log("[props] scenes: no physics server");
        return;
    }
    void *want = game_addr(VT_PHYS_SCENE);
    int n = 0;
    auto show = [&](uint8_t *scene, size_t offset, int index) {
        const float *o = (const float *)(scene + 0x110);
        g_host->log("[props] scene %p at server+0x%zx[%d]: origin (%.1f %.1f %.1f) sector (%d %d), PxScene %p%s", scene, offset, index,
                    (double)o[0], (double)o[1], (double)o[2], *(int16_t *)(scene + 0x11c), *(int16_t *)(scene + 0x11e),
                    field<void *>(scene, 0x178), scene == find_scene() ? "  <- used for rays" : "");
        n++;
    };
    for (size_t offset = 8; offset < 0x400; offset += 8) {
        uint8_t *candidate = field<uint8_t *>(server, offset);
        if (!readable(candidate, 8)) continue;
        if (*(void **)candidate == want) show(candidate, offset, -1);
        for (int i = 0; i < 8; i++) {
            uint8_t *element = ((uint8_t **)candidate)[i];
            if (readable(element, 0x180) && *(void **)element == want) show(element, offset, i);
        }
    }
    g_host->log("[props] scenes: %d found", n);
}

// From `from` (world metres) along `dir` (the game normalizes it) for `len` m. Returns false (no hit / no scene / fault).
bool ray_cast(const double from[3], const float dir[3], double len, ray_result *out, uint32_t filter = g_ray_filter) {
    void *scene = find_scene();
    if (!scene) return false;
    const float identity[4] = {1, 0, 0, 0};
    placement_t start = from_world(from, identity);
    pos16 origin = {start.x, start.y, start.z, start.sx, start.sz};
    memset(out, 0, sizeof *out);
    out->fraction = -1;
    __try {
        vcall<void>(scene, V_SCENE_RAYCAST, (void *)out, filter, (const pos16 *)&origin, (const float *)dir, (float)len,
                    (void *)nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[props] raycast faulted");
        return false;
    }
    return out->fraction >= 0;
}
// Straight down.
bool ray_down(const double from[3], double len, ray_result *out, uint32_t filter = g_ray_filter) {
    const float down[3] = {0, -1, 0};
    return ray_cast(from, down, len, out, filter);
}

void cmd_ray(const char *args) {  // ray [ahead m] [start height above the truck, 20] [length, 60]
    float ahead = 10, up = 20, len = 60;
    sscanf(args, "%f %f %f", &ahead, &up, &len);
    double pos[3];
    float q[4];
    if (!truck_relative(ahead, 0, 0, pos, q)) return;
    if (!find_scene()) {
        g_host->log("[props] ray: physics scene not found");
        return;
    }
    double from[3] = {pos[0], pos[1] + up, pos[2]};
    ray_result hit;
    if (!ray_down(from, len, &hit)) {
        g_host->log("[props] ray at %.0f m ahead from %.0f m up, %.0f m long: no hit (filter %08x)", (double)ahead, (double)up,
                    (double)len, g_ray_filter);
        return;
    }
    double hit_x = hit.pos.sx * 512.0 + hit.pos.x, hit_z = hit.pos.sz * 512.0 + hit.pos.z;
    g_host->log("[props] ray at %.0f m ahead: hit (%.2f, %.2f, %.2f), %.2f m from the start, normal (%.2f %.2f %.2f), actor %p, "
                "substance %u; truck-plane height there %.2f",
                (double)ahead, hit_x, (double)hit.pos.y, hit_z, hit.fraction * len, (double)hit.normal[0], (double)hit.normal[1],
                (double)hit.normal[2], hit.actor, hit.substance, pos[1]);
}

// ---- collision: a static PhysX actor from the model's .pmc (docs/07 "Collision") ----
//   pmc = resource_load(*(0x1436b8b78)+0xd8, 1, &path.pmc, 0x141e79740, 0, 0)->+0x50
//   actor = server->vt+0x60()                     (static actor; server = *(game_ctrl+0x2d90))
//   0x14157d810(pmc, &look, &variant, server, actor, &shapes, 0, &identity)   builds the shapes into `shapes`
//   actor->vt+0x110(actor, &placement); 0x141686250(actor, 1) (layer); 0x1416850b0(actor, *(game_ctrl+0x2da0)) (into the scene)
//   remove: 0x141682710(server, &shapes) (each shape), 0x141682560(server, actor)
// `shapes` copies the header of the actor's own shape list (actor+0x08: vtable + allocator scope), so the game grows it
// with its own code. With only {vtable, data, size} the grow hit p3_alloc with a null scope (fault, 2026-10-12).
constexpr uint64_t FN_RES_LOAD = 0x1401e3c60, RES_MGR = 0x1436b8b78, RES_TYPE_PMC = 0x141e79740;
constexpr uint64_t FN_COLL_BUILD = 0x14157d810, FN_ACTOR_LAYER = 0x141686250, FN_ACTOR_TO_SCENE = 0x1416850b0;
constexpr uint64_t FN_REMOVE_SHAPES = 0x141682710, FN_REMOVE_ACTOR = 0x141682560;
constexpr size_t CTRL_PHYS_SCENE = 0x2da0, V_SERVER_NEW_STATIC = 0x60, RES_MGR_POOL = 0xd8, RES_DATA = 0x50, ACTOR_SHAPES = 0x08;
#pragma pack(push, 1)
struct collision_transform {  // zero position, identity rotation, scale 1
    pos16 pos;
    float q[4];
    float scale;
};
#pragma pack(pop)

void *phys_server() {
    uint8_t *ctrl = (uint8_t *)game_ctrl();
    void *server = ctrl ? field<void *>(ctrl, CTRL_PHYS_SERVER) : nullptr;
    return readable(server, 8) ? server : nullptr;
}

void remove_collision(prop_t &prop) {
    if (!prop.actor) return;
    void *server = phys_server();
    __try {
        if (server) {
            game_fn<void(void *, void *)>(FN_REMOVE_SHAPES)(server, &prop.shapes);
            game_fn<void(void *, void *)>(FN_REMOVE_ACTOR)(server, prop.actor);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[props] #%u: removing collision faulted", prop.id);
    }
    prop.actor = nullptr;
    prop.shapes.size = 0;  // the data block (game allocator) is left behind: a few bytes per removal
}

const char *g_collision_stage = "?";
uintptr_t g_collision_fault_ip, g_collision_fault_addr;
int collision_fault_filter(EXCEPTION_POINTERS *info) {
    g_collision_fault_ip = (uintptr_t)info->ExceptionRecord->ExceptionAddress;
    g_collision_fault_addr =
        info->ExceptionRecord->NumberParameters >= 2 ? (uintptr_t)info->ExceptionRecord->ExceptionInformation[1] : 0;
    return EXCEPTION_EXECUTE_HANDLER;
}

bool add_collision(prop_t &prop) {
    if (prop.actor) return true;
    void *server = phys_server();
    uint8_t *ctrl = (uint8_t *)game_ctrl();
    void *scene = ctrl ? field<void *>(ctrl, CTRL_PHYS_SCENE) : nullptr;
    if (!server || !readable(scene, 8)) {
        g_host->log("[props] #%u collision: no physics server/scene", prop.id);
        return false;
    }
    char pmc_path[161];
    strncpy(pmc_path, prop.path, sizeof pmc_path - 1);
    pmc_path[sizeof pmc_path - 1] = 0;
    size_t len = strlen(pmc_path);
    if (len < 4 || _stricmp(pmc_path + len - 4, ".pmd")) {
        g_host->log("[props] #%u collision: not a .pmd path", prop.id);
        return false;
    }
    pmc_path[len - 1] = 'c';
    __try {
        g_collision_stage = "load pmc";
        const char *path_ref = pmc_path;
        uint8_t *resource = game_fn<uint8_t *(void *, int, const char **, void *, uint64_t, uint64_t)>(FN_RES_LOAD)(
            *(uint8_t **)game_addr(RES_MGR) + RES_MGR_POOL, 1, &path_ref, game_addr(RES_TYPE_PMC), 0, 0);
        void *pmc = readable(resource, 0x58) ? field<void *>(resource, RES_DATA) : nullptr;
        if (!pmc) {
            g_host->log("[props] #%u collision: no %s (model has no collision)", prop.id, pmc_path);
            return false;
        }
        g_collision_stage = "new static actor";
        void *actor = vcall<void *>(server, V_SERVER_NEW_STATIC);
        if (!actor) {
            g_host->log("[props] #%u collision: static actor not created", prop.id);
            return false;
        }
        memcpy(&prop.shapes, (uint8_t *)actor + ACTOR_SHAPES, sizeof prop.shapes);  // vtable + allocator scope of the game's own array
        prop.shapes.data = nullptr;
        prop.shapes.size = prop.shapes.capacity = 0;
        g_collision_stage = "build shapes";
        collision_transform identity = {{0, 0, 0, 0, 0}, {1, 0, 0, 0}, 1};
        uint64_t look = prop.look, variant = prop.variant;
        bool ok = game_fn<bool(void *, uint64_t *, uint64_t *, void *, void *, void *, uint32_t, void *)>(FN_COLL_BUILD)(
            pmc, &look, &variant, server, actor, &prop.shapes, 0, &identity);
        g_collision_stage = "set placement";
        vcall<void>(actor, V_ACTOR_SET_PLACEMENT, &prop.place);
        g_collision_stage = "layer";
        game_fn<void(void *, uint32_t)>(FN_ACTOR_LAYER)(actor, 1);
        g_collision_stage = "to scene";
        game_fn<void(void *, void *)>(FN_ACTOR_TO_SCENE)(actor, scene);
        prop.actor = actor;
        g_host->log("[props] #%u collision: %s, %llu shape(s), actor %p%s", prop.id, pmc_path,
                    (unsigned long long)prop.shapes.size, actor, ok ? "" : " (builder returned false)");
        return true;
    } __except (collision_fault_filter(GetExceptionInformation())) {
        uintptr_t game_base = (uintptr_t)GetModuleHandleA(NULL);
        g_host->log("[props] #%u collision: fault in '%s' at %p (game VA %llx), data %p; collision disabled", prop.id,
                    g_collision_stage, (void *)g_collision_fault_ip,
                    (unsigned long long)(g_collision_fault_ip - game_base + 0x140000000ull), (void *)g_collision_fault_addr);
        g_collision = false;
        g_collision_broken = true;
        return false;
    }
}

bool g_autosnap = true;  // spawn/here drop the prop onto the ground below; "model autosnap on|off"
// Move pos[1] onto the first surface below (cast from 3 m above, so an overpass or sign above isn't hit). False = no hit,
// pos unchanged. Vehicles weren't hit in-game (2026-10-12), props have no physics.
bool snap_y(double pos[3], double *was = nullptr) {
    double from[3] = {pos[0], pos[1] + 3, pos[2]};
    ray_result hit;
    if (!ray_down(from, 40, &hit)) return false;
    if (was) *was = pos[1];
    pos[1] = hit.pos.y;
    return true;
}

// ---- leveling on the ground: 4 corner raycasts + least-squares plane (docs/07 "Leveling") ----
// The model's local bounding box: b = *(*(m+0x120)+0x18), min at b+0x30, max at b+0x3c
// (in-game 2026-10-12: barrier (-0.20, 0, -3.50)..(0.20, 0.71, 3.50), sedan (-1.06, 0, -2.37)..(1.06, 1.65, 2.37)).
constexpr size_t MODEL_BOUNDS_OWNER = 0x120, BOUNDS = 0x18, BOUNDS_BOX_MIN = 0x30, BOUNDS_BOX_MAX = 0x3c;
bool model_box(void *model, float box_min[3], float box_max[3]) {
    uint8_t *owner = readable(model, 0x128) ? field<uint8_t *>(model, MODEL_BOUNDS_OWNER) : nullptr;
    uint8_t *bounds = readable(owner, 0x20) ? field<uint8_t *>(owner, BOUNDS) : nullptr;
    if (!readable(bounds, 0x48)) return false;
    memcpy(box_min, bounds + BOUNDS_BOX_MIN, 12);
    memcpy(box_max, bounds + BOUNDS_BOX_MAX, 12);
    for (int i = 0; i < 3; i++)
        if (!(box_min[i] <= box_max[i]) || box_max[i] - box_min[i] > 500) return false;
    return true;
}

// Heading of a rotation: yaw a with forward (local -Z) = (-sin a, 0, -cos a), as core.cpp's yaw_quat.
double heading_of(const float q[4]) {
    double w = q[0], x = q[1], y = q[2], z = q[3];
    double forward_x = -2 * (x * z + w * y), forward_z = -(1 - 2 * (x * x + y * y));
    return atan2(-forward_x, -forward_z);
}

// Least-squares plane h = A + B*u + C*v through 4 corner heights (u = the model's local x, v = its local z, a rectangle; heading
// a about +Y as heading_of). Works in any frame whose up is +Y (world, or a vehicle part's frame). Returns the height under
// the model's origin; q = tilt onto the plane normal * yaw a.
double fit_plane(const double u[2], const double v[2], const double h[2][2], double a, float q[4], double *tilt, double *worst_gap) {
    double ca = cos(a), sa = sin(a);
    double A = (h[0][0] + h[0][1] + h[1][0] + h[1][1]) / 4;                         // height at the box centre
    double B = ((h[1][0] + h[1][1]) - (h[0][0] + h[0][1])) / (2 * (u[1] - u[0]));  // dh/du
    double C = ((h[0][1] + h[1][1]) - (h[0][0] + h[1][0])) / (2 * (v[1] - v[0]));  // dh/dv
    if (u[1] - u[0] < 1e-3) B = 0;
    if (v[1] - v[0] < 1e-3) C = 0;
    double u_centre = (u[0] + u[1]) / 2, v_centre = (v[0] + v[1]) / 2;
    double worst = 0;  // largest corner distance from the fitted plane
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) worst = fmax(worst, fabs(h[i][j] - (A + B * (u[i] - u_centre) + C * (v[j] - v_centre))));
    double y0 = A + B * (0 - u_centre) + C * (0 - v_centre);  // the plane under the model's origin (its box bottom sits at ~0)
    // world gradient -> normal; then tilt (rotate up onto n) after the yaw
    double grad_x = B * ca + C * sa, grad_z = -B * sa + C * ca;
    double nx = -grad_x, ny = 1, nz = -grad_z, n_len = sqrt(nx * nx + ny * ny + nz * nz);
    nx /= n_len;
    ny /= n_len;
    nz /= n_len;
    double yaw_q[4] = {cos(a / 2), 0, sin(a / 2), 0};
    double axis_x = nz, axis_z = -nx, axis_len = sqrt(axis_x * axis_x + axis_z * axis_z);  // up x n
    double tilt_q[4] = {1, 0, 0, 0};
    if (axis_len > 1e-9) {
        double angle = acos(fmin(1.0, ny)), s = sin(angle / 2) / axis_len;
        tilt_q[0] = cos(angle / 2);
        tilt_q[1] = axis_x * s;
        tilt_q[2] = 0;
        tilt_q[3] = axis_z * s;
    }
    // q = tilt_q * yaw_q
    q[0] = (float)(tilt_q[0] * yaw_q[0] - tilt_q[1] * yaw_q[1] - tilt_q[2] * yaw_q[2] - tilt_q[3] * yaw_q[3]);
    q[1] = (float)(tilt_q[0] * yaw_q[1] + tilt_q[1] * yaw_q[0] + tilt_q[2] * yaw_q[3] - tilt_q[3] * yaw_q[2]);
    q[2] = (float)(tilt_q[0] * yaw_q[2] - tilt_q[1] * yaw_q[3] + tilt_q[2] * yaw_q[0] + tilt_q[3] * yaw_q[1]);
    q[3] = (float)(tilt_q[0] * yaw_q[3] + tilt_q[1] * yaw_q[2] - tilt_q[2] * yaw_q[1] + tilt_q[3] * yaw_q[0]);
    *tilt = acos(fmin(1.0, ny)) * 57.2958;
    *worst_gap = worst;
    return y0;
}

// Rest the model on the ground below pos: keeps x/z and the heading of q, sets pos[1] and q (tilted to the fitted plane).
// who = nullptr: no log lines (the plugin preview levels every frame).
// The box's bottom corners are cast straight down from 5 m above; plane h = A + B*u + C*v in the prop's local x (u) / z (v)
// frame, least squares over the 4 hits (closed form for a symmetric rectangle). Falls back to a single centre ray when the
// box is unknown or a corner misses. Returns false when nothing was hit at all.
bool level_pose(void *model, double pos[3], float q[4], const char *who) {
    float box_min[3], box_max[3];
    double a = heading_of(q), ca = cos(a), sa = sin(a);
    if (!model_box(model, box_min, box_max)) {
        if (!snap_y(pos)) return false;
        if (who) g_host->log("[props] %s: box unknown; centre snapped to %.2f", who, pos[1]);
        return true;
    }
    double u[2] = {box_min[0], box_max[0]}, v[2] = {box_min[2], box_max[2]}, h[2][2];
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            // local (u, v) -> world: x axis (cos a, 0, -sin a), z axis (sin a, 0, cos a)
            double from[3] = {pos[0] + u[i] * ca + v[j] * sa, pos[1] + 5, pos[2] - u[i] * sa + v[j] * ca};
            ray_result hit;
            if (!ray_down(from, 50, &hit)) {
                bool ok = snap_y(pos);
                if (who) g_host->log("[props] %s: corner (%.1f, %.1f) missed the ground; %s", who, u[i], v[j],
                            ok ? "centre snap only" : "no hit");
                return ok;
            }
            h[i][j] = hit.pos.y;
        }
    double tilt, worst;
    pos[1] = fit_plane(u, v, h, a, q, &tilt, &worst);
    if (who) g_host->log("[props] %s: leveled on 4 corners (%.2fx%.2f m): height %.2f, tilt %.1f deg, worst corner gap %.2f m", who,
                u[1] - u[0], v[1] - v[0], pos[1], tilt, worst);
    return true;
}

// ---- attachment to a vehicle part (docs/07 "Attachment") ----
// A vehicle's models are arrays of owner_ptr<model_object_u> (the locator lookup veh->vt+0x118 = 0x14064fda0 walks them):
// chassis *(veh+0x160) (count +0x168), cabin *(veh+0xfb8) (count +0xfc0), accessories veh+0x188 (count +0x190). A node
// can be parented to a cabin or chassis model's node with 0x1413cdd70. We don't link into the vehicle's scene
// graph (a dangling child when the truck is swapped or a remote despawns); instead every drawn frame we compose
// world = parent_world (+) off with the same call the scene graph uses for children (0x140458a00 -> 0x14139bd80).
constexpr uint64_t FN_NODE_WORLD = 0x140458a00;     // placement_t* (node*): cached world placement (node+0x00), recomputed
                                                    // when node+0x58 is 0: parent ? compose(parent_world, node+0x20) : node+0x20
constexpr uint64_t FN_PLACE_COMPOSE = 0x14139bd80;  // placement_t* (const placement_t *parent, placement_t *out, const placement_t *local)
constexpr vs_off VEH_CHASSIS_MODELS{0x160};
constexpr pv_off VEH_CABIN_MODELS{0xfb8};
using compose_fn = placement_t *(const placement_t *parent, placement_t *out, const placement_t *local);
prop_t *find_arg(const char *arg);

void *part_model(void *vehicle, size_t models_field) {  // first model of a vehicle model array, or null
    if (!readable(vehicle, VEH_CABIN_MODELS + 0x10)) return nullptr;
    void **models = field<void **>(vehicle, models_field);
    uint64_t count = field<uint64_t>(vehicle, models_field + 8);
    if (!count || count > 64 || !readable(models, 8)) return nullptr;
    return is_model(models[0]) ? models[0] : nullptr;
}
// The model a prop hangs on, re-resolved every time (never cached: vehicles come and go).
bool attached_to_us(const prop_t &prop) { return !prop.attach_player || prop.attach_player == net::my_id(); }
void *attachment_model(const prop_t &prop) {
    if (!attached_to_us(prop)) {  // a remote player's vehicle, as core.cpp shows it (clone: a game vehicle; rv: its chassis model)
        void *rv_model = nullptr;
        void *vehicle = remote_vehicle(prop.attach_player, prop.attach_part == PART_TRAILER, &rv_model);
        if (!vehicle) return prop.attach_part != PART_TRAILER && is_model(rv_model) ? rv_model : nullptr;  // rv mode: see parent_world
        void *cabin = prop.attach_part == PART_CABIN ? part_model(vehicle, VEH_CABIN_MODELS) : nullptr;
        return cabin ? cabin : part_model(vehicle, VEH_CHASSIS_MODELS);
    }
    switch (prop.attach_part) {
    case PART_TRUCK: return part_model(local_truck(), VEH_CHASSIS_MODELS);
    case PART_CABIN: {
        void *truck = local_truck();
        void *cabin = part_model(truck, VEH_CABIN_MODELS);
        return cabin ? cabin : part_model(truck, VEH_CHASSIS_MODELS);
    }
    case PART_TRAILER: return part_model(local_trailer(), VEH_CHASSIS_MODELS);
    }
    return nullptr;
}
bool parent_world(const prop_t &prop, placement_t *out) {
    // rv mode: the rv's chassis model (rv+0x270, vtable 0x142320bf0) is a traffic vehicle model, not a model_object, and the
    // model_objects under it (cab +0x1f8[0], ...) keep stale scene nodes (~16 km off; the traffic renderer has its own
    // matrices). Use the rv pose: SCS cab models sit at the vehicle origin, so an offset fitted on the owner's cab fits.
    if (!attached_to_us(prop) && prop.attach_part != PART_TRAILER && remote_rv_pose(prop.attach_player, out)) return true;
    void *model = attachment_model(prop);
    if (!model) return false;
    *out = *game_fn<placement_t *(void *)>(FN_NODE_WORLD)((uint8_t *)model + MODEL_NODE);
    return true;
}
// world = parent (+) off. Writes the prop's placement and invalidates its node; no collider (attached props have none).
bool follow(prop_t &prop) {
    placement_t parent, world;
    if (!parent_world(prop, &parent)) {
        prop.hidden = 1;
        return false;
    }
    game_fn<compose_fn>(FN_PLACE_COMPOSE)(&parent, &world, &prop.attach_off);
    prop.place = world;
    memcpy((uint8_t *)prop.model + MODEL_PLACE, &world, sizeof world);
    void *node = (uint8_t *)prop.model + MODEL_NODE;
    game_fn<void(void *, void *)>(FN_NODE_SET_PARENT)(node, field<void *>(node, NODE_PARENT));
    prop.hidden = 0;
    return true;
}
// off = parent^-1 (+) world (what keeps the prop exactly where it is when attaching).
placement_t relative_to(const placement_t &parent, const placement_t &world) {
    double d[3] = {world_x(world) - world_x(parent), (double)world.y - parent.y, world_z(world) - world_z(parent)};
    double qw = parent.qw, qx = -parent.qx, qy = -parent.qy, qz = -parent.qz;  // conjugate
    // v' = q v q*: t = 2 (q.xyz x v); v' = v + w t + q.xyz x t
    double tx = 2 * (qy * d[2] - qz * d[1]), ty = 2 * (qz * d[0] - qx * d[2]), tz = 2 * (qx * d[1] - qy * d[0]);
    placement_t off = {};
    off.x = (float)(d[0] + qw * tx + (qy * tz - qz * ty));
    off.y = (float)(d[1] + qw * ty + (qz * tx - qx * tz));
    off.z = (float)(d[2] + qw * tz + (qx * ty - qy * tx));
    off.qw = (float)(qw * world.qw - qx * world.qx - qy * world.qy - qz * world.qz);
    off.qx = (float)(qw * world.qx + qx * world.qw + qy * world.qz - qz * world.qy);
    off.qy = (float)(qw * world.qy - qx * world.qz + qy * world.qw + qz * world.qx);
    off.qz = (float)(qw * world.qz + qx * world.qy - qy * world.qx + qz * world.qw);
    return off;
}

// Rest an attached prop on its part, the way level_pose rests one on the ground: 4 rays straight down at the prop's box corners
// (kept x/z and heading in the part's frame), hits taken back into the part's frame, plane fit there (height + tilt).
// Filter word 0 = no filtering (PhysX skips the word0 test for an all-zero query filter), so the vehicle's own dynamic shapes
// are hit; 0xffffffff (the ground filter) misses them. A hit only counts inside the part model's box height range. Falls back
// to one centre ray, then leaves `off` unchanged. Our attached props have no collider, so they can't hit themselves.
bool fit_on_part(prop_t &prop, void *part, const placement_t &parent, placement_t &off, const char *who) {
    float part_min[3], part_max[3];
    if (!model_box(part, part_min, part_max)) {
        g_host->log("[props] %s: part box unknown; not fitted", who);
        return false;
    }
    auto cast = [&](double local_x, double local_z, double *local_y) {  // part frame (x, z) -> height of the first hit below
        placement_t top = {}, world;
        top.x = (float)local_x;
        top.y = part_max[1] + 1;
        top.z = (float)local_z;
        top.qw = 1;
        game_fn<compose_fn>(FN_PLACE_COMPOSE)(&parent, &world, &top);
        double from[3] = {world_x(world), world.y, world_z(world)};
        ray_result hit;
        if (!ray_down(from, part_max[1] - part_min[1] + 1.5, &hit, 0)) return false;
        placement_t hit_place = {};
        hit_place.x = hit.pos.x;
        hit_place.y = hit.pos.y;
        hit_place.z = hit.pos.z;
        hit_place.sx = hit.pos.sx;
        hit_place.sz = hit.pos.sz;
        hit_place.qw = 1;
        *local_y = relative_to(parent, hit_place).y;
        return *local_y > part_min[1] && *local_y <= part_max[1] + 0.01;
    };
    float box_min[3], box_max[3], off_q[4] = {off.qw, off.qx, off.qy, off.qz};
    double a = heading_of(off_q), ca = cos(a), sa = sin(a);
    if (model_box(prop.model, box_min, box_max)) {
        double u[2] = {box_min[0], box_max[0]}, v[2] = {box_min[2], box_max[2]}, h[2][2];
        bool all = true;
        for (int i = 0; i < 2 && all; i++)
            for (int j = 0; j < 2 && all; j++) all = cast(off.x + u[i] * ca + v[j] * sa, off.z - u[i] * sa + v[j] * ca, &h[i][j]);
        if (all) {
            double tilt, worst;
            float q[4];
            off.y = (float)fit_plane(u, v, h, a, q, &tilt, &worst);
            off.qw = q[0];
            off.qx = q[1];
            off.qy = q[2];
            off.qz = q[3];
            g_host->log("[props] %s: rests on the %s on 4 corners (%.2fx%.2f m): up %.2f, tilt %.1f deg, worst corner gap %.2f m", who,
                        PART_NAMES[prop.attach_part ? prop.attach_part : PART_CABIN], u[1] - u[0], v[1] - v[0], (double)off.y, tilt,
                        worst);
            return true;
        }
    }
    double local_y;
    if (cast(off.x, off.z, &local_y)) {
        off.y = (float)local_y;
        g_host->log("[props] %s: corners missed the part; centre ray: up %.2f", who, local_y);
        return true;
    }
    g_host->log("[props] %s: no ray hit the part (box top %.2f kept)", who, (double)part_max[1]);
    return false;
}

// PROP_SET for a server prop with this attachment (part 0 = detach); pos/q = where it would be now (the world fallback).
void send_attach(const prop_t &prop, uint8_t part, uint16_t player, const placement_t &off) {
    net::prop_msg msg;
    to_msg(prop, msg);
    prop_t probe = prop;
    probe.attach_part = part;
    probe.attach_player = player;
    probe.attach_off = off;
    placement_t parent, world = prop.place;
    if (part && parent_world(probe, &parent)) game_fn<compose_fn>(FN_PLACE_COMPOSE)(&parent, &world, &off);
    msg.pos[0] = world_x(world);
    msg.pos[1] = world.y;
    msg.pos[2] = world_z(world);
    msg.q[0] = world.qw;
    msg.q[1] = world.qx;
    msg.q[2] = world.qy;
    msg.q[3] = world.qz;
    msg.attach_part = part;
    msg.attach_player = part ? player : 0;
    msg.attach_off[0] = off.x;
    msg.attach_off[1] = off.y;
    msg.attach_off[2] = off.z;
    msg.attach_q[0] = off.qw;
    msg.attach_q[1] = off.qx;
    msg.attach_q[2] = off.qy;
    msg.attach_q[3] = off.qz;
    net::send_prop(msg);
}

int part_from_name(const char *name) {
    for (int i = 1; i < PART_COUNT; i++)
        if (!_stricmp(name, PART_NAMES[i])) return i;
    return -1;
}

// model attach <id|last> truck|cabin|roof|trailer [ahead right up [yaw]]
//   no offsets: stays where it is now, then follows. roof = cabin, on top of the cabin model's box (centre). With offsets:
//   metres along the part's forward/right/up axes from its model origin, facing forward, turned by yaw (deg, ccw from above).
void attach(const char *args) {
    char id_arg[16], part_arg[16];
    float ahead = 0, right = 0, up = 0, yaw = 0;
    int count = sscanf(args, "%15s %15s %f %f %f %f", id_arg, part_arg, &ahead, &right, &up, &yaw);
    if (count < 2) {
        g_host->log("[props] usage: model attach <id|last> truck|cabin|roof|trailer[@player] [ahead right up [yaw]]");
        return;
    }
    uint16_t player = 0;  // <part>@<player>: a remote player's vehicle (as we show it); default ours
    if (char *at_sign = strchr(part_arg, '@')) {
        player = (uint16_t)atoi(at_sign + 1);
        *at_sign = 0;
    }
    if (player == net::my_id()) player = 0;
    bool roof = !_stricmp(part_arg, "roof");
    int part = roof ? PART_CABIN : part_from_name(part_arg);
    if (part < 0) {
        g_host->log("[props] attach: unknown part '%s' (truck|cabin|roof|trailer)", part_arg);
        return;
    }
    prop_t *prop = find_arg(id_arg);
    if (!prop) return;
    bool server = prop->server_id && joined();
    prop_t probe = *prop;
    probe.attach_part = (uint8_t)part;
    probe.attach_player = player;
    void *target_model = attachment_model(probe);
    placement_t parent;
    if (!target_model || !parent_world(probe, &parent)) {
        g_host->log("[props] attach: no %s model on %s (no trailer? not spawned here?)", part_arg,
                    player ? "that player's vehicle" : "our vehicle");
        return;
    }
    placement_t off = {};
    off.qw = 1;
    if (roof && count < 3) {
        float box_min[3], box_max[3];
        if (!model_box(target_model, box_min, box_max)) {
            g_host->log("[props] attach: cabin box unknown; give offsets");
            return;
        }
        off.x = (box_min[0] + box_max[0]) / 2;
        off.y = box_max[1];
        off.z = (box_min[2] + box_max[2]) / 2;
        g_host->log("[props] attach: cabin box (%.2f %.2f %.2f)..(%.2f %.2f %.2f)", box_min[0], box_min[1], box_min[2], box_max[0],
                    box_max[1], box_max[2]);
        fit_on_part(*prop, target_model, parent, off, "attach");  // the box top includes horns/visors/lights: rest on the collision
    } else if (count >= 3) {
        off.x = right;
        off.y = up;
        off.z = -ahead;
        if (yaw != 0) {
            float q[4] = {1, 0, 0, 0};
            yaw_by(q, yaw);
            off.qw = q[0];
            off.qx = q[1];
            off.qy = q[2];
            off.qz = q[3];
        }
    } else {
        off = relative_to(parent, prop->place);
        placement_t back;  // round trip through the game's compose: should land on the same spot
        game_fn<compose_fn>(FN_PLACE_COMPOSE)(&parent, &back, &off);
        g_host->log("[props] attach: kept in place; round trip error %.3f m",
                    sqrt(pow(world_x(back) - world_x(prop->place), 2) + pow((double)back.y - prop->place.y, 2) +
                         pow(world_z(back) - world_z(prop->place), 2)));
    }
    if (server) {  // a request; the server's echo attaches it on every client (on_set)
        send_attach(*prop, (uint8_t)part, player ? player : net::my_id(), off);
        g_host->log("[props] attach request for server prop %u sent (%s, right %.2f up %.2f ahead %.2f)", prop->server_id,
                    roof ? "cabin roof" : PART_NAMES[part], off.x, off.y, -off.z);
        return;
    }
    remove_collision(*prop);  // a static collider can't follow a vehicle
    prop->attach_off = off;
    prop->attach_player = player;
    prop->attach_part = (uint8_t)part;
    follow(*prop);
    g_host->log("[props] #%u attached to the %s (model %p): offset right %.2f up %.2f ahead %.2f; now at (%.1f, %.1f, %.1f)",
                prop->id, roof ? "cabin roof" : PART_NAMES[part], target_model, off.x, off.y, -off.z, world_x(prop->place),
                (double)prop->place.y, world_z(prop->place));
}

void detach(const char *args) {
    prop_t *prop = find_arg(args);
    if (!prop) return;
    if (!prop->attach_part) {
        g_host->log("[props] #%u isn't attached", prop->id);
        return;
    }
    if (!prop->hidden) follow(*prop);  // last pose: it stays where it was
    if (prop->server_id && joined()) {
        placement_t none = {};
        none.qw = 1;
        send_attach(*prop, 0, 0, none);
        g_host->log("[props] detach request for server prop %u sent", prop->server_id);
        return;
    }
    prop->attach_part = PART_NONE;
    prop->hidden = 0;
    place(*prop);
    sync_collision(*prop);
    g_host->log("[props] #%u detached at (%.1f, %.1f, %.1f)", prop->id, world_x(prop->place), (double)prop->place.y,
                world_z(prop->place));
}

// move/rot on an attached prop shift its offset in the part's frame instead
bool attached_refuse(const prop_t &prop, const char *what) {
    if (!prop.attach_part) return false;
    g_host->log("[props] #%u is attached to the %s: %s doesn't apply (use move/rot, or detach first)", prop.id,
                PART_NAMES[prop.attach_part], what);
    return true;
}

unsigned g_last;  // the last prop we spawned (its server id while joined): "last" in commands. Not persisted.

prop_t *find_arg(const char *arg) {  // "<id>" or "last"
    unsigned id = !strncmp(arg, "last", 4) ? g_last : (unsigned)atoi(arg);
    prop_t *prop = id ? find_prop(id) : nullptr;
    if (!prop) g_host->log("[props] no prop '%s'", arg);
    return prop;
}

// Move/rotate a prop: a request while it's a server prop, else directly.
void apply_place(prop_t &prop, const double pos[3], const float q[4], const char *what) {
    if (prop.server_id && joined()) {
        net::prop_msg msg;
        to_msg(prop, msg);
        memcpy(msg.pos, pos, sizeof msg.pos);
        memcpy(msg.q, q, sizeof msg.q);
        net::send_prop(msg);
        g_host->log("[props] %s request for server prop %u sent", what, prop.server_id);
        return;
    }
    prop.place = from_world(pos, q);
    place(prop);
    g_host->log("[props] #%u %s: (%.2f, %.2f, %.2f)", prop.id, what, pos[0], pos[1], pos[2]);
}

void spawn(const char *args) {
    char what[161] = "", look[16] = "default", variant[16] = "default";
    float ahead = 10, right = 0;
    if (sscanf(args, "%160s %f %f %15s %15s", what, &ahead, &right, look, variant) < 1) {
        g_host->log("[props] usage: model spawn <name|token|/path.pmd> [metres ahead] [metres right] [look] [variant]");
        return;
    }
    std::string path;
    if (!resolve_model(what, &path)) return;
    if (!path_ok(path.c_str())) {  // never send one
        g_host->log("[props] spawn: %s isn't a .pmd in the game's files", path.c_str());
        return;
    }
    uint64_t look_token, variant_token;
    if (!otp::token_exact(look, &look_token) || !otp::token_exact(variant, &variant_token)) {
        g_host->log("[props] look/variant must be tokens (a-z0-9_, max 12)");
        return;
    }
    double pos[3];
    float q[4];
    if (!truck_relative(ahead, right, 0, pos, q)) return;
    if (g_autosnap && !snap_y(pos)) g_host->log("[props] spawn: no ground hit below; using the truck's road plane");
    if (joined()) {
        net::prop_msg msg = {};
        memcpy(msg.pos, pos, sizeof pos);
        memcpy(msg.q, q, sizeof q);
        msg.look = look_token;
        msg.variant = variant_token;
        strncpy(msg.path, path.c_str(), sizeof msg.path - 1);
        net::send_prop(msg);
        g_last = 0;  // set when the server's echo of our request arrives (on_set)
        g_host->log("[props] create request sent to the server: %s at (%.1f, %.1f, %.1f)", msg.path, pos[0], pos[1], pos[2]);
        return;
    }
    prop_t *prop = make_prop(path.c_str(), look_token, variant_token, from_world(pos, q), 0, 0);
    if (!prop) return;
    g_last = prop->id;
    if (g_autosnap && level_pose(prop->model, pos, q, "spawn")) {
        prop->place = from_world(pos, q);
        place(*prop);
    }
    g_host->log("[props] #%u spawned %s (look %s, variant %s) at (%.1f, %.1f, %.1f), %.0f m ahead %.0f m right", prop->id,
                path.c_str(), look, variant, pos[0], pos[1], pos[2], (double)ahead, (double)right);
}

void cmd_despawn(prop_t &prop) {
    if (prop.server_id && joined()) {
        net::send_prop_remove(prop.server_id);
        g_host->log("[props] remove request for server prop %u sent", prop.server_id);
        return;
    }
    despawn(prop);
    g_host->log("[props] #%u despawn queued", prop.id);
}

// model nudge <id|last> <dx> <dy> <dz> [yaw]: world axes (x east, y up, z south) + yaw in degrees
void nudge(const char *args) {
    char id_arg[16];
    float dx = 0, dy = 0, dz = 0, yaw = 0;
    if (sscanf(args, "%15s %f %f %f %f", id_arg, &dx, &dy, &dz, &yaw) < 4) {
        g_host->log("[props] usage: model nudge <id|last> <dx> <dy> <dz> [yaw deg]");
        return;
    }
    prop_t *prop = find_arg(id_arg);
    if (!prop || attached_refuse(*prop, "nudge")) return;
    double pos[3] = {world_x(prop->place) + dx, prop->place.y + dy, world_z(prop->place) + dz};
    float q[4] = {prop->place.qw, prop->place.qx, prop->place.qy, prop->place.qz};
    if (yaw != 0) yaw_by(q, yaw);
    apply_place(*prop, pos, q, "nudge");
}

// model move <id|last> <ahead> [right] [up]: along the truck's forward/right axes, keeps the prop's rotation
void move_relative(const char *args) {
    char id_arg[16];
    float ahead = 0, right = 0, up = 0;
    if (sscanf(args, "%15s %f %f %f", id_arg, &ahead, &right, &up) < 2) {
        g_host->log("[props] usage: model move <id|last> <ahead> [right] [up]");
        return;
    }
    prop_t *prop = find_arg(id_arg);
    if (!prop) return;
    if (prop->attach_part) {  // along the part's own axes
        placement_t off = prop->attach_off;
        off.x += right;
        off.y += up;
        off.z -= ahead;
        if (prop->server_id && joined()) {
            send_attach(*prop, prop->attach_part, prop->attach_player, off);
            g_host->log("[props] move request for server prop %u sent", prop->server_id);
            return;
        }
        prop->attach_off = off;
        g_host->log("[props] #%u offset on the %s: right %.2f up %.2f ahead %.2f", prop->id, PART_NAMES[prop->attach_part],
                    prop->attach_off.x, prop->attach_off.y, -prop->attach_off.z);
        return;
    }
    double origin[3], target[3];
    float truck_q[4];
    if (!truck_relative(0, 0, 0, origin, truck_q) || !truck_relative(ahead, right, up, target, truck_q)) return;
    double pos[3] = {world_x(prop->place) + target[0] - origin[0], prop->place.y + target[1] - origin[1],
                     world_z(prop->place) + target[2] - origin[2]};
    float q[4] = {prop->place.qw, prop->place.qx, prop->place.qy, prop->place.qz};
    apply_place(*prop, pos, q, "move");
}

// model rot <id|last> <degrees>: turn about world up (positive = counter-clockwise seen from above)
void rotate(const char *args) {
    char id_arg[16];
    float yaw = 0;
    if (sscanf(args, "%15s %f", id_arg, &yaw) < 2) {
        g_host->log("[props] usage: model rot <id|last> <degrees>");
        return;
    }
    prop_t *prop = find_arg(id_arg);
    if (!prop) return;
    if (prop->attach_part) {  // about the part's up axis
        float q[4] = {prop->attach_off.qw, prop->attach_off.qx, prop->attach_off.qy, prop->attach_off.qz};
        yaw_by(q, yaw);
        placement_t off = prop->attach_off;
        off.qw = q[0];
        off.qx = q[1];
        off.qy = q[2];
        off.qz = q[3];
        if (prop->server_id && joined()) {
            send_attach(*prop, prop->attach_part, prop->attach_player, off);
            g_host->log("[props] rotate request for server prop %u sent", prop->server_id);
            return;
        }
        prop->attach_off = off;
        g_host->log("[props] #%u turned %.0f deg on the %s", prop->id, (double)yaw, PART_NAMES[prop->attach_part]);
        return;
    }
    double pos[3] = {world_x(prop->place), prop->place.y, world_z(prop->place)};
    float q[4] = {prop->place.qw, prop->place.qx, prop->place.qy, prop->place.qz};
    yaw_by(q, yaw);
    apply_place(*prop, pos, q, "rotate");
}

// model bounds <id|last>: debug dump of the model bounds (*(*(m+0x120)+0x18), sphere at +0x20..+0x2c), to find the box
void bounds(const char *args) {
    prop_t *prop = find_arg(args);
    if (!prop) return;
    uint8_t *owner = field<uint8_t *>(prop->model, MODEL_BOUNDS_OWNER);
    uint8_t *bounds_data = readable(owner, 0x20) ? field<uint8_t *>(owner, BOUNDS) : nullptr;
    if (!readable(bounds_data, 0x60)) {
        g_host->log("[props] bounds: unreadable (t %p)", owner);
        return;
    }
    float *values = (float *)bounds_data;
    for (int i = 0; i < 24; i += 4)
        g_host->log("[props] bounds +%02x: %9.3f %9.3f %9.3f %9.3f", i * 4, (double)values[i], (double)values[i + 1],
                    (double)values[i + 2], (double)values[i + 3]);
}

// model level|snap <id|last>: rest an existing prop on the ground below it (4 corners, keeps x/z and heading)
void snap(const char *args) {
    prop_t *prop = find_arg(args);
    if (!prop) return;
    if (prop->attach_part) {  // re-rest it on its part (keeps x/z and heading on the part)
        void *part = attachment_model(*prop);
        placement_t parent, off = prop->attach_off;
        if (!part || !parent_world(*prop, &parent)) {
            g_host->log("[props] level: the %s isn't there", PART_NAMES[prop->attach_part]);
            return;
        }
        if (!fit_on_part(*prop, part, parent, off, "level")) return;
        if (prop->server_id && joined()) {
            send_attach(*prop, prop->attach_part, prop->attach_player, off);
            g_host->log("[props] level request for server prop %u sent", prop->server_id);
        } else {
            prop->attach_off = off;
        }
        return;
    }
    double pos[3] = {world_x(prop->place), prop->place.y, world_z(prop->place)};
    float q[4] = {prop->place.qw, prop->place.qx, prop->place.qy, prop->place.qz};
    if (!level_pose(prop->model, pos, q, "level")) {
        g_host->log("[props] level: no ground hit below prop '%s'", args);
        return;
    }
    apply_place(*prop, pos, q, "level");
}

// model here <id|last> [ahead] [right]: put an existing prop in front of the truck again (with the truck's rotation)
void here(const char *args) {
    char id_arg[16];
    float ahead = 10, right = 0;
    if (sscanf(args, "%15s %f %f", id_arg, &ahead, &right) < 1) {
        g_host->log("[props] usage: model here <id|last> [ahead] [right]");
        return;
    }
    prop_t *prop = find_arg(id_arg);
    if (!prop || attached_refuse(*prop, "here")) return;
    double pos[3];
    float q[4];
    if (!truck_relative(ahead, right, 0, pos, q)) return;
    if (g_autosnap && !level_pose(prop->model, pos, q, "here"))
        g_host->log("[props] here: no ground hit below; using the truck's road plane");
    apply_place(*prop, pos, q, "here");
}

// ---- lights (docs/07 "Lights") ----
// A model's hookup instances: array model+0x320 (count +0x328). Every flare_blink (descriptor 0x141e193c0; flare_vehicle <-
// light_source <- flare <- model_hookup) has a "disabled" byte at +0x240: we write !on there. The player modes follow the
// lamp word (veh+0x2a0) of the vehicle the prop is attached to: bit 0x2 low beam, 0x200 beacons; unattached = off.
constexpr uint64_t DESC_FLARE_BLINK = 0x141e193c0;
constexpr uint64_t DESC_LIGHT_SOURCE = 0x141e19320, LIGHT_MGR_PTR = 0x1436b8d70;  // the light manager is game_ctrl
constexpr size_t MODEL_HOOKUPS = 0x320, FLARE_DISABLED = 0x240;
constexpr uint32_t LAMP_LOW_BEAM = 0x2, LAMP_BEACONS = 0x200;  // in VEH_LAMPS (docs/07 "Lights")
const char *const LIGHT_NAMES[] = {"default", "on", "off", "headlights", "!headlights", "beacons", "!beacons"};

void *attachment_vehicle(const prop_t &prop) {  // the vehicle whose lamps drive a player light mode
    if (!prop.attach_part) return nullptr;
    if (attached_to_us(prop)) return local_truck();  // a trailer's lamps follow the truck
    void *rv_model = nullptr;
    return remote_vehicle(prop.attach_player, false, &rv_model);
}
int flare_count(void *model, int *total) {
    uint8_t **hookups = field<uint8_t **>(model, MODEL_HOOKUPS);
    uint64_t count = field<uint64_t>(model, MODEL_HOOKUPS + 8);
    *total = (int)count;
    int flares = 0;
    if (!hookups || count > 4096) return 0;
    for (uint64_t i = 0; i < count; i++)
        if (hookups[i] && desc_is(unit_desc(hookups[i]), DESC_FLARE_BLINK)) flares++;
    return flares;
}
// Real lamps (plain light_source hookups, not flares): lit while always_on +0x198 or the byte at +0x218 is set (vt+0xe0
// 0x1406edc50). +0x218 comes from the hookup ctx (the map's street-lamp state; we pass an empty ctx, so it's null) and
// the roadwork light's default variant uses a lamp without always_on, so it never lit. The tick (0x1406ed9b0 ->
// 0x1406ee5c0) (un)registers the light with the light manager by itself, so writing +0x198 is the whole switch.
// Default mode = lit (a placed lamp should shine); off/player modes as for flares.
// light_source fields (diagnostics in log_light)
constexpr size_t LIGHT_PARENT = 0x50, LIGHT_FADE = 0x108, LIGHT_TYPE = 0x110, LIGHT_RANGE = 0x168, LIGHT_RANGE_2 = 0x16c,
                 LIGHT_ALWAYS_ON = 0x198, LIGHT_1A0 = 0x1a0, LIGHT_NODE = 0x1b0, LIGHT_REGISTERED = 0x210, LIGHT_LAMP_WORD = 0x218,
                 LIGHT_INTENSITY = 0x228, HOOKUP_LOCAL_POS = 0x30;
void apply_light(prop_t &prop) {
    if (!is_model(prop.model) || !(field<uint32_t>(prop.model, MODEL_FLAGS) & MODEL_LOADED)) return;
    bool on = prop.light == otp::PL_DEFAULT;
    if (prop.light == otp::PL_ON) {
        on = true;
    } else if (prop.light >= otp::PL_HEADLIGHTS) {
        void *vehicle = attachment_vehicle(prop);
        if (vehicle && readable(vehicle, VEH_LAMPS + 4)) {
            uint32_t lamps = field<uint32_t>(vehicle, VEH_LAMPS);
            bool bit = (prop.light <= otp::PL_NOT_HEADLIGHTS) ? (lamps & LAMP_LOW_BEAM) != 0 : (lamps & LAMP_BEACONS) != 0;
            on = (prop.light == otp::PL_HEADLIGHTS || prop.light == otp::PL_BEACONS) ? bit : !bit;
        }
    }
    if (prop.lit == (int8_t)on) return;
    uint8_t **hookups = field<uint8_t **>(prop.model, MODEL_HOOKUPS);
    uint64_t count = field<uint64_t>(prop.model, MODEL_HOOKUPS + 8);
    if (!hookups || count > 4096) return;
    for (uint64_t i = 0; i < count; i++) {
        if (!hookups[i]) continue;
        void *desc = unit_desc(hookups[i]);
        if (desc_is(desc, DESC_FLARE_BLINK)) {
            if (prop.light) field<uint8_t>(hookups[i], FLARE_DISABLED) = !on;  // default: as loaded
        } else if (desc_is(desc, DESC_LIGHT_SOURCE)) {
            field<uint8_t>(hookups[i], LIGHT_ALWAYS_ON) = on;
        }
    }
    prop.lit = (int8_t)on;
}

// Model-loaded step: vt+0x140 finishes the load (0x1415e9760; no-op once flags bit 8 is set), then
// vt+0xf0 = 0x1415e44a0(model, ctx, 1) creates the model's hookups: for each hookup locator in the descriptor it clones the
// named hookup unit (lights, flares, ...), inits it with hookup->vt+0x60(hookup, model, &placement, ctx, flag) and appends it
// to model+0x320. ctx maps a hookup class to extra data (the game fills it in e.g. 0x14078f9a0); we pass it empty:
// {vtable 0x14225ba20, two array_dyn_t (vtable 0x1421d2e48) with one inline slot each, size 0}. Without this a prop has
// no hookups at all: no light sources, no flares (in-game 2026-10-12: roadwork_light had 0).
constexpr uint64_t VT_HOOKUP_CTX = 0x14225ba20, VT_HOOKUP_CTX_ARRAY = 0x1421d2e48;
constexpr size_t V_MODEL_FINISH_LOAD = 0x140, V_MODEL_MAKE_HOOKUPS = 0xf0, V_MODEL_TICK_HOOKUPS = 0x88;
struct hookup_ctx {
    struct array {
        const void *vtable;
        void *data;
        uint64_t size, capacity, inline_slot;
    };
    const void *vtable;
    array a, b;
};
void make_hookups(prop_t &prop) {
    prop.hookups = 1;  // once, even if it faults
    hookup_ctx ctx = {};
    ctx.vtable = game_addr(VT_HOOKUP_CTX);
    ctx.a = {game_addr(VT_HOOKUP_CTX_ARRAY), &ctx.a.inline_slot, 0, 1, 0};
    ctx.b = {game_addr(VT_HOOKUP_CTX_ARRAY), &ctx.b.inline_slot, 0, 1, 0};
    __try {
        vcall<void>(prop.model, V_MODEL_FINISH_LOAD);
        vcall<void>(prop.model, V_MODEL_MAKE_HOOKUPS, (void *)&ctx, (uint8_t)1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[props] #%u: creating hookups faulted", prop.id);
        return;
    }
    int total, flares = flare_count(prop.model, &total);
    if (total) g_host->log("[props] #%u: %d hookup(s), %d blinking flare(s)", prop.id, total, flares);
    prop.lit = -1;  // (re)apply the light mode to the new flares
}

int light_from(const char *name) {
    for (int i = 0; i <= otp::PL_NOT_BEACONS; i++)
        if (!_stricmp(name, LIGHT_NAMES[i])) return i;
    return -1;
}
// model light <id> on|off|headlights|!headlights|beacons|!beacons|default
void cmd_light(const char *args) {
    char id_arg[16], mode_arg[16];
    if (sscanf(args, "%15s %15s", id_arg, mode_arg) < 2) {
        g_host->log("[props] usage: model light <id|last> on|off|headlights|!headlights|beacons|!beacons|default");
        return;
    }
    int mode = light_from(mode_arg);
    if (mode < 0) {
        g_host->log("[props] light: unknown mode '%s'", mode_arg);
        return;
    }
    prop_t *prop = find_arg(id_arg);
    if (!prop) return;
    int total, flares = flare_count(prop->model, &total);
    if (!total) g_host->log("[props] #%u has no light hookups; the mode is stored but changes nothing", prop->id);
    if (prop->server_id && joined()) {
        net::prop_msg msg;
        to_msg(*prop, msg);
        msg.light = (uint8_t)mode;
        net::send_prop(msg);
        g_host->log("[props] light request for server prop %u sent (%s)", prop->server_id, LIGHT_NAMES[mode]);
        return;
    }
    prop->light = (uint8_t)mode;
    prop->lit = -1;
    g_host->log("[props] #%u light %s (%d blinking flare(s))", prop->id, LIGHT_NAMES[mode], flares);
}
// A light_source hookup (descriptor 0x141e19320; real light, not just a flare) and the game's light manager
// *(0x1436b8d70): +0x3278/+0x3280 array of light pointers, +0x32a0/+0x32a8 static records (light +0x50 == 0),
// +0x32c8/+0x32d0 moving records; a record is 0x20 B {u8 flag, pos (sector-relative) +4, radius +0x14, light +0x18}.
// The light registers itself there (0x1406ee5c0) when range +0x168 > 0 and intensity +0x228 != 0; +0x210 = registered.
constexpr size_t LIGHT_MGR_LIGHTS = 0x3278, LIGHT_MGR_LIGHT_COUNT = 0x3280, LIGHT_MGR_STATIC = 0x32a0,
                 LIGHT_MGR_STATIC_COUNT = 0x32a8, LIGHT_MGR_MOVING = 0x32c8, LIGHT_MGR_MOVING_COUNT = 0x32d0;
constexpr size_t LIGHT_RECORD_SIZE = 0x20, RECORD_POS = 0x04, RECORD_SECTOR = 0x10, RECORD_RADIUS = 0x14, RECORD_LIGHT = 0x18;
void log_light(uint8_t *light) {
    uint8_t *manager = field<uint8_t *>(game_addr(LIGHT_MGR_PTR), 0);
    int in_list = -1, in_records = -1;
    uint64_t light_count = 0, static_count = 0, moving_count = 0;
    if (manager) {
        void **lights = field<void **>(manager, LIGHT_MGR_LIGHTS);
        light_count = field<uint64_t>(manager, LIGHT_MGR_LIGHT_COUNT);
        static_count = field<uint64_t>(manager, LIGHT_MGR_STATIC_COUNT);
        moving_count = field<uint64_t>(manager, LIGHT_MGR_MOVING_COUNT);
        for (uint64_t i = 0; lights && i < light_count && i < 100000; i++)
            if (lights[i] == light) {
                in_list = (int)i;
                break;
            }
        for (int moving = 0; moving < 2 && in_records < 0; moving++) {
            uint8_t *records = field<uint8_t *>(manager, moving ? LIGHT_MGR_MOVING : LIGHT_MGR_STATIC);
            uint64_t count = moving ? moving_count : static_count;
            for (uint64_t i = 0; records && i < count && i < 100000; i++) {
                uint8_t *record = records + i * LIGHT_RECORD_SIZE;
                if (field<void *>(record, RECORD_LIGHT) == light) {
                    in_records = (int)i;
                    g_host->log("[props]     record %s[%d]: flag %u pos (%.1f, %.1f, %.1f) sector (%d, %d) radius %.1f",
                                moving ? "moving" : "static", in_records, records[i * LIGHT_RECORD_SIZE],
                                field<float>(record, RECORD_POS), field<float>(record, RECORD_POS + 4),
                                field<float>(record, RECORD_POS + 8), field<int16_t>(record, RECORD_SECTOR),
                                field<int16_t>(record, RECORD_SECTOR + 2), field<float>(record, RECORD_RADIUS));
                    break;
                }
            }
        }
    }
    g_host->log("[props]     light: always %u lampword %p(%u) range %.2f/%.2f type %d intensity %.2f fade %.2f registered %u "
                "parent %p +1a0 %p; manager %p: %llu lights (ours %d), %llu static, %llu moving records (ours %d)",
                field<uint8_t>(light, LIGHT_ALWAYS_ON), field<uint8_t *>(light, LIGHT_LAMP_WORD),
                field<uint8_t *>(light, LIGHT_LAMP_WORD) ? *field<uint8_t *>(light, LIGHT_LAMP_WORD) : 0,
                field<float>(light, LIGHT_RANGE), field<float>(light, LIGHT_RANGE_2), field<int>(light, LIGHT_TYPE),
                field<float>(light, LIGHT_INTENSITY), field<float>(light, LIGHT_FADE), field<uint8_t>(light, LIGHT_REGISTERED),
                field<void *>(light, LIGHT_PARENT), field<void *>(light, LIGHT_1A0), manager, (unsigned long long)light_count,
                in_list, (unsigned long long)static_count, (unsigned long long)moving_count, in_records);
    // Scene nodes (0x140458a00 = world placement of a node {world cache, local +0x20, parent +0x40, dirty +0x58}): the light
    // node +0x1b0 is a child of the hookup node +0x10 (ctor 0x1406ec830), which init parents to the model's node +0x10.
    // The light pass takes the light's position from it (vt+0xf0 = 0x1406edc80).
    float *local_pos = (float *)(light + HOOKUP_LOCAL_POS);
    float *world = game_fn<float *(void *)>(FN_NODE_WORLD)(light + LIGHT_NODE);
    g_host->log("[props]     hookup local (%.2f, %.2f, %.2f); light world (%.1f, %.1f, %.1f) sector (%d, %d)", local_pos[0],
                local_pos[1], local_pos[2], world[0], world[1], world[2], ((int16_t *)world)[6], ((int16_t *)world)[7]);
}
// model hookups <id>: every hookup instance on the model with its class (diagnostic)
void cmd_hookups(const char *args) {
    prop_t *prop = find_arg(args);
    if (!prop) return;
    uint8_t **hookups = field<uint8_t **>(prop->model, MODEL_HOOKUPS);
    uint64_t count = field<uint64_t>(prop->model, MODEL_HOOKUPS + 8);
    g_host->log("[props] #%u: %llu hookup(s) at %p", prop->id, (unsigned long long)count, hookups);
    for (uint64_t i = 0; hookups && i < count && i < 64; i++) {
        if (!hookups[i]) continue;
        void *desc = unit_desc(hookups[i]);
        g_host->log("[props]   [%llu] %p %s%s", (unsigned long long)i, hookups[i], desc_name(desc),
                    desc_is(desc, DESC_FLARE_BLINK)
                        ? (field<uint8_t>(hookups[i], FLARE_DISABLED) ? " (flare_blink, disabled)" : " (flare_blink, on)")
                        : "");
        if (desc_is(desc, DESC_LIGHT_SOURCE)) {
            __try {
                log_light(hookups[i]);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                g_host->log("[props]     light dump faulted");
            }
        }
    }
}

// ---- server messages (called from net::poll on the game thread) ----
// Take the server's attachment for a prop. True = it's attached now (its pos/q are only a fallback: not applied).
bool apply_attach(prop_t &prop, const net::prop_msg &msg) {
    placement_t off = {};
    off.x = msg.attach_off[0];
    off.y = msg.attach_off[1];
    off.z = msg.attach_off[2];
    off.qw = msg.attach_q[0];
    off.qx = msg.attach_q[1];
    off.qy = msg.attach_q[2];
    off.qz = msg.attach_q[3];
    if (!msg.attach_part) {
        if (!prop.attach_part) return false;
        prop.attach_part = PART_NONE;
        prop.attach_player = 0;
        prop.hidden = 0;
        g_host->log("[props] server prop %u detached", msg.id);
        sync_collision(prop);
        return false;  // placed at msg.pos by the caller
    }
    if (prop.attach_part == msg.attach_part && prop.attach_player == msg.attach_player && !memcmp(&prop.attach_off, &off, sizeof off))
        return true;
    bool was_attached = prop.attach_part != 0;
    remove_collision(prop);
    prop.attach_off = off;
    prop.attach_player = msg.attach_player;
    prop.attach_part = msg.attach_part;
    g_host->log("[props] server prop %u %s player %u's %s: right %.2f up %.2f ahead %.2f%s", msg.id,
                was_attached ? "moved on" : "attached to", msg.attach_player, PART_NAMES[msg.attach_part], (double)off.x,
                (double)off.y, (double)-off.z, attached_to_us(prop) ? " (ours)" : "");
    return true;
}

void on_set(const net::prop_msg &msg) {
    if (!g_state || !g_host) return;
    placement_t place_at = from_world(msg.pos, msg.q);
    prop_t *prop = find_by_server_id(msg.id);
    if (prop && (strcmp(prop->path, msg.path) || prop->look != msg.look || prop->variant != msg.variant)) {  // other model: rebuild
        despawn(*prop);
        prop = nullptr;
    }
    if (prop && prop->light != msg.light) {
        prop->light = msg.light;
        prop->lit = -1;
        g_host->log("[props] server prop %u light %s", msg.id, LIGHT_NAMES[msg.light <= otp::PL_NOT_BEACONS ? msg.light : 0]);
    }
    if (prop && prop->solid != (msg.solid != 0)) {
        prop->solid = msg.solid != 0;
        sync_collision(*prop);
        g_host->log("[props] server prop %u %s", msg.id, prop->solid ? "solid" : "not solid");
    }
    if (prop) {
        if (apply_attach(*prop, msg)) return;
        if (memcmp(&prop->place, &place_at, sizeof place_at)) {
            prop->place = place_at;
            place(*prop);
            g_host->log("[props] server prop %u moved to (%.1f, %.1f, %.1f)", msg.id, msg.pos[0], msg.pos[1], msg.pos[2]);
        }
        return;
    }
    prop = make_prop(msg.path, msg.look, msg.variant, place_at, msg.id, msg.owner);
    if (prop) {
        prop->light = msg.light <= otp::PL_NOT_BEACONS ? msg.light : 0;
        prop->lit = -1;
        prop->solid = msg.solid != 0;
        if (!msg.attach_part) sync_collision(*prop);
    }
    if (prop && msg.attach_part) {
        apply_attach(*prop, msg);
        return;
    }
    if (prop && msg.owner == net::my_id() && g_last == 0) {  // the echo of our own create request
        g_last = msg.id;
        double pos[3] = {msg.pos[0], msg.pos[1], msg.pos[2]};
        float q[4] = {msg.q[0], msg.q[1], msg.q[2], msg.q[3]};
        if (g_autosnap && level_pose(prop->model, pos, q, "spawn")) apply_place(*prop, pos, q, "level");  // needs the model's box
    }
    if (prop)
        g_host->log("[props] server prop %u (by player %u): %s at (%.1f, %.1f, %.1f), local #%u", msg.id, msg.owner, msg.path,
                    msg.pos[0], msg.pos[1], msg.pos[2], prop->id);
}
void on_remove(uint32_t id) {
    if (!g_state || !g_host) return;
    for (auto &prop : g_state->props)
        if (prop.state == 1 && prop.server_id && (id == 0 || prop.server_id == id)) {
            despawn(prop);
            g_host->log("[props] server prop %u removed", prop.server_id);
        }
}
void on_list(const uint32_t *ids, int count) {
    if (!g_state || !g_host) return;
    for (auto &prop : g_state->props) {
        if (prop.state != 1 || !prop.server_id) continue;
        bool keep = false;
        for (int i = 0; i < count && !keep; i++) keep = ids[i] == prop.server_id;
        if (!keep) {
            despawn(prop);
            g_host->log("[props] server prop %u is gone from the server list; removed", prop.server_id);
        }
    }
}
const net::prop_handlers HANDLERS = {on_set, on_remove, on_list};

}  // namespace

bool props_ground(const double from[3], double len, double *hit_y, float normal[3]) {
    ray_result hit;
    if (!ray_down(from, len, &hit)) return false;
    *hit_y = hit.pos.y;
    if (normal) memcpy(normal, hit.normal, sizeof hit.normal);
    return true;
}

// ---- local-only props for client plugins (core/plugins/api_world.cpp: the prop editor's preview) ----
// Never sent to the server, also while joined; no collider, so rays (and the player's truck) pass through them.
unsigned props_local_create(const char *what, const char *look, const char *variant, const double pos[3], const float q[4],
                            const char **err, std::string *resolved) {
    std::string path;
    uint64_t look_token, variant_token;
    *err = nullptr;
    if (!g_state || !game_ctrl()) *err = "no world loaded";
    else if (!resolve_model(what, &path)) *err = "no such model, or several match (see the log)";
    else if (!path_ok(path.c_str())) *err = "not a .pmd in the game's files";
    else if (!otp::token_exact(look, &look_token) || !otp::token_exact(variant, &variant_token)) *err = "look/variant: a token";
    if (*err) return 0;
    prop_t *prop = make_prop(path.c_str(), look_token, variant_token, from_world(pos, q), 0, 0);
    if (!prop) {
        *err = "could not load it (see the log)";
        return 0;
    }
    remove_collision(*prop);
    if (resolved) *resolved = path;
    return prop->id;
}
static prop_t *local_prop(unsigned id) {
    if (!g_state || !id) return nullptr;
    for (auto &prop : g_state->props)
        if (prop.state == 1 && !prop.server_id && prop.id == id) return &prop;
    return nullptr;
}
bool props_local_move(unsigned id, const double pos[3], const float q[4]) {
    prop_t *prop = local_prop(id);
    if (!prop) return false;
    placement_t at = from_world(pos, q);
    if (memcmp(&at, &prop->place, sizeof at)) {
        prop->place = at;
        place(*prop);
    }
    return true;
}
void props_local_remove(unsigned id) {
    if (prop_t *prop = local_prop(id)) despawn(*prop);
}
bool props_local_level(unsigned id, double pos[3], float q[4]) {
    prop_t *prop = local_prop(id);
    return prop && level_pose(prop->model, pos, q, nullptr);
}
bool props_ray(const double from[3], const float dir[3], double len, double hit[3], float normal[3], double *dist) {
    ray_result result;
    if (!ray_cast(from, dir, len, &result)) return false;
    hit[0] = result.pos.sx * 512.0 + result.pos.x;
    hit[1] = result.pos.y;
    hit[2] = result.pos.sz * 512.0 + result.pos.z;
    if (normal) memcpy(normal, result.normal, sizeof result.normal);
    if (dist) *dist = result.fraction * len;
    return true;
}

void props_init(const ot_host *host) {
    g_host = host;
    char name[64];
    // versioned name: a mapping from an older (smaller) layout stays open in this process and can't be mapped at the new size
    snprintf(name, sizeof name, "Localopentruck_props_state_v%u_%lu", PROPS_VERSION, GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(saved_props), name);
    g_state = mapping ? (saved_props *)MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(saved_props)) : nullptr;
    if (!g_state) {
        g_state = &g_local_state;
        g_host->log("[props] shared memory failed; props won't survive a reload");
    }
    if (g_state->magic != PROPS_MAGIC || g_state->version != PROPS_VERSION) {
        // (a mapping from an older layout can't be read safely: its props are leaked, not released)
        memset(g_state, 0, sizeof *g_state);
        g_state->magic = PROPS_MAGIC;
        g_state->version = PROPS_VERSION;
        g_state->draw_on = 1;
    }
    g_draw_fault = false;
    net::set_prop_handlers(&HANDLERS);
    int count = live_count();
    if (count) g_host->log("[props] %d prop(s) kept from before the reload", count);
}

void props_shutdown() {
    net::set_prop_handlers(nullptr);
    if (g_state) g_state->ctrl = game_ctrl();
    g_host = nullptr;
}

// Props left in the world made ATS hang on quit: it counts them as "unremoved actors" and never finishes (2026-12-29, 6 of 6
// sessions with server props). No frames are drawn any more here, so nothing waits for the render pass. After a load the
// server sends its props again, when the client rejoins.
void props_world_teardown() {
    if (!g_state) return;
    int count = 0, actors = 0, stuck = 0;
    for (auto &prop : g_state->props) {
        if (!prop.state) continue;
        prop.state = 2;
        count++;
        actors += prop.actor != nullptr;
        stuck += prop.actor && !phys_server();
        remove_collision(prop);
        __try {
            if (is_model(prop.model)) release(prop.model);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (g_host) g_host->log("[props] #%u: releasing the model faulted", prop.id);
        }
        memset(&prop, 0, sizeof prop);
    }
    if (count && g_host)
        g_host->log("[props] world teardown: removed %d prop(s), %d with collision%s", count, actors,
                    stuck ? " (no physics server any more: colliders left behind)" : "");
}

bool props_frame() {
    if (!g_state) return false;
    void *ctrl = game_ctrl();
    if (g_state->ctrl && ctrl != g_state->ctrl) {  // profile unloaded / reloaded: the models went with the old world
        int count = 0;
        for (auto &prop : g_state->props) count += prop.state != 0;
        memset(g_state->props, 0, sizeof g_state->props);
        if (count && g_host) g_host->log("[props] world changed; forgot %d prop(s)", count);
    }
    g_state->ctrl = ctrl;
    if (!net::active())  // left the server (or never joined): its props go; local ones stay
        for (auto &prop : g_state->props)
            if (prop.state == 1 && prop.server_id) {
                despawn(prop);
                if (g_host) g_host->log("[props] server prop %u removed (not connected)", prop.server_id);
            }
    static bool fault_logged;
    if (g_draw_fault && !fault_logged && g_host) {
        fault_logged = true;
        g_host->log("[props] draw faulted; prop drawing disabled (model draw on to retry)");
    }
    if (!g_draw_fault) fault_logged = false;
    static int release_wait;
    bool pending = false;
    for (auto &prop : g_state->props) pending |= prop.state == 2;
    if (!pending) {
        release_wait = 0;
    } else if (++release_wait >= 3) {  // a couple of frames after the last draw that could still see them
        release_wait = 0;
        for (auto &prop : g_state->props) {
            if (prop.state != 2) continue;
            remove_collision(prop);
            if (is_model(prop.model)) release(prop.model);
            if (g_host) g_host->log("[props] #%u released", prop.id);
            memset(&prop, 0, sizeof prop);
        }
    }
    for (auto &prop : g_state->props)
        if (prop.state == 1 && !prop.hookups && is_model(prop.model) && (field<uint32_t>(prop.model, MODEL_FLAGS) & MODEL_LOADED))
            make_hookups(prop);
    // Hookup tick: model vt+0x88 (0x1415e23c0) calls every hookup's vt+0x88. For flare_blink (0x1406ef240) that advances the
    // blink timer (+0x244, by the game's frame time) and flips the lit phase (+0x241). The game ticks its own world models;
    // without this our flares were lit but never blinked (in-game 2026-10-12). Once per game frame.
    for (auto &prop : g_state->props)
        if (prop.state == 1 && prop.hookups == 1 && field<uint64_t>(prop.model, MODEL_HOOKUPS + 8)) {
            __try {
                vcall<void>(prop.model, V_MODEL_TICK_HOOKUPS);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                prop.hookups = 2;  // stop ticking this one
                if (g_host) g_host->log("[props] #%u hookup tick faulted; stopped", prop.id);
            }
        }
    for (auto &prop : g_state->props)
        if (prop.state == 1 && prop.hookups == 1) {  // also in default mode: real lamps are switched on (apply_light)
            __try {
                apply_light(prop);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                prop.hookups = 2;
                if (g_host) g_host->log("[props] #%u light faulted; hookups stopped", prop.id);
            }
        }
    return props_any();
}

bool props_any() { return g_state && g_state->draw_on && live_count() > 0; }

void props_cmd(const char *args) {
    if (!g_state) return;
    while (*args == ' ') args++;
    if (!strncmp(args, "spawn ", 6)) {
        spawn(args + 6);
    } else if (!strcmp(args, "list") || !*args) {
        g_host->log("[props] %d live, drawing %s, %u draw calls%s%s", live_count(), g_state->draw_on ? "on" : "off", g_draws,
                    g_draw_fault ? ", DRAW FAULTED" : "", joined() ? "; joined: spawns go to the server" : "");
        for (auto &prop : g_state->props)
            if (prop.state == 1) {
                char who[32] = "local";
                if (prop.server_id) snprintf(who, sizeof who, "server %u by player %u", prop.server_id, prop.owner);
                g_host->log("[props]  #%u (%s) %s at (%.1f, %.1f, %.1f) model %p flags %08x", prop.id, who, prop.path,
                            world_x(prop.place), (double)prop.place.y, world_z(prop.place), prop.model,
                            is_model(prop.model) ? field<uint32_t>(prop.model, MODEL_FLAGS) : 0);
                if (prop.attach_part)
                    g_host->log("[props]     attached to %s %s: right %.2f up %.2f ahead %.2f%s",
                                attached_to_us(prop) ? "our" : "a remote", PART_NAMES[prop.attach_part], prop.attach_off.x,
                                prop.attach_off.y, -prop.attach_off.z, prop.hidden ? " (part missing: hidden)" : "");
                if (prop.attach_part && !attached_to_us(prop)) g_host->log("[props]     (player %u)", prop.attach_player);
                if (prop.light)
                    g_host->log("[props]     light %s (now %s)", LIGHT_NAMES[prop.light], prop.lit < 0 ? "?" : prop.lit ? "on" : "off");
            }
    } else if (!strcmp(args, "despawn all")) {
        if (joined()) net::send_prop_remove(0);
        for (auto &prop : g_state->props)
            if (prop.state == 1 && (!prop.server_id || !joined())) despawn(prop);
        g_host->log("[props] despawn all%s", joined() ? " (server props: request sent)" : "");
    } else if (!strncmp(args, "despawn ", 8)) {
        if (prop_t *prop = find_arg(args + 8)) cmd_despawn(*prop);
    } else if (!strncmp(args, "nudge ", 6)) {
        nudge(args + 6);
    } else if (!strncmp(args, "search ", 7)) {
        cmd_search(args + 7);
    } else if (!strncmp(args, "move ", 5)) {
        move_relative(args + 5);
    } else if (!strncmp(args, "rot ", 4)) {
        rotate(args + 4);
    } else if (!strncmp(args, "here ", 5)) {
        here(args + 5);
    } else if (!strcmp(args, "scenes")) {
        cmd_scenes();
    } else if (!strncmp(args, "ray", 3) && (args[3] == 0 || args[3] == ' ')) {
        cmd_ray(args + 3);
    } else if (!strncmp(args, "snap ", 5)) {
        snap(args + 5);
    } else if (!strncmp(args, "level ", 6)) {
        snap(args + 6);
    } else if (!strncmp(args, "bounds ", 7)) {
        bounds(args + 7);
    } else if (!strncmp(args, "attach ", 7)) {
        attach(args + 7);
    } else if (!strncmp(args, "detach ", 7)) {
        detach(args + 7);
    } else if (!strncmp(args, "light ", 6)) {
        cmd_light(args + 6);
    } else if (!strncmp(args, "hookups ", 8)) {
        cmd_hookups(args + 8);
    } else if (!strncmp(args, "exists ", 7)) {
        g_host->log("[props] exists %s: %s (prop path %s)", args + 7, file_exists(args + 7) ? "yes" : "no",
                    path_ok(args + 7) ? "ok" : "refused");
    } else if (!strcmp(args, "collide on") || !strcmp(args, "collide off")) {
        g_collision = args[9] == 'n';
        for (auto &prop : g_state->props)
            if (prop.state == 1) sync_collision(prop);
        g_host->log("[props] collision %s (solid server props always collide)", g_collision ? "on" : "off");
    } else if (!strcmp(args, "autosnap on") || !strcmp(args, "autosnap off")) {
        g_autosnap = args[10] == 'n';
        g_host->log("[props] autosnap %s", g_autosnap ? "on" : "off");
    } else if (!strncmp(args, "raymask ", 8)) {
        g_ray_filter = (uint32_t)strtoul(args + 8, nullptr, 16);
        g_host->log("[props] ray filter %08x", g_ray_filter);
    } else if (!strncmp(args, "save ", 5) || !strncmp(args, "load ", 5) || !strcmp(args, "layouts") || !strncmp(args, "delete ", 7)) {
        // named layouts live on the server (docs/07 "Layouts"); the reply arrives as a "[server] ..." log line
        uint8_t op = !strncmp(args, "save ", 5)     ? otp::LO_SAVE
                     : !strncmp(args, "load ", 5)   ? otp::LO_LOAD
                     : !strncmp(args, "delete ", 7) ? otp::LO_DELETE
                                                    : otp::LO_LIST;
        const char *name = op == otp::LO_LIST ? "" : strchr(args, ' ') + 1;
        if (!net::send_layout(op, name)) g_host->log("[props] layouts live on the server: connect first (net connect ...)");
    } else if (!strcmp(args, "draw on")) {
        g_state->draw_on = 1;
        g_draw_fault = false;
        g_host->log("[props] drawing on");
    } else if (!strcmp(args, "draw off")) {
        g_state->draw_on = 0;
        g_host->log("[props] drawing off");
    } else {
        g_host->log("[props] unknown: model %s (search|spawn|here|move|rot|snap|autosnap|nudge|attach|detach|list|despawn|draw|save|"
                    "load|layouts|delete|ray)",
                    args);
    }
}

void props_draw(void *ctx) {
    if (!g_state || !g_state->draw_on || g_draw_fault || !ctx) return;
    __try {
        uint8_t *ctrl = (uint8_t *)game_ctrl();
        if (!ctrl) return;
        uint8_t *camera = field<uint8_t *>(ctrl, CTRL_CAMERA);
        uint32_t saved = camera ? field<uint32_t>(camera, CAM_EXTERIOR) : 0;
        if (camera) field<uint32_t>(camera, CAM_EXTERIOR) = 1;  // around the draw
        for (auto &prop : g_state->props) {
            if (prop.state != 1 || !prop.model || !(field<uint32_t>(prop.model, MODEL_FLAGS) & MODEL_LOADED)) continue;
            if (prop.attach_part && !follow(prop)) continue;  // after the game drew the truck: its parts' poses are this frame's
            vcall<void>(prop.model, V_MODEL_DRAW, ctx);
            g_draws++;
        }
        if (camera) field<uint32_t>(camera, CAM_EXTERIOR) = saved;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_draw_fault = true;  // logged by props_frame; no I/O in the render path
    }
}

// Core state that survives a hot reload: the spawned vehicle, its trailer and the network slot, saved in named shared memory
// by ot_core_shutdown and read back by the next core (ot_core_init, then the first frame for the network). Game thread.
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "core_internal.h"
#include "net/srv.h"

using namespace game;

// ---- state that survives a core hot reload (named shared memory, handle deliberately never closed) ----
// Each block keeps its layout across core versions (an older or newer core reads the same bytes); only append fields.
constexpr uint32_t SAVED_VEHICLE_MAGIC = 0x4f54434f, SAVED_TRAILER_MAGIC = 0x4f54524c, SAVED_NET_MAGIC = 0x4f544e54;
struct saved_vehicle_state {
    uint32_t magic, version;
    void *ctrl, *vehicle, *def;
    int spawn_state, move, clone_flags, hook_on;  // clone_flags: bit 0 = spawnmode clone, bit 1 = def is our own clone
    placement_t place;
    double circle_x, circle_y, circle_z, circle_radius, circle_speed, circle_angle, follow_distance;
    float steer_sign;
};
static saved_vehicle_state *g_saved_vehicle;

// Trailer state, in its own mapping so saved_vehicle_state (and cores built before trailers) keep their layout.
struct saved_trailer_state {
    uint32_t magic, version;
    void *ctrl, *vehicle, *trailer, *def;  // vehicle: the truck it belongs to
    int state, mode;
    vec3 fifth_wheel, kingpin, rigid_offset;
    double drag_length, rig_articulation, drag_x, drag_z, prev_hitch_x, prev_hitch_z;
    int have_drag_point;
    float rigid_q[4];
};
static saved_trailer_state *g_saved_trailer;

// Network state (docs/04), own mapping again: reconnect after a reload with the same nonce so the server keeps our player id.
struct saved_net_state {
    uint32_t magic, version;
    void *ctrl, *vehicle;  // the vehicle the slot belongs to
    int connected, hidden, trailers;
    uint16_t player, trailer_tried;
    net::persist session;
};
static saved_net_state *g_saved_net;

void persist_open() {
    char name[64];
    snprintf(name, sizeof name, "Localopentruck_core_state_%lu" /* session-local object name; no namespace prefix */,
             GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(saved_vehicle_state), name);
    if (mapping)
        g_saved_vehicle = (saved_vehicle_state *)MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(saved_vehicle_state));
    snprintf(name, sizeof name, "Localopentruck_trailer_state_%lu", GetCurrentProcessId());
    mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(saved_trailer_state), name);
    if (mapping)
        g_saved_trailer = (saved_trailer_state *)MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(saved_trailer_state));
    snprintf(name, sizeof name, "Localopentruck_net_state_%lu", GetCurrentProcessId());
    mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(saved_net_state), name);
    if (mapping) g_saved_net = (saved_net_state *)MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(saved_net_state));
}

void persist_save() {
    if (!g_saved_vehicle) return;
    saved_vehicle_state &saved = *g_saved_vehicle;
    saved.magic = SAVED_VEHICLE_MAGIC;
    saved.version = 1;
    saved.ctrl = game_ctrl();
    saved.vehicle = g_vehicle;
    saved.def = g_vehicle_def;
    saved.spawn_state = g_spawn_state == SP_LIVE ? SP_LIVE : SP_NONE;  // a half-loaded vehicle is dropped
    saved.move = g_move;
    saved.clone_flags = (g_spawn_clone ? 1 : 0) | (g_vehicle_def_owned ? 2 : 0);
    saved.hook_on = g_draw_on;
    saved.place = g_vehicle_place;
    saved.circle_x = g_circle_x;
    saved.circle_y = g_circle_y;
    saved.circle_z = g_circle_z;
    saved.circle_radius = g_circle_radius;
    saved.circle_speed = g_circle_speed;
    saved.circle_angle = g_circle_angle;
    saved.follow_distance = g_follow_distance;
    saved.steer_sign = g_steer_sign;
    if (!g_saved_trailer) return;
    saved_trailer_state &trailer = *g_saved_trailer;
    trailer.magic = SAVED_TRAILER_MAGIC;
    trailer.version = 1;
    trailer.ctrl = game_ctrl();
    trailer.vehicle = g_vehicle;
    trailer.trailer = g_trailer;
    trailer.def = g_trailer_def;
    // a half-loaded trailer is dropped (leaked)
    trailer.state = (g_trailer_state == SP_LIVE && g_spawn_state == SP_LIVE) ? SP_LIVE : SP_NONE;
    trailer.mode = g_trailer_mode;
    trailer.fifth_wheel = g_fifth_wheel;
    trailer.kingpin = g_kingpin;
    trailer.rigid_offset = g_rigid_offset;
    trailer.drag_length = g_drag_length;
    trailer.rig_articulation = g_rig_articulation;
    trailer.drag_x = g_drag_x;
    trailer.drag_z = g_drag_z;
    trailer.prev_hitch_x = g_prev_hitch_x;
    trailer.prev_hitch_z = g_prev_hitch_z;
    trailer.have_drag_point = g_have_drag_point;
    memcpy(trailer.rigid_q, g_rigid_q, sizeof trailer.rigid_q);
}

void persist_save_net() {
    if (!g_saved_net) return;
    saved_net_state &saved = *g_saved_net;
    memset(&saved, 0, sizeof saved);
    saved.magic = SAVED_NET_MAGIC;
    saved.version = 1;
    saved.ctrl = game_ctrl();
    saved.vehicle = g_spawn_state == SP_LIVE ? g_vehicle : nullptr;
    saved.connected = net::get_persist(&saved.session);
    saved.hidden = g_net_hidden && g_spawn_state == SP_LIVE;
    saved.trailers = g_net_trailers;
    saved.player = g_spawn_state == SP_LIVE ? g_net_player : 0;
    saved.trailer_tried = g_net_trailer_tried;
}

// After persist_restore (the vehicle is back by then).
void persist_restore_net(double now) {
    if (!g_saved_net || g_saved_net->magic != SAVED_NET_MAGIC || g_saved_net->version != 1) return;
    saved_net_state &saved = *g_saved_net;
    saved.magic = 0;
    g_net_trailers = saved.trailers != 0;
    bool same_vehicle = g_spawn_state == SP_LIVE && saved.vehicle == g_vehicle && saved.ctrl == game_ctrl();
    if (same_vehicle) {
        g_net_player = saved.player;
        g_net_hidden = saved.hidden != 0;
        g_net_trailer_tried = g_trailer_state == SP_LIVE ? saved.trailer_tried : 0;  // a trailer dropped by the reload is retried
        g_net_acc_adopt = true;  // the set it was built from isn't persisted: adopt the first one that arrives instead of respawning
    } else if (g_move == MV_NET) {
        g_move = MV_HOLD;
    }
    if (saved.connected) {
        g_host->log("[core] net: reconnecting to %s as '%s' after reload (slot -> player %u)",
                    srv::address(saved.session.host, saved.session.port).c_str(), saved.session.name, g_net_player);
        net::connect(saved.session.host, saved.session.port, saved.session.name, saved.session.nonce, now);
        // ours to end when the player leaves the game
        g_auto_session = g_config.autoconnect && !_stricmp(saved.session.host, g_config.host);
    }
}

void persist_restore() {
    if (!g_saved_vehicle || g_saved_vehicle->magic != SAVED_VEHICLE_MAGIC || g_saved_vehicle->version != 1) return;
    saved_vehicle_state &saved = *g_saved_vehicle;
    g_spawn_clone = (saved.clone_flags & 1) != 0;
    g_steer_sign = saved.steer_sign ? saved.steer_sign : 1.0f;
    g_circle_radius = saved.circle_radius;
    g_circle_speed = saved.circle_speed;
    g_follow_distance = saved.follow_distance;
    if (saved.spawn_state == SP_LIVE && saved.vehicle && saved.ctrl == game_ctrl()) {
        g_vehicle = saved.vehicle;
        g_vehicle_def = saved.def;
        g_spawn_state = SP_LIVE;
        g_vehicle_place = saved.place;
        g_vehicle_def_owned = (saved.clone_flags & 2) != 0;  // older cores never set bit 1: treated as shared (despawn refused, safe)
        g_circle_x = saved.circle_x;
        g_circle_y = saved.circle_y;
        g_circle_z = saved.circle_z;
        g_circle_angle = saved.circle_angle;
        g_move = (move_mode)saved.move;
        if (g_move == MV_FOLLOW) {  // restart the trail from the truck's current spot
            trail_point point = {world_x(g_vehicle_place), (double)g_vehicle_place.y, world_z(g_vehicle_place),
                                 g_vehicle_place.qw, g_vehicle_place.qx, g_vehicle_place.qy, g_vehicle_place.qz};
            g_trail_head = 1;
            g_trail_count = 1;
            g_trail[0] = point;
        }
        g_host->log("[core] restored spawned vehicle %p def %p (%s, move mode %d)", g_vehicle, g_vehicle_def,
                    g_vehicle_def_owned ? "clone" : "shared", (int)g_move);
    }
    if (g_saved_trailer && g_saved_trailer->magic == SAVED_TRAILER_MAGIC && g_saved_trailer->version == 1) {
        saved_trailer_state &trailer = *g_saved_trailer;
        if (trailer.state == SP_LIVE && trailer.trailer && trailer.def && g_spawn_state == SP_LIVE && trailer.vehicle == g_vehicle &&
            trailer.ctrl == game_ctrl()) {
            g_trailer = trailer.trailer;
            g_trailer_def = trailer.def;
            g_trailer_mode = trailer.mode;
            g_fifth_wheel = trailer.fifth_wheel;
            g_kingpin = trailer.kingpin;
            g_rigid_offset = trailer.rigid_offset;
            g_drag_length = trailer.drag_length;
            g_rig_articulation = trailer.rig_articulation;
            memcpy(g_rigid_q, trailer.rigid_q, sizeof g_rigid_q);
            g_drag_x = trailer.drag_x;
            g_drag_z = trailer.drag_z;
            g_prev_hitch_x = trailer.prev_hitch_x;
            g_prev_hitch_z = trailer.prev_hitch_z;
            g_have_drag_point = trailer.have_drag_point != 0;
            g_trailer_have_prev = false;
            g_trailer_state = SP_LIVE;
            g_host->log("[core] restored trailer %p def %p (%s mode)", g_trailer, g_trailer_def,
                        g_trailer_mode == TRAILER_ARTICULATED ? "articulated" : "rigid");
        }
        trailer.magic = 0;
    }
    if (saved.hook_on) hook_on();
    saved.magic = 0;
}

// The trailer behind the spawned truck (docs/03 "Trailers"): a clone of the player's trailer (or a remote's, built from its
// list) placed every frame by a hitch model measured on the player's rig, or from the remote's own pose. Game thread.
#include <windows.h>
#include <string.h>
#include <math.h>

#include "../core_internal.h"

using namespace game;

// ---- trailer behind the spawned truck (docs/03 "Trailers") ----
// Spawn + finalize with a game clone of the player's `trailer` definition. No physical coupling
// (each trailer is teleported to its own pose). We have no network pose, so the
// pose comes from a hitch model measured once on the player's coupled rig: the truck's fifth-wheel point (truck frame) and the
// trailer's kingpin (trailer frame, physics data +0x740), plus a tractrix follow for the articulation angle.
spawn_state g_trailer_state = SP_NONE;
void *g_trailer, *g_trailer_def;
static placement_t g_trailer_place, g_trailer_prev_place;
bool g_trailer_have_prev;
static double g_trailer_load_deadline;
int g_trailer_mode = TRAILER_ARTICULATED;
vec3 g_fifth_wheel, g_kingpin;  // fifth wheel in truck model coords; kingpin in trailer model coords
double g_drag_length = 6;       // kingpin -> point on the trailer centreline that follows the hitch (axle stand-in)
double g_rig_articulation;      // articulation angle measured on the player's rig (rad, trailer yaw - truck yaw)
double g_drag_x, g_drag_z;      // world XZ of the drag point
bool g_have_drag_point;
double g_prev_hitch_x, g_prev_hitch_z;
vec3 g_rigid_offset;            // TRAILER_RIGID: trailer origin in truck frame
float g_rigid_q[4];             // TRAILER_RIGID: trailer rotation relative to the truck (w,x,y,z)
// Chained parts (TRL_NEXT, e.g. a lowboy's second section): each one's pose relative to the part before it, measured on the
// player's rig. The master's set_placement does not pose them as on the player's rig (tested 2026-10-11: second part flipped),
// so each is set explicitly after the master.
int g_slave_count;
static vec3 g_slave_offset[3];
static float g_slave_q[3][4];
static int g_trailer_info_countdown = -1;
volatile bool g_trailer_draw_fault, g_trailer_shadow_fault;
unsigned g_trailer_draw_calls, g_trailer_shadow_calls;

void apply_collision(const char *why) {
    bool ok = true;
    if (g_spawn_state == SP_LIVE && g_vehicle) ok &= set_collision(g_vehicle, g_collision);
    if (g_trailer_state == SP_LIVE && g_trailer) ok &= set_collision(g_trailer, g_collision);
    g_host->log("[core] collision %s for our vehicles (%s)%s", g_collision ? "ON" : "OFF (ghost)", why, ok ? "" : " -- FAULTED");
}

static vec3 world_pos(const placement_t &p) { return {world_x(p), (double)p.y, world_z(p)}; }
static double wrap_pi(double angle) {
    while (angle > 3.14159265358979) angle -= 6.28318530717959;
    while (angle < -3.14159265358979) angle += 6.28318530717959;
    return angle;
}

// Measure the hitch on the player's rig (truck coupled to trailer). Returns false when it can't be used at all.
static bool measure_hitch(void *truck, void *trailer) {
    placement_t truck_place, trailer_place;
    memset(&truck_place, 0, sizeof truck_place);
    memset(&trailer_place, 0, sizeof trailer_place);
    if (!vcall<bool>(truck, V_GET_PLACEMENT, &truck_place) || !vcall<bool>(trailer, V_GET_PLACEMENT, &trailer_place)) {
        g_host->log("[core] trailer: get_placement failed on the player's rig");
        return false;
    }
    void *master = field<void *>(trailer, TRL_MASTER), *joint = field<void *>(trailer, TRL_JOINT);
    g_host->log("[core] trailer: player's trailer %p master=%p (truck %p) joint=%p", trailer, master, truck, joint);
    if (master != truck || !joint) {
        g_host->log("[core] trailer: the player's trailer is not coupled; couple it first");
        return false;
    }
    float truck_q[4], trailer_q[4], truck_q_inv[4];
    quat_of(truck_place, truck_q);
    quat_of(trailer_place, trailer_q);
    quat_conj(truck_q, truck_q_inv);
    vec3 truck_pos = world_pos(truck_place), trailer_pos = world_pos(trailer_place);
    // rigid fallback: the trailer's pose in the truck frame, as it is right now
    g_rigid_offset = quat_rotate(truck_q_inv, {trailer_pos.x - truck_pos.x, trailer_pos.y - truck_pos.y, trailer_pos.z - truck_pos.z});
    quat_mul_normalized(truck_q_inv, trailer_q, g_rigid_q);
    g_rig_articulation = wrap_pi(quat_yaw(trailer_q) - quat_yaw(truck_q));
    g_host->log("[core] trailer: rig offset in truck frame (%.3f, %.3f, %.3f), articulation %.1f deg", g_rigid_offset.x,
                g_rigid_offset.y, g_rigid_offset.z, g_rig_articulation * 57.2958);
    g_trailer_mode = TRAILER_RIGID;
    g_slave_count = 0;
    placement_t parent_place = trailer_place;
    for (void *part = field<void *>(trailer, TRL_NEXT); part && g_slave_count < 3; part = field<void *>(part, TRL_NEXT)) {
        if (!is_trailer_actor(part)) {
            g_host->log("[core] trailer: chained part %p is not a game_trailer_actor; stop", part);
            break;
        }
        placement_t part_place;
        memset(&part_place, 0, sizeof part_place);
        if (!vcall<bool>(part, V_GET_PLACEMENT, &part_place)) {
            g_host->log("[core] trailer: get_placement failed on chained part %p", part);
            break;
        }
        float parent_q[4], parent_q_inv[4], part_q[4];
        quat_of(parent_place, parent_q);
        quat_conj(parent_q, parent_q_inv);
        quat_of(part_place, part_q);
        vec3 parent_pos = world_pos(parent_place), part_pos = world_pos(part_place);
        g_slave_offset[g_slave_count] =
            quat_rotate(parent_q_inv, {part_pos.x - parent_pos.x, part_pos.y - parent_pos.y, part_pos.z - parent_pos.z});
        quat_mul_normalized(parent_q_inv, part_q, g_slave_q[g_slave_count]);
        g_host->log("[core] trailer: chained part %d %p: offset in parent frame (%.3f, %.3f, %.3f), yaw %.1f deg", g_slave_count + 1,
                    part, g_slave_offset[g_slave_count].x, g_slave_offset[g_slave_count].y, g_slave_offset[g_slave_count].z,
                    wrap_pi(quat_yaw(part_q) - quat_yaw(parent_q)) * 57.2958);
        g_slave_count++;
        parent_place = part_place;
    }
    void *phys_data = field<void *>(trailer, TRL_PHYS_DATA);
    if (!phys_data || IsBadReadPtr((uint8_t *)phys_data + PHYS_KINGPIN, 12)) {
        g_host->log("[core] trailer: no physics data; rigid mode");
        return true;
    }
    float *kingpin = (float *)((uint8_t *)phys_data + PHYS_KINGPIN);
    g_kingpin = {kingpin[0], kingpin[1], kingpin[2]};
    bool ok = isfinite(kingpin[0]) && isfinite(kingpin[1]) && isfinite(kingpin[2]) && fabs(kingpin[0]) < 2 &&
              fabs(kingpin[1]) < 5 && fabs(kingpin[2]) < 20;
    vec3 kingpin_offset = quat_rotate(trailer_q, g_kingpin);
    vec3 hitch_world = {trailer_pos.x + kingpin_offset.x, trailer_pos.y + kingpin_offset.y, trailer_pos.z + kingpin_offset.z};
    g_fifth_wheel = quat_rotate(truck_q_inv, {hitch_world.x - truck_pos.x, hitch_world.y - truck_pos.y, hitch_world.z - truck_pos.z});
    g_host->log("[core] trailer: kingpin (trailer frame) (%.3f, %.3f, %.3f) -> fifth wheel (truck frame) (%.3f, %.3f, %.3f)",
                g_kingpin.x, g_kingpin.y, g_kingpin.z, g_fifth_wheel.x, g_fifth_wheel.y, g_fifth_wheel.z);
    // a fifth wheel sits on the truck's centreline within a few metres of its origin; a trailer origin (wrong kingpin data) doesn't
    ok = ok && fabs(g_fifth_wheel.x) < 1.0 && fabs(g_fifth_wheel.y) < 4 && fabs(g_fifth_wheel.z) < 8;
    if (!ok) {
        g_host->log("[core] trailer: hitch values implausible; rigid mode (no articulation)");
        return true;
    }
    double kingpin_dist = hypot(g_kingpin.x, g_kingpin.z);
    g_drag_length = kingpin_dist >= 3 ? kingpin_dist : 6;  // origin far enough behind the kingpin: use it; else a fixed 6 m
    g_trailer_mode = TRAILER_ARTICULATED;
    g_host->log("[core] trailer: articulated mode, drag length %.2f m", g_drag_length);
    return true;
}

// Trailer pose for this frame from the spawned truck's placement g_vehicle_place.
static void place_trailer() {
    float truck_q[4], trailer_q[4];
    quat_of(g_vehicle_place, truck_q);
    vec3 truck_pos = world_pos(g_vehicle_place), origin;
    if (g_trailer_mode == TRAILER_RIGID) {
        vec3 offset = quat_rotate(truck_q, g_rigid_offset);
        origin = {truck_pos.x + offset.x, truck_pos.y + offset.y, truck_pos.z + offset.z};
        quat_mul_normalized(truck_q, g_rigid_q, trailer_q);
    } else {
        vec3 hitch_offset = quat_rotate(truck_q, g_fifth_wheel);
        vec3 hitch = {truck_pos.x + hitch_offset.x, truck_pos.y + hitch_offset.y, truck_pos.z + hitch_offset.z};
        double truck_yaw = quat_yaw(truck_q);
        // (re)seed the drag point behind the hitch on the first frame and after a jump (teleport, `move circle` start, ...)
        if (!g_have_drag_point || hypot(hitch.x - g_prev_hitch_x, hitch.z - g_prev_hitch_z) > 10) {
            double heading = truck_yaw + g_rig_articulation;  // trailer heading; forward = (-sin a, -cos a)
            g_drag_x = hitch.x + g_drag_length * sin(heading);
            g_drag_z = hitch.z + g_drag_length * cos(heading);
            g_have_drag_point = true;
        }
        g_prev_hitch_x = hitch.x;
        g_prev_hitch_z = hitch.z;
        // tractrix: the drag point is pulled straight towards the hitch, keeping its distance (single-axle trailer kinematics)
        double dx = hitch.x - g_drag_x, dz = hitch.z - g_drag_z, len = hypot(dx, dz);
        if (len > 1e-4) {
            g_drag_x = hitch.x - g_drag_length * dx / len;
            g_drag_z = hitch.z - g_drag_length * dz / len;
        }
        double articulation = wrap_pi(atan2(-dx, -dz) - truck_yaw);
        if (articulation > 1.4 || articulation < -1.4) {  // jackknife guard (~80 deg): clamp and pull the drag point back onto the line
            articulation = articulation > 0 ? 1.4 : -1.4;
            double heading = truck_yaw + articulation;
            g_drag_x = hitch.x + g_drag_length * sin(heading);
            g_drag_z = hitch.z + g_drag_length * cos(heading);
        }
        float articulation_q[4] = {(float)cos(articulation / 2), 0, (float)sin(articulation / 2), 0};  // yaw about the truck's up
        quat_mul_normalized(truck_q, articulation_q, trailer_q);
        vec3 kingpin_offset = quat_rotate(trailer_q, g_kingpin);
        origin = {hitch.x - kingpin_offset.x, hitch.y - kingpin_offset.y, hitch.z - kingpin_offset.z};
    }
    g_trailer_place = from_world(origin.x, origin.y, origin.z, trailer_q[0], trailer_q[1], trailer_q[2], trailer_q[3]);
}

// Pose our chained parts from g_trailer_place with the relative poses measured on the player's rig (after the master's
// set_placement).
static void place_slaves() {
    placement_t parent_place = g_trailer_place;
    void *part = field<void *>(g_trailer, TRL_NEXT);
    for (int i = 0; i < g_slave_count && part; i++, part = field<void *>(part, TRL_NEXT)) {
        float parent_q[4], part_q[4];
        quat_of(parent_place, parent_q);
        vec3 parent_pos = world_pos(parent_place), offset = quat_rotate(parent_q, g_slave_offset[i]);
        quat_mul_normalized(parent_q, g_slave_q[i], part_q);
        placement_t part_place = from_world(parent_pos.x + offset.x, parent_pos.y + offset.y, parent_pos.z + offset.z, part_q[0],
                                            part_q[1], part_q[2], part_q[3]);
        vcall<void>(part, V_SET_PLACEMENT, (const placement_t *)&part_place);
        parent_place = part_place;
    }
}

// Wheel rotation (angle[i] -= forward distance / radius of the first wheel, recursing into slaves).
static void spin_trailer_wheels() {
    if (!g_trailer_have_prev) {
        g_trailer_prev_place = g_trailer_place;
        g_trailer_have_prev = true;
        return;
    }
    float q[4];
    quat_of(g_trailer_place, q);
    vec3 forward = quat_rotate(q, {0, 0, -1});
    double distance = (world_x(g_trailer_place) - world_x(g_trailer_prev_place)) * forward.x +
                      (g_trailer_place.y - g_trailer_prev_place.y) * forward.y +
                      (world_z(g_trailer_place) - world_z(g_trailer_prev_place)) * forward.z;
    g_trailer_prev_place = g_trailer_place;
    if (fabs(distance) > 5) return;  // a jump, not motion
    int depth = 0;
    for (void *part = g_trailer; part && depth < 4; part = field<void *>(part, TRL_NEXT), depth++) {
        void *wheels = field<void *>(part, VEH_WHEELS), *def = field<void *>(part, VEH_DEF);
        if (!wheels || !def) continue;
        float *angles = field<float *>(wheels, WHEELS_ANGLE);
        uint64_t angle_count = field<uint64_t>(wheels, WHEELS_ANGLE_COUNT);
        float *radii = field<float *>(def, DEF_WHEEL_RADII);
        float radius = (field<uint64_t>(def, DEF_WHEEL_RADII_COUNT) && radii && radii[0] > 0.05f) ? radii[0] : 0.5f;
        if (!angles || angle_count > 64) continue;
        for (uint64_t i = 0; i < angle_count; i++) angles[i] = fmodf(angles[i] - (float)(distance / radius), 6.2831855f);
    }
}

void trailer_start();
// This frame's trailer pose: the remote's own when we show a network player, else the hitch model.
static void update_trailer_pose() {
    if (g_move == MV_NET && g_net_have_trailer_pose) g_trailer_place = g_net_trailer_place;
    else place_trailer();
}

// `trailer`: clone the player's trailer definition, create a game_trailer_actor, start loading.
void cmd_trailer() {
    if (g_trailer_state != SP_NONE) {
        g_host->log("[core] trailer: already there; `trailer off` first");
        return;
    }
    if (g_spawn_state != SP_LIVE || !g_vehicle) {
        g_host->log("[core] trailer: spawn a truck first");
        return;
    }
    void *truck = local_truck(), *trailer = local_trailer();
    if (!truck || !trailer) {
        g_host->log("[core] trailer: the player has no trailer (game_ctrl+0x31b0 -> +0xc8 is null); refusing");
        return;
    }
    if (!is_trailer_actor(trailer)) {
        g_host->log("[core] trailer: player's trailer %p is not the expected game_trailer_actor (vtable %p, expect %p); refusing",
                    trailer, IsBadReadPtr(trailer, 8) ? nullptr : *(void **)trailer, game_addr(VT_TRAILER_ACTOR));
        return;
    }
    if (!measure_hitch(truck, trailer)) return;
    void *src = field<void *>(trailer, VEH_DEF);
    g_trailer_def = clone_def(src, K_TRAILER);  // addref'd; plate set
    if (!g_trailer_def) {
        g_host->log("[core] trailer: clone failed; not spawning");
        return;
    }
    // slave_trailer (owner_ptr +0x1b8) is deep-cloned too; give every unit in the chain our plate
    int depth = 0;
    for (void *def = field<void *>(g_trailer_def, DEF_SLAVE_TRAILER), *src_def = field<void *>(src, DEF_SLAVE_TRAILER);
         def && depth < 4;
         def = field<void *>(def, DEF_SLAVE_TRAILER), src_def = src_def ? field<void *>(src_def, DEF_SLAVE_TRAILER) : nullptr,
              depth++) {
        g_host->log("[core] trailer: slave def %p (src %p)%s", def, src_def, def == src_def ? "  SHARED?!" : "");
        str_set((uint8_t *)def + DEF_PLATE, games::running().plate);
    }
    trailer_start();
}

// Create the game_trailer_actor for g_trailer_def (owned, addref'd) and start loading. Placement: place_trailer()
// or, for a network trailer, the remote's pose (g_trailer_mode/g_slave_count set by the caller).
void trailer_start() {
    g_host->log("[core] trailer: def=%p trailer_definition=%p (shared link, expected)", g_trailer_def,
                field<void *>(g_trailer_def, TRL_DEF_LINK));
    g_trailer = create_unit(DESC_TRAILER_ACTOR);
    if (!g_trailer || !is_trailer_actor(g_trailer)) {
        g_host->log("[core] trailer: create_unit(game_trailer_actor) gave %p (not the expected class); aborting", g_trailer);
        // a unit of an unexpected class is leaked rather than released through a vtable we haven't checked
        release(g_trailer_def);
        g_trailer = g_trailer_def = nullptr;
        return;
    }
    addref(g_trailer);
    g_host->log("[core] trailer: actor=%p, set_data(def, 0x%x)", g_trailer, TRL_LOAD_FLAGS);
    vcall<void>(g_trailer, V_SET_DATA, g_trailer_def, TRL_LOAD_FLAGS);
    g_host->log("[core] trailer: loading (state %u)", field<uint32_t>(g_trailer, VEH_LOAD_STATE));
    g_have_drag_point = false;
    g_trailer_have_prev = false;
    update_trailer_pose();
    g_trailer_state = SP_LOADING;
    g_trailer_load_deadline = 0;
}

// After the load: finalize, add to the game, freeze the bodies, drop the dynamic cargo.
static void finalize_trailer() {
    void *ctrl = game_ctrl();
    g_host->log("[core] trailer finalize: vfunc +0x80");
    vcall<void>(g_trailer, V_FINALIZE, g_trailer_def, TRL_LOAD_FLAGS);
    game_fn<void(void *)>(FN_VEH_PRE_ADD)(g_trailer);
    vcall<void>(g_trailer, V_TRL_SET_ATTACHED, (uint8_t)1);  // 1 = legs up, brace_on
    g_host->log("[core] trailer finalize: game_ctrl_add_vehicle");
    game_fn<void(void *, void *)>(FN_CTRL_ADD_VEHICLE)(ctrl, g_trailer);
    int depth = 0;
    for (void *part = g_trailer; part && depth < 4; part = field<void *>(part, TRL_NEXT), depth++) {
        game_fn<void(void *)>(FN_VEH_PRE_ADD)(part);
        void *body = field<void *>(part, VEH_CHASSIS);
        if (body) freeze_body(body);
    }
    depth = 0;
    for (void *part = g_trailer; part && depth < 4; part = field<void *>(part, TRL_NEXT), depth++) {
        void *dyn_cargo = field<void *>(part, TRL_DYN_CARGO);
        field<void *>(part, TRL_DYN_CARGO) = nullptr;
        if (dyn_cargo) {
            g_host->log("[core] trailer finalize: deleting dynamic-cargo object %p", dyn_cargo);
            vcall<void>(dyn_cargo, V_DESTROY, (uint32_t)1);
        }
    }
    update_trailer_pose();
    vcall<void>(g_trailer, V_SET_PLACEMENT, (const placement_t *)&g_trailer_place);  // also places chained slaves (0x1407876b0)
    place_slaves();                                                                    // ... but not as on the player's rig
    g_trailer_draw_fault = g_trailer_shadow_fault = false;
    g_trailer_state = SP_LIVE;
    g_trailer_info_countdown = 30;
    if (!g_collision) apply_collision("new trailer");
    g_host->log("[core] trailer complete (%s mode)", g_trailer_mode == TRAILER_ARTICULATED ? "articulated" : "rigid");
}

void trailer_info() {
    if (g_trailer_state == SP_NONE) return;
    placement_t place;
    memset(&place, 0, sizeof place);
    bool ok = vcall<bool>(g_trailer, V_GET_PLACEMENT, &place);
    g_host->log("[core] trailer info: actor=%p state=%d load=%u refword=%08x def=%p next=%p master=%p joint=%p mode=%d", g_trailer,
                (int)g_trailer_state, field<uint32_t>(g_trailer, VEH_LOAD_STATE), field<uint32_t>(g_trailer, UNIT_REFWORD),
                g_trailer_def, field<void *>(g_trailer, TRL_NEXT), field<void *>(g_trailer, TRL_MASTER),
                field<void *>(g_trailer, TRL_JOINT), g_trailer_mode);
    if (ok) log_place("trailer info: get_placement", place);
    log_place("trailer info: wanted", g_trailer_place);
}

// `trailer off` (and before a truck despawn). Remove from game_ctrl, release the actor, release the definition.
void trailer_remove(const char *why) {
    if (g_trailer_state == SP_NONE) return;
    g_trailer_state = SP_NONE;  // first, so the draw/shadow hooks stop touching it
    void *ctrl = game_ctrl();
    g_host->log("[core] trailer remove (%s): actor %p refword %08x", why, g_trailer, field<uint32_t>(g_trailer, UNIT_REFWORD));
    if (ctrl) game_fn<void(void *, void *)>(FN_CTRL_REMOVE_VEHICLE)(ctrl, g_trailer);  // also while loading
    release(g_trailer);
    g_host->log("[core] trailer remove: release cloned def %p (refword %08x before)", g_trailer_def,
                field<uint32_t>(g_trailer_def, UNIT_REFWORD));
    release(g_trailer_def);
    g_trailer = g_trailer_def = nullptr;
    g_host->log("[core] trailer removed");
}

void tick_trailer(const ot_state *s) {
    if (g_trailer_state == SP_LOADING) {
        if (g_trailer_load_deadline == 0) g_trailer_load_deadline = s->time_s + 30;
        if (vcall<bool>(g_trailer, V_IS_LOADED)) {
            finalize_trailer();
            return;
        }
        vcall<void>(g_trailer, V_PUMP);
        if (s->time_s > g_trailer_load_deadline) {
            g_host->log("[core] trailer load timed out (state %u)", field<uint32_t>(g_trailer, VEH_LOAD_STATE));
            trailer_remove("load timeout");
        }
    } else if (g_trailer_state == SP_LIVE) {
        update_trailer_pose();
        vcall<void>(g_trailer, V_SET_PLACEMENT, (const placement_t *)&g_trailer_place);
        place_slaves();
        if (!s->paused) spin_trailer_wheels();
        if (g_update_tick) {  // clear the update bit of the lamp word (and on slaves), then the update step
            uint32_t saved_lamps[4] = {0};
            void *parts[4] = {0};
            int count = 0;
            for (void *part = g_trailer; part && count < 4; part = field<void *>(part, TRL_NEXT), count++) {
                parts[count] = part;
                saved_lamps[count] = field<uint32_t>(part, VEH_LAMPS);
                field<uint32_t>(part, VEH_LAMPS) = saved_lamps[count] & ~LAMP_UPDATE;
            }
            vcall<void>(g_trailer, V_UPDATE);
            for (int i = 0; i < count; i++)
                field<uint32_t>(parts[i], VEH_LAMPS) =
                    (field<uint32_t>(parts[i], VEH_LAMPS) & ~LAMP_UPDATE) | (saved_lamps[i] & LAMP_UPDATE);
        }
        if (g_trailer_info_countdown > 0 && --g_trailer_info_countdown == 0) trailer_info();
    }
}

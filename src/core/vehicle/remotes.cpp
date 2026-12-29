// The network glue (docs/04): the local truck (pose, lights/horns, accessory lists) out at 10 Hz, and remote players in:
// as one clone on the spawned vehicle (net_tick, `remote mode clone`) or as native rvs (net_rv_tick, `remote mode rv`).
// Game thread.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "../core_internal.h"

using namespace game;

// ---- network (docs/04): send the local truck at 10 Hz, show one remote player with the spawned vehicle ----
// One vehicle slot for now (the spawn/draw/trailer code above is single-vehicle): the first remote player gets it, others are
// tracked by net.cpp and logged. The slot's vehicle is built from the remote's accessory list (falls back to a clone of ours).
static double g_net_next_send, g_net_next_acc, g_net_next_spawn;
static uint16_t g_net_wait_player;     // remote whose accessory list we're waiting for before spawning
static double g_net_wait_until;
static uint32_t g_net_acc_hash;        // accessory set the slot's vehicle was built from (0 = ours / unknown)
bool g_net_acc_adopt;           // after a core reload: take the first complete set as the current one (no respawn)
bool g_net_trailers = true;     // show remote trailers (built from their trailer list); `net trailers off` to stop
static uint32_t g_net_trailer_hash;    // trailer accessory set our remote trailer was built from
uint16_t g_net_trailer_tried;   // remote we already tried `trailer` for
static placement_t g_net_prev_local;
static double g_net_prev_local_time;
static bool g_net_have_prev_local;
FILE *g_record;
unsigned g_record_rows;

// Local truck (and coupled trailer) as a network pose. Same reads as `local` / `pos`: get_placement + veh+0x690 + telemetry speed.
// Wrong game build: the pose from telemetry only (world position, heading/pitch/roll in turns; yaw about +Y, then pitch about
// X, then roll about Z, the SDK's euler order).
static void net_local_drive(const ot_state *s, net::pose *out);
static bool net_telemetry_pose(const ot_state *s, net::pose *out) {
    memset(out, 0, sizeof *out);
    out->flags = otp::SF_VALID | (s->paused ? otp::SF_PAUSED : 0);
    out->pos[0] = s->x;
    out->pos[1] = s->y;
    out->pos[2] = s->z;
    double heading = s->heading * 6.283185307179586, pitch = s->pitch * 6.283185307179586, roll = s->roll * 6.283185307179586;
    float yaw_q[4] = {(float)cos(heading / 2), 0, (float)sin(heading / 2), 0},
          pitch_q[4] = {(float)cos(pitch / 2), (float)sin(pitch / 2), 0, 0},
          roll_q[4] = {(float)cos(roll / 2), 0, 0, (float)sin(roll / 2)}, yaw_pitch[4];
    quat_mul_normalized(yaw_q, pitch_q, yaw_pitch);
    quat_mul_normalized(yaw_pitch, roll_q, out->q);
    out->speed = s->speed;
    net_local_drive(s, out);
    return true;
}

// Lights + horns for STATE extras (docs/05 "Light and horn bits"): lamp word veh+0x2a0, horns = sound objects hanging off the
// local slot whose state (obj+0xf8) is 2 while playing.
constexpr uint32_t SOUND_PLAYING = 2;
static void net_local_extras(void *truck, net::pose *out) {
    out->extras = true;
    out->lights = field<uint32_t>(truck, VEH_LAMPS) & ~LAMP_UPDATE;  // the update bit is the receiver's own (docs/03)
    out->horns = 0;
    uint64_t slot = 0;
    if (!peek_u64((uintptr_t)game_ctrl() + CTRL_LOCAL_SLOT, &slot) || !slot) return;
    const size_t HORN_SOUNDS[2] = {SLOT_HORN_SOUND, SLOT_AIR_HORN_SOUND};  // not static: build-mapped offsets
    for (int i = 0; i < 2; i++) {
        uint64_t sound = 0, state = 0;
        if (peek_u64(slot + HORN_SOUNDS[i], &sound) && sound && peek_u64(sound + SOUND_STATE, &state) &&
            (uint32_t)state == SOUND_PLAYING)
            out->horns |= (uint8_t)(1 << i);
    }
}

// Driver inputs + size estimates for STATE drive (docs/18 "Contact"; server plugins' contact events). Needs a plugin dll with the
// 2026-10-17 telemetry; an older one leaves `drive` off. The boxes come from the telemetry wheel spread (vehicle space, -z =
// forward) plus overhangs that look about right for ATS trucks and trailers; the model bounds aren't read.
constexpr double TRUCK_FRONT_OVERHANG = 1.4, TRUCK_REAR_OVERHANG = 1.0, TRAILER_FRONT_OVERHANG = 1.0,
                 TRAILER_REAR_OVERHANG = 1.8, WHEEL_HALF_WIDTH = 0.25;
static int16_t box_cm(double metres) { return (int16_t)(metres < -300 ? -30000 : metres > 300 ? 30000 : lround(metres * 100)); }
static double clamp_half_width(double w) { return w < 1.0 ? 1.0 : w > 1.6 ? 1.6 : w; }
static void net_local_drive(const ot_state *s, net::pose *out) {
    if (!OT_STATE_HAS(s, trailer_hook_z)) return;
    out->rpm = s->rpm;
    out->drive = true;
    otp::state_drive &d = out->drive_data;
    memset(&d, 0, sizeof d);
    auto pedal = [](float v) { return (uint8_t)(v <= 0 ? 0 : v >= 1 ? 255 : lroundf(v * 255)); };
    d.throttle = pedal(s->throttle);
    d.brake = pedal(s->brake);
    d.clutch = pedal(s->clutch);
    d.gear = (int8_t)(s->gear < -127 ? -127 : s->gear > 127 ? 127 : s->gear);
    if (s->truck_wheels > 0) {
        d.truck_box[0] = box_cm(-s->truck_wheel_max_z - TRUCK_REAR_OVERHANG);
        d.truck_box[1] = box_cm(-s->truck_wheel_min_z + TRUCK_FRONT_OVERHANG);
        d.truck_box[2] = box_cm(clamp_half_width(s->truck_wheel_max_x + WHEEL_HALF_WIDTH));
    }
    if (out->trailer && s->trailer_wheels > 0) {
        double front = -s->trailer_wheel_min_z > -s->trailer_hook_z ? -s->trailer_wheel_min_z : -s->trailer_hook_z;
        d.trailer_box[0] = box_cm(-s->trailer_wheel_max_z - TRAILER_REAR_OVERHANG);
        d.trailer_box[1] = box_cm(front + TRAILER_FRONT_OVERHANG);
        d.trailer_box[2] = box_cm(clamp_half_width(s->trailer_wheel_max_x + WHEEL_HALF_WIDTH));
    }
    static int16_t logged[6] = {1, 1, 1, 1, 1, 1};
    if (memcmp(logged, d.truck_box, sizeof logged)) {
        memcpy(logged, d.truck_box, sizeof logged);
        g_host->log("[core] net: size estimate truck %.2f..%.2f +-%.2f m, trailer %.2f..%.2f +-%.2f m", d.truck_box[0] / 100.0,
                    d.truck_box[1] / 100.0, d.truck_box[2] / 100.0, d.trailer_box[0] / 100.0, d.trailer_box[1] / 100.0,
                    d.trailer_box[2] / 100.0);
    }
}

static bool net_local_pose(const ot_state *s, net::pose *out) {
    if (!build_ok()) return net_telemetry_pose(s, out);
    void *truck = local_truck();
    if (!truck) return false;
    placement_t place;
    memset(&place, 0, sizeof place);
    if (!vcall<bool>(truck, V_GET_PLACEMENT, &place)) return false;
    memset(out, 0, sizeof *out);
    out->flags = otp::SF_VALID | (s->paused ? otp::SF_PAUSED : 0);
    out->pos[0] = world_x(place);
    out->pos[1] = place.y;
    out->pos[2] = world_z(place);
    out->q[0] = place.qw;
    out->q[1] = place.qx;
    out->q[2] = place.qy;
    out->q[3] = place.qz;
    double dt = s->time_s - g_net_prev_local_time;
    if (g_net_have_prev_local && dt > 0.02 && dt < 1.0) {
        double vel[3] = {(out->pos[0] - world_x(g_net_prev_local)) / dt, (out->pos[1] - g_net_prev_local.y) / dt,
                         (out->pos[2] - world_z(g_net_prev_local)) / dt};
        if (fabs(vel[0]) < 100 && fabs(vel[1]) < 100 && fabs(vel[2]) < 100)  // a teleport isn't a velocity
            for (int i = 0; i < 3; i++) out->vel[i] = (float)vel[i];
    }
    g_net_prev_local = place;
    g_net_prev_local_time = s->time_s;
    g_net_have_prev_local = true;
    out->steer = field<float>(truck, VEH_STEER);
    out->speed = s->speed;
    net_local_extras(truck, out);
    void *trailer = local_trailer();
    placement_t trailer_place;
    memset(&trailer_place, 0, sizeof trailer_place);
    if (trailer && is_trailer_actor(trailer) && field<void *>(trailer, TRL_MASTER) == truck &&
        vcall<bool>(trailer, V_GET_PLACEMENT, &trailer_place)) {
        out->trailer = true;
        out->trailer_pos[0] = world_x(trailer_place);
        out->trailer_pos[1] = trailer_place.y;
        out->trailer_pos[2] = world_z(trailer_place);
        out->trailer_q[0] = trailer_place.qw;
        out->trailer_q[1] = trailer_place.qx;
        out->trailer_q[2] = trailer_place.qy;
        out->trailer_q[3] = trailer_place.qz;
    }
    net_local_drive(s, out);
    return true;
}

// Every accessory of a core_vehicle definition (truck or trailer) as an entry (data_path + wheel offset / paint colours), like
// `defdump`.
static void net_push_accessories(int kind, void *def) {
    static char entries[128][224];
    static const char *paths[128];
    int count = 0;
    if (def && !IsBadReadPtr(def, 0x20)) {
        void *accs = (uint8_t *)def + DEF_ACCESSORIES;
        for (uint64_t i = 0; i < arr_size(accs) && count < 128; i++) {
            void *acc = arr_get(accs, i);
            if (!acc) continue;
            accessory_entry(acc, entries[count], sizeof entries[count]);
            paths[count] = entries[count];
            count++;
        }
    }
    net::set_accessories(kind, paths, count);
}

static void record_row(double t, const net::pose &pose) {
    if (!g_record) return;
    fprintf(g_record, "%.3f,0,%u,%.4f,%.4f,%.4f,%.6f,%.6f,%.6f,%.6f,%.4f,%.4f,%.4f,%.4f,%.4f,%.1f", t,
            (unsigned)(pose.flags | (pose.trailer ? otp::SF_TRAILER : 0)), pose.pos[0], pose.pos[1], pose.pos[2], pose.q[0],
            pose.q[1], pose.q[2], pose.q[3], pose.vel[0], pose.vel[1], pose.vel[2], pose.steer, pose.speed, pose.rpm);
    if (pose.trailer)
        fprintf(g_record, ",%.4f,%.4f,%.4f,%.6f,%.6f,%.6f,%.6f\n", pose.trailer_pos[0], pose.trailer_pos[1], pose.trailer_pos[2],
                pose.trailer_q[0], pose.trailer_q[1], pose.trailer_q[2], pose.trailer_q[3]);
    else
        fprintf(g_record, ",,,,,,,\n");
    if (++g_record_rows % 50 == 0) fflush(g_record);
}

// Remote gone (or we disconnected): despawn a cloned vehicle; a shared one can't be despawned (crash), so hide and park it.
void net_release(const char *why) {
    if (!g_net_player) return;
    g_host->log("[core] net: remote %u gone (%s)", g_net_player, why);
    g_net_player = 0;
    g_net_have_steer = g_net_have_trailer_pose = g_net_have_lights = false;
    g_net_trailer_tried = 0;
    if (g_trailer_state != SP_NONE) trailer_remove("remote gone");
    if (g_spawn_state == SP_NONE) return;
    if (g_spawn_state == SP_LIVE && g_vehicle_def_owned) {
        cmd_despawn();
        g_net_hidden = false;
        if (g_spawn_state == SP_NONE) return;  // else despawn refused: hide it like a shared one
    }
    g_net_hidden = true;  // shared definition, or still loading: keep it, invisible, 200 m below its last spot
    g_move = MV_HOLD;
    g_vehicle_place.y -= 200;
    g_host->log("[core] net: vehicle %p hidden and parked (%s); reused for the next remote player", g_vehicle,
                g_spawn_state == SP_LOADING ? "still loading" : "shared definition, despawn refused");
}

static void net_rv_tick(const ot_state *s);

// STATE send rate: the server's (WELCOME, TRAFFIC_OWNER; server `--hz` / `hz <n>`), `net hz <n>` overrides it for testing.
// The server relays every STATE as is and receivers adapt to the gap they see (sync mode 2). Fixed schedule (next += interval):
// stepping from `now` drifted by the frame overshoot every send (measured 2026-10-16: 120 ms gaps at 10 Hz on 60 fps).
int g_send_hz_override;
int send_hz() {
    int hz = g_send_hz_override ? g_send_hz_override : net::server_state_hz();
    return hz >= 1 && hz <= otp::MAX_STATE_HZ ? hz : otp::STATE_HZ;
}

void net_tick(const ot_state *s) {
    double now = s->time_s;
    bool send = now >= g_net_next_send;
    if (send) {
        double interval = 1.0 / send_hz();
        g_net_next_send += interval;
        if (g_net_next_send < now - interval) g_net_next_send = now + interval;  // fell behind (hitch, pause): restart
    }
    net::pose local;
    bool have_local = send && (g_record || net::active()) && net_local_pose(s, &local);
    if (have_local) record_row(now, local);
    autoconnect_tick(now);
    net::poll(now);  // also while offline: `net info` answers arrive here
    if (!net::active()) {
        if (g_net_player) net_release("disconnected");
        rv_net_release_all("disconnected");
        return;
    }
    if (have_local) net::send_state(now, local);
    if (now >= g_net_next_acc && build_ok()) {  // no game memory on a wrong build: no accessory list
        g_net_next_acc = now + 1;
        void *truck = local_truck(), *trailer = local_trailer();
        if (truck) net_push_accessories(0, field<void *>(truck, VEH_DEF));
        net_push_accessories(1, (truck && trailer && is_trailer_actor(trailer) && field<void *>(trailer, TRL_MASTER) == truck)
                                    ? field<void *>(trailer, VEH_DEF)
                                    : nullptr);
    }
    if (!net::roster_ready(now)) return;  // right after (re)joining the roster is still arriving
    if (!build_ok()) return;               // remotes are tracked (net status) but never spawned on a wrong build
    if (!g_remote_override) {  // the server's choice wins over config.ini; a `remote mode` command wins over both
        int server_mode = net::server_remote_mode();
        bool use_rv = server_mode == otp::RMODE_RV ? true : server_mode == otp::RMODE_CLONE ? false : g_config_remote_rv;
        if (use_rv != g_remote_rv)
            g_host->log("[core] remote mode %s (%s)", use_rv ? "rv" : "clone",
                        server_mode == otp::RMODE_RV || server_mode == otp::RMODE_CLONE ? "set by the server" : "config.ini");
        if (use_rv != g_remote_rv && !use_rv) clone_mode_warn();
        g_remote_rv = use_rv;
    }
    if (g_remote_rv) {  // `remote mode rv`: one native convoy rv per remote (net_rv_tick); the clone path below is skipped
        if (g_net_player) net_release("remote mode rv");
        net_rv_tick(s);
        return;
    }
    rv_net_release_all("remote mode clone");
    if (g_net_player && !net::has_remote(g_net_player)) net_release("left the server");
    if (!g_net_player) {
        // a hidden clone that finished loading after its remote left: despawn it now
        if (g_net_hidden && g_spawn_state == SP_LIVE && g_vehicle_def_owned) {
            cmd_despawn();
            g_net_hidden = g_spawn_state != SP_NONE;
            if (g_net_hidden) g_vehicle_def_owned = false;  // refused (it is the local definition): treat as shared, no retry loop
        }
        uint16_t ids[8];
        if (net::remotes(ids, 8) == 0 || !local_truck()) return;
        if (g_spawn_state == SP_NONE) {
            if (now < g_net_next_spawn) return;
            uint32_t acc_hash = 0;
            const char *acc_list = nullptr;
            int acc_count = 0;
            bool have = net::accessories(ids[0], 0, &acc_hash, &acc_list, &acc_count) && acc_count > 0;
            if (!have) {  // the server replays the cached list right after PLAYER_ADD; give it a moment
                if (g_net_wait_player != ids[0]) {
                    g_net_wait_player = ids[0];
                    g_net_wait_until = now + 3;
                }
                if (now < g_net_wait_until) return;
                g_host->log("[core] net: no accessory list from player %u after 3 s; using a clone of our truck", ids[0]);
            }
            g_net_next_spawn = now + 10;  // a failed spawn retries slowly
            g_host->log("[core] net: spawning a vehicle for player %u '%s' (%s)", ids[0], net::remote_name(ids[0]),
                        have ? "their accessories" : "clone of ours");
            if (have) {
                cmd_spawn(6.0f, acc_list, acc_count);
            } else {
                bool saved_clone = g_spawn_clone;
                g_spawn_clone = true;
                cmd_spawn(6.0f);
                g_spawn_clone = saved_clone;
            }
            g_net_acc_hash = have ? acc_hash : 0;
            g_net_acc_adopt = false;
            if (g_spawn_state == SP_NONE) return;
            if (!g_draw_hook.target) hook_on();  // the game doesn't draw it without our detours
        } else {
            g_host->log("[core] net: player %u '%s' takes over the existing vehicle %p%s", ids[0], net::remote_name(ids[0]),
                        g_vehicle, g_net_hidden ? " (was hidden)" : "");
            g_net_acc_hash = 0;  // not built from their list: rebuilt below once it's there (if the definition is ours)
            g_net_acc_adopt = false;
        }
        g_net_player = ids[0];
        g_net_trailer_tried = 0;  // a (re)picked player gets a fresh trailer attempt
        g_net_hidden = false;
        g_net_have_steer = g_net_have_trailer_pose = g_net_have_lights = false;
    }
    if (g_spawn_state == SP_NONE) {  // despawned by hand: pick again later
        g_net_player = 0;
        return;
    }
    {  // the remote's accessory set differs from what our vehicle was built from (changed truck, late list): rebuild
        uint32_t acc_hash;
        const char *acc_list;
        int acc_count;
        if (g_spawn_state == SP_LIVE && net::accessories(g_net_player, 0, &acc_hash, &acc_list, &acc_count) && acc_count > 0 &&
            acc_hash != g_net_acc_hash) {
            if (g_net_acc_adopt) {
                g_net_acc_hash = acc_hash;
                g_net_acc_adopt = false;
            } else if (g_vehicle_def_owned) {
                g_host->log("[core] net: player %u's accessories changed (%08x -> %08x); respawning", g_net_player, g_net_acc_hash,
                            acc_hash);
                cmd_despawn();
                if (g_spawn_state == SP_NONE) {
                    g_net_player = 0;
                    g_net_next_spawn = 0;
                    return;
                }
                g_net_acc_hash = acc_hash;  // despawn refused: keep the vehicle, don't retry every frame
            } else {
                g_net_acc_hash = acc_hash;  // shared definition: can't be despawned, so it keeps our look
            }
        }
    }
    if (g_spawn_state == SP_LIVE && g_move != MV_NET) {
        g_move = MV_NET;
        g_have_prev_place = false;
    }
    if (g_net_trailers && g_spawn_state == SP_LIVE) {
        uint32_t trl_hash = 0;
        const char *trl_list = nullptr;
        int trl_count = 0;
        bool have_trl_list = net::accessories(g_net_player, 1, &trl_hash, &trl_list, &trl_count) && trl_count > 0;
        if (g_trailer_state == SP_LIVE && have_trl_list && trl_hash != g_net_trailer_hash && g_net_trailer_tried == g_net_player) {
            g_host->log("[core] net: player %u's trailer changed (%08x -> %08x); rebuilding it", g_net_player, g_net_trailer_hash,
                        trl_hash);
            trailer_remove("remote trailer changed");
            g_net_trailer_tried = 0;
        }
        if (g_net_have_trailer_pose && g_trailer_state == SP_NONE && g_net_trailer_tried != g_net_player && have_trl_list) {
            g_net_trailer_tried = g_net_player;
            g_net_trailer_hash = trl_hash;
            g_host->log("[core] net: player %u has a trailer (%d accessory entries); building it", g_net_player, trl_count);
            g_trailer_def = build_def(trl_list, trl_count, true);  // addref'd
            if (g_trailer_def) {
                g_trailer_mode = TRAILER_RIGID;  // placed from the remote's pose every frame (update_trailer_pose), no hitch model
                g_slave_count = 0;
                trailer_start();
            } else {
                g_host->log("[core] net: trailer build failed; trying `trailer` (a clone of our own coupled trailer)");
                cmd_trailer();
            }
        } else if (!g_net_have_trailer_pose && g_trailer_state == SP_LIVE && g_net_trailer_tried == g_net_player) {
            trailer_remove("remote uncoupled");
            g_net_trailer_tried = 0;
        }
    }
}

// ---- network remotes as native rvs (`remote mode rv`, docs/05 plan step 5) ----
// One rv per remote player in slots 1..RV_PLAYERS-1, built from THEIR accessory list (build_def: the same definition the clone path
// builds; its active accessories go into the rv definition), driven like `rvmove net`, despawned when they leave or change
// truck, with their trailer as a remote_trailer_u under it. The clone path in net_tick is untouched; net_tick only branches here
// while the mode is rv.
struct rv_wait {
    uint16_t player;
    double since, next_try;
    double next_rebuild;  // the stuck-rv watchdog's rate limit for this player
};
static rv_wait g_rv_waits[16];
static rv_wait &rv_wait_for(uint16_t player, double now) {
    rv_wait *oldest = &g_rv_waits[0];
    for (rv_wait &wait : g_rv_waits) {
        if (wait.player == player) return wait;
        if (wait.since < oldest->since) oldest = &wait;
    }
    *oldest = {player, now, 0, 0};
    return *oldest;
}
static int rv_slot_of(uint16_t player) {
    for (int i = 1; i < RV_PLAYERS; i++)
        if (g_rv_slots[i].netobj && g_rv_slots[i].player == player) return i;
    return -1;
}
// Stuck-rv watchdog (Bugs.md, seen 2026-10-16 on a second PC): an rv built while we were paused and far away stayed hidden (RV_FLAGS 0x1e5,
// no RV_FLAG_SHOWN = hide_colliding's phys+0x221 never cleared) even after we drove up to it; a rebuild close by and unpaused
// showed within 1 s. So: hidden for RV_STUCK_S while near, both sides unpaused and not ghosted on purpose -> respawn it.
// Not within RV_STUCK_MIN_M of our own truck: there a hidden rv can just be overlapping us, which is what hide_colliding is for.
constexpr double RV_STUCK_S = 8, RV_STUCK_NEAR_M = 250, RV_STUCK_MIN_M = 12, RV_STUCK_RETRY_S = 20;
static void rv_stuck_check(int i, const ot_state *s, const placement_t &local) {
    rv_slot &slot = g_rv_slots[i];
    double now = s->time_s;
    uint8_t *rv = field<uint8_t *>(slot.netobj, NETOBJ_RV);
    placement_t target;  // where the remote really is (the drawn pose rv+0x28 of a stuck rv can be stale)
    memcpy(&target, slot.netobj + NETOBJ_PLACE, sizeof target);
    double dx = world_x(target) - world_x(local), dz = world_z(target) - world_z(local), dist = sqrt(dx * dx + dz * dz);
    bool hidden = rv && !(field<uint16_t>(rv, RV_FLAGS) & RV_FLAG_SHOWN);
    if (!hidden || s->paused || slot.remote_paused || rv_ghosted(slot) || dist > RV_STUCK_NEAR_M || dist < RV_STUCK_MIN_M) {
        slot.hidden_since = 0;
        return;
    }
    if (!slot.hidden_since) slot.hidden_since = now;
    uint16_t player = slot.player;
    if (now - slot.hidden_since < RV_STUCK_S || now < rv_wait_for(player, now).next_rebuild) return;
    g_host->log("[core] rv[%d]: player %u hidden for %.0f s at %.0f m (flags %04x); respawning it", i, player, now - slot.hidden_since,
                dist, field<uint16_t>(rv, RV_FLAGS));
    rv_despawn(i, "stuck hidden");
    rv_wait &wait = rv_wait_for(player, now);
    wait.next_try = 0;
    wait.next_rebuild = now + RV_STUCK_RETRY_S;  // the new slot can be a different one: the limit goes with the player
}

static void net_rv_tick(const ot_state *s) {
    double now = s->time_s;
    if (!rv_ctrl() || !unit_system()) return;
    void *local_veh = local_truck();
    placement_t local;
    memset(&local, 0, sizeof local);
    bool have_local = local_veh && vcall<bool>(local_veh, V_GET_PLACEMENT, &local);
    for (int i = 1; i < RV_PLAYERS; i++) {  // left, or changed truck
        rv_slot &slot = g_rv_slots[i];
        if (!slot.netobj || !slot.player) continue;
        if (!net::has_remote(slot.player)) {
            g_host->log("[core] net: remote %u gone (left the server)", slot.player);
            rv_despawn(i, "remote left");
            continue;
        }
        uint32_t acc_hash;
        const char *acc_list;
        int acc_count;
        if (net::accessories(slot.player, 0, &acc_hash, &acc_list, &acc_count) && acc_count > 0 && acc_hash != slot.acc_hash) {
            g_host->log("[core] net: player %u's accessories changed (%08x -> %08x); respawning their rv", slot.player, slot.acc_hash,
                        acc_hash);
            uint16_t player = slot.player;
            rv_despawn(i, "accessories changed");
            rv_wait_for(player, now).next_try = 0;
            continue;
        }
        if (have_local && slot.stage >= 3) rv_stuck_check(i, s, local);
    }
    // Trailers (`net trailers on|off`, shared with the clone path): one remote_trailer_u under each rv whose player has a trailer
    // coupled (a trailer pose in STATE in the last second) and has sent its trailer list. At most one new trailer per frame.
    bool spawned_trailer = false;
    for (int i = 1; i < RV_PLAYERS; i++) {
        rv_slot &slot = g_rv_slots[i];
        if (!slot.netobj || !slot.player || slot.stage < 3) continue;
        uint32_t trl_hash = 0;
        const char *trl_list = nullptr;
        int trl_count = 0;
        bool have_trl_list = net::accessories(slot.player, 1, &trl_hash, &trl_list, &trl_count) && trl_count > 0;
        bool coupled = slot.trailer_pose_time > 0 && now - slot.trailer_pose_time < 1.0;
        if (slot.trailer_netobj) {
            const char *why = !g_net_trailers                                  ? "net trailers off"
                              : !coupled                                       ? "remote uncoupled"
                              : have_trl_list && trl_hash != slot.trailer_hash ? "trailer changed"
                                                                               : nullptr;
            if (why) {
                rv_trailer_despawn(i, why);
                slot.trailer_next_try = 0;
            }
            continue;
        }
        if (!g_net_trailers || !coupled || !have_trl_list || spawned_trailer || now < slot.trailer_next_try) continue;
        spawned_trailer = true;
        slot.trailer_next_try = now + 10;  // a failed spawn retries slowly
        g_host->log("[core] net: player %u has a trailer (%d accessory entries); building it under rv[%d]", slot.player, trl_count,
                    i);
        void *trailer_def = build_def(trl_list, trl_count, true);  // addref'd
        if (!trailer_def) {
            g_host->log("[core] net: their trailer definition didn't build; no trailer for now");
            continue;
        }
        if (rv_trailer_spawn(i, slot.trailer_place, trailer_def)) slot.trailer_hash = trl_hash;
    }
    void *truck = local_truck();
    if (!truck) return;
    uint16_t ids[16];
    int count = net::remotes(ids, 16);
    for (int k = 0; k < count; k++) {  // at most one new rv per frame
        uint16_t player = ids[k];
        if (rv_slot_of(player) >= 0) continue;
        int free_slot = -1;
        for (int i = 1; i < RV_PLAYERS && free_slot < 0; i++)
            if (!g_rv_slots[i].netobj) free_slot = i;
        if (free_slot < 0) {
            static double next_log;
            if (now >= next_log) {
                next_log = now + 30;
                g_host->log("[core] net: no free rv slot for player %u (%d max)", player, RV_PLAYERS - 1);
            }
            return;
        }
        rv_wait &wait = rv_wait_for(player, now);
        if (now < wait.next_try) continue;
        net::pose remote;
        if (!net::sample(player, now, &remote)) continue;  // no state yet: nowhere to put it
        uint32_t acc_hash = 0;
        const char *acc_list = nullptr;
        int acc_count = 0;
        bool have = net::accessories(player, 0, &acc_hash, &acc_list, &acc_count) && acc_count > 0;
        if (!have && now - wait.since < 3) continue;  // the server replays the cached list right after PLAYER_ADD
        wait.next_try = now + 10;                      // a failed spawn retries slowly
        g_host->log("[core] net: spawning an rv for player %u '%s' in slot %d (%s)", player, net::remote_name(player), free_slot,
                    have ? "their accessories" : "no accessory list after 3 s: clone of ours");
        void *def = have ? build_def(acc_list, acc_count) : nullptr;
        if (!def && have) g_host->log("[core] net: couldn't build their definition; using a clone of ours");
        if (!def) def = clone_def(field<void *>(truck, VEH_DEF));
        if (!def) {
            g_host->log("[core] net: definition clone failed; not spawning");
            return;
        }
        placement_t place = from_world(remote.pos[0], remote.pos[1], remote.pos[2], remote.q[0], remote.q[1], remote.q[2], remote.q[3]);
        if (!rv_spawn(free_slot, place, def, field<void *>(def, DEF_ACTIVE_ACCS), 3)) {
            if (rv_release_def_guarded(def)) g_host->log("[core] net: released the unused definition %p", def);
            return;
        }
        rv_slot &slot = g_rv_slots[free_slot];
        if (slot.stage < 3) {  // the definition leaks (accessories may be half-pushed)
            rv_despawn(free_slot, "spawn incomplete");
            return;
        }
        slot.owns_def = true;
        slot.player = player;
        slot.acc_hash = have ? acc_hash : 0;
        slot.move = RVM_NET;
        slot.move_player = player;
        slot.last_time = 0;
        return;
    }
}

void cmd_remote(const char *args) {
    while (*args == ' ') args++;
    if (!strcmp(args, "mode rv") || !strcmp(args, "mode clone")) {
        g_remote_rv = !strcmp(args, "mode rv");
        g_remote_override = true;
        g_host->log("[core] remote mode %s (applies on the next frame; kept across core reloads until `config reload`)",
                    g_remote_rv ? "rv (native convoy remote_vehicle_u per player, with trailers)" : "clone");
        if (!g_remote_rv) clone_mode_warn();
        return;
    }
    if (*args) {
        g_host->log("[core] usage: remote [mode clone|rv]");
        return;
    }
    int server_mode = net::server_remote_mode();
    g_host->log("[core] remote mode %s (%s; config.ini %s, server %s), rv velocity %s, trailers %s", g_remote_rv ? "rv" : "clone",
                g_remote_override                                                     ? "set by command"
                : server_mode == otp::RMODE_RV || server_mode == otp::RMODE_CLONE ? "the server's"
                                                                                      : "config.ini",
                g_config_remote_rv ? "rv" : "clone",
                server_mode == otp::RMODE_RV       ? "rv"
                : server_mode == otp::RMODE_CLONE  ? "clone"
                : server_mode == otp::RMODE_CLIENT ? "client"
                                                   : "-",
                g_rv_vel ? "on" : "off", g_net_trailers ? "on" : "off");
    if (!g_remote_rv) clone_mode_warn();
    for (int i = 0; i < RV_MAX; i++) {
        const rv_slot &slot = g_rv_slots[i];
        if (!slot.netobj) continue;
        uint8_t *rv = field<uint8_t *>(slot.netobj, NETOBJ_RV), *phys = rv ? field<uint8_t *>(rv, RV_PHYS) : nullptr;
        uint8_t *trailer_rv = slot.trailer_netobj ? field<uint8_t *>(slot.trailer_netobj, NETOBJ_RV) : nullptr,
                *trailer_phys = trailer_rv ? field<uint8_t *>(trailer_rv, RV_PHYS) : nullptr;
        g_host->log("[core]   rv[%d] %s player %u '%s' stage %d physics %u lights %08x acc %08x; trailer %s (rv %p flags %04x physics %u "
                    "acc %08x)",
                    i, !i ? "manual" : "net", slot.player, slot.player ? net::remote_name(slot.player) : "", slot.stage,
                    phys ? field<uint8_t>(phys, PHYS_STATE) : 0xffu, slot.lights, slot.acc_hash, slot.trailer_netobj ? "yes" : "no",
                    trailer_rv, trailer_rv ? field<uint16_t>(trailer_rv, RV_FLAGS) : 0,
                    trailer_phys ? field<uint8_t>(trailer_phys, PHYS_STATE) : 0xffu, slot.trailer_hash);
    }
}

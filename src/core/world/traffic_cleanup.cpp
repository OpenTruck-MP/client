// AI traffic cleanup on a server (docs/09 "Jam backstop"): removes our own AI cars that would otherwise stay stuck forever,
// only where no player can see it happen. Three cases:
//  - stuck:   the head of a queue (no car within QUEUE_AHEAD m ahead in its lane) that has stood still STUCK_S;
//  - crashed: a car that showed hazards (both blinker bits) or lies tilted / on its roof, standing still, after CRASHED_S;
//  - overlap: our car sits inside another player's car (both games built a queue on the same lane, drawn through each
//             other) for OVERLAP_S; only the higher player id removes its own, so the pair never both go.
// Escalation (a jam usually has a player next to it, who would keep it forever): RELAX_AFTER_S past due, another player
// near the car only counts as seeing it when it is ahead of their truck (their camera is not known) or very close;
// FORCE_AFTER_S past due it goes even in plain view (a pop beats a jam that never clears).
// The car leaves with the game's own-car despawn (as the handover's old owner does); the sender sees it gone and sends
// TRAFFIC_REMOVE. 2 Hz, at most one car per tick. `traffic cleanup [on|off]`. Game thread.
// It also makes room for a car we take over when the game's own list is full (traffic_make_room).
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "traffic.h"
#include "traffic_cars.h"
#include "../core_internal.h"
#include "../net/net.h"
#include "../ui/nametags.h"

constexpr double TICK_S = 0.5, STUCK_S = 150, CRASHED_S = 60, OVERLAP_S = 2, HAZARD_HOLD_S = 5;
constexpr double STILL_M = 1.0;                       // moved less than this from where it stopped = still
constexpr double QUEUE_AHEAD = 35, QUEUE_SIDE = 2.5;  // "a car ahead of it in its lane"
constexpr double OVERLAP_M = 3.0;                     // centre to centre; neighbours in a queue or lane are >= 3.5 m apart
constexpr double UNSEEN_M = 120, CAMERA_NEAR_M = 25;  // out of view: farther than this from every player, or (our own camera) outside its view
constexpr double RELAX_AFTER_S = 90, FORCE_AFTER_S = 180;
constexpr double RELAX_NEAR_M = 30, RELAX_COS = 0.342;  // relaxed: seen within 30 m, or within 70 deg of their truck's heading
constexpr uint32_t LIGHT_BLINKERS = 0xc0;             // 0x40 left + 0x80 right (docs/09 phase 0): hazards = both

struct tracked {
    bool used, seen;
    void *vehicle;
    uint32_t id;
    double anchor[3], still_since, hazard_at, overlap_since;
    double last_pos[3], last_t;
    cleanup_status status;  // this tick's verdict (`traffic tags` shows it)
};
static tracked g_cars[MAX_CARS];
static bool g_enabled = true, g_active;
static double g_next_tick, g_last_now;
constexpr double ROOM_M = 200, ROOM_FRESH_S = 2;  // traffic_make_room: this far from every player
static int g_removed_stuck, g_removed_crashed, g_removed_overlap;

static tracked *track(const game_car &car, const double world[3], double now) {
    tracked *free_slot = nullptr;
    for (auto &t : g_cars) {
        if (t.used && t.vehicle == car.vehicle && t.id == car.id) return &t;
        if (!t.used && !free_slot) free_slot = &t;
    }
    if (!free_slot) return nullptr;
    memset(free_slot, 0, sizeof *free_slot);
    free_slot->used = true;
    free_slot->vehicle = car.vehicle;
    free_slot->id = car.id;
    memcpy(free_slot->anchor, world, sizeof free_slot->anchor);
    free_slot->still_since = now;
    free_slot->hazard_at = -1e9;
    free_slot->overlap_since = -1;
    memcpy(free_slot->last_pos, world, sizeof free_slot->last_pos);
    free_slot->last_t = now;
    return free_slot;
}

// The car's forward direction in the world (SCS: -Z is forward), x/z only
static void forward_xz(const game::placement_t &p, double out[2]) {
    double w = p.qw, x = p.qx, y = p.qy, z = p.qz;
    out[0] = -2.0 * (x * z + w * y);
    out[1] = -(1.0 - 2.0 * (x * x + y * y));
    double len = sqrt(out[0] * out[0] + out[1] * out[1]);
    if (len > 1e-6) out[0] /= len, out[1] /= len;
}
static bool ahead_of(const double car[3], const double fwd[2], const double other[3]) {
    double dx = other[0] - car[0], dz = other[2] - car[2];
    if (fabs(other[1] - car[1]) > 4) return false;  // another level (bridge)
    double along = dx * fwd[0] + dz * fwd[1], side = fabs(dx * fwd[1] - dz * fwd[0]);
    return along > 0.5 && along < QUEUE_AHEAD && side < QUEUE_SIDE;
}

// ---- who can see a spot ----
struct viewers {
    double players[65][3];
    double heading[65][2];  // the truck's forward (x, z); the last entry (us) has none: our camera is known
    int count;
    bool have_camera;
    camera_view camera;
};
static viewers g_viewers;  // as of the last tick
static void gather_viewers(const ot_state *s, viewers *v) {
    v->count = 0;
    uint16_t ids[64];
    int n = net::remotes(ids, 64);
    for (int i = 0; i < n; i++) {
        net::pose pose;
        if (!net::sample(ids[i], s->time_s, &pose)) continue;
        memcpy(v->players[v->count], pose.pos, sizeof v->players[0]);
        double w = pose.q[0], x = pose.q[1], y = pose.q[2], z = pose.q[3];  // forward = q * (0, 0, -1)
        double fx = -2.0 * (x * z + w * y), fz = -(1.0 - 2.0 * (x * x + y * y)), len = sqrt(fx * fx + fz * fz);
        v->heading[v->count][0] = len > 1e-6 ? fx / len : 0;
        v->heading[v->count][1] = len > 1e-6 ? fz / len : 0;
        v->count++;
    }
    v->players[v->count][0] = s->x, v->players[v->count][1] = s->y, v->players[v->count][2] = s->z;
    v->count++;
    v->have_camera = camera_get(&v->camera);
}
static bool in_camera(const camera_view &c, const double p[3]) {
    double d[3] = {p[0] - c.pos[0], p[1] - c.pos[1], p[2] - c.pos[2]};
    double depth = d[0] * c.forward[0] + d[1] * c.forward[1] + d[2] * c.forward[2];
    if (depth < -8) return false;  // behind (a long truck's end can still reach in)
    double x = fabs(d[0] * c.right[0] + d[1] * c.right[1] + d[2] * c.right[2]);
    double y = fabs(d[0] * c.up[0] + d[1] * c.up[1] + d[2] * c.up[2]);
    double margin = 12;  // half a long vehicle
    return x < c.tan_h * fmax(depth, 0.0) + margin && y < c.tan_v * fmax(depth, 0.0) + margin;
}
static bool unseen(const viewers &v, const double p[3], bool relaxed) {
    for (int i = 0; i < v.count; i++) {
        double dx = p[0] - v.players[i][0], dy = p[1] - v.players[i][1], dz = p[2] - v.players[i][2];
        double dist_sq = dx * dx + dy * dy + dz * dz;
        if (dist_sq < UNSEEN_M * UNSEEN_M) {
            bool me = i == v.count - 1;
            if (!me && relaxed) {  // ahead of their truck, or very close = seen
                double flat = sqrt(dx * dx + dz * dz);
                if (dist_sq < RELAX_NEAR_M * RELAX_NEAR_M ||
                    (flat > 1e-6 && (dx * v.heading[i][0] + dz * v.heading[i][1]) / flat > RELAX_COS))
                    return false;
                continue;
            }
            if (!me || !v.have_camera) return false;  // another player: no camera known, near = seen
            double cx = p[0] - v.camera.pos[0], cy = p[1] - v.camera.pos[1], cz = p[2] - v.camera.pos[2];
            if (cx * cx + cy * cy + cz * cz < CAMERA_NEAR_M * CAMERA_NEAR_M || in_camera(v.camera, p)) return false;
        }
    }
    return true;
}

static void remove_car(const game_car &car, const double w[3], const char *why, double how_long, const char *stage, int *counter) {
    if (!traffic_own_despawn(car.vehicle)) return;
    (*counter)++;
    g_host->log("[traffic] cleanup: removed our car %u (%p, type %d) at (%.1f, %.1f, %.1f): %s for %.0f s; %s", car.id, car.vehicle,
                car.type, w[0], w[1], w[2], why, how_long, stage);
}

void traffic_cleanup_frame(const ot_state *s, bool active) {
    g_active = active;
    if (!active) {
        memset(g_cars, 0, sizeof g_cars);
        return;
    }
    double now = s->time_s;
    if (s->paused || now < g_next_tick) return;
    g_next_tick = now + TICK_S;
    g_last_now = now;

    static game_car cars[MAX_CARS];
    static double world[MAX_CARS][3];
    int count = traffic_read_cars(cars, MAX_CARS);
    if (count < 0) {
        memset(g_cars, 0, sizeof g_cars);
        return;
    }
    static uint16_t owners[256];
    static double remote_pos[256][3];
    int remote_count = traffic_recv_positions(owners, remote_pos, 256);
    uint16_t me = net::my_id();
    viewers &v = g_viewers;
    gather_viewers(s, &v);

    for (auto &t : g_cars) t.seen = false;
    for (int i = 0; i < count; i++) traffic_car_world(cars[i], world[i]);
    bool done = false;  // one removal per tick
    for (int i = 0; i < count; i++) {
        const game_car &car = cars[i];
        if (car.mode != 0) continue;  // only cars our own AI drives
        tracked *t = track(car, world[i], now);
        if (!t) continue;
        t->seen = true;
        const double *w = world[i];
        cleanup_status &st = t->status;
        double vx = w[0] - t->last_pos[0], vy = w[1] - t->last_pos[1], vz = w[2] - t->last_pos[2], dt = now - t->last_t;
        st.speed = dt > 0.05 ? (float)(sqrt(vx * vx + vy * vy + vz * vz) / dt) : 0.0f;
        memcpy(t->last_pos, w, sizeof t->last_pos);
        t->last_t = now;
        double mx = w[0] - t->anchor[0], my = w[1] - t->anchor[1], mz = w[2] - t->anchor[2];
        if (mx * mx + my * my + mz * mz > STILL_M * STILL_M) {
            memcpy(t->anchor, w, sizeof t->anchor);
            t->still_since = now;
        }
        double up_y = 1.0 - 2.0 * (car.place.qx * car.place.qx + car.place.qz * car.place.qz);  // < 0.7: over ~45 deg tilted
        if ((car.lights & LIGHT_BLINKERS) == LIGHT_BLINKERS || up_y < 0.7) t->hazard_at = now;
        bool overlap = false;
        st.overlap_owner = 0;
        for (int k = 0; k < remote_count && !overlap; k++) {
            if (owners[k] >= me) continue;  // the higher id gives way: only cars of lower ids count against ours
            double dx = remote_pos[k][0] - w[0], dy = remote_pos[k][1] - w[1], dz = remote_pos[k][2] - w[2];
            overlap = dx * dx + dy * dy + dz * dz < OVERLAP_M * OVERLAP_M;
            if (overlap) st.overlap_owner = owners[k];
        }
        if (!overlap) t->overlap_since = -1;
        else if (t->overlap_since < 0) t->overlap_since = now;

        // The verdict: which rule's clock runs, and how long is left
        double still = now - t->still_since;
        st.still = (float)still;
        st.crashed = t->hazard_at >= now - HAZARD_HOLD_S;
        if (t->overlap_since >= 0) {
            st.rule = CR_OVERLAP, st.left = (float)(OVERLAP_S - (now - t->overlap_since));
        } else if (st.crashed && still > STILL_M) {
            st.rule = CR_CRASHED, st.left = (float)(CRASHED_S - still);
        } else if (still >= 5) {
            double fwd[2];
            forward_xz(car.place, fwd);
            bool blocked_by_car = false;
            for (int k = 0; k < count && !blocked_by_car; k++) blocked_by_car = k != i && ahead_of(w, fwd, world[k]);
            for (int k = 0; k < remote_count && !blocked_by_car; k++) blocked_by_car = ahead_of(w, fwd, remote_pos[k]);
            st.rule = blocked_by_car ? CR_QUEUED : CR_STUCK, st.left = blocked_by_car ? 0.0f : (float)(STUCK_S - still);
        } else {
            st.rule = CR_MOVING, st.left = 0;
        }
        bool due = (st.rule == CR_OVERLAP || st.rule == CR_CRASHED || st.rule == CR_STUCK) && st.left <= 0;
        double past = due ? -st.left : 0;
        st.stage = !due ? CS_WAIT : past >= FORCE_AFTER_S ? CS_FORCE : past >= RELAX_AFTER_S ? CS_RELAXED : CS_STRICT;
        st.seen = !unseen(v, w, st.stage == CS_RELAXED);
        st.force_in = due ? (float)(FORCE_AFTER_S - past) : 0.0f;
        if (!due || (st.seen && st.stage != CS_FORCE) || done || !g_enabled) continue;
        static const char *const WHY[] = {"", "", "head of a queue, still", "crashed (hazards or tilted) and still",
                                          "inside another player's car"};
        static int *const COUNTER[] = {nullptr, nullptr, &g_removed_stuck, &g_removed_crashed, &g_removed_overlap};
        static const char *const STAGE[] = {"", "out of view", "out of view (relaxed: not ahead of any player)", "FORCED, in view"};
        remove_car(car, w, WHY[st.rule], st.rule == CR_OVERLAP ? now - t->overlap_since : still, STAGE[st.stage], COUNTER[st.rule]);
        t->used = false;
        done = true;
    }
    for (auto &t : g_cars)
        if (t.used && !t.seen) t.used = false;
}

static double nearest_player(const double p[3]) {
    double best = 1e18;
    for (int i = 0; i < g_viewers.count; i++) best = fmin(best, hypot(p[0] - g_viewers.players[i][0], p[2] - g_viewers.players[i][2]));
    return best;
}
bool traffic_make_room(const double incoming[3], double now) {
    if (!g_active || !g_viewers.count || fabs(now - g_last_now) > ROOM_FRESH_S) return false;  // who is where isn't known
    static game_car cars[MAX_CARS];
    int count = traffic_read_cars(cars, MAX_CARS), best = -1;
    double best_dist = fmax(ROOM_M, nearest_player(incoming));
    for (int i = 0; i < count; i++) {
        double w[3];
        traffic_car_world(cars[i], w);
        double dist = nearest_player(w);
        if (cars[i].mode == 0 && dist > best_dist) best = i, best_dist = dist;
    }
    if (best < 0 || !traffic_own_despawn(cars[best].vehicle)) return false;
    g_host->log("[traffic] handover: removed our car %u (%.0f m from every player) to make room, %d before", cars[best].id, best_dist, count);
    return true;
}

bool traffic_cleanup_status(void *vehicle, uint32_t id, cleanup_status *out) {
    if (!g_active) return false;
    for (const auto &t : g_cars)
        if (t.used && t.vehicle == vehicle && t.id == id) {
            *out = t.status;
            out->enabled = g_enabled;
            return true;
        }
    return false;
}

void traffic_cleanup_cmd(const char *args) {
    while (*args == ' ') args++;
    if (!strcmp(args, "on") || !strcmp(args, "off")) {
        g_enabled = !strcmp(args, "on");
        memset(g_cars, 0, sizeof g_cars);
    }
    int tracked_count = 0, still = 0, longest = 0;
    for (const auto &t : g_cars) {
        if (!t.used) continue;
        tracked_count++;
        double for_s = g_last_now - t.still_since;
        if (for_s > 10) still++, longest = (int)fmax(longest, for_s);
    }
    g_host->log("[traffic] cleanup %s: removed %d stuck (queue head still %.0f s), %d crashed (%.0f s), %d overlapping (%.0f s); "
                "tracking %d cars, %d still > 10 s (longest ~%d s); unseen = > %.0f m from every player or off our camera",
                g_enabled ? "on" : "off", g_removed_stuck, STUCK_S, g_removed_crashed, CRASHED_S, g_removed_overlap, OVERLAP_S,
                tracked_count, still, longest, UNSEEN_M);
}

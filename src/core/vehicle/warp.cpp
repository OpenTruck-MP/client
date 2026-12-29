// Player teleport: "move [m]", "tp <user>", "users" (warp.h, docs/03 "Player teleport").
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "warp.h"
#include "../game.h"
#include "../quat.h"
#include "../net/net.h"
#include "../world/props.h"
#include "../net/chat.h"
#include "../ui/ui.h"

using namespace game;

static const ot_host *g_host;

// ---- game (1.61.3.1) ----
// The console `teleport` (0x1405c9880) checks the player slot (game_ctrl+0x31b0, alive bit 31 of +0x08), builds a placement_t
// and calls FN_ACTOR_TELEPORT(slot, &placement, 0, 0, u8 0) -> bool (it logs "[actor] Teleported from ... to ..." and moves the
// coupled trailer, game_ctrl+0x31b0 -> +0xc8, with the truck), then FN_AFTER_TELEPORT(game_ctrl, 1, &u64 0, 0).
constexpr uint64_t FN_ACTOR_TELEPORT = 0x1405df3e0, FN_AFTER_TELEPORT = 0x1404cfdc0;

void warp_init(const ot_host *host) { g_host = host; }

static placement_t make_place(const double pos[3], const float q[4]) {
    placement_t place = {};
    place.sx = (int16_t)floor(pos[0] / 512.0 + 0.5);
    place.sz = (int16_t)floor(pos[2] / 512.0 + 0.5);
    place.x = (float)(pos[0] - place.sx * 512.0);
    place.y = (float)pos[1];
    place.z = (float)(pos[2] - place.sz * 512.0);
    place.qw = q[0];
    place.qx = q[1];
    place.qy = q[2];
    place.qz = q[3];
    return place;
}

// q = tilt(up -> normal) * yaw(heading): the truck stands on the surface with that normal, facing that heading.
static void ground_quat(double heading_rad, const float normal[3], float q[4]) {
    double nx = normal[0], ny = normal[1], nz = normal[2], len = sqrt(nx * nx + ny * ny + nz * nz);
    double yaw_q[4] = {cos(heading_rad / 2), 0, sin(heading_rad / 2), 0}, tilt_q[4] = {1, 0, 0, 0};
    if (len > 1e-6 && ny / len > 0.7) {  // steeper than ~45 deg: a wall or a bad normal, stay level
        nx /= len;
        ny /= len;
        nz /= len;
        double axis_x = nz, axis_z = -nx, axis_len = sqrt(axis_x * axis_x + axis_z * axis_z);  // up x n
        if (axis_len > 1e-9) {
            double angle = acos(fmin(1.0, ny)), s = sin(angle / 2) / axis_len;
            tilt_q[0] = cos(angle / 2);
            tilt_q[1] = axis_x * s;
            tilt_q[3] = axis_z * s;
        }
    }
    q[0] = (float)(tilt_q[0] * yaw_q[0] - tilt_q[1] * yaw_q[1] - tilt_q[2] * yaw_q[2] - tilt_q[3] * yaw_q[3]);
    q[1] = (float)(tilt_q[0] * yaw_q[1] + tilt_q[1] * yaw_q[0] + tilt_q[2] * yaw_q[3] - tilt_q[3] * yaw_q[2]);
    q[2] = (float)(tilt_q[0] * yaw_q[2] - tilt_q[1] * yaw_q[3] + tilt_q[2] * yaw_q[0] + tilt_q[3] * yaw_q[1]);
    q[3] = (float)(tilt_q[0] * yaw_q[3] + tilt_q[1] * yaw_q[2] - tilt_q[2] * yaw_q[1] + tilt_q[3] * yaw_q[0]);
}

static bool local_place(placement_t *out) {
    void *truck = local_truck();
    if (!truck) {
        g_host->log("[warp] no local truck (load a profile first)");
        return false;
    }
    memset(out, 0, sizeof *out);
    if (!vcall<bool>(truck, V_GET_PLACEMENT, out)) {
        g_host->log("[warp] get_placement returned false");
        return false;
    }
    return true;
}

// The surface at (x, z) nearest to height y, above or below: every surface in the column from y+500 down to y-500 (cast down,
// then again from under each hit: bridge deck, road under it, terrain, ...), and the one closest to y wins. False only when the
// column has no collision at all (physics not streamed in there yet).
static bool ground_at(double x, double y, double z, double *ground_y, float normal[3]) {
    const double top = y + 500, bottom = y - 500;
    double start = top, best = 0, hit_y;
    float hit_normal[3];
    bool found = false;
    for (int i = 0; i < 32 && start > bottom; i++) {
        double from[3] = {x, start, z};
        if (!props_ground(from, start - bottom, &hit_y, hit_normal)) break;
        if (!found || fabs(hit_y - y) < fabs(best - y)) {
            best = hit_y;
            memcpy(normal, hit_normal, sizeof hit_normal);
            found = true;
        }
        start = fmin(hit_y, start - 0.3) - 0.5;  // under this surface (a ray starting inside a solid can hit at its own start)
    }
    if (found) *ground_y = best;
    return found;
}

// How high the truck's origin sits above the ground under it (so the target gets the same clearance).
static double ride_height(const placement_t &local) {
    double ground_y;
    float normal[3];
    double from[3] = {world_x(local), local.y + 3.0, world_z(local)};
    if (!props_ground(from, 10, &ground_y, normal)) return 0.0;
    double height = local.y - ground_y;
    return height < -0.5 ? -0.5 : height > 2.0 ? 2.0 : height;
}

static bool teleport(const double pos[3], const float q[4], const char *what) {
    uint8_t *ctrl = (uint8_t *)game_ctrl();
    uint8_t *slot = ctrl ? field<uint8_t *>(ctrl, CTRL_LOCAL_SLOT) : nullptr;
    if (!slot || !(field<uint32_t>(slot, UNIT_REFWORD) >> 31)) {  // alive bit (REF_ALIVE)
        g_host->log("[warp] %s: no live player (game_ctrl %p, slot %p)", what, ctrl, slot);
        return false;
    }
    placement_t place = make_place(pos, q);
    bool ok = false;
    __try {
        ok = game_fn<bool(void *, const placement_t *, uint8_t, uint8_t, uint8_t)>(FN_ACTOR_TELEPORT)(slot, &place, 0, 0, 0);
        uint64_t zero = 0;
        game_fn<void(void *, uint32_t, uint64_t *, uint64_t)>(FN_AFTER_TELEPORT)(ctrl, 1, &zero, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[warp] %s: the game's teleport faulted", what);
        return false;
    }
    g_host->log("[warp] %s: to (%.2f, %.2f, %.2f) heading %.0f deg%s", what, pos[0], pos[1], pos[2], quat_heading(q) * 57.29578,
                ok ? "" : " (the game's teleport returned false)");
    return true;
}

static void jump_now(const char *args) {
    double metres = 10;
    if (args && *args && sscanf(args, "%lf", &metres) != 1) {
        g_host->log("[warp] usage: move [metres]");
        return;
    }
    if (fabs(metres) > 5000) {
        g_host->log("[warp] move: %.0f m is too far (max 5000)", metres);
        return;
    }
    placement_t local;
    if (!local_place(&local)) return;
    float local_q[4] = {local.qw, local.qx, local.qy, local.qz};
    double heading_rad = quat_heading(local_q);
    double x = world_x(local) - sin(heading_rad) * metres, z = world_z(local) - cos(heading_rad) * metres;  // flat; the ray finds y
    double ground_y = local.y - ride_height(local);  // no collision there: keep our own ground height
    float normal[3] = {0, 1, 0};
    if (!ground_at(x, ground_y, z, &ground_y, normal))
        g_host->log("[warp] move %.1f: no collision loaded there; keeping the current height", metres);
    double pos[3] = {x, ground_y + ride_height(local) + 0.05, z};
    float q[4];
    ground_quat(heading_rad, normal, q);
    char what[48];
    snprintf(what, sizeof what, "move %.1f m", metres);
    teleport(pos, q, what);
}

// <user>: a roster id, else a name (exact, case-insensitive), else a unique part of one. 0 = none (logged).
static uint16_t find_user(const char *want) {
    uint16_t ids[256];
    int count = net::remotes(ids, 256);
    char *end;
    unsigned long id = strtoul(want, &end, 10);
    if (*end == 0 && end != want) {
        if (net::has_remote((uint16_t)id)) return (uint16_t)id;
        g_host->log("[warp] no player with id %lu (see: users)", id);
        return 0;
    }
    for (int i = 0; i < count; i++)
        if (!_stricmp(net::remote_name(ids[i]), want)) return ids[i];
    uint16_t hit = 0;
    int hits = 0;
    char want_lower[64];
    strncpy(want_lower, want, sizeof want_lower - 1);
    want_lower[sizeof want_lower - 1] = 0;
    _strlwr(want_lower);
    for (int i = 0; i < count; i++) {
        char name_lower[64];
        strncpy(name_lower, net::remote_name(ids[i]), sizeof name_lower - 1);
        name_lower[sizeof name_lower - 1] = 0;
        _strlwr(name_lower);
        if (strstr(name_lower, want_lower)) {
            hit = ids[i];
            hits++;
        }
    }
    if (hits == 1) return hit;
    g_host->log(hits ? "[warp] '%s' matches %d players; use the id (see: users)" : "[warp] no player matches '%s' (see: users)",
                want, hits);
    return 0;
}

// `tp` ground (2026-10-20): our game has no collision at a far target yet, so the ground there comes from the game of the player
// nearest it, normally the target itself (RAY_ASK, docs/18 "Raycast"; a ray from TP_RAY_UP above their truck height, so a bridge
// overhead isn't hit). No answer within TP_ASK_S (an older server) or a miss: our own ray, then their truck height. An answer
// more than TP_RAY_TRUST m from their height (e.g. the ground under a bridge) isn't used.
constexpr double TP_SIDE = 4.5, TP_ASK_S = 1.0, TP_RESEND_S = 0.35, TP_RAY_UP = 4, TP_RAY_TRUST = 3;
constexpr float TP_RAY_LEN = 50;
struct tp_pending {
    bool on;
    uint16_t player;
    double x, z, their_y, heading_rad, ride, asked_at, resent_at;
    double settle_at;  // 0 = never blocked; -1 = blocked now; else run no earlier than this
    uint32_t req;
};
static tp_pending g_tp;
// Re-snap: after a tp placed without a ground hit of our own, our ray under the truck keeps trying for RESNAP_S; once our
// collision is there and the truck is more than RESNAP_OFF m off it (in the ground or floating), one teleport puts it on it.
constexpr double RESNAP_S = 10, RESNAP_EVERY_S = 0.25, RESNAP_OFF = 0.3, RESNAP_MAX_SPEED = 2;
static struct {
    bool on;
    double until, next, ride;
} g_resnap;

static void tp_place(const tp_pending &tp, double ground_y, const float normal[3], bool our_ground, const char *source) {
    double pos[3] = {tp.x, ground_y + tp.ride + 0.05, tp.z};
    float q[4];
    ground_quat(tp.heading_rad, normal, q);
    char what[96];
    snprintf(what, sizeof what, "tp next to %u '%s' (ground: %s)", tp.player, net::remote_name(tp.player), source);
    if (!teleport(pos, q, what) || our_ground) return;
    g_resnap.on = true;  // the caller sets the time window
    g_resnap.ride = tp.ride;
}

static void tp_finish(const ot_state *s, int status, double their_ground, const float their_normal[3]) {
    tp_pending tp = g_tp;
    g_tp.on = false;
    if (status == 1 && fabs(their_ground - tp.their_y) <= TP_RAY_TRUST) {
        tp_place(tp, their_ground, their_normal, false, "their game's ray");
    } else {
        if (status == 1) g_host->log("[warp] tp: their ray hit %.1f m off their truck height; not used", their_ground - tp.their_y);
        double ground_y = tp.their_y;
        float normal[3] = {0, 1, 0};
        bool hit = ground_at(tp.x, tp.their_y, tp.z, &ground_y, normal);
        if (!hit) tp.ride = 0;  // their truck height is already the road's (placement y = ground)
        tp_place(tp, ground_y, normal, hit,
                 hit ? "our ray" : status == otp::RAY_FAILED ? "their height; nobody answered the ray" : status == 0 ? "their height; their ray missed" : "their height; no answer");
    }
    g_resnap.until = s->time_s + RESNAP_S;
    g_resnap.next = s->time_s + RESNAP_EVERY_S;
}

// "at <x> <y> <z> [heading deg]": a world point; no server needed. y only has to be near the ground (the ray or the re-snap finds it).
static bool parse_at(const char *args, double pos[3], double *heading_deg, bool *have_heading) {
    if (strncmp(args, "at ", 3)) return false;
    int count = sscanf(args + 3, "%lf %lf %lf %lf", &pos[0], &pos[1], &pos[2], heading_deg);
    *have_heading = count == 4;
    return count >= 3 && fabs(pos[0]) < 1e6 && fabs(pos[1]) < 2000 && fabs(pos[2]) < 1e6;
}
static void tp_at_now(const double at[3], const double *heading_deg, const ot_state *s) {
    placement_t local;
    if (!local_place(&local)) return;
    float local_q[4] = {local.qw, local.qx, local.qy, local.qz}, q[4], normal[3] = {0, 1, 0};
    double heading_rad = heading_deg ? *heading_deg / 57.29578 : quat_heading(local_q), ride = ride_height(local), ground_y = at[1];
    bool hit = ground_at(at[0], at[1], at[2], &ground_y, normal);
    double pos[3] = {at[0], ground_y + ride + 0.05, at[2]};
    ground_quat(heading_rad, normal, q);
    g_tp.on = false;
    if (!teleport(pos, q, hit ? "tp at (ground: our ray)" : "tp at (ground: not loaded, given height)")) return;
    g_resnap.on = !hit;
    g_resnap.ride = ride;
    g_resnap.until = s->time_s + RESNAP_S;
    g_resnap.next = s->time_s + RESNAP_EVERY_S;
}

static void tp_now(const char *args, const ot_state *s) {
    double at[3], heading_deg;
    bool have_heading;
    if (parse_at(args, at, &heading_deg, &have_heading)) {
        tp_at_now(at, have_heading ? &heading_deg : nullptr, s);
        return;
    }
    if (!net::my_id()) {
        g_host->log("[warp] tp: not on a server");
        return;
    }
    uint16_t player = find_user(args);
    if (!player) return;
    net::pose remote;
    if (!net::sample(player, s->time_s, &remote)) {
        g_host->log("[warp] tp: no position from %s yet", net::remote_name(player));
        return;
    }
    placement_t local;
    if (!local_place(&local)) return;
    tp_pending tp = {};
    tp.on = true;
    tp.player = player;
    tp.heading_rad = quat_heading(remote.q);
    // left of their centre line, a lane over, clear of their mirrors: left = -right, right = (cos a, 0, -sin a)
    tp.x = remote.pos[0] - cos(tp.heading_rad) * TP_SIDE;
    tp.z = remote.pos[2] + sin(tp.heading_rad) * TP_SIDE;
    tp.their_y = remote.pos[1];
    tp.ride = ride_height(local);
    tp.asked_at = tp.resent_at = s->time_s;
    g_resnap.on = false;
    g_tp = tp;
    if (!net::ray_ask(&g_tp.req, tp.x, tp.their_y + TP_RAY_UP, tp.z, TP_RAY_LEN)) {
        float up[3] = {0, 1, 0};
        tp_finish(s, -1, 0, up);
        return;
    }
    g_host->log("[warp] tp: asking %s's game for the ground there (req %u)", net::remote_name(player), g_tp.req);
}

static bool blocked(const ot_state *s, const char **why);
constexpr double TP_BLOCKED_MAX_S = 60, SETTLE_S = 0.5;
static void tp_tick(const ot_state *s) {
    if (!g_tp.on) return;
    const char *why;
    if (blocked(s, &why)) {  // F2 / pause came back while the answer was on its way: the teleport waits too (see "Waiting jumps")
        g_tp.settle_at = -1;
        if (s->time_s - g_tp.asked_at > TP_BLOCKED_MAX_S) {
            g_tp.on = false;
            g_host->log("[warp] tp dropped: %s for %.0f s", why, TP_BLOCKED_MAX_S);
        }
        return;
    }
    if (g_tp.settle_at < 0) g_tp.settle_at = s->time_s + SETTLE_S;  // settle after a block, like a waiting jump
    if (s->time_s < g_tp.settle_at) return;
    int status;
    double y;
    float normal[3];
    bool answered = net::ray_answer(g_tp.req, &status, &y, normal);
    if (!answered && s->time_s - g_tp.asked_at < TP_ASK_S) {
        if (s->time_s - g_tp.resent_at >= TP_RESEND_S) {
            g_tp.resent_at = s->time_s;
            net::ray_ask(&g_tp.req, g_tp.x, g_tp.their_y + TP_RAY_UP, g_tp.z, TP_RAY_LEN);
        }
        return;
    }
    if (answered) g_host->log("[warp] tp: ray answer %d (y %.2f) after %.0f ms", status, y, (s->time_s - g_tp.asked_at) * 1000);
    else g_host->log("[warp] tp: no ray answer in %.0f ms (an older server?)", TP_ASK_S * 1000);
    if (!answered) {
        normal[0] = normal[2] = 0;
        normal[1] = 1;
    }
    tp_finish(s, answered ? status : -1, y, normal);
}

static void resnap_tick(const ot_state *s) {
    if (!g_resnap.on) return;
    if (s->paused || ui_is_open()) {  // the load after a long jump pauses the game: the window counts unpaused time only
        g_resnap.until = s->time_s + RESNAP_S;
        return;
    }
    if (s->time_s < g_resnap.next) return;
    g_resnap.next = s->time_s + RESNAP_EVERY_S;
    if (s->time_s > g_resnap.until) {
        g_resnap.on = false;
        g_host->log("[warp] re-snap: no ground of ours under the truck after %.0f s; left as it is", RESNAP_S);
        return;
    }
    if (fabs(s->speed) > RESNAP_MAX_SPEED) return;
    placement_t local;
    if (!local_truck() || !vcall<bool>(local_truck(), V_GET_PLACEMENT, &local)) return;
    double ground_y;
    float normal[3];
    if (!ground_at(world_x(local), local.y, world_z(local), &ground_y, normal)) return;
    g_resnap.on = false;
    double want = ground_y + g_resnap.ride + 0.05, off = local.y - want;
    if (fabs(off) <= RESNAP_OFF) {
        g_host->log("[warp] re-snap: ground under the truck is there and it sits on it (%.2f m)", off);
        return;
    }
    float local_q[4] = {local.qw, local.qx, local.qy, local.qz}, q[4];
    ground_quat(quat_heading(local_q), normal, q);
    double pos[3] = {world_x(local), want, world_z(local)};
    char what[64];
    snprintf(what, sizeof what, "re-snap (was %.2f m %s the ground)", fabs(off), off < 0 ? "under" : "above");
    teleport(pos, q, what);
}

// Waiting jumps (Bugs.md "`tp` crashes / hangs the game", 2026-10-19): the game's teleport run while the game was paused (pause
// menu) hung it, and one run with F2 open crashed it in the traffic update on unpause. F2 is where `tp` is typed, so a jump asked
// for while paused or with the UI (F2 / chat) open waits: it runs once both have been off for SETTLE_S, or is dropped after
// WAIT_S. A new `tp`/`move` replaces a waiting one; `tp cancel` drops it.
constexpr double WAIT_S = 60;
static char g_wait_line[96];  // "tp <user>" or "move <m>", empty = none
static double g_wait_until, g_clear_since = -1;

static bool blocked(const ot_state *s, const char **why) {
    *why = s->paused ? "the game is paused" : ui_is_open() ? "F2 / chat is open" : nullptr;
    return *why != nullptr;
}
static void wait_for_clear(const char *line, const char *why, const ot_state *s) {
    snprintf(g_wait_line, sizeof g_wait_line, "%s", line);
    g_wait_until = s->time_s + WAIT_S;
    g_clear_since = -1;
    char note[160];
    snprintf(note, sizeof note, "%s waits: %s. It runs when you close F2 and unpause (teleporting in a menu can crash the game).",
             line, why);
    g_host->log("[warp] %s", note);
    chat::note(note);
}
static bool too_soon(const char *line, const ot_state *s) {
    const char *why;
    if (!blocked(s, &why)) return false;
    wait_for_clear(line, why, s);
    return true;
}

void warp_tick(const ot_state *s) {
    tp_tick(s);
    resnap_tick(s);
    if (!g_wait_line[0]) return;
    const char *why;
    if (s->time_s > g_wait_until) {
        char note[160];
        snprintf(note, sizeof note, "%s dropped: still paused or F2 open after %.0f s.", g_wait_line, WAIT_S);
        g_host->log("[warp] %s", note);
        chat::note(note);
        g_wait_line[0] = 0;
        return;
    }
    if (blocked(s, &why)) {
        g_clear_since = -1;
        return;
    }
    if (g_clear_since < 0) g_clear_since = s->time_s;
    if (s->time_s - g_clear_since < SETTLE_S) return;
    char line[sizeof g_wait_line];
    memcpy(line, g_wait_line, sizeof line);
    g_wait_line[0] = 0;
    g_host->log("[warp] running the waiting `%s`", line);
    if (!strncmp(line, "tp ", 3)) tp_now(line + 3, s);
    else jump_now(line + 4);
}

void warp_jump(const char *args, const ot_state *s) {
    char line[sizeof g_wait_line];
    snprintf(line, sizeof line, "move%s%s", args && *args ? " " : "", args ? args : "");
    if (!too_soon(line, s)) jump_now(args);
}

void warp_tp(const char *args, const ot_state *s) {
    while (*args == ' ') args++;
    if (!*args) {
        g_host->log("[warp] usage: tp <id|name> | tp at <x> <y> <z> [heading] | tp cancel (ids: users)");
        return;
    }
    if (!strcmp(args, "cancel")) {
        if (g_wait_line[0]) g_host->log("[warp] `%s` cancelled", g_wait_line);
        else if (g_tp.on) g_host->log("[warp] tp waiting for the ground ray cancelled");
        else g_host->log("[warp] nothing waiting");
        g_wait_line[0] = 0;
        g_tp.on = false;
        return;
    }
    double at[3], heading_deg;
    bool have_heading, to_point = parse_at(args, at, &heading_deg, &have_heading);
    if (!to_point && !net::my_id()) {
        g_host->log("[warp] tp: not on a server");
        return;
    }
    if (!to_point && !find_user(args)) return;  // a typo is refused now, not after the wait
    char line[sizeof g_wait_line];
    snprintf(line, sizeof line, "tp %s", args);
    if (!too_soon(line, s)) tp_now(args, s);
}

void warp_users(const ot_state *s) {
    if (!net::my_id()) {
        g_host->log("[warp] users: not on a server");
        return;
    }
    net::persist me;
    g_host->log("[warp] you: id %u '%s'", net::my_id(), net::get_persist(&me) ? me.name : "?");
    uint16_t ids[256];
    int count = net::remotes(ids, 256);
    placement_t local;
    bool have_me = local_truck() && vcall<bool>(local_truck(), V_GET_PLACEMENT, &local);
    for (int i = 0; i < count; i++) {
        const char *role = "";
        uint32_t role_rgb, name_rgb;
        net::remote_role(ids[i], &role, &role_rgb, &name_rgb);
        net::pose remote;
        char where[32] = "no position yet";
        if (net::sample(ids[i], s->time_s, &remote)) {
            if (have_me) snprintf(where, sizeof where, "%.0f m away", hypot(remote.pos[0] - world_x(local), remote.pos[2] - world_z(local)));
            else snprintf(where, sizeof where, "at (%.0f, %.0f)", remote.pos[0], remote.pos[2]);
        }
        g_host->log("[warp]   %3u  %-24s %s%s%s", ids[i], net::remote_name(ids[i]), where, role && *role ? "  role " : "",
                    role ? role : "");
    }
    g_host->log("[warp] %d other player(s); tp <id|name> moves you next to one", count);
}

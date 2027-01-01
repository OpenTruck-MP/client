// AI traffic, receiving side (docs/09 phase 1 step 3): the traffic owner's cars by (owner, car), and the nearest of them drawn,
// driven by keyframes played back on the owner's clock (traffic_play.h): real AI cars spawned from the owner's spawn spec through the game's
// convoy ai_vehicle path (traffic_ai.cpp pool). `traffic draw on|off` (default on; nothing arrives unless the owner has
// `traffic net on`). (The older rv path, remote vehicles built from the car's 3 accessory paths, crashed and was removed.)
// Game thread.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "traffic.h"
#include "traffic_cars.h"
#include "traffic_play.h"
#include "../core_internal.h"

using namespace game;

constexpr double DRAW_RANGE = 400, DROP_RANGE = 450;  // metres from our truck (hysteresis)
constexpr double SWAP_MARGIN = 100;     // slots full: a car this much nearer than the farthest drawn one takes its slot
constexpr double MIN_GAP = 10;          // never spawn one within this of our truck (it would start inside us)
constexpr double TIMEOUT_S = 5, RETRY_S = 10;
constexpr double LANE_MAX_AGE_MS = 1500;  // handover: the owner's lane report must be this fresh
constexpr double TRAILER_WAIT_S = 3;      // a car with a trailer chain waits this long for its trailer poses, then spawns without
constexpr double RENAME_HOLD_S = 2;       // a renamed car whose new owner's clock we don't know yet holds its pose this long
constexpr int MAX_TRAFFIC_TRAILERS_DRAWN = 3;

struct remote_car {
    bool used;
    uint16_t owner;
    uint32_t car;
    uint8_t type;
    int path_count;
    char paths[8 * 161];  // NUL-separated (informational: `traffic remote`)
    tplay::track motion;  // the car on its owner's clock; each key's tag = the lamps
    float speed;          // m/s, the newest as sent
    double last_receive;
    int ai;               // traffic_ai pool slot drawing it, or -1
    bool has_spec;        // the owner sent the game's spawn spec (chain, variant, seed)
    char chain[128];
    int8_t chain_state;   // 0 not checked yet, 1 names a traffic_vehicle here, -1 doesn't (never spawned; chain_known)
    uint16_t variant;
    uint32_t seed;
    double next_try;      // a failed spawn retries after RETRY_S
    double dist;          // this frame, from our truck (1e18 = no state)
    bool have_pos;        // pos = this frame's sampled position (for the spawn gate, traffic_gate.cpp)
    double pos[3];
    bool have_lane;       // the owner's TRAFFIC_LANE (shared servers): where the car is on the road at owner time lane_t
    traffic_lane lane;
    float lane_dist;
    double lane_t;
    double hold_until;    // renamed (handover): keep the pool car without keys until then
    char trailer_chain[128];  // the owner's trailer chain ("" = none)
    bool has_body_off;        // TRAFFIC_CREATE's body offset (traffic_ai_set_body_offset)
    float body_off[3];
    uint64_t cargo;           // the trailer's cargo token (0 = none)
    int trailer_count;        // TRAFFIC_TRAILERS poses (`traffic aitrailers on`: drawn with the car)
    tplay::track trailers[MAX_TRAFFIC_TRAILERS_DRAWN];
    double created;
};
static remote_car g_cars[256];
static double g_now;
static uint64_t g_states_received, g_states_unknown;
static bool g_draw = true;
// One clock per owner (--traffic shared: several players send); a slot is reused after TIMEOUT_S without packets
static tplay::owner_clock g_clocks[32];
static tplay::owner_clock *clock_of(uint16_t owner) {
    for (auto &c : g_clocks)
        if (c.owner == owner) return &c;
    return nullptr;
}

static remote_car *find_car(uint16_t owner, uint32_t car) {
    for (auto &remote : g_cars)
        if (remote.used && remote.owner == owner && remote.car == car) return &remote;
    return nullptr;
}
static void forget_ai(remote_car &remote) {
    if (remote.ai < 0) return;
    traffic_ai_despawn(remote.ai);
    remote.ai = -1;
}
static void drop_car(remote_car &remote, const char *) {
    forget_ai(remote);
    remote.used = false;
}

static void on_create(uint16_t owner, const net::traffic_create_msg &msg) {
    remote_car *remote = find_car(owner, msg.car);
    bool fresh = !remote;
    if (!remote) {
        for (auto &slot : g_cars)
            if (!slot.used) {
                remote = &slot;
                break;
            }
        if (!remote) return;
        memset(remote, 0, sizeof *remote);
        remote->used = true;
        remote->owner = owner;
        remote->car = msg.car;
        remote->ai = -1;
        remote->dist = 1e18;
        remote->last_receive = g_now;
        remote->created = g_now;
    }
    remote->type = msg.type;
    remote->has_spec = msg.has_spec;
    if (msg.has_spec) {
        if (strcmp(remote->chain, msg.chain)) remote->chain_state = 0;
        strncpy(remote->chain, msg.chain, sizeof remote->chain - 1);
        remote->variant = msg.variant;
        remote->seed = msg.seed;
        remote->cargo = msg.cargo;
        strncpy(remote->trailer_chain, msg.trailer_chain, sizeof remote->trailer_chain - 1);
    }
    if (msg.has_body_off) {
        remote->has_body_off = true;
        memcpy(remote->body_off, msg.body_off, sizeof remote->body_off);
        if (remote->ai >= 0) traffic_ai_set_body_offset(remote->ai, remote->body_off);
    }
    remote->path_count = msg.count < 8 ? msg.count : 8;
    char *out = remote->paths;
    for (int i = 0; i < remote->path_count; i++) {
        size_t len = strnlen(msg.paths[i], 160);
        memcpy(out, msg.paths[i], len);
        out[len] = 0;
        out += len + 1;
    }
    if (fresh)
        g_host->log("[traffic] remote car %u from player %u: type %u, %d paths, %s; spec %s variant %u seed %08x", msg.car, owner,
                    msg.type, msg.count, msg.count ? msg.paths[0] : "", msg.has_spec ? msg.chain : "(none)", msg.variant, msg.seed);
}
static void forget_keys(uint16_t owner) {
    for (auto &remote : g_cars)
        if (remote.used && remote.owner == owner) {
            remote.motion.clear();
            for (auto &trailer : remote.trailers) trailer.clear();
            remote.trailer_count = 0;
        }
}
static void on_state(uint16_t owner, uint32_t time_ms, const net::traffic_car_msg *cars, int count) {
    tplay::owner_clock *clock = clock_of(owner);
    if (!clock) {
        for (auto &c : g_clocks)
            if (!c.owner || g_now - c.last > TIMEOUT_S) {
                clock = &c;
                break;
            }
        if (!clock) return;
        clock->start(owner, time_ms, g_now * 1000.0);
        forget_keys(owner);  // from an older clock, if any
    } else if (!clock->packet(time_ms, g_now * 1000.0)) {
        forget_keys(owner);
    }
    clock->last = g_now;
    for (int i = 0; i < count; i++) {
        remote_car *remote = find_car(owner, cars[i].car);
        if (!remote) {  // its create arrives with the owner's next resend
            g_states_unknown++;
            continue;
        }
        tplay::key key = {(double)time_ms, {}, {}, cars[i].lights};
        memcpy(key.pos, cars[i].pos, sizeof key.pos);
        memcpy(key.q, cars[i].q, sizeof key.q);
        if (!remote->motion.add(key, remote->ai >= 0 && clock->have_head, clock->head)) continue;
        remote->speed = cars[i].speed;
        remote->last_receive = g_now;
        g_states_received++;
    }
}
static void on_remove(uint16_t owner, const uint32_t *cars, int count, bool all) {
    int removed = 0;
    for (auto &remote : g_cars) {
        if (!remote.used || remote.owner != owner) continue;
        bool hit = all;
        for (int i = 0; !hit && i < count; i++) hit = cars[i] == remote.car;
        if (hit) {
            drop_car(remote, "traffic car removed");
            removed++;
        }
    }
    if (removed) g_host->log("[traffic] player %u removed %d car(s)%s", owner, removed, all ? " (all)" : "");
}

static placement_t place_of(const tplay::pose &p) {
    return from_world(p.pos[0], p.pos[1], p.pos[2], p.q[0], p.q[1], p.q[2], p.q[3]);
}
// The car's pose at owner time `t` (ms), `later` ms after this frame's
static bool sample(const remote_car &remote, double t, tplay::pose *out, double later = 0) { return remote.motion.at(t, out, later); }
// Its trailers' poses; their count, 0 = none known
static int sample_trailers(const remote_car &remote, double t, placement_t *out, double later = 0) {
    for (int i = 0; i < remote.trailer_count; i++) {
        tplay::pose p;
        if (!remote.trailers[i].at(t, &p, later)) return 0;
        out[i] = place_of(p);
    }
    return remote.trailer_count;
}
// The owner time that owner's cars are drawn at this frame; false = no clock yet
static bool render_time(uint16_t owner, double *t) {
    const tplay::owner_clock *clock = clock_of(owner);
    if (!clock || !clock->have_head) return false;
    *t = clock->head;
    return true;
}
// `track` was drawn at owner time `from`; make it look the same at `to`
static void carry(tplay::track &track, double from, double to) {
    tplay::pose shown;
    if (track.at(from, &shown)) track.hold(to, shown);
}
// Once per frame, before anything is drawn: every owner's clock moves on, corrections fade
static void advance_clocks() {
    static double last;
    double now = traffic_sim_now(g_now) * 1000.0;
    for (auto &clock : g_clocks) {
        if (!clock.owner) continue;
        double before = clock.head;
        bool had = clock.have_head, jumped;
        clock.advance(now, &jumped);
        if (!jumped || !had) continue;
        for (auto &remote : g_cars) {
            if (!remote.used || remote.owner != clock.owner) continue;
            carry(remote.motion, before, clock.head);
            for (int i = 0; i < remote.trailer_count; i++) carry(remote.trailers[i], before, clock.head);
        }
    }
    for (auto &remote : g_cars) {
        if (!remote.used) continue;
        remote.motion.fade(now - last);
        for (auto &trailer : remote.trailers) trailer.fade(now - last);
    }
    last = now;
}

static bool wants_trailers(const remote_car &remote) { return remote.trailer_chain[0] && traffic_ai_trailers_enabled(); }

// The chain must name a traffic_vehicle unit in our game before the spawn sees it: a mod car we don't have, or a unit of
// another class (net.cpp already checked the syntax, otvalid.h), is never spawned (docs/04 "Input validation"). The class is
// matched by its descriptor name (walking the parents), so no per-build descriptor VA is needed.
static bool chain_known(const char *chain) {
    __try {
        void *unit = game_fn<void *(const char *const *)>(FN_FIND_UNIT)(&chain);
        void *desc = unit ? unit_desc(unit) : nullptr;
        for (int depth = 0; desc && depth < 16; desc = *(void **)((uint8_t *)desc + DESC_PARENT), depth++)
            if (!strcmp(desc_name(desc), "traffic_vehicle")) return true;
        g_host->log("[traffic] chain '%s': unit %p class %s", chain, unit, unit ? desc_name(unit_desc(unit)) : "-");
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// `traffic draw ai`: the nearest cars with a spawn spec get a pool car (one new per frame); the pool cars follow the keys.
static void draw_ai_frame(const ot_state *s) {
    bool can_draw = g_draw && build_ok() && net::my_id() && local_truck();
    remote_car *nearest_new = nullptr, *farthest_drawn = nullptr;
    int drawn = 0;
    for (auto &remote : g_cars) {
        if (!remote.used) continue;
        if (remote.ai >= 0 && !traffic_ai_alive(remote.ai)) remote.ai = -1;  // the game destroyed it (world unload)
        remote.dist = 1e18;
        tplay::pose p;
        double t;
        bool have = render_time(remote.owner, &t) && sample(remote, t, &p);
        remote.have_pos = have;
        if (have) {
            double dx = p.pos[0] - s->x, dz = p.pos[2] - s->z;
            remote.dist = sqrt(dx * dx + dz * dz);
            memcpy(remote.pos, p.pos, sizeof remote.pos);
        }
        bool holding = remote.ai >= 0 && !have && g_now < remote.hold_until;  // renamed, the new owner's keys still to come
        if (remote.ai >= 0 && (!can_draw || (remote.dist > DROP_RANGE && !holding))) {
            forget_ai(remote);
            continue;
        }
        if (remote.ai >= 0) {
            if (have) remote.hold_until = 0;
            placement_t tp[MAX_TRAFFIC_TRAILERS_DRAWN];
            int tn = have ? sample_trailers(remote, t, tp) : 0;
            if (tn) traffic_ai_set_trailers(remote.ai, tn, tp);
            if (have) {
                traffic_ai_set(remote.ai, place_of(p), p.tag);
                tplay::pose ahead;  // for the physics steps before the next frame
                if (sample(remote, t + STEP_AHEAD_MS, &ahead, STEP_AHEAD_MS)) {
                    tn = sample_trailers(remote, t + STEP_AHEAD_MS, tp, STEP_AHEAD_MS);
                    traffic_ai_set_next(remote.ai, place_of(ahead), tn, tp);
                }
                // `traffic ailane`: the owner's lane, moved from its report time to render time (as the handover does)
                float speed = sqrtf(p.vel[0] * p.vel[0] + p.vel[1] * p.vel[1] + p.vel[2] * p.vel[2]);
                bool fresh = remote.have_lane && fabs(t - remote.lane_t) <= LANE_MAX_AGE_MS;
                traffic_ai_set_lane(remote.ai, fresh ? &remote.lane : nullptr, remote.lane_dist + speed * (float)((t - remote.lane_t) / 1000.0),
                                    speed);
            }
            drawn++;
            if (!farthest_drawn || remote.dist > farthest_drawn->dist) farthest_drawn = &remote;
        } else if (can_draw && have && remote.has_spec && remote.chain_state >= 0 && remote.dist < DRAW_RANGE && remote.dist > MIN_GAP && g_now >= remote.next_try &&
                   (!wants_trailers(remote) || remote.trailer_count || g_now - remote.created > TRAILER_WAIT_S) &&
                   (!nearest_new || remote.dist < nearest_new->dist)) {
            nearest_new = &remote;
        }
    }
    if (!nearest_new || s->paused) return;
    if (!nearest_new->chain_state) {
        nearest_new->chain_state = chain_known(nearest_new->chain) ? 1 : -1;
        if (nearest_new->chain_state < 0) {
            g_host->log("[traffic] car %u/%u: '%s' isn't a traffic vehicle here; not drawn", nearest_new->owner, nearest_new->car,
                        nearest_new->chain);
            return;
        }
    }
    if (drawn >= AI_MAX) {
        if (!farthest_drawn || nearest_new->dist >= farthest_drawn->dist - SWAP_MARGIN) return;
        forget_ai(*farthest_drawn);
    }
    tplay::pose p;
    double t = 0;
    if (!render_time(nearest_new->owner, &t) || !sample(*nearest_new, t, &p)) return;
    placement_t tp[MAX_TRAFFIC_TRAILERS_DRAWN];
    int tn = wants_trailers(*nearest_new) ? sample_trailers(*nearest_new, t, tp) : 0;
    nearest_new->ai = traffic_ai_spawn(nearest_new->chain, nearest_new->variant, nearest_new->seed, place_of(p),
                                       tn ? nearest_new->trailer_chain : "", tn, tp, nearest_new->cargo);
    if (nearest_new->ai >= 0 && tn && nearest_new->cargo)
        g_host->log("[traffic] car %u/%u: '%s' with cargo token %llx", nearest_new->owner, nearest_new->car, nearest_new->trailer_chain,
                    (unsigned long long)nearest_new->cargo);
    if (nearest_new->ai >= 0 && nearest_new->has_body_off) traffic_ai_set_body_offset(nearest_new->ai, nearest_new->body_off);
    if (nearest_new->ai < 0) {
        nearest_new->next_try = g_now + RETRY_S;
        g_host->log("[traffic] car %u/%u: spawning '%s' failed; retrying in %.0f s", nearest_new->owner, nearest_new->car,
                    nearest_new->chain, RETRY_S);
    }
}

constexpr double TRACE_RANGE = 120;  // metres
void traffic_recv_trace(trace_car_row row) {
    for (const auto &remote : g_cars) {
        uint8_t *car, *netobj, *mgr;
        double t;
        tplay::pose p;
        if (!remote.used || remote.ai < 0 || remote.dist > TRACE_RANGE || !traffic_ai_peek(remote.ai, &car, &netobj, &mgr)) continue;
        char what[24];
        if (render_time(remote.owner, &t) && sample(remote, t, &p)) {
            snprintf(what, sizeof what, "net%u", remote.car);
            row(remote.owner, what, place_of(p));
        }
        game_car drawn;
        if (!traffic_read_car(car, &drawn)) continue;
        snprintf(what, sizeof what, "drawn%u", remote.car);
        row(remote.owner, what, drawn.place);
    }
}

void traffic_recv_init() {
    static const net::traffic_handlers handlers = {on_create, on_state, on_remove};
    net::set_traffic_handlers(&handlers);
}
void traffic_recv_shutdown() {
    net::set_traffic_handlers(nullptr);
    for (auto &remote : g_cars)  // the next core rebuilds them from the owner's resends
        if (remote.used) drop_car(remote, "core unload");
}

void traffic_recv_frame(const ot_state *s) {
    g_now = s->time_s;
    int count = 0, stale = 0, drawn = 0;
    double nearest = 1e18;
    for (auto &remote : g_cars) {
        if (!remote.used) continue;
        if (g_now - remote.last_receive > TIMEOUT_S) {  // owner gone quiet (or dropped the car silently)
            drop_car(remote, "traffic car timed out");
            stale++;
            continue;
        }
        count++;
        drawn += remote.ai >= 0;
        if (remote.dist < nearest) nearest = remote.dist;
    }
    if (stale) g_host->log("[traffic] %d remote car(s) timed out", stale);
    advance_clocks();
    draw_ai_frame(s);
    static double next_log;
    if (count && g_now >= next_log) {
        next_log = g_now + 10;
        g_host->log("[traffic] remote: %d cars, %d drawn, nearest %.0f m, %llu car states received (%llu for unknown cars)", count, drawn,
                    nearest, (unsigned long long)g_states_received, (unsigned long long)g_states_unknown);
    }
}

void traffic_recv_list(const ot_state *s) {
    int count = 0;
    for (auto &remote : g_cars) {
        if (!remote.used) continue;
        count++;
        tplay::pose p = {{0, 0, 0}, {1, 0, 0, 0}, {0, 0, 0}, 0};
        double t;
        bool have = render_time(remote.owner, &t) && sample(remote, t, &p);
        const double *pos = p.pos;
        const float *q = p.q, *vel = p.vel;
        double dx = pos[0] - s->x, dz = pos[2] - s->z;
        g_host->log("[traffic] remote %u/%u type %u %s pos(%.1f, %.1f, %.1f) dist=%.0f q(%.3f %.3f %.3f %.3f) speed=%.1f km/h "
                    "lights=%08x keys=%d age=%.1fs ai=%d spec=%s trailers '%s' keys %d cargo %llx",
                    remote.owner, remote.car, remote.type, remote.paths, pos[0], pos[1], pos[2], have ? sqrt(dx * dx + dz * dz) : -1.0,
                    q[0], q[1], q[2], q[3], sqrt(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]) * 3.6, p.tag, remote.motion.count,
                    g_now - remote.last_receive, remote.ai, remote.has_spec ? remote.chain : "-", remote.trailer_chain,
                    remote.trailers[0].count, (unsigned long long)remote.cargo);
    }
    int owners = 0;
    for (const auto &c : g_clocks) {
        if (!c.owner || g_now - c.last > TIMEOUT_S) continue;
        owners++;
        g_host->log("[traffic] remote: player %u: drawn %.0f ms behind (packet gap %.0f, jitter %.0f), playback off by %.1f ms", c.owner, c.delay,
                    c.gap, c.jitter, c.last_now - c.base - c.delay - c.head);
    }
    g_host->log("[traffic] remote: %d cars from %d owner(s); drawing %s (within %.0f m, %d slots)", count, owners, g_draw ? "on" : "off",
                DRAW_RANGE, AI_MAX);
    traffic_ai_log_stats();
}

// ---- handover (traffic_handover.cpp) ----
void traffic_recv_lanes(uint16_t owner, uint32_t time_ms, const uint32_t *cars, const traffic_lane *lanes, const float *dists, int count) {
    for (int i = 0; i < count; i++) {
        remote_car *remote = find_car(owner, cars[i]);
        if (!remote || (remote->have_lane && time_ms <= remote->lane_t)) continue;
        remote->have_lane = true;
        remote->lane = lanes[i];
        remote->lane_dist = dists[i];
        remote->lane_t = time_ms;
    }
}
bool traffic_recv_take(uint16_t owner, uint32_t car, int *slot, traffic_lane *lane, float *dist, float *speed, const char **why) {
    remote_car *remote = find_car(owner, car);
    double t;
    if (!remote) *why = "unknown car";
    else if (remote->ai < 0 || !traffic_ai_alive(remote->ai)) *why = "not drawn here";
    else if (!remote->have_lane || !remote->motion.count || !render_time(owner, &t)) *why = "no lane from its owner yet";
    else if (g_now * 1000.0 - clock_of(owner)->base - remote->lane_t > LANE_MAX_AGE_MS) *why = "its lane is too old";
    else if (uint8_t *tn[3]; remote->trailer_chain[0] && !traffic_ai_trailer_netobjs(remote->ai, tn, 3))
        *why = "drawn without its trailers here";  // adopting it would leave a bobtail in our traffic (in-game 18:11)
    else {
        // the pool car stands where the keys put it at render time t; move the lane distance from the lane's time to there
        *slot = remote->ai;
        *lane = remote->lane;
        *speed = remote->speed;
        *dist = remote->lane_dist;
        tplay::pose shown;  // (a paused owner's car stands still but keeps the speed it goes on with)
        if (remote->motion.raw(t, &shown) && (shown.vel[0] || shown.vel[1] || shown.vel[2])) *dist += *speed * (float)((t - remote->lane_t) / 1000.0);
        return true;
    }
    return false;
}
void traffic_recv_trailers(uint16_t owner, uint32_t time_ms, uint32_t car, int n, const placement_t *places) {
    remote_car *remote = find_car(owner, car);
    if (!remote || n <= 0) return;
    if (n > MAX_TRAFFIC_TRAILERS_DRAWN) n = MAX_TRAFFIC_TRAILERS_DRAWN;
    if (n != remote->trailer_count) {
        for (auto &trailer : remote->trailers) trailer.clear();
        remote->trailer_count = n;
    }
    const tplay::owner_clock *clock = clock_of(owner);
    for (int i = 0; i < n; i++) {
        const placement_t &p = places[i];
        tplay::key key = {(double)time_ms, {world_x(p), p.y, world_z(p)}, {p.qw, p.qx, p.qy, p.qz}, 0};
        remote->trailers[i].add(key, remote->ai >= 0 && clock && clock->have_head, clock ? clock->head : 0);
    }
}
void traffic_recv_release(uint16_t owner, uint32_t car) {
    remote_car *remote = find_car(owner, car);
    if (!remote) return;
    remote->ai = -1;  // the pool slot is not ours any more: never despawn it
    remote->used = false;
}
void traffic_recv_rename(uint16_t from, uint32_t car, uint16_t to, uint32_t new_car) {
    remote_car *remote = find_car(from, car);
    if (!remote) return;
    remote_car *target = find_car(to, new_car);  // the new owner's create may have come first
    if (target) {
        if (target->ai < 0 && remote->ai >= 0) {   // keep the pool car that already drives it
            target->ai = remote->ai;
            target->hold_until = g_now + RENAME_HOLD_S;
            remote->ai = -1;
        }
        drop_car(*remote, "renamed onto an existing car");
        return;
    }
    // keys on the new owner's clock: local = t_from + base_from = t_to + base_to; drawn on from where it is
    const tplay::owner_clock *clock_from = clock_of(from), *clock_to = clock_of(to);
    if (clock_from && clock_to && clock_from->have_head && clock_to->have_head) {
        double shift = clock_from->base - clock_to->base;
        auto move = [&](tplay::track &track) {
            track.shift(shift);
            carry(track, clock_from->head + shift, clock_to->head);
        };
        move(remote->motion);
        for (auto &trailer : remote->trailers) move(trailer);
    } else {
        remote->motion.clear();
        for (auto &trailer : remote->trailers) trailer.clear();
        remote->trailer_count = 0;
        remote->hold_until = g_now + RENAME_HOLD_S;
    }
    remote->owner = to;
    remote->car = new_car;
    remote->have_lane = false;
    remote->last_receive = g_now;
    static double next_log;
    if (g_now >= next_log) {
        next_log = g_now + 1;
        g_host->log("[traffic] handover: car %u of player %u is player %u's car %u now (%s)", car, from, to, new_car,
                    clock_from && clock_to ? "keys moved to its clock" : "holding until its keys arrive");
    }
}

bool traffic_recv_near(double x, double z, double range) {
    for (const auto &remote : g_cars) {
        if (!remote.used || !remote.have_pos) continue;
        double dx = remote.pos[0] - x, dz = remote.pos[2] - z;
        if (dx * dx + dz * dz < range * range) return true;
    }
    return false;
}

int traffic_recv_positions(uint16_t *owners, double (*pos)[3], int max) {
    int n = 0;
    for (const auto &remote : g_cars) {
        if (!remote.used || !remote.have_pos || n >= max) continue;
        owners[n] = remote.owner;
        memcpy(pos[n++], remote.pos, sizeof pos[0]);
    }
    return n;
}

int traffic_recv_debug(recv_debug *out, int max) {
    int n = 0;
    for (const auto &remote : g_cars) {
        if (!remote.used || !remote.have_pos || n >= max) continue;
        recv_debug &d = out[n++];
        d.owner = remote.owner;
        d.car = remote.car;
        memcpy(d.pos, remote.pos, sizeof d.pos);
        d.speed = remote.speed;
        d.age = (float)(g_now - remote.last_receive);
        d.ai = remote.ai;
        d.on_lane = remote.ai >= 0 && traffic_ai_lane_attached(remote.ai);
        snprintf(d.chain, sizeof d.chain, "%s", remote.has_spec ? remote.chain : "-");
    }
    return n;
}

void traffic_recv_draw(bool on) {
    g_draw = on;
    g_host->log("[traffic] drawing received cars %s", on ? "on" : "off (they go on the next frame)");
}

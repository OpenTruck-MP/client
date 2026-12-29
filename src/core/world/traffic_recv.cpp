// AI traffic, receiving side (docs/09 phase 1 step 3): the traffic owner's cars by (owner, car), and the nearest of them drawn,
// driven by keyframes interpolated on the owner's clock: real AI cars spawned from the owner's spawn spec through the game's
// convoy ai_vehicle path (traffic_ai.cpp pool). `traffic draw on|off` (default on; nothing arrives unless the owner has
// `traffic net on`). (The older rv path, remote vehicles built from the car's 3 accessory paths, crashed and was removed.)
// Game thread.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "traffic.h"
#include "traffic_cars.h"
#include "../core_internal.h"

using namespace game;

constexpr double DRAW_RANGE = 400, DROP_RANGE = 450;  // metres from our truck (hysteresis)
constexpr double SWAP_MARGIN = 100;     // slots full: a car this much nearer than the farthest drawn one takes its slot
constexpr double MIN_GAP = 10;          // never spawn one within this of our truck (it would start inside us)
constexpr double DELAY_MS = 200;        // render this far behind the owner's newest state (it sends every 100 ms)
constexpr double EXTRAPOLATE_MS = 500;  // past the newest key: coast on its velocity this long, then hold
constexpr double TIMEOUT_S = 5, RETRY_S = 10;
constexpr double LANE_MAX_AGE_MS = 1500;  // handover: the owner's lane report must be this fresh
constexpr double TRAILER_WAIT_S = 3;      // a car with a trailer chain waits this long for its trailer poses, then spawns without
constexpr double RENAME_HOLD_S = 2;       // a renamed car whose new owner's clock we don't know yet holds its pose this long
constexpr int KEYS = 8;

struct car_key {
    double t;  // owner ms
    double pos[3];
    float q[4];
    uint32_t lights;
    float speed;  // m/s, as the owner sent it
};
struct remote_car {
    bool used;
    uint16_t owner;
    uint32_t car;
    uint8_t type;
    int path_count;
    char paths[8 * 161];  // NUL-separated (informational: `traffic remote`)
    int key_count;        // keys[0] oldest .. keys[key_count-1] newest
    car_key keys[KEYS];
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
    trailer_track trailers;   // TRAFFIC_TRAILERS poses (`traffic aitrailers on`: drawn with the car)
    double created;
};
static remote_car g_cars[256];
static double g_now;
static uint64_t g_states_received, g_states_unknown;
static bool g_draw = true;
// One clock per owner (--traffic shared: several players send): local ms - owner ms, the smallest seen (least delayed packet),
// creeping up slowly so clock drift is followed
struct owner_clock {
    uint16_t owner;  // 0 = free
    double offset;
    double last;     // g_now of the last packet (a free slot is reused after TIMEOUT_S)
};
static owner_clock g_clocks[32];
static owner_clock *clock_of(uint16_t owner) {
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
static void on_state(uint16_t owner, uint32_t time_ms, const net::traffic_car_msg *cars, int count) {
    double offset = g_now * 1000.0 - time_ms;
    owner_clock *clock = clock_of(owner);
    if (!clock) {
        for (auto &c : g_clocks)
            if (!c.owner || g_now - c.last > TIMEOUT_S) {
                clock = &c;
                break;
            }
        if (!clock) return;
        *clock = {owner, offset, g_now};
    }
    if (fabs(offset - clock->offset) > 10000) clock->offset = offset;  // a clock jump (owner restarted): start over
    else if (offset < clock->offset) clock->offset = offset;
    else clock->offset += (offset - clock->offset) * 0.002;
    clock->last = g_now;
    for (int i = 0; i < count; i++) {
        remote_car *remote = find_car(owner, cars[i].car);
        if (!remote) {  // its create arrives with the owner's next resend
            g_states_unknown++;
            continue;
        }
        if (remote->key_count && time_ms <= remote->keys[remote->key_count - 1].t) continue;  // late or repeated
        if (remote->key_count == KEYS) memmove(remote->keys, remote->keys + 1, sizeof(car_key) * (KEYS - 1)), remote->key_count--;
        car_key &key = remote->keys[remote->key_count++];
        key.t = time_ms;
        memcpy(key.pos, cars[i].pos, sizeof key.pos);
        memcpy(key.q, cars[i].q, sizeof key.q);
        key.lights = cars[i].lights;
        key.speed = cars[i].speed;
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

// The car's pose at owner time `t` (ms): between the two keys around it, coasting past the newest for EXTRAPOLATE_MS.
static bool sample(const remote_car &remote, double t, double pos[3], float q[4], float vel[3], uint32_t *lights) {
    if (!remote.key_count) return false;
    int n = remote.key_count;
    const car_key *a = &remote.keys[0], *b = a;
    if (t >= remote.keys[n - 1].t) {
        a = n > 1 ? &remote.keys[n - 2] : &remote.keys[n - 1];
        b = &remote.keys[n - 1];
    } else if (t > remote.keys[0].t) {
        int i = 1;
        while (remote.keys[i].t <= t) i++;
        a = &remote.keys[i - 1];
        b = &remote.keys[i];
    }
    double span = b->t - a->t;
    for (int k = 0; k < 3; k++) {
        double v = span > 0 ? (b->pos[k] - a->pos[k]) / (span / 1000.0) : 0;
        vel[k] = fabs(v) < 100 ? (float)v : 0.0f;  // a jump (re-placed car) isn't a velocity
    }
    double f = span > 0 ? (t - a->t) / span : 1;
    if (f < 0) f = 0;
    if (f > 1) {  // past the newest key: coast, then hold
        double ahead = t - b->t < EXTRAPOLATE_MS ? t - b->t : EXTRAPOLATE_MS;
        for (int k = 0; k < 3; k++) pos[k] = b->pos[k] + vel[k] * ahead / 1000.0;
        memcpy(q, b->q, sizeof b->q);
        if (t - b->t >= EXTRAPOLATE_MS) vel[0] = vel[1] = vel[2] = 0;
    } else {
        for (int k = 0; k < 3; k++) pos[k] = a->pos[k] + (b->pos[k] - a->pos[k]) * f;
        float dot = a->q[0] * b->q[0] + a->q[1] * b->q[1] + a->q[2] * b->q[2] + a->q[3] * b->q[3], sign = dot < 0 ? -1.0f : 1.0f;
        double len = 0;
        for (int k = 0; k < 4; k++) {
            q[k] = (float)(a->q[k] + (sign * b->q[k] - a->q[k]) * f);
            len += q[k] * q[k];
        }
        len = sqrt(len);
        for (int k = 0; k < 4; k++) q[k] = len > 1e-6 ? (float)(q[k] / len) : a->q[k];
    }
    *lights = (f >= 1 ? b : a)->lights;
    return true;
}
// The owner time to draw that owner's cars at; false = no clock yet
static bool render_time(uint16_t owner, double *t) {
    const owner_clock *clock = clock_of(owner);
    if (!clock) return false;
    *t = g_now * 1000.0 - clock->offset - DELAY_MS;
    return true;
}


constexpr int MAX_TRAFFIC_TRAILERS_DRAWN = 3;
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
        double pos[3];
        float q[4], vel[3];
        uint32_t lights;
        double t;
        bool have = render_time(remote.owner, &t) && sample(remote, t, pos, q, vel, &lights);
        remote.have_pos = have;
        if (have) {
            double dx = pos[0] - s->x, dz = pos[2] - s->z;
            remote.dist = sqrt(dx * dx + dz * dz);
            memcpy(remote.pos, pos, sizeof pos);
        }
        bool holding = remote.ai >= 0 && !have && g_now < remote.hold_until;  // renamed, the new owner's keys still to come
        if (remote.ai >= 0 && (!can_draw || (remote.dist > DROP_RANGE && !holding))) {
            forget_ai(remote);
            continue;
        }
        if (remote.ai >= 0) {
            if (have) remote.hold_until = 0;
            placement_t tp[MAX_TRAFFIC_TRAILERS_DRAWN];
            int tn = have ? trailer_track_sample(remote.trailers, t, tp) : 0;
            if (tn) traffic_ai_set_trailers(remote.ai, tn, tp);
            if (have) {
                traffic_ai_set(remote.ai, from_world(pos[0], pos[1], pos[2], q[0], q[1], q[2], q[3]), lights);
                // `traffic ailane`: the owner's lane, moved from its report time to render time (as the handover does)
                float speed = sqrtf(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]);
                bool fresh = remote.have_lane && fabs(t - remote.lane_t) <= LANE_MAX_AGE_MS;
                traffic_ai_set_lane(remote.ai, fresh ? &remote.lane : nullptr, remote.lane_dist + speed * (float)((t - remote.lane_t) / 1000.0),
                                    speed);
            }
            drawn++;
            if (!farthest_drawn || remote.dist > farthest_drawn->dist) farthest_drawn = &remote;
        } else if (can_draw && have && remote.has_spec && remote.chain_state >= 0 && remote.dist < DRAW_RANGE && remote.dist > MIN_GAP && g_now >= remote.next_try &&
                   (!wants_trailers(remote) || remote.trailers.count || g_now - remote.created > TRAILER_WAIT_S) &&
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
    double pos[3];
    float q[4], vel[3];
    uint32_t lights;
    double t = 0;
    render_time(nearest_new->owner, &t);
    sample(*nearest_new, t, pos, q, vel, &lights);
    placement_t tp[MAX_TRAFFIC_TRAILERS_DRAWN];
    int tn = wants_trailers(*nearest_new) ? trailer_track_sample(nearest_new->trailers, t, tp) : 0;
    nearest_new->ai = traffic_ai_spawn(nearest_new->chain, nearest_new->variant, nearest_new->seed,
                                       from_world(pos[0], pos[1], pos[2], q[0], q[1], q[2], q[3]), tn ? nearest_new->trailer_chain : "", tn, tp);
    if (nearest_new->ai >= 0 && nearest_new->has_body_off) traffic_ai_set_body_offset(nearest_new->ai, nearest_new->body_off);
    if (nearest_new->ai < 0) {
        nearest_new->next_try = g_now + RETRY_S;
        g_host->log("[traffic] car %u/%u: spawning '%s' failed; retrying in %.0f s", nearest_new->owner, nearest_new->car,
                    nearest_new->chain, RETRY_S);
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
        double pos[3] = {0, 0, 0};
        float q[4] = {1, 0, 0, 0}, vel[3] = {0, 0, 0};
        uint32_t lights = 0;
        double t;
        bool have = render_time(remote.owner, &t) && sample(remote, t, pos, q, vel, &lights);
        double dx = pos[0] - s->x, dz = pos[2] - s->z;
        g_host->log("[traffic] remote %u/%u type %u %s pos(%.1f, %.1f, %.1f) dist=%.0f q(%.3f %.3f %.3f %.3f) speed=%.1f km/h "
                    "lights=%08x keys=%d age=%.1fs ai=%d spec=%s trailers '%s' keys %d",
                    remote.owner, remote.car, remote.type, remote.paths, pos[0], pos[1], pos[2], have ? sqrt(dx * dx + dz * dz) : -1.0,
                    q[0], q[1], q[2], q[3], sqrt(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]) * 3.6, lights, remote.key_count,
                    g_now - remote.last_receive, remote.ai, remote.has_spec ? remote.chain : "-", remote.trailer_chain,
                    remote.trailers.count);
    }
    int owners = 0;
    for (const auto &c : g_clocks) owners += c.owner && g_now - c.last <= TIMEOUT_S;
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
    else if (!remote->have_lane || !remote->key_count || !render_time(owner, &t)) *why = "no lane from its owner yet";
    else if (t + DELAY_MS - remote->lane_t > LANE_MAX_AGE_MS) *why = "its lane is too old";
    else if (uint8_t *tn[3]; remote->trailer_chain[0] && !traffic_ai_trailer_netobjs(remote->ai, tn, 3))
        *why = "drawn without its trailers here";  // adopting it would leave a bobtail in our traffic (in-game 18:11)
    else {
        // the pool car stands where the keys put it at render time t; move the lane distance from the lane's time to there
        *slot = remote->ai;
        *lane = remote->lane;
        *speed = remote->keys[remote->key_count - 1].speed;
        *dist = remote->lane_dist + *speed * (float)((t - remote->lane_t) / 1000.0);
        return true;
    }
    return false;
}
void traffic_recv_trailers(uint16_t owner, uint32_t time_ms, uint32_t car, int n, const placement_t *places) {
    if (remote_car *remote = find_car(owner, car)) trailer_track_add(remote->trailers, time_ms, n, places);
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
    // keys on the new owner's clock: local = t_from + offset_from = t_to + offset_to
    const owner_clock *clock_from = clock_of(from), *clock_to = clock_of(to);
    if (clock_from && clock_to) {
        double shift = clock_from->offset - clock_to->offset;
        for (int i = 0; i < remote->key_count; i++) remote->keys[i].t += shift;
        trailer_track_shift(remote->trailers, shift);
    } else {
        remote->key_count = 0;
        remote->trailers.count = 0;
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
        d.speed = remote.key_count ? remote.keys[remote.key_count - 1].speed : 0.0f;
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

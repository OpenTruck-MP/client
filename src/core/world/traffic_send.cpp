// AI traffic, sending side (docs/09, docs/04 "Traffic"): our own AI cars near other players go to the server as the single
// traffic owner, or (--traffic shared) whenever our own traffic runs. CREATE (paths + the game's spawn spec) on first sight and
// every 5 s, STATE at 10 Hz, REMOVE when a car leaves the range; under shared also TRAFFIC_LANE at 2 Hz (where each car is on
// the road, for the handover, traffic_handover.cpp), and the two handover ends: an adopted car is registered at once
// (traffic_send_adopted), and a car another player took over is destroyed here (traffic_send_release). With --handover-pause we go
// on sending while paused (the cars stand still, with the speed they had), and destroy what was taken once we unpause. Game thread.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "traffic.h"
#include "traffic_cars.h"
#include "../core_internal.h"

using namespace game;

constexpr size_t TD_ACCS = 0x10;
// The spawn spec a car keeps (1.61.3.18, from the convoy receive path 0x14097b240 that fills them on a remote car, docs/09
// "Convoy's ai_vehicle path"): +0x510 vehicle chain string, +0x530 trailer chain string, +0x508 u32 seed, +0x55c u16 variant,
// +0x568 u64 the cargo token the game picked for the trailer (0 = its definition has no cargo list)
constexpr car_off TV_CHAIN{0x510}, TV_TRAILER_CHAIN{0x530}, TV_SPEC_U32{0x508}, TV_VARIANT{0x55c},
                  TV_CARGO{0x568};

// The definition's accessory data_paths (body, wheels): what a receiver needs to build the same car.
static int read_paths(void *def, char (*paths)[161], int max) {
    int count = 0;
    __try {
        void *accs = (uint8_t *)def + TD_ACCS;
        for (uint64_t i = 0; i < arr_size(accs) && count < max; i++) {
            void *acc = arr_get(accs, i);
            if (!acc) continue;
            const char *path = str_get((uint8_t *)acc + ACC_PATH);
            if (!*path) continue;
            snprintf(paths[count++], 161, "%s", path);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
    return count;
}
// The spawn spec for TRAFFIC_CREATE (receivers spawn the car with the game's own convoy path, traffic_ai.cpp).
static bool copy_prism_str(const uint8_t *str, char *out, size_t size) {
    const char *data = *(const char **)(str + 8);
    uint32_t len = *(const uint32_t *)(str + 0x10);
    if (len && data && data[len - 1] == 0) len--;  // the stored length may count the NUL
    if (!data || len >= size || IsBadReadPtr(data, len ? len : 1)) return false;
    memcpy(out, data, len);
    out[len] = 0;
    return true;
}
static bool read_spec(uint8_t *v, net::traffic_create_msg *msg) {
    __try {
        if (!copy_prism_str(v + TV_CHAIN, msg->chain, sizeof msg->chain) || !msg->chain[0]) return false;
        if (!copy_prism_str(v + TV_TRAILER_CHAIN, msg->trailer_chain, sizeof msg->trailer_chain)) msg->trailer_chain[0] = 0;
        msg->variant = *(uint16_t *)(v + TV_VARIANT);
        msg->seed = *(uint32_t *)(v + TV_SPEC_U32);
        msg->cargo = msg->trailer_chain[0] ? *(uint64_t *)(v + TV_CARGO) : 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool traffic_car_spec(void *car, char *chain, size_t chain_size, uint16_t *variant, uint32_t *seed, uint64_t *cargo) {
    net::traffic_create_msg msg = {};
    if (!read_spec((uint8_t *)car, &msg)) return false;
    snprintf(chain, chain_size, "%s", msg.chain);
    *variant = msg.variant;
    *seed = msg.seed;
    if (cargo) *cargo = msg.cargo;
    return true;
}

// ---- the sent table ----
constexpr double SEND_RANGE = 1000, KEEP_RANGE = 1100;  // metres from the nearest remote player (hysteresis)
constexpr double STATE_PERIOD = 0.1, CREATE_RESEND = 5.0;
constexpr int LANE_EVERY = 5;  // TRAFFIC_LANE every 5th state tick (2 Hz)
struct sent_car {
    bool used;
    void *vehicle;
    uint32_t game_id, net_id;
    double world[3], time;  // last position, for the speed
    float speed;
    bool seen;
    bool has_body_off, crashed;  // body_off: what the receivers were told (kept once the car has crashed)
    float body_off[3];
};
static sent_car g_sent[MAX_CARS];
static uint32_t g_next_net_id = 1;
// `traffic net on|off` = 1/0; -1 = automatic: on under the server's --traffic shared (every player sends its own cars), else
// off (the single-owner mode needs `traffic net on` on the owner, as in the phase-1 tests)
static int g_send_cmd = -1;
static bool send_wanted() { return g_send_cmd >= 0 ? g_send_cmd == 1 : net::traffic_shared(); }
static bool g_was_owner, g_cleared;  // g_was_owner: we were sending last frame
static double g_next_state, g_next_creates;
static int g_lane_tick;
static bool g_paused;
static double g_paused_at;
constexpr double PAUSE_HOLD = 0.3;  // s: no standing cars yet, the others' copies roll on meanwhile (tplay EXTRAPOLATE_MS)
// Cars another player took while we were paused: the game isn't asked to despawn while its world stands still
static struct { void *vehicle; uint32_t game_id; } g_taken[MAX_CARS];
static int g_taken_count;

static sent_car *find_sent(void *vehicle, uint32_t id) {
    for (auto &sent : g_sent)
        if (sent.used && sent.vehicle == vehicle && sent.game_id == id) return &sent;
    return nullptr;
}
static sent_car *free_sent() {
    for (auto &slot : g_sent)
        if (!slot.used) return &slot;
    return nullptr;
}
int traffic_send_count() {
    int count = 0;
    for (auto &sent : g_sent) count += sent.used;
    return count;
}
static void forget_sent(bool tell) {
    if (tell && traffic_send_count()) net::send_traffic_remove(nullptr, 0, true);
    memset(g_sent, 0, sizeof g_sent);
}
static bool send_create(const game_car &car, sent_car &sent) {
    net::traffic_create_msg msg = {};
    msg.car = sent.net_id;
    msg.type = (uint8_t)car.type;
    msg.count = car.def ? read_paths(car.def, msg.paths, 8) : 0;
    if (msg.count <= 0) return false;
    msg.has_spec = read_spec((uint8_t *)car.vehicle, &msg);
    float off[3];
    if (msg.has_spec && car_body_offset((uint8_t *)car.vehicle, off)) memcpy(sent.body_off, off, sizeof off), sent.has_body_off = true;
    msg.has_body_off = sent.has_body_off;  // (resent every 5 s: once known)
    memcpy(msg.body_off, sent.body_off, sizeof msg.body_off);
    return net::send_traffic_create(msg);
}
// A new entry for `car`, its create sent; nullptr when the table is full or the car has no paths
static sent_car *add_sent(const game_car &car, const double world[3], double now) {
    sent_car *sent = free_sent();
    if (!sent) return nullptr;
    memset(sent, 0, sizeof *sent);
    sent->used = true;
    sent->vehicle = car.vehicle;
    sent->game_id = car.id;
    sent->net_id = g_next_net_id++;
    if (!g_next_net_id) g_next_net_id = 1;
    memcpy(sent->world, world, sizeof sent->world);
    sent->time = now;
    if (!send_create(car, *sent)) {
        g_host->log("[traffic] car %p (id %u): no definition paths; not sent", car.vehicle, car.id);
        sent->used = false;
        return nullptr;
    }
    return sent;
}

// TRAFFIC_LANE for the cars sent this tick (shared + handover only: nobody else reads it)
static void send_lanes(uint32_t time_ms, const sent_car *const *cars, int count) {
    uint8_t body[otp::MAX_PACKET - otp::HEADER_SIZE];
    otp::traffic_lane_head head = {time_ms, 0};
    int at = sizeof head;
    for (int i = 0; i < count; i++) {
        traffic_lane lane;
        float dist;
        if (cars[i]->crashed) continue;  // not on its lane any more: nobody may take it over
        if (!traffic_car_lane(cars[i]->vehicle, &lane, &dist)) continue;
        otp::traffic_lane_car wire = {cars[i]->net_id, lane.item, lane.lane, lane.kind, dist};
        memcpy(body + at, &wire, sizeof wire);
        at += sizeof wire;
        if (++head.count == otp::SEND_TRAFFIC_LANES) {
            memcpy(body, &head, sizeof head);
            net::send_traffic_raw(otp::TRAFFIC_LANE, body, at);
            head.count = 0;
            at = sizeof head;
        }
    }
    if (head.count) {
        memcpy(body, &head, sizeof head);
        net::send_traffic_raw(otp::TRAFFIC_LANE, body, at);
    }
}

// TRAFFIC_TRAILERS: the trailer poses of the cars sent this tick that have trailers (same time as their TRAFFIC_STATE)
static void send_trailers(uint32_t time_ms, const sent_car *const *cars, int count) {
    uint8_t body[otp::MAX_PACKET - otp::HEADER_SIZE];
    otp::traffic_trailers_head head = {time_ms, 0};
    int at = sizeof head;
    const int entry_max = 5 + otp::MAX_TRAFFIC_TRAILERS * (int)sizeof(otp::traffic_trailer_pose);
    for (int i = 0; i < count; i++) {
        placement_t places[otp::MAX_TRAFFIC_TRAILERS];
        int n = traffic_car_trailers(cars[i]->vehicle, places, otp::MAX_TRAFFIC_TRAILERS);
        if (!n) continue;
        if (at + entry_max > otp::MAX_BODY) {
            memcpy(body, &head, sizeof head);
            net::send_traffic_raw(otp::TRAFFIC_TRAILERS, body, at);
            head.count = 0;
            at = sizeof head;
        }
        memcpy(body + at, &cars[i]->net_id, 4);
        body[at + 4] = (uint8_t)n;
        at += 5;
        for (int k = 0; k < n; k++) {
            otp::traffic_trailer_pose pose;
            double w[3] = {world_x(places[k]), places[k].y, world_z(places[k])};
            for (int j = 0; j < 3; j++) pose.pos[j] = (int32_t)llround(w[j] * 100.0);
            float q[4] = {places[k].qw, places[k].qx, places[k].qy, places[k].qz};
            for (int j = 0; j < 4; j++) pose.q[j] = (int16_t)lrintf((q[j] < -1 ? -1 : q[j] > 1 ? 1 : q[j]) * 32767.0f);
            memcpy(body + at, &pose, sizeof pose);
            at += sizeof pose;
        }
        head.count++;
    }
    if (head.count) {
        memcpy(body, &head, sizeof head);
        net::send_traffic_raw(otp::TRAFFIC_TRAILERS, body, at);
    }
}

static void owner_frame(double now) {
    double stamp = g_paused ? now : traffic_sim_now(now);  // the positions are those of the last physics step
    uint16_t ids[64];
    int remote_count = net::remotes(ids, 64);
    double remote_pos[64][3];
    int positioned = 0;
    for (int i = 0; i < remote_count; i++) {
        net::pose pose;
        if (net::sample(ids[i], now, &pose)) {
            memcpy(remote_pos[positioned], pose.pos, sizeof remote_pos[0]);
            positioned++;
        }
    }
    if (!positioned) {  // nobody to send to: drop what we had announced
        if (traffic_send_count()) {
            g_host->log("[traffic] no remote players with a position; removing %d sent cars", traffic_send_count());
            forget_sent(true);
        }
        return;
    }
    static game_car cars[MAX_CARS];
    int count = traffic_read_cars(cars, MAX_CARS);
    if (count < 0) {
        if (traffic_send_count()) {
            g_host->log("[traffic] traffic manager gone; removing %d sent cars", traffic_send_count());
            forget_sent(true);
        }
        return;
    }
    for (auto &sent : g_sent) sent.seen = false;
    bool resend = now >= g_next_creates;
    if (resend) g_next_creates = now + CREATE_RESEND;
    net::traffic_car_msg out[MAX_CARS];
    const sent_car *out_sent[MAX_CARS];
    int out_count = 0, created = 0, own = 0;
    for (int i = 0; i < count; i++) {
        game_car &car = cars[i];
        if (car.mode != 0) continue;  // only cars our own AI drives
        own++;
        sent_car *sent = find_sent(car.vehicle, car.id);
        bool crashed = car_crashed((uint8_t *)car.vehicle);
        double world[3];
        traffic_car_world(car, world);
        double nearest = 1e18;
        for (int k = 0; k < positioned; k++) {
            double dx = world[0] - remote_pos[k][0], dz = world[2] - remote_pos[k][2];
            double dist_sq = dx * dx + dz * dz;
            if (dist_sq < nearest) nearest = dist_sq;
        }
        nearest = sqrt(nearest);
        if (!sent && (g_paused || nearest > SEND_RANGE)) continue;  // paused: what isn't sent any more was taken or given up
        if (sent && nearest > KEEP_RANGE) continue;  // left the range: removed below (not seen)
        if (!sent) {
            if (!(sent = add_sent(car, world, stamp))) continue;
            created++;
        } else if (resend) {
            send_create(car, *sent);
        }
        sent->seen = true;
        sent->crashed = crashed;
        double dt = stamp - sent->time;
        if (g_paused) {
            sent->time = stamp;  // keeps its speed, who takes it over goes on with that
        } else if (dt > 0.05) {
            double dx = world[0] - sent->world[0], dy = world[1] - sent->world[1], dz = world[2] - sent->world[2];
            float speed = (float)(sqrt(dx * dx + dy * dy + dz * dz) / dt);
            sent->speed = speed > 120 ? sent->speed : speed;  // a jump (re-placed car) keeps the old speed
            memcpy(sent->world, world, sizeof world);
            sent->time = stamp;
        }
        out_sent[out_count] = sent;
        net::traffic_car_msg &msg = out[out_count++];
        msg.car = sent->net_id;
        memcpy(msg.pos, world, sizeof world);
        float qs = car.place.qw < 0 ? -1.0f : 1.0f;  // w >= 0 on the wire (q and -q are one rotation; plain lerps need one sign)
        msg.q[0] = qs * car.place.qw;
        msg.q[1] = qs * car.place.qx;
        msg.q[2] = qs * car.place.qy;
        msg.q[3] = qs * car.place.qz;
        msg.speed = sent->speed;
        msg.lights = car.lights;
    }
    uint32_t gone[MAX_CARS];
    int gone_count = 0;
    for (auto &sent : g_sent)
        if (sent.used && !sent.seen) {
            gone[gone_count++] = sent.net_id;
            sent.used = false;
        }
    if (gone_count) net::send_traffic_remove(gone, gone_count, false);
    uint32_t time_ms = (uint32_t)(int64_t)llround(stamp * 1000.0);
    if (out_count) net::send_traffic_state(time_ms, out, out_count, own);
    if (out_count) send_trailers(time_ms, out_sent, out_count);
    if (out_count && ++g_lane_tick >= LANE_EVERY && net::traffic_shared() && traffic_handover_enabled()) {
        g_lane_tick = 0;
        send_lanes(time_ms, out_sent, out_count);
    }
    static double next_log;
    if (created || gone_count || now >= next_log) {
        next_log = now + 30;
        g_host->log("[traffic] owner: sending %d cars (%d new, %d removed) to %d player(s)", out_count, created, gone_count, positioned);
    }
}

void traffic_send_trace(trace_car_row row) {
    for (const auto &sent : g_sent) {
        game_car car;
        if (!sent.used || !sent.seen || !sent.crashed || !traffic_read_car(sent.vehicle, &car) || car.id != sent.game_id) continue;
        char what[24];
        snprintf(what, sizeof what, "own%u", sent.net_id);
        row(net::my_id(), what, car.place);
    }
}

// Our copy of a car, if it's still the same one on our own list (a despawned car's pointer can be reused)
static bool destroy_own(void *vehicle, uint32_t game_id, bool *alive) {
    static game_car cars[MAX_CARS];
    int count = traffic_read_cars(cars, MAX_CARS);
    *alive = false;
    for (int i = 0; i < count && !*alive; i++) *alive = cars[i].vehicle == vehicle && cars[i].id == game_id && cars[i].mode == 0;
    return *alive && traffic_own_despawn(vehicle);
}
static void destroy_taken() {
    if (!g_taken_count) return;
    int destroyed = 0;
    bool alive;
    for (int i = 0; i < g_taken_count; i++) destroyed += destroy_own(g_taken[i].vehicle, g_taken[i].game_id, &alive);
    g_host->log("[traffic] handover: unpaused; destroyed %d of our %d cars that others took", destroyed, g_taken_count);
    g_taken_count = 0;
}

// ---- entry points ----
void traffic_send_frame(const ot_state *s, bool joined, bool own_traffic) {
    if (s->paused && !g_paused) g_paused_at = s->time_s;
    g_paused = s->paused != 0;
    if (!g_paused) destroy_taken();
    // We send our cars as the single traffic owner, or under --traffic shared whenever our own traffic runs
    bool shared = net::traffic_shared();
    bool owner = joined && send_wanted() && (shared ? own_traffic : net::traffic_owner() == net::my_id());
    if (owner && !g_was_owner) {
        g_host->log("[traffic] sending our AI cars (%s)", shared ? "shared traffic: every player sends" : "we are the traffic owner");
        g_cleared = false;
    }
    if (!owner && g_was_owner) {
        g_host->log("[traffic] no longer sending; forgetting %d sent cars", traffic_send_count());
        forget_sent(shared && joined);  // single owner: the server already told everyone
    }
    g_was_owner = owner;
    bool sends = !g_paused || (net::traffic_handover_pause() && traffic_handover_enabled() && s->time_s - g_paused_at >= PAUSE_HOLD);
    if (owner && sends && s->time_s >= g_next_state) {
        g_next_state += STATE_PERIOD;  // (from now would add a frame to every gap)
        if (g_next_state <= s->time_s || g_next_state > s->time_s + STATE_PERIOD) g_next_state = s->time_s + STATE_PERIOD;
        if (!g_cleared) {  // a reloaded core: start clean
            net::send_traffic_remove(nullptr, 0, true);
            g_cleared = true;
        }
        owner_frame(s->time_s);
    }
}

bool traffic_send_can_adopt() { return g_was_owner && g_cleared && free_sent(); }

uint32_t traffic_send_adopted(void *vehicle, double now) {
    if (!traffic_send_can_adopt()) return 0;
    game_car car;
    if (!traffic_read_car(vehicle, &car)) return 0;
    double world[3];
    traffic_car_world(car, world);
    sent_car *sent = add_sent(car, world, traffic_sim_now(now));
    if (!sent) return 0;
    sent->seen = true;
    return sent->net_id;
}

bool traffic_send_release(uint32_t net_id) {
    sent_car *sent = nullptr;
    for (auto &entry : g_sent)
        if (entry.used && entry.net_id == net_id) sent = &entry;
    if (!sent) return false;
    sent->used = false;
    net::send_traffic_remove(&net_id, 1, false);  // older receivers drop it; newer ones renamed it already
    if (g_paused && net::traffic_handover_pause() && g_taken_count < MAX_CARS) {
        g_taken[g_taken_count++] = {sent->vehicle, sent->game_id};
        g_host->log("[traffic] handover: our car %u went to another player while we're paused", net_id);
        return true;
    }
    bool alive, destroyed = destroy_own(sent->vehicle, sent->game_id, &alive);
    g_host->log("[traffic] handover: our car %u went to another player; %s", net_id,
                destroyed ? "destroyed our copy" : alive ? "FAILED to destroy our copy" : "it was gone already");
    return destroyed;
}

void traffic_send_give_up(uint32_t net_id) {
    if (!g_paused) return;  // it drives again already
    for (auto &entry : g_sent) {
        if (!entry.used || entry.net_id != net_id) continue;
        entry.used = false;  // found again, with a new id, once we unpause
        net::send_traffic_remove(&net_id, 1, false);
        g_host->log("[traffic] handover: nobody can take our car %u while we're paused; not sending it", net_id);
    }
}

void traffic_send_status() {
    g_host->log("[traffic] owner %u%s; we are %u; sending %s%s, %d cars sent", net::traffic_owner(),
                net::traffic_shared() ? " (shared: everyone sends)" : "", net::my_id(), send_wanted() ? "on" : "off",
                g_send_cmd < 0 ? " (auto)" : "", traffic_send_count());
}

bool traffic_send_cmd(const char *args) {
    if (!strcmp(args, "net off")) {
        g_send_cmd = 0;
        if (traffic_send_count()) forget_sent(true);
        g_host->log("[traffic] sending off");
    } else if (!strcmp(args, "net auto")) {
        g_send_cmd = -1;
        g_cleared = false;
        g_host->log("[traffic] sending automatic (on under --traffic shared)");
    } else if (!strcmp(args, "net on")) {
        g_send_cmd = 1;
        g_cleared = false;
        g_host->log("[traffic] sending on");
    } else {
        return false;
    }
    return true;
}

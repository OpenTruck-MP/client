// Handover (docs/09 "Handover"): a received car becomes one of our own AI cars and drives on from where it is. Convoy's takeover
// 0x1408e01b0 (1.61.3.18 0x1408e08d0) does it for cars on its pending list, but only with a live session, and leaves them in
// handed-over lists (mode 4) for its transfer messages. We do the same steps and end with a plain own car (mode 0, own list), so
// the game's own despawn rules and our sender treat it like any other:
//   lane = 0x140981010(wire lane field), dist clamped to the lane's length, id = mgr+0x5d4++, activate 0x140922df0(car, lane,
//   dist, id) (reads the start pose and speed from the car's netobj), then unlink our netobj, body state 3 -> 1 (AI drive),
//   pending/remote list -> own list, per-type count ++, mode 0.
// The owner side reads a car's lane like the game's car sync 0x14092e1b0: car+0x88 lane object, car+0x90 distance, encoded
// with 0x140980df0 into {u64 item, u16 lane, u8 kind} (the decoder reads only those).
// Step 1: `traffic lane` (read-only: encode + decode every near own car, compare) and `traffic adopt test` (single PC: the
// nearest own car is replaced by a pool car on its spot, which is then adopted with the original's lane).
// Step 2, the network side (--traffic shared, docs/04 "Traffic"): owners send TRAFFIC_LANE (traffic_send.cpp), the server
// offers a car to the player next to it (TRAFFIC_HANDOVER); we adopt our drawn copy, register it with our sender under a new
// id and answer done (else refused). The server relays done to the others: the old owner destroys its copy
// (traffic_send_release), everyone else renames the car in place (traffic_recv_rename). `traffic handover on|off`.
// Game thread; every game call under SEH. 1.61.3.1 VAs (addrmap translates).
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "traffic.h"
#include "traffic_cars.h"
#include "../core_internal.h"
#include "../net/net.h"

using namespace game;

constexpr uint64_t TRAFFIC_MGR_PTR = 0x1436b8dc0, FN_CAR_ACTIVATE = 0x140922df0, FN_LANE_ENCODE = 0x140980df0,
                   FN_LANE_DECODE = 0x140981010, FN_OWN_DESPAWN = 0x14056bb80, VT_TRAFFIC_CAR = 0x1422da610;
// traffic_ai_vehicle_t
constexpr car_off CAR_PLACE{0x28}, CAR_TYPE{0x70}, CAR_LANE{0x88}, CAR_LANE_DIST{0x90}, CAR_MODEL{0x210}, CAR_BODY{0x238},
                 CAR_VIS{0x248}, CAR_NETOBJ{0x250}, CAR_388{0x388}, CAR_MODE{0x389}, CAR_SPEED{0x434}, CAR_ACCEL{0x438}, CAR_STATUS{0x4b8};
constexpr uint64_t CAR_LOST_LANE = 0x1000000;  // in CAR_STATUS: the game removes an own car that has it (docs/09 "Handover")
constexpr size_t VIS_NETOBJ = 0x08, MODEL_FLAGS = 0x1b8;
constexpr uint32_t MODEL_BUILT = 0xe0000;
// lane object: vt+0x10 = still valid, +0x70 = length (m)
constexpr size_t V_LANE_VALID = 0x10, LANE_LENGTH = 0x70;
// ai_vehicle netobj: +0x1e4 the speed field's value (activate: car+0x434 = min(definition max speed, this)), +0x318 the car
constexpr size_t NETOBJ_SPEED = 0x1e4, AIV_CAR = 0x318;
// body: vt+0x50 set_state(int 1..6; 1 = AI drive along the lane, 3 = remote kinematic), +0x70 speed (m/s)
constexpr size_t V_BODY_SET_STATE = 0x50, BODY_SPEED = 0x70;
// traffic manager: own list +0xf0 ({car, u64 0} entries; +8 data, +0x10 size, +0x18 capacity, vt+0x18 = reserve(n)), pending
// +0x190 and remote +0x168 (8-byte entries, same layout), per-type counts +0x28 (data +0x30, size +0x38, 16-byte entries, count
// at +8), next car id +0x5d4
constexpr traffic_off MGR_OWN{0xf0}, MGR_REMOTE{0x168}, MGR_PENDING{0x190}, MGR_TYPES{0x28}, MGR_NEXT_ID{0x5d4};
constexpr size_t LIST_DATA = 0x08, LIST_SIZE = 0x10, LIST_CAP = 0x18, V_LIST_RESERVE = 0x18;
constexpr uint64_t NO_ITEM = ~0ull;
// trailers (traffic_ai_trailer.cpp): ai_trailer netobj +0x280 its trailer; trailer +0x130 its netobj, +0x120 body
constexpr size_t AIT_TRAILER_LINK = 0x280, TRAILER_NETOBJ = 0x130, TRAILER_BODY = 0x120;

static uint8_t *traffic_mgr() { return *(uint8_t **)game_addr(TRAFFIC_MGR_PTR); }
static uint8_t *g_adopted;  // the last adopted car (`traffic adopt info`)
static bool g_enabled = true;  // `traffic handover on|off`: TC_HANDOVER in our caps, offers taken
static bool g_paused;
static struct { uint8_t *car; uint32_t id; double at; } g_watch;  // the last adopted car: still ours a second later?
static double g_now;
static bool g_make_room = true;   // `traffic handover room on|off`
static bool g_clear_lost = true;  // `traffic adopt fix on|off`
static uint64_t g_taken, g_refused, g_given, g_renamed_seen;
constexpr float LANE_SLACK = 3;  // metres a handed-over car may be past either end of its lane (else the lane is not its own)

bool traffic_car_lane(void *vehicle, traffic_lane *out, float *dist) {
    __try {
        uint8_t *car = (uint8_t *)vehicle, *lane = *(uint8_t **)(car + CAR_LANE);
        if (!lane || !vcall<bool>(lane, V_LANE_VALID)) return false;
        memset(out, 0, sizeof *out);
        out->item = NO_ITEM;
        game_fn<void(void *, void *)>(FN_LANE_ENCODE)(out, lane);
        *dist = *(float *)(car + CAR_LANE_DIST);
        return out->item != NO_ITEM;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
static uint8_t *resolve_lane(const traffic_lane &ref) {
    __try {
        traffic_lane copy = ref;  // the decoder takes a pointer to the field
        uint8_t *lane = game_fn<uint8_t *(void *)>(FN_LANE_DECODE)(&copy);
        return lane && vcall<bool>(lane, V_LANE_VALID) ? lane : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

static bool list_remove(uint8_t *list, void *car) {  // 8-byte entry list: shift the rest down
    void **data = *(void ***)(list + LIST_DATA);
    uint64_t &size = *(uint64_t *)(list + LIST_SIZE);
    for (uint64_t i = 0; data && i < size; i++)
        if (data[i] == car) {
            memmove(data + i, data + i + 1, (size - i - 1) * sizeof(void *));
            size--;
            return true;
        }
    return false;
}
static bool own_room(uint8_t *mgr) {  // room for one more own car (grows the list if it can)
    uint8_t *list = mgr + MGR_OWN;
    uint64_t size = *(uint64_t *)(list + LIST_SIZE);
    return size + 1 <= *(uint64_t *)(list + LIST_CAP) || vcall<bool>(list, V_LIST_RESERVE, size + 1);
}
static bool own_push(uint8_t *mgr, void *car) {  // as the normal spawn 0x140569cc0 does
    uint8_t *list = mgr + MGR_OWN;
    uint64_t size = *(uint64_t *)(list + LIST_SIZE);
    if (!own_room(mgr)) return false;
    uint64_t *entry = (uint64_t *)(*(uint8_t **)(list + LIST_DATA) + size * 16);
    entry[0] = (uint64_t)car;
    entry[1] = 0;
    *(uint64_t *)(list + LIST_SIZE) = size + 1;
    return true;
}

// The adoption itself. The pool slot must be fully up (traffic_ai_peek); on success the slot is forgotten (the car is ours).
static const char *adopt_guarded(int slot, const traffic_lane &ref, float dist, float speed) {
    uint8_t *car, *netobj, *mgr;
    if (!traffic_ai_peek(slot, &car, &netobj, &mgr)) return "pool car not ready";
    const char *step = "lane";
    __try {
        uint8_t *lane = resolve_lane(ref);
        if (!lane) return "lane not found in this world";
        float length = *(float *)(lane + LANE_LENGTH);
        if (dist < -LANE_SLACK || dist > length + LANE_SLACK) return "the car is off that lane by now";
        dist = dist < 0 ? 0 : dist > length ? length : dist;
        uint32_t type = *(uint32_t *)(car + CAR_TYPE);
        if (type >= *(uint64_t *)(mgr + MGR_TYPES + LIST_SIZE)) return "car type outside the manager's type table";
        // Before anything that can't be undone: a car activated but left off the own list is a zombie the game's traffic arrays
        // still point at, and it crashed the game later (call into a stale vtable, 2026-10-20). Nothing between here and own_push
        // adds to the own list.
        if (!own_room(mgr)) {
            placement_t at;
            memcpy(&at, car + CAR_PLACE, sizeof at);
            double incoming[3] = {world_x(at), at.y, world_z(at)};
            if (!g_make_room || !traffic_make_room(incoming, g_now) || !own_room(mgr)) return "own list full";
        }
        // a pool car on a lane (`traffic ailane`) leaves it first: the activate attaches with no check, and a car listed on a
        // lane twice stays listed after its detach (docs/09 "Lane attachment for received cars")
        uint64_t before = *(uint64_t *)(car + CAR_STATUS);
        if (const char *why = traffic_ai_lane_release(slot)) return why;
        uint64_t released = *(uint64_t *)(car + CAR_STATUS);
        bool pending = list_remove(mgr + MGR_PENDING, car);
        if (!pending && !list_remove(mgr + MGR_REMOTE, car)) return "car on neither the pending nor the remote list";
        uint8_t *tnet[3];
        int trailers = traffic_ai_trailer_netobjs(slot, tnet, 3);
        traffic_ai_forget(slot);  // from here on the pool never touches it again
        step = "activate";
        *(float *)(netobj + NETOBJ_SPEED) = speed;  // the pose fields already hold the car's pose (we write them every frame)
        uint32_t id = (*(uint32_t *)(mgr + MGR_NEXT_ID))++;
        game_fn<void(void *, void *, float, uint32_t)>(FN_CAR_ACTIVATE)(car, lane, dist, id);
        uint64_t activated = *(uint64_t *)(car + CAR_STATUS);
        if (g_clear_lost && *(uint8_t **)(car + CAR_LANE) == lane) *(uint64_t *)(car + CAR_STATUS) &= ~CAR_LOST_LANE;  // leaving the lane set it, the activate doesn't clear it
        step = "unlink";
        *(void **)(car + CAR_NETOBJ) = nullptr;
        *(void **)(car + CAR_VIS + VIS_NETOBJ) = nullptr;
        *(void **)(netobj + AIV_CAR) = nullptr;
        step = "body";
        if (uint8_t *body = *(uint8_t **)(car + CAR_BODY)) vcall<void>(body, V_BODY_SET_STATE, 1);
        step = "trailers";  // the activate placed them from their netobjs (0x14095a640); now they are plain trailers of an own car
        *(void **)(netobj + NETOBJ_CHILD) = nullptr;
        for (int k = 0; k < trailers; k++) {
            if (uint8_t *trailer = *(uint8_t **)(tnet[k] + AIT_TRAILER_LINK)) {
                *(void **)(trailer + TRAILER_NETOBJ) = nullptr;
                if (uint8_t *body = *(uint8_t **)(trailer + TRAILER_BODY)) vcall<void>(body, V_BODY_SET_STATE, 1);
            }
            *(void **)(tnet[k] + AIT_TRAILER_LINK) = nullptr;
            *(void **)(tnet[k] + NETOBJ_CHILD) = nullptr;
            vcall<void *>(tnet[k], V_DESTROY, 1u);
        }
        step = "lists";
        if (!own_push(mgr, car)) return "own list full after the room check (car activated but not listed: leaked)";
        (*(int32_t *)(*(uint8_t **)(mgr + MGR_TYPES + LIST_DATA) + type * 16 + 8))++;
        car[CAR_MODE] = 0;
        step = "netobj";
        vcall<void *>(netobj, V_DESTROY, 1u);  // frees only its own +0x78 member (docs/09); the car no longer points at it
        g_adopted = car;
        g_host->log("[traffic] adopt: car %p is ours: id %u, lane %llx/%u kind %u at %.1f of %.1f m (%s list), speed %.1f m/s, status %llx > %llx > %llx", car, id,
                    (unsigned long long)ref.item, ref.lane, ref.kind, dist, length, pending ? "pending" : "remote", speed,
                    (unsigned long long)before, (unsigned long long)released, (unsigned long long)activated);
        g_watch = {car, id, g_now + 1};
        return nullptr;
    } __except (fault_filter(GetExceptionInformation())) {
        static char msg[160];
        snprintf(msg, sizeof msg, "FAULT at step '%s' (0x%08x at game VA 0x%llx, data %p, car %p)", step, g_fault_code,
                 (unsigned long long)(g_fault_ip - module_base + 0x140000000ull), (void *)g_fault_addr, car);
        return msg;
    }
}

// ---- `traffic lane`: read-only check of the lane read/encode/decode on the game's own cars ----
static void lane_check(const ot_state *s) {
    uint8_t *mgr = traffic_mgr();
    if (!mgr) {
        g_host->log("[traffic] lane: no traffic manager");
        return;
    }
    int ok = 0, shown = 0;
    __try {
        uint8_t *data = *(uint8_t **)(mgr + MGR_OWN + LIST_DATA);
        uint64_t count = *(uint64_t *)(mgr + MGR_OWN + LIST_SIZE);
        for (uint64_t i = 0; data && i < count && i < 256; i++) {
            uint8_t *car = *(uint8_t **)(data + i * 16);
            if (!car || *(void **)car != (void *)game_addr(VT_TRAFFIC_CAR)) continue;
            placement_t p;
            memcpy(&p, car + CAR_PLACE, sizeof p);
            double dx = world_x(p) - s->x, dz = world_z(p) - s->z, d = sqrt(dx * dx + dz * dz);
            if (d > 300) continue;
            traffic_lane ref;
            float dist = 0;
            bool have = traffic_car_lane(car, &ref, &dist);
            uint8_t *back = have ? resolve_lane(ref) : nullptr, *lane = *(uint8_t **)(car + CAR_LANE);
            ok += have && back == lane;
            if (shown++ < 12)
                g_host->log("[traffic] lane: car %p at %.0f m: %s item %llx lane %u kind %u dist %.1f; decodes to %p (car has %p) %s", car, d,
                            have ? "" : "NO LANE", have ? (unsigned long long)ref.item : 0ull, have ? ref.lane : 0, have ? ref.kind : 0, dist,
                            back, lane, have && back == lane ? "OK" : "MISMATCH");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[traffic] lane: fault while reading");
    }
    g_host->log("[traffic] lane: %d of %d cars within 300 m round-trip OK", ok, shown);
}

// ---- `traffic adopt test`: replace the nearest own car by a pool car and adopt it with the original's lane ----
static struct {
    bool active, on_lane;
    int slot;
    traffic_lane lane;
    float dist, speed;
    double started;
} g_test;

static void start_test(const ot_state *s, bool on_lane) {
    if (g_test.active) {
        g_host->log("[traffic] adopt: a test is running");
        return;
    }
    uint8_t *mgr = traffic_mgr(), *best = nullptr;
    double best_d = 1e18;
    if (!mgr || !build_ok()) {
        g_host->log("[traffic] adopt: no traffic manager (or unknown build)");
        return;
    }
    __try {
        uint8_t *data = *(uint8_t **)(mgr + MGR_OWN + LIST_DATA);
        uint64_t count = *(uint64_t *)(mgr + MGR_OWN + LIST_SIZE);
        for (uint64_t i = 0; data && i < count && i < 256; i++) {
            uint8_t *car = *(uint8_t **)(data + i * 16);
            if (!car || *(void **)car != (void *)game_addr(VT_TRAFFIC_CAR) || car[CAR_MODE] != 0) continue;
            uint8_t *model = *(uint8_t **)(car + CAR_MODEL);
            if (!model || (*(uint32_t *)(model + MODEL_FLAGS) & MODEL_BUILT) != MODEL_BUILT) continue;
            placement_t p;
            memcpy(&p, car + CAR_PLACE, sizeof p);
            double dx = world_x(p) - s->x, dz = world_z(p) - s->z, d = sqrt(dx * dx + dz * dz);
            traffic_lane ref;
            float dist;
            if (d > 20 && d < 400 && d < best_d && traffic_car_lane(car, &ref, &dist)) best_d = d, best = car;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        best = nullptr;
    }
    if (!best) {
        g_host->log("[traffic] adopt: no own car with a lane 20..400 m away (traffic on?)");
        return;
    }
    char chain[128];
    uint16_t variant;
    uint32_t seed;
    placement_t place;
    float speed = 0;
    if (!traffic_car_spec(best, chain, sizeof chain, &variant, &seed) || !traffic_car_lane(best, &g_test.lane, &g_test.dist)) {
        g_host->log("[traffic] adopt: couldn't read the car's spec/lane");
        return;
    }
    __try {
        memcpy(&place, best + CAR_PLACE, sizeof place);
        if (uint8_t *body = *(uint8_t **)(best + CAR_BODY)) speed = *(float *)(body + BODY_SPEED);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    int slot = traffic_ai_spawn(chain, variant, seed, place);
    if (slot < 0) {
        g_host->log("[traffic] adopt: pool spawn of '%s' failed", chain);
        return;
    }
    __try {
        game_fn<void(void *, void *)>(FN_OWN_DESPAWN)(mgr, best);
    } __except (fault_filter(GetExceptionInformation())) {
        g_host->log("[traffic] adopt: FAULT despawning the original; pool car stays");
        return;
    }
    g_test = {true, on_lane, slot, g_test.lane, g_test.dist, speed > 0 && speed < 60 ? speed : 0, s->time_s};
    g_host->log("[traffic] adopt: replaced car %p (%s, %.0f m away, %.1f m/s) by pool slot %d; adopting it once it is up", best, chain, best_d,
                g_test.speed, slot);
}

bool traffic_own_despawn(void *car) {
    uint8_t *mgr = traffic_mgr();
    if (!mgr || !build_ok()) return false;
    __try {
        game_fn<void(void *, void *)>(FN_OWN_DESPAWN)(mgr, car);
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        g_host->log("[traffic] handover: FAULT despawning our car %p", car);
        return false;
    }
}
bool traffic_handover_enabled() { return g_enabled; }

// ---- the network side ----
// Cars we took, to say done again when the server didn't hear it (it offers them again then).
static struct { uint16_t from; uint32_t car, new_car; double at; } g_took[32];
static int g_took_next;

static void on_offer(const otp::traffic_handover_body &offer) {
    for (auto &took : g_took)
        if (took.new_car && took.from == offer.from && took.car == offer.car && g_now - took.at < 60) {
            otp::traffic_handover_body again = {otp::TH_DONE, took.from, took.car, took.new_car};
            net::send_traffic_raw(otp::TRAFFIC_HANDOVER, &again, sizeof again);
            return;
        }
    const char *why = nullptr;
    int slot = -1;
    traffic_lane lane;
    float dist = 0, speed = 0;
    uint8_t *car = nullptr, *netobj, *mgr;
    if (!g_enabled) why = "handover is off here";
    else if (g_paused && net::traffic_handover_pause()) why = "we are paused";
    else if (!traffic_send_can_adopt()) why = "we are not sending traffic";
    else if (traffic_recv_take(offer.from, offer.car, &slot, &lane, &dist, &speed, &why)) {
        why = traffic_ai_peek(slot, &car, &netobj, &mgr) ? adopt_guarded(slot, lane, dist, speed) : "pool car not ready";
        if (!traffic_ai_alive(slot)) traffic_recv_release(offer.from, offer.car);  // the pool let go of it (adopted, or lost on the way)
    }
    uint32_t new_car = 0;
    if (!why && !(new_car = traffic_send_adopted(car, g_now))) {
        why = "adopted, but the sender couldn't take it (destroyed it again)";
        traffic_own_despawn(car);
    }
    otp::traffic_handover_body reply = {why ? otp::TH_REFUSED : otp::TH_DONE, offer.from, offer.car, new_car};
    net::send_traffic_raw(otp::TRAFFIC_HANDOVER, &reply, sizeof reply);
    if (why) {
        g_refused++;
        g_host->log("[traffic] handover: refused car %u of player %u: %s", offer.car, offer.from, why);
    } else {
        g_taken++;
        g_took[g_took_next++ % 32] = {offer.from, offer.car, new_car, g_now};
        g_host->log("[traffic] handover: took car %u of player %u as our car %u (lane %llx/%u, %.1f m along, %.1f m/s)", offer.car,
                    offer.from, new_car, (unsigned long long)lane.item, lane.lane, dist, speed);
    }
}
static void on_done(uint16_t new_owner, const otp::traffic_handover_body &msg) {
    if (!new_owner || new_owner == net::my_id() || !msg.new_car) return;
    if (msg.from == net::my_id()) {
        traffic_send_release(msg.car);
        g_given++;
    } else {
        traffic_recv_rename(msg.from, msg.car, new_owner, msg.new_car);
        g_renamed_seen++;
    }
}
static void on_raw(uint8_t type, uint16_t player, const uint8_t *body, int body_len) {
    if (type == otp::TRAFFIC_LANE) {
        otp::traffic_lane_head head;
        if (body_len < (int)sizeof head) return;
        memcpy(&head, body, sizeof head);
        if (head.count > otp::MAX_TRAFFIC_LANES || body_len < (int)(sizeof head + head.count * sizeof(otp::traffic_lane_car))) return;
        uint32_t cars[otp::MAX_TRAFFIC_LANES];
        traffic_lane lanes[otp::MAX_TRAFFIC_LANES] = {};
        float dists[otp::MAX_TRAFFIC_LANES];
        for (int i = 0; i < head.count; i++) {
            otp::traffic_lane_car wire;
            memcpy(&wire, body + sizeof head + i * sizeof wire, sizeof wire);
            cars[i] = wire.car;
            lanes[i].item = wire.item;
            lanes[i].lane = wire.lane;
            lanes[i].kind = wire.kind;
            dists[i] = wire.dist;
        }
        traffic_recv_lanes(player, head.time_ms, cars, lanes, dists, head.count);
    } else if (type == otp::TRAFFIC_TRAILERS) {
        otp::traffic_trailers_head head;
        if (body_len < (int)sizeof head) return;
        memcpy(&head, body, sizeof head);
        int at = sizeof head;
        for (int i = 0; i < head.count && at + 5 <= body_len; i++) {
            uint32_t car;
            memcpy(&car, body + at, 4);
            int n = body[at + 4];
            at += 5;
            if (n < 1 || n > otp::MAX_TRAFFIC_TRAILERS || at + n * (int)sizeof(otp::traffic_trailer_pose) > body_len) return;
            placement_t places[otp::MAX_TRAFFIC_TRAILERS];
            for (int k = 0; k < n; k++) {
                otp::traffic_trailer_pose pose;
                memcpy(&pose, body + at, sizeof pose);
                at += sizeof pose;
                places[k] = from_world(pose.pos[0] / 100.0, pose.pos[1] / 100.0, pose.pos[2] / 100.0, pose.q[0] / 32767.0f, pose.q[1] / 32767.0f,
                                       pose.q[2] / 32767.0f, pose.q[3] / 32767.0f);
            }
            traffic_recv_trailers(player, head.time_ms, car, n, places);
        }
    } else if (type == otp::TRAFFIC_HANDOVER) {
        otp::traffic_handover_body msg;
        if (body_len < (int)sizeof msg) return;
        memcpy(&msg, body, sizeof msg);
        if (msg.op == otp::TH_OFFER && !player) on_offer(msg);
        else if (msg.op == otp::TH_DONE) on_done(player, msg);
        else if (msg.op == otp::TH_REFUSED && !player && msg.from == net::my_id()) traffic_send_give_up(msg.car);
    }
}
void traffic_handover_init() { net::set_traffic_raw_handler(on_raw); }
void traffic_handover_shutdown() { net::set_traffic_raw_handler(nullptr); }

void traffic_handover_frame(const ot_state *s) {
    g_now = s->time_s;
    g_paused = s->paused != 0;
    net::set_traffic_caps((uint8_t)(otp::TC_SHARED | (g_enabled ? otp::TC_HANDOVER | otp::TC_HANDOVER_PAUSE : 0)));
    if (g_watch.car && g_now >= g_watch.at) {
        static game_car cars[MAX_CARS];
        int count = traffic_read_cars(cars, MAX_CARS);
        bool there = false;
        for (int i = 0; i < count && !there; i++) there = cars[i].vehicle == g_watch.car && cars[i].id == g_watch.id;
        g_host->log("[traffic] adopt: a second later car %p (id %u) is %s", g_watch.car, g_watch.id, there ? "still ours" : "GONE, the game removed it");
        g_watch.car = nullptr;
    }
    if (!g_test.active) return;
    uint8_t *car, *netobj, *mgr;
    if (!traffic_ai_alive(g_test.slot)) {
        g_host->log("[traffic] adopt: the pool car went away before the adoption");
        g_test.active = false;
        return;
    }
    if (!traffic_ai_peek(g_test.slot, &car, &netobj, &mgr)) {
        if (s->time_s - g_test.started > 5) {
            g_host->log("[traffic] adopt: pool car not up after 5 s; giving up (it stays a pool car)");
            g_test.active = false;
        }
        return;
    }
    if (g_test.on_lane) {  // as a received car: on the owner's lane first
        traffic_ai_set_lane(g_test.slot, &g_test.lane, g_test.dist, g_test.speed);
        if (!traffic_ai_lane_attached(g_test.slot) && s->time_s - g_test.started < 5) return;
    }
    g_test.active = false;
    const char *err = adopt_guarded(g_test.slot, g_test.lane, g_test.dist, g_test.speed);
    if (err) g_host->log("[traffic] adopt: FAILED: %s", err);
}

// `traffic adopt info`: the adopted car's AI-relevant fields next to the nearest normal own car's
static void car_info(const char *what, uint8_t *car) {
    __try {
        uint8_t *body = *(uint8_t **)(car + CAR_BODY), *road = *(uint8_t **)(car + 0x80 + 8);
        placement_t p;
        memcpy(&p, car + CAR_PLACE, sizeof p);
        g_host->log("[traffic] adopt info %s %p: mode %u vis %02x id %u pos (%.1f, %.1f) lane %p dist %.1f road %p netobj %p speed lim %.1f "
                    "+0x438 %.2f | body state %u flags %02x speed %.2f accel %.2f actor %p",
                    what, car, car[CAR_MODE], car[CAR_388], *(uint32_t *)(car + 0x420), world_x(p), world_z(p), *(void **)(car + CAR_LANE),
                    *(float *)(car + CAR_LANE_DIST), road, *(void **)(car + CAR_NETOBJ), *(float *)(car + CAR_SPEED), *(float *)(car + CAR_ACCEL),
                    body ? *(uint32_t *)(body + 0x18) : 0xffffffffu, body ? body[0x1c] : 0xffu, body ? *(float *)(body + 0x70) : 0.0f,
                    body ? *(float *)(body + 0x74) : 0.0f, body ? *(void **)(body + 0x20) : nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[traffic] adopt info %s %p: fault while reading", what, car);
    }
}
static void adopt_info(const ot_state *s) {
    if (g_adopted) car_info("adopted", g_adopted);
    uint8_t *mgr = traffic_mgr(), *best = nullptr;
    double best_d = 1e18;
    __try {
        uint8_t *data = mgr ? *(uint8_t **)(mgr + MGR_OWN + LIST_DATA) : nullptr;
        uint64_t count = mgr ? *(uint64_t *)(mgr + MGR_OWN + LIST_SIZE) : 0;
        for (uint64_t i = 0; data && i < count && i < 256; i++) {
            uint8_t *car = *(uint8_t **)(data + i * 16);
            if (!car || car == g_adopted || *(void **)car != (void *)game_addr(VT_TRAFFIC_CAR)) continue;
            placement_t p;
            memcpy(&p, car + CAR_PLACE, sizeof p);
            double dx = world_x(p) - s->x, dz = world_z(p) - s->z, d = dx * dx + dz * dz;
            if (d < best_d) best_d = d, best = car;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    if (best) car_info("normal", best);
}

static void room_cmd(const ot_state *s, const char *args) {
    if (!strcmp(args, "on") || !strcmp(args, "off")) g_make_room = !strcmp(args, "on");
    if (!strcmp(args, "test")) {  // drop one as if the list was full
        static game_car cars[MAX_CARS];
        double here[3] = {s->x, s->y, s->z};
        int before = traffic_read_cars(cars, MAX_CARS);
        bool ok = traffic_make_room(here, s->time_s);
        g_host->log("[traffic] handover room test: %s, own cars %d -> %d", ok ? "made room" : "no car to drop", before, traffic_read_cars(cars, MAX_CARS));
    }
    g_host->log("[traffic] handover: making room when our list is full is %s", g_make_room ? "on" : "off");
}

void traffic_handover_cmd(const ot_state *s, const char *args) {
    if (!strncmp(args, "handover room", 13)) room_cmd(s, args[13] ? args + 14 : "");
    else if (!strncmp(args, "handover", 8)) {
        if (!strcmp(args, "handover on") || !strcmp(args, "handover off")) g_enabled = !strcmp(args, "handover on");
        g_host->log("[traffic] handover %s: %llu cars taken, %llu offers refused, %llu given away, %llu renames seen", g_enabled ? "on" : "off",
                    (unsigned long long)g_taken, (unsigned long long)g_refused, (unsigned long long)g_given,
                    (unsigned long long)g_renamed_seen);
    } else if (!strcmp(args, "adopt info")) adopt_info(s);
    else if (!strcmp(args, "lane")) lane_check(s);
    else if (!strcmp(args, "adopt test") || !strcmp(args, "adopt test lane")) start_test(s, !strcmp(args, "adopt test lane"));
    else if (!strcmp(args, "adopt fix on") || !strcmp(args, "adopt fix off")) {
        g_clear_lost = !strcmp(args, "adopt fix on");
        g_host->log("[traffic] adopt: clearing the lost-lane mark is %s", g_clear_lost ? "on" : "off");
    }
    else g_host->log("[traffic] usage: traffic lane | traffic adopt test [lane]|info|fix on|off | traffic handover [on|off] | traffic handover room [on|off|test]");
}

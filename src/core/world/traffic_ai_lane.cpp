// Received cars on the game's lanes (docs/09 "Lane attachment for received cars"): our own AI finds the car ahead through lane
// occupancy (each car's road-item link car+0x80 in the lane's sorted actor array), so a pool car that only gets a pose is
// invisible to it and our AI drives into the other game's cars. Convoy's receive path does it with 0x14092e900 (1.61.3.18
// 0x14092f010): it reads the netobj's lane field (+0x1a8 item, +0x1b0 lane, +0x1b2 kind, +0x1b8 dist; the format TRAFFIC_LANE
// already carries) and attaches the car, moves it along the lane (re-sorting it) or re-lanes it. Per pool car and frame, with a
// fresh lane from the owner: write the field, call it, and set the speed fields as convoy's remote update does (the AI behind
// reads them). No lane / stale / not loaded here / too far past the lane's end: detach (0x140ad00f0). Despawns detach by
// themselves (the remote destroy runs the car's vt+0x28, which detaches before the car is queued for freeing). `traffic ailane
// on|off|info`. Game thread; every game call under SEH. 1.61.3.1 VAs (addrmap translates).
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "traffic_ai_internal.h"

bool g_ailane = true;  // on since 2026-10-20 20:15 (queue test passed in-game; `traffic ailane off` = pose-only, as before)

constexpr uint64_t FN_LANE_APPLY = 0x14092e900, FN_LINK_DETACH = 0x140ad00f0, FN_LANE_DECODE_AI = 0x140981010;
// traffic_ai_vehicle_t: +0x80 road-item link (+0x08 lane object = car+0x88, +0x10 distance = car+0x90), +0x410 definition (+0x248
// max speed), +0x434 speed, +0x438 acceleration (convoy's remote update: from netobj +0x1e4 / +0xd4)
constexpr size_t DEF_MAX_SPEED = 0x248;
constexpr car_off CAR_LINK{0x80}, CAR_LANE_OBJ{0x88}, CAR_LANE_AT{0x90}, CAR_DEF{0x410}, CAR_SPEED{0x434}, CAR_ACCEL{0x438};
constexpr uint64_t VT_AI_CAR = 0x1422da610;  // traffic_ai_vehicle_t (the actor arrays also hold other actors, e.g. player vehicles)
// What the game's lane callbacks dereference without a check (docs/09): +0x4f0 lane listener (vt+0x20 on every attach), +0x1a8
// sentinel list (distance changed)
constexpr car_off CAR_LANE_LISTENER{0x4f0}, CAR_DIST_LIST{0x1a8};
constexpr size_t NETOBJ_LANE = 0x1a8, NETOBJ_LANE_NUM = 0x1b0, NETOBJ_LANE_KIND = 0x1b2, NETOBJ_LANE_DIST = 0x1b8, NETOBJ_SPEED_F = 0x1e4,
                 NETOBJ_ACCEL = 0xd4;
// body *(car+0x238): +0x1c bit 0 active, +0x70 speed, +0x74 acceleration
constexpr size_t BODY_SPEED_F = 0x70, BODY_ACCEL = 0x74;
// lane object: vt+0x10 valid, +0x10 flags (bit 21: the actors live on the lane at +0x78), +0x20/+0x28 actor array (car pointers,
// sorted by distance), +0x70 length
constexpr size_t V_LANE_OK = 0x10, LANE_FLAGS = 0x10, LANE_MASTER = 0x78, LANE_ACTORS = 0x20, LANE_ACTOR_COUNT = 0x28, LANE_LEN = 0x70;
constexpr float LANE_OVERRUN = 30;  // metres past either end of the owner's lane before we stop claiming it (the car turned off)

static uint64_t g_attached_new, g_detached, g_not_here, g_overrun, g_guard_failed, g_faults, g_applies;

static uint8_t *decode(const traffic_lane &ref) {
    traffic_lane copy = ref;  // the decoder reads the field through a pointer
    uint8_t *lane = game_fn<uint8_t *(void *)>(FN_LANE_DECODE_AI)(&copy);
    return lane && vcall<bool>(lane, V_LANE_OK) ? lane : nullptr;
}
static void detach(uint8_t *car) {
    game_fn<void(void *)>(FN_LINK_DETACH)(car + CAR_LINK);
    g_detached++;
}

// The car's item list (traffic items ahead on its trajectory: rules, gates, other actors): allocator object +0x198 (vt+0x10 =
// free node), count +0x1a0, sentinel +0x1a8 (next +0, prev +8); node +0x10 object, +0x24 flags (bit 27: registered with the
// object). Attaching fills it (the lane-changed callback ends in 0x14094d370); an own car prunes it every frame in its AI
// update (car vt+0x18), dropping objects whose vt+0x10 says deleted before the manager frees them one frame later
// (0x14062f940). Our pool cars get no AI update, so a stale node outlived its object and the next walk called into freed
// memory (Linux crash 2026-10-20 19:42, docs/09). They don't drive by AI and need no items: empty the list right after every
// apply, as the game's own clear (0x14094d02f) does, so it is empty between frames.
constexpr size_t ITEMS_COUNT = 0x1a0, ITEMS_HEAD = 0x1a8;
constexpr car_off CAR_ITEMS{0x198}, CAR_ITEM_CUR{0x168}, CAR_ITEM_IDX{0x170}, CAR_ITEM_DIST{0x178};
constexpr size_t NODE_OBJ = 0x10, NODE_FLAGS = 0x24, V_ITEM_VALID = 0x10, V_ITEM_UNREGISTER = 0x68, V_CAR_ITEM_LEFT = 0x110,
                 V_NODE_FREE = 0x10;
static uint64_t g_items_cleared;
static void clear_items(uint8_t *car) {
    uint8_t *head = car + ITEMS_HEAD;
    if (!*(uint64_t *)(car + ITEMS_COUNT)) return;
    *(void **)(car + CAR_ITEM_CUR) = nullptr;
    *(uint32_t *)(car + CAR_ITEM_IDX) = 0;
    *(float *)(car + CAR_ITEM_DIST) = -1.0f;
    for (int guard = 0; *(uint64_t *)(car + ITEMS_COUNT) && guard < 4096; guard++) {
        uint8_t *node = *(uint8_t **)(head + 8);  // from the tail, as the game does
        if (node == head) break;
        uint8_t *obj = *(uint8_t **)(node + NODE_OBJ);
        if (obj && vcall<bool>(obj, V_ITEM_VALID)) {
            if (*(uint32_t *)(node + NODE_FLAGS) >> 27 & 1) vcall<void>(obj, V_ITEM_UNREGISTER, car);
            vcall<void>(car, V_CAR_ITEM_LEFT, node + NODE_OBJ);
        }
        (*(uint64_t *)(car + ITEMS_COUNT))--;
        uint8_t *prev = *(uint8_t **)(node + 8), *next = *(uint8_t **)node;
        *(uint8_t **)prev = next;
        *(uint8_t **)(next + 8) = prev;
        vcall<void>(car + CAR_ITEMS, V_NODE_FREE, node);
        g_items_cleared++;
    }
}

constexpr int MAX_FAULTS = 3;  // then `traffic ailane` switches itself off (the pose-only path stays)

void ai_lane_frame(ai_car &c) {
    uint8_t *car = c.car, *netobj = c.netobj;
    bool want = g_ailane && c.lane_have && !c.lane_fault;
    c.lane_have = false;  // the receiver gives it again every frame
    const char *step = "guard";
    __try {
        if (want && !c.lane_guard) {
            c.lane_guard = *(void **)(car + CAR_LANE_LISTENER) && *(void **)(car + CAR_DIST_LIST) ? 1 : -1;
            if (c.lane_guard < 0) {
                g_guard_failed++;
                g_host->log("[traffic] ailane: car %p lacks what the lane callbacks need (+0x4f0 %p, +0x1a8 %p); never attached", car,
                            *(void **)(car + CAR_LANE_LISTENER), *(void **)(car + CAR_DIST_LIST));
            }
        }
        if (c.lane_guard < 0) want = false;
        bool active = (car[CAR_VIS + VIS_FLAGS] & 7) == 7;  // convoy applies lanes only to active cars (0x14092daa0)
        if (want && active) {
            step = "decode";
            uint8_t *lane = decode(c.lane);
            if (!lane) {
                g_not_here++;
                want = false;
            } else if (c.lane_dist < -LANE_OVERRUN || c.lane_dist > *(float *)(lane + LANE_LEN) + LANE_OVERRUN) {
                g_overrun++;
                want = false;
            }
        }
        uint8_t *attached = *(uint8_t **)(car + CAR_LANE_OBJ);
        if (!want || !active) {
            step = "detach";
            if (attached) detach(car);
            return;
        }
        step = attached ? (attached == decode(c.lane) ? "apply (move)" : "apply (other lane)") : "apply (attach)";
        *(uint64_t *)(netobj + NETOBJ_LANE) = c.lane.item;
        *(uint16_t *)(netobj + NETOBJ_LANE_NUM) = c.lane.lane;
        netobj[NETOBJ_LANE_KIND] = c.lane.kind;
        *(float *)(netobj + NETOBJ_LANE_DIST) = c.lane_dist;
        float speed = c.speed > 0 && c.speed < 100 ? c.speed : 0;
        *(float *)(netobj + NETOBJ_SPEED_F) = speed;
        *(float *)(netobj + NETOBJ_ACCEL) = 0;
        game_fn<void(void *)>(FN_LANE_APPLY)(car);
        g_applies++;
        step = "clear items";
        clear_items(car);
        if (!attached && *(void **)(car + CAR_LANE_OBJ)) g_attached_new++;
        step = "speed";
        uint8_t *body = *(uint8_t **)(car + CAR_238), *def = *(uint8_t **)(car + CAR_DEF);
        if (body && (body[BODY_FLAGS] & 1)) {  // as convoy's remote update (0x14092daa0 after the lane): the AI behind reads it
            float limit = def ? *(float *)(def + DEF_MAX_SPEED) : speed;
            float v = speed < limit ? speed : limit;
            *(float *)(car + CAR_SPEED) = v;
            *(float *)(body + BODY_SPEED_F) = v;
            *(float *)(car + CAR_ACCEL) = 0;
            *(float *)(body + BODY_ACCEL) = 0;
        }
    } __except (fault_filter(GetExceptionInformation())) {
        g_faults++;
        c.lane_fault = true;  // tick_car despawns it (the receiver draws the car again with a fresh pool car)
        g_host->log("[traffic] ailane: FAULT 0x%08x at %p (game VA 0x%llx), data %p, step '%s', car %p, lane %llx/%u kind %u dist %.1f; "
                    "the car is despawned%s",
                    g_fault_code, (void *)g_fault_ip, (unsigned long long)(g_fault_ip - module_base + 0x140000000ull), (void *)g_fault_addr,
                    step, car, (unsigned long long)c.lane.item, c.lane.lane, c.lane.kind, c.lane_dist,
                    g_faults >= MAX_FAULTS && g_ailane ? "; ailane OFF after too many faults" : "");
        if (g_faults >= MAX_FAULTS) g_ailane = false;
    }
}

const char *ai_lane_release(ai_car &c) {
    if (c.lane_fault) return "a lane call faulted on it (its AI state is suspect)";
    __try {
        uint8_t *car = c.car, *lane = *(uint8_t **)(car + CAR_LANE_OBJ);
        if (!lane) return nullptr;
        if (!vcall<bool>(lane, V_LANE_OK)) return "its lane link points at a lane being unloaded";
        detach(car);
        return *(void **)(car + CAR_LANE_OBJ) ? "the lane detach didn't take" : nullptr;
    } __except (fault_filter(GetExceptionInformation())) {
        return "FAULT detaching it from its lane";
    }
}

// `traffic ailane info`: each attached pool car and its neighbours in the lane's actor array (what our AI sees ahead/behind)
static const char *who(uint8_t *other, ai_car *pool, int n) {
    for (int i = 0; i < n; i++)
        if (pool[i].car == other) return "pool";
    if (*(void **)other != (void *)game_addr(VT_AI_CAR)) return "actor";
    return other[CAR_MODE] == 0 ? "own" : "remote";
}
static void lane_info(ai_car *pool, int n) {
    int shown = 0;
    for (int i = 0; i < n && shown < 10; i++) {
        ai_car &c = pool[i];
        if (!c.car) continue;
        __try {
            uint8_t *lane = *(uint8_t **)(c.car + CAR_LANE_OBJ);
            if (!lane) continue;
            shown++;
            uint8_t *master = lane;
            for (int depth = 0; depth < 8 && (*(uint32_t *)(master + LANE_FLAGS) >> 21 & 1); depth++) master = *(uint8_t **)(master + LANE_MASTER);
            uint8_t **actors = *(uint8_t ***)(master + LANE_ACTORS);
            uint64_t count = *(uint64_t *)(master + LANE_ACTOR_COUNT), at = ~0ull;
            for (uint64_t k = 0; actors && k < count && k < 512; k++)
                if (actors[k] == c.car) at = k;
            char around[256] = "";
            int len = 0;
            for (uint64_t k = at == ~0ull ? 0 : (at > 2 ? at - 2 : 0); actors && at != ~0ull && k < count && k <= at + 2; k++) {
                uint8_t *o = actors[k];
                len += snprintf(around + len, sizeof around - len, " [%llu %s %.1f m]", (unsigned long long)k, o == c.car ? "US" : who(o, pool, n),
                                *(float *)(o + CAR_LANE_AT));
                if (len >= (int)sizeof around - 1) break;
            }
            g_host->log("[traffic] ailane: pool %d car %p lane %p (%s) at %.1f of %.1f m, speed %.1f m/s, items %llu; lane actors %llu, ours at %s:%s",
                        i, c.car, lane, master == lane ? "own array" : "array on its master lane", *(float *)(c.car + CAR_LANE_AT),
                        *(float *)(lane + LANE_LEN), *(float *)(c.car + CAR_SPEED), (unsigned long long)*(uint64_t *)(c.car + ITEMS_COUNT),
                        (unsigned long long)count,
                        at == ~0ull ? "NOT LISTED" : "index", around);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_host->log("[traffic] ailane: pool %d: fault while reading", i);
        }
    }
    if (!shown) g_host->log("[traffic] ailane: no pool car is on a lane");
}

void ai_lane_cmd(const ot_state *, const char *args, ai_car *pool, int n) {
    while (*args == ' ') args++;
    if (!strcmp(args, "on")) g_ailane = true;
    else if (!strcmp(args, "off")) g_ailane = false;  // the next frame detaches every pool car
    else if (!strcmp(args, "info")) {
        lane_info(pool, n);
        return;
    } else if (*args) {
        g_host->log("[traffic] usage: traffic ailane [on|off|info]");
        return;
    }
    int up = 0, on_lane = 0;
    for (int i = 0; i < n; i++) {
        if (!pool[i].car) continue;
        up++;
        __try {
            on_lane += *(void **)(pool[i].car + CAR_LANE_OBJ) != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    g_host->log("[traffic] ailane %s: %d of %d pool cars on a lane; %llu attaches, %llu detaches, %llu applies, %llu items cleared; lane not "
                "loaded here %llu, past its end %llu, guard refused %llu, faults %llu",
                g_ailane ? "on" : "off", on_lane, up, (unsigned long long)g_attached_new, (unsigned long long)g_detached,
                (unsigned long long)g_applies, (unsigned long long)g_items_cleared, (unsigned long long)g_not_here, (unsigned long long)g_overrun, (unsigned long long)g_guard_failed,
                (unsigned long long)g_faults);
}

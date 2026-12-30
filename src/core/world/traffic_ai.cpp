// Remote AI cars through the game's own convoy path (docs/09 "Convoy's ai_vehicle receive path"): an `ai_vehicle` network
// object (factory 0x14097c380) and the game's spawn-from-chain 0x14097ab30 (1.61.3.1 VAs; addrmap translates), which asks the
// traffic manager for a real traffic_ai_vehicle_t built from a `traffic.<model>` unit. Offline nothing drives or takes over
// such a car (the takeover runs only with a session's mp_traffic), so we place it every frame. Despawn = netobj vt+0x28
// (destroys the car, leaves the remote list) + vt+0x00.
// Step 1 (this file): a single-player test, `traffic aispawn <chain> [variant] [seed] [m]` = one car held still m (default 12) ahead of the
// truck's origin (near its rear axles: 5 m put the car inside the cab),
// `traffic aidespawn`, `traffic aiinfo`. Step 2: a pool of AI_MAX cars the receiver (traffic_recv.cpp, `traffic draw ai`) spawns
// from the owner's TRAFFIC_CREATE spec and places every frame from its interpolated keys. Game thread; every game call under SEH.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "traffic.h"
#include "traffic_ai_internal.h"
#include "../quat.h"

static ai_car g_pool[AI_MAX];
ai_car g_test;
// The vis state byte (vis+0x10) is the first byte of the car's interpolation buffer (the state-3 sampler 0x140981af0 calls the
// interpolator 0x140b6a110(vis+0x10, ...), 1.61.3.18). Like the rv's (docs/05 "Clocks"), the buffer keeps a snap time at +0x58:
// a current stamp or sample time older than it returns the frozen snapped pose (+0x60) instead of our key. Our net clock has no
// session and jumps back and forth, so a moving car can be thrown back to its old snap pose. `traffic aiunsnap on|off` (default
// on) pins it far in the past every frame, as rv.cpp does for rv+0xe0. Buffer states: 7 direct, 6 stale (sample - prev stamp
// >= 4 s; vis flags lose bit 1 and the game switches the car off), 4 extrapolating.
bool g_unsnap = true;
bool g_bodyoff = true;  // `traffic aibodyoff on|off`: use the owner's body offset for the netobj pose (net_pose)
static uint64_t g_snap_hits, g_buf_state[8];
static int64_t g_net_min = INT64_MAX, g_net_max = INT64_MIN, g_snap_lead = INT64_MIN;  // lead: snap time - our stamp, max
bool g_update = true;  // `traffic aiupdate on|off`: call netobj vt+0x30 every frame
bool g_solid = true;   // `traffic aisolid on|off`: activate the physics body (collision) once the model is drawn
// A world unload destroys our cars behind our back (deferred: 0x14062f6e0 queues the car on the world's delete list, and the car
// still points at our netobj through +0x250 until then). The netobj's destructor (vt+0x00 0x14097b020, 1.61.3.18) frees only its
// own +0x78 member and never reads the car, so it is safe to free once the car is surely gone: ORPHAN_GRACE_S later.
constexpr double ORPHAN_GRACE_S = 5;
struct orphan {
    uint8_t *netobj;
    uint64_t free_at;  // GetTickCount64
    bool trailer;      // an ai_trailer netobj (0x288 B: no car field at +0x318; its trailer link is +0x280)
};
static orphan g_orphans[AI_MAX * (1 + MAX_AI_TRAILERS) + 1];
static uint64_t g_orphans_freed, g_netobjs_leaked;
// Pool diagnostics (logged every 5 s while non-zero): drawn bit re-set, model/body active changes, vis flag changes
static uint64_t g_redrawn, g_active_changes, g_vis_changes;
uint8_t *ai_mgr() { return *(uint8_t **)game_addr(TRAFFIC_MGR_PTR); }
static bool in_list(uint8_t *mgr, size_t list, void *car) {
    void **data = *(void ***)(mgr + list + 8);
    uint64_t size = *(uint64_t *)(mgr + list + 0x10);
    for (uint64_t i = 0; data && i < size && i < 4096; i++)
        if (data[i] == car) return true;
    return false;
}
// The car is still the one the manager knows (a world unload or another path may have destroyed it behind our back).
bool ai_car_alive(const ai_car &c) {
    __try {
        uint8_t *mgr = ai_mgr();
        if (!mgr || !c.car || *(uint8_t **)(c.netobj + AIV_CAR) != c.car) return false;
        return in_list(mgr, MGR_REMOTE, c.car) || in_list(mgr, MGR_PENDING, c.car);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The netobj pose is the car's physics actor pose (state 3 pins the actor to it and the model is drawn from the actor); an own
// car's actor sits at +0x28 + a per-model offset (in-game 17:58: (0, 0.31, 2.26..2.70), the model offset +0x1a0 plus the
// shape's centre), so with the offset known the netobj gets +0x28 shifted by it. Zero = +0x28 (the car drawn ~2.4 m forward).
placement_t net_pose(const ai_car &c, const placement_t &place) {
    if (!g_bodyoff || (!c.body_off[0] && !c.body_off[1] && !c.body_off[2])) return place;
    float q[4];
    quat_of(place, q);
    vec3 d = quat_rotate(q, {c.body_off[0], c.body_off[1], c.body_off[2]});
    return from_world(world_x(place) + d.x, place.y + d.y, world_z(place) + d.z, place.qw, place.qx, place.qy, place.qz);
}
bool ai_spawn_guarded(ai_car &c, const char *chain, uint16_t variant, uint32_t seed, const char *trailer_chain, uint64_t cargo) {
    __try {
        uint32_t id[2] = {0x00010000u | AI_OWNER, 0};
        c.netobj = game_fn<uint8_t *(void *, void *)>(FN_AIV_NEW)(nullptr, id);
        if (!c.netobj || *(void **)c.netobj != (void *)game_addr(VT_AIV)) {
            g_host->log("[traffic] ai: factory gave %p (vtable %p)", c.netobj, c.netobj ? *(void **)c.netobj : nullptr);
            c.netobj = nullptr;  // leaked rather than destroyed through an unexpected vtable
            return false;
        }
        field<uint8_t>(c.netobj, NETOBJ_STATE) = 1;  // not 0/3: get_placement answers
        placement_t np = net_pose(c, c.place);
        memcpy(c.netobj + AIV_POS, &np, 16);
        memcpy(c.netobj + AIV_QUAT, &np.qw, 16);
        if (c.trailers && !ai_trailers_make(c, c.trailers, c.tplace)) trailer_chain = "";  // no netobjs: no trailers
        if (!trailer_chain) trailer_chain = "";
        prism_str_view chain_view = {0, chain, strlen(chain) + 1, 0}, trailer_view = {0, trailer_chain, strlen(trailer_chain) + 1, 0};
        uint64_t token = cargo;  // the cargo the owner's game picked (rand(), so the seed doesn't give it); ignored if the trailer can't
        bool ok = game_fn<bool(void *, void *, uint16_t, void *, const void *, uint32_t, float, uint8_t, uint64_t *)>(FN_AIV_SPAWN)(
            c.netobj, &chain_view, variant, &trailer_view, &c.place, seed, 0.0f, 0, &token);
        c.car = *(uint8_t **)(c.netobj + AIV_CAR);
        c.mgr = ai_mgr();
        c.ctrl = game_ctrl();
        if (ok && c.car) ai_trailers_hitch(c);
        if (!c.quiet || !ok || !c.car) g_host->log("[traffic] ai: spawn '%s' variant %u seed %08x -> %s, netobj %p car %p mode %u", chain, variant, seed,
                    ok ? "ok" : "FAILED", c.netobj, c.car, c.car ? c.car[CAR_MODE] : 0xffu);
        return ok && c.car;
    } __except (fault_filter(GetExceptionInformation())) {
        g_host->log("[traffic] ai: FAULT in the spawn (netobj %p)", c.netobj);
        return false;
    }
}
void ai_despawn_guarded(ai_car &c, bool car_ok) {
    ai_trailers_release(c, car_ok);  // their links first: the car's removal destroys the trailer objects
    __try {
        if (car_ok) vcall<void>(c.netobj, V_AIV_REMOVE, AI_REMOVER);  // destroys the car, takes it off the manager's list
        else *(void **)(c.netobj + AIV_CAR) = nullptr;                // car gone already: don't let anything touch it
        vcall<void *>(c.netobj, V_DESTROY, 1u);
        if (!c.quiet) g_host->log("[traffic] ai: despawned (car %s)", car_ok ? "destroyed" : "was already gone");
    } __except (fault_filter(GetExceptionInformation())) {
        g_host->log("[traffic] ai: FAULT in the despawn (netobj %p leaked)", c.netobj);
    }
    ai_trailers_free(c);
    c = ai_car{};
}
static void place_guarded(ai_car &c) {
    __try {
        placement_t np = net_pose(c, c.place);
        memcpy(c.netobj + AIV_POS, &np, 16);
        memcpy(c.netobj + AIV_QUAT, &np.qw, 16);
        if (g_solid) {  // fresh (a stale netobj makes the game switch the car off)
            int64_t net = rv_net_time();
            if (net < g_net_min) g_net_min = net;
            if (net > g_net_max) g_net_max = net;
            field<int64_t>(c.netobj, NETOBJ_PREV_TS) = 0;
            field<int64_t>(c.netobj, NETOBJ_TS) = net - AI_DELAY_US;
            uint8_t *buf = c.car + CAR_VIS + VIS_STATE;
            int64_t &snap = *(int64_t *)(buf + BUF_SNAP_TS);
            if (c.body_tried) {
                g_buf_state[buf[0] & 7]++;
                if (net - AI_DELAY_US < snap) g_snap_hits++;
                if (snap != INT64_MIN / 4 && snap - (net - AI_DELAY_US) > g_snap_lead) g_snap_lead = snap - (net - AI_DELAY_US);
            }
            if (g_unsnap) snap = INT64_MIN / 4;
        }
        if (g_update) {
            c.netobj[AIV_POS_STATE] = FIELD_RECEIVED;
            vcall<void>(c.netobj, V_AIV_UPDATED);
        }
        uint8_t *model = *(uint8_t **)(c.car + CAR_MODEL);
        if (model && (*(uint32_t *)(model + MODEL_FLAGS) & MODEL_BUILT) != MODEL_BUILT) {
            vcall<bool>(model, V_MODEL_BUILD, false, true);
            c.build_steps++;
            if ((*(uint32_t *)(model + MODEL_FLAGS) & MODEL_BUILT) == MODEL_BUILT)
                if (!c.quiet) g_host->log("[traffic] ai: model built after %d steps (flags %08x)", c.build_steps, *(uint32_t *)(model + MODEL_FLAGS));
        }
        // after the build step: set_placement reads the model's local offset and render instance
        // (and dereferences car+0x238 and model+0x168 without checks)
        if (model && (*(uint32_t *)(model + MODEL_FLAGS) & MODEL_BUILT) == MODEL_BUILT && *(void **)(c.car + CAR_238) &&
            *(void **)(model + MODEL_INSTANCE))
            vcall<void>(c.car, V_CAR_SET_PLACEMENT, &c.place);
        else memcpy(c.car + CAR_PLACE, &c.place, sizeof c.place);
        if (!c.body_tried && model && (*(uint32_t *)(model + MODEL_FLAGS) & MODEL_BUILT) == MODEL_BUILT && !(model[ACTIVE_FLAGS] & 1)) {
            game_fn<void(void *, bool, bool)>(FN_SET_ACTIVE)(model, true, false);
            if (!c.quiet) g_host->log("[traffic] ai: model set active (+0x18 now %02x)", model[ACTIVE_FLAGS]);
        }
        uint8_t *root = model ? *(uint8_t **)(model + MODEL_NODE + NODE_PARENT) : nullptr;
        if (root && !*(void **)(root + NODE_PARENT)) game_fn<void(void *, const void *)>(FN_NODE_SET_WORLD)(root, &c.place);
        uint8_t *body = *(uint8_t **)(c.car + CAR_238);
        if (g_solid && !c.body_tried && body && model && (model[ACTIVE_FLAGS] & 1)) {
            c.body_tried = true;  // once: a failed create logs "[traffic_vehicle] ..." in game.log.txt
            uint8_t *vis = c.car + CAR_VIS, old = vis[VIS_FLAGS];
            vis[VIS_FLAGS] = old | VIS_ACTIVATED;
            if (vis[VIS_FLAGS] != old) vcall<void>(vis, V_VIS_CHANGED, old);  // the game's own activation (model + body)
            if (!c.quiet) g_host->log("[traffic] ai: vis flags %02x -> %02x (state %u): game handler %s", old, vis[VIS_FLAGS], vis[VIS_STATE],
                        (vis[VIS_FLAGS] & 7) == 7 ? "activates" : "keeps it off");
            // fallback when the handler didn't (flags not 7 yet): the activate's own steps
            bool created = *(void **)(body + BODY_ACTOR) || vcall<bool>(body, V_BODY_CREATE, true);
            uint8_t *actor = *(uint8_t **)(body + BODY_ACTOR);
            if (created && actor && !(body[BODY_FLAGS] & 1)) game_fn<void(void *, bool)>(FN_BODY_SET_ACTIVE)(body, true);
            if (!c.quiet || !created || !actor) g_host->log("[traffic] ai: body %p: create %s, actor %p, state %u, flags %02x, scene %p", body, created ? "ok" : "FAILED", actor,
                        *(uint32_t *)(body + BODY_STATE), body[BODY_FLAGS], actor ? *(void **)(actor + ACTOR_SCENE) : nullptr);
        }
        if (c.have_lights && model && (*(uint32_t *)(model + MODEL_FLAGS) & MODEL_BUILT) == MODEL_BUILT) {
            uint32_t now = *(uint32_t *)(model + MODEL_LIGHTS), on = c.lights & ~now, off = now & ~c.lights;
            if (on) vcall<void>(model, V_MODEL_LIGHTS_ON, on);
            if (off) vcall<void>(model, V_MODEL_LIGHTS_OFF, off);
        }
        if (c.body_tried) ai_lane_frame(c);  // `traffic ailane`: on the owner's lane (the game then sets drawn + collision itself)
        if (c.body_tried && body && model) {
            uint8_t vis_flags = c.car[CAR_VIS + VIS_FLAGS];
            if (vis_flags != c.last_vis) g_vis_changes++;
            c.last_vis = vis_flags;
            if ((model[ACTIVE_FLAGS] & 1) && !(model[ACTIVE_FLAGS] & MODEL_DRAWN)) {
                g_redrawn++;
                model[ACTIVE_FLAGS] |= MODEL_DRAWN;
                if (!c.quiet) g_host->log("[traffic] ai: model drawn bit set (+0x18 now %02x; the game clears it for a car on no road item)",
                            model[ACTIVE_FLAGS]);
            }
            if ((body[BODY_FLAGS] & 1) && !(body[BODY_FLAGS] & BODY_COLLIDES)) {
                body[BODY_FLAGS] |= BODY_COLLIDES;
                vcall<void>(body, V_BODY_APPLY_GROUP);
                if (!c.quiet) g_host->log("[traffic] ai: body collision bit set + group applied (+0x1c now %02x, state %u)", body[BODY_FLAGS],
                            *(uint32_t *)(body + BODY_STATE));
            }
            uint8_t active = (model[ACTIVE_FLAGS] & 1) | (body[BODY_FLAGS] & 1) << 1;
            if (active != c.last_active) g_active_changes++;
            if (active != c.last_active)
                if (!c.quiet || active != 3) g_host->log("[traffic] ai: game set model %s, body %s (vis flags %02x state %u)", active & 1 ? "active" : "OFF",
                            active & 2 ? "active" : "OFF", c.car[CAR_VIS + VIS_FLAGS], c.car[CAR_VIS + VIS_STATE]);
            c.last_active = active;
        }
    } __except (fault_filter(GetExceptionInformation())) {
        g_host->log("[traffic] ai: fault placing/updating the car; forgetting it");
        c = ai_car{};
    }
}

static void free_orphan(orphan &o) {
    if (o.trailer) {  // its trailer object went with the world: never touch it
        __try {
            *(void **)(o.netobj + AIT_TRAILER) = nullptr;
            vcall<void *>(o.netobj, V_DESTROY, 1u);
        } __except (fault_filter(GetExceptionInformation())) {
            g_netobjs_leaked++;
        }
        o = orphan{};
        g_orphans_freed++;
        return;
    }
    ai_car c = {};
    c.netobj = o.netobj;
    c.quiet = true;
    ai_despawn_guarded(c, false);  // +0x318 = null, vt+0x00: no car access
    o = orphan{};
    g_orphans_freed++;
}
static void tick_car(ai_car &c, const char *what) {
    if (!c.netobj) return;
    if (!ai_car_alive(c)) {
        uint8_t *mgr = nullptr;
        void *ctrl = nullptr;
        __try {
            mgr = ai_mgr();
            ctrl = game_ctrl();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        bool world_gone = mgr != c.mgr || ctrl != c.ctrl || !ctrl;
        orphan *slot = nullptr;
        for (orphan &o : g_orphans)
            if (!o.netobj) {
                slot = &o;
                break;
            }
        if (world_gone && slot) {
            *slot = {c.netobj, GetTickCount64() + (uint64_t)(ORPHAN_GRACE_S * 1000), false};
            ai_trailers_orphan(c);
        } else {
            g_netobjs_leaked += 1 + c.trailers;  // the car may still exist somewhere and point at the netobjs: never free them then
        }
        g_host->log("[traffic] ai: %s is gone (%s: manager %p -> %p, ctrl %p -> %p); %s", what, world_gone ? "world changed" : "same world",
                    c.mgr, mgr, c.ctrl, ctrl, world_gone && slot ? "netobj freed in a few s" : "netobj leaked");
        c = ai_car{};
        return;
    }
    place_guarded(c);
    if (c.netobj && c.lane_fault) {  // a lane call faulted mid-way: the game's destroy detaches it from whatever lane it is on
        ai_despawn_guarded(c, ai_car_alive(c));
        return;
    }
    if (c.netobj) ai_trailers_place(c);
}
void ai_trailers_orphan(ai_car &c) {
    for (int k = 0; k < c.trailers; k++) {
        orphan *slot = nullptr;
        for (orphan &o : g_orphans)
            if (!o.netobj) {
                slot = &o;
                break;
            }
        if (slot) *slot = {c.tnet[k], GetTickCount64() + (uint64_t)(ORPHAN_GRACE_S * 1000), true};
        else g_netobjs_leaked++;
    }
    c.trailers = 0;
}
void traffic_ai_frame(const ot_state *) {
    tick_car(g_test, "the test car");
    for (ai_car &c : g_pool) tick_car(c, "a pool car");
    const ai_car *all[AI_MAX + 1] = {&g_test};
    for (int i = 0; i < AI_MAX; i++) all[i + 1] = &g_pool[i];
    ai_step_publish(all, AI_MAX + 1);
    uint64_t now = GetTickCount64();
    static uint64_t next_diag;
    if (now >= next_diag) {
        next_diag = now + 5000;
        uint64_t other = g_buf_state[0] + g_buf_state[1] + g_buf_state[2] + g_buf_state[3] + g_buf_state[5];
        if (g_redrawn || g_active_changes || g_vis_changes || g_snap_hits || g_buf_state[6] || g_buf_state[4] || other)
            g_host->log("[traffic] ai pool diag (5 s): drawn bit re-set %llu, active changes %llu, vis flag changes %llu, behind snap %llu "
                        "(unsnap %s, max snap lead %lld us), buffer states 7:%llu 6:%llu 4:%llu other:%llu, net time %lld..%lld",
                        (unsigned long long)g_redrawn, (unsigned long long)g_active_changes, (unsigned long long)g_vis_changes,
                        (unsigned long long)g_snap_hits, g_unsnap ? "on" : "off", g_snap_lead == INT64_MIN ? 0ll : (long long)g_snap_lead,
                        (unsigned long long)g_buf_state[7], (unsigned long long)g_buf_state[6], (unsigned long long)g_buf_state[4],
                        (unsigned long long)other, (long long)g_net_min, (long long)g_net_max);
        g_redrawn = g_active_changes = g_vis_changes = g_snap_hits = 0;
        memset(g_buf_state, 0, sizeof g_buf_state);
        g_net_min = INT64_MAX, g_net_max = INT64_MIN, g_snap_lead = INT64_MIN;
    }
    int freed = 0;
    for (orphan &o : g_orphans)
        if (o.netobj && now >= o.free_at) free_orphan(o), freed++;
    if (freed) g_host->log("[traffic] ai: freed %d orphaned netobj(s) (%llu so far, %llu leaked)", freed, (unsigned long long)g_orphans_freed,
                           (unsigned long long)g_netobjs_leaked);
}
void traffic_ai_shutdown() {
    ai_step_clear();
    if (g_test.netobj) ai_despawn_guarded(g_test, ai_car_alive(g_test));
    for (ai_car &c : g_pool)
        if (c.netobj) ai_despawn_guarded(c, ai_car_alive(c));
    int early = 0;
    for (orphan &o : g_orphans)  // core unload: the next core doesn't know them, so free them now (the grace is a precaution)
        if (o.netobj) free_orphan(o), early++;
    if (early) g_host->log("[traffic] ai: freed %d orphaned netobj(s) early (core unload)", early);
}
int traffic_ai_count() {
    int n = 0;
    for (const ai_car &c : g_pool) n += c.netobj != nullptr;
    return n;
}
void traffic_ai_log_stats() {
    int orphans = 0;
    for (const orphan &o : g_orphans) orphans += o.netobj != nullptr;
    uint64_t own = 0, remote = 0, pending = 0;
    __try {
        if (uint8_t *mgr = ai_mgr()) {
            own = *(uint64_t *)(mgr + 0x100);
            remote = *(uint64_t *)(mgr + MGR_REMOTE + 0x10);
            pending = *(uint64_t *)(mgr + MGR_PENDING + 0x10);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_host->log("[traffic] ai pool: %d/%d cars, %d orphaned netobjs waiting, %llu freed, %llu leaked; manager lists: own %llu, remote %llu, "
                "pending %llu", traffic_ai_count(), AI_MAX, orphans, (unsigned long long)g_orphans_freed, (unsigned long long)g_netobjs_leaked,
                (unsigned long long)own, (unsigned long long)remote, (unsigned long long)pending);
}

int traffic_ai_spawn(const char *chain, uint16_t variant, uint32_t seed, const placement_t &place, const char *trailer_chain, int trailers,
                     const placement_t *trailer_places, uint64_t cargo) {
    if (!chain || !chain[0] || !build_ok() || !ai_mgr()) return -1;
    for (int i = 0; i < AI_MAX; i++) {
        ai_car &c = g_pool[i];
        if (c.netobj) continue;
        c = ai_car{};
        c.quiet = true;
        c.place = place;
        c.trailers = trailer_chain && trailer_chain[0] && trailers > 0 ? (trailers < MAX_AI_TRAILERS ? trailers : MAX_AI_TRAILERS) : 0;
        for (int k = 0; k < c.trailers; k++) c.tplace[k] = trailer_places[k];
        if (ai_spawn_guarded(c, chain, variant, seed, c.trailers ? trailer_chain : "", cargo)) return i;
        if (c.netobj) ai_despawn_guarded(c, ai_car_alive(c));
        c = ai_car{};
        return -1;
    }
    return -1;
}
bool traffic_ai_alive(int slot) { return slot >= 0 && slot < AI_MAX && g_pool[slot].netobj; }
bool traffic_ai_peek(int slot, uint8_t **car, uint8_t **netobj, uint8_t **mgr) {
    if (!traffic_ai_alive(slot)) return false;
    ai_car &c = g_pool[slot];
    if (!c.body_tried || !ai_car_alive(c) || c.mgr != ai_mgr()) return false;  // not fully up yet, or its world is gone
    *car = c.car;
    *netobj = c.netobj;
    *mgr = c.mgr;
    return true;
}
void traffic_ai_set_body_offset(int slot, const float d[3]) {
    if (traffic_ai_alive(slot)) memcpy(g_pool[slot].body_off, d, sizeof g_pool[slot].body_off);
}
void traffic_ai_set_trailers(int slot, int n, const placement_t *places) {
    if (!traffic_ai_alive(slot)) return;
    ai_car &c = g_pool[slot];
    for (int k = 0; k < c.trailers && k < n; k++) c.tplace[k] = places[k];
}
void traffic_ai_set_next(int slot, const placement_t &place, int n, const placement_t *places) {
    if (!traffic_ai_alive(slot)) return;
    ai_car &c = g_pool[slot];
    c.next = place;
    for (int k = 0; k < c.trailers; k++) c.tnext[k] = k < n ? places[k] : c.tplace[k];
    c.have_next = true;
}
int traffic_ai_trailer_netobjs(int slot, uint8_t **out, int max) {
    if (!traffic_ai_alive(slot)) return 0;
    int n = 0;
    for (; n < g_pool[slot].trailers && n < max; n++) out[n] = g_pool[slot].tnet[n];
    return n;
}
void traffic_ai_forget(int slot) {
    if (slot >= 0 && slot < AI_MAX) g_pool[slot] = ai_car{};
}
void traffic_ai_set(int slot, const placement_t &place, uint32_t lights) {
    if (!traffic_ai_alive(slot)) return;
    ai_car &c = g_pool[slot];
    c.place = place;  // applied by traffic_ai_frame
    c.have_next = false;
    uint64_t now = GetTickCount64();
    if (lights & LAMP_BLINK_LEFT) c.lit_left = now;
    if (lights & LAMP_BLINK_RIGHT) c.lit_right = now;
    lights &= ~(LAMP_BLINK_LEFT | LAMP_BLINK_RIGHT);
    if (c.lit_left && now - c.lit_left < BLINK_HOLD_MS) lights |= LAMP_BLINK_LEFT;
    if (c.lit_right && now - c.lit_right < BLINK_HOLD_MS) lights |= LAMP_BLINK_RIGHT;
    c.lights = lights;
    c.have_lights = true;
}
void traffic_ai_set_lane(int slot, const traffic_lane *lane, float dist, float speed) {
    if (!traffic_ai_alive(slot)) return;
    ai_car &c = g_pool[slot];
    c.lane_have = lane != nullptr;
    if (lane) c.lane = *lane, c.lane_dist = dist, c.speed = speed;
}
bool traffic_ai_lane_attached(int slot) {
    if (!traffic_ai_alive(slot) || !g_pool[slot].car) return false;
    __try {
        return *(void **)(g_pool[slot].car + 0x88) != nullptr;  // car+0x88 = its road-item link's lane
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
void traffic_ai_lane_cmd(const ot_state *s, const char *args) { ai_lane_cmd(s, args, g_pool, AI_MAX); }
const char *traffic_ai_lane_release(int slot) { return traffic_ai_alive(slot) ? ai_lane_release(g_pool[slot]) : "pool car gone"; }
void traffic_ai_despawn(int slot) {
    if (!traffic_ai_alive(slot)) return;
    ai_car &c = g_pool[slot];
    ai_despawn_guarded(c, ai_car_alive(c));
}

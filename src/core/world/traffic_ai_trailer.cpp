// Trailers of AI cars (docs/09 "Trailers on received cars"). A received car gets trailers only from `ai_trailer` child netobjs
// linked at its netobj +0x40 (remote car init 0x140922890 -> trailer init 0x14095a9f0: trailer +0x130 = the child netobj,
// child +0x280 = the trailer, next trailer from child +0x40 -> trailer +0x2f8). Step 1 (this file): `traffic trailers`, a
// read-only peek at the game's own cars' trailer chains (car +0x418) to confirm the trailer object's fields (in-game 13:33:
// trailer pose 13-15 m from its car, model built, body state 1, flags 07, netobj 0 on an own car). Step 2: senders read their
// cars' trailer poses (traffic_car_trailers -> TRAFFIC_TRAILERS), receivers keep them per car (trailer_track) and the pool makes
// one `ai_trailer` netobj per trailer, linked under the car's, and places them every frame like the car (`traffic aitrailers
// on|off`, default on since 2026-10-19). The trailer has the car's components at other offsets: visibility component +0x128 (its netobj +0x130
// = component +8, state +0x138, flags +0x268 = component +0x140), model +0xf8, body +0x120, set_placement vt+0x80. Game thread.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "traffic.h"
#include "traffic_ai_internal.h"
#include "traffic_cars.h"
#include "../quat.h"

constexpr size_t TR_VIS = 0x128, V_TR_SET_PLACEMENT = 0x80;
static bool g_enabled = true;  // `traffic aitrailers on|off` (off: semis drawn without trailers, and not adopted)

bool traffic_ai_trailers_enabled() { return g_enabled; }

// What the wire carries for a trailer: where it is drawn = its physics actor's pose, not +0x28 (in-game 14:13, `traffic
// aitrailer info`). An active body moves the model (set_placement .18 0x14095a050 then skips it), and on an own trailer (body
// state 1) the actor sat at +0x28 + the model's local offset +0x1a0 (rotated: 6-7 m ahead) and ~1 m higher. Our copy's body is
// state 3 (kinematic): its actor IS the netobj pose. So the netobj pose = the owner's actor pose, and +0x28 = that minus the
// offset, as the game's activate 0x14095a640 does (netobj pose, offset negated, then set_placement). Sending +0x28 drew the
// trailer 6-7 m forward, into the tractor (user's screenshot 14:05).
static placement_t plus_offset(uint8_t *model, const placement_t &p, double dy = 0);
static bool actor_pose(uint8_t *t, placement_t *out) {
    uint8_t *body = *(uint8_t **)(t + TR_BODY), *actor = body ? *(uint8_t **)(body + BODY_ACTOR) : nullptr;
    if (!actor) return false;
    const float *pos = (const float *)(actor + ACTOR_POS), *q = (const float *)(actor + ACTOR_QUAT);
    float n = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (!(n > 0.9f && n < 1.1f)) return false;
    float s = q[0] < 0 ? -1.0f : 1.0f;  // w >= 0 on the wire: the actor's sign flips between steps (q and -q, one rotation)
    placement_t tp;
    memcpy(&tp, t + TR_PLACE, sizeof tp);
    double dx = pos[0] - tp.x, dz = pos[2] - tp.z;  // the actor's sector may be a neighbour of +0x28's
    dx -= 512.0 * floor((dx + 256) / 512);
    dz -= 512.0 * floor((dz + 256) / 512);
    if (fabs(dx) > 60 || fabs(dz) > 60 || fabs(pos[1] - tp.y) > 20) return false;
    *out = from_world(world_x(tp) + dx, pos[1], world_z(tp) + dz, s * q[0], s * q[1], s * q[2], s * q[3]);
    return true;
}
static placement_t plus_offset(uint8_t *model, const placement_t &p, double dy) {  // +0x28 -> the drawn pose (no actor)
    const float *off = (const float *)(model + MODEL_OFFSET);
    float q[4];
    quat_of(p, q);
    vec3 d = quat_rotate(q, {off[0], off[1], off[2]});
    return from_world(world_x(p) + d.x, p.y + d.y + dy, world_z(p) + d.z, p.qw, p.qx, p.qy, p.qz);
}
static placement_t minus_offset(uint8_t *model, const placement_t &p) {  // the placement whose drawn pose is p
    const float *off = (const float *)(model + MODEL_OFFSET);
    float q[4];
    quat_of(p, q);
    vec3 d = quat_rotate(q, {-off[0], -off[1], -off[2]});
    return from_world(world_x(p) + d.x, p.y + d.y, world_z(p) + d.z, p.qw, p.qx, p.qy, p.qz);
}

// ---- sender: an own car's trailers ----
int traffic_car_trailers(void *vehicle, placement_t *out, int max) {
    int n = 0;
    __try {
        for (uint8_t *t = *(uint8_t **)((uint8_t *)vehicle + CAR_TRAILER); t && n < max; t = *(uint8_t **)(t + TR_NEXT)) {
            uint8_t *model = *(uint8_t **)(t + TR_MODEL);
            if (!actor_pose(t, &out[n])) {
                memcpy(&out[n], t + TR_PLACE, sizeof(placement_t));
                if (model) out[n] = plus_offset(model, out[n], 1.0);  // (the actor's height above +0x28, in-game 14:14)
            }
            n++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return n;
}

// ---- receiver: trailer keys per car on the owner's clock ----
void trailer_track_add(trailer_track &tr, double t, int n, const placement_t *places) {
    if (n <= 0) return;
    if (tr.count && t <= tr.keys[tr.count - 1].t) return;
    if (tr.count == TRAILER_KEYS) memmove(tr.keys, tr.keys + 1, sizeof(tr.keys[0]) * (TRAILER_KEYS - 1)), tr.count--;
    trailer_track::key &k = tr.keys[tr.count++];
    k.t = t;
    k.n = n < MAX_AI_TRAILERS ? n : MAX_AI_TRAILERS;
    for (int i = 0; i < k.n; i++) k.place[i] = places[i];
}
void trailer_track_shift(trailer_track &tr, double ms) {
    for (int i = 0; i < tr.count; i++) tr.keys[i].t += ms;
}
// The trailers at owner time t: between the two keys around it (same count), else the nearest key
int trailer_track_sample(const trailer_track &tr, double t, placement_t *out) {
    if (!tr.count) return 0;
    const trailer_track::key *a = &tr.keys[0], *b = a;
    for (int i = 0; i < tr.count; i++) {
        if (tr.keys[i].t <= t) {
            a = b = &tr.keys[i];
        } else {
            b = &tr.keys[i];
            break;
        }
    }
    double f = b->t > a->t ? (t - a->t) / (b->t - a->t) : 0;
    if (f < 0 || a->n != b->n) f = 0;
    for (int i = 0; i < a->n; i++) {
        const placement_t &pa = a->place[i], &pb = b->place[i];
        double ax = world_x(pa), az = world_z(pa), bx = world_x(pb), bz = world_z(pb);
        float dot = pa.qw * pb.qw + pa.qx * pb.qx + pa.qy * pb.qy + pa.qz * pb.qz, sg = dot < 0 ? -1.0f : 1.0f, ff = (float)f;
        float q[4] = {pa.qw + (sg * pb.qw - pa.qw) * ff, pa.qx + (sg * pb.qx - pa.qx) * ff, pa.qy + (sg * pb.qy - pa.qy) * ff,
                      pa.qz + (sg * pb.qz - pa.qz) * ff};
        float len = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (len < 1e-6f) len = 1, q[0] = pa.qw, q[1] = pa.qx, q[2] = pa.qy, q[3] = pa.qz;
        out[i] = from_world(ax + (bx - ax) * f, pa.y + (pb.y - pa.y) * ff, az + (bz - az) * f, q[0] / len, q[1] / len, q[2] / len, q[3] / len);
    }
    return a->n;
}

// ---- pool: ai_trailer netobjs under the car's ----
bool ai_trailers_make(ai_car &c, int n, const placement_t *places) {
    placement_t copy[MAX_AI_TRAILERS];
    for (int k = 0; k < n && k < MAX_AI_TRAILERS; k++) copy[k] = places[k];
    c.trailers = 0;
    __try {
        uint8_t *parent = c.netobj;
        for (int k = 0; k < n && k < MAX_AI_TRAILERS; k++) {
            uint32_t id[2] = {0x00010000u | AI_OWNER, 0};
            uint8_t *t = game_fn<uint8_t *(void *, void *)>(FN_AIT_NEW)(nullptr, id);
            if (!t || *(void **)t != (void *)game_addr(VT_AIT)) {
                g_host->log("[traffic] ai trailers: factory gave %p", t);
                break;  // (leaked rather than destroyed through an unexpected vtable)
            }
            field<uint8_t>(t, NETOBJ_STATE) = 1;  // as the car's: get_placement answers
            memcpy(t + AIV_POS, &copy[k], 16);
            memcpy(t + AIV_QUAT, &copy[k].qw, 16);
            *(uint8_t **)(parent + NETOBJ_CHILD) = t;
            c.tnet[c.trailers] = t;
            c.tplace[c.trailers] = copy[k];
            c.tready[c.trailers] = false;
            c.tbuild[c.trailers] = 0;
            c.trailers++;
            parent = t;
        }
    } __except (fault_filter(GetExceptionInformation())) {
        g_host->log("[traffic] ai trailers: FAULT making the netobjs");
    }
    if (c.trailers != n) {  // all or none: the chain must give exactly as many trailers as netobjs
        ai_trailers_release(c, false);
        ai_trailers_free(c);
        return false;
    }
    return true;
}
void ai_trailers_release(ai_car &c, bool car_ok) {
    __try {
        if (c.netobj && c.trailers) *(void **)(c.netobj + NETOBJ_CHILD) = nullptr;
        for (int k = 0; k < c.trailers; k++) {
            *(void **)(c.tnet[k] + NETOBJ_CHILD) = nullptr;
            if (car_ok) vcall<void>(c.tnet[k], V_AIV_REMOVE, AI_REMOVER);  // unlinks trailer +0x130 and its +0x280
            else *(void **)(c.tnet[k] + AIT_TRAILER) = nullptr;
        }
    } __except (fault_filter(GetExceptionInformation())) {
        g_host->log("[traffic] ai trailers: FAULT unlinking");
    }
}
void ai_trailers_free(ai_car &c) {
    for (int k = 0; k < c.trailers; k++) {
        __try {
            vcall<void *>(c.tnet[k], V_DESTROY, 1u);
        } __except (fault_filter(GetExceptionInformation())) {
            g_host->log("[traffic] ai trailers: FAULT freeing netobj %p", c.tnet[k]);
        }
    }
    c.trailers = 0;
}

static uint64_t g_placed, g_activated;
static const char *g_step = "";  // place_one's step (fault log)
static void place_one(ai_car &c, int k) {
    uint8_t *net = c.tnet[k], *t = *(uint8_t **)(net + AIT_TRAILER);
    const placement_t &p = c.tplace[k];
    memcpy(net + AIV_POS, &p, 16);
    memcpy(net + AIV_QUAT, &p.qw, 16);
    if (!t) return;  // the car's init made no trailer for it (or it is gone)
    g_step = "stamps";
    if (g_solid) {
        int64_t now = rv_net_time();
        field<int64_t>(net, NETOBJ_PREV_TS) = 0;
        field<int64_t>(net, NETOBJ_TS) = now - AI_DELAY_US;
        if (g_unsnap) *(int64_t *)(t + TR_VIS + VIS_STATE + BUF_SNAP_TS) = INT64_MIN / 4;
    }
    g_step = "update";
    if (g_update) {
        net[AIV_POS_STATE] = FIELD_RECEIVED;
        vcall<void>(net, V_AIV_UPDATED);
    }
    uint8_t *model = *(uint8_t **)(t + TR_MODEL), *body = *(uint8_t **)(t + TR_BODY);
    g_step = "build";
    bool built = model && (*(uint32_t *)(model + MODEL_FLAGS) & MODEL_BUILT) == MODEL_BUILT;
    if (model && !built) {
        vcall<bool>(model, V_MODEL_BUILD, false, true);
        c.tbuild[k]++;
        built = (*(uint32_t *)(model + MODEL_FLAGS) & MODEL_BUILT) == MODEL_BUILT;
    }
    g_step = "set_placement";
    placement_t place = model ? minus_offset(model, p) : p;  // p is the drawn pose (drawn_pose)
    if (built && body && *(void **)(model + MODEL_INSTANCE)) vcall<void>(t, V_TR_SET_PLACEMENT, &place);
    else memcpy(t + TR_PLACE, &place, sizeof place);
    g_placed++;
    g_step = "activate";
    if (!c.tready[k] && built && !(model[ACTIVE_FLAGS] & 1)) game_fn<void(void *, bool, bool)>(FN_SET_ACTIVE)(model, true, false);
    // (no scene-node step: the car's model node is model+0x260, past the end of the 0x238-byte trailer model)
    if (g_solid && !c.tready[k] && body && model && (model[ACTIVE_FLAGS] & 1)) {
        c.tready[k] = true;
        uint8_t *vis = t + TR_VIS, old = vis[VIS_FLAGS];
        vis[VIS_FLAGS] = old | VIS_ACTIVATED;
        // The game's handler activates model + body (in-game 13:50: body state 3, flags df). The car's fallbacks (body vt+0x48
        // create, vt+0x40 collision group, model vt+0x80/+0x88 lights) are NOT used: the trailer's model and body are other
        // classes (0x238 B, 0x140b89990 / 0x140b8d770) and those slots called garbage (in-game 13:49, step 'activate').
        if (vis[VIS_FLAGS] != old) vcall<void>(vis, V_VIS_CHANGED, old);
        g_activated++;
        g_host->log("[traffic] ai trailers: trailer %d of car %p up after %d build steps: vis flags %02x, body state %u flags %02x actor %p", k,
                    c.car, c.tbuild[k], vis[VIS_FLAGS], *(uint32_t *)(body + BODY_STATE), body[BODY_FLAGS], *(void **)(body + BODY_ACTOR));
    }
    if (c.tready[k] && model && (model[ACTIVE_FLAGS] & 1) && !(model[ACTIVE_FLAGS] & MODEL_DRAWN)) model[ACTIVE_FLAGS] |= MODEL_DRAWN;
}
void ai_trailers_place(ai_car &c) {
    for (int k = 0; k < c.trailers; k++) {
        __try {
            place_one(c, k);
        } __except (fault_filter(GetExceptionInformation())) {
            g_host->log("[traffic] ai trailers: FAULT 0x%08x at step '%s' (game VA 0x%llx, data %p) placing trailer %d of car %p; dropping the "
                        "car's trailers from our side", g_fault_code, g_step, (unsigned long long)(g_fault_ip - module_base + 0x140000000ull),
                        (void *)g_fault_addr, k, c.car);
            ai_trailers_release(c, false);
            c.trailers = 0;  // (netobjs leaked: their trailers may still point at them)
            return;
        }
    }
}

static void peek_trailers(const ot_state *s) {
    uint8_t *mgr = ai_mgr();
    if (!mgr) {
        g_host->log("[traffic] trailers: no traffic manager");
        return;
    }
    int cars = 0, shown = 0;
    __try {
        uint8_t *data = *(uint8_t **)(mgr + 0xf8);
        uint64_t count = *(uint64_t *)(mgr + 0x100);
        for (uint64_t i = 0; data && i < count && i < 256 && shown < 8; i++) {
            uint8_t *car = *(uint8_t **)(data + i * 16), *trailer = car ? *(uint8_t **)(car + CAR_TRAILER) : nullptr;
            if (!trailer) continue;
            cars++;
            placement_t cp;
            memcpy(&cp, car + CAR_PLACE, sizeof cp);
            double cx = world_x(cp), cz = world_z(cp), d = sqrt((cx - s->x) * (cx - s->x) + (cz - s->z) * (cz - s->z));
            const char *chain = *(const char **)(car + CAR_TRAILER_CHAIN + 8);
            g_host->log("[traffic] trailers: car %p (%.0f m) at (%.1f, %.1f, %.1f) mode %u trailer chain '%s'", car, d, cx, cp.y, cz, car[CAR_MODE],
                        chain && !IsBadReadPtr(chain, 1) ? chain : "?");
            for (int k = 0; trailer && k < MAX_TRAILERS; k++, trailer = *(uint8_t **)(trailer + TR_NEXT)) {
                placement_t tp;
                memcpy(&tp, trailer + TR_PLACE, sizeof tp);
                double tx = world_x(tp), tz = world_z(tp);
                uint8_t *model = *(uint8_t **)(trailer + TR_MODEL), *body = *(uint8_t **)(trailer + TR_BODY);
                void **vt = *(void ***)trailer;
                g_host->log("[traffic] trailers:   [%d] %p vt %p (vt+0x80 %p) at (%.1f, %.1f, %.1f) %.1f m from the car q(%.2f %.2f %.2f %.2f) "
                            "model %p (flags %08x active %02x) body %p (state %u flags %02x) netobj %p flags %02x",
                            k, trailer, vt, vt ? vt[0x80 / 8] : nullptr, tx, tp.y, tz, sqrt((tx - cx) * (tx - cx) + (tz - cz) * (tz - cz)),
                            tp.qw, tp.qx, tp.qy, tp.qz, model, model ? *(uint32_t *)(model + MODEL_FLAGS) : 0, model ? model[ACTIVE_FLAGS] : 0,
                            body, body ? *(uint32_t *)(body + BODY_STATE) : 0, body ? body[BODY_FLAGS] : 0, *(void **)(trailer + TR_NETOBJ),
                            trailer[TR_FLAGS]);
            }
            shown++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[traffic] trailers: fault while reading");
    }
    g_host->log("[traffic] trailers: %d own cars with trailers (%d shown)", cars, shown);
}


// ---- `traffic aitrailer test`: the nearest own car with trailers, copied with them and held still ~25 m ahead of the truck ----
static struct {
    int slot = -1;
    uint8_t *source;  // the own car copied (`aitrailer info` compares it)
    placement_t car, trailers[MAX_AI_TRAILERS];
    int n;
} g_held;
static bool read_chain(uint8_t *car, char *out, size_t size) {  // prism string {+8 data, +0x10 size incl. NUL}
    const char *data = *(const char **)(car + CAR_TRAILER_CHAIN + 8);
    if (!data || IsBadReadPtr(data, 1)) return false;
    size_t len = strnlen(data, size - 1);
    memcpy(out, data, len);
    out[len] = 0;
    return len > 0;
}
static void trailer_test(const ot_state *s, bool raw) {  // raw: no body offset for the car (as before 18:05)
    if (g_held.slot >= 0) {
        traffic_ai_despawn(g_held.slot);
        g_held.slot = -1;
        g_host->log("[traffic] trailer test: copy removed");
        return;
    }
    uint8_t *mgr = ai_mgr(), *best = nullptr;
    double best_d = 1e18;
    placement_t local;
    if (!mgr || !build_ok() || !read_local(&local)) {
        g_host->log("[traffic] trailer test: no traffic manager / truck");
        return;
    }
    char chain[128], trailer_chain[128];
    uint16_t variant = 0xffff;
    uint32_t seed = 0;
    __try {
        uint8_t *data = *(uint8_t **)(mgr + 0xf8);
        uint64_t count = *(uint64_t *)(mgr + 0x100);
        for (uint64_t i = 0; data && i < count && i < 256; i++) {
            uint8_t *car = *(uint8_t **)(data + i * 16);
            if (!car || !*(uint8_t **)(car + CAR_TRAILER) || car[CAR_MODE] != 0) continue;
            placement_t p;
            memcpy(&p, car + CAR_PLACE, sizeof p);
            double dx = world_x(p) - s->x, dz = world_z(p) - s->z, d = dx * dx + dz * dz;
            if (d < best_d && read_chain(car, trailer_chain, sizeof trailer_chain)) best_d = d, best = car;
        }
        if (best) read_chain(best, trailer_chain, sizeof trailer_chain);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        best = nullptr;
    }
    if (!best || !traffic_car_spec(best, chain, sizeof chain, &variant, &seed)) {
        g_host->log("[traffic] trailer test: no own car with trailers and a spawn spec (traffic on?)");
        return;
    }
    placement_t car_place, pieces[MAX_AI_TRAILERS];
    memcpy(&car_place, best + CAR_PLACE, sizeof car_place);
    int n = traffic_car_trailers(best, pieces, MAX_AI_TRAILERS);
    // turn the whole train to the truck's heading and put the car 25 m ahead of it
    float ql[4], qc[4], rot[4];
    quat_of(local, ql);
    quat_of(car_place, qc);
    yaw_quat(quat_yaw(ql) - quat_yaw(qc), rot);
    double fx, fz;
    quat_forward(local, &fx, &fz);
    double ax = world_x(local) + fx * 25, az = world_z(local) + fz * 25, cx = world_x(car_place), cz = world_z(car_place);
    auto moved = [&](const placement_t &p) {
        vec3 rel = quat_rotate(rot, {world_x(p) - cx, p.y - car_place.y, world_z(p) - cz});
        float q[4], out[4];
        quat_of(p, q);
        quat_mul_normalized(rot, q, out);
        return from_world(ax + rel.x, local.y + rel.y, az + rel.z, out[0], out[1], out[2], out[3]);
    };
    g_held.car = moved(car_place);
    for (int k = 0; k < n; k++) g_held.trailers[k] = moved(pieces[k]);
    g_held.n = n;
    g_held.source = best;
    float off[3] = {0, 0, 0};
    bool have_off = !raw && car_body_offset(best, off);
    g_held.slot = traffic_ai_spawn(chain, variant, seed, g_held.car, trailer_chain, n, g_held.trailers);
    if (have_off) traffic_ai_set_body_offset(g_held.slot, off);
    g_host->log("[traffic] trailer test: copy of '%s' + '%s' (%d trailers, %.0f m away) -> pool slot %d, held 25 m ahead; car body offset %s(%.2f %.2f %.2f)",
                chain, trailer_chain, n, sqrt(best_d), g_held.slot, have_off ? "" : "NONE ", off[0], off[1], off[2]);
}
void traffic_trailer_frame() {
    if (g_held.slot < 0) return;
    if (!traffic_ai_alive(g_held.slot)) {
        g_held.slot = -1;
        return;
    }
    traffic_ai_set(g_held.slot, g_held.car, 0x4203);  // headlights + the base lamp bits
    traffic_ai_set_trailers(g_held.slot, g_held.n, g_held.trailers);
}

void traffic_trailer_cmd(const ot_state *s, const char *args) {
    if (!strcmp(args, "trailers")) {
        peek_trailers(s);
    } else if (!strcmp(args, "aitrailer test") || !strcmp(args, "aitrailer test raw")) {
        trailer_test(s, !strcmp(args, "aitrailer test raw"));
    } else if (!strcmp(args, "aitrailer info") || !strcmp(args, "aitrailer info full")) {
        uint8_t *car = nullptr, *net, *mgr;
        if (g_held.slot < 0 || !traffic_ai_peek(g_held.slot, &car, &net, &mgr)) car = nullptr;
        trailer_info(s, car, g_held.source, !strcmp(args, "aitrailer info full"));
    } else if (!strcmp(args, "aitrailer bobtails")) {
        trailer_bobtails(s);
    } else if (!strcmp(args, "aitrailer sendcheck")) {
        trailer_sendcheck();
    } else if (!strcmp(args, "aitrailer diff")) {
        uint8_t *car = nullptr, *net, *mgr;
        if (g_held.slot < 0 || !traffic_ai_peek(g_held.slot, &car, &net, &mgr)) car = nullptr;
        trailer_diff(car, g_held.source);
    } else if (!strcmp(args, "aitrailers on") || !strcmp(args, "aitrailers off") || !strcmp(args, "aitrailers")) {
        if (strcmp(args, "aitrailers")) g_enabled = !strcmp(args, "aitrailers on");
        g_host->log("[traffic] trailers on received cars %s (new spawns); %llu trailer placements, %llu trailers activated", g_enabled ? "on" : "off",
                    (unsigned long long)g_placed, (unsigned long long)g_activated);
    } else {
        g_host->log("[traffic] usage: traffic trailers | traffic aitrailers [on|off] | traffic aitrailer test (again: remove)");
    }
}

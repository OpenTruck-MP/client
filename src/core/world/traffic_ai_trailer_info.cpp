// `traffic aitrailer info` (docs/09 "Trailers on received cars"): where a car and its trailers keep their transforms, for the held
// test copy, the own car it was copied from and the nearest own car with trailers. Per piece: +0x28, the render instance (model
// +0x168: u32 state, +0x10 placement), the model's local offset +0x1a0, the physics actor, and a line `frame` with all of them in
// the car's +0x28 frame (x right, y up, z back), so the copy's train can be compared with its source piece by piece. With
// `full`, also every float triple within 30 m of the trailer's position in the model, trailer, body and actor. Game thread.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "traffic.h"
#include "traffic_ai_internal.h"
#include "../quat.h"

static void scan_hits(const char *what, uint8_t *obj, size_t size, const placement_t &p, int depth) {
    for (size_t o = 0; o + 12 <= size; o += 4) {
        float *f = (float *)(obj + o);
        if (fabsf(f[0] - p.x) < 30 && fabsf(f[2] - p.z) < 30 && fabsf(f[1] - p.y) < 30 && (f[0] != 0 || f[2] != 0))
            g_host->log("[traffic] aitrailer info:     %s+0x%zx (%.2f %.2f %.2f) d(%.2f %.2f %.2f)", what, o, f[0], f[1], f[2], f[0] - p.x, f[1] - p.y,
                        f[2] - p.z), o += 8;
        if (depth > 0 && (o & 7) == 0) {
            uint8_t *q = *(uint8_t **)(obj + o);
            if ((uintptr_t)q > 0x10000 && (uintptr_t)q < 0x7ff000000000ull && !((uintptr_t)q & 7) && !IsBadReadPtr(q, 0x180)) {
                char sub[48];
                _snprintf_s(sub, sizeof sub, _TRUNCATE, "%s+0x%zx->", what, o);
                __try {
                    scan_hits(sub, q, 0x180, p, depth - 1);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
            }
        }
    }
}

// a point in the car's frame: world (x, y, z) relative to the car's +0x28, rotated by the inverse of its quaternion
struct car_frame {
    placement_t base;
    float inv[4];
    explicit car_frame(const placement_t &p) : base(p) {
        float q[4];
        quat_of(p, q);
        quat_conj(q, inv);
    }
    vec3 local(double wx, double wy, double wz) const { return quat_rotate(inv, {wx - world_x(base), wy - base.y, wz - world_z(base)}); }
    vec3 local(const placement_t &p) const { return local(world_x(p), p.y, world_z(p)); }
};
// sector-local actor position near ref (the actor's sector may be a neighbour of ref's)
static bool actor_world(uint8_t *body, const placement_t &ref, double *wx, double *wy, double *wz) {
    uint8_t *actor = body ? *(uint8_t **)(body + BODY_ACTOR) : nullptr;
    if (!actor) return false;
    const float *pos = (const float *)(actor + ACTOR_POS);
    double dx = pos[0] - ref.x, dz = pos[2] - ref.z;
    dx -= 512.0 * floor((dx + 256) / 512);
    dz -= 512.0 * floor((dz + 256) / 512);
    *wx = world_x(ref) + dx, *wy = pos[1], *wz = world_z(ref) + dz;
    return true;
}
// Body state 4..6 = crashed. The game then moves +0x28 (car and trailers) and leaves body+0x20's actor where the crash began:
// pushed in-game 2026-12-29, +0x28 went 2.4 m (trailers 4 m), the actors 3 cm. So the actor is no pose source for a crashed car.
bool body_crashed(const uint8_t *body) {
    return body && *(const uint32_t *)(body + BODY_STATE) >= 4 && *(const uint32_t *)(body + BODY_STATE) <= 6;
}
bool car_crashed(uint8_t *car) {
    __try {
        return body_crashed(*(uint8_t **)(car + CAR_238));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool car_body_offset(uint8_t *car, float d[3]) {
    __try {
        placement_t cp;
        memcpy(&cp, car + CAR_PLACE, sizeof cp);
        uint8_t *body = *(uint8_t **)(car + CAR_238);
        double wx, wy, wz;
        if (!body || *(uint32_t *)(body + BODY_STATE) != 1 || !actor_world(body, cp, &wx, &wy, &wz)) return false;
        vec3 v = car_frame(cp).local(wx, wy, wz);
        if (fabs(v.x) > 5 || fabs(v.y) > 3 || fabs(v.z) > 8) return false;
        d[0] = (float)v.x, d[1] = (float)v.y, d[2] = (float)v.z;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
static int fmt_piece(char *out, size_t size, const char *name, const car_frame &f, const placement_t &place, uint8_t *model, uint8_t *body) {
    vec3 p = f.local(place);
    int n = _snprintf_s(out, size, _TRUNCATE, " | %s +28 (%.2f %.2f %.2f)", name, p.x, p.y, p.z);
    double wx, wy, wz;
    if (n > 0 && actor_world(body, place, &wx, &wy, &wz)) {
        vec3 a = f.local(wx, wy, wz);
        n += _snprintf_s(out + n, size - n, _TRUNCATE, " actor(st %u) (%.2f %.2f %.2f)", *(uint32_t *)(body + BODY_STATE), a.x, a.y, a.z);
    }
    uint8_t *inst = model ? *(uint8_t **)(model + MODEL_INSTANCE) : nullptr;
    if (n > 0 && inst) {
        placement_t ip;
        memcpy(&ip, inst + 0x10, sizeof ip);
        vec3 i = f.local(ip);
        n += _snprintf_s(out + n, size - n, _TRUNCATE, " inst(st %u) (%.2f %.2f %.2f)", *(uint32_t *)inst, i.x, i.y, i.z);
    }
    if (n > 0 && model) {
        const float *o = (const float *)(model + MODEL_OFFSET);
        n += _snprintf_s(out + n, size - n, _TRUNCATE, " off (%.2f %.2f %.2f) act %02x", o[0], o[1], o[2], model[ACTIVE_FLAGS]);
    }
    return n > 0 ? n : 0;
}
static void frame_line(const char *label, uint8_t *car) {
    placement_t cp;
    memcpy(&cp, car + CAR_PLACE, sizeof cp);
    car_frame f(cp);
    char line[1024];
    int n = _snprintf_s(line, sizeof line, _TRUNCATE, "[traffic] aitrailer info: %s frame", label);
    n += fmt_piece(line + n, sizeof line - n, "car", f, cp, *(uint8_t **)(car + CAR_MODEL), *(uint8_t **)(car + CAR_238));
    uint8_t *t = *(uint8_t **)(car + CAR_TRAILER);
    for (int k = 0; t && k < MAX_TRAILERS; k++, t = *(uint8_t **)(t + TR_NEXT)) {
        placement_t tp;
        memcpy(&tp, t + TR_PLACE, sizeof tp);
        char name[8];
        _snprintf_s(name, sizeof name, _TRUNCATE, "t%d", k);
        n += fmt_piece(line + n, sizeof line - n, name, f, tp, *(uint8_t **)(t + TR_MODEL), *(uint8_t **)(t + TR_BODY));
    }
    g_host->log("%s", line);
}

// float triples within 0.03 of d (its own frame's +0x28 -> actor offset) in obj and one pointer level below
static void find_triple(const char *what, uint8_t *obj, size_t size, vec3 d, int depth) {
    for (size_t o = 0; o + 12 <= size; o += 4) {
        const float *f = (const float *)(obj + o);
        if (fabsf(f[0] - (float)d.x) < 0.03f && fabsf(f[1] - (float)d.y) < 0.03f && fabsf(f[2] - (float)d.z) < 0.03f)
            g_host->log("[traffic] aitrailer info:     offset match %s+0x%zx (%.3f %.3f %.3f)", what, o, f[0], f[1], f[2]);
        uint8_t *q = (depth > 0 && !(o & 7)) ? *(uint8_t **)(obj + o) : nullptr;
        if ((uintptr_t)q > 0x10000 && (uintptr_t)q < 0x7ff000000000ull && !((uintptr_t)q & 7) && !IsBadReadPtr(q, 0x200)) {
            char sub[48];
            _snprintf_s(sub, sizeof sub, _TRUNCATE, "%s+0x%zx->", what, o);
            __try {
                find_triple(sub, q, 0x200, d, depth - 1);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
    }
}
// where the game keeps the car's +0x28 -> actor offset (in-game 17:58: (0, 0.31, 2.37) on an own car, model offset 2.85)
static void car_offset_search(uint8_t *car) {
    placement_t cp;
    memcpy(&cp, car + CAR_PLACE, sizeof cp);
    uint8_t *body = *(uint8_t **)(car + CAR_238);
    double wx, wy, wz;
    if (!body || *(uint32_t *)(body + BODY_STATE) == 3 || !actor_world(body, cp, &wx, &wy, &wz)) return;
    vec3 d = car_frame(cp).local(wx, wy, wz);
    g_host->log("[traffic] aitrailer info:   car +0x28 -> actor (%.3f %.3f %.3f): searching", d.x, d.y, d.z);
    find_triple("body", body, 0x238, d, 1);
    find_triple("model", *(uint8_t **)(car + CAR_MODEL), 0x328, d, 1);
    find_triple("car", car, 0x600, d, 0);
}

static void dump_train(const char *label, uint8_t *car, bool full) {
    placement_t cp;
    memcpy(&cp, car + CAR_PLACE, sizeof cp);
    g_host->log("[traffic] aitrailer info: %s car %p at sector (%d %d) (%.2f %.2f %.2f) q(%.3f %.3f %.3f %.3f)", label, car, cp.sx, cp.sz, cp.x, cp.y,
                cp.z, cp.qw, cp.qx, cp.qy, cp.qz);
    frame_line(label, car);
    if (!full) return;
    car_offset_search(car);
    uint8_t *t = *(uint8_t **)(car + CAR_TRAILER);
    for (int k = 0; t && k < MAX_TRAILERS; k++, t = *(uint8_t **)(t + TR_NEXT)) {
        placement_t tp;
        memcpy(&tp, t + TR_PLACE, sizeof tp);
        uint8_t *model = *(uint8_t **)(t + TR_MODEL);
        if (!model) continue;
        scan_hits("model", model, 0x238, tp, 1);
        scan_hits("trailer", t, 0x300, tp, 0);
        uint8_t *body = *(uint8_t **)(t + TR_BODY), *actor = body ? *(uint8_t **)(body + BODY_ACTOR) : nullptr;
        if (!body) continue;
        g_host->log("[traffic] aitrailer info:     [%d] body %p state %u flags %02x actor %p", k, body, *(uint32_t *)(body + BODY_STATE), body[BODY_FLAGS], actor);
        scan_hits("body", body, 0x238, tp, actor ? 0 : 1);
        if (actor) scan_hits("actor", actor, 0x200, tp, 1);
    }
}

static bool own_car_listed(uint8_t *mgr, uint8_t *car);
// `traffic aitrailer bobtails`: cars within 150 m (own and pool) whose trailer chain is set but that have no trailer object
static void bobtail_row(const char *kind, uint8_t *c, const ot_state *s) {
    const char *chain = *(const char **)(c + CAR_TRAILER_CHAIN + 8);
    if (!chain || IsBadReadPtr(chain, 1) || !chain[0] || *(uint8_t **)(c + CAR_TRAILER)) return;
    placement_t p;
    memcpy(&p, c + CAR_PLACE, sizeof p);
    double dx = world_x(p) - s->x, dz = world_z(p) - s->z, d = sqrt(dx * dx + dz * dz);
    if (d > 150) return;
    uint8_t *body = *(uint8_t **)(c + CAR_238);
    float q[4];
    quat_of(p, q);
    g_host->log("[traffic] aitrailer bobtails:   %s car %p %.0f m '%s' mode %u yaw %.0f deg body state %u flags %02x speed %.1f", kind, c, d, chain,
                c[CAR_MODE], quat_yaw(q) * 57.2958, body ? *(uint32_t *)(body + BODY_STATE) : 99u, body ? body[BODY_FLAGS] : 0,
                body ? *(float *)(body + 0x70) : 0.0f);
}
void trailer_bobtails(const ot_state *s) {
    __try {
        uint8_t *m = ai_mgr(), *data = m ? *(uint8_t **)(m + 0xf8) : nullptr;
        uint64_t count = m ? *(uint64_t *)(m + 0x100) : 0;
        for (uint64_t i = 0; data && i < count && i < 256; i++)
            if (uint8_t *c = *(uint8_t **)(data + i * 16)) bobtail_row("own", c, s);
        for (int slot = 0; slot < 64; slot++) {
            uint8_t *car, *net, *mgr;
            if (traffic_ai_peek(slot, &car, &net, &mgr)) bobtail_row("pool", car, s);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[traffic] aitrailer bobtails: fault while reading");
    }
    g_host->log("[traffic] aitrailer bobtails: done");
}
// `traffic aitrailer sendcheck`: what the sender reads for each own car's first trailer (traffic_car_trailers), in the car's
// frame, next to the trailer's own actor and +0x28; the 8 with the largest sideways / vertical offset of the sent pose
void trailer_sendcheck() {
    struct row { double bad; char text[300]; } rows[8] = {};
    int cars = 0;
    __try {
        uint8_t *m = ai_mgr(), *data = m ? *(uint8_t **)(m + 0xf8) : nullptr;
        uint64_t count = m ? *(uint64_t *)(m + 0x100) : 0;
        for (uint64_t i = 0; data && i < count && i < 256; i++) {
            uint8_t *c = *(uint8_t **)(data + i * 16), *t = c ? *(uint8_t **)(c + CAR_TRAILER) : nullptr;
            if (!t || c[CAR_MODE] != 0) continue;
            placement_t cp, sent[MAX_AI_TRAILERS], tp;
            memcpy(&cp, c + CAR_PLACE, sizeof cp);
            memcpy(&tp, t + TR_PLACE, sizeof tp);
            if (traffic_car_trailers(c, sent, MAX_AI_TRAILERS) < 1) continue;
            cars++;
            car_frame f(cp);
            vec3 s = f.local(sent[0]), p = f.local(tp);
            float qc[4], qs[4], qi[4], rel[4];
            quat_of(cp, qc);
            quat_of(sent[0], qs);
            quat_conj(qc, qi);
            quat_mul(qi, qs, rel);  // the sent rotation relative to the car's
            double bad = fabs(s.x) + fabs(s.y - 1.0);
            int slot = 0;
            for (int k = 1; k < 8; k++)
                if (rows[k].bad < rows[slot].bad) slot = k;
            if (bad <= rows[slot].bad) continue;
            rows[slot].bad = bad;
            _snprintf_s(rows[slot].text, sizeof rows[slot].text, _TRUNCATE, "car %p body st %u: sent (%.2f %.2f %.2f) rel q(%.3f %.3f %.3f %.3f); +28 (%.2f %.2f %.2f)", c,
                        *(uint8_t **)(t + TR_BODY) ? *(uint32_t *)(*(uint8_t **)(t + TR_BODY) + BODY_STATE) : 99u, s.x, s.y, s.z, rel[0], rel[1], rel[2], rel[3], p.x, p.y, p.z);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[traffic] aitrailer sendcheck: fault while reading");
    }
    g_host->log("[traffic] aitrailer sendcheck: %d own cars with trailers; worst sent first-trailer poses (car frame, x right y up z back):", cars);
    for (auto &r : rows)
        if (r.text[0]) g_host->log("[traffic] aitrailer sendcheck:   %s", r.text);
}
// `traffic aitrailer diff`: the held copy's physics bodies and actors vs. the source's (car, then each trailer): every 4-byte
// field that differs, except pairs of heap pointers and pairs of nearby floats (poses), for the collision hunt.
static bool heapish(uint64_t v) { return v > 0x10000 && v < 0x7ff000000000ull && !(v & 7); }
static void diff_block(const char *what, uint8_t *a, uint8_t *b, size_t size) {
    if (!a || !b) {
        g_host->log("[traffic] aitrailer diff: %s: copy %p source %p", what, a, b);
        return;
    }
    int shown = 0;
    for (size_t o = 0; o + 4 <= size && shown < 60; o += 4) {
        uint32_t x = *(uint32_t *)(a + o), y = *(uint32_t *)(b + o);
        if (x == y) continue;
        if (!(o & 7) && o + 8 <= size && heapish(*(uint64_t *)(a + o)) && heapish(*(uint64_t *)(b + o))) {
            o += 4;
            continue;
        }
        float fx = *(float *)&x, fy = *(float *)&y;
        if (fabsf(fx) > 1e-3f && fabsf(fx) < 1e5f && fabsf(fy) > 1e-3f && fabsf(fy) < 1e5f && fabsf(fx - fy) < 40) continue;
        g_host->log("[traffic] aitrailer diff: %s+0x%03zx copy %08x (%g) source %08x (%g)", what, o, x, fx, y, fy);
        shown++;
    }
}
static void diff_body(const char *name, uint8_t *body_a, uint8_t *body_b) {
    char what[32];
    _snprintf_s(what, sizeof what, _TRUNCATE, "%s body", name);
    diff_block(what, body_a, body_b, 0x238);
    uint8_t *aa = body_a ? *(uint8_t **)(body_a + BODY_ACTOR) : nullptr, *ab = body_b ? *(uint8_t **)(body_b + BODY_ACTOR) : nullptr;
    _snprintf_s(what, sizeof what, _TRUNCATE, "%s actor", name);
    diff_block(what, aa, ab, 0x200);
}
void trailer_diff(uint8_t *held, uint8_t *source) {
    __try {
        if (!held || !source || !own_car_listed(ai_mgr(), source)) {
            g_host->log("[traffic] aitrailer diff: needs the held copy and its source (traffic aitrailer test)");
            return;
        }
        diff_body("car", *(uint8_t **)(held + CAR_238), *(uint8_t **)(source + CAR_238));
        uint8_t *ta = *(uint8_t **)(held + CAR_TRAILER), *tb = *(uint8_t **)(source + CAR_TRAILER);
        for (int k = 0; ta && tb && k < MAX_TRAILERS; k++, ta = *(uint8_t **)(ta + TR_NEXT), tb = *(uint8_t **)(tb + TR_NEXT)) {
            char name[8];
            _snprintf_s(name, sizeof name, _TRUNCATE, "t%d", k);
            diff_body(name, *(uint8_t **)(ta + TR_BODY), *(uint8_t **)(tb + TR_BODY));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[traffic] aitrailer diff: fault while reading");
    }
}

static bool own_car_listed(uint8_t *mgr, uint8_t *car) {  // still on the manager's own list (it may have despawned)
    uint8_t *data = mgr ? *(uint8_t **)(mgr + 0xf8) : nullptr;
    uint64_t count = mgr ? *(uint64_t *)(mgr + 0x100) : 0;
    for (uint64_t i = 0; data && i < count && i < 256; i++)
        if (*(uint8_t **)(data + i * 16) == car) return true;
    return false;
}

void trailer_info(const ot_state *s, uint8_t *held, uint8_t *source, bool full) {
    __try {
        uint8_t *m = ai_mgr();
        if (held) dump_train("held copy", held, full);
        else g_host->log("[traffic] aitrailer info: no held copy up (traffic aitrailer test)");
        if (held && source && own_car_listed(m, source)) dump_train("source", source, full);
        else if (held) g_host->log("[traffic] aitrailer info: the source car is gone");
        for (int slot = 0; slot < 64; slot++) {  // received cars drawn with trailers (pool)
            uint8_t *car, *net, *mgr;
            if (!traffic_ai_peek(slot, &car, &net, &mgr) || car == held || !*(uint8_t **)(car + CAR_TRAILER)) continue;
            char label[16];
            _snprintf_s(label, sizeof label, _TRUNCATE, "pool %d", slot);
            frame_line(label, car);
        }
        uint8_t *own = nullptr;
        double best = 1e18;
        uint8_t *data = m ? *(uint8_t **)(m + 0xf8) : nullptr;
        uint64_t count = m ? *(uint64_t *)(m + 0x100) : 0;
        for (uint64_t i = 0; data && i < count && i < 256; i++) {
            uint8_t *c = *(uint8_t **)(data + i * 16);
            if (!c || c == source || !*(uint8_t **)(c + CAR_TRAILER) || c[CAR_MODE] != 0) continue;
            placement_t p;
            memcpy(&p, c + CAR_PLACE, sizeof p);
            double dx = world_x(p) - s->x, dz = world_z(p) - s->z;
            if (dx * dx + dz * dz < best) best = dx * dx + dz * dz, own = c;
        }
        if (own) dump_train("nearest own", own, full);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[traffic] aitrailer info: fault while reading");
    }
}

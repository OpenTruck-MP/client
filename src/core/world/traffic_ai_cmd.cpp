// `traffic ai*` test commands for the convoy-path AI cars (traffic_ai.cpp): aispawn / aidespawn / aiinfo (one test car held
// ahead of the truck), aidiff (read-only field diff against an own car), aiupdate / aisolid / aiunsnap switches. Game thread.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "traffic.h"
#include "traffic_ai_internal.h"

// `traffic aidiff`: read-only. Our test car and its model next to the nearest own car of the game (same classes), every u32 that
// differs and doesn't look like a pointer half, to find what the game sets on a drawn car that the remote spawn doesn't.
static void diff_block(const char *what, const uint8_t *ours, const uint8_t *theirs, size_t size) {
    char line[1024];
    int len = 0, shown = 0;
    for (size_t off = 0; off + 4 <= size; off += 4) {
        uint32_t a = *(const uint32_t *)(ours + off), b = *(const uint32_t *)(theirs + off);
        uint32_t ah = off + 8 <= size ? *(const uint32_t *)(ours + off + 4) : 0, bh = off + 8 <= size ? *(const uint32_t *)(theirs + off + 4) : 0;
        bool ptr = (off % 8 == 0) && ((ah >= 0x100 && ah <= 0x7fff) || (bh >= 0x100 && bh <= 0x7fff));  // user-mode pointer low half
        if (ptr) {
            off += 4;  // skip both halves
            continue;
        }
        if (a == b) continue;
        len += snprintf(line + len, sizeof line - len, " +%03zx:%08x/%08x", off, a, b);
        if (++shown % 6 == 0 || len > 900) {
            g_host->log("[traffic] aidiff %s ours/theirs:%s", what, line);
            len = 0;
        }
    }
    if (len) g_host->log("[traffic] aidiff %s ours/theirs:%s", what, line);
}
// Scene-graph transform node (prism, 0x60 B; set_world 0x1413cf940, set_parent 0x1413cf880 in 1.61.3.18): +0x00 cached world
// placement, +0x20 local placement, +0x40 parent, +0x48 first child, +0x50 next sibling, +0x58 world cache valid. A model's own
// node is at model+0x260; the game's cars have it at their world pose, ours at the origin (in-game 2026-10-19).
static void log_node_chain(const char *what, uint8_t *node) {
    for (int depth = 0; node && depth < 5; depth++, node = *(uint8_t **)(node + NODE_PARENT)) {
        const placement_t *w = (const placement_t *)node, *l = (const placement_t *)(node + NODE_LOCAL);
        g_host->log("[traffic] aidiff %s node[%d] %p valid %d world(%.1f, %.1f, %.1f) local(%.2f, %.2f, %.2f sec %d,%d) q(%.2f %.2f %.2f %.2f)",
                    what, depth, node, *(int32_t *)(node + NODE_VALID), world_x(*w), w->y, world_z(*w), l->x, l->y, l->z, l->sx, l->sz,
                    l->qw, l->qx, l->qy, l->qz);
    }
}
static void diff_with_own(const ot_state *s) {
    if (!g_test.netobj || !ai_car_alive(g_test)) {
        g_host->log("[traffic] ai: spawn a test car first");
        return;
    }
    __try {
        uint8_t *mgr = ai_mgr();
        uint8_t **own = *(uint8_t ***)(mgr + 0xf8);
        uint64_t count = *(uint64_t *)(mgr + 0x100);
        uint8_t *best = nullptr;
        double best_d = 1e18;
        for (uint64_t i = 0; own && i < count && i < 256; i++) {
            uint8_t *car = own[i * 2];  // 16-byte entries {car, flags}
            if (!car || *(void **)car != *(void **)g_test.car) continue;
            placement_t p;
            memcpy(&p, car + CAR_PLACE, sizeof p);
            double dx = world_x(p) - s->x, dz = world_z(p) - s->z, d = dx * dx + dz * dz;
            if (d < best_d) best_d = d, best = car;
        }
        if (!best) {
            g_host->log("[traffic] aidiff: no own car of the game to compare with (traffic local?)");
            return;
        }
        uint8_t *m1 = *(uint8_t **)(g_test.car + CAR_MODEL), *m2 = *(uint8_t **)(best + CAR_MODEL);
        g_host->log("[traffic] aidiff: ours %p (model %p) vs own %p (model %p, mode %u, %.0f m)", g_test.car, m1, best, m2, best[CAR_MODE],
                    sqrt(best_d));
        diff_block("car", g_test.car, best, 0x5a0);
        if (m1 && m2) diff_block("model", m1, m2, 0x328);
        diff_block("car+0x248 vis", g_test.car + CAR_VIS, best + CAR_VIS, 0x150);
        if (m1) log_node_chain("ours", m1 + MODEL_NODE);
        if (m2) log_node_chain("own", m2 + MODEL_NODE);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[traffic] aidiff: fault while reading");
    }
}

void traffic_ai_cmd(const ot_state *s, const char *args) {
    if (!strncmp(args, "aispawn", 7)) {
        char chain[131] = "";
        unsigned variant = 0xffff, seed = 0x12345678;
        float ahead = 12;
        if (sscanf(args + 7, " %130s %u %x %f", chain, &variant, &seed, &ahead) < 1 || !chain[0]) {
            g_host->log("[traffic] usage: traffic aispawn <traffic.unit> [variant] [seed hex] [m ahead]   e.g. traffic aispawn traffic.magnum");
            return;
        }
        if (g_test.netobj) {
            g_host->log("[traffic] ai: a test car exists; traffic aidespawn first");
            return;
        }
        if (!build_ok() || !ai_mgr() || !local_truck()) {
            g_host->log("[traffic] ai: no traffic manager / truck (or unknown game build)");
            return;
        }
        placement_t local;
        if (!read_local(&local)) return;
        double fx, fz;
        quat_forward(local, &fx, &fz);
        g_test.place = from_world(world_x(local) + fx * ahead, local.y, world_z(local) + fz * ahead, local.qw, local.qx, local.qy, local.qz);
        if (!ai_spawn_guarded(g_test, chain, (uint16_t)variant, seed)) {
            if (g_test.netobj && ai_car_alive(g_test)) ai_despawn_guarded(g_test, true);
            else if (g_test.netobj) ai_despawn_guarded(g_test, false);
            g_test = ai_car{};
            return;
        }
        g_host->log("[traffic] ai: holding it %.0f m ahead of the truck", ahead);
    } else if (!strcmp(args, "aidespawn")) {
        if (!g_test.netobj) g_host->log("[traffic] ai: no test car");
        else ai_despawn_guarded(g_test, ai_car_alive(g_test));
    } else if (!strcmp(args, "aiinfo")) {
        if (!g_test.netobj) {
            g_host->log("[traffic] ai: no test car");
            return;
        }
        bool alive = ai_car_alive(g_test);
        if (!alive) {
            g_host->log("[traffic] ai: netobj %p car %p is gone", g_test.netobj, g_test.car);
            return;
        }
        uint8_t *car = g_test.car, *model = *(uint8_t **)(car + CAR_MODEL), *vis = car + CAR_VIS;
        placement_t p;
        memcpy(&p, car + CAR_PLACE, sizeof p);
        g_host->log("[traffic] ai: netobj %p car %p mode %u pose world(%.1f, %.1f, %.1f) q(%.2f %.2f %.2f %.2f) model %p flags %08x "
                    "vis: netobj %p state %u flags %02x; pos state %u; update %s; player at (%.1f, %.1f, %.1f)",
                    g_test.netobj, car, car[CAR_MODE], world_x(p), p.y, world_z(p), p.qw, p.qx, p.qy, p.qz, model,
                    model ? *(uint32_t *)(model + MODEL_FLAGS) : 0, *(void **)(vis + VIS_NETOBJ), vis[VIS_STATE], vis[VIS_FLAGS],
                    g_test.netobj[AIV_POS_STATE], g_update ? "on" : "off", s->x, s->y, s->z);
        __try {  // what set_placement checks and writes (car vt+0x80)
            uint8_t *c238 = *(uint8_t **)(car + CAR_238), *inst = model ? *(uint8_t **)(model + MODEL_INSTANCE) : nullptr;
            float *mp = model ? (float *)(model + 0x260) : nullptr;
            g_host->log("[traffic] ai: car+0x238 %p (+0x1c %02x), model+0x168 %p (state %u, model+0x260 = %p), model+0x260 (%.1f %.1f %.1f "
                        "sec %08x q %.2f %.2f %.2f %.2f), model+0x2b8 %u, active flags %02x",
                        c238, c238 ? c238[0x1c] : 0xffu, inst, inst ? *(uint32_t *)inst : 0xffffffffu, model ? model + 0x250 : nullptr,
                        mp ? mp[0] : 0, mp ? mp[1] : 0, mp ? mp[2] : 0, mp ? *(uint32_t *)(mp + 3) : 0, mp ? mp[4] : 0, mp ? mp[5] : 0,
                        mp ? mp[6] : 0, mp ? mp[7] : 0, model ? *(uint32_t *)(model + 0x2b8) : 0, model ? model[ACTIVE_FLAGS] : 0xffu);
            uint8_t *actor = c238 ? *(uint8_t **)(c238 + BODY_ACTOR) : nullptr;
            g_host->log("[traffic] ai: body state %u flags %02x actor %p scene %p (solid %s)", c238 ? *(uint32_t *)(c238 + BODY_STATE) : 0xffffffffu,
                        c238 ? c238[BODY_FLAGS] : 0xffu, actor, actor ? *(void **)(actor + ACTOR_SCENE) : nullptr, g_solid ? "on" : "off");
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_host->log("[traffic] ai: fault reading the set_placement fields");
        }
    } else if (!strcmp(args, "aidiff")) {
        diff_with_own(s);
    } else if (!strcmp(args, "aiupdate on") || !strcmp(args, "aiupdate off")) {
        g_update = !strcmp(args, "aiupdate on");
        g_host->log("[traffic] ai: per-frame vt+0x30 update %s", g_update ? "on" : "off");
    } else if (!strcmp(args, "aisolid on") || !strcmp(args, "aisolid off")) {
        g_solid = !strcmp(args, "aisolid on");
        g_host->log("[traffic] ai: physics body activation %s (next spawn)", g_solid ? "on" : "off");
    } else if (!strcmp(args, "aibodyoff on") || !strcmp(args, "aibodyoff off")) {
        g_bodyoff = !strcmp(args, "aibodyoff on");
        g_host->log("[traffic] ai: owner's body offset for the car's netobj pose: %s", g_bodyoff ? "on" : "off");
    } else if (!strcmp(args, "aiunsnap on") || !strcmp(args, "aiunsnap off")) {
        g_unsnap = !strcmp(args, "aiunsnap on");
        g_host->log("[traffic] ai: interpolation snap time pinned in the past: %s", g_unsnap ? "on" : "off");
    } else if (!strncmp(args, "aistep", 6)) {
        ai_step_cmd(args[6] ? args + 7 : "");
    } else if (!strncmp(args, "ailane", 6)) {
        traffic_ai_lane_cmd(s, args + 6);
    }
}

// The game's GPS route planner (docs/10): `gps` reads it, `gps to/add/clear` sets a custom route or via-points through the
// game's own set_route, `gps watch` logs every planner change. Game thread.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "../core_internal.h"

using namespace game;

// ---- GPS route (docs/10) ----
// `gps`                          dump the route planner (mode, lists, ahead entries)
// `gps to <x> <z> | <x> <y> <z> | mark`   route to a world point (snapped to the nearest road node). On a job (or any route with a
//                                fixed destination) it becomes a via-point before the destination instead, like a map marker.
// `gps add ...`                  same arguments: add a via-point (before the destination if the route has a fixed one)
// `gps mark`                     remember the truck's position (for `gps to mark` / `gps add mark` later)
// `gps clear`                    custom route: clear it; fixed destination: drop the via-points, keep the destination
constexpr uint64_t FN_RP_SET = 0x1404fc3a0,  // (rp, mode, behind*, ahead*, avoid*, history*): copy lists, bump revision, recompute, notify
    FN_RP_CLEAR = 0x1404fc000,               // (rp)
    FN_NEAREST_NODE = 0x1407b65b0,           // (game_ctrl, node* out, item hint or 0, int fx3[3], u8 slot+0x28, u8 0, char search 1)
    VT_ARRAY_VIEW = 0x1421fc348;             // array_t vtable the game uses over caller-owned memory (0x141358e90, 0x1404fc170)
constexpr size_t CTRL_ROUTE = 0x4128;
constexpr rp_off RP_MODE{0x1c8}, RP_BEHIND{0x1d0}, RP_AHEAD{0x1f8}, RP_AVOID{0x220}, RP_HISTORY{0x248}, RP_REV{0x270};  // the RP_ lists are array_t (ARR_DATA / ARR_SIZE)
constexpr actor_off SLOT_NODE_SEARCH{0x28};  // u8 the nearest-node lookup gets from the local slot (meaning unknown)
constexpr int ROUTE_CUSTOM = 5;
struct route_node_t {  // type 2 = none; dir 0 fwd, 1 back, 2 any
    int32_t type;
    uint32_t idx;
    uint64_t item;
    uint32_t dir, pad;
};
struct node_array_t {  // array_t: +8 data, +0x10 count
    const void *vtable;
    route_node_t *data;
    uint64_t count, capacity;
};
static_assert(sizeof(route_node_t) == 24, "route_node_t");
static bool g_gps_marked, g_gps_watch;
static double g_gps_mark[3];

static const char *route_mode_name(int mode) {
    static const char *names[] = {"none", "job", "dock", "service", "garage", "custom", "job2", "mode7"};
    return (unsigned)mode < 8 ? names[mode] : "?";
}
// Modes whose destination is the last ahead entry and survives marker edits (0x1410151f0); 0 = none, 5 = custom.
static bool route_fixed_dest(int mode) { return (unsigned)(mode - 1) < 4 || (unsigned)(mode - 6) < 2; }
static uint8_t *route_planner() {
    void *ctrl = game_ctrl();
    return ctrl ? (uint8_t *)ctrl + CTRL_ROUTE : nullptr;
}
static size_t route_ahead(uint8_t *planner, route_node_t *out, size_t max) {
    size_t count = field<uint64_t>(planner, RP_AHEAD + ARR_SIZE);
    route_node_t *data = field<route_node_t *>(planner, RP_AHEAD + ARR_DATA);
    if (count > max) count = max;
    if (count) memcpy(out, data, count * sizeof *out);
    return count;
}
static void gps_dump() {
    uint8_t *planner = route_planner();
    if (!planner) {
        g_host->log("[core] gps: no game_ctrl (profile not loaded?)");
        return;
    }
    __try {
        int mode = field<int32_t>(planner, RP_MODE);
        g_host->log("[core] gps: mode %d (%s) rev %d behind %llu ahead %llu avoid %llu history %llu", mode, route_mode_name(mode),
                    field<int32_t>(planner, RP_REV), field<uint64_t>(planner, RP_BEHIND + ARR_SIZE),
                    field<uint64_t>(planner, RP_AHEAD + ARR_SIZE), field<uint64_t>(planner, RP_AVOID + ARR_SIZE),
                    field<uint64_t>(planner, RP_HISTORY + ARR_SIZE));
        route_node_t ahead[32];
        size_t count = route_ahead(planner, ahead, 32);
        for (size_t i = 0; i < count; i++)
            g_host->log("[core] gps:   ahead[%zu] type %d idx %u item %llx dir %u", i, ahead[i].type, ahead[i].idx, ahead[i].item,
                        ahead[i].dir);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] gps: read fault");
    }
}
static bool gps_snap(double x, double y, double z, route_node_t *out) {
    void *ctrl = game_ctrl();
    *out = {2, 0, 0, 2, 0};
    if (!ctrl) return false;
    int32_t fixed[3] = {(int32_t)lround(x * 256), (int32_t)lround(y * 256), (int32_t)lround(z * 256)};  // 24.8 fixed point
    __try {
        void *slot = field<void *>(ctrl, CTRL_LOCAL_SLOT);
        uint8_t search = slot ? field<uint8_t>(slot, SLOT_NODE_SEARCH) : 0;
        game_fn<void *(void *, route_node_t *, void *, int32_t *, uint8_t, uint8_t, char)>(FN_NEAREST_NODE)(ctrl, out, nullptr, fixed,
                                                                                                           search, 0, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] gps: nearest-node lookup faulted");
        return false;
    }
    g_host->log("[core] gps: (%.1f, %.1f, %.1f) -> node type %d idx %u item %llx dir %u", x, y, z, out->type, out->idx, out->item,
                out->dir);
    return out->type != 2;
}
static bool gps_set(int mode, route_node_t *ahead, size_t count) {
    uint8_t *planner = route_planner();
    if (!planner) return false;
    route_node_t none{2, 0, 0, 2, 0};
    node_array_t behind_view{game_addr(VT_ARRAY_VIEW), &none, 0, 1}, ahead_view{game_addr(VT_ARRAY_VIEW), ahead, count, count};
    __try {
        game_fn<void(void *, int, void *, void *, void *, void *)>(FN_RP_SET)(planner, mode, &behind_view, &ahead_view,
                                                                              planner + RP_AVOID, planner + RP_HISTORY);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] gps: set_route faulted");
        return false;
    }
    return true;
}
void cmd_gps(const ot_state *s, const char *args) {
    while (*args == ' ') args++;
    uint8_t *planner = route_planner();
    if (!planner) {
        g_host->log("[core] gps: no game_ctrl (profile not loaded?)");
        return;
    }
    if (!*args) {
        gps_dump();
        return;
    }
    if (!strcmp(args, "watch on") || !strcmp(args, "watch off")) {
        g_gps_watch = args[7] == 'n';
        g_host->log("[core] gps watch %s", g_gps_watch ? "on" : "off");
        return;
    }
    if (!strcmp(args, "mark")) {
        g_gps_mark[0] = s->x;
        g_gps_mark[1] = s->y;
        g_gps_mark[2] = s->z;
        g_gps_marked = true;
        g_host->log("[core] gps: marked (%.1f, %.1f, %.1f)", s->x, s->y, s->z);
        return;
    }
    int mode = field<int32_t>(planner, RP_MODE);
    bool fixed = route_fixed_dest(mode);
    route_node_t ahead[33];
    size_t count = 0;
    __try {
        count = route_ahead(planner, ahead, 32);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] gps: read fault");
        return;
    }
    if (!strcmp(args, "clear")) {
        if (fixed && count) {
            if (gps_set(mode, &ahead[count - 1], 1))
                g_host->log("[core] gps: via-points dropped, %s destination kept", route_mode_name(mode));
        } else {
            __try {
                game_fn<void(void *)>(FN_RP_CLEAR)(planner);
                g_host->log("[core] gps: route cleared");
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                g_host->log("[core] gps: clear faulted");
            }
        }
        return;
    }
    bool to = !strncmp(args, "to ", 3), add = !strncmp(args, "add ", 4);
    if (!to && !add) {
        g_host->log("[core] gps: usage gps | gps to <x> <z> | gps to <x> <y> <z> | gps add ... | gps to mark | gps mark | gps clear");
        return;
    }
    const char *point = args + (to ? 3 : 4);
    double x, y, z;
    if (!strcmp(point, "mark")) {
        if (!g_gps_marked) {
            g_host->log("[core] gps: no mark yet (gps mark)");
            return;
        }
        x = g_gps_mark[0];
        y = g_gps_mark[1];
        z = g_gps_mark[2];
    } else if (sscanf(point, "%lf %lf %lf", &x, &y, &z) != 3) {
        if (sscanf(point, "%lf %lf", &x, &z) != 2) {
            g_host->log("[core] gps: need <x> <z> or <x> <y> <z>");
            return;
        }
        y = s->y;  // the node search box is +-650 m high, the truck's height is close enough
    }
    route_node_t node;
    if (!gps_snap(x, y, z, &node)) {
        g_host->log("[core] gps: no road node near that point");
        return;
    }
    if (to && !fixed) {
        if (gps_set(ROUTE_CUSTOM, &node, 1)) g_host->log("[core] gps: custom route set");
        return;
    }
    if (count >= 32) {
        g_host->log("[core] gps: route already has %zu points", count);
        return;
    }
    if (fixed && count) {  // via-point before the destination
        ahead[count] = ahead[count - 1];
        ahead[count - 1] = node;
    } else {
        ahead[count] = node;
    }
    count++;
    if (gps_set(fixed ? mode : ROUTE_CUSTOM, ahead, count))
        g_host->log("[core] gps: via-point added%s (%zu ahead points, %s route)", to && fixed ? " (the destination is fixed)" : "",
                    count, route_mode_name(fixed ? mode : ROUTE_CUSTOM));
}
// `gps watch on|off`: log every planner change (mode, revision, ahead list). For the "map marker drops the job route"
// bug (Bugs.md): the map keeps a job destination only while the mode is a job mode AND ahead is non-empty (0x1410151f0);
// the job refresher 0x140620cf0 re-sets ahead = [destination] (dropping markers) when the last entry is not it.
// coupled = game_ctrl+0x31b0 -> +0xc8 -> +0xfb8 non-null, the refresher's "coupled" test.
void tick_gps_watch() {
    if (!g_gps_watch) return;
    uint8_t *planner = route_planner();
    if (!planner) return;
    static int prev_mode = -1, prev_rev = -1, prev_coupled = -1;
    static uint64_t prev_count = ~0ull;
    static route_node_t prev_last;
    __try {
        int mode = field<int32_t>(planner, RP_MODE), rev = field<int32_t>(planner, RP_REV);
        route_node_t ahead[32];
        size_t count = route_ahead(planner, ahead, 32);
        route_node_t last = count ? ahead[count - 1] : route_node_t{2, 0, 0, 2, 0};
        uint8_t *ctrl = (uint8_t *)game_ctrl(), *slot = ctrl ? field<uint8_t *>(ctrl, CTRL_LOCAL_SLOT) : nullptr;
        uint8_t *trailer = slot ? field<uint8_t *>(slot, SLOT_TRAILER) : nullptr;
        int coupled = trailer && field<void *>(trailer, TRL_JOINT) ? 1 : 0;
        if (mode == prev_mode && rev == prev_rev && count == prev_count && coupled == prev_coupled &&
            !memcmp(&last, &prev_last, sizeof last))
            return;
        g_host->log("[core] gps watch: mode %d (%s) rev %d ahead %llu behind %llu cpl %d | last type %d idx %u item %llx dir %u%s", mode,
                    route_mode_name(mode), rev, (unsigned long long)field<uint64_t>(planner, RP_AHEAD + ARR_SIZE),
                    (unsigned long long)field<uint64_t>(planner, RP_BEHIND + ARR_SIZE), coupled, last.type, last.idx,
                    (unsigned long long)last.item, last.dir,
                    route_fixed_dest(mode) && !count ? "  <-- job mode with EMPTY ahead (a map marker now drops the destination)" : "");
        for (size_t i = 0; i + 1 < count; i++)
            g_host->log("[core] gps watch:   ahead[%zu] type %d idx %u item %llx", i, ahead[i].type, ahead[i].idx,
                        (unsigned long long)ahead[i].item);
        prev_mode = mode;
        prev_rev = rev;
        prev_count = count;
        prev_coupled = coupled;
        prev_last = last;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_gps_watch = false;
        g_host->log("[core] gps watch: read fault, off");
    }
}

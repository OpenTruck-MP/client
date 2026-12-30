// Received AI cars and trailers move in step with the game's physics (docs/09 "Jumpy copies"). The game steps physics at a fixed
// 60 Hz on its sim clock and catches up with the wall clock in whole steps, so a frame may run 0, 1 or 2 of them. A kinematic
// (state 3) body asks the vis sampler 0x1409813e0 for its pose in every step, and used to get the one pose we wrote for the
// frame: at 100 km/h that is up to half a metre off, back and forth. Now the frame leaves two poses per netobj, at the sim time of
// the last step and STEP_AHEAD_US later, and a detour on the sampler writes the pose for the step's own time just before the
// game reads it. `traffic aistep on|off` (off = one pose per frame, as before). 1.61.3.1 VAs (addrmap translates).
#include <windows.h>
#include <atomic>
#include <math.h>
#include <string.h>

#include "traffic.h"
#include "traffic_ai_internal.h"
#include "traffic_play.h"
#include "../hook.h"

constexpr uint64_t FN_VIS_SAMPLE = 0x1409813e0;  // placement *(vis, placement *out, ?, const placement *default)
// mov [rsp+0x18], r8; push rbp; push rsi; push rdi; lea rbp, [rsp-0x30]; sub rsp, 0x130 (position independent, same in all builds)
static const uint8_t SAMPLE_PROLOGUE[] = {0x4c, 0x89, 0x44, 0x24, 0x18, 0x55, 0x56, 0x57, 0x48, 0x8d,
                                          0x6c, 0x24, 0xd0, 0x48, 0x81, 0xec, 0x30, 0x01, 0x00, 0x00};
constexpr double MAX_AHEAD = 3;  // x STEP_AHEAD_US: steps in one very long frame go on this far, then the car waits
static bool g_step = true;       // `traffic aistep on|off`
static inline_hook g_hook;
static bool g_tried;
typedef void *(*sample_fn)(uint8_t *, void *, void *, void *);
static sample_fn g_orig;

struct step_entry {
    uint8_t *netobj;
    placement_t from, to;
};
struct step_table {
    int64_t start;  // sim time of `from`
    int count;
    step_entry entries[(AI_MAX + 1) * (1 + MAX_AI_TRAILERS)];
};
static step_table g_tables[2];             // the frame fills one while the sampler reads the other
static std::atomic<int> g_live{-1};        // which one the sampler reads, -1 = none
static std::atomic<uint32_t> g_steps, g_other_thread, g_late;
static DWORD g_frame_thread;

static int64_t sim_time() {
    uint8_t *clock = *(uint8_t **)game_addr(NET_CLOCK_PTR);
    return clock ? field<int64_t>(clock, CLK_SIM_TIME) : 0;
}
double traffic_sim_now(double wall_s) {
    static tplay::sim_clock aligned;
    int64_t sim = 0;
    __try {
        if (build_ok()) sim = sim_time();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return sim ? aligned.at(sim / 1000.0, wall_s * 1000.0) / 1000.0 : wall_s;
}

static placement_t between(const placement_t &a, const placement_t &b, double f) {
    float qa[4] = {a.qw, a.qx, a.qy, a.qz}, qb[4] = {b.qw, b.qx, b.qy, b.qz}, q[4];
    tplay::track::turn(qa, qb, f, q);
    return from_world(world_x(a) + (world_x(b) - world_x(a)) * f, a.y + (b.y - a.y) * (float)f, world_z(a) + (world_z(b) - world_z(a)) * f,
                      q[0], q[1], q[2], q[3]);
}
static void write_step_pose(uint8_t *vis) {
    int live = g_live.load(std::memory_order_acquire);
    if (live < 0 || !g_step) return;
    uint8_t *netobj = *(uint8_t **)(vis + VIS_NETOBJ);
    if (!netobj) return;
    const step_table &table = g_tables[live];
    for (int i = 0; i < table.count; i++) {
        const step_entry &e = table.entries[i];
        if (e.netobj != netobj) continue;
        double f = (double)(sim_time() - table.start) / STEP_AHEAD_US;
        if (f > MAX_AHEAD) f = MAX_AHEAD, g_late++;
        if (f < 0) f = 0;
        placement_t p = between(e.from, e.to, f);
        memcpy(netobj + AIV_POS, &p, 16);
        memcpy(netobj + AIV_QUAT, &p.qw, 16);
        field<int64_t>(netobj, NETOBJ_PREV_TS) = 0;
        field<int64_t>(netobj, NETOBJ_TS) = rv_net_time() - AI_DELAY_US;
        if (g_unsnap) *(int64_t *)(vis + VIS_STATE + BUF_SNAP_TS) = INT64_MIN / 4;
        g_steps++;
        if (GetCurrentThreadId() != g_frame_thread) g_other_thread++;
        return;
    }
}
static void *sample_detour(uint8_t *vis, void *out, void *arg, void *fallback) {
    __try {
        write_step_pose(vis);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_step = false;  // back to one pose per frame
    }
    return g_orig(vis, out, arg, fallback);
}

// Every frame, after the cars were placed: the poses for the steps until the next frame
void ai_step_publish(const ai_car *const *cars, int n) {
    g_frame_thread = GetCurrentThreadId();
    int spare = g_live.load() == 0 ? 1 : 0;
    step_table &table = g_tables[spare];
    table.count = 0;
    table.start = sim_time();
    for (int i = 0; i < n; i++) {
        const ai_car &c = *cars[i];
        if (!c.netobj) continue;
        table.entries[table.count++] = {c.netobj, net_pose(c, c.place), net_pose(c, c.have_next ? c.next : c.place)};
        for (int k = 0; k < c.trailers; k++) table.entries[table.count++] = {c.tnet[k], c.tplace[k], c.have_next ? c.tnext[k] : c.tplace[k]};
    }
    g_live.store(table.count ? spare : -1, std::memory_order_release);
}
void ai_step_clear() { g_live = -1; }

void ai_step_hook_tick() {
    if (g_hook.target || g_tried || !build_ok()) return;
    g_tried = true;
    g_orig = (sample_fn)g_hook.install(game_addr(FN_VIS_SAMPLE), SAMPLE_PROLOGUE, sizeof SAMPLE_PROLOGUE, (void *)sample_detour);
    g_host->log("[traffic] ai step hook %s", g_orig ? "installed" : "NOT installed (prologue differs): received cars move once per frame");
}
void ai_step_unhook() {
    ai_step_clear();
    if (g_hook.target) g_hook.remove();
    g_tried = false;
}
void ai_step_cmd(const char *args) {
    if (!strcmp(args, "on") || !strcmp(args, "off")) g_step = !strcmp(args, "on");
    g_host->log("[traffic] ai step: %s, hook %s; since the last call %u poses for physics steps, %u past the frame's range, %u on another thread",
                g_step ? "on" : "off", g_hook.target ? "installed" : "missing", g_steps.exchange(0), g_late.exchange(0), g_other_thread.exchange(0));
}

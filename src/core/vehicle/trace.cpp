// `trace <file>|off`: every frame the local truck + trailer and every drawn rv + its trailer, with unix time, as CSV in the data
// dir. Two PCs' traces compared (tools/scenarios/drive_trace.py) give the real sync error, delay and smoothness.
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "../core_internal.h"
#include "../quat.h"
#include "../world/traffic.h"

using namespace game;

static FILE *g_trace;
static double g_trace_end;                // stops by itself (host clock)
constexpr double TRACE_MAX_SECS = 180;

static double unix_ms() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return ((((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - 116444736000000000ull) / 10000.0;
}
// player 0 = this PC's own vehicle; `clock` = the game clock in game seconds since day 0 (own truck only)
static void row(double t, unsigned player, const char *what, const placement_t &p, double clock) {
    float q[4];
    quat_of(p, q);
    fprintf(g_trace, "%.2f,%u,%s,%.4f,%.4f,%.4f,%.5f,%.3f\n", t, player, what, world_x(p), (double)p.y, world_z(p), quat_heading(q), clock);
}
static bool placement(void *unit, placement_t *out) {
    memset(out, 0, sizeof *out);
    return unit && vcall<bool>(unit, V_GET_PLACEMENT, out);
}
static void trace_stop(const char *why) {
    if (!g_trace) return;
    fclose(g_trace);
    g_trace = nullptr;
    if (g_host) g_host->log("[core] trace: stopped (%s)", why);
}
void trace_close() { trace_stop("core unload"); }

static double g_car_time;
static void car_row(unsigned player, const char *what, const placement_t &p) { row(g_car_time, player, what, p, -1); }
void trace_frame(const ot_state *s) {
    if (!g_trace) return;
    if (s->time_s > g_trace_end) {
        trace_stop("time limit");
        return;
    }
    if (s->paused || !build_ok()) return;
    __try {
        double t = unix_ms(), clock = -1;
        if (uint8_t *econ = (uint8_t *)economy()) clock = field<uint32_t>(econ, ECON_MINUTES) * 60.0 + field<float>(econ, ECON_SECONDS);
        placement_t p;
        void *truck = local_truck(), *trailer = local_trailer();
        if (placement(truck, &p)) row(t, 0, "truck", p, clock);
        if (truck && trailer && field<void *>(trailer, TRL_MASTER) == truck && placement(trailer, &p)) row(t, 0, "trailer", p, -1);
        for (int i = 1; i < RV_MAX; i++) {
            const rv_slot &slot = g_rv_slots[i];
            if (!slot.netobj || slot.stage < 3 || !slot.player) continue;
            if (uint8_t *rv = field<uint8_t *>(slot.netobj, NETOBJ_RV)) {
                memcpy(&p, rv + RV_POSE, sizeof p);
                row(t, slot.player, "truck", p, -1);
            }
            uint8_t *trailer_rv = slot.trailer_netobj ? field<uint8_t *>(slot.trailer_netobj, NETOBJ_RV) : nullptr;
            if (trailer_rv) {
                memcpy(&p, trailer_rv + RV_POSE, sizeof p);
                row(t, slot.player, "trailer", p, -1);
            }
        }
        g_car_time = t;
        traffic_send_trace(car_row);
        traffic_recv_trace(car_row);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        trace_stop("fault while reading");
    }
}

void cmd_trace(const char *args, double now) {
    while (*args == ' ') args++;
    if (!strcmp(args, "off")) {
        if (g_trace) trace_stop("trace off");
        else g_host->log("[core] trace: not running");
        return;
    }
    if (!*args || strpbrk(args, "\\/:")) {
        g_host->log("[core] trace <file name>|off  (into %s, stops after %.0f s)", g_host->data_dir, TRACE_MAX_SECS);
        return;
    }
    trace_stop("new trace");
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s%s", g_host->data_dir, args);
    g_trace = fopen(path, "wt");
    if (!g_trace) {
        g_host->log("[core] trace: can't open %s", path);
        return;
    }
    fprintf(g_trace, "unix_ms,player,what,x,y,z,heading,clock\n");
    g_trace_end = now + TRACE_MAX_SECS;
    g_host->log("[core] trace: writing %s", path);
}

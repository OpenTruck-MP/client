// Sync quality test (docs/04 "Sync quality"): joins a server as an observer and samples one remote at 60 fps with the core's
// net module, the way the game does, then scores how smooth the result is. Drive the remote with
//   python tools/fake_client.py --port <p> circle --center 0,0,0 --radius 20 --speed 8
// (optionally through tools/netem.py, both in the server repo, for latency/jitter/loss). Because the remote drives an exact circle, no ground truth
// clock is needed: a smooth result stays on the circle (radial error) at constant speed (speed error, stutters, snaps).
//   sync_test <ip> <port> <seconds> <mode 1|2> [radius 20] [speed 8]
#include <windows.h>
#include <timeapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <vector>
#include <algorithm>

#include "../src/core/net/net.h"

static bool g_quiet;
static void log_line(const char *fmt, ...) {
    if (g_quiet) return;
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
    fflush(stdout);
}

static double now_s() {
    static LARGE_INTEGER freq, start;
    LARGE_INTEGER count;
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
    }
    QueryPerformanceCounter(&count);
    return (double)(count.QuadPart - start.QuadPart) / (double)freq.QuadPart;
}

static double percentile(std::vector<double> values, double fraction) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    return values[(size_t)((values.size() - 1) * fraction)];
}

static double mean(const std::vector<double> &values) {
    if (values.empty()) return 0;
    double sum = 0;
    for (double value : values) sum += value;
    return sum / values.size();
}

int main(int argc, char **argv) {
    if (argc < 5) {
        printf("usage: sync_test <ip> <port> <seconds> <mode 1|2> [radius] [speed]\n");
        return 2;
    }
    const char *ip = argv[1];
    uint16_t port = (uint16_t)atoi(argv[2]);
    double secs = atof(argv[3]);
    int mode = atoi(argv[4]);
    double radius = argc > 5 ? atof(argv[5]) : 20, speed = argc > 6 ? atof(argv[6]) : 8;
    timeBeginPeriod(1);
    net::set_log(log_line);
    net::set_sync_mode(mode);
    if (!net::connect(ip, port, "synctest", 0, now_s())) return 1;
    // wait for the roster and a few states
    double start = 0;
    uint16_t remote_id = 0;
    while (now_s() < 10) {
        net::poll(now_s());
        uint16_t ids[8];
        if (net::roster_ready(now_s()) && net::remotes(ids, 8) > 0) {
            net::pose pose;
            if (net::sample(ids[0], now_s(), &pose)) {
                remote_id = ids[0];
                start = now_s() + 2;
                break;
            }
        }
        Sleep(5);
    }
    if (!remote_id) {
        printf("RESULT FAIL: no remote to watch\n");
        return 1;
    }
    g_quiet = true;
    while (now_s() < start) {  // settle
        net::poll(now_s());
        net::pose pose;
        net::sample(remote_id, now_s(), &pose);
        Sleep(16);
    }
    net::sync_counters before;
    net::get_sync_counters(&before);
    std::vector<double> radial_err, speed_err;
    int stutters = 0, snaps = 0, frames = 0;
    double last_t = 0, last_x = 0, last_z = 0;
    double end = start + secs, next_frame = start;
    while (now_s() < end) {
        double now = now_s();
        if (now < next_frame) {
            Sleep(1);
            continue;
        }
        next_frame += 1.0 / 60;
        net::poll(now);
        net::pose pose;
        if (!net::sample(remote_id, now, &pose)) continue;
        double x = pose.pos[0], z = pose.pos[2];
        radial_err.push_back(fabs(sqrt(x * x + z * z) - radius));
        if (last_t > 0) {
            double dt = now - last_t, step = sqrt((x - last_x) * (x - last_x) + (z - last_z) * (z - last_z));
            double frame_speed = step / dt;
            speed_err.push_back(fabs(frame_speed - speed));
            if (fabs(frame_speed - speed) > 0.25 * speed) stutters++;
            if (step > speed * dt * 3 + 0.2) snaps++;
        }
        last_t = now;
        last_x = x;
        last_z = z;
        frames++;
    }
    net::sync_counters after;
    net::get_sync_counters(&after);
    net::disconnect(true);
    double sampled = (double)(after.frames - before.frames);
    printf("mode %d, %d frames: radial err mean %.3f p99 %.3f max %.3f m | speed err p50 %.2f p99 %.2f max %.2f m/s | "
           "stutters %.1f%% snaps %d | extrap %.1f%% hold %.1f%% teleports %llu | delay %.0f ms\n",
           mode, frames, mean(radial_err), percentile(radial_err, 0.99), percentile(radial_err, 1.0), percentile(speed_err, 0.5),
           percentile(speed_err, 0.99), percentile(speed_err, 1.0), frames ? 100.0 * stutters / frames : 0, snaps,
           sampled ? 100.0 * (after.extrapolated - before.extrapolated) / sampled : 0,
           sampled ? 100.0 * (after.held - before.held) / sampled : 0, (unsigned long long)(after.teleports - before.teleports),
           sampled ? 1000.0 * (after.delay_sum - before.delay_sum) / sampled : 0);
    timeEndPeriod(1);
    return 0;
}

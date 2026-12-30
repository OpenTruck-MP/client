// Plays a short evening through net/stats.cpp without the game (fast timings), for test/stats_test.py or a real copy of the site:
//   stats_selftest <url>      each step is printed when it starts
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>

#include "../src/core/net/stats.h"

static void log_line(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
    fflush(stdout);
}
static ot_state g_s;
static void run(const char *step, bool joined, int ms) {
    log_line("step %s", step);
    for (int t = 0; t < ms; t += 20) {
        stats::tick(&g_s, joined);
        Sleep(20);
    }
}
static void deliver(float km) {
    g_s.job_km = km;
    g_s.jobs_delivered++;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    ot_host host = {sizeof host, OT_API_VERSION, log_line, ""};
    g_s.size = sizeof g_s;
    g_s.jobs_delivered = 5;  // from before this core was loaded: not ours to send
    stats::configure(true, argv[1]);
    stats::init(&host);
    run("alone", false, 700);
    deliver(50);  // not on a server
    run("alone2", false, 500);
    run("joined", true, 2500);
    deliver(321.6f);
    run("job", true, 1500);
    stats::configure(false, argv[1]);  // F2: Off
    run("off", true, 700);
    deliver(77);
    run("off2", true, 1500);
    stats::configure(true, argv[1]);
    run("on", true, 1500);
    stats::shutdown();  // a core reload: the same player after it
    stats::init(&host);
    deliver(12);
    run("reloaded", true, 1500);
    run("left", false, 1000);
    ULONGLONG start = GetTickCount64();
    stats::shutdown();
    log_line("step end %llu", GetTickCount64() - start);
    return 0;
}

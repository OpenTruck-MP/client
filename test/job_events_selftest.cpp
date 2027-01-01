// job_events.cpp with a fake net layer: what the server hears when a job is taken, delivered, cancelled or still there after a join.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#include "src/core/world/job_events.h"
#include "src/core/net/net.h"
#include "shared/otp.h"

static net::job_event_handler g_handler;
static std::vector<otp::job_report_body> g_sent;
static std::string g_gps;
static bool g_takes = true;
void net::set_job_event_handler(job_event_handler handler) { g_handler = handler; }
bool net::send_job_report(const void *body, int) {
    if (!g_takes) return false;
    otp::job_report_body report;
    memcpy(&report, body, sizeof report);
    g_sent.push_back(report);
    return true;
}
void cmd_gps(const ot_state *, const char *args) { g_gps += std::string(args) + "|"; }

static int g_failed;
static ot_state g_state;
static unsigned g_id;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    g_failed += !ok;
}
static void quiet(const char *, ...) {}
// Runs for a while, acking everything; returns the kinds the server heard
static std::string run(double seconds, bool ack = true) {
    g_sent.clear();
    for (double end = g_state.time_s + seconds; g_state.time_s < end; g_state.time_s += 0.05) {
        size_t before = g_sent.size();
        job_events::tick(&g_state, g_id);
        if (ack && g_sent.size() > before) g_handler(otp::JOB_REPORT_ACK, (const uint8_t *)&g_sent.back().seq, 4);
    }
    std::string kinds;
    for (auto &report : g_sent) kinds += (char)('0' + report.kind);
    return kinds;
}
static void job(const char *cargo) {
    g_state.job = {};
    if (cargo) {
        g_state.job = {1, "", "sf_port", "san_francisc", "port_la", "los_angeles", 600, 7000, 0};
        snprintf(g_state.job.cargo, sizeof g_state.job.cargo, "%s", cargo);
        g_state.last_job = g_state.job;
    }
    g_state.job_changes++;
}

int main() {
    ot_host host = {};
    host.log = quiet;
    g_state.size = sizeof g_state;
    g_state.time_s = 1;
    job_events::init(&host);
    job("apples");
    check(run(1).empty(), "nothing without a server");
    g_id = 3;
    check(run(3) == "1" && g_sent[0].cargo == otp::token("apples") && g_sent[0].money == 7000, "joining says what we're on, once");
    g_state.job.loaded = 1, g_state.job_changes++;
    check(run(2) == "1" && g_sent[0].loaded, "and again when it's loaded");
    job(nullptr);
    g_state.jobs_delivered++, g_state.job_km = 640, g_state.job_money = 6900, g_state.job_damage = 0.02f;
    check(run(2) == "20" && g_sent[0].km == 640 && g_sent[0].money == 6900 && g_sent[0].cargo == otp::token("apples") && !g_sent[1].cargo, "a delivery, then no job");
    job("milk");
    run(1);
    job(nullptr);
    check(run(1) == "0", "the game clears the job first");
    g_state.jobs_cancelled++, g_state.job_money = 500;
    check(run(1) == "3" && g_sent[0].cargo == otp::token("milk") && g_sent[0].money == 500, "and says later that it was cancelled: still about that one");
    job("cans");
    std::string repeats = run(3.5, false);
    check(repeats == "1111" && g_sent[0].seq == g_sent[3].seq, "the same one every second without an answer");
    uint32_t last = g_sent[0].seq;
    check(run(1) == "1" && g_sent[0].seq == last, "until it's there");
    job("house"), g_state.job.src_company[0] = 0;
    check(run(1) == "0", "a job without a company counts as none");
    g_id = 0;
    run(1);
    g_id = 3;
    check(run(1) == "0" && otp::seq_diff(g_sent[0].seq, last) > 0, "the same id after leaving is a new join");
    otp::gps_set_body gps = {9, 1, 1000.5, -20};
    for (int i = 0; i < 3; i++) g_handler(otp::GPS_SET, (const uint8_t *)&gps, sizeof gps);
    g_state.paused = 1;
    run(0.2);
    check(g_gps.empty(), "the GPS waits while the game is paused");
    g_state.paused = 0;
    run(0.2);
    check(g_gps == "clear|to 1000.5 -20.0|", "then it's set, once");
    gps = {10, 0, 0, 0};
    g_handler(otp::GPS_SET, (const uint8_t *)&gps, sizeof gps);
    run(0.2);
    check(g_gps == "clear|to 1000.5 -20.0|clear|", "and cleared");
    g_takes = false;
    job("milk");
    check(run(2).empty(), "nothing to a server that doesn't take them");
    g_state.size = offsetof(ot_state, job_changes), g_takes = true;
    job("apples");
    check(run(2).empty(), "nor with an older opentruck.dll");
    printf("%d failures\n", g_failed);
    return g_failed != 0;
}

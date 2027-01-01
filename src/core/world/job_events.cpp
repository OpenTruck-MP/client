// job_events.h. One report at a time, sent again every second until the server has it, so they arrive in order.
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <deque>

#include "job_events.h"
#include "../net/net.h"
#include "shared/otp.h"

void cmd_gps(const ot_state *s, const char *args);  // gps.cpp

namespace job_events {
namespace {
const ot_host *g_host;
std::deque<otp::job_report_body> g_reports;
double g_sent_at;
uint32_t g_next_seq;  // from the clock: still rising after a core reload
uint32_t g_gps_seq;
bool g_have_gps, g_gps_waiting;
otp::gps_set_body g_gps;

void on_message(uint8_t type, const uint8_t *body, int body_len) {
    if (type == otp::JOB_REPORT_ACK && body_len >= 4) {
        uint32_t seq;
        memcpy(&seq, body, 4);
        if (!g_reports.empty() && g_reports.front().seq == seq) {
            g_reports.pop_front();
            g_sent_at = 0;
        }
    } else if (type == otp::GPS_SET && body_len >= (int)sizeof g_gps) {
        otp::gps_set_body gps;
        memcpy(&gps, body, sizeof gps);
        if (g_have_gps && gps.seq == g_gps_seq) return;
        if (!(gps.x > -1e6 && gps.x < 1e6) || !(gps.z > -1e6 && gps.z < 1e6)) return;
        g_have_gps = g_gps_waiting = true;
        g_gps_seq = gps.seq;
        g_gps = gps;
    }
}
void add(uint8_t kind, const ot_job &job, float km, int64_t money, float damage) {
    otp::job_report_body report = {};
    report.seq = ++g_next_seq;
    report.kind = kind;
    if (kind != otp::JR_NONE) {
        report.src_company = otp::token(job.src_company);
        report.src_city = otp::token(job.src_city);
        report.dst_company = otp::token(job.dst_company);
        report.dst_city = otp::token(job.dst_city);
        report.cargo = otp::token(job.cargo);
        if (!report.src_company || !report.src_city || !report.dst_company || !report.dst_city || !report.cargo) {
            // special transports and the like have no company. The server may not think they're still on the one before
            if (kind != otp::JR_ACTIVE) return;
            report = {};
            report.seq = g_next_seq;
        }
        report.km = km > 0 && km < 100000 ? km : 0;
        report.money = money;
        report.damage = damage > 0 ? (damage < 1 ? damage : 1) : 0;
        report.loaded = kind == otp::JR_ACTIVE && job.loaded;
    }
    if (g_reports.size() < 16) g_reports.push_back(report);
}
void add_now(const ot_state *s) { add(s->job.on ? otp::JR_ACTIVE : otp::JR_NONE, s->job, s->job.km, s->job.income, 0); }
}  // namespace

void init(const ot_host *host) {
    g_host = host;
    g_reports.clear();
    g_next_seq = (uint32_t)time(nullptr) * 4;
    g_have_gps = g_gps_waiting = false;
    net::set_job_event_handler(on_message);
}
void shutdown() { net::set_job_event_handler(nullptr); }

void tick(const ot_state *s, unsigned my_id) {
    static unsigned joined_as;
    static uint32_t changes, delivered, cancelled;
    if (g_gps_waiting && !s->paused) {
        g_gps_waiting = false;
        if (my_id) {
            char line[80];
            cmd_gps(s, "clear");  // drops the stop from before; a job keeps its destination
            snprintf(line, sizeof line, "to %.1f %.1f", g_gps.x, g_gps.z);
            if (g_gps.on) cmd_gps(s, line);
            g_host->log("[core] the server %s", g_gps.on ? "set your GPS" : "cleared the GPS it set");
        }
    }
    if (!OT_STATE_HAS(s, job_damage)) return;  // an older opentruck.dll
    if (!my_id) {
        joined_as = 0;
        g_reports.clear();
    } else if (my_id != joined_as) {  // joined: what we're on
        joined_as = my_id;
        g_reports.clear();
        g_sent_at = 0;
        add_now(s);
    } else {
        // the finished one first: the game may clear the job before or after it says so, and the next one may be there already
        if (s->jobs_delivered != delivered) add(otp::JR_DELIVERED, s->last_job, s->job_km, s->job_money, s->job_damage);
        if (s->jobs_cancelled != cancelled) add(otp::JR_CANCELLED, s->last_job, 0, s->job_money, 0);
        if (s->job_changes != changes) add_now(s);
    }
    changes = s->job_changes;
    delivered = s->jobs_delivered;
    cancelled = s->jobs_cancelled;
    if (!g_reports.empty() && (g_sent_at == 0 || s->time_s - g_sent_at >= 1)) {
        g_sent_at = s->time_s;
        if (!net::send_job_report(&g_reports.front(), sizeof g_reports.front())) g_reports.clear();
    }
}
}  // namespace job_events

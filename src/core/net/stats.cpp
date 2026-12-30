// stats.h. POST <url>, JSON: {"id":"<32 hex>","game":"ats"} + "jobs":[{"id":"<16 hex>","km":123}] or "stop":true.
#include <windows.h>
#include <bcrypt.h>
#include <math.h>
#include <stdio.h>
#include <string>
#include <vector>

#include "stats.h"
#include "../../common/otupd.h"
#include "shared/games.h"

namespace stats {
namespace {

#ifndef OT_STATS_SELFTEST
const DWORD PING_MS = 60000, FIRST_WAIT_MS = 60000, MAX_WAIT_MS = 15 * 60000;
#else  // test/stats_selftest.cpp
const DWORD PING_MS = 1000, FIRST_WAIT_MS = 500, MAX_WAIT_MS = 2000;
#endif
const size_t MAX_JOBS = 20;

struct job {
    std::string id;  // the site counts each one once, however often we send it
    int km;
};

const ot_host *g_host;
SRWLOCK g_lock = SRWLOCK_INIT;  // the next four
bool g_on, g_joined;
std::string g_url;
std::vector<job> g_jobs;  // not taken by the site yet

HANDLE g_thread, g_wake;
volatile LONG g_stop;
otupd::cancel g_cancel;

std::string random_hex(int bytes) {
    uint8_t random[16];
    if (BCryptGenRandom(nullptr, random, (ULONG)bytes, BCRYPT_USE_SYSTEM_PREFERRED_RNG)) return "";
    std::string text;
    char digits[3];
    for (int i = 0; i < bytes; i++) {
        snprintf(digits, sizeof digits, "%02x", random[i]);
        text += digits;
    }
    return text;
}

// New each time the game starts and never saved, so two evenings can't be put together. Kept in the game's own environment:
// a core reload would otherwise count as another player.
std::string session_id() {
    char saved[40] = "";
    if (GetEnvironmentVariableA("OPENTRUCK_STATS_ID", saved, sizeof saved) == 32) return saved;
    std::string id = random_hex(16);
    if (!id.empty()) SetEnvironmentVariableA("OPENTRUCK_STATS_ID", id.c_str());
    return id;
}

DWORD WINAPI worker(void *) {
    std::string id = session_id();
    if (id.empty()) return 0;
    const std::string start = "{\"id\":\"" + id + "\",\"game\":\"" + games::running().key + "\"";
    static const otupd::http_options options = {L"opentruck/1", 5000, 5000, 5000, 8000};
    std::string counted_at;  // where the site has us in its count, "" = nowhere
    DWORD wait = INFINITE, failed_wait = 0;
    bool logged = false;
    for (;;) {
        if (!g_stop) WaitForSingleObject(g_wake, wait);
        if (g_stop) return 0;
        AcquireSRWLockShared(&g_lock);
        bool count = g_on && g_joined && !g_url.empty();
        std::string url = g_url;
        std::vector<job> jobs = count ? g_jobs : std::vector<job>();
        ReleaseSRWLockShared(&g_lock);
        std::string reply;
        char err[200] = "";
        int status = 0;
        if (!count) {
            if (!counted_at.empty())  // left the server or switched off: out of the count now, not in a few minutes
                otupd::http_send("POST", counted_at, "Content-Type: application/json\r\n", start + ",\"stop\":true}", 1024, &status, &reply, err,
                                 sizeof err, &g_cancel, nullptr, &options);
            counted_at.clear();
            wait = INFINITE;
            continue;
        }
        std::string body = start;
        for (size_t i = 0; i < jobs.size(); i++)
            body += (i ? ",{\"id\":\"" : ",\"jobs\":[{\"id\":\"") + jobs[i].id + "\",\"km\":" + std::to_string(jobs[i].km) + "}";
        body += jobs.empty() ? "}" : "]}";
        bool ok = otupd::http_send("POST", url, "Content-Type: application/json\r\n", body, 1024, &status, &reply, err, sizeof err, &g_cancel,
                                   nullptr, &options);
        if (g_stop) return 0;
        bool taken = ok && status >= 200 && status < 300;
        if (taken || (ok && status == 400)) {  // 400: it will never take them
            AcquireSRWLockExclusive(&g_lock);
            for (const job &sent : jobs)
                for (size_t i = 0; i < g_jobs.size(); i++)
                    if (g_jobs[i].id == sent.id) {
                        g_jobs.erase(g_jobs.begin() + i);
                        break;
                    }
            ReleaseSRWLockExclusive(&g_lock);
        }
        if (taken) {
            counted_at = url;
            failed_wait = 0;
            wait = PING_MS;
            if (!logged) g_host->log("[stats] counted as one more player on opentruck.xyz (F2 -> Settings -> Live map and stats)");
            logged = true;
            if (!jobs.empty()) g_host->log("[stats] sent %zu finished job%s", jobs.size(), jobs.size() == 1 ? "" : "s");
        } else {
            if (!failed_wait) g_host->log("[stats] the site didn't take it: %s", status ? ("HTTP " + std::to_string(status)).c_str() : err);
            failed_wait = !failed_wait ? FIRST_WAIT_MS : failed_wait * 2 > MAX_WAIT_MS ? MAX_WAIT_MS : failed_wait * 2;
            wait = failed_wait;
        }
    }
}
void wake() {
    if (g_wake) SetEvent(g_wake);
}

}  // namespace

void init(const ot_host *host) {
    g_host = host;
    g_stop = 0;
    g_cancel.stop = 0;
    g_wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (g_wake) g_thread = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
}

void configure(bool on, const char *url) {
    AcquireSRWLockExclusive(&g_lock);
    bool changed = on != g_on || g_url != url;
    g_on = on;
    g_url = url;
    if (!on) g_jobs.clear();
    ReleaseSRWLockExclusive(&g_lock);
    if (changed) wake();
}

void tick(const ot_state *s, bool joined) {
    static bool was_joined;
    static bool known;           // false on the first frame of this core: what was delivered before isn't ours to send
    static uint32_t delivered;
    bool changed = joined != was_joined;
    if (changed) {
        AcquireSRWLockExclusive(&g_lock);
        g_joined = was_joined = joined;
        ReleaseSRWLockExclusive(&g_lock);
    }
    if (OT_STATE_HAS(s, job_km)) {
        if (known && s->jobs_delivered != delivered && joined) {
            std::string id = random_hex(8);
            int km = s->job_km > 0 && s->job_km < 100000 ? (int)lroundf(s->job_km) : 0;
            AcquireSRWLockExclusive(&g_lock);
            if (g_on && !id.empty() && g_jobs.size() < MAX_JOBS) {
                g_jobs.push_back({id, km});
                changed = true;
            }
            ReleaseSRWLockExclusive(&g_lock);
        }
        delivered = s->jobs_delivered;
        known = true;
    }
    if (changed) wake();
}

void shutdown() {
    g_stop = 1;
    wake();
    g_cancel.abort();
    if (g_thread) {
        WaitForSingleObject(g_thread, INFINITE);  // runs code in this dll: gone before the unload
        CloseHandle(g_thread);
    }
    if (g_wake) CloseHandle(g_wake);
    g_thread = g_wake = nullptr;
}

}  // namespace stats

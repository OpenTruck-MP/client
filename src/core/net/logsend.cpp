// Log uploads (logsend.h, docs/17). The bundle comes from logpack.cpp; HTTP from otupd::http_send.
//   POST <url>logs       F2 "Report problem" / "Send logs": 201 + report id (text/plain); 413/415/429/507 + a reason
//   PUT  <url>logs/live  at most every 5 min while upload_logs = 1 and the logs changed, with X-OT-Token (a random secret
//                        kept in log_token.txt); the server keeps only the latest upload per token.
//   POST <url>logs/live/ping  the other check-ins (no body). The server paces the check-ins with X-OT-Next: <seconds> on
//                        every reply. Replies may carry X-OT-Update (the web admin's "Update active users"), handled like
//                        the game server's CLIENT_UPDATE (update.h request_update).
// Headers (percent-encoded UTF-8): X-OT-Build, X-OT-Name, X-OT-Key, and for a report X-OT-Category, X-OT-Title, X-OT-Note.
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <string>
#include "logsend.h"
#include "logpack.h"
#include "update.h"
#include "../../common/otupd.h"
#include "ot_rev.h"  // OT_GIT_REV

namespace logsend {
namespace {

const ot_host *g_host;
SRWLOCK g_lock = SRWLOCK_INIT;  // everything below up to the threads
char g_url[512], g_name[64], g_key_id[17];
bool g_live;  // upload_logs
report_state g_report = {S_IDLE, 0, false, ""};
char g_live_status[200] = "off";

SRWLOCK g_send_lock = SRWLOCK_INIT;  // g_report_thread: send() runs on the render thread (F2) or the game thread (`logs send`)
HANDLE g_report_thread;              // one F2 upload at a time
otupd::cancel g_report_cancel;
HANDLE g_live_thread, g_live_wake;
volatile LONG g_live_stop;
otupd::cancel g_live_cancel;

// Check-in pace: the server sends X-OT-Next: <seconds> on every live reply (errors too), clamped to 30..3600 s. Without one
// (or when the server can't be reached) 300 s; repeated network errors back off further, up to an hour.
#ifndef OT_LOGS_SELFTEST
const DWORD LIVE_FIRST_MS = 20000, NEXT_MIN_S = 30;
const ULONGLONG LIVE_UPLOAD_MS = 5 * 60000;  // the log bundle itself goes up at most every 5 min; pings in between
#else  // test/logs_selftest.cpp: short waits so a run takes seconds (the web server's own X-OT-Next still sets the pace)
const DWORD LIVE_FIRST_MS = 1000, NEXT_MIN_S = 1;
const ULONGLONG LIVE_UPLOAD_MS = 10000;
#endif
const DWORD NEXT_MAX_S = 3600, NEXT_DEFAULT_S = 300;
const DWORD BACKOFF_S[4] = {300, 600, 1800, 3600};  // the server can't be reached: 5, 10, 30, 60 min

void set_live_status(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    AcquireSRWLockExclusive(&g_lock);
    vsnprintf(g_live_status, sizeof g_live_status, fmt, args);
    ReleaseSRWLockExclusive(&g_lock);
    va_end(args);
}

std::string percent_encode(const char *text) {  // percent-encoding of UTF-8 for a header value
    static const char hex[] = "0123456789ABCDEF";
    std::string result;
    for (const unsigned char *c = (const unsigned char *)text; *c; c++) {
        if ((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || strchr("-_.~", *c)) {
            result += (char)*c;
        } else {
            result += '%';
            result += hex[*c >> 4];
            result += hex[*c & 15];
        }
    }
    return result;
}

// Common headers; the caller holds no lock.
std::string base_headers(bool zip) {
    AcquireSRWLockShared(&g_lock);
    std::string headers = "X-OT-Build: " + percent_encode(OT_GIT_REV) + "\r\nX-OT-Name: " + percent_encode(g_name) + "\r\n";
    if (g_key_id[0]) headers += "X-OT-Key: " + std::string(g_key_id) + "\r\n";
    ReleaseSRWLockShared(&g_lock);
    headers += zip ? "Content-Type: application/zip\r\n" : "Content-Type: text/plain; charset=utf-8\r\n";
    return headers;
}

std::string url_of(const char *relative) {
    AcquireSRWLockShared(&g_lock);
    std::string url = g_url[0] ? std::string(g_url) + relative : std::string();
    ReleaseSRWLockShared(&g_lock);
    return url;
}

// The server's reply text, one line, trimmed.
std::string reply_line(const std::string &reply) {
    std::string line = reply.substr(0, reply.find_first_of("\r\n"));
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
    if (line.size() > 160) line.resize(160);
    for (char &c : line)
        if ((unsigned char)c < 0x20) c = ' ';
    return line;
}

// log_token.txt: 32 chars of base64url, made once. The server only stores sha256(token), so it can't be read back.
bool load_token(char out[64]) {
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%slog_token.txt", g_host->data_dir);
    std::string saved;
    if (otupd::read_file(path, &saved)) {
        saved = saved.substr(0, saved.find_first_of("\r\n "));
        bool ok = saved.size() >= 16 && saved.size() <= 63;
        for (char c : saved) ok &= (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (ok) {
            snprintf(out, 64, "%s", saved.c_str());
            return true;
        }
    }
    static const char base64url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    uint8_t random[24];
    if (BCryptGenRandom(nullptr, random, sizeof random, BCRYPT_USE_SYSTEM_PREFERRED_RNG)) return false;
    for (int i = 0; i < 8; i++) {  // 3 bytes -> 4 chars
        uint32_t group = random[3 * i] << 16 | random[3 * i + 1] << 8 | random[3 * i + 2];
        for (int k = 0; k < 4; k++) out[4 * i + k] = base64url[(group >> (18 - 6 * k)) & 63];
    }
    out[32] = 0;
    std::string body = std::string(out) + "\n# opentruck live log upload key (docs/17). Keep it private.\n";
    if (!otupd::write_file(path, body)) g_host->log("[logs] can't write %s (%lu); using a key for this session only", path, GetLastError());
    return true;
}

// ---- live upload ----

// X-OT-Update: <request number> <build id> on a live reply ("Update active users", docs/17). Each number is handled once,
// also across core reloads (update_request.txt), and only when we aren't on that build already.
void handle_update_header(const std::string &headers) {
    static long long handled = -1;  // -1 = not read from the file yet
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%supdate_request.txt", g_host->data_dir);
    if (handled < 0) {
        std::string saved;
        handled = otupd::read_file(path, &saved) ? _atoi64(saved.c_str()) : 0;
    }
    for (size_t at = 0; at < headers.size();) {
        size_t line_end = headers.find('\n', at);
        if (line_end == std::string::npos) line_end = headers.size();
        std::string line = headers.substr(at, line_end - at);
        at = line_end + 1;
        if (_strnicmp(line.c_str(), "X-OT-Update:", 12)) continue;
        long long number = 0;
        char build[96] = "";
        if (sscanf(line.c_str() + 12, " %lld %95s", &number, build) < 1 || number <= 0 || number == handled) return;
        handled = number;
        otupd::write_file(path, std::to_string(number) + "\n");
        if (build[0] && !strcmp(build, OT_GIT_REV)) return;  // already on it: the admin page sees our X-OT-Build
        upd::request_update("web admin", build);
        return;
    }
}

// X-OT-Next: <seconds> from a live reply, clamped; 0 when it's missing.
DWORD next_secs(const std::string &headers) {
    for (size_t at = 0; at < headers.size();) {
        size_t line_end = headers.find('\n', at);
        if (line_end == std::string::npos) line_end = headers.size();
        const char *line = headers.c_str() + at;
        at = line_end + 1;
        if (_strnicmp(line, "X-OT-Next:", 10)) continue;
        long secs = strtol(line + 10, nullptr, 10);
        if (secs <= 0) return 0;
        return secs < (long)NEXT_MIN_S ? NEXT_MIN_S : secs > (long)NEXT_MAX_S ? NEXT_MAX_S : (DWORD)secs;
    }
    return 0;
}

// A check-in each time the server's X-OT-Next says (docs/17). The log bundle goes up (PUT logs/live) when it changed and the
// last upload is 5 min old (or there's none yet); otherwise a ping (POST logs/live/ping, no body; 404 = the server has no
// upload from us: upload). The replies can carry X-OT-Update.
DWORD WINAPI live_worker(void *) {
    char token[64];
    if (!load_token(token)) {
        set_live_status("off (no random numbers for the upload key)");
        return 0;
    }
    uint8_t last_hash[32];
    bool have_last = false, logged_ok = false;
    ULONGLONG last_upload = 0;
    std::string last_err;
    int fails = 0;  // network errors in a row
    DWORD wait = upd::take_checkin() ? 3000 : LIVE_FIRST_MS;  // a pushed update just swapped the core in: check in now
    for (;;) {
        WaitForSingleObject(g_live_wake, wait);
        if (g_live_stop) break;
        wait = NEXT_DEFAULT_S * 1000;
        std::string base = url_of("logs/live");
        if (base.empty()) continue;
        logpack::bundle logs;
        logpack::collect(g_host->data_dir, &logs);
        if (g_live_stop) break;
        bool changed = !have_last || memcmp(last_hash, logs.hash, 32);
        bool upload = changed && (!last_upload || GetTickCount64() - last_upload >= LIVE_UPLOAD_MS);
        std::string headers = base_headers(true) + "X-OT-Token: " + token + "\r\n", reply, reply_headers, err_text;
        char err[200] = "";
        int status = 0;
        bool ok = false;
        if (!upload) {
            ok = otupd::http_send("POST", base + "/ping", headers, "", 4096, &status, &reply, err, sizeof err, &g_live_cancel,
                                  &reply_headers);
            if (ok && status == 404) upload = true;  // the server lost our slot (or never had it)
        }
        if (upload && !g_live_stop)
            ok = otupd::http_send("PUT", base, headers, logs.zip, 4096, &status, &reply, err, sizeof err, &g_live_cancel, &reply_headers);
        if (g_live_stop) break;
        SYSTEMTIME now;
        GetLocalTime(&now);
        if (ok) {  // the server answered: it sets the pace, whatever the status
            fails = 0;
            DWORD next = next_secs(reply_headers);
            wait = (next ? next : NEXT_DEFAULT_S) * 1000;
        } else {
            wait = BACKOFF_S[fails < 3 ? fails : 3] * 1000;
            fails++;
        }
        if (ok && status == 200) {
            if (upload) {
                memcpy(last_hash, logs.hash, 32);
                have_last = true;
                last_upload = GetTickCount64();
                set_live_status("on; last upload %02d:%02d (%u KB)", now.wHour, now.wMinute, (unsigned)(logs.zip.size() + 1023) / 1024);
            } else if (!logged_ok) {
                set_live_status("on; checked in %02d:%02d", now.wHour, now.wMinute);
            }
            if (!last_err.empty() || !logged_ok)
                g_host->log("[logs] live upload %s (slot %s, next check-in in %u s)", logged_ok ? "working again" : "works",
                            reply_line(reply).c_str(), wait / 1000);
            logged_ok = true;
            last_err.clear();
            handle_update_header(reply_headers);
            continue;
        }
        if (ok) {  // the server answered with an error
            err_text = "HTTP " + std::to_string(status);
            std::string why = reply_line(reply);
            if (!why.empty()) err_text += ": " + why;
            handle_update_header(reply_headers);
        } else {
            err_text = err;
        }
        set_live_status("on; upload failed at %02d:%02d: %s", now.wHour, now.wMinute, err_text.c_str());
        if (err_text != last_err) g_host->log("[logs] live upload failed: %s (retrying in %u s)", err_text.c_str(), wait / 1000);
        last_err = err_text;
    }
    return 0;
}

void live_start() {
    if (!g_host || g_live_thread) return;
    g_live_stop = 0;
    g_live_cancel.stop = 0;
    g_live_wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_live_thread = CreateThread(nullptr, 0, live_worker, nullptr, 0, nullptr);
    if (!g_live_thread) {
        CloseHandle(g_live_wake);
        g_live_wake = nullptr;
        set_live_status("off (no worker thread)");
        return;
    }
    set_live_status("on; first upload in %u s", LIVE_FIRST_MS / 1000);
}

void live_stop() {
    if (!g_live_thread) return;
    g_live_stop = 1;
    SetEvent(g_live_wake);
    g_live_cancel.abort();
    WaitForSingleObject(g_live_thread, INFINITE);  // runs code in this dll: gone before the unload
    CloseHandle(g_live_thread);
    CloseHandle(g_live_wake);
    g_live_thread = g_live_wake = nullptr;
}

void live_apply(bool log_change) {  // start or stop to match the settings
    AcquireSRWLockShared(&g_lock);
    bool want = g_live && g_url[0];
    bool have_url = g_url[0] != 0;
    ReleaseSRWLockShared(&g_lock);
    if (want == (g_live_thread != nullptr)) return;
    if (want) {
        live_start();
    } else {
        live_stop();
        set_live_status(have_url ? "off" : "off (no update_url in config.ini)");
    }
    if (log_change && g_host) g_host->log("[logs] live upload %s", want ? "on" : "off");
}

// ---- F2 upload ----

struct request {
    std::string category, title, note;
    bool with_logs;
};

void set_report(int state, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    AcquireSRWLockExclusive(&g_lock);
    g_report.state = state;
    vsnprintf(g_report.text, sizeof g_report.text, fmt, args);
    ReleaseSRWLockExclusive(&g_lock);
    va_end(args);
}

DWORD WINAPI report_worker(void *param) {
    request *req = (request *)param;
    std::string url = url_of("logs"), body;
    bool zip = req->with_logs;
    const char *what = req->category.empty() ? "logs" : "report";
    if (zip) {
        set_report(S_SENDING, "Collecting logs...");
        logpack::bundle logs;
        logpack::collect(g_host->data_dir, &logs);
        body.swap(logs.zip);
    } else {  // no logs: the report as text, with info.txt (build, game version, settings)
        body = logpack::info_text(g_host->data_dir);
        if (!req->category.empty())
            body += "\r\ncategory: " + req->category + "\r\ntitle: " + req->title + "\r\n\r\n" + req->note + "\r\n";
    }
    std::string headers = base_headers(zip);
    if (!req->category.empty())
        headers += "X-OT-Category: " + percent_encode(req->category.c_str()) + "\r\nX-OT-Title: " + percent_encode(req->title.c_str()) +
                   "\r\nX-OT-Note: " + percent_encode(req->note.c_str()) + "\r\n";
    set_report(S_SENDING, "Sending (%u KB)...", (unsigned)(body.size() + 1023) / 1024);
    std::string reply;
    char err[200] = "";
    int status = 0;
    bool ok = otupd::http_send("POST", url, headers, body, 4096, &status, &reply, err, sizeof err, &g_report_cancel);
    std::string line = reply_line(reply);
    if (ok && status == 201) {
        set_report(S_SENT, "Sent. Report id %s", line.c_str());
        g_host->log("[logs] %s sent: report id %s (%u KB)", what, line.c_str(), (unsigned)(body.size() + 1023) / 1024);
    } else if (ok) {
        set_report(S_FAILED, "Not sent: %s", line.empty() ? ("HTTP " + std::to_string(status)).c_str() : line.c_str());
        g_host->log("[logs] %s not sent: HTTP %d %s", what, status, line.c_str());
    } else {
        set_report(S_FAILED, "Not sent: %s", err);
        g_host->log("[logs] %s not sent: %s", what, err);
    }
    delete req;
    return 0;
}

}  // namespace

void configure(const char *url, bool live, const char *name, const char *key_id) {
    char new_url[sizeof g_url];
    size_t url_len = strlen(url);
    snprintf(new_url, sizeof new_url, "%s%s", url, url_len && url[url_len - 1] != '/' ? "/" : "");
    AcquireSRWLockExclusive(&g_lock);
    bool url_changed = strcmp(new_url, g_url) != 0;
    memcpy(g_url, new_url, sizeof new_url);
    snprintf(g_name, sizeof g_name, "%s", name);
    snprintf(g_key_id, sizeof g_key_id, "%s", key_id ? key_id : "");
    g_live = live;
    ReleaseSRWLockExclusive(&g_lock);
    if (url_changed && g_live_thread) live_stop();  // restarted below with the new URL
    live_apply(g_host != nullptr);
}

void init(const ot_host *host) {
    g_host = host;
    live_apply(true);
}

void shutdown() {
    live_stop();
    AcquireSRWLockExclusive(&g_send_lock);
    if (g_report_thread) {
        g_report_cancel.abort();
        WaitForSingleObject(g_report_thread, INFINITE);
        CloseHandle(g_report_thread);
        g_report_thread = nullptr;
    }
    g_host = nullptr;
    ReleaseSRWLockExclusive(&g_send_lock);
}

static bool send_locked(const char *category, const char *title, const char *note, bool with_logs) {
    if (!g_host) return false;
    if (g_report_thread) {
        if (WaitForSingleObject(g_report_thread, 0) != WAIT_OBJECT_0) return false;  // still sending
        CloseHandle(g_report_thread);
        g_report_thread = nullptr;
    }
    if (url_of("logs").empty()) {
        set_report(S_FAILED, "Uploads are off (no update_url in config.ini)");
        return false;
    }
    request *req = new request{category ? category : "", category ? title : "", category ? note : "", with_logs};
    AcquireSRWLockExclusive(&g_lock);
    g_report.seq++;
    g_report.report = category != nullptr;
    ReleaseSRWLockExclusive(&g_lock);
    set_report(S_SENDING, "Starting...");
    g_report_thread = CreateThread(nullptr, 0, report_worker, req, 0, nullptr);
    if (!g_report_thread) {
        delete req;
        set_report(S_FAILED, "Not sent: no worker thread");
        return false;
    }
    return true;
}

bool send(const char *category, const char *title, const char *note, bool with_logs) {
    AcquireSRWLockExclusive(&g_send_lock);
    bool ok = send_locked(category, title, note, with_logs);
    ReleaseSRWLockExclusive(&g_send_lock);
    return ok;
}

void report_status(report_state *out) {
    AcquireSRWLockShared(&g_lock);
    *out = g_report;
    ReleaseSRWLockShared(&g_lock);
}

bool live_on() {
    AcquireSRWLockShared(&g_lock);
    bool on = g_live && g_url[0];
    ReleaseSRWLockShared(&g_lock);
    return on;
}

void live_status(char *out, size_t out_size) {
    AcquireSRWLockShared(&g_lock);
    snprintf(out, out_size, "%s", g_live_status);
    ReleaseSRWLockShared(&g_lock);
}

void command(const char *args) {
    while (*args == ' ') args++;
    if (!*args) {
        char live[200];
        report_state report;
        live_status(live, sizeof live);
        report_status(&report);
        g_host->log("[logs] live upload: %s; last send: %s", live, report.state == S_IDLE ? "none" : report.text);
    } else if (!strcmp(args, "send")) {
        if (!send(nullptr, nullptr, nullptr, true))
            g_host->log("[logs] not sending: %s", url_of("logs").empty() ? "no update_url" : "one is still running");
    } else {
        g_host->log("[logs] usage: logs | logs send");
    }
}

}  // namespace logsend

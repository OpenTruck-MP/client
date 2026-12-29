// Log uploads to the web server (docs/17): F2 "Report problem" / "Send logs" (POST <update_url>logs) and the live log
// (PUT <update_url>logs/live about once a minute while config.ini upload_logs = 1). Everything runs on worker threads.
#pragma once
#include "../../common/ot_api.h"

namespace logsend {

void init(const ot_host *host);  // from ot_core_init, after config_load; starts the live upload when it's on
// From config_load (game thread). url: the update URL (empty = no uploads); live: upload_logs; name/key_id: sent along.
void configure(const char *url, bool live, const char *name, const char *key_id);
void shutdown();              // from ot_core_shutdown: stops and joins both workers

// One upload from F2. category nullptr = a plain "Send logs" (no category, title or note); otherwise bug|crash|sync|
// performance|other. Any thread. False when uploads are off (no URL) or one is still being sent.
bool send(const char *category, const char *title, const char *note, bool with_logs);
enum { S_IDLE, S_SENDING, S_SENT, S_FAILED };
struct report_state {
    int state;          // S_*
    unsigned seq;       // +1 per send() (the UI clears its form once for each S_SENT)
    bool report;        // the last send() was a problem report (category set)
    char text[240];     // "Sending (312 KB)...", "Sent. Report id 20261015-045216-x7svxw", the server's error
};
void report_status(report_state *out);

bool live_on();                        // upload_logs is on and a URL is set
void live_status(char *out, size_t out_size);  // one line for F2 / `logs`
void command(const char *args);        // `logs` (status) | `logs send` (a "Send logs" upload)

}  // namespace logsend

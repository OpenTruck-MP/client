// Self-updater (docs/16-updates.md): checks a signed manifest at config.ini `update_url`, downloads changed DLLs, swaps the
// core through the host's hot reload when you're not on a server (or at the next game start), and replaces the plugin for the
// next game start.
#pragma once
#include "../../common/ot_api.h"

namespace upd {
void init(const ot_host *host);           // from ot_core_init (after config_load); starts the worker when a URL is set
void configure(const char *url, bool autoinstall);  // from config_load; restarts the worker if the URL changed
void shutdown();                          // from ot_core_shutdown: stops and joins the worker
void tick(bool on_server);                // game thread, every frame: applies a downloaded core once you're off a server
                                          // (at once, on a server too, when the server or `update install` asked)
// A pushed update (docs/16 "Pushed updates"), any thread: check now, install what is published (with auto_update = 0 only
// say that it is there), swap the core right away, and log "[update] <from> asked for an update: <result>". from: "server" or "web admin";
// build: the build the request named ("" = any; informational).
void request_update(const char *from, const char *build);
void server_request(const char *build);  // CLIENT_UPDATE (net.h update_handler): request_update("server", build)
bool take_checkin();                      // true once after a pushed core swap (the new core checks in with the web server now)
void command(const char *args);           // `update` (status) | `update check` | `update install`
bool enabled();                           // a URL is set and a release key is built in
bool available();                         // the last check found a newer build that isn't installed yet
bool autoinstall();
void status(char *out, size_t out_size);  // one line for the UI (any thread)
}

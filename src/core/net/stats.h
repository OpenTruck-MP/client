// The player count and finished jobs on opentruck.xyz. While we're on a server, the site gets a small ping once a minute, and one
// more when a job is delivered: a random number for this game session, the game, and the job's distance. Never a name, a key, a
// position or the server. F2 -> Settings -> "Live map and stats": on and minimal send this, off sends nothing.
// It goes straight to the site, so the numbers don't depend on what a server's owner shares.
#pragma once
#include "../../common/ot_api.h"

namespace stats {

#define OT_DEFAULT_STATS_URL "https://opentruck.xyz/api/stats"

void init(const ot_host *host);              // from ot_core_init: starts the worker thread
void configure(bool on, const char *url);    // from config_load
void tick(const ot_state *s, bool joined);   // every frame, game thread
void shutdown();                             // from ot_core_shutdown: joins the worker

}  // namespace stats

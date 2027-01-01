// Tells the server which job the player is on and which ones they delivered or cancelled (JOB_REPORT, docs/11 "Job reports"), and
// sets the GPS when a plugin asks (GPS_SET). Game thread.
#pragma once
#include "../../common/ot_api.h"

namespace job_events {
void init(const ot_host *host);
void tick(const ot_state *s, unsigned my_id);  // every frame; my_id 0 = not on a server
void shutdown();
}  // namespace job_events

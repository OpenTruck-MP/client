// job cancel (docs/11 "Cancelling a job"). Game thread only.
#pragma once
#include "../../common/ot_api.h"

// Gives up the current job, with the game's normal penalty. The first time it only says what that costs; yes within a minute does it.
void job_cancel(const ot_host *host, bool yes);

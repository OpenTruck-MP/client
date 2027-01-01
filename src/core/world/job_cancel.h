// job cancel (docs/11 "Cancelling a job"). Game thread only.
#pragma once
#include "../../common/ot_api.h"

void job_cancel(const ot_host *host);  // the current job, with the game's normal penalty; the log says what happened

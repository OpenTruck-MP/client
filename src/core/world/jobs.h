// Jobs (docs/11): put a job into the game through the convoy take path (prepare 0x140831650 + take 0x140830570), the same
// calls the game's dev console `get_job` makes. Game thread only.
#pragma once
#include "../../common/ot_api.h"

void jobs_init(const ot_host *host);
void jobs_unhook();  // remove the freight-row hook (core shutdown/unhook, game thread)
bool jobs_from_server(void *offer);  // one of the server's jobs (or tagged by hand); null: no
// "job" args:
//   status                                              current job pointers
//   cancel                                              give up the current job, with the game's penalty (job_cancel.h)
//   where [n]                                           read only: nearest city + the n nearest companies to the truck
//   get <src_city|here> <dst_city> [tp]                 game picks companies + cargo between two cities (here = where)
//   take <src_co> <src_city> <dst_co> <dst_city> [cargo|-] [trailer_def|-] [tp]   a chosen job
//   offer <src_co> <src_city> <dst_co> <dst_city> <cargo> [urgency 0-2] [hours]  rewrite the source's first freight-market
//                                                       offer (dev `cheat job` worker); urgent + 72 h by default, tagged
//   mark <co> <city> | mark clear                       tag the company's first offer "[SERVER JOB]" in the freight list
//   hide on|off                                         show only server jobs in the game's lists, without a server's rule
// tp = teleport flag (take's third arg; default off: the trailer waits at the source and the GPS leads there).
void jobs_cmd(const char *line, const ot_state *s);  // line: the text after "job"

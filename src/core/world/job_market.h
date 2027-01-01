// Hides the game's own job offers, so only the server's are left (RULE_GAME_JOBS, docs/11 "Hiding the game's own offers").
// Only the lists on screen change, the offers stay in the player's economy. Game thread only.
#pragma once

void job_market_hide(bool hide);      // the server's rule
bool job_market_force(bool hide);     // `job hide on|off`, to try it without a server. false = the hook isn't there
void job_market_unhook();             // core shutdown/unhook

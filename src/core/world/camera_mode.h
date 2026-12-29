// The game's camera modes (docs/15 "Camera modes"): which camera is active, and asking the game to switch. Game thread.
#pragma once
#include "../../common/ot_api.h"

namespace cammode {
constexpr int NONE = 0xe;  // the manager's "no mode" / "nothing requested"

int current();              // active mode index, -1 = no camera manager (no profile loaded)
int requested();            // the switch the game will apply next (NONE = none), -1 = no manager
bool request(int mode);     // ask the game to switch; its camera update applies it (if that camera can activate now)
bool cancel();              // drop a requested switch the game hasn't applied
bool overridden();          // an override camera is drawn instead of the mode's (docs/15)
const char *name(int mode); // our name for a mode ("interior", "chase", ...), nullptr = an empty slot
int by_name(const char *name);  // -1 = unknown
bool driving(int mode);     // one of the 8 the camera keys pick (not debug / wander)
int count();                // mode slots (names are nullptr for the empty ones)

void init(const ot_host *host);
void cmd(const char *args);  // "cam list" / "cam set <n>": args after "cam"
}  // namespace cammode

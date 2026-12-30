// The player's recovery code (shared/recovery.h): makes one, and gets the accounts back with it. The code is only in memory while the
// menu shows it. What stays on this PC is recovery.txt, the signed statement that goes to every server. Game thread, except where noted.
#pragma once
#include <stdint.h>

#include "../../common/ot_api.h"

namespace recovery_key {

struct info {
    bool have;        // there is a code for the player key we use now
    char since[16];   // "2026-12-29"
    char code[48];    // to write down, "" = nothing to show
    char text[200];   // result of the last button, "" = none yet
    bool failed;
};

void init(const ot_host *host);
void reload();                 // the player key changed
void make();                   // a new code for the key we use now
// With a code from before. If it's the code of the key we use now, that key is lost or stolen: makes a new one. Else the key we
// use now gets the accounts. The menu calls type(), then `key recovery use`: the code must not be in a command, those are logged.
void type(const char *code);   // any thread
void use();
void hide();                   // it's written down
void command(const char *args);
void status(info *out);        // any thread

}  // namespace recovery_key

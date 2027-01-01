// Client plugins (docs/18 "Client plugins", Plugins-Plan.md phase 2): Luau code a server sends as source, run in a sandbox
// on the game thread, with only the API parts the player agreed to (permissions). Game thread only, except the HUD drawing.
#pragma once
#include "../../common/ot_api.h"

void cplugins_init(const ot_host *host);  // ot_core_init, after ui_init
void cplugins_frame(const ot_state *s);   // every ot_core_frame: net session changes, downloads, timers, events
void hud_notice(const char *text, double seconds, bool warn = true);  // our own message at the top of the screen, looks like a plugin's toast
void cplugins_shutdown();                 // ot_core_shutdown: onUnload, close every VM
void cplugins_cmd(const char *args);      // `plugins [list|accept|decline|reload|forget]`

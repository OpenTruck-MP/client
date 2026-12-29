// Other players as dots on the game's world map and minimap (ui/mapdots.cpp, docs/15 "Map dots").
#pragma once
#include "../../common/ot_api.h"

void mapdots_init(const ot_host *host);  // MAP_STYLE handler + draw callback
void mapdots_shutdown();
void mapdots_frame(const ot_state *s);   // game thread: installs the map hook, publishes the dots
void mapdots_unhook();                   // ot_core_unhook (after a fault) and shutdown
void mapdots_cmd(const char *args);      // "mapdots ..." command, args after "mapdots"

// Truck / trailer / cargo damage (docs/12): read and reset the wear fields of the player's `vehicle` and `trailer` units.
// The units are the live store: the game's own telemetry getters read them every frame. Game thread only.
#pragma once
#include "../../common/ot_api.h"

void damage_init(const ot_host *host);
// `damage`                                   print every wear value (fixable + unfixable) of truck, trailer chain, cargo
// `repair [truck|trailer|cargo|all] [fixable]`  set them to 0 (default all; `fixable` keeps the unfixable part, like a service)
void damage_cmd(const char *line);

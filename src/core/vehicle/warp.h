// Moving the player's own truck (and its coupled trailer) through the game's actor teleport 0x1405df3e0, the call the dev
// console's `teleport X;Y;Z;A;E` makes (docs/03 "Player teleport"). The target is put on the ground with the physics raycast
// (docs/07 "Raycast"). Game thread only.
#pragma once
#include "../../common/ot_api.h"

void warp_init(const ot_host *host);
// "move [m]": jump m metres (default 10) in the direction the truck faces, onto the ground there. Negative = backwards.
void warp_jump(const char *args, const ot_state *s);
// "tp <user>": next to (on the left of) a remote player, same heading. <user> = id from "users", or a name (exact, else a
// unique part of one, case-insensitive). "tp at <x> <y> <z> [heading deg]": a world point (heading 0 = -Z, + = left).
void warp_tp(const char *args, const ot_state *s);
// Both wait while the game is paused or F2 / chat is open and run once that ends (`tp cancel` drops a waiting one).
void warp_tick(const ot_state *s);  // every frame: runs a waiting jump
// "users": the server roster (id, name, role, distance) to pick a <user> for tp.
void warp_users(const ot_state *s);

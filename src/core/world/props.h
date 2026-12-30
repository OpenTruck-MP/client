// Standalone world props: game model_object units placed in the world and drawn from our render hook (docs/07 "Recipe").
#pragma once
#include <string>
#include "../../common/ot_api.h"

void props_init(const ot_host *host);  // after persist: picks up props that survived a hot reload
void props_shutdown();               // keeps props alive across the reload (shared memory), no game calls
void props_world_teardown();         // the world is being destroyed (teardown.cpp): removes every prop now
bool props_frame();                  // game thread: deferred releases; true = props to draw (install the draw hook)
void props_cmd(const char *args);    // "model ..." command, args after "model"
bool props_any();                    // something to draw (so the caller can install the draw hook)
void props_draw(void *ctx);          // from the draw detour; own SEH and fault flag
// Is `path` (rooted, e.g. /model/x.pmd or /def/vehicle/...sii) in the game's data filesystem (base archives, DLCs, mods)?
bool file_exists(const char *path);
// Ground raycast (docs/07 "Raycast"): straight down from `from` (world metres) for `len` m; first hit height + normal.
// False = no hit, no physics scene, or a fault. Vehicles aren't hit (in-game 2026-10-12).
bool props_ground(const double from[3], double len, double *hit_y, float normal[3]);

// Provided by core.cpp: the game vehicle (truck, or its trailer) shown for remote `player`, or null. In rv mode it returns
// null and sets *rv_model to the rv's chassis model instead.
void *remote_vehicle(uint16_t player, bool trailer, void **rv_model);
namespace game { struct placement_t; }
bool remote_rv_pose(uint16_t player, game::placement_t *out);  // rv mode: the pose a remote's rv is drawn at

// Local-only props for client plugins (the prop editor's preview, core/plugins/api_world.cpp): never sent, no collider.
// create: `what` = catalog name, token or /path.pmd; returns the local id (and *resolved = the /path.pmd), or 0 and *err.
unsigned props_local_create(const char *what, const char *look, const char *variant, const double pos[3], const float q[4],
                            const char **err, std::string *resolved);
bool props_local_move(unsigned id, const double pos[3], const float q[4]);  // false = gone (e.g. `model despawn all`)
void props_local_remove(unsigned id);
bool props_local_level(unsigned id, double pos[3], float q[4]);  // `model level` (4 corner rays + plane fit), no log lines
// A ray from `from` along `dir` (any length, normalized by the game) for `len` m, with the ground filter (vehicles aren't hit).
bool props_ray(const double from[3], const float dir[3], double len, double hit[3], float normal[3], double *dist);

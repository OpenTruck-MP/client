// traffic_ai.cpp internals shared with traffic_ai_cmd.cpp (test commands) and traffic_ai_trailer.cpp. Game addresses are
// 1.61.3.1 VAs (addrmap translates); comments say where the .18 value differs.
#pragma once
#include <stdint.h>

#include "../core_internal.h"
#include "traffic.h"

using namespace game;

constexpr uint64_t TRAFFIC_MGR_PTR = 0x1436b8dc0, FN_AIV_NEW = 0x14097c380, VT_AIV = 0x1422e0e90, FN_AIV_SPAWN = 0x14097ab30;
// ai_vehicle netobj (1.61.3.18 layout, 0x320 B): +0x16 owner id, +0x18 state (0/3 = no pose), +0x218 position + sector,
// +0x258 quaternion (what vt+0x10 get_placement returns), +0x318 the car.
constexpr size_t AIV_POS = 0x218, AIV_QUAT = 0x258, AIV_CAR = 0x318, V_AIV_REMOVE = 0x28;
// +0x228: the position field's state byte (ai_shared ctor 0x140b93a70 zeroes it); the visibility update 0x140981400 only runs
// when it is 2 (presumably "value received"), and without it the car was never drawn (in-game 2026-10-18)
constexpr size_t AIV_POS_STATE = 0x228;
constexpr uint8_t FIELD_RECEIVED = 2;
// vt+0x30 0x14097bc90 "update received": get_placement, a far (mode 3) car near the player -> pending, then the car's
// visibility component 0x140981400(car+0x248): flags +0x140 (bit 2 near, bit 1 state 6), state byte +0x10, netobj at +8
constexpr size_t V_AIV_UPDATED = 0x30, VIS_NETOBJ = 0x08, VIS_STATE = 0x10, VIS_FLAGS = 0x140;
constexpr car_off CAR_VIS{0x248};
// traffic_ai_vehicle_t: +0x28 placement, +0x250 its netobj, +0x389 mode (1 remote, 2 pending takeover, 3 far)
constexpr size_t MODEL_FLAGS = 0x1b8;
constexpr car_off CAR_PLACE{0x28}, CAR_NETOBJ{0x250}, CAR_MODE{0x389}, CAR_MODEL{0x210};
// car vt+0x80 set_placement (1.61.3.1 0x140924ec0, 1.61.3.18 0x1409255d0): writes +0x28, then (unless *(car+0x238)+0x1c bit 0)
// the model's render instance *(model+0x168) = {2, world transform from model+0x1a0 local offset}. Writing +0x28 alone left
// the car invisible: the model kept drawing (or never drew) at its spawn transform (in-game 2026-10-18).
constexpr size_t V_CAR_SET_PLACEMENT = 0x80, MODEL_INSTANCE = 0x168;
constexpr car_off CAR_238{0x238};
// Scene-graph transform node (prism, 0x60 B): +0x00 cached world placement, +0x20 local placement, +0x40 parent, +0x48 first
// child, +0x50 next sibling, +0x58 world cache valid; set_world(node, placement*) 0x1413cde30 (1.61.3.18 0x1413cf940) writes the
// local placement relative to the parent and invalidates the subtree. A model's node is model+0x260; its parent is a root node
// that the game keeps at the car's world pose. Ours stayed at the origin (set_placement doesn't touch it), so the car was drawn
// at sector 0,0 (in-game 2026-10-19). We place that root node ourselves every frame.
constexpr uint64_t FN_NODE_SET_WORLD = 0x1413cde30;
// set_active(obj, bool on, bool) 0x1409913d0 (1.61.3.18 0x140991ae0): when bit 0 of obj+0x18 changes, links obj+8 into (or out
// of) a global list. The car's activate 0x140923500 (manager spawn) calls it on the model with on = (car+0x388 == 7); the remote
// spawn doesn't, and our car's model nodes were never read (world caches stayed invalid, in-game 2026-10-19).
constexpr uint64_t FN_SET_ACTIVE = 0x1409913d0;
constexpr size_t ACTIVE_FLAGS = 0x18;
// Physics body *(car+0x238) (AI car class, vtable 1.61.3.18 0x142322898): +0x18 state (0 none, 1 AI drive, 3 remote = kinematic,
// teleported every physics step to the netobj pose through owner vt+0x18 -> 0x140981af0; 4..6 crashed/dynamic), +0x1c bit 0
// active, +0x20 the rigid actor (null until vt+0x48 creates it from the definition's physics data; ours was null: no
// collision, in-game 2026-10-19), actor +0x58 = the scene it is in. The car's activate 0x140923500 does vt+0x48(true), then
// set_active 0x140a2ace0 (1.61.3.18 0x140a2b4a0): bit 0, global body list, vt+0x38 = actor pose from car+0x28, state from
// owner vt+0x20 (3 for a car with a foreign netobj), add to the scene. Once active, set_placement leaves the model alone and the
// physics sync (body vt+0x20 -> owner vt+0x28 0x140924610) moves car and model. The body's destructor deactivates it.
constexpr uint64_t FN_BODY_SET_ACTIVE = 0x140a2ace0;
constexpr size_t V_BODY_CREATE = 0x48, BODY_STATE = 0x18, BODY_FLAGS = 0x1c, BODY_ACTOR = 0x20, ACTOR_SCENE = 0x58;
// Who keeps model + body active (in-game 2026-10-19: both went off 0.4 s after we activated them): the vis component's flags
// (car+0x388 = vis+0x140), bit 0 set by the car's activate (it writes 7 near / 3 far), bit 1 = vis state != 6, bit 2 = near the
// player. On a change, vis vt+0x08 (1.61.3.18 0x14092fc70, arg = old flags) sets model and body active = (flags & 7) == 7 for
// a remote car. Vis state 6 = stale: the netobj's time field (+0x100, µs on the rv net clock) is over ~1.5 s old (0x140b6aca0);
// we never stamped it. The state-3 body target samples the netobj fields (time +0xf0, position +0x200, rotation +0x240) at
// now - 150 ms (0x140981af0). So: stamp the time every frame, set bit 0 once and let the game's handler switch things on.
constexpr size_t V_VIS_CHANGED = 0x08;
constexpr uint8_t VIS_ACTIVATED = 1;
// The same handler sets model +0x18 bit 3 (drawn) only when the car is attached to a road item (car+0x80 sub-object +0x08,
// set by the activate's 0x140ad0760 for own cars; null for ours) and its vt+0x10/+0x50 agree; otherwise it clears it and the
// active car is invisible (in-game 2026-10-19 09:45: flags 01 instead of 09). We keep the bit set while the model is active.
constexpr uint8_t MODEL_DRAWN = 0x08;
// Same gate for collision: the handler sets body +0x1c bit 1 only with that road item, then body vt+0x40 (0x140b6c400) gives the
// actor its collision group via vt+0x80 (state 3: 4, or 0x16 with body+0xf8; bit 1 clear: group 0). Ours stayed 0: drawn and in
// the scene, but the truck drove through it (in-game 2026-10-19 09:48, body flags 89). We set the bit and apply it as the handler does.
constexpr uint8_t BODY_COLLIDES = 0x02;
// Lights: model vt+0x80(model, bits) ORs into the lamp word model+0x1c0 (and its render part, model+0x20 vt+0x80); blinker bits
// 0x40/0x80 also set the blink switches model+0x1b8 0x100000/0x200000 (the model then blinks on its own phase); vt+0x88 clears.
// The owner's word has the blinker bits lit/unlit with its lamp phase, so they are latched on for BLINK_HOLD_MS (as rv_lamps).
constexpr size_t V_MODEL_LIGHTS_ON = 0x80, V_MODEL_LIGHTS_OFF = 0x88, MODEL_LIGHTS = 0x1c0;
constexpr uint64_t BLINK_HOLD_MS = 1000;
constexpr size_t V_BODY_APPLY_GROUP = 0x40;
constexpr size_t MODEL_NODE = 0x260, NODE_LOCAL = 0x20, NODE_PARENT = 0x40, NODE_VALID = 0x58;
// The model builds in steps (vt+0x78 0x1409769d0: flags 0x8000, 0x20000, 0x40000, 0x80000; done = all of 0xe0000). The manager
// update 0x140565b40 steps the cars on its loading list (mgr+0xc8) with vt+0x78(model, false, true) every frame; the remote
// spawn doesn't put ours there, so the model never built and the car was invisible (in-game 2026-10-18). We step it ourselves.
constexpr size_t V_MODEL_BUILD = 0x78;
constexpr uint32_t MODEL_BUILT = 0xe0000;
// traffic manager lists the spawn puts a remote car on: +0x168 remote (data +0x170, size +0x178), +0x190 pending takeover
constexpr traffic_off MGR_REMOTE{0x168}, MGR_PENDING{0x190};
constexpr uint16_t AI_OWNER = 0x7fd0, AI_REMOVER = 0xfffe;  // fake owner client id (below the rv range 0x7ff0..), remover

struct prism_str_view {  // what the spawn reads: data at +8, size (including the NUL) at +0x10
    uint64_t unused;
    const char *data;
    uint64_t size;
    uint64_t unused2;
};
constexpr int MAX_AI_TRAILERS = 3;
// ai_trailer netobj (factory 0x140b6ed40, vtable 0x1423208e0; 0x288 B, same ai_shared base: pose +0x218/+0x258, +0x228 field
// state): +0x280 its trailer, vt+0x28 remove = unlink (trailer +0x130 = 0, +0x280 = 0), vt+0x30 update received = the trailer's
// visibility flags (trailer +0x268), vt+0x10 get_placement answers the object at +0x38 (NETOBJ_TOWED) instead when set:
// keep that 0. Children: netobj +0x40 = the first trailer's netobj, whose +0x40 = the next one.
constexpr uint64_t FN_AIT_NEW = 0x140b6ed40, VT_AIT = 0x1423208e0;
constexpr size_t AIT_TRAILER = 0x280;  // (children: NETOBJ_CHILD +0x40; +0x38 NETOBJ_PARENT stays 0, see above)
struct ai_car {
    uint8_t *netobj;
    uint8_t *car;
    uint8_t *mgr;  // traffic manager and game_ctrl at the spawn: either changing = the world the car lived in is gone
    void *ctrl;
    placement_t place;
    int build_steps;
    bool body_tried;  // handed to the game's vis handler (after that we no longer force the model active)
    uint8_t last_active;  // model bit 0 | body bit 0 << 1, to log the game's changes
    uint8_t last_vis;     // vis flags last frame (diagnostics)
    bool quiet;           // pool cars: log only failures
    bool have_lights;
    uint32_t lights;      // the owner's lamp word, blinkers latched
    uint64_t lit_left, lit_right;  // GetTickCount64 when the blinker lamp was last lit
    int trailers;                  // ai_trailer netobjs linked under ours (traffic_ai_trailer.cpp)
    uint8_t *tnet[MAX_AI_TRAILERS];
    placement_t tplace[MAX_AI_TRAILERS];
    placement_t next, tnext[MAX_AI_TRAILERS];  // where they will be STEP_AHEAD_US later (traffic_ai_set_next, traffic_ai_step.cpp)
    bool have_next;
    bool tready[MAX_AI_TRAILERS];  // handed to the game's vis handler
    int tbuild[MAX_AI_TRAILERS];
    float body_off[3];  // the car's +0x28 -> physics actor offset, car frame (traffic_ai_set_body_offset); the netobj pose is the actor's
    // traffic_ai_lane.cpp (`traffic ailane`): where the owner says the car is on the road, for our own AI's lane occupancy
    bool lane_have;     // traffic_ai_set_lane gave a fresh lane this frame
    traffic_lane lane;
    float lane_dist, speed;
    uint8_t lane_kind;  // the last valid kind written (a "none" field reuses it with an unknown item: the apply then detaches)
    int8_t lane_guard;  // 0 not checked, 1 the car has what the game's lane callbacks need, -1 it doesn't (never attached)
    bool lane_fault;    // a lane call faulted: tick_car despawns the car (the game's destroy detaches it), it is never adopted
};
// Key stamps as the rv feed does (rv.cpp rv_tick_guarded): prev 0 = "no prev key", current = net time - the sampler's 150 ms
// delay, so the game's interpolation (0x140b6a110) returns our pose as is; we interpolate ourselves (traffic_recv.cpp).
constexpr int64_t AI_DELAY_US = 150000;
constexpr size_t BUF_SNAP_TS = 0x58;  // the interpolation buffer (vis +0x10) snap time (traffic_ai.cpp)

// traffic_ai_step.cpp: the poses for the game's physics steps between two frames
constexpr int64_t STEP_AHEAD_US = (int64_t)(STEP_AHEAD_MS * 1000);
placement_t net_pose(const ai_car &c, const placement_t &place);  // traffic_ai.cpp: the car's netobj pose for that placement
void ai_step_publish(const ai_car *const *cars, int n);
void ai_step_clear();                       // the netobjs are about to go

// traffic_ai_lane.cpp: our pool cars on the game's lanes (docs/09 "Lane attachment for received cars")
extern bool g_ailane;                       // `traffic ailane on|off`
void ai_lane_frame(ai_car &c);              // place_guarded, every frame once the car is up: attach / move / detach
void ai_lane_cmd(const ot_state *s, const char *args, ai_car *pool, int n);  // `traffic ailane [on|off|info]`
void traffic_ai_lane_cmd(const ot_state *s, const char *args);              // traffic_ai.cpp: the same over the pool
const char *ai_lane_release(ai_car &c);     // detach before an adoption (null = ok, else why it must not be adopted)

extern ai_car g_test;                 // `traffic aispawn` car
extern bool g_update, g_solid, g_unsnap, g_bodyoff;  // `traffic aiupdate|aisolid|aiunsnap on|off`
uint8_t *ai_mgr();                    // the traffic manager (null without a world)
bool ai_car_alive(const ai_car &c);   // still on the manager's remote/pending list and linked to our netobj
// trailer_chain "" = none; with c.trailers > 0 (ai_trailers_make first) the game builds that many trailers on our child netobjs
bool ai_spawn_guarded(ai_car &c, const char *chain, uint16_t variant, uint32_t seed, const char *trailer_chain = "",
                      uint64_t cargo = 0);
void ai_despawn_guarded(ai_car &c, bool car_ok);
// traffic_ai_trailer.cpp: the car's trailers through `ai_trailer` child netobjs (docs/09 "Trailers on received cars")
bool ai_trailers_make(ai_car &c, int n, const placement_t *places);  // before the spawn: n netobjs linked at our netobj +0x40
void ai_trailers_release(ai_car &c, bool car_ok);  // before the car's despawn: unlink (car_ok) or just forget the trailers
void ai_trailers_free(ai_car &c);                  // after it: free the netobjs
void ai_trailers_hitch(const ai_car &c);            // right after the spawn: landing legs up
void ai_trailers_place(ai_car &c);                 // every frame after the car's own placement
void ai_trailers_orphan(ai_car &c);                // the car's world went away: unlink our side only, free the netobjs later
// traffic_ai_vehicle_t +0x418 first trailer; trailer: +0x28 placement (vt+0x80 set_placement writes it, like the car's), +0xf8
// model, +0x120 body, +0x130 its netobj (remote cars), +0x268 vis-like flag byte (activate: &7 == 7 = near), +0x2f8 next trailer
constexpr size_t TR_PLACE = 0x28, TR_MODEL = 0xf8, TR_BODY = 0x120, TR_NETOBJ = 0x130, TR_FLAGS = 0x268,
                 TR_NEXT = 0x2f8;
constexpr car_off CAR_TRAILER{0x418}, CAR_TRAILER_CHAIN{0x530}, CAR_CARGO{0x568};  // (the cargo token the game picked, 0 = none)
constexpr int MAX_TRAILERS = 4;
// model +0x1a0 local offset of the drawn model from +0x28; actor (body +0x20): +0x10c position (sector-local, +0x28's sector
// give or take a cell), +0x11c quaternion w x y z (a copy at +0x12c)
constexpr size_t MODEL_OFFSET = 0x1a0, ACTOR_POS = 0x10c, ACTOR_QUAT = 0x11c;
// traffic_ai_trailer_info.cpp: `traffic aitrailer info` (held = the test copy's car or null, source = the own car it copies)
void trailer_info(const ot_state *s, uint8_t *held, uint8_t *source, bool full);
void trailer_diff(uint8_t *held, uint8_t *source);  // `traffic aitrailer diff`
void trailer_sendcheck();
void trailer_bobtails(const ot_state *s);            // `traffic aitrailer bobtails`                          // `traffic aitrailer sendcheck`

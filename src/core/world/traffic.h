// AI traffic (docs/09). Phase 0: `traffic` dumps the game's own AI cars (read-only). Phase 1: the traffic owner the server
// names sends its cars near other players (TRAFFIC_*, docs/04 "Traffic"); everyone else keeps a table of them and draws the
// nearest through the game's own convoy ai_vehicle path (traffic_ai.cpp). Alpha: game traffic is off by default by locking the game's `g_traffic` cvar at 0 (docs/09 "Turning traffic
// off"); config `traffic = local` (or `traffic local`) restores the old behaviour, and a server set to off overrides both.
// Not on a server (no internet, joining for over 20 s, disconnected) = single player: the game's traffic is left alone.
#pragma once
#include "../../common/ot_api.h"

enum { TRAFFIC_LOCAL = 0, TRAFFIC_OFF = 1 };

void traffic_init(const ot_host *host);     // registers the net handlers
void traffic_shutdown();                     // unregisters them (state is rebuilt from the owner's 5 s resends; the lock stays)
void traffic_frame(const ot_state *s);       // game thread, after net poll
void traffic_cmd(const ot_state *s, const char *args);  // "traffic" [dump | off | on | local | net on|off | remote | draw on|off]
void traffic_set_config(int mode);           // config.ini `traffic` (clears a command override)
void traffic_set_rule_density(int density);   // the server's RULE_TRAFFIC_DENSITY, 0..10; -1 = the player's own
void traffic_set_server(int mode);           // the server's setting while joined; -1 = none (left the server)

// ---- traffic_ai.cpp: remote cars through the game's own convoy ai_vehicle path (step 1: single-player test commands) ----
void traffic_ai_frame(const ot_state *s);
void traffic_ai_shutdown();                   // despawns the test car (game thread)
void traffic_ai_cmd(const ot_state *s, const char *args);  // aispawn <chain> [variant] [seed] | aidespawn | aiinfo
// The pool the receiver draws with: spawn -> slot (or -1), then set the pose every frame (the frame loop applies it).
namespace game { struct placement_t; }
constexpr int AI_MAX = 24;
// trailer_chain + trailers (> 0) + their poses: the game builds the car's trailers on our ai_trailer netobjs (traffic_ai_trailer.cpp)
int traffic_ai_spawn(const char *chain, uint16_t variant, uint32_t seed, const game::placement_t &place, const char *trailer_chain = "",
                     int trailers = 0, const game::placement_t *trailer_places = nullptr, uint64_t cargo = 0);  // cargo: token, 0 = none
// Where the car and its trailers will be STEP_AHEAD_MS after the pose just set (call after traffic_ai_set / _set_trailers)
constexpr double STEP_AHEAD_MS = 66.667;
void traffic_ai_set_next(int slot, const game::placement_t &place, int trailers, const game::placement_t *trailer_places);
// traffic_ai_step.cpp: the pose for each physics step
void ai_step_hook_tick();
void ai_step_unhook();
void ai_step_cmd(const char *args);           // `traffic aistep [on|off]`
double traffic_sim_now(double wall_s);        // the time of the game's last physics step on the wall clock (s)
void traffic_ai_set_body_offset(int slot, const float d[3]);
bool car_body_offset(uint8_t *car, float d[3]);  // an own car's +0x28 -> actor offset in its frame (false: no actor, or not driving normally)  // the car's +0x28 -> physics actor offset (car frame; default 0)
bool body_crashed(const uint8_t *body);  // physics body state 4..6
bool car_crashed(uint8_t *car);           // an own car that has crashed
// `trace`: our crashed cars ("own<net id>") and the received cars drawn near us ("net<id>" = played keys, "drawn<id>" = the car)
typedef void (*trace_car_row)(unsigned player, const char *what, const game::placement_t &place);
void traffic_send_trace(trace_car_row row);
void traffic_recv_trace(trace_car_row row);
void traffic_ai_set_trailers(int slot, int n, const game::placement_t *places);  // every frame, like traffic_ai_set
int traffic_ai_trailer_netobjs(int slot, uint8_t **out, int max);  // handover: the trailer netobjs to unlink after the adoption
bool traffic_ai_alive(int slot);              // false once the game destroyed it (world unload); the slot is free again
void traffic_ai_set(int slot, const game::placement_t &place, uint32_t lights);  // lights: the owner's lamp word
void traffic_ai_despawn(int slot);
// `traffic ailane` (traffic_ai_lane.cpp): the owner's lane for the pool car this frame (null = none), dist along it at render
// time, speed m/s; the car then occupies that lane for our own AI. Call every frame after traffic_ai_set.
struct traffic_lane;
void traffic_ai_set_lane(int slot, const traffic_lane *lane, float dist, float speed);
bool traffic_ai_lane_attached(int slot);      // the pool car is on a lane now (`traffic tags`)
const char *traffic_ai_lane_release(int slot);  // handover: detach before the activate (null = ok, else why not)
// Handover: a fully set-up pool car (model built, body handed to the game), and forgetting a slot without despawning it
bool traffic_ai_peek(int slot, uint8_t **car, uint8_t **netobj, uint8_t **mgr);
void traffic_ai_forget(int slot);
int traffic_ai_count();                       // live pool cars
void traffic_ai_log_stats();                  // pool, orphaned netobjs, the manager's list sizes
bool traffic_recv_near(double x, double z, double range);
int traffic_recv_positions(uint16_t *owners, double (*pos)[3], int max);  // every received car's owner + world position
// traffic_cleanup.cpp: stuck / crashed / overlapping own cars removed out of view (docs/09 "Jam backstop")
void traffic_cleanup_frame(const ot_state *s, bool active);  // active: joined with our own traffic running
void traffic_cleanup_cmd(const char *args);   // `traffic cleanup [on|off]`
// handover: our own list is full, drop the own car farthest from every player (over 200 m, and farther than the incoming one)
bool traffic_make_room(const double incoming[3], double now);
enum cleanup_rule { CR_MOVING, CR_QUEUED, CR_STUCK, CR_CRASHED, CR_OVERLAP };  // QUEUED = still behind another car (no clock)
enum cleanup_stage { CS_WAIT, CS_STRICT, CS_RELAXED, CS_FORCE };  // due: out of view / not ahead of a player / anyway
struct cleanup_status {
    int rule;                // cleanup_rule
    float left;              // s until the rule's clock runs out (<= 0: due, waits until nobody sees it)
    float still, speed;      // s standing still, m/s
    bool crashed, seen, enabled;
    int stage;               // cleanup_stage
    float force_in;          // due: s until it goes even in view
    uint16_t overlap_owner;  // CR_OVERLAP: whose car ours sits in
};
bool traffic_cleanup_status(void *vehicle, uint32_t id, cleanup_status *out);  // an own car's last verdict (2 Hz); false = not tracked
// traffic_tags.cpp: debug labels over AI cars (`traffic tags on|off|dist <m>`, default off)
void traffic_tags_init();
void traffic_tags_shutdown();
void traffic_tags_frame(const ot_state *s);
void traffic_tags_cmd(const char *args);
struct recv_debug {
    uint16_t owner;
    uint32_t car;
    double pos[3];
    float speed, age;  // m/s as sent, s since the last packet
    int ai;            // pool slot drawing it, -1 = not drawn
    bool on_lane;      // that pool car is on a lane for our AI (`traffic ailane`)
    char chain[48];
};
int traffic_recv_debug(recv_debug *out, int max);  // every received car with a position this frame  // a received car within range (world metres, this frame's samples)
// ---- traffic_ai_trailer.cpp: trailers of AI cars ----
void traffic_trailer_cmd(const ot_state *s, const char *args);  // `traffic trailers` | `traffic aitrailers [on|off]`
void traffic_trailer_frame();                 // the `traffic aitrailer test` copy, held still
bool traffic_ai_trailers_enabled();          // received cars get their trailers (default off)
int traffic_car_trailers(void *car, game::placement_t *out, int max);  // an own car's trailer poses (sender)

// ---- traffic_gate.cpp: non-owners don't spawn the game's traffic near the owner (spawn gate patch) ----
void traffic_gate_tick(const ot_state *s);    // game thread: patches once the build is known; this frame's players for the rule
void traffic_gate_unhook();                   // core shutdown/unhook (game thread)
void traffic_gate_cmd(const char *args);      // `traffic suppress [on|off|<m>]`

// ---- traffic_handover.cpp: a received car becomes one of our own AI cars (docs/09 "Handover") ----
struct traffic_lane {        // the game's wire lane field (netobj +0x1a8): road/prefab item uid, lane index, holder kind
    uint64_t item;
    uint16_t lane;
    uint8_t kind;
    uint8_t pad[5];
};
bool traffic_car_lane(void *car, traffic_lane *out, float *dist);  // an own car's current lane + distance along it
bool traffic_own_despawn(void *car);          // destroys one of our own AI cars (handover: another player took it)
bool traffic_handover_enabled();              // `traffic handover on|off` (TC_HANDOVER in our caps)
void traffic_handover_init();                 // registers the TRAFFIC_LANE / TRAFFIC_HANDOVER handler
void traffic_handover_shutdown();
void traffic_handover_frame(const ot_state *s);
void traffic_handover_cmd(const ot_state *s, const char *args);  // `traffic lane` | `traffic adopt test|info` | `traffic handover [on|off]`

// ---- traffic_send.cpp: our own cars to the server (the single owner, or everyone under --traffic shared) ----
void traffic_send_frame(const ot_state *s, bool joined, bool own_traffic);  // own_traffic: our game traffic runs
int traffic_send_count();
bool traffic_send_can_adopt();                // we are sending and have room for one more car
uint32_t traffic_send_adopted(void *car, double now);  // handover: register an adopted car now, send its create; its id (0 = failed)
bool traffic_send_release(uint32_t net_id);   // handover: another player took our car: destroy it, forget it, TRAFFIC_REMOVE it
void traffic_send_give_up(uint32_t net_id);   // --handover-pause: nobody can take this car of ours; not sent until we unpause
void traffic_send_status();                   // one line for `traffic remote`
bool traffic_send_cmd(const char *args);      // `traffic net on|off|auto`; false = not one of those
// an own car's spawn spec (chain, variant, seed, cargo token), as sent in TRAFFIC_CREATE
bool traffic_car_spec(void *car, char *chain, size_t chain_size, uint16_t *variant, uint32_t *seed, uint64_t *cargo = nullptr);

// ---- teardown.cpp: despawn our AI cars and rvs before the game tears the world down ----
void teardown_hook_tick();
void teardown_unhook();

// ---- traffic_recv.cpp: the owner's cars as a receiver ----
void traffic_recv_init();                     // registers the net handlers
void traffic_recv_shutdown();                 // unregisters them; despawns the cars (the next core rebuilds them)
void traffic_recv_frame(const ot_state *s);   // timeouts, which cars get a pool car
void traffic_recv_list(const ot_state *s);    // `traffic remote`
void traffic_recv_draw(bool on);              // `traffic draw on|off`
// Handover (traffic_handover.cpp): lanes the owners send, the car an offer names, renaming after another player took a car
void traffic_recv_lanes(uint16_t owner, uint32_t time_ms, const uint32_t *cars, const traffic_lane *lanes, const float *dists, int count);
// The drawn copy of `owner`'s car with a fresh lane: its pool slot, lane, distance along it now and speed; false + why if not
bool traffic_recv_take(uint16_t owner, uint32_t car, int *slot, traffic_lane *lane, float *dist, float *speed, const char **why);
void traffic_recv_trailers(uint16_t owner, uint32_t time_ms, uint32_t car, int n, const game::placement_t *places);  // TRAFFIC_TRAILERS
void traffic_recv_release(uint16_t owner, uint32_t car);  // forget the entry, not its pool car (adopted or forgotten already)
void traffic_recv_rename(uint16_t from, uint32_t car, uint16_t to, uint32_t new_car);  // keeps the pool car drawing it

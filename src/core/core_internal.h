// What the modules cut out of core.cpp share (Split-Plan.md): the host, the types, globals and functions used by more than one
// of them, and a few tiny helpers kept `static` here so every module inlines them as core.cpp did. Game thread unless noted.
#pragma once
#include <stdio.h>

#include "game.h"
#include "quat.h"
#include "hook.h"
#include "../common/ot_api.h"
#include "shared/otp.h"
#include "shared/games.h"
#include "net/net.h"

// ---- core.cpp ----
extern const ot_host *g_host;
extern DWORD g_init_thread;  // the thread that ran ot_core_init (`threads`)
bool build_ok();  // the game is the build our VAs are for (else: telemetry + network only, no game memory)
void log_place(const char *what, const game::placement_t &p);
bool read_local(game::placement_t *out);  // (a) local truck placement from game memory (logged when missing)
void cmd_info();  // read-only diagnostics on the spawned vehicle (also after a spawn, from tick_live)
void log_build();
void log_pos(const ot_state *s);
void cmd_local(const ot_state *s);
void cmd_clock(const char *args, double now);  // `clock` (the time of day stays in core.cpp, see clock_tick)
void cmd_memrec(const ot_state *s, const char *args);

// ---- commands.cpp ----
void run_command(const ot_state *s, char *line);  // one command line (cmd.txt or the UI). Game thread.
// devcmd.cpp: test tooling (docs/21)
extern const char *g_cmd_reply_id;  // id of the "@<id> <command>" line being run, else null
void devcmd_frame(const ot_state *s);
double devcmd_fps();
void cmd_status(const ot_state *s);
void cmd_shot(const ot_state *s, const char *args);
void cmd_host(const char *line);  // input ... / quit: to the plugin host
void tick_watch();  // `watch on`: log light/horn state changes (every frame)

// ---- persist.cpp: state that survives a core hot reload ----
void persist_open();
void persist_save();
void persist_save_net();
void persist_restore_net(double now);  // after persist_restore (the vehicle is back by then)
void persist_restore();

// ---- vehicle/vehicle.cpp: the spawned vehicle (one), its movement and the draw/shadow hooks ----
enum spawn_state { SP_NONE, SP_LOADING, SP_LIVE };
extern spawn_state g_spawn_state;
extern void *g_vehicle, *g_vehicle_def;
extern game::placement_t g_vehicle_place;
extern bool g_spawn_clone;        // spawnmode clone|share (for the next spawn)
extern bool g_vehicle_def_owned;  // g_vehicle_def is our own clone (safe to release on despawn); false = shared with the local truck
enum move_mode { MV_HOLD, MV_CIRCLE, MV_FOLLOW, MV_NET };  // MV_NET: placement from a remote player (docs/04)
extern move_mode g_move;
extern double g_circle_x, g_circle_y, g_circle_z, g_circle_radius, g_circle_speed, g_circle_angle;
extern double g_follow_distance;
struct trail_point {
    double x, y, z;
    float qw, qx, qy, qz;
};
extern trail_point g_trail[4096];
extern int g_trail_head, g_trail_count;  // ring buffer, newest at head-1
extern float g_steer_sign;
extern volatile bool g_draw_on, g_draw_fault;
extern inline_hook g_draw_hook;
void hook_on();
extern bool g_have_prev_place;
extern int g_wheel_debug_frames;  // `wheeldbg`: frames left to log wheel values around the update
extern uint32_t g_forced_lamps;
extern bool g_force_lamps;        // `flags <hex>`: write veh+0x2a0 every frame
extern unsigned g_draw_calls;
extern inline_hook g_shadow_hook;
extern volatile bool g_shadow_fault, g_shadow_off;
extern unsigned g_shadow_calls;
void hook_off();
void tick_spawn(const ot_state *s);
void cmd_move(const char *args);
void cmd_defdump(const char *file);
void cmd_spawnlist(const char *args);
void cmd_cargodump();
extern bool g_update_tick;  // call vfunc +0xa8 (update) every frame
extern bool g_collision;    // our spawned vehicles collide (off = ghost)
bool set_collision(void *vehicle, bool on);  // SEH-guarded
void freeze_body(void *body);                // per-body step after load
void accessory_entry(void *acc, char *out, size_t out_size);  // one accessory as an ACCESSORIES entry (docs/04)
void *build_def(const char *list, int count, bool trailer = false);  // from a remote's entry list (addref'd), or null
void cmd_spawn(float side, const char *list = nullptr, int count = 0);
void cmd_despawn();
// SEH filter for game calls on our units: records the fault (code, game IP, data address) and handles it
extern uintptr_t g_fault_ip, g_fault_addr;
extern uint32_t g_fault_code;
int fault_filter(EXCEPTION_POINTERS *info);
// network-driven vehicle (the network glue is in vehicle/remotes.cpp)
extern uint16_t g_net_player;  // remote player shown by our (single) spawned vehicle; 0 = none
extern bool g_net_hidden;      // parked + not drawn (remote left and the definition is shared, so no despawn)
extern bool g_net_have_steer, g_net_have_trailer_pose;
extern bool g_net_have_lights;  // remote's lamp word (STATE extras) is applied to veh+0x2a0
extern game::placement_t g_net_trailer_place;  // remote trailer pose for this frame

// ---- vehicle/trailer.cpp: the trailer behind the spawned truck ----
enum trailer_mode { TRAILER_ARTICULATED = 0, TRAILER_RIGID = 1 };
extern spawn_state g_trailer_state;
extern void *g_trailer, *g_trailer_def;
extern bool g_trailer_have_prev;
extern int g_trailer_mode;
extern vec3 g_fifth_wheel, g_kingpin;
extern double g_drag_length, g_rig_articulation, g_drag_x, g_drag_z;
extern bool g_have_drag_point;
extern double g_prev_hitch_x, g_prev_hitch_z;
extern vec3 g_rigid_offset;
extern float g_rigid_q[4];
extern int g_slave_count;  // chained parts (TRL_NEXT) placed after the master
void cmd_trailer();        // `trailer`: clone of the player's coupled trailer behind the spawned truck
void trailer_start();      // create the actor for g_trailer_def and start loading
void trailer_remove(const char *why);
void trailer_info();
void tick_trailer(const ot_state *s);  // after the truck, so the hitch follows this frame's truck placement
void apply_collision(const char *why);  // g_collision onto our live truck and trailer
extern volatile bool g_trailer_draw_fault, g_trailer_shadow_fault;
extern unsigned g_trailer_draw_calls, g_trailer_shadow_calls;

// ---- world/world.cpp: weather and road events (docs/08) ----
void cmd_weather(const char *args);
void cmd_roadevents(const ot_state *s, const char *args);
void weather_tick();  // the server's WEATHER (from clock_tick, once a second)

// ---- world/sky.cpp: the shared sky variants (docs/08 "Sky") ----
void sky_tick(bool sync);  // from weather_tick: apply the server's sky seed, undo the game's own rolls
void sky_dump();           // `weather sky`

// ---- world/gps.cpp: the GPS route (docs/10) ----
void cmd_gps(const ot_state *s, const char *args);
void tick_gps_watch();  // `gps watch on`: log planner changes (every frame)

// ---- world/rules.cpp: the server's rules (fatigue, fines, fuel, speed limiter, AI traffic) ----
void rules_init();
void rules_frame(const ot_state *s);
void rules_shutdown();  // gives the player's own settings back
void cmd_rules();

// ---- world/fatigue.cpp: the sleep / fatigue counter and the game's g_fatigue switch ----
void cmd_fatigue(const char *args);
void cmd_money(const char *args);           // world/money.cpp: the bank balance
void cmd_trace(const char *args, double now);  // vehicle/trace.cpp: per-frame poses to a CSV
void trace_frame(const ot_state *s);
void trace_close();
void fatigue_set_config_hold(int minutes);  // config.ini `fatigue_hold` (-1 = off)
void tick_fatigue();                        // every frame; acts once a second while a hold is on
void fatigue_clock_extra(double game_seconds);  // clock_follow moved the clock by this much: keep it out of the counters
struct fatigue_info {                       // all minutes (game time)
    uint32_t awake, limit, since_break, on_break;
    bool sleep_sim, break_sim;              // g_fatigue / g_mandatory_break (Gameplay menu)
    int hold;                               // -1 = off, else both counters pinned there
};
bool fatigue_read(fatigue_info *out);       // false: no profile loaded
bool fatigue_set(int awake, int since_break);  // -1 = leave that one; false: no profile loaded

// ---- vehicle/remotes.cpp: the network glue (local truck out, remotes in) ----
extern bool g_net_acc_adopt;    // after a core reload: take the first complete set as the current one (no respawn)
extern bool g_net_trailers;     // show remote trailers (built from their trailer list); `net trailers off` to stop
extern int g_send_hz_override;  // `net hz <n>` (testing): our STATE rate regardless of the server; 0 = the server's
int send_hz();                  // the STATE rate in use: override > the server's > otp::STATE_HZ
extern uint16_t g_net_trailer_tried;
extern FILE *g_record;  // `net record <file>`
extern unsigned g_record_rows;
void net_release(const char *why);  // the clone slot's remote is gone (or we disconnected)
void net_tick(const ot_state *s);
void cmd_remote(const char *args);

// ---- config.cpp: config.ini + auto-connect ----
struct client_config {
    char host[64];
    uint16_t port;
    char name[otp::MAX_NAME + 1];
    bool autoconnect;
};
extern client_config g_config;
// How network remotes are shown (docs/05 step 5): rv (default) or clone (fallback, marked for removal).
extern bool g_remote_rv;         // the effective mode (net_tick)
extern bool g_config_remote_rv;  // config.ini remote_mode
extern bool g_remote_override;   // the mode was set by command (kept across core reloads until `config reload`)
extern bool g_auto_paused;       // `net disconnect`, or a refusal we shouldn't retry
extern bool g_auto_session;      // the current session was started by auto-connect (so leaving the game ends it)
extern double g_auto_next_try;
void config_load();
void autoconnect_tick(double now);  // every frame: join when in the game, leave when not
// Clone mode stays as the fallback, but is marked for removal: say so wherever it gets turned on.
static void clone_mode_warn() { g_host->log("[core] WARNING: CLONE MODE IS MARKED FOR REMOVAL PLEASE USE RV SYSTEM"); }

// ---- game offsets and tiny helpers used by several modules (moved from core.cpp unchanged; the helpers stay `static` so
// each module inlines them as core.cpp did; names from game:: are qualified because this header has no using-directive) ----
// Fade (docs/03): 1 + (1 - ctrl.f9a8) * env.rain * (ctrl+0x70 -> f154 - 1). The two unnamed f32s: meaning unknown.
constexpr size_t CTRL_ENVIRONMENT = 0x998, ENV_RAIN = 0x45e8, CTRL_SHADOW_F9A8 = 0x9a8, CTRL_SHADOW_OBJ = 0x70, SHADOW_OBJ_F154 = 0x154;
constexpr uint64_t RV_CTRL_PTR = 0x1436b8e70, WORLD_CTRL_PTR = 0x1436b8e00, NET_CLOCK_PTR = 0x1436b8db0;
constexpr uint64_t FN_NETOBJ_NEW = 0x140b70220, FN_RV_PROMOTE = 0x14079bb80, VT_NETOBJ_TRUCK = 0x142320a90;
constexpr uint16_t RV_OWNER = 0x7ff0, RV_LOCAL = 0xfffe;  // fake owner client id; "local" id that differs from it
// The network object (mp_object) of an rv: keyframes the rv's feed interpolates, timestamps, status bits, the rv itself.
constexpr size_t NETOBJ_MANAGER = 0x08, NETOBJ_ID = 0x10 /* u32 */, NETOBJ_OWNER_ID = 0x16 /* u16 */, NETOBJ_STATE = 0x18,
                 NETOBJ_TOWED = 0x38, NETOBJ_PREV_TS = 0xf8, NETOBJ_TS = 0x100, NETOBJ_STATUS = 0x154, NETOBJ_SEQ = 0x191,
                 NETOBJ_PREV_PLACE = 0x1b8, NETOBJ_PLACE = 0x1d8, NETOBJ_PLACE_DIRTY = 0x1f8, NETOBJ_RV = 0x290,
                 NETOBJ_DEF = 0x298, NETOBJ_PREV_VEL = 0x218, NETOBJ_VEL = 0x224, NETOBJ_LIGHTS_SENT = 0x2d8, NETOBJ_LIGHTS = 0x2dc;
constexpr uint32_t NETOBJ_DEF_READY = 0xc;  // NETOBJ_STATUS: definition "built" (4) + "parsed OK" (8)
// The replicated status byte (docs/05 "Ghosting"): bit 1 = ghost. Its setter 0x1409dc1e0(netobj, byte) maps it onto the rv
// flags (bit 1 -> RV_FLAG_GHOST, sticky physics state 7 = no collision with players); the game copies a truck's byte down to its
// trailer (0x1408e7c20), we write both ourselves.
constexpr uint64_t FN_NETOBJ_SET_NET_STATUS = 0x1409dc1e0;
constexpr size_t NETOBJ_NET_STATUS = 0x2a0;
constexpr uint8_t NET_STATUS_GHOST = 2;
constexpr size_t V_NETOBJ_ADD = 0x20, V_NETOBJ_REMOVE = 0x28, V_NETOBJ_UPDATED = 0x30, V_NETOBJ_CHILD_REMOVED = 0xd8;
// remote_vehicle_u (the rv) and its physics object
constexpr game::rv_off RV_PHYS{0x10}, RV_POSE{0x28} /* placement_t, as drawn */, RV_INTERP{0x88}, RV_SNAP_TS{0xe0}, RV_FLAGS{0x228},
                 RV_FLAGS2{0x22c}, RV_MODEL{0x270}, RV_DEFN{0x290};
constexpr uint32_t RV_FINALIZED = 2;  // RV_FLAGS2
// RV_FLAGS: SHOWN = !phys+0x221 (cleared while hide_colliding hides it, set every read 0x140b242a6); GHOST from NET_STATUS_GHOST
constexpr uint16_t RV_FLAG_SHOWN = 0x02, RV_FLAG_GHOST = 0x08;
constexpr size_t V_RV_BUILD_MODEL = 0x68, V_RV_STEP = 0x80, V_RV_PARENT_CHANGED = 0xe0, V_RV_CHILDREN_CHANGED = 0xe8;
constexpr size_t PHYS_STATE = 0xa8 /* applied */, PHYS_STATE_REQUESTED = 0xa9;
// phys+0x221: hide the rv (-> no RV_FLAG_SHOWN). Physics states 6/7 write it every step from an overlap test at the target
// (0x1409d979c -> 0x1409d9ba0), with no rule check; next in the chain at phys+0x20 (trailer)
constexpr size_t PHYS_HIDDEN = 0x221;
constexpr uint8_t PHYS_WAIT_CLEAR = 6;
// the world controller (also the session object, docs/05): two session pointers (both null in single player), the physics
// clock, the player-info and session-rules objects
constexpr size_t WC_STATE_WORD = 0x08 /* byte +0xb: session state */, WC_SESSION = 0x10, WC_SESSION_2 = 0x18,
                 WC_PLAYER_INFO = 0x48, WC_CLOCK = 0x50, WC_RULES = 0x70, WC_GRID = 0x2d0, SESSION_CLOCK = 0x50;
constexpr size_t CLK_OFFSET = 0xb20, CLK_SIM_TIME = 0xb38;
// remote_vehicle_ctrl lists (data / count pairs) and game_ctrl's pointer to it
constexpr size_t RVC_TRUCKS = 0x38, RVC_TRUCK_COUNT = 0x40, RVC_TRAILERS = 0x60, RVC_TRAILER_COUNT = 0x68, RVC_PENDING_COUNT = 0x90,
                 RVC_TICKED_COUNT = 0xb8, RVC_NEW_FLAG = 0xd0, CTRL_RV_CTRL = 0x80;
constexpr game::actor_off SLOT_NETOBJ{0x1e6b0};  // the local player's own network object (null in single player)
constexpr uint64_t GAME_IMAGE_SIZE = 0x4000000;  // a vtable read from memory must point into the game's image
// Trailers (docs/05 "Trailers in rv mode"): their own network object (0x308 B, factory 0x140b20b50, vtable 0x14231bc68; the base
// layout above is shared), hung under the truck's in the MP object tree (+0x38 parent, +0x40 first child, +0x48 next sibling).
// Every rv walker starts at a root in ctrl+0xb0 and walks that tree, so a towed trailer is ticked, stepped, read and drawn
// through its truck. remote_trailer_u keeps its definition at +0x278 and its chassis accessory at +0x218.
constexpr uint64_t FN_TRL_NETOBJ_NEW = 0x140b20b50, VT_NETOBJ_TRAILER = 0x14231bc68, FN_PHYS_SET_TRAILER = 0x1409d8fd0;
constexpr size_t NETOBJ_PARENT = 0x38, NETOBJ_CHILD = 0x40, NETOBJ_SIBLING = 0x48, PHYS_TRAILER = 0x20,
                 PHYS_TOWING = 0x28;
constexpr game::rvt_off RVT_CHASSIS{0x218};
static uint8_t *rv_ctrl() { return *(uint8_t **)game::game_addr(RV_CTRL_PTR); }
static uint8_t *world_ctrl() { return *(uint8_t **)game::game_addr(WORLD_CTRL_PTR); }
constexpr uint64_t FN_ENV_SET_WEATHER = 0x1404f20f0, FN_ENV_REFRESH = 0x1404e71e0, ECONOMY_PTR = 0x14304fd20;
// economy: game time in minutes (day * 1440 + minute of day) and seconds into the minute; game_ctrl's time scale
constexpr size_t ECON_MINUTES = 0x19c, ECON_SECONDS = 0x1a0, CTRL_TIME_SCALE = 0x31bc;
static uint8_t *economy() { return *(uint8_t **)game::game_addr(ECONOMY_PTR); }

// ---- vehicle/rv.cpp: native convoy remote vehicles (rv), one per slot ----
// One slot per rv. Slot 0 = the manual `rvspawn` test vehicle (rvmove/rvinfo/rvdespawn act on it); slots 1.. = network remotes
// in `remote mode rv` (net_rv_tick, docs/05 plan step 5). Each slot has its own fake owner client id (RV_OWNER + slot).
// (AI traffic cars no longer use rvs: the game's convoy ai_vehicle path, world/traffic_ai.cpp, docs/09.)
constexpr int RV_PLAYERS = 8, RV_MAX = RV_PLAYERS;
enum rv_move_mode { RVM_HOLD, RVM_CIRCLE, RVM_NET };
struct rv_slot {
    uint8_t *netobj;          // our network object (0x448 B, CRT heap); null = free slot
    void *def;                // definition whose accessories the rv uses (kept alive while the rv lives)
    int stage;                // 1 = A, 2 = B, 3 = C
    bool owns_def;            // network slots: `def` is released after a clean despawn
    uint16_t player;          // network slots: the remote player shown
    uint32_t acc_hash;        // accessory set it was built from (0 = clone of ours)
    rv_move_mode move;
    double circle_x, circle_y, circle_z, circle_radius = 20, circle_speed = 5, circle_angle, last_time;
    uint16_t move_player;     // RVM_NET: the player sampled
    uint16_t logged_flags = 0xffff;
    uint64_t logged_list = ~0ull;
    uint8_t logged_phys = 0xff;
    bool stepping;            // rvstep auto engaged for this rv
    int64_t last_step_ts;
    int same_step_frames;
    bool have_lights;         // lamp word from the remote's STATE extras (written to netobj +0x2d8/+0x2dc)
    uint32_t lights;
    double lit_left = -1e9, lit_right = -1e9;  // last time the blinking 0x40/0x80 lamp bits were lit (latched into switch bits)
    bool have_vel;
    float vel[3];
    bool have_steer;          // steering (-1..1, the sender's veh+0x690) from the sample, or a circle's constant (vehicle/rv_steer.cpp)
    float steer;
    // network slots: the remote's trailer (a remote_trailer_u under this rv), or trailer_netobj null
    uint8_t *trailer_netobj;  // its network object (0x308 B, CRT heap), a child of `netobj`
    void *trailer_def;        // build_def(their trailer list), released after a clean despawn
    uint32_t trailer_hash;    // their trailer accessory hash it was built from
    double trailer_next_try;  // a failed trailer spawn retries slowly
    bool have_trailer_pose;   // trailer pose in this frame's sample
    double trailer_pose_time; // last time the remote's STATE had a trailer pose
    game::placement_t trailer_place;
    bool remote_paused;       // the remote's last sampled STATE had SF_PAUSED
    bool ghost_hold;          // ghosted for a pause and still overlapping our truck/trailer: stays a ghost until clear
    double hidden_since;      // network slots: since when the rv has been hidden (no RV_FLAG_SHOWN) while it shouldn't be; 0 = not
};
extern rv_slot g_rv_slots[RV_MAX];
enum rv_ghost_mode { RVG_AUTO, RVG_ON, RVG_OFF };  // `rvghost`: auto = ghost paused players, on = every rv, off = none
extern rv_ghost_mode g_rv_ghost;
extern bool g_rv_hide_blocked;           // `rvhide on`: the game hides an rv whose spot is blocked (state 6); off (default) = drawn
bool rv_ghosted(const rv_slot &slot);    // this rv is ghosted on purpose (paused player or `rvghost on`)
bool rv_ghost_clearing(const rv_slot &slot);  // ghosted only by the hold (cause over, still overlapping us)
int64_t rv_net_time();                   // network time as the rv code reads it, in µs
void rv_log_fault(const char *what);     // after fault_filter caught a fault in an rv call
void rv_save();                          // the rv slots into the stand-in page (survives a core reload); when changed
bool rv_release_def_guarded(void *def);  // owner release under SEH
extern bool g_rv_clock, g_rv_vel, g_rv_steer;
void rv_steer_write(const rv_slot &slot, uint8_t *rv);  // vehicle/rv_steer.cpp: steer byte into the netobj (inside an SEH block)
void cmd_rvsteer(const char *args);
void rv_restore_once();                  // once per core load, before net_tick
void tick_rv(const ot_state *s);
bool rv_spawn(int i, const game::placement_t &place, void *def, void *src_accs, int stage);
void rv_despawn(int i, const char *why);
void rv_forget(int i, const char *why);  // drop the slot, no game calls (world already half gone)
void rv_net_release_all(const char *why);  // every network slot (1..)
void rv_info_all();
void cmd_rvspawn(const char *args);
void cmd_rvdespawn(const char *args);
void cmd_rvmove(const char *args);
void cmd_rvstep(const char *args);
void cmd_rvghost(const char *args);

// ---- vehicle/rv_trailer.cpp: a remote's trailer under its rv ----
void rv_trailer_despawn(int i, const char *why);
bool rv_trailer_spawn(int i, const game::placement_t &place, void *def);  // `def` owned: released here on failure

// ---- vehicle/vehicle.cpp helpers used by several modules (moved unchanged; `game::` qualified) ----
// Which definition class clone_def() may clone (both derive from core_vehicle: accessories +0x10, plate +0x70).
struct def_kind {
    const char *name;
    uint64_t desc, vtable, clone_fn;
    size_t size;
};
static const def_kind K_VEHICLE = {"vehicle", game::DESC_VEHICLE, game::VT_VEHICLE, game::FN_VEHICLE_CLONE, 0x218};
static const def_kind K_TRAILER = {"trailer", game::DESC_TRAILER, game::VT_TRAILER, game::FN_TRAILER_CLONE, 0x1d0};
void *clone_def(void *src, const def_kind &kind = K_VEHICLE);  // our own deep copy (one owner reference), or null

static game::placement_t from_world(double world_x, double world_y, double world_z, float qw, float qx, float qy, float qz) {
    game::placement_t p;
    p.sx = (int16_t)floor(world_x / 512.0 + 0.5);
    p.sz = (int16_t)floor(world_z / 512.0 + 0.5);
    p.x = (float)(world_x - p.sx * 512.0);
    p.z = (float)(world_z - p.sz * 512.0);
    p.y = (float)world_y;
    p.qw = qw;
    p.qx = qx;
    p.qy = qy;
    p.qz = qz;
    return p;
}

// Is `unit` a game_trailer_actor of the build we analysed? Checks the vtable before any vcall.
static bool is_trailer_actor(void *unit) {
    if (!unit || IsBadReadPtr(unit, 0x12b8) || *(void **)unit != (void *)game::game_addr(game::VT_TRAILER_ACTOR)) return false;
    return game::unit_desc(unit) == (void *)game::game_addr(game::DESC_TRAILER_ACTOR);
}

constexpr size_t SOUND_STATE = 0xf8;
constexpr game::actor_off SLOT_HORN_SOUND{0x1e730}, SLOT_AIR_HORN_SOUND{0x1e740};

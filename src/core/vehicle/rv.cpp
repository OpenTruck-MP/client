// Native convoy remote vehicles (docs/05): one remote_vehicle_u per slot, its stand-ins (player info, session rules), the
// save across core reloads, the `rv*` test commands and the per-frame keyframe feed. Slots 1.. are filled by
// vehicle/remotes.cpp (`remote mode rv`), their trailers by vehicle/rv_trailer.cpp. Game thread.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "../core_internal.h"
#include "../world/props.h"  // remote_vehicle, remote_rv_pose

using namespace game;

// ---- one native convoy remote_vehicle_u (docs/05 "Static checks for the rv spawn" and "Plan", step 3) ----
// `rvspawn peek`      stage 0: read-only dump of the session gate, the ctrl lists and network time
// `rvspawn a|b|c`     A: network object + add_truck only; B: + definition (clone of the player's accessories) + model;
//                     C (default): + every frame: refresh flags and promote into the ctrl tick/draw list (0x14079bb80)
// `rvdespawn`         netobj vt+0x28 (unlink, destroys the rv) + vt+0x00 (delete)
// `rvinfo`            flags, physics state, list counts, step and clock
// `rvmove circle [r] [speed] | rvmove net [pid] | rvmove stop`   drive it by keyframes (docs/05 "Driving the rv")
// `rvstep auto|on|off`  call rv vt+0x80 (physics step: state machine + feed) ourselves; auto = only if the game doesn't
// `rvclock on|off`      advance wc+0x50 (the physics timers' clock) while there is no session
rv_slot g_rv_slots[RV_MAX];

// For props attached to a remote player's vehicle (props.cpp, docs/07 "Attachment"): the game vehicle (clone mode: g_vehicle /
// g_trailer) showing `player`, or null; in rv mode *rv_model = the rv's chassis model (rv+0x270) and null is returned.
void *remote_vehicle(uint16_t player, bool trailer, void **rv_model) {
    *rv_model = nullptr;
    if (!player) return nullptr;
    if (player == g_net_player)
        return trailer ? (g_trailer_state == SP_LIVE ? g_trailer : nullptr) : (g_spawn_state == SP_LIVE ? g_vehicle : nullptr);
    if (trailer) return nullptr;  // rv trailers exist, but props don't attach to them yet (props.cpp parent_world)
    for (int i = 1; i < RV_PLAYERS; i++)
        if (g_rv_slots[i].netobj && g_rv_slots[i].player == player && g_rv_slots[i].stage >= 3) {
            uint8_t *rv = field<uint8_t *>(g_rv_slots[i].netobj, NETOBJ_RV);
            *rv_model = rv ? field<void *>(rv, RV_MODEL) : nullptr;
            break;
        }
    return nullptr;
}
// rv mode: the pose the rv is drawn at (rv+0x28, placement_t). Its traffic chassis model (rv+0x270) isn't a model_object and
// the model_objects under it keep stale scene nodes (the traffic renderer uses its own matrices), so attached props use this.
bool remote_rv_pose(uint16_t player, placement_t *out) {
    if (!player || player == g_net_player) return false;
    for (int i = 1; i < RV_PLAYERS; i++)
        if (g_rv_slots[i].netobj && g_rv_slots[i].player == player && g_rv_slots[i].stage >= 3) {
            uint8_t *rv = field<uint8_t *>(g_rv_slots[i].netobj, NETOBJ_RV);
            if (!rv) return false;
            memcpy(out, rv + RV_POSE, sizeof *out);
            return true;
        }
    return false;
}
constexpr rv_off RV_STEP_TS{0x230};          // the feed stamps clk+0xb38 here when it runs (0x1409d48c0)
constexpr int64_t RV_DELAY_US = 150000;       // interpolation delay for an unknown owner (0x1409d44b0)
static int g_rv_step_mode;                    // 0 auto, 1 on, 2 off
bool g_rv_clock = true;
bool g_rv_vel = true;                  // `rvvel on|off`: feed the remote's linear velocity into netobj +0x218/+0x224
                                              // (on: wheels roll and bumps make contact, two-PC test 2026-10-14)

// Network time as the rv code reads it (0x1409d4220 / 0x140b6a4e0), in µs.
int64_t rv_net_time() {
    uint8_t *world = world_ctrl();
    int64_t time = 0;
    if (world) {
        if (field<void *>(world, WC_SESSION_2)) time = field<int64_t>(world, WC_CLOCK);
        else if (uint8_t *session = field<uint8_t *>(world, WC_SESSION))
            time = field<int64_t>(session, SESSION_CLOCK) + field<int64_t>(world, WC_CLOCK);
    }
    uint8_t *clock = *(uint8_t **)game_addr(NET_CLOCK_PTR);
    if (clock) time -= field<int64_t>(clock, CLK_OFFSET);
    return time;
}
void rv_log_fault(const char *what) {
    g_host->log("[core] rv: %s FAULTED 0x%08x at %p (game VA 0x%llx), data %p", what, g_fault_code, (void *)g_fault_ip,
                (unsigned long long)(g_fault_ip - module_base + 0x140000000ull), (void *)g_fault_addr);
}

// rv vt+0x78 (0x140b24a00, runs when the model has loaded) and the per-frame reader vt+0x158 (0x140b24280) call
// (*(wc+0x48))->vt+0x48/+0x50(owner id) without a null check (player info for name tags). In single player wc+0x48 is null:
// the first stage C test crashed there (0x140b24a4d, 2026-10-11). Only MP UI reads it elsewhere (globalfield.py: player
// list 0x141280480, 0x141285080, 0x14108e050). Stand-in: an object whose vtable slots all return 0 ("no tag"), in its
// own executable page (not in this DLL), so it stays valid across core hot reloads. Installed only when the field is null.
// Page layout: code at +0, vtable at +0x100, the object at +0x800 (its marker at object+8), the rv save area at +0xa00.
constexpr size_t PINFO_PAGE = 0x1000, PINFO_VTABLE = 0x100, PINFO_OBJECT = 0x800, PINFO_MARKER = 8, RV_SAVE_AREA = 0xa00;
static void *rv_fake_pinfo() {
    static void *object;  // reset by a hot reload: then look for our page through wc+0x48 below
    if (object) return object;
    uint8_t *page = (uint8_t *)VirtualAlloc(nullptr, PINFO_PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!page) return nullptr;
    page[0] = 0x31; page[1] = 0xc0; page[2] = 0xc3;  // xor eax, eax; ret
    void **vtable = (void **)(page + PINFO_VTABLE);
    for (int i = 0; i < 128; i++) vtable[i] = page;
    *(void ***)(page + PINFO_OBJECT) = vtable;
    memcpy(page + PINFO_OBJECT + PINFO_MARKER, "opentruck pinfo", 16);  // marker so a reloaded core recognises it
    DWORD old;
    VirtualProtect(page, PINFO_PAGE, PAGE_EXECUTE_READ, &old);
    return object = page + PINFO_OBJECT;
}
static bool rv_ensure_pinfo() {
    uint8_t *world = world_ctrl();
    if (!world) return false;
    void *current = field<void *>(world, WC_PLAYER_INFO);
    if (current) {
        bool ours = !IsBadReadPtr(current, 0x18) && !memcmp((uint8_t *)current + PINFO_MARKER, "opentruck pinfo", 16);
        g_host->log("[core] rv: wc+0x48 = %p (%s)", current, ours ? "our stand-in" : "the game's own");
        return true;
    }
    void *fake = rv_fake_pinfo();
    if (!fake) {
        g_host->log("[core] rv: could not allocate the player-info stand-in");
        return false;
    }
    field<void *>(world, WC_PLAYER_INFO) = fake;
    g_host->log("[core] rv: installed player-info stand-in %p at wc+0x48 (all slots return 0)", fake);
    return true;
}

// wc+0x70 is the session's `server_config_u` (descriptor 0x141e79b80, 0x268 B; docs/05 "Session rules stand-in"), null in
// single player. 14 readers (globalfield.py 0x1436b8e00 70), several without a null check: the teleport 0x1409d5640 and
// 0x1409d9dc0 (hide_colliding +0x25b), the draw walker 0x14079aee0 (name_tags +0x262), 0x1408e85c0, 0x1408c2890, and two
// that dereference the password string (+0x168). A zeroed page would break those, so the stand-in is a real unit from the
// descriptor's create function: valid empty strings and the game's defaults (damage, traffic, hide_colliding, name_tags on).
// name_tags goes off (our player-info stand-in has no names); timezones copies the cvar the null path reads (0x142d41350),
// so single-player code that prefers the rules over the cvar (0x140530820, 0x1407ab240) sees no change.
constexpr uint64_t DESC_SERVER_CONFIG = 0x141e79b80, CVAR_TIMEZONES = 0x142d41350;
constexpr size_t SC_MAX_PLAYERS = 0x1c0, SC_DAMAGE = 0x258, SC_TRAFFIC = 0x259, SC_HIDE_IN_COMPANY = 0x25a,
                 SC_HIDE_COLLIDING = 0x25b, SC_TIMEZONES = 0x25e, SC_NO_SERVICE_COLLISION = 0x260, SC_MENU_GHOST = 0x261,
                 SC_NAME_TAGS = 0x262;
static bool rv_is_rules(void *unit) {
    __try {
        return unit && unit_desc(unit) == (void *)game_addr(DESC_SERVER_CONFIG);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
static void *rv_new_rules_guarded() {
    __try {
        uint8_t *rules = (uint8_t *)create_unit(DESC_SERVER_CONFIG);
        if (!rules) return nullptr;
        if (unit_desc(rules) != (void *)game_addr(DESC_SERVER_CONFIG)) {
            g_host->log("[core] rv: server_config create gave %p of another class", rules);
            return nullptr;
        }
        field<uint16_t>(rules, SC_TIMEZONES) = (uint16_t)game_fn<int(void *)>(FN_CVAR_INT)((void *)game_addr(CVAR_TIMEZONES));
        field<uint8_t>(rules, SC_NAME_TAGS) = 0;
        // hide_colliding off: an rv (re)built on a blocked spot is a ghost until the spot clears (physics state 6) either way, but
        // with it on it is also INVISIBLE (phys+0x221, flags 0x1e5): after a server restart two players parked nose to tail
        // couldn't see each other (2026-10-16)
        field<uint8_t>(rules, SC_HIDE_COLLIDING) = 0;
        return rules;
    } __except (fault_filter(GetExceptionInformation())) {
        rv_log_fault("server_config create");
        return nullptr;
    }
}
static bool rv_ensure_rules() {
    uint8_t *world = world_ctrl();
    if (!world) return false;
    void *current = field<void *>(world, WC_RULES);
    if (current) {
        bool ours = rv_is_rules(current) && !field<void *>(world, WC_SESSION) && !field<void *>(world, WC_SESSION_2);
        g_host->log("[core] rv: wc+0x70 = %p (%s)", current,
                    !rv_is_rules(current)                 ? "NOT a server_config_u"
                    : field<void *>(world, WC_SESSION) ? "the session's"
                                                          : "our stand-in");
        if (ours) field<uint8_t>(current, SC_HIDE_COLLIDING) = 0;  // a stand-in from an older core
        return rv_is_rules(current);
    }
    uint8_t *rules = (uint8_t *)rv_new_rules_guarded();
    if (!rules) {
        g_host->log("[core] rv: could not create the server_config stand-in");
        return false;
    }
    field<void *>(world, WC_RULES) = rules;
    g_host->log("[core] rv: installed server_config stand-in %p at wc+0x70: damage %u traffic %u hide_in_company %u hide_colliding %u "
                "timezones %u no_service_coll %u menu_ghost %u name_tags %u max_players %u",
                rules, rules[SC_DAMAGE], rules[SC_TRAFFIC], rules[SC_HIDE_IN_COMPANY], rules[SC_HIDE_COLLIDING],
                field<uint16_t>(rules, SC_TIMEZONES), rules[SC_NO_SERVICE_COLLISION], rules[SC_MENU_GHOST], rules[SC_NAME_TAGS],
                field<uint16_t>(rules, SC_MAX_PLAYERS));
    return true;
}
// Undo rv_ensure_rules when no session owns the field (single player): back to null, our owner ref released.
static void rv_remove_rules() {
    uint8_t *world = world_ctrl();
    void *current = world ? field<void *>(world, WC_RULES) : nullptr;
    if (!current || field<void *>(world, WC_SESSION) || field<void *>(world, WC_SESSION_2) || !rv_is_rules(current)) return;
    field<void *>(world, WC_RULES) = nullptr;
    __try {
        release(current);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] rv: releasing the server_config stand-in faulted");
        return;
    }
    g_host->log("[core] rv: removed the server_config stand-in");
}

// The rvs outlive a core hot reload (the game owns and ticks them), so their pointers are saved in the player-info stand-in's
// page (wc+0x48, ours, survives reloads) at +0xa00 and picked up again by the next core. "rvsave1" = the single-rv layout of
// older cores (restored into slot 0); "rvsave2" = one entry per slot, plus the remote mode; "rvsave3" = rvsave2 plus each slot's
// trailer (a new magic, so an older core never restores a truck without knowing about the trailer hanging under it).
struct rv_saved_v1 {
    char magic[8];
    uint8_t *netobj;
    void *def;
    int32_t stage;
};
struct rv_saved_v2 {
    char magic[8];
    struct {
        uint8_t *netobj;
        void *def;
        int32_t stage;
        uint16_t player;
        uint8_t owns_def, pad;
        uint32_t acc_hash, pad2;
    } slots[RV_PLAYERS];
    uint8_t remote_rv;  // 1 + g_remote_rv when set by `remote mode` (0 = follow config.ini)
    struct {
        uint8_t *netobj;
        void *def;
        uint32_t hash, pad;
    } trailers[RV_PLAYERS];  // rvsave3 only
};
static_assert(sizeof(rv_saved_v2) <= 0x600, "rv save slot must fit the stand-in page");
static uint8_t *rv_save_area() {
    uint8_t *world = world_ctrl();
    uint8_t *current = world ? field<uint8_t *>(world, WC_PLAYER_INFO) : nullptr;
    if (!current || IsBadReadPtr(current, 0x18) || memcmp(current + PINFO_MARKER, "opentruck pinfo", 16)) return nullptr;
    return current - PINFO_OBJECT + RV_SAVE_AREA;
}
static bool g_rv_restored;  // rv_restore_once ran: until then the page holds the previous core's rvs, so don't overwrite it
// Every frame; writes the page only when something changed.
void rv_save() {
    uint8_t *area = g_rv_restored ? rv_save_area() : nullptr;
    if (!area) return;
    rv_saved_v2 image;
    memset(&image, 0, sizeof image);
    memcpy(image.magic, "rvsave3", 8);
    for (int i = 0; i < RV_PLAYERS; i++) {  // traffic slots aren't saved
        const rv_slot &slot = g_rv_slots[i];
        image.slots[i].netobj = slot.netobj;
        image.slots[i].def = slot.def;
        image.slots[i].stage = slot.stage;
        image.slots[i].player = slot.player;
        image.slots[i].owns_def = slot.owns_def;
        image.slots[i].acc_hash = slot.acc_hash;
        image.trailers[i].netobj = slot.trailer_netobj;
        image.trailers[i].def = slot.trailer_def;
        image.trailers[i].hash = slot.trailer_hash;
    }
    image.remote_rv = g_remote_override ? (uint8_t)(1 + (g_remote_rv ? 1 : 0)) : 0;
    if (!memcmp(area, &image, sizeof image)) return;
    DWORD old;
    if (!VirtualProtect(area, sizeof image, PAGE_EXECUTE_READWRITE, &old)) return;
    memcpy(area, &image, sizeof image);
    VirtualProtect(area, sizeof image, old, &old);
}
static bool rv_restore_guarded(uint8_t *netobj) {
    __try {
        uint8_t *rvc = rv_ctrl();
        if (!rvc || !netobj || *(void **)netobj != (void *)game_addr(VT_NETOBJ_TRUCK)) return false;
        void *rv = field<void *>(netobj, NETOBJ_RV);
        void **trucks = field<void **>(rvc, RVC_TRUCKS);
        for (uint64_t i = 0, count = field<uint64_t>(rvc, RVC_TRUCK_COUNT); rv && i < count; i++)
            if (trucks[i] == rv) return true;  // still in the ctrl's truck list: the same, live object
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// A saved trailer is still ours: a trailer network object under `netobj` whose rv is in the ctrl's trailer list.
static bool rv_restore_trailer_guarded(uint8_t *netobj, uint8_t *trailer_netobj) {
    __try {
        uint8_t *rvc = rv_ctrl();
        if (!rvc || !trailer_netobj || *(void **)trailer_netobj != (void *)game_addr(VT_NETOBJ_TRAILER) ||
            field<uint8_t *>(trailer_netobj, NETOBJ_PARENT) != netobj)
            return false;
        void *rv = field<void *>(trailer_netobj, NETOBJ_RV);
        void **trailers = field<void **>(rvc, RVC_TRAILERS);
        for (uint64_t i = 0, count = field<uint64_t>(rvc, RVC_TRAILER_COUNT); rv && i < count; i++)
            if (trailers[i] == rv) return true;
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// Once per core load, before net_tick (so the network glue finds its rvs and the saved remote mode).
void rv_restore_once() {
    if (g_rv_restored || !rv_ctrl()) return;
    g_rv_restored = true;
    uint8_t *area = rv_save_area();
    if (!area) return;
    if (!memcmp(area, "rvsave1", 8)) {
        rv_saved_v1 *saved = (rv_saved_v1 *)area;
        if (!saved->netobj || g_rv_slots[0].netobj) return;
        if (!rv_restore_guarded(saved->netobj)) {
            g_host->log("[core] rv: saved rv %p is gone; not restoring", saved->netobj);
            return;
        }
        g_rv_slots[0].netobj = saved->netobj;
        g_rv_slots[0].def = saved->def;
        g_rv_slots[0].stage = saved->stage;
        g_host->log("[core] rv: restored the rv from before the reload (net %p, stage %d)", saved->netobj, saved->stage);
        return;
    }
    bool has_trailers = !memcmp(area, "rvsave3", 8);
    if (!has_trailers && memcmp(area, "rvsave2", 8)) return;
    rv_saved_v2 *saved = (rv_saved_v2 *)area;
    if (saved->remote_rv) {
        bool use_rv = saved->remote_rv == 2;
        if (use_rv != g_remote_rv) g_host->log("[core] remote mode %s (set by command before the reload)", use_rv ? "rv" : "clone");
        g_remote_rv = use_rv;
        g_remote_override = true;
    }
    for (int i = 0; i < RV_PLAYERS; i++) {
        if (!saved->slots[i].netobj || g_rv_slots[i].netobj) continue;
        if (!rv_restore_guarded(saved->slots[i].netobj)) {
            g_host->log("[core] rv: saved rv %p (slot %d) is gone; not restoring", saved->slots[i].netobj, i);
            continue;
        }
        rv_slot &slot = g_rv_slots[i];
        slot.netobj = saved->slots[i].netobj;
        slot.def = saved->slots[i].def;
        slot.stage = saved->slots[i].stage;
        slot.player = saved->slots[i].player;
        slot.owns_def = saved->slots[i].owns_def != 0;
        slot.acc_hash = saved->slots[i].acc_hash;
        if (slot.player) {
            slot.move = RVM_NET;
            slot.move_player = slot.player;
        }
        g_host->log("[core] rv: restored slot %d from before the reload (net %p, stage %d, player %u)", i, slot.netobj, slot.stage,
                    slot.player);
        if (!has_trailers || !saved->trailers[i].netobj) continue;
        if (!rv_restore_trailer_guarded(slot.netobj, saved->trailers[i].netobj)) {
            g_host->log("[core] rv[%d]: saved trailer %p is gone or no longer under its truck; not restoring", i,
                        saved->trailers[i].netobj);
            continue;
        }
        slot.trailer_netobj = saved->trailers[i].netobj;
        slot.trailer_def = saved->trailers[i].def;
        slot.trailer_hash = saved->trailers[i].hash;
        g_host->log("[core] rv[%d]: restored its trailer (net %p)", i, slot.trailer_netobj);
    }
}

static void rv_peek() {
    uint8_t *world = world_ctrl(), *rvc = rv_ctrl();
    uint64_t state_word;
    g_host->log("[core] rv peek: wc=%p state(+0xb)=%u session(+0x10)=%p +0x18=%p grid(+0x2d0)=%p", world,
                world && peek_u64((uintptr_t)world + WC_STATE_WORD, &state_word) ? (unsigned)(state_word >> 24 & 0xff) : 0u,
                world ? field<void *>(world, WC_SESSION) : nullptr, world ? field<void *>(world, WC_SESSION_2) : nullptr,
                world ? field<void *>(world, WC_GRID) : nullptr);
    void *ctrl = game_ctrl();
    g_host->log("[core] rv peek: ctrl=%p game_ctrl+0x80=%p%s; trucks(+0x40)=%llu trailers(+0x68)=%llu pending(+0x90)=%llu "
                "ticked(+0xb8)=%llu flag(+0xd0)=%u; net time %lld us",
                rvc, ctrl ? field<void *>(ctrl, CTRL_RV_CTRL) : nullptr,
                ctrl && field<void *>(ctrl, CTRL_RV_CTRL) == rvc ? " (same)" : " (DIFFERENT: tick may not run)",
                rvc ? field<uint64_t>(rvc, RVC_TRUCK_COUNT) : 0, rvc ? field<uint64_t>(rvc, RVC_TRAILER_COUNT) : 0,
                rvc ? field<uint64_t>(rvc, RVC_PENDING_COUNT) : 0, rvc ? field<uint64_t>(rvc, RVC_TICKED_COUNT) : 0,
                rvc ? field<uint8_t>(rvc, RVC_NEW_FLAG) : 0u, (long long)rv_net_time());
    void *player_slot = ctrl ? field<void *>(ctrl, CTRL_LOCAL_SLOT) : nullptr;
    uint8_t *player_netobj = player_slot ? field<uint8_t *>(player_slot, SLOT_NETOBJ) : nullptr;
    g_host->log("[core] rv peek: player network object (slot+0x1e6b0)=%p%s", player_netobj,
                player_netobj ? "" : " (none: single player)");
}

static void rv_info(int i) {
    rv_slot &slot = g_rv_slots[i];
    if (!slot.netobj) {
        g_host->log("[core] rv[%d]: none", i);
        return;
    }
    uint8_t *rv = field<uint8_t *>(slot.netobj, NETOBJ_RV), *rvc = rv_ctrl();
    uint8_t *phys = rv ? field<uint8_t *>(rv, RV_PHYS) : nullptr;
    g_host->log("[core] rv[%d]: net=%p stage %d player %u status(+0x154)=%x rv=%p flags=%04x flags2=%08x interp=%u model=%p phys=%p "
                "state req/applied=%u/%u; ctrl trucks %llu pending %llu ticked %llu",
                i, slot.netobj, slot.stage, slot.player, field<uint32_t>(slot.netobj, NETOBJ_STATUS), rv,
                rv ? field<uint16_t>(rv, RV_FLAGS) : 0, rv ? field<uint32_t>(rv, RV_FLAGS2) : 0, rv ? field<uint8_t>(rv, RV_INTERP) : 0,
                rv ? field<void *>(rv, RV_MODEL) : nullptr, phys, phys ? field<uint8_t>(phys, PHYS_STATE_REQUESTED) : 0,
                phys ? field<uint8_t>(phys, PHYS_STATE) : 0, (unsigned long long)field<uint64_t>(rvc, RVC_TRUCK_COUNT),
                (unsigned long long)field<uint64_t>(rvc, RVC_PENDING_COUNT), (unsigned long long)field<uint64_t>(rvc, RVC_TICKED_COUNT));
    uint8_t *world = world_ctrl(), *clock = *(uint8_t **)game_addr(NET_CLOCK_PTR);
    static const char *const MOVE_NAMES[] = {"hold", "circle", "net"}, *const STEP_NAMES[] = {"auto", "on", "off"};
    g_host->log("[core] rv[%d]: move %s, step %s%s, step ts(+0x230) %lld, sim clock(clk+0xb38) %lld, phys clock(wc+0x50) %lld%s, "
                "net time %lld, lights %08x (netobj +0x2dc %08x), vel %s",
                i, MOVE_NAMES[slot.move], STEP_NAMES[g_rv_step_mode], slot.stepping ? " (ours)" : "",
                rv ? (long long)field<int64_t>(rv, RV_STEP_TS) : 0, clock ? (long long)field<int64_t>(clock, CLK_SIM_TIME) : 0,
                world ? (long long)field<int64_t>(world, WC_CLOCK) : 0, g_rv_clock ? " (advancing)" : "", (long long)rv_net_time(),
                slot.have_lights ? slot.lights : 0, field<uint32_t>(slot.netobj, NETOBJ_LIGHTS), g_rv_vel ? "on" : "off");
    if (rv) {
        placement_t key, pose;
        memcpy(&key, slot.netobj + NETOBJ_PLACE, sizeof key);
        memcpy(&pose, rv + RV_POSE, sizeof pose);
        g_host->log("[core] rv[%d]: key (%.2f, %.2f, %.2f) ts %lld; rv pose(+0x28) (%.2f, %.2f, %.2f); snap ts(+0xe0) %lld", i,
                    world_x(key), key.y, world_z(key), (long long)field<int64_t>(slot.netobj, NETOBJ_TS), world_x(pose), pose.y,
                    world_z(pose), (long long)field<int64_t>(rv, RV_SNAP_TS));
    }
}
void rv_info_all() {
    bool any = false;
    for (int i = 0; i < RV_MAX; i++)
        if (g_rv_slots[i].netobj) {
            rv_info(i);
            any = true;
        }
    if (!any) g_host->log("[core] rv: none");
}

// Stage A body: build the network object at `place` and hand it to the game (netobj vt+0x20 -> add_truck + the def link at +0x298).
static bool rv_create_guarded(rv_slot &slot, int i, const placement_t *place, void *owner_manager) {
    __try {
        // low u16 = owner client id (+0x10, +0x16), high u16 = object index
        uint32_t id[2] = {0x00010000u | (uint32_t)(RV_OWNER + i), 0};
        slot.netobj = game_fn<uint8_t *(void *, void *)>(FN_NETOBJ_NEW)(owner_manager, id);
        if (!slot.netobj) {
            g_host->log("[core] rv: factory returned null");
            return false;
        }
        g_host->log("[core] rv[%d]: netobj=%p vtable %s, id %08x/%04x, state word %08x, status %08x", i, slot.netobj,
                    *(void **)slot.netobj == (void *)game_addr(VT_NETOBJ_TRUCK) ? "ok" : "UNEXPECTED",
                    field<uint32_t>(slot.netobj, NETOBJ_ID), field<uint16_t>(slot.netobj, NETOBJ_OWNER_ID),
                    field<uint32_t>(slot.netobj, NETOBJ_STATE), field<uint32_t>(slot.netobj, NETOBJ_STATUS));
        field<uint8_t>(slot.netobj, NETOBJ_STATE) = 1;  // not 0/3: get_placement (vt+0x10) works
        memcpy(slot.netobj + NETOBJ_PREV_PLACE, place, sizeof *place);
        memcpy(slot.netobj + NETOBJ_PLACE, place, sizeof *place);
        field<uint8_t>(slot.netobj, NETOBJ_PLACE_DIRTY) = 2;  // "received": rv vt+0xd0 refreshes its flags
        field<int64_t>(slot.netobj, NETOBJ_PREV_TS) = field<int64_t>(slot.netobj, NETOBJ_TS) = rv_net_time();
        field<void *>(slot.netobj, NETOBJ_TOWED) = nullptr;
        field<void *>(slot.netobj, NETOBJ_CHILD) = nullptr;
        // "definition built" (4) + "parsed OK" (8): 0x1409dbb40 never runs vt+0x68 on an empty definition
        field<uint32_t>(slot.netobj, NETOBJ_STATUS) |= NETOBJ_DEF_READY;
        vcall<void>(slot.netobj, V_NETOBJ_ADD, RV_LOCAL);
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        rv_log_fault("create");
        return false;
    }
}

// Stage B body: push the accessories of `src_accs` (an owner_ptr_array) into the rv definition's active array, then build the
// model (rv vt+0x68), as 0x1409dbb40 does after a successful parse.
static bool rv_build_guarded(rv_slot &slot, void *def, void *src_accs) {
    __try {
        void *accs = field<void *>(def, DEF_ACTIVE_ACCS);
        uint64_t count = arr_size(src_accs);
        for (uint64_t i = 0; i < count; i++) {
            void *acc = arr_get(src_accs, i);
            if (acc) arr_push(accs, acc);
        }
        g_host->log("[core] rv: pushed %llu accessories into %p (now %llu); building the model", (unsigned long long)count, accs,
                    (unsigned long long)arr_size(accs));
        uint8_t *rv = field<uint8_t *>(slot.netobj, NETOBJ_RV);
        vcall<void>(rv, V_RV_BUILD_MODEL);
        g_host->log("[core] rv: built: model(+0x270)=%p phys(+0x10)=%p flags=%04x", field<void *>(rv, RV_MODEL),
                    field<void *>(rv, RV_PHYS), field<uint16_t>(rv, RV_FLAGS));
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        rv_log_fault("build");
        return false;
    }
}

static bool rv_destroy_guarded(rv_slot &slot) {
    __try {
        vcall<void>(slot.netobj, V_NETOBJ_REMOVE, RV_LOCAL);
        vcall<void *>(slot.netobj, V_DESTROY, 1u);
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        rv_log_fault("despawn");
        return false;
    }
}
bool rv_release_def_guarded(void *def) {
    __try {
        release(def);
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        rv_log_fault("definition release");
        return false;
    }
}
static bool rv_any() {
    for (int i = 0; i < RV_MAX; i++)
        if (g_rv_slots[i].netobj) return true;
    return false;
}

void rv_despawn(int i, const char *why) {
    rv_slot &slot = g_rv_slots[i];
    if (!slot.netobj) return;
    rv_trailer_despawn(i, why);  // always before its truck: it hangs under the truck's network object and physics
    uint8_t *rvc = rv_ctrl();
    uint64_t before = field<uint64_t>(rvc, RVC_TRUCK_COUNT);
    bool ok = rv_destroy_guarded(slot);
    g_host->log("[core] rv[%d]: despawn (%s) %s; ctrl trucks %llu -> %llu, ticked %llu", i, why,
                ok ? "done" : "FAILED (object leaked)", (unsigned long long)before,
                (unsigned long long)field<uint64_t>(rvc, RVC_TRUCK_COUNT), (unsigned long long)field<uint64_t>(rvc, RVC_TICKED_COUNT));
    void *def = ok && slot.owns_def ? slot.def : nullptr;  // the rv's own definition held its own refs on the accessories
    slot = rv_slot{};  // even on a fault: don't touch it again
    if (def && rv_release_def_guarded(def)) g_host->log("[core] rv[%d]: released its definition %p", i, def);
    rv_save();
    if (ok && !rv_any()) rv_remove_rules();  // the player-info stand-in stays (it also holds the save slot)
}

// Drop slot i without any game call: the game destroys the object in its own teardown.
void rv_forget(int i, const char *why) {
    rv_slot &slot = g_rv_slots[i];
    if (!slot.netobj) return;
    g_host->log("[core] rv[%d]: not despawned (%s); netobj %p left to the game's teardown", i, why, slot.netobj);
    slot = rv_slot{};
    rv_save();
}

void cmd_rvdespawn(const char *args) {
    while (*args == ' ') args++;
    if (!strcmp(args, "all")) {
        for (int i = 0; i < RV_MAX; i++) rv_despawn(i, "rvdespawn all");
        return;
    }
    int i = *args ? atoi(args) : 0;
    if (i < 0 || i >= RV_MAX || !g_rv_slots[i].netobj) {
        g_host->log("[core] rv[%d]: nothing to despawn", i);
        return;
    }
    if (g_rv_slots[i].player)
        g_host->log("[core] rv[%d]: shows player %u; respawns while `remote mode rv` is on", i, g_rv_slots[i].player);
    rv_despawn(i, "rvdespawn");
}

void cmd_rvmove(const char *args) {
    while (*args == ' ') args++;
    rv_slot &slot = g_rv_slots[0];
    if (!slot.netobj || slot.stage < 3) {
        g_host->log("[core] rvmove: no rv at stage C (rvspawn first)");
        return;
    }
    if (!strncmp(args, "stop", 4)) {
        slot.move = RVM_HOLD;
        g_host->log("[core] rv: move stop (holds its last key)");
        return;
    }
    if (!strncmp(args, "circle", 6)) {
        double radius = 20, speed = 5;
        sscanf(args + 6, "%lf %lf", &radius, &speed);
        if (radius < 2) radius = 2;
        placement_t current;
        memcpy(&current, slot.netobj + NETOBJ_PLACE, sizeof current);
        slot.circle_radius = radius;  // start on the circle at the rv's own spot: no jump
        slot.circle_speed = speed;
        slot.circle_angle = 0;
        slot.circle_x = world_x(current) - radius;
        slot.circle_y = current.y;
        slot.circle_z = world_z(current);
        slot.last_time = 0;
        slot.move = RVM_CIRCLE;
        g_host->log("[core] rv: move circle r %.1f m, %.1f m/s, centre (%.1f, %.1f, %.1f)", radius, speed, slot.circle_x, slot.circle_y,
                    slot.circle_z);
        return;
    }
    if (!strncmp(args, "net", 3)) {
        unsigned player = 0;
        if (sscanf(args + 3, "%u", &player) != 1) {
            uint16_t ids[8];
            if (net::remotes(ids, 8) == 0) {
                g_host->log("[core] rvmove net: no remote players");
                return;
            }
            player = ids[0];
        }
        slot.move_player = (uint16_t)player;
        slot.last_time = 0;
        slot.move = RVM_NET;
        g_host->log("[core] rv: move net: follows player %u '%s' (over 40 m away = teleport + 2 s ghost)", player,
                    net::remote_name(slot.move_player));
        return;
    }
    g_host->log("[core] usage: rvmove circle [r] [speed] | rvmove net [pid] | rvmove stop");
}
void cmd_rvstep(const char *args) {
    while (*args == ' ') args++;
    int mode = !strcmp(args, "auto") ? 0 : !strcmp(args, "on") ? 1 : !strcmp(args, "off") ? 2 : -1;
    if (mode < 0) {
        g_host->log("[core] usage: rvstep auto|on|off");
        return;
    }
    g_rv_step_mode = mode;
    for (rv_slot &slot : g_rv_slots) {
        slot.stepping = false;
        slot.same_step_frames = 0;
    }
    g_host->log("[core] rv: step %s", args);
}

// Stages A..C of one rv in slot `i` at `place`, built from the accessories in `src_accs` (stage >= 2; `def` is the definition
// that owns them). False = nothing in the game. True with stage below `stage` = a partial rv the caller should despawn.
bool rv_spawn(int i, const placement_t &place, void *def, void *src_accs, int stage) {
    rv_slot &slot = g_rv_slots[i];
    if (!rv_ensure_pinfo()) {
        g_host->log("[core] rv: no world controller; not spawning");
        return false;
    }
    if (!rv_ensure_rules()) {
        g_host->log("[core] rv: no usable session rules at wc+0x70; not spawning");
        return false;
    }
    // owner/manager pointer for the MP object base (+0x08): copy the player's own network object if there is one, else null
    void *player_slot = field<void *>(game_ctrl(), CTRL_LOCAL_SLOT);
    uint8_t *player_netobj = player_slot ? field<uint8_t *>(player_slot, SLOT_NETOBJ) : nullptr;
    void *manager = player_netobj ? field<void *>(player_netobj, NETOBJ_MANAGER) : nullptr;
    uint64_t before = field<uint64_t>(rv_ctrl(), RVC_TRUCK_COUNT);
    if (!rv_create_guarded(slot, i, &place, manager)) {
        slot.netobj = nullptr;
        return false;
    }
    slot.stage = 1;
    uint8_t *rv = field<uint8_t *>(slot.netobj, NETOBJ_RV);
    void *rv_def = field<void *>(slot.netobj, NETOBJ_DEF);
    g_host->log("[core] rv[%d]: added; ctrl trucks %llu -> %llu; rv=%p (vtable %p) def link(+0x298)=%p rv def(+0x290)=%p%s", i,
                (unsigned long long)before, (unsigned long long)field<uint64_t>(rv_ctrl(), RVC_TRUCK_COUNT), rv,
                rv ? *(void **)rv : nullptr, rv_def, rv ? field<void *>(rv, RV_DEFN) : nullptr,
                rv && rv_def == field<void *>(rv, RV_DEFN) ? " (same)" : "");
    log_place("rv placement", place);
    if (stage < 2) {
        rv_info(i);
        return true;
    }
    void *accs = rv_def ? field<void *>(rv_def, DEF_ACTIVE_ACCS) : nullptr;
    void *accs_vtable = accs && !IsBadReadPtr(accs, 0x18) ? *(void **)accs : nullptr;
    if (!rv || !rv_def || !accs_vtable || (uintptr_t)accs_vtable < module_base ||
        (uintptr_t)accs_vtable > module_base + GAME_IMAGE_SIZE) {
        g_host->log("[core] rv[%d]: definition array not found (def %p, array %p, vtable %p); staying at stage A", i, rv_def, accs,
                    accs_vtable);
        rv_info(i);
        return true;
    }
    slot.def = def;
    if (!rv_build_guarded(slot, rv_def, src_accs)) {
        rv_info(i);
        return true;
    }
    slot.stage = stage;
    slot.logged_flags = 0xffff;
    slot.logged_list = ~0ull;
    slot.logged_phys = 0xff;
    rv_info(i);
    return true;
}

void cmd_rvspawn(const char *args) {
    while (*args == ' ') args++;
    if (!strcmp(args, "peek")) {
        rv_peek();
        return;
    }
    int stage = !*args || !strcmp(args, "c") ? 3 : !strcmp(args, "b") ? 2 : !strcmp(args, "a") ? 1 : 0;
    if (!stage) {
        g_host->log("[core] usage: rvspawn [peek|a|b|c]");
        return;
    }
    if (g_rv_slots[0].netobj) {
        g_host->log("[core] rv: already spawned (%p); rvdespawn first", g_rv_slots[0].netobj);
        return;
    }
    if (!rv_ctrl() || !unit_system()) {
        g_host->log("[core] rv: no remote_vehicle_ctrl / unit system (no profile loaded?)");
        return;
    }
    void *truck = local_truck();
    placement_t local;
    if (!truck || !read_local(&local)) return;
    double forward_x, forward_z;
    quat_forward(local, &forward_x, &forward_z);
    placement_t place = from_world(world_x(local) + forward_x * 20, local.y, world_z(local) + forward_z * 20, local.qw, local.qx,
                                   local.qy, local.qz);
    rv_peek();
    void *def = nullptr;
    if (stage >= 2) {  // clone first: if it fails, nothing is in the game yet
        def = clone_def(field<void *>(truck, VEH_DEF));
        if (!def) {
            g_host->log("[core] rv: definition clone failed; not spawning");
            return;
        }
    }
    if (!rv_spawn(0, place, def, def ? (uint8_t *)def + DEF_ACCESSORIES : nullptr, stage)) return;
    if (stage == 3 && g_rv_slots[0].stage == 3)
        g_host->log("[core] rv: stage C: promoting into the tick/draw list every frame; it should appear 20 m ahead");
}

// Physics clock. The state machine's timers (bump 200 ms -> blend 1 s -> normal) read wc vt+0x58 = raw wc+0x50 (0x1415f75e0)
// minus clk+0xb20. Only the session code advances it; with a session it is an offset added to the session clock, and every
// other reader uses that session formula (gated on wc+0xb in 6..9), so advancing it with no session touches nothing else.
static void rv_clock_tick() {
    static LARGE_INTEGER last;
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    uint8_t *world = world_ctrl();
    if (g_rv_clock && world && !field<void *>(world, WC_SESSION) && !field<void *>(world, WC_SESSION_2) && last.QuadPart) {
        int64_t elapsed_us = (now.QuadPart - last.QuadPart) * 1000000 / freq.QuadPart;
        if (elapsed_us > 0) field<int64_t>(world, WC_CLOCK) += elapsed_us < 1000000 ? elapsed_us : 1000000;
    }
    last = now;
}

// The sender's raw lamp word (veh+0x2a0) blinks bits 0x40/0x80 with the lamp. The convoy field wants the blinker SWITCHES there
// (the local writer 0x1408e6ab0 replaces them with ctrl+0x248 & 0x14/0x18, and the reader 0x140b24363 turns them into model+0x1b8
// bits 0x100000/0x200000; the model blinks on its own phase). So latch: switch on while the lamp bit was lit in the last second.
constexpr double RV_BLINK_HOLD = 1.0;
static uint32_t rv_lamps(rv_slot &slot, uint32_t lamps, double now) {
    if (lamps & LAMP_BLINK_LEFT) slot.lit_left = now;
    if (lamps & LAMP_BLINK_RIGHT) slot.lit_right = now;
    uint32_t out = lamps & ~(LAMP_BLINK_LEFT | LAMP_BLINK_RIGHT);
    if (now - slot.lit_left < RV_BLINK_HOLD) out |= LAMP_BLINK_LEFT;
    if (now - slot.lit_right < RV_BLINK_HOLD) out |= LAMP_BLINK_RIGHT;
    return out;
}

// This frame's target pose for the rv, or false = hold.
static bool rv_move_target(rv_slot &slot, const ot_state *s, placement_t *out) {
    double now = s->time_s, dt = slot.last_time ? now - slot.last_time : 0;
    slot.last_time = now;
    if (s->paused) return false;
    if (slot.move == RVM_CIRCLE) {
        slot.circle_angle += dt * slot.circle_speed / slot.circle_radius;
        float q[4];
        yaw_quat(3.14159265358979 - slot.circle_angle, q);
        slot.have_steer = true;  // the constant of a 4.5 m wheelbase on this circle, as fake_client.py circle sends it
        slot.steer = (float)-fmin(1.0, atan(4.5 / slot.circle_radius) / 0.6);
        *out =from_world(slot.circle_x + slot.circle_radius * cos(slot.circle_angle), slot.circle_y,
                          slot.circle_z + slot.circle_radius * sin(slot.circle_angle), q[0], q[1], q[2], q[3]);
        return true;
    }
    net::pose remote;
    if (slot.move == RVM_NET && net::sample(slot.move_player, now, &remote)) {
        *out = from_world(remote.pos[0], remote.pos[1], remote.pos[2], remote.q[0], remote.q[1], remote.q[2], remote.q[3]);
        slot.remote_paused = (remote.flags & otp::SF_PAUSED) != 0;
        slot.have_lights = remote.extras;
        if (remote.extras) slot.lights = rv_lamps(slot, remote.lights, now);
        slot.have_vel = true;
        memcpy(slot.vel, remote.vel, sizeof slot.vel);
        slot.have_steer = true;  // interpolated between snapshots like the pose (net::sample)
        slot.steer = remote.steer;
        slot.have_trailer_pose = remote.trailer;
        if (remote.trailer) {
            slot.trailer_place = from_world(remote.trailer_pos[0], remote.trailer_pos[1], remote.trailer_pos[2], remote.trailer_q[0],
                                            remote.trailer_q[1], remote.trailer_q[2], remote.trailer_q[3]);
            slot.trailer_pose_time = now;
        }
        return true;
    }
    slot.have_trailer_pose = false;
    return false;
}

// Stage C, every frame. Keyframes instead of teleports: every teleport (sequence byte +0x191, or a jump over 40 m) puts the
// physics into the 2 s ghost state (0x1409d9d20), so snapping each frame would ghost it forever. The feed interpolates between
// the netobj's own two keys, prev (+0x1b8 at +0xf8) and current (+0x1d8 at +0x100), at network time - 150 ms (0x140b69950).
// It first rejects both keys when the prev stamp or the sample time is older than the snap time the last reset stored
// (0x140b6a330 -> rv+0x88+0x58 = rv+0xe0): then it returns the snapped pose (rv+0xe8) forever, which is why the first
// `rvmove circle` didn't move (network time jitters ±50 ms, our stamps were 150 ms older than the snap). With that gate passed,
// a prev stamp of 0 makes it return the current key as is. So: snap time far in the past, prev stamp 0, current key = target.
// Lights: the u32 field at +0x2d0 (sent +0x2d8, pending +0x2dc; the reader uses +0x2dc). Velocity (`rvvel on`): the 12-byte
// key pair +0x218 (prev) / +0x224 (current), zero otherwise.
static bool rv_tick_guarded(rv_slot &slot, const placement_t *target, bool step) {
    __try {
        uint8_t *rvc = rv_ctrl(), *netobj = slot.netobj;
        int64_t key_time = rv_net_time() - RV_DELAY_US;
        memcpy(netobj + NETOBJ_PREV_PLACE, netobj + NETOBJ_PLACE, sizeof(placement_t));
        if (target) memcpy(netobj + NETOBJ_PLACE, target, sizeof *target);
        float vel[3] = {0, 0, 0};
        if (g_rv_vel && slot.have_vel && target) memcpy(vel, slot.vel, sizeof vel);
        memcpy(netobj + NETOBJ_PREV_VEL, netobj + NETOBJ_VEL, sizeof vel);
        memcpy(netobj + NETOBJ_VEL, vel, sizeof vel);
        if (slot.have_lights) field<uint32_t>(netobj, NETOBJ_LIGHTS_SENT) = field<uint32_t>(netobj, NETOBJ_LIGHTS) = slot.lights;
        field<int64_t>(netobj, NETOBJ_PREV_TS) = 0;  // "no prev key": the sample is the current key
        field<int64_t>(netobj, NETOBJ_TS) = key_time;  // fresh (stale after 4 s behind the sample time, 0x140b6a105)
        field<uint8_t>(netobj, NETOBJ_PLACE_DIRTY) = 2;
        vcall<void>(netobj, V_NETOBJ_UPDATED);
        if (uint8_t *trailer_netobj = slot.trailer_netobj) {  // the trailer: same keyframes from the remote's trailer pose
            float trailer_vel[3] = {0, 0, 0};                    // (it holds when there is none)
            if (slot.have_trailer_pose) memcpy(trailer_vel, vel, sizeof trailer_vel);  // the truck's velocity: close enough
            memcpy(trailer_netobj + NETOBJ_PREV_PLACE, trailer_netobj + NETOBJ_PLACE, sizeof(placement_t));
            if (target && slot.have_trailer_pose) memcpy(trailer_netobj + NETOBJ_PLACE, &slot.trailer_place, sizeof slot.trailer_place);
            memcpy(trailer_netobj + NETOBJ_PREV_VEL, trailer_netobj + NETOBJ_VEL, sizeof trailer_vel);
            memcpy(trailer_netobj + NETOBJ_VEL, trailer_vel, sizeof trailer_vel);
            field<int64_t>(trailer_netobj, NETOBJ_PREV_TS) = 0;
            field<int64_t>(trailer_netobj, NETOBJ_TS) = key_time;
            field<uint8_t>(trailer_netobj, NETOBJ_PLACE_DIRTY) = 2;
            vcall<void>(trailer_netobj, V_NETOBJ_UPDATED);  // -> trailer rv vt+0xd0 (0x1409d4c20): flags 0x80/0x40/0x20
            if (uint8_t *trailer_rv = field<uint8_t *>(trailer_netobj, NETOBJ_RV))
                field<int64_t>(trailer_rv, RV_SNAP_TS) = INT64_MIN / 4;
        }
        if (field<uint64_t>(rvc, RVC_PENDING_COUNT)) game_fn<void(void *)>(FN_RV_PROMOTE)(rvc);
        uint8_t *rv = field<uint8_t *>(netobj, NETOBJ_RV);
        if (rv) field<int64_t>(rv, RV_SNAP_TS) = INT64_MIN / 4;  // after promotion: its teleport resets the snap time
        rv_steer_write(slot, rv);  // before the step poses the front wheels from it
        // 0x1409d31e0, finalized only
        if (step && rv && (field<uint32_t>(rv, RV_FLAGS2) & RV_FINALIZED)) vcall<void>(rv, V_RV_STEP, 0.0f, 0.0f);
        // Blocked spot (state 6: a ghost until clear): the step just hid it again; keep it drawn (`rvhide on` = the game's way).
        // After the step and before the game's read (vt+0x158) turns the byte into RV_FLAG_SHOWN.
        if (!g_rv_hide_blocked && rv)
            for (uint8_t *phys = field<uint8_t *>(rv, RV_PHYS); phys; phys = field<uint8_t *>(phys, PHYS_TRAILER))
                if (field<uint8_t>(phys, PHYS_STATE) == PHYS_WAIT_CLEAR) field<uint8_t>(phys, PHYS_HIDDEN) = 0;
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        rv_log_fault("tick");
        return false;
    }
}
// Ghosting (docs/05 "Ghosting"): a paused player's truck stands still in the road, so it is a ghost (drive through it) until they
// unpause. Through the game's own replicated status byte, the same path SCS's convoy uses: sticky physics state 7 while set; once
// cleared, the usual 2 s window, then solid as soon as its spot is clear.
// Both sides: while WE are paused every remote is a ghost here too, else unpausing inside one starts our truck inside a solid body
// (the physics freaks out, two-PC test 2026-10-16). Clearing the bit leaves the game's own exit: 2 s, then ghost until the spot is
// clear (physics state 6 -> 5 -> 2).
// After the pause ends the ghost holds while the remote's boxes overlap ours (user's rule, 2026-10-16), so neither truck is ever
// made solid inside the other; the game's own exit (state 6 waits for a clear spot) is the backstop.
// A server plugin can own the policy (GHOST, docs/18 "World"): then "paused" means "the server ghosts them / us" instead, and
// the hold until clear stays the same. `rvghost on|off` still overrides it on this PC.
rv_ghost_mode g_rv_ghost = RVG_AUTO;
bool g_rv_hide_blocked;
static bool g_local_paused;
static bool rv_ghost_cause(const rv_slot &slot, const char **why = nullptr) {  // the policy says ghost (before the hold)
    int theirs = net::server_ghost(slot.player);
    const char *cause = nullptr;
    if (theirs >= 0) cause = theirs ? "server ghosts them" : net::server_ghost(net::my_id()) == 1 ? "server ghosts us" : nullptr;
    else cause = slot.remote_paused ? "player paused" : g_local_paused ? "we are paused" : nullptr;
    if (why) *why = cause;
    return cause != nullptr;
}
bool rv_ghosted(const rv_slot &slot) {
    return g_rv_ghost == RVG_ON || (g_rv_ghost == RVG_AUTO && slot.player && (rv_ghost_cause(slot) || slot.ghost_hold));
}
bool rv_ghost_clearing(const rv_slot &slot) {  // only the hold is left: the cause ended, the trucks still overlap
    return slot.player && slot.ghost_hold && !rv_ghost_cause(slot);
}

// Footprints in XZ as oriented boxes around a placement: [back, front] metres along its forward axis, half width. Generous
// (a ghost that ends a little late is harmless; the exact model bounds aren't read).
struct footprint {
    double cx, cz, fx, fz, half_len, half_width;  // centre, unit forward, half extents
};
constexpr double TRUCK_BACK = -3.0, TRUCK_FRONT = 6.5, TRUCK_HALF_W = 1.5, TRAILER_BACK = -3.0, TRAILER_FRONT = 12.5,
                 TRAILER_HALF_W = 1.5, FOOTPRINT_MARGIN = 0.5;
static footprint make_footprint(const placement_t &p, double back, double front, double half_width) {
    double fx, fz;
    quat_forward(p, &fx, &fz);
    double len = sqrt(fx * fx + fz * fz);
    if (len < 1e-6) fx = 0, fz = -1, len = 1;
    fx /= len, fz /= len;
    double mid = (back + front) / 2;
    return {world_x(p) + fx * mid, world_z(p) + fz * mid, fx, fz, (front - back) / 2 + FOOTPRINT_MARGIN, half_width + FOOTPRINT_MARGIN};
}
// Separating axis test for two oriented rectangles: four candidate axes (each box's forward and right).
static bool footprints_overlap(const footprint &a, const footprint &b) {
    double dx = b.cx - a.cx, dz = b.cz - a.cz;
    const double axes[4][2] = {{a.fx, a.fz}, {-a.fz, a.fx}, {b.fx, b.fz}, {-b.fz, b.fx}};
    for (const auto &axis : axes) {
        auto radius = [&](const footprint &f) {
            return f.half_len * fabs(f.fx * axis[0] + f.fz * axis[1]) + f.half_width * fabs(-f.fz * axis[0] + f.fx * axis[1]);
        };
        if (fabs(dx * axis[0] + dz * axis[1]) > radius(a) + radius(b)) return false;
    }
    return true;
}
// Does the remote in `slot` (truck + trailer, at its network pose) overlap our truck or coupled trailer?
static bool rv_overlaps_local(const rv_slot &slot) {
    footprint ours[2];
    int count = 0;
    void *truck = local_truck();
    placement_t place;
    memset(&place, 0, sizeof place);
    if (!truck || !vcall<bool>(truck, V_GET_PLACEMENT, &place)) return false;
    ours[count++] = make_footprint(place, TRUCK_BACK, TRUCK_FRONT, TRUCK_HALF_W);
    void *trailer = local_trailer();
    if (trailer && is_trailer_actor(trailer) && field<void *>(trailer, TRL_MASTER) == truck &&
        vcall<bool>(trailer, V_GET_PLACEMENT, &place))
        ours[count++] = make_footprint(place, TRAILER_BACK, TRAILER_FRONT, TRAILER_HALF_W);
    footprint theirs[2];
    int their_count = 0;
    memcpy(&place, slot.netobj + NETOBJ_PLACE, sizeof place);
    theirs[their_count++] = make_footprint(place, TRUCK_BACK, TRUCK_FRONT, TRUCK_HALF_W);
    if (slot.trailer_netobj && slot.have_trailer_pose)
        theirs[their_count++] = make_footprint(slot.trailer_place, TRAILER_BACK, TRAILER_FRONT, TRAILER_HALF_W);
    for (int i = 0; i < count; i++)
        for (int k = 0; k < their_count; k++)
            if (footprints_overlap(ours[i], theirs[k])) return true;
    return false;
}
// Per frame, before the ghost bit is written: start the hold while either side is paused, end it once the boxes are apart.
static void rv_update_ghost_hold(int i) {
    rv_slot &slot = g_rv_slots[i];
    if (!slot.player) return;
    if (rv_ghost_cause(slot)) {
        slot.ghost_hold = true;
        return;
    }
    if (slot.ghost_hold && !rv_overlaps_local(slot)) {
        slot.ghost_hold = false;
        g_host->log("[core] rv[%d]: clear of player %u; ghost hold ends", i, slot.player);
    }
}
static bool rv_set_ghost_guarded(uint8_t *netobj, bool ghost) {
    __try {
        uint8_t status = field<uint8_t>(netobj, NETOBJ_NET_STATUS);
        uint8_t want = ghost ? (uint8_t)(status | NET_STATUS_GHOST) : (uint8_t)(status & ~NET_STATUS_GHOST);
        if (want == status) return false;
        game_fn<bool(void *, uint8_t)>(FN_NETOBJ_SET_NET_STATUS)(netobj, want);
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        rv_log_fault("ghost");
        return false;
    }
}
static void rv_apply_ghost(int i) {
    rv_slot &slot = g_rv_slots[i];
    bool ghost = rv_ghosted(slot);
    bool changed = rv_set_ghost_guarded(slot.netobj, ghost);
    if (slot.trailer_netobj) changed |= rv_set_ghost_guarded(slot.trailer_netobj, ghost);
    const char *cause = nullptr;
    if (changed && g_rv_ghost == RVG_AUTO) rv_ghost_cause(slot, &cause);
    if (changed)
        g_host->log("[core] rv[%d]: ghost %s (%s)", i, ghost ? "on" : "off",
                    g_rv_ghost == RVG_ON    ? "rvghost on"
                    : g_rv_ghost == RVG_OFF ? "rvghost off"
                    : cause                 ? cause
                    : slot.ghost_hold       ? "still overlapping"
                                            : "no ghost cause and clear");
}
void cmd_rvghost(const char *args) {
    while (*args == ' ') args++;
    if (!strcmp(args, "auto")) g_rv_ghost = RVG_AUTO;
    else if (!strcmp(args, "on")) g_rv_ghost = RVG_ON;
    else if (!strcmp(args, "off")) g_rv_ghost = RVG_OFF;
    else if (*args) {
        g_host->log("[core] usage: rvghost [auto|on|off]  (auto = ghost paused players)");
        return;
    }
    static const char *const NAMES[] = {"auto (paused players)", "on (every rv)", "off"};
    g_host->log("[core] rv: ghost %s", NAMES[g_rv_ghost]);
}

static void tick_rv_slot(int i, const ot_state *s) {
    rv_slot &slot = g_rv_slots[i];
    if (!slot.netobj || slot.stage < 3) return;
    rv_update_ghost_hold(i);
    rv_apply_ghost(i);
    // Does the game step the rv (rv vt+0x80 from its actor update)? The feed stamps +0x230 whenever it runs. Auto mode takes
    // over after 30 frames without a change and stays on (our own calls change the stamp from then on).
    uint8_t *rv_before = field<uint8_t *>(slot.netobj, NETOBJ_RV);
    if (rv_before && (field<uint32_t>(rv_before, RV_FLAGS2) & RV_FINALIZED) && !slot.stepping) {
        int64_t stamp = field<int64_t>(rv_before, RV_STEP_TS);
        slot.same_step_frames = stamp == slot.last_step_ts ? slot.same_step_frames + 1 : 0;
        slot.last_step_ts = stamp;
        if (g_rv_step_mode == 0 && slot.same_step_frames == 30) {
            slot.stepping = true;
            g_host->log("[core] rv[%d]: step stamp +0x230 unchanged for 30 frames: the game doesn't step it; calling vt+0x80 ourselves",
                        i);
            rv_info(i);
        }
    }
    placement_t target;
    bool have = rv_move_target(slot, s, &target);
    bool step = g_rv_step_mode == 1 || (g_rv_step_mode == 0 && slot.stepping);
    if (!rv_tick_guarded(slot, have ? &target : nullptr, step)) {
        slot.stage = 2;
        slot.move = RVM_HOLD;
        g_host->log("[core] rv[%d]: per-frame tick disabled", i);
        return;
    }
    uint8_t *rv = field<uint8_t *>(slot.netobj, NETOBJ_RV);
    uint8_t *phys = rv ? field<uint8_t *>(rv, RV_PHYS) : nullptr;
    uint16_t flags = rv ? field<uint16_t>(rv, RV_FLAGS) : 0;
    uint64_t ticked = field<uint64_t>(rv_ctrl(), RVC_TICKED_COUNT);
    uint8_t phys_state = phys ? field<uint8_t>(phys, PHYS_STATE) : 0xfe;
    if (flags != slot.logged_flags || ticked != slot.logged_list || phys_state != slot.logged_phys) {
        slot.logged_flags = flags;
        slot.logged_list = ticked;
        slot.logged_phys = phys_state;
        rv_info(i);
    }
}
void tick_rv(const ot_state *s) {
    rv_save();
    g_local_paused = s->paused != 0;
    bool any_live = false;
    for (int i = 0; i < RV_MAX; i++) any_live |= g_rv_slots[i].netobj && g_rv_slots[i].stage >= 3;
    if (!any_live) return;
    if (!rv_ctrl()) {
        g_host->log("[core] rv: ctrl went away (world unloaded?); forgetting the rvs without game calls");
        for (rv_slot &slot : g_rv_slots) slot = rv_slot{};
        return;
    }
    rv_clock_tick();
    for (int i = 0; i < RV_MAX; i++) tick_rv_slot(i, s);
}

void rv_net_release_all(const char *why) {
    for (int i = 1; i < RV_PLAYERS; i++)
        if (g_rv_slots[i].netobj && g_rv_slots[i].player) rv_despawn(i, why);
}

// Game (amtrucks.exe 1.61.3.1) addresses, struct offsets and helpers. Source: docs/03-vehicle-spawn.md. Every VA is relative to
// 0x140000000 and written for 1.61.3.1; game_addr() translates it for other known builds (addrmap/addrmap.h).
// Offsets marked "meaning unknown" are ones we use without knowing what they are for.
#pragma once
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "addrmap/addrmap.h"

namespace game {

extern uintptr_t module_base;  // GetModuleHandle(NULL)

// A game VA (1.61.3.1, as written in our docs, 0x14...) in the running process.
inline uint8_t *game_addr(uint64_t va) { return (uint8_t *)(module_base + (uintptr_t)(map_va(va) - 0x140000000ull)); }
// A field of a game object: field<float>(vehicle, VEH_STEER) = 0.5f.
template <class T> inline T &field(void *obj, size_t offset) { return *(T *)((uint8_t *)obj + offset); }
// A field offset of struct family S (addrmap.h struct_id), written for 1.61.3.1: it turns into the running build's offset
// wherever it is used as a size_t (addrmap.h map_off; docs/README "Game update").
template <int S> struct soff {
    size_t v;
    operator size_t() const { return map_off(S, v); }
};
using vs_off = soff<S_VS>;        // vehicle_shared-based objects (trucks and trailers), trailer-own fields
using pv_off = soff<S_PV>;        // physics_vehicle-own fields (trucks only)
using vdef_off = soff<S_VDEF>;    // vehicle, the truck's definition unit
using actor_off = soff<S_ACTOR>;  // game_actor (SLOT_*)
using rv_off = soff<S_RV>;        // remote_vehicle
using rvt_off = soff<S_RVT>;      // remote_trailer
using traffic_off = soff<S_TRAFFIC>;
using car_off = soff<S_CAR>;
using rp_off = soff<S_RP>;
using ctrl_off = soff<S_CTRL>;
using wheels_off = soff<S_WHEELS>;
// A game function with signature Sig: game_fn<void *(void *)>(FN_ACC_GET_DATA)(accessory).
template <class Sig> inline Sig *game_fn(uint64_t va) { return (Sig *)game_addr(va); }

// Virtual call: slot is a byte offset into the vtable, `this` goes first (MS x64).
template <class R, class... A> inline R vcall(void *obj, size_t slot, A... args) {
    auto fn = *(R (**)(void *, A...))(*(uintptr_t *)obj + slot);
    return fn(obj, args...);
}

#pragma pack(push, 1)
struct placement_t {      // prism::placement_t, 32 bytes
    float x, y, z;        // local to the sector cell (|x|,|z| < 512)
    int16_t sx, sz;       // sector; world X = sx*512 + x
    float qw, qx, qy, qz; // rotation quaternion
};
#pragma pack(pop)
static_assert(sizeof(placement_t) == 32, "placement_t");

// ---- units (prism::unit_t and friends) ----
constexpr size_t UNIT_REFWORD = 0x08;      // u32: reference count (REF_COUNT_MASK) plus flag bits
constexpr uint32_t REF_COUNT_MASK = 0x1ffffff, REF_OWNER = 0x20000000, REF_ALIVE = 0x80000000u;
constexpr size_t UNIT_NAME_ID = 0x0c;      // u32 string id of the unit's name (FN_UNIT_NAME, FN_UNIT_NAME_TOKEN)
constexpr size_t DESC_CREATE = 0x08;       // unit descriptor: unit *create(unit_system *)
constexpr size_t DESC_PARENT = 0x18;       // unit descriptor: the parent class's descriptor
// prism::string_dyn_t {vtable, char *data, u32 len}; vfunc +0x10(n) reserves.
constexpr size_t STR_DATA = 0x08, STR_LEN = 0x10, V_STR_RESERVE = 0x10;
// prism::array_dyn_t<owner_ptr<T>> {vtable, T **data, u64 size}; vfunc +0x18(n) grows.
constexpr size_t ARR_DATA = 0x08, ARR_SIZE = 0x10, V_ARR_GROW = 0x18;

// Globals
constexpr uint64_t GAME_CTRL_PTR = 0x1436b8d70;   // game_ctrl* (null until a profile is loaded)
constexpr uint64_t UNIT_SYSTEMS = 0x143688eb8;    // array of unit_system*
constexpr uint64_t UNIT_SYSTEM_IDX = 0x14273c848; // u32 default index, 4 = none
constexpr uint64_t FRAME_US = 0x143680b48;        // u64 length of the last frame in µs
constexpr uint64_t BUILD_HASH = 0x142256940;      // char[12] git hash of the game build
// Functions
constexpr uint64_t FN_UNIT_FREE = 0x1400fd290;       // (unit*) when refcount hits 0
constexpr uint64_t FN_CTRL_ADD_VEHICLE = 0x140473e70; // (game_ctrl*, veh*)
constexpr uint64_t FN_CTRL_REMOVE_VEHICLE = 0x140473f10;
constexpr uint64_t FN_VEH_PRE_ADD = 0x140870520;      // (veh*) before world add
constexpr uint64_t FN_BODY_GROUP = 0x141686250;       // (rigid_body*, BODY_GROUP_ID)
constexpr uint64_t FN_POSE_STEERING = 0x14085dd10;    // (steer helper*, f32 steer, u8 is_truck): poses the steering animation
constexpr uint64_t FN_RET_FALSE = 0x1400f1d30;        // xor al, al; ret: as a console variable's callback it refuses every change
constexpr uint64_t FN_CVAR_INT = 0x1401cd100;         // int (cvar*): a console variable's integer value
// Generic unit clone (docs/03 "Generic clone"): clone = vcall(u, V_UNIT_CLONE)(u), deep-copies owner_ptr children (accessories),
// lands in the source's unit system with refcount 0 (addref it). For `vehicle` the slot holds FN_VEHICLE_CLONE (vtable VT_VEHICLE,
// static RE: `retool.py xp 0x8499b0` -> vtable slot 0x1422c4b78).
constexpr size_t V_DESTROY = 0x00;  // MSVC deleting destructor (arg 1 = free the memory), on any polymorphic game object
constexpr size_t V_UNIT_RELEASE = 0x08, V_UNIT_CLONE = 0x10, V_UNIT_DESC = 0x28;
constexpr uint64_t VT_VEHICLE = 0x1422c4b68;
constexpr uint64_t FN_VEHICLE_CLONE = 0x1408499b0;
// Unit descriptors
constexpr uint64_t DESC_VEHICLE = 0x141e1c370;
constexpr uint64_t DESC_PHYSICS_VEHICLE = 0x141e22410;
constexpr uint64_t DESC_PHYSICS_VEHICLE_BASE = 0x141e18320, DESC_PHYSICS_TRAILER_BASE = 0x141e1a1e0;  // physics_vehicle / physics_trailer
// game_physics_vehicle vtable slots
constexpr size_t V_SET_DATA = 0x60, V_PUMP = 0x68, V_IS_LOADED = 0x78, V_FINALIZE = 0x80, V_UPDATE = 0xa8,
                 V_GET_PLACEMENT = 0xe8, V_CHASSIS_PLACEMENT = 0xf8, V_SET_PLACEMENT = 0x110, V_SHADOW = 0x158, V_DRAW = 0x300;
constexpr uint32_t TRUCK_LOAD_FLAGS = 0x401;  // set_data / finalize flags for a truck
// Fields
constexpr size_t CTRL_LOCAL_SLOT = 0x31b0;
constexpr actor_off SLOT_TRUCK{0x18};
constexpr vs_off VEH_DEF{0x1f8}, VEH_CHASSIS{0x30}, VEH_LOAD_STATE{0xc70};
constexpr pv_off VEH_CABIN{0x1278};
constexpr vs_off VEH_LAMPS{0x2a0};           // u32 lamp/flag word, synced as-is (docs/05 "Light and horn bits")
constexpr uint32_t LAMP_UPDATE = 0x200u;     // in VEH_LAMPS: the receiver's own update bit, never synced (docs/03)
constexpr uint32_t LAMP_BLINK_LEFT = 0x40u, LAMP_BLINK_RIGHT = 0x80u;  // blinker lamps: lit/unlit with the blink phase
constexpr vs_off VEH_STEER{0x690};           // f32 steering, -1..1 (applied by FN_POSE_STEERING)
constexpr vs_off VEH_STEER_HELPER{0x698};    // animation helper that poses the steering
constexpr vs_off VEH_LIGHT_HELPER{0x6a0};    // light helper; +0x3c = beacon/light byte
constexpr vs_off VEH_WHEELS{0x150};          // -> wheel state (WHEELS_*)
constexpr vs_off VEH_SPIN_DIVISOR{0x238};    // f32 divisor in the wheel spin formula
constexpr vs_off VEH_PRE_ADD_BYTE{0x25b};    // u8 cleared right before game_ctrl_add_vehicle (meaning unknown)
// wheel state: per-wheel spin speeds and rotation angles (docs/03 "Wheels")
constexpr wheels_off WHEELS_ANGLE_SCALE{0x20}, WHEELS_SPIN{0x170}, WHEELS_SPIN_COUNT{0x178}, WHEELS_ANGLE{0x308},
    WHEELS_ANGLE_COUNT{0x310};
// core_vehicle definitions (`vehicle`, `trailer`)
constexpr size_t DEF_ACCESSORIES = 0x10, DEF_PLATE = 0x70, DEF_WHEEL_RADII = 0x120, DEF_WHEEL_RADII_COUNT = 0x128;
// rigid bodies: per-body steps after a load (docs/03 step 3); what the two vfuncs do is unknown
constexpr size_t V_BODY_INIT_190 = 0x190, V_BODY_INIT_1C0 = 0x1c0, BODY_SHAPES = 0x10, BODY_SHAPE_COUNT = 0x18;
constexpr size_t V_SHAPE_INIT = 0x48, V_SHAPE_ENABLE = 0x08, V_SHAPE_DISABLE = 0x10;
constexpr uint32_t BODY_GROUP_ID = 0x1e;
// camera: CAM_EXTERIOR is forced to 1 around drawing a remote vehicle
constexpr size_t CTRL_CAMERA = 0x960, CAM_EXTERIOR = 0x10;

// Trailers (docs/03 "Trailers"). `trailer` definition unit: clone slot +0x10 = FN_TRAILER_CLONE (vtable VT_TRAILER, slot at
// 0x1422c9d40); `slave_trailer` owner_ptr at +0x1b8 (deep-cloned). In-world `game_trailer_actor`: vtable VT_TRAILER_ACTOR, same
// load/finalize/update/placement/draw/shadow slots as the truck, plus +0x328 set_attached(bool) (brace_on/brace_off parts, legs).
constexpr uint64_t DESC_TRAILER = 0x141e1ce30, VT_TRAILER = 0x1422c9d30, FN_TRAILER_CLONE = 0x140881bd0;
constexpr uint64_t DESC_TRAILER_ACTOR = 0x141e18250, VT_TRAILER_ACTOR = 0x142288758;
constexpr size_t V_TRL_SET_ATTACHED = 0x328;
constexpr uint32_t TRL_LOAD_FLAGS = 0x40a;  // truck uses 0x401; bit 0x1000 would mark a slave
constexpr vs_off TRL_PHYS_DATA{0x200},      // -> physics data; +0x740 float3 = the trailer's own hook (kingpin), model coords
    TRL_JOINT{0xfb8},                       // coupling joint (non-null while coupled)
    TRL_MASTER{0x1058},                     // vehicle this trailer is coupled to
    TRL_NEXT{0x1060},                       // next trailer in the chain (slave)
    TRL_DYN_CARGO{0x12b0};                  // dynamic-cargo object; deleted on remote trailers
constexpr size_t PHYS_KINGPIN = 0x740,
    DEF_SLAVE_TRAILER = 0x1b8,
    TRL_DEF_LINK = 0x1a0,                   // trailer def: `trailer_definition` volatile_link_ptr
    CTRL_TRAILER_DEFS = 0x438;              // game_ctrl: array data (+0x438) / size (+0x440) of trailer_def units; we link entry 0
constexpr actor_off SLOT_TRAILER{0xc8};  // game_ctrl+0x31b0 -> +0xc8: the player's trailer (drawn/shadowed with the truck)

// Accessories (docs/03 "Building a definition from data_paths"). vehicle_accessory: +0x10 string data_path, +0x38 cached link to
// its accessory data unit. Slot +0x68 accept(data) decides which data class an accessory class takes; FN_ACC_GET_DATA resolves
// data_path through the game's path cache (loads the SII on a miss, null if missing or not accepted).
constexpr uint64_t DESC_VEH_ACC = 0x141e1f200, DESC_ADDON_ACC = 0x141e1f1b0, DESC_PAINT_ACC = 0x141e1f4e0,
                   DESC_WHEEL_ACC = 0x141e20870;
constexpr uint64_t VT_VEH_ACC = 0x1422d7a50, VT_ADDON_ACC = 0x1422d7988, VT_PAINT_ACC = 0x1422d82b8, VT_WHEEL_ACC = 0x1422e79c8;
constexpr uint64_t DESC_CARGO_ACC = 0x141e21c80, VT_CARGO_ACC = 0x1422ee018, DESC_CARGO_DATA = 0x141e26680;
constexpr uint64_t FN_FIND_UNIT = 0x14012b850;  // unit* (const char* const* name), e.g. "cargo.moving_cont"; null if unknown
constexpr uint64_t FN_UNIT_NAME = 0x14012bbd0;  // (string*, u32 name id (unit+0xc), unit*): full dotted name
constexpr uint64_t DESC_ACC_DATA = 0x141e1f420, DESC_ADDON_DATA = 0x141e20820, DESC_PAINT_DATA = 0x141e207c0,
                   DESC_WHEEL_DATA = 0x141e206d0, DESC_RIM_DATA = 0x141e20720;
// accessory_truck_data (0x400 B): the remote vehicle code finds it in the rv's accessory list (0x1406681b0) and reads its
// driver_animation (+0x308 string) without a null check, so an rv needs one (docs/09 phase 1 step 3).
constexpr uint64_t DESC_TRUCK_DATA = 0x141e1ffc0;
constexpr uint64_t DESC_CHASSIS_DATA = 0x141e18650;  // accessory_chassis_data (0x7c8 B; same layout in 1.61.3.1 and .18)
constexpr uint64_t FN_ACC_GET_DATA = 0x140904f70;   // unit* (vehicle_accessory*)
constexpr uint64_t FN_UNIT_NAME_TOKEN = 0x14012be90; // u64* (u64* out, u32 name id (unit+0xc), unit*): last token of the name
constexpr uint64_t FN_VEH_ADD_ACC = 0x140667e10;     // bool (core_vehicle*, unit** acc): skips duplicates, takes its own ref
constexpr uint64_t FN_ACC_ARRAY_REMOVE = 0x140673990;  // (owner_ptr array*, unit*** iterator): remove + release, shifts the rest
constexpr size_t DEF_ACTIVE_ACCS = 0x38;  // core_vehicle: -> the accessory array in use (usually def+0x10)
constexpr size_t ACC_PATH = 0x10, ACC_DATA = 0x38, WHEEL_OFFSET = 0x40, PAINT_COLORS = 0x40;  // paint: 6 x float3
// vehicle_cargo_accessory (the trailer's load, docs/04 ";k="): cargo_data volatile_link_ptr, then the fields ";s= m= h= u= n= d="
constexpr size_t CARGO_DATA = 0x40, CARGO_SEED = 0x48, CARGO_METHODS = 0x50 /* u32[3] */, CARGO_HOOK = 0x5c /* f32[3] */,
                 CARGO_UNITS = 0x68, CARGO_MODELS = 0x6c, CARGO_DIMS = 0x70 /* f32[3] */;

inline void *game_ctrl() { return *(void **)game_addr(GAME_CTRL_PTR); }
inline void *local_truck() {
    void *ctrl = game_ctrl();
    void *slot = ctrl ? field<void *>(ctrl, CTRL_LOCAL_SLOT) : nullptr;
    return slot ? field<void *>(slot, SLOT_TRUCK) : nullptr;
}
inline void *local_trailer() {
    void *ctrl = game_ctrl();
    void *slot = ctrl ? field<void *>(ctrl, CTRL_LOCAL_SLOT) : nullptr;
    return slot ? field<void *>(slot, SLOT_TRAILER) : nullptr;
}
inline void *unit_system() {
    uint32_t index = *(uint32_t *)game_addr(UNIT_SYSTEM_IDX);
    return index == 4 ? nullptr : *(void **)(game_addr(UNIT_SYSTEMS) + 8ull * index);
}
inline void *create_unit(uint64_t desc) {
    void *system = unit_system();
    if (!system) return nullptr;
    auto create = *(void *(**)(void *))(game_addr(desc) + DESC_CREATE);
    return create(system);
}
// Same as create_unit, for a descriptor pointer read at runtime (e.g. from vcall(unit, +0x28)).
inline void *create_unit_rt(void *desc) {
    void *system = unit_system();
    if (!system || !desc) return nullptr;
    auto create = *(void *(**)(void *))((uint8_t *)desc + DESC_CREATE);
    return create(system);
}
inline void *unit_desc(void *unit) { return vcall<void *>(unit, V_UNIT_DESC); }
// Walk the descriptor's parent chain, like the game's is_kind_of.
inline bool desc_is(void *desc, uint64_t want) {
    for (int depth = 0; desc && depth < 16; desc = *(void **)((uint8_t *)desc + DESC_PARENT), depth++)
        if (desc == (void *)game_addr(want)) return true;
    return false;
}
inline const char *desc_name(void *desc) {
    if (!desc || IsBadReadPtr(desc, 8)) return "?";
    void *name_ref = *(void **)desc;
    if (!name_ref || IsBadReadPtr(name_ref, 8)) return "?";
    const char *name = *(const char **)name_ref;
    return (name && !IsBadReadPtr(name, 1)) ? name : "?";
}

inline const char *str_get(void *str) {
    const char *data = field<const char *>(str, STR_DATA);
    return data ? data : "";
}
inline void str_set(void *str, const char *value) {
    uint32_t len = (uint32_t)strlen(value);
    vcall<uint64_t>(str, V_STR_RESERVE, (uint64_t)len + 1);
    char *data = field<char *>(str, STR_DATA);
    memcpy(data, value, len + 1);
    field<uint32_t>(str, STR_LEN) = len;
}
inline uint64_t arr_size(void *arr) { return field<uint64_t>(arr, ARR_SIZE); }
inline void *arr_get(void *arr, uint64_t i) { return field<void **>(arr, ARR_DATA)[i]; }

inline void addref(void *unit, bool owner = true) {
    if (owner) InterlockedOr((volatile LONG *)((uint8_t *)unit + UNIT_REFWORD), REF_OWNER);
    InterlockedIncrement((volatile LONG *)((uint8_t *)unit + UNIT_REFWORD));
}
inline void release(void *unit) {
    vcall<void>(unit, V_UNIT_RELEASE);
    if ((InterlockedDecrement((volatile LONG *)((uint8_t *)unit + UNIT_REFWORD)) & REF_COUNT_MASK) == 0)
        ((void (*)(void *))game_addr(FN_UNIT_FREE))(unit);  // (not game_fn: keeps the inlining as it was measured)
}
// Drop a plain (non-owner) reference: decrement only. vtable +0x08 is NOT a harmless pre-release hook: on an accessory
// (0x140904df0) it tears the unit down (drops the data link, clears attributes and the alive bit 31). The game calls it only when
// an owner lets go (release() above); calling it for a temporary ref gutted accessories still in a list (in-game 2026-10-11:
// "Truck data is missing!", fallback Volvo).
inline void release_plain(void *unit) {
    if ((InterlockedDecrement((volatile LONG *)((uint8_t *)unit + UNIT_REFWORD)) & REF_COUNT_MASK) == 0)
        ((void (*)(void *))game_addr(FN_UNIT_FREE))(unit);  // (not game_fn: keeps the inlining as it was measured)
}
inline void arr_push(void *arr, void *unit) {
    uint64_t size = arr_size(arr);
    vcall<void>(arr, V_ARR_GROW, size + 1);
    addref(unit);
    field<void **>(arr, ARR_DATA)[size] = unit;
    field<uint64_t>(arr, ARR_SIZE) = size + 1;
}
inline double world_x(const placement_t &p) { return p.sx * 512.0 + p.x; }
inline double world_z(const placement_t &p) { return p.sz * 512.0 + p.z; }
// Guarded reads of game memory (SEH): false instead of a crash when addr isn't readable. For exploring and for pointers
// the game may have freed. MSVC doesn't inline a function with __try, so each stays one call.
inline bool peek_u64(uintptr_t addr, uint64_t *out) {
    __try {
        *out = *(volatile uint64_t *)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
inline bool peek_u8(uintptr_t addr, uint8_t *out) {
    __try {
        *out = *(volatile uint8_t *)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace game

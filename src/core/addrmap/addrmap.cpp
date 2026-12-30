// Per-build game VA tables (addrmap.h).
#include <windows.h>
#include <string.h>
#include "addrmap.h"

namespace game {

static const uint64_t k_map_1_61_3_18[][2] = {
#include "1_61_3_18.inc"
};
// ATS 1.62.2.2 (7173c707daa0, Steam build 26761334): many functions changed; rows checked by hand in 1_62_2_2.manual.txt.
static const uint64_t k_map_1_62_2_2[][2] = {
#include "1_62_2_2.inc"
};
// ATS 1.62.3.2 (25ba9cb527ff, Steam build 27377655), a hotfix of 1.62.2.2: 1_62_2_2.inc composed with a 1.62.2.2 -> 1.62.3.2
// remap (tools/re/composemap.py; every row by code signature or unanimous data xrefs), hand rows in 1_62_3_2.manual.txt.
static const uint64_t k_map_1_62_3_2[][2] = {
#include "1_62_3_2.inc"
};
// ETS2 (eurotrucks2.exe) 1.61.1.9: the same engine commit as ATS 1.61.3.18 (hash 05126873bfae, kept at its own VA).
static const uint64_t k_map_ets2_1_61_1_9[][2] = {
#include "ets2_1_61_1_9.inc"
};
// ETS2 1.62.4.2 (Steam build 27379130): the same engine commit as ATS 1.62.3.2 (25ba9cb527ff). 1_62_3_2.inc composed with an
// ATS 1.62.3.2 -> ETS2 1.62.4.2 remap, hash row in ets2_1_62_4_2.manual.txt.
static const uint64_t k_map_ets2_1_62_4_2[][2] = {
#include "ets2_1_62_4_2.inc"
};

// vehicle_shared grew 0xfb0 -> 0xfd8: a new 0x28-byte array at 0x690 (the constructor 0x14085eac0; every subclass field
// after it moved by the same amount, checked with tools/re/fndiff.py on the physics_vehicle and physics_trailer constructors).
// ETS2 1.61.1.9: its vehicle_shared constructor (0x14085d950) is instruction for instruction ATS 1.61.3.18's (fndiff.py 849/849).
static const shift_row k_shift_1_61_3_18[] = {{S_VS, 0x690, 0x28}, {S_PV, 0x690, 0x28}};
static const shift_row k_shift_ets2_1_61_1_9[] = {{S_VS, 0x690, 0x28}, {S_PV, 0x690, 0x28}};

// 1.62.2.2 (runs of equal delta, 1.61.3.1 offsets):
// - vehicle_shared ctor 0x14085eac0: [..0x688] +0, [0x690..0xc38] +0x28 (the .18 array), [0xc50] +0x18, [0xc70] +0,
//   [0xc80..0xfa8] -8 (0xfb0 -> 0xfa8); physics_trailer's own fields -8 (game_trailer_actor vtable methods: TRL_* -8);
//   physics_vehicle's own fields did not move (structdiff ctor 0x14063f800: unchanged up to 0x1580), so S_PV adds +8 at 0xfb0.
// - game_actor ctor 0x1405d5550 (494 operands): [..0x234] +0, [0x23c] +8, [0x248..0x264] +4, [0x268..0x418] +8,
//   [0x424..0x468] +0xc, [0x470..0x1eb98] +8, then +0x18 (0x1ed10 -> 0x1ed28).
// - remote_vehicle_base ctor 0x1409d27a0: [..0x230] +0, [0x238..] +0x10; remote_vehicle's own (ctor 0x140b222e0):
//   [0x268..0x278] +0x10, [0x288..0x29c] +0x18, [0x2a8..] +0x10; remote_trailer +0x278 -> +0x288.
// - traffic_u (game_traffic ctor 0x14062bf70): [..0x110] +0, [0x118..] +8. AI car (ctor 0x1409216e0 + its vtable's
//   methods): [..0x420] +0, [0x428..0x590] +8. Route planner (0x1404fc3a0): +0x10 from 0x1a8. game_ctrl ctor 0x1404ce460:
//   [..0x4128] +0, [0x4710..] +0x18.
static const shift_row k_shift_1_62_2_2[] = {
    {S_VS, 0x690, 0x28}, {S_VS, 0xc40, -0x10}, {S_VS, 0xc58, -0x18}, {S_VS, 0xc78, -0x8},
    {S_PV, 0x690, 0x28}, {S_PV, 0xc40, -0x10}, {S_PV, 0xc58, -0x18}, {S_PV, 0xc78, -0x8}, {S_PV, 0xfb0, 0x8},
    {S_ACTOR, 0x238, 0x8}, {S_ACTOR, 0x248, -0x4}, {S_ACTOR, 0x268, 0x4}, {S_ACTOR, 0x41c, 0x4}, {S_ACTOR, 0x46c, -0x4},
    {S_ACTOR, 0x1eb98, 0x10},
    {S_RV, 0x238, 0x10}, {S_RV, 0x288, 0x8}, {S_RV, 0x2a8, -0x8},
    {S_RVT, 0x238, 0x10},
    {S_TRAFFIC, 0x118, 0x8},
    {S_CAR, 0x428, 0x8},
    {S_RP, 0x1a8, 0x10},
    {S_CTRL, 0x4130, 0x18},
    // wheel state: in game (peek truck+0x150, 2026-12-12) the spin array_t is unchanged ({vtable +0x168, data +0x170, count
    // +0x178}) but the angle array moved +8 (vtable +0x308, data +0x310, count +0x318); 8 bytes inserted in 0x180..0x300.
    {S_WHEELS, 0x300, 0x8},
    // vehicle: [..0x1b4] +0, fuel_relative 0x1b8 -> 0x1c0 (gunit.py -a, all three 1.62 exes)
    {S_VDEF, 0x1b8, 0x8},
};

// 1.62.3.2: struct layouts as 1.62.2.2 (offcheck.py verdicts identical for every source constant; unitdiff.py: only the bus
// job classes changed, which the client does not use), so it shares k_shift_1_62_2_2.
// ETS2 1.62.4.2: as ATS 1.62.3.2 (unitdiff.py: 1311/1311 classes the same; pairdiff.py: no struct offset differs), same rows.

static const build_t k_builds[] = {
    {games::ATS, "1.61.3.1", "da49adfbbbdb", 0x142256940, nullptr, 0, nullptr, 0},
    {games::ATS, "1.61.3.18", "05126873bfae", 0x1422589b0, k_map_1_61_3_18, sizeof k_map_1_61_3_18 / sizeof k_map_1_61_3_18[0],
     k_shift_1_61_3_18, sizeof k_shift_1_61_3_18 / sizeof k_shift_1_61_3_18[0]},
    {games::ATS, "1.62.2.2", "7173c707daa0", 0x1422a75e0, k_map_1_62_2_2, sizeof k_map_1_62_2_2 / sizeof k_map_1_62_2_2[0],
     k_shift_1_62_2_2, sizeof k_shift_1_62_2_2 / sizeof k_shift_1_62_2_2[0]},
    {games::ATS, "1.62.3.2", "25ba9cb527ff", 0x1422a9690, k_map_1_62_3_2, sizeof k_map_1_62_3_2 / sizeof k_map_1_62_3_2[0],
     k_shift_1_62_2_2, sizeof k_shift_1_62_2_2 / sizeof k_shift_1_62_2_2[0]},
    {games::ETS2, "1.61.1.9", "05126873bfae", 0x142256638, k_map_ets2_1_61_1_9,
     sizeof k_map_ets2_1_61_1_9 / sizeof k_map_ets2_1_61_1_9[0], k_shift_ets2_1_61_1_9,
     sizeof k_shift_ets2_1_61_1_9 / sizeof k_shift_ets2_1_61_1_9[0]},
    {games::ETS2, "1.62.4.2", "25ba9cb527ff", 0x1422a83b8, k_map_ets2_1_62_4_2,
     sizeof k_map_ets2_1_62_4_2 / sizeof k_map_ets2_1_62_4_2[0], k_shift_1_62_2_2, sizeof k_shift_1_62_2_2 / sizeof k_shift_1_62_2_2[0]},
};

const uint64_t (*g_va_map)[2];
size_t g_va_map_count;
const shift_row *g_shift[S_COUNT];
uint8_t g_shift_count[S_COUNT];
void (*g_addr_log)(const char *fmt, ...);
static const build_t *g_build;

const build_t *known_builds(size_t *count) {
    *count = sizeof k_builds / sizeof k_builds[0];
    return k_builds;
}

const build_t *detect_build(uintptr_t module_base) {
    g_build = nullptr;
    g_va_map = nullptr;
    g_va_map_count = 0;
    for (int s = 0; s < S_COUNT; s++) g_shift[s] = nullptr, g_shift_count[s] = 0;
    for (const build_t &b : k_builds) {
        if (b.game != games::running().id) continue;
        const char *hash = (const char *)(module_base + (uintptr_t)(b.hash_va - 0x140000000ull));
        if (!IsBadReadPtr(hash, 12) && !memcmp(hash, b.hash, 12)) {
            g_build = &b;
            g_va_map_count = b.count;
            g_va_map = b.map;
            for (size_t i = 0; i < b.shift_count; i++) {  // rows are sorted by (s, at): each family is one run
                const shift_row &r = b.shifts[i];
                if (!g_shift[r.s]) g_shift[r.s] = &r;
                g_shift_count[r.s]++;
            }
            break;
        }
    }
    return g_build;
}

const build_t *current_build() { return g_build; }

// Exact entry, else (an address computed from a listed one, e.g. an array element) the nearest entry below within 4 KB plus
// the same offset. Misses are logged (rate-limited): a VA in new code that the table lacks means re-running remap.py.
uint64_t map_va_slow(uint64_t va) {
    size_t lo = 0, hi = g_va_map_count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (g_va_map[mid][0] <= va) lo = mid + 1;
        else hi = mid;
    }
    if (lo && g_va_map[lo - 1][0] == va) return g_va_map[lo - 1][1];
    static volatile LONG misses;
    bool close = lo && va - g_va_map[lo - 1][0] < 0x1000;
    if (InterlockedIncrement(&misses) <= 20 && g_addr_log)
        g_addr_log("[core] addrmap: VA 0x%llx is not in the %s table; %s", (unsigned long long)va, g_build ? g_build->version : "?",
                   close ? "using the entry below it plus the offset" : "NO entry near it (re-run tools/re/remap.py)");
    if (close) return g_va_map[lo - 1][1] + (va - g_va_map[lo - 1][0]);
    return va;
}

}  // namespace game

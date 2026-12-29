// Spawn suppression for non-owners (docs/09 phased plan, "Spawn suppression"): with the server's traffic `local`, every player runs
// the game's own traffic and the traffic owner also sends its cars, which the others draw (traffic_recv.cpp). Without this a
// non-owner near the owner sees the owner's cars plus its own on top. The game's spawn gate 0x140569fa0 (1.61.3.18 0x14056a050)
// builds the spot's placement_t at [rbp-0x20], then checks for a convoy session at GATE_SITE:
//     mov rax, [rip+wc]; test rax, rax; je no_session; movzx eax, byte [rax+0xb]; ...   (16 bytes)
// and only in a session runs the convoy rules (remote players near the spot 0x1408e1f00, pending remote spawn 0x1408e23d0),
// refusing at GATE_REFUSE (`mov edi, 1` = try later). Both paths reach those points after function calls, so no volatile
// register is live there. We overwrite the 16 bytes with a jump to a stub that calls gate_refuse(traffic = r13, spot =
// rbp-0x20, flags = r14d); true -> GATE_REFUSE, else the original 16 bytes (RIP load made absolute) and back.
// Rule, single owner (server --traffic local; non-owner, joined, owner known): refuse a spot within g_range m of the owner (its
// cars live there: the game spawns them up to 600 m ahead and despawns at 800 m), or within NEAR_CAR m of a received car.
// Rule, --traffic shared (every player sends its own cars): convoy's 0x1408e1f00 (1.61.3.1, docs/09 "Authority") against every
// remote player P: (1) the spot is in P's zone, ZONE_AHEAD m inside P's forward cone (cos >= 0.5) or ZONE_AROUND m otherwise:
// refuse; (2) outside it, but P is no farther from the spot than we are + CLOSE_MARGIN m and P's car count is known: the one
// with fewer cars (in steps of 10) spawns, on a tie the lower id; plus the NEAR_CAR rule. `traffic suppress on|off|<m>`.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "traffic.h"
#include "../core_internal.h"

using namespace game;

constexpr uint64_t GATE_SITE = 0x14056b26e, GATE_REFUSE = 0x14056b312;  // 1.61.3.1 (addrmap: .18 0x14056b31e / 0x14056b3c2)
constexpr size_t SITE_LEN = 16;
// 48 8B 05 <disp32>  48 85 C0  74 <rel8>  0F B6 40 0B
static const uint8_t SITE_HEAD[] = {0x48, 0x8b, 0x05}, SITE_MID[] = {0x48, 0x85, 0xc0, 0x74}, SITE_TAIL[] = {0x0f, 0xb6, 0x40, 0x0b};
constexpr double NEAR_CAR = 30;
constexpr double ZONE_AHEAD = 350, ZONE_AROUND = 200, ZONE_COS = 0.5, CLOSE_MARGIN = 25;
constexpr int MAX_PLAYERS_SEEN = 64;
constexpr uint64_t TRAFFIC_MGR_PTR = 0x1436b8dc0;  // 1.61.3.1 (addrmap translates)
constexpr traffic_off MGR_OWN_COUNT{0x100};

static bool g_on = true;
static double g_range = 800;
static double g_now;
static uint64_t g_refused_owner, g_refused_car, g_allowed, g_refused_zone, g_refused_count;
// This frame's view for the shared rule (the gate runs many times per frame): us, every remote player with a pose
struct gate_player {
    uint16_t id;
    double x, z, fx, fz;  // position, forward (x/z, unit)
    int cars;             // its own AI car count (TRAFFIC_STATE), -1 = unknown (older client, or not sending to us)
};
static gate_player g_players[MAX_PLAYERS_SEEN];
static int g_player_count;
static bool g_shared, g_have_me;
static double g_me_x, g_me_z;
static int g_my_cars;
static uint8_t *g_site, *g_stub;
static uint8_t g_saved[SITE_LEN];
static bool g_tried;

static bool shared_refuse(double x, double z) {
    uint16_t me = net::my_id();
    double my_dist = g_have_me ? sqrt((x - g_me_x) * (x - g_me_x) + (z - g_me_z) * (z - g_me_z)) : 1e18;
    for (int i = 0; i < g_player_count; i++) {
        const gate_player &p = g_players[i];
        double dx = x - p.x, dz = z - p.z, dist = sqrt(dx * dx + dz * dz);
        double cosine = dist > 1 ? (dx * p.fx + dz * p.fz) / dist : 1;
        if (dist < (cosine >= ZONE_COS ? ZONE_AHEAD : ZONE_AROUND)) {
            g_refused_zone++;
            return true;
        }
        if (p.cars < 0 || dist > my_dist + CLOSE_MARGIN) continue;
        int theirs = p.cars / 10, mine = g_my_cars / 10;
        if (theirs < mine || (theirs == mine && p.id < me)) {
            g_refused_count++;
            return true;
        }
    }
    return false;
}
static bool __cdecl gate_refuse(void *, const placement_t *spot, int) {
    __try {
        if (!g_on || !net::my_id()) return false;
        if (g_shared) {
            double x = world_x(*spot), z = world_z(*spot);
            if (shared_refuse(x, z)) return true;
            if (traffic_recv_near(x, z, NEAR_CAR)) {
                g_refused_car++;
                return true;
            }
            g_allowed++;
            return false;
        }
        uint16_t owner = net::traffic_owner();
        if (!owner || owner == net::my_id()) return false;
        double x = world_x(*spot), z = world_z(*spot);
        net::pose pose;
        if (net::sample(owner, g_now, &pose)) {
            double dx = x - pose.pos[0], dz = z - pose.pos[2];
            if (dx * dx + dz * dz < g_range * g_range) {
                g_refused_owner++;
                return true;
            }
        }
        if (traffic_recv_near(x, z, NEAR_CAR)) {
            g_refused_car++;
            return true;
        }
        g_allowed++;
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static uint8_t *put(uint8_t *at, const void *bytes, size_t n) {
    memcpy(at, bytes, n);
    return at + n;
}
static uint8_t *put_absjmp(uint8_t *at, const void *to) {  // jmp [rip+0]; dq to
    static const uint8_t op[] = {0xff, 0x25, 0, 0, 0, 0};
    at = put(at, op, sizeof op);
    uint64_t a = (uint64_t)to;
    return put(at, &a, 8);
}
static bool install() {
    uint8_t *site = game_addr(GATE_SITE);
    if (memcmp(site, SITE_HEAD, 3) || memcmp(site + 7, SITE_MID, 4) || memcmp(site + 12, SITE_TAIL, 4)) return false;
    uint8_t *global = site + 7 + *(int32_t *)(site + 3);  // the RIP-relative load's target
    uint8_t *no_session = site + 12 + (int8_t)site[11];
    uint8_t *stub = (uint8_t *)VirtualAlloc(nullptr, 128, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!stub) return false;
    uint8_t *p = stub;
    static const uint8_t call_head[] = {
        0x48, 0x83, 0xec, 0x20,        // sub rsp, 0x20 (rsp is 16-aligned in the gate's body)
        0x4c, 0x89, 0xe9,              // mov rcx, r13 (traffic)
        0x48, 0x8d, 0x55, 0xe0,        // lea rdx, [rbp-0x20] (spot)
        0x45, 0x89, 0xf0,              // mov r8d, r14d (flags)
        0x48, 0xb8};                   // mov rax, imm64
    p = put(p, call_head, sizeof call_head);
    uint64_t fn = (uint64_t)&gate_refuse;
    p = put(p, &fn, 8);
    static const uint8_t call_tail[] = {
        0xff, 0xd0,                    // call rax
        0x48, 0x83, 0xc4, 0x20,        // add rsp, 0x20
        0x84, 0xc0,                    // test al, al
        0x74, 0x0e};                   // jz +14 (over the refuse jump)
    p = put(p, call_tail, sizeof call_tail);
    p = put_absjmp(p, game_addr(GATE_REFUSE));
    static const uint8_t orig_head[] = {0x48, 0xb8};  // mov rax, imm64 (&global)
    p = put(p, orig_head, sizeof orig_head);
    uint64_t g = (uint64_t)global;
    p = put(p, &g, 8);
    static const uint8_t orig_mid[] = {
        0x48, 0x8b, 0x00,              // mov rax, [rax]
        0x48, 0x85, 0xc0,              // test rax, rax
        0x75, 0x0e};                   // jnz +14 (over the no-session jump)
    p = put(p, orig_mid, sizeof orig_mid);
    p = put_absjmp(p, no_session);
    p = put(p, SITE_TAIL, sizeof SITE_TAIL);  // movzx eax, byte [rax+0xb]
    p = put_absjmp(p, site + SITE_LEN);
    FlushInstructionCache(GetCurrentProcess(), stub, p - stub);

    DWORD old;
    if (!VirtualProtect(site, SITE_LEN, PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    memcpy(g_saved, site, SITE_LEN);
    uint8_t patch[SITE_LEN];
    put_absjmp(patch, stub);
    patch[14] = patch[15] = 0xcc;  // never executed
    memcpy(site, patch, SITE_LEN);
    VirtualProtect(site, SITE_LEN, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, SITE_LEN);
    g_site = site;
    g_stub = stub;
    return true;
}

static int own_car_count() {  // the traffic manager's own-car list size (docs/09 "Car fields")
    __try {
        uint8_t *mgr = *(uint8_t **)game_addr(TRAFFIC_MGR_PTR);
        return mgr ? (int)*(uint64_t *)(mgr + MGR_OWN_COUNT) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
static void refresh_players(const ot_state *s) {
    g_shared = net::traffic_shared();
    g_player_count = 0;
    if (!g_shared) return;
    g_have_me = true;
    g_me_x = s->x;
    g_me_z = s->z;
    g_my_cars = own_car_count();
    uint16_t ids[MAX_PLAYERS_SEEN];
    int n = net::remotes(ids, MAX_PLAYERS_SEEN);
    for (int i = 0; i < n; i++) {
        net::pose pose;
        if (!net::sample(ids[i], g_now, &pose)) continue;
        gate_player &p = g_players[g_player_count++];
        p.id = ids[i];
        p.x = pose.pos[0];
        p.z = pose.pos[2];
        quat_forward(from_world(pose.pos[0], pose.pos[1], pose.pos[2], pose.q[0], pose.q[1], pose.q[2], pose.q[3]), &p.fx, &p.fz);
        double len = sqrt(p.fx * p.fx + p.fz * p.fz);
        if (len > 1e-6) p.fx /= len, p.fz /= len;
        p.cars = net::traffic_sender_cars(ids[i], g_now);
    }
}
void traffic_gate_tick(const ot_state *s) {
    g_now = s->time_s;
    refresh_players(s);
    if (g_site || g_tried || !build_ok()) return;
    g_tried = true;
    bool ok = install();
    g_host->log("[traffic] spawn gate %s", ok ? "patched (non-owners don't spawn near the owner)" : "NOT patched (bytes differ)");
}
void traffic_gate_unhook() {  // game thread (nothing is inside the gate then)
    if (g_site) {
        DWORD old;
        VirtualProtect(g_site, SITE_LEN, PAGE_EXECUTE_READWRITE, &old);
        memcpy(g_site, g_saved, SITE_LEN);
        VirtualProtect(g_site, SITE_LEN, old, &old);
        FlushInstructionCache(GetCurrentProcess(), g_site, SITE_LEN);
        VirtualFree(g_stub, 0, MEM_RELEASE);
        g_site = g_stub = nullptr;
    }
    g_tried = false;
}
void traffic_gate_cmd(const char *args) {
    while (*args == ' ') args++;
    double m;
    if (!strcmp(args, "on") || !strcmp(args, "off")) g_on = !strcmp(args, "on");
    else if (sscanf(args, "%lf", &m) == 1 && m >= 0) g_range = m;
    if (g_shared)
        g_host->log("[traffic] suppress %s (shared): zone %.0f m ahead / %.0f m around each player, count tie-break, %.0f m of a received "
                    "car; refused %llu (zone) + %llu (fewer cars / lower id) + %llu (car), allowed %llu; our cars %d, %d player(s) seen; gate %s",
                    g_on ? "on" : "off", ZONE_AHEAD, ZONE_AROUND, NEAR_CAR, (unsigned long long)g_refused_zone,
                    (unsigned long long)g_refused_count, (unsigned long long)g_refused_car, (unsigned long long)g_allowed, g_my_cars,
                    g_player_count, g_site ? "patched" : "not patched");
    else
        g_host->log("[traffic] suppress %s: within %.0f m of the owner or %.0f m of a received car; refused %llu (owner) + %llu (car), "
                    "allowed %llu; gate %s", g_on ? "on" : "off", g_range, NEAR_CAR, (unsigned long long)g_refused_owner,
                    (unsigned long long)g_refused_car, (unsigned long long)g_allowed, g_site ? "patched" : "not patched");
}

// World teardown: despawn our game objects while the world they live in is still whole (docs/09 "World unload").
// Quitting to the main menu crashed the game (2026-10-19, 1.61.3.18 RVA 0x9768e7): a remote player's rv was destroyed by the
// game_ctrl destructor (0x1404714b0 -> rv vt+0x08 0x140b22d10 -> 0x140b22ee0 -> model release 0x140976790), after the traffic
// manager was already gone; the chassis model's build took a slot from the manager (model+0x258 = *(0x1436bade0) vt+0x60) and
// its release hands it back through that null pointer. Our rvs and AI cars exist without a convoy session, so nothing removes
// them before that. The traffic manager's teardown 0x14062d8d0 (1.61.3.18 0x14062db30; both world destructors that null the
// manager pointer call it first, 0x14062c150 / 0x1406b1850) is detoured: our objects go first, then the game's code runs.
#include <windows.h>
#include <stdio.h>

#include "props.h"
#include "traffic.h"
#include "../core_internal.h"
#include "../hook.h"

using namespace game;

constexpr uint64_t FN_TRAFFIC_TEARDOWN = 0x14062d8d0;
// mov rax, rsp; push rbx; sub rsp, 0x60; cmp byte ptr [rcx+0x3fd], 0 (position independent, same in 1.61.3.1 and .18)
static const uint8_t TEARDOWN_PROLOGUE[] = {0x48, 0x8b, 0xc4, 0x53, 0x48, 0x83, 0xec, 0x60, 0x80, 0xb9, 0xfd, 0x03, 0x00, 0x00, 0x00};
// 1.62.2.2: mov rax, rsp; push rbx; sub rsp, 0x60; mov [rax+8], rbp; mov rbx, rcx (also position independent)
static const uint8_t TEARDOWN_PROLOGUE_162[] = {0x48, 0x8b, 0xc4, 0x53, 0x48, 0x83, 0xec, 0x60, 0x48, 0x89, 0x68, 0x08, 0x48, 0x8b, 0xd9};
static inline_hook g_teardown_hook;
static void (*g_teardown_orig)(void *);
static bool g_teardown_tried;

// Closing the game (not quitting to the menu) can reach this with world_ctrl (WORLD_CTRL_PTR, 1.61.3.18 0x1436bae20) already
// null: the rv despawn's netobj remove (1.61.3.18 0x140b70000) unlinks the rv from rv_ctrl, then reads world_ctrl+0x2d0 and
// faulted there (2026-10-19 19:46, Bugs.md), leaving a half-released rv. Such an rv is left to the game instead, which then
// crashes on it (1.62.3.2 RVA 0x12ebc17, 3 of 3 quits with a remote player). So the rvs go earlier, see world_ctrl_detour.
static void despawn_ours_guarded() {
    __try {
        traffic_ai_shutdown();  // pool + test car: netobj vt+0x28 takes them off the manager's lists
    } __except (fault_filter(GetExceptionInformation())) {
        g_host->log("[core] teardown: fault while despawning our AI cars");
    }
    __try {
        for (int i = 0; i < RV_MAX; i++) {
            if (!g_rv_slots[i].netobj) continue;
            if (world_ctrl()) rv_despawn(i, "world teardown");
            else rv_forget(i, "world teardown: world_ctrl is already null");
        }
    } __except (fault_filter(GetExceptionInformation())) {
        g_host->log("[core] teardown: fault while despawning our rvs");
    }
    __try {
        props_world_teardown();
    } __except (fault_filter(GetExceptionInformation())) {
        g_host->log("[core] teardown: fault while removing our props");
    }
}
// Closing the game destroys world_ctrl first (1.62.3.2: app shutdown 0x409b60 -> its vtable slot 0, 0x1628250), then game_ctrl
// with the traffic manager and the rvs. Slot 0 is patched in the live object's vtable, so it needs no per-build address.
static void **g_wc_slot;
static void *(*g_wc_orig)(void *, unsigned);
static void *world_ctrl_detour(void *world, unsigned flags) {
    if (g_host && world == world_ctrl()) {
        g_host->log("[core] teardown: the game is closing; despawning our rvs first");
        __try {
            for (int i = 0; i < RV_MAX; i++)
                if (g_rv_slots[i].netobj) rv_despawn(i, "game closing");
        } __except (fault_filter(GetExceptionInformation())) {
            g_host->log("[core] teardown: fault while despawning our rvs at close");
        }
    }
    return g_wc_orig(world, flags);
}
static bool write_slot(void **slot, void *value) {
    DWORD old;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) return false;
    *slot = value;
    VirtualProtect(slot, sizeof *slot, old, &old);
    return true;
}
static void world_ctrl_hook_tick() {
    if (g_wc_slot || !world_ctrl()) return;
    void **slot = *(void ***)world_ctrl();
    g_wc_orig = (void *(*)(void *, unsigned))*slot;
    if (write_slot(slot, (void *)world_ctrl_detour)) g_wc_slot = slot;
    g_host->log("[core] world_ctrl close hook %s", g_wc_slot ? "installed" : "NOT installed (closing the game with remote players may crash)");
}

static void teardown_detour(void *traffic) {
    if (g_host) {
        g_host->log("[core] teardown: the traffic manager %p is going away; despawning our AI cars, rvs and props first", traffic);
        despawn_ours_guarded();
    }
    g_teardown_orig(traffic);
}

void teardown_hook_tick() {
    if (build_ok()) world_ctrl_hook_tick();
    if (g_teardown_hook.target || g_teardown_tried || !build_ok()) return;
    g_teardown_tried = true;
    void *tramp = g_teardown_hook.install(game_addr(FN_TRAFFIC_TEARDOWN), TEARDOWN_PROLOGUE, sizeof TEARDOWN_PROLOGUE, (void *)teardown_detour);
    if (!tramp)
        tramp = g_teardown_hook.install(game_addr(FN_TRAFFIC_TEARDOWN), TEARDOWN_PROLOGUE_162, sizeof TEARDOWN_PROLOGUE_162,
                                        (void *)teardown_detour);
    g_teardown_orig = (void (*)(void *))tramp;
    g_host->log("[core] teardown hook %s", tramp ? "installed" : "NOT installed (prologue differs: quitting with remote players may crash)");
}
void teardown_unhook() {
    if (g_wc_slot && *g_wc_slot == (void *)world_ctrl_detour) write_slot(g_wc_slot, (void *)g_wc_orig);
    g_wc_slot = nullptr;
    if (g_teardown_hook.target) g_teardown_hook.remove();
    g_teardown_tried = false;
}

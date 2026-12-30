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
// faulted there (2026-10-19 19:46, Bugs.md), leaving a half-released rv. Such an rv is left to the game instead.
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
static void teardown_detour(void *traffic) {
    if (g_host) {
        g_host->log("[core] teardown: the traffic manager %p is going away; despawning our AI cars, rvs and props first", traffic);
        despawn_ours_guarded();
    }
    g_teardown_orig(traffic);
}

void teardown_hook_tick() {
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
    if (g_teardown_hook.target) g_teardown_hook.remove();
    g_teardown_tried = false;
}

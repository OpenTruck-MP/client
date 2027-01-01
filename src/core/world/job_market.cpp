// Hiding the game's own job offers (docs/11 "Hiding the game's own offers").
#include <windows.h>
#include <string.h>

#include "../core_internal.h"
#include "../hook.h"
#include "job_market.h"
#include "job_rows.h"
#include "jobs.h"

using namespace game;

// ---- game (1.61.3.1) ----
// Quick jobs, freight market, cargo market and external contracts are windows of one class. A worker thread (the task
// "collect_truck_jobs_task") collects the rows, and the window's update (0x14106b6b0, game thread) takes them over once the task
// is done. Just before that it calls 0x14106fd60(window): there the rows are finished and nobody else uses them.
constexpr uint64_t FN_BEFORE_ROWS = 0x14106fd60;
constexpr uint64_t FN_ROW_ASSIGN = 0x141076520;   // (row *to, const row *from)
constexpr uint64_t FN_ROW_DESTROY = 0x141074980;  // (row *)
static const uint8_t BEFORE_ROWS_PROLOGUE[16] = {0x40, 0x55, 0x53, 0x57,                     // push rbp; push rbx; push rdi
                                                 0x48, 0x8d, 0x6c, 0x24, 0xb9,               // lea rbp, [rsp-47h]
                                                 0x48, 0x81, 0xec, 0xb0, 0x00, 0x00, 0x00};  // sub rsp, 0b0h
static const uint8_t ROW_ASSIGN_START[16] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48};
static const uint8_t ROW_DESTROY_START[16] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x80, 0xb9, 0x99, 0x00, 0x00, 0x00};
constexpr size_t WIN_TASK = 0x328, TASK_STATE = 0x20, TASK_ROWS = 0x170, TASK_ROWS_N = 0x178;
constexpr int TASK_DONE = 3;
constexpr size_t ROW_SIZE = 200, ROW_OFFER = 0x8;  // +0x8 job_offer_data*, null for special transport and external contracts
constexpr size_t MAX_ROWS = 100000;                // far more than there can be: not a row count

static inline_hook g_hook;
static uint64_t (*g_orig)(uint8_t *);
static bool g_rule, g_force, g_failed;

static void filter(uint8_t *window) {
    __try {
        uint8_t *task = *(uint8_t **)(window + WIN_TASK);
        if (!task || *(volatile int *)(task + TASK_STATE) < TASK_DONE) return;
        uint8_t *rows = *(uint8_t **)(task + TASK_ROWS);
        size_t *count = (size_t *)(task + TASK_ROWS_N);
        size_t before = *count;
        if (!rows || !before || before > MAX_ROWS) return;
        job_rows_keep(
            rows, ROW_SIZE, count, [](uint8_t *row) { return jobs_from_server(*(void **)(row + ROW_OFFER)); },
            [](uint8_t *to, uint8_t *from) { game_fn<void(void *, void *)>(FN_ROW_ASSIGN)(to, from); },
            [](uint8_t *row) { game_fn<void(void *)>(FN_ROW_DESTROY)(row); });
        if (*count != before) g_host->log("[core] job market: %zu of the game's offers hidden, %zu shown", before - *count, *count);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] job market: FAULT (code 0x%08lx), not hiding offers any more", GetExceptionCode());
        g_failed = true;
    }
}
static uint64_t detour(uint8_t *window) {
    if ((g_rule || g_force) && !g_failed) filter(window);
    return g_orig(window);
}
static void hook_on() {
    if (g_hook.target || g_failed || !(g_rule || g_force)) return;
    bool known = build_ok() && !memcmp(game_addr(FN_ROW_ASSIGN), ROW_ASSIGN_START, sizeof ROW_ASSIGN_START) &&
                 !memcmp(game_addr(FN_ROW_DESTROY), ROW_DESTROY_START, sizeof ROW_DESTROY_START);
    void *trampoline = known ? g_hook.install(game_addr(FN_BEFORE_ROWS), BEFORE_ROWS_PROLOGUE, sizeof BEFORE_ROWS_PROLOGUE, (void *)detour) : nullptr;
    g_orig = (uint64_t(*)(uint8_t *))trampoline;
    g_failed = !trampoline;
    g_host->log(trampoline ? "[core] job market: hook installed" : "[core] job market: not recognised (game build?), can't hide the game's offers");
}

void job_market_hide(bool hide) {
    g_rule = hide;
    hook_on();
}
bool job_market_force(bool hide) {
    g_force = hide;
    hook_on();
    return !g_failed;
}
void job_market_unhook() { g_hook.remove(); }

// job cancel: give up the current job through the game's own code (docs/11 "Cancelling a job").
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "job_cancel.h"
#include "../game.h"

using namespace game;

// ---- game (1.61.3.1) ----
constexpr uint64_t ECONOMY_PTR = 0x14304fd20;
// void (unused, u8 from_menu): cancels whichever job is active (truck, bus, car), takes the penalty, fires the SDK's
// job.cancelled and tidies up. 1 also opens the main menu, which then stays on top of the driving view: always pass 0.
constexpr uint64_t FN_JOB_CANCEL = 0x1412e26d0;
// s64 (player, economy): what cancelling costs, in the game's own money. The game's "cancel the job?" question asks it too, it only reads.
constexpr uint64_t FN_CANCEL_PENALTY = 0x1406036c0;
constexpr size_t PLAYER = 0x18, PLAYER_TRUCK_JOB = 0x28, PLAYER_BUS_JOB = 0x30, PLAYER_CAR_JOB = 0x38;
constexpr size_t JOB_ONLINE_ID = 0x1a0;  // player_job.online_job_id, u64, all ones = not a World of Trucks contract

// Its first bytes, the same in every build we have: a build whose table row is wrong gets a message, not a jump into the middle
// of something else.
static const uint8_t PROLOGUE[] = {0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x6c, 0x24, 0x18, 0x48, 0x89, 0x74,
                                   0x24, 0x20, 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x40};

static const uint8_t PENALTY_PROLOGUE[] = {0x48, 0x83, 0xec, 0x28, 0x48, 0x83, 0x79, 0x38, 0x00, 0x74, 0x13, 0x48, 0x8b, 0x82, 0x50, 0x1d, 0x00, 0x00};
constexpr ULONGLONG ASKED_MS = 60000;

static uint8_t *live_unit(uint8_t *owner, size_t at) {
    uint8_t *unit = *(uint8_t **)(owner + at);
    return unit && *(int32_t *)(unit + UNIT_REFWORD) < 0 ? unit : nullptr;
}

void job_cancel(const ot_host *host, bool yes) {
    static uint8_t *asked_job;
    static ULONGLONG asked_at;
    __try {
        uint8_t *economy = *(uint8_t **)game_addr(ECONOMY_PTR);
        uint8_t *player = economy ? *(uint8_t **)(economy + PLAYER) : nullptr;
        if (!player) {
            host->log("[core] job cancel: no economy/player (load a profile)");
            return;
        }
        uint8_t *truck_job = live_unit(player, PLAYER_TRUCK_JOB);
        const char *kind = truck_job ? "truck" : live_unit(player, PLAYER_BUS_JOB) ? "bus" : live_unit(player, PLAYER_CAR_JOB) ? "car" : nullptr;
        if (!kind) {
            host->log("[core] job cancel: you're not on a job");
            return;
        }
        if (truck_job && *(uint64_t *)(truck_job + JOB_ONLINE_ID) != ~0ull) {
            host->log("[core] job cancel: this is a World of Trucks contract, cancel it in the game");
            return;
        }
        if (memcmp(game_addr(FN_JOB_CANCEL), PROLOGUE, sizeof PROLOGUE)) {
            host->log("[core] job cancel: the game's cancel code isn't where it should be in this version, nothing done");
            return;
        }
        uint8_t *job = *(uint8_t **)(player + (truck_job ? PLAYER_TRUCK_JOB : live_unit(player, PLAYER_BUS_JOB) ? PLAYER_BUS_JOB : PLAYER_CAR_JOB));
        if (!yes || job != asked_job || GetTickCount64() - asked_at > ASKED_MS) {
            char cost[64] = "a penalty (this version doesn't say how much)";
            if (!memcmp(game_addr(FN_CANCEL_PENALTY), PENALTY_PROLOGUE, sizeof PENALTY_PROLOGUE))
                snprintf(cost, sizeof cost, "%lld", (long long)game_fn<int64_t(void *, void *)>(FN_CANCEL_PENALTY)(player, economy));
            asked_job = job;
            asked_at = GetTickCount64();
            host->log("[core] job cancel: giving up this %s job costs you %s, and the game may move your truck. Sure? Then type: job cancel yes", kind, cost);
            return;
        }
        asked_job = nullptr;
        host->log("[core] job cancel: cancelling the %s job", kind);
        game_fn<void(void *, uint8_t)>(FN_JOB_CANCEL)(nullptr, 0);
        bool left = live_unit(player, PLAYER_TRUCK_JOB) || live_unit(player, PLAYER_BUS_JOB) || live_unit(player, PLAYER_CAR_JOB);
        host->log(left ? "[core] job cancel: the game kept the job" : "[core] job cancel: done, the game took its penalty");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        host->log("[core] job cancel: FAULT (code 0x%08lx)", GetExceptionCode());
    }
}

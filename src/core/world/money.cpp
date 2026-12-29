// The player's bank balance, for test profiles (single player: the balance is only in the player's own save).
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "../core_internal.h"

using namespace game;

// ---- game (unit descriptors, tools/re/gunit.py; checked on 1.62.3.2) ----
// economy (ECONOMY_PTR) +0x08 i32 (sign bit = loaded, as in fatigue.cpp), +0x10 bank; bank +0x10 s64 money_account.
constexpr size_t EC_LOADED = 0x08, EC_BANK = 0x10, BANK_MONEY = 0x10;
constexpr int64_t MONEY_MAX = 1000000000;  // typos

// Reads the balance, then writes *set to it when given. False: no profile loaded.
static bool balance(int64_t *out, const int64_t *set) {
    if (!build_ok()) return false;
    __try {
        uint8_t *economy = *(uint8_t **)game_addr(ECONOMY_PTR);
        if (!economy || *(int32_t *)(economy + EC_LOADED) >= 0) return false;
        uint8_t *bank = *(uint8_t **)(economy + EC_BANK);
        if (!bank) return false;
        if (set) *(int64_t *)(bank + BANK_MONEY) = *set;
        *out = *(int64_t *)(bank + BANK_MONEY);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// `money` | `money add <n>` | `money set <n>` (saved with the next game save)
void cmd_money(const char *args) {
    int64_t before, after;
    if (!balance(&before, nullptr)) {
        g_host->log("[money] no profile loaded");
        return;
    }
    char verb[8] = {0};
    long long n = 0;
    int count = sscanf(args, "%7s %lld", verb, &n);
    if (count < 1) {
        g_host->log("[money] balance %lld", (long long)before);
        return;
    }
    bool add = !strcmp(verb, "add");
    if (count != 2 || (!add && strcmp(verb, "set")) || n < -MONEY_MAX || n > MONEY_MAX) {
        g_host->log("[money] money | money add <n> | money set <n>  (up to %lld)", (long long)MONEY_MAX);
        return;
    }
    int64_t wanted = add ? before + n : n;
    if (!balance(&after, &wanted)) {
        g_host->log("[money] write failed");
        return;
    }
    g_host->log("[money] balance %lld -> %lld (kept from the next game save on)", (long long)before, (long long)after);
}

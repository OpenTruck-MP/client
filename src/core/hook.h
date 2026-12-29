// Minimal inline detour for a fixed game build: overwrite whole instructions at a function entry with a 14-byte absolute jump
// (FF 25 00000000 <abs64>), and build a trampoline that runs the copied instructions and jumps back. The copied bytes must be
// position independent (no RIP-relative operands, no relative branches); callers pass the exact expected bytes.
#pragma once
#include <windows.h>
#include <stdint.h>
#include <string.h>

struct inline_hook {
    uint8_t *target = nullptr;
    uint8_t *tramp = nullptr;
    uint8_t saved[32];
    size_t len = 0;

    static void write_absjmp(uint8_t *at, const void *to) {
        at[0] = 0xFF; at[1] = 0x25; memset(at + 2, 0, 4);
        uint64_t a = (uint64_t)to;
        memcpy(at + 6, &a, 8);
    }

    // Returns the trampoline (call it as the original), or nullptr if the bytes don't match.
    void *install(uint8_t *where, const uint8_t *expect, size_t n, void *detour) {
        if (target || n < 14 || n > sizeof saved || memcmp(where, expect, n) != 0) return nullptr;
        tramp = (uint8_t *)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (!tramp) return nullptr;
        memcpy(tramp, where, n);
        write_absjmp(tramp + n, where + n);
        memcpy(saved, where, n);
        DWORD old;
        if (!VirtualProtect(where, n, PAGE_EXECUTE_READWRITE, &old)) { VirtualFree(tramp, 0, MEM_RELEASE); tramp = nullptr; return nullptr; }
        write_absjmp(where, detour);
        for (size_t i = 14; i < n; i++) where[i] = 0xCC;  // never executed (jump covers the start)
        VirtualProtect(where, n, old, &old);
        FlushInstructionCache(GetCurrentProcess(), where, n);
        target = where;
        len = n;
        return tramp;
    }

    // Call on the thread that runs the hooked function (so nothing is inside the detour).
    void remove() {
        if (!target) return;
        DWORD old;
        VirtualProtect(target, len, PAGE_EXECUTE_READWRITE, &old);
        memcpy(target, saved, len);
        VirtualProtect(target, len, old, &old);
        FlushInstructionCache(GetCurrentProcess(), target, len);
        VirtualFree(tramp, 0, MEM_RELEASE);
        target = tramp = nullptr;
        len = 0;
    }
};

// Front-wheel steering on native convoy remotes (docs/05 "Steering on rvs"): the remote's -1..1 steering into the network
// object's replicated steer byte, which the rv's own step turns into the steering pose. Called from rv.cpp. Game thread.
#include <windows.h>
#include <math.h>
#include <string.h>

#include "../core_internal.h"

using namespace game;

// The byte: sent +0x160, pending +0x161 (read), dirty +0x162; degrees on a ±90° = ±127 scale (local writer 0x140b216c0). The step
// (rv vt+0x128 0x140b25020) poses 0x14085dd10(rv+0x18 helper, clamp(deg / n, -1, 1)), n = the helper's step count at +0x28 (one
// frame per degree). So byte = steer * n * 127/90 gives back the sender's own -1..1 steer, whatever their max angle was.
constexpr size_t NETOBJ_STEER_SENT = 0x160, NETOBJ_STEER = 0x161, NETOBJ_STEER_DIRTY = 0x162, HELPER_STEPS = 0x28;
constexpr rv_off RV_STEER_HELPER{0x18};

bool g_rv_steer = true;  // `rvsteer on|off`: off = the byte stays 0 (straight wheels, as before 2026-10-20)

// Inside rv_tick_guarded's __try (a fault there disables the slot's tick), after promotion and before the step.
void rv_steer_write(const rv_slot &slot, uint8_t *rv) {
    int8_t byte = 0;
    uint8_t *helper = rv ? field<uint8_t *>(rv, RV_STEER_HELPER) : nullptr;
    if (g_rv_steer && slot.have_steer && helper) {
        float steer = slot.steer < -1.0f ? -1.0f : slot.steer > 1.0f ? 1.0f : slot.steer;
        double scaled = steer * (double)field<uint32_t>(helper, HELPER_STEPS) * (127.0 / 90.0);
        long rounded = lround(scaled);
        byte = (int8_t)(rounded < -127 ? -127 : rounded > 127 ? 127 : rounded);
    }
    field<int8_t>(slot.netobj, NETOBJ_STEER_SENT) = field<int8_t>(slot.netobj, NETOBJ_STEER) = byte;
    field<uint8_t>(slot.netobj, NETOBJ_STEER_DIRTY) = 0;
}

void cmd_rvsteer(const char *args) {
    while (*args == ' ') args++;
    if (!strcmp(args, "on")) g_rv_steer = true;
    else if (!strcmp(args, "off")) g_rv_steer = false;
    else if (*args) {
        g_host->log("[core] usage: rvsteer [on|off]");
        return;
    }
    g_host->log("[core] rv: steering %s", g_rv_steer ? "on" : "off");
    for (int i = 0; i < RV_MAX; i++) {
        const rv_slot &slot = g_rv_slots[i];
        if (!slot.netobj || slot.stage < 3) continue;
        uint8_t *rv = field<uint8_t *>(slot.netobj, NETOBJ_RV);
        uint8_t *helper = rv ? field<uint8_t *>(rv, RV_STEER_HELPER) : nullptr;
        __try {
            g_host->log("[core] rv[%d]: steer %.3f (%s), byte %d, helper %p, steps %u", i, slot.steer, slot.have_steer ? "sampled" : "none",
                        field<int8_t>(slot.netobj, NETOBJ_STEER), helper, helper ? field<uint32_t>(helper, HELPER_STEPS) : 0);
        } __except (fault_filter(GetExceptionInformation())) {
            rv_log_fault("rvsteer");
        }
    }
}

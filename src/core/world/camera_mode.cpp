// The game's camera modes (docs/15 "Camera modes").
//
// Camera manager = *(game_ctrl+0x960) (camera_manager_u, ctor 0x140502540, global 0x1436b8de0):
//   +0x10 i32 active mode (index into the camera array at +0x38, count +0x40; 14 = none)
//   +0x14 i32 requested mode (14 = none). The game switches cameras by writing it (e.g. 0x1405e1290) and calling
//         0x140502e30 at once only when nothing is active; otherwise the manager's update 0x140502cd0 applies it
//         every frame: modes 1..12 first ask the target camera vfunc +0xb0 (can activate?) and stay requested while it
//         says no; 0 (dev camera, cvar check) and 13 skip that. The switch deactivates the old camera (+0xe8), sets
//         +0x10, activates the new one (+0x70) and resets +0x14 to 14.
//   +0x70 nonzero: an override camera (+0x68) is drawn instead (docs/15), whatever the mode says.
// So we only write +0x14 on the game thread, the same as the game's own callers.
#include <windows.h>
#include <stdlib.h>
#include <string.h>

#include "../game.h"
#include "camera_mode.h"

using namespace game;

namespace cammode {
namespace {
constexpr size_t MGR_MODE = 0x10, MGR_REQUEST = 0x14, MGR_ARRAY = 0x38, MGR_COUNT = 0x40, MGR_OVERRIDE_ON = 0x70;
const ot_host *g_host;

// By mode index (1.61.3.18 in-game 2026-10-19: `cam list` class names, `cam set` + `cam w2s` for where each one sits).
// The default keys: 1 interior, 2 chase, 3 top, 4 roof, 5 leanout, 6 bumper, 7 wheel, 8 cinematic. Slots 8, 10, 11 and 13
// are empty (null camera).
const char *const NAMES[] = {
    "debug",     // debug_camera (dev mode only)
    "chase",     // vehicle_behind_rotation_camera
    "interior",  // vehicle_interior_camera
    "bumper",    // vehicle_bumper_camera, in front of the bumper
    "leanout",   // vehicle_interior_camera, out of the driver's window looking back
    "roof",      // vehicle_cabin_camera
    "wheel",     // vehicle_bumper_camera, low by the front wheel
    "top",       // vehicle_top_camera
    nullptr,
    "cinematic", // vehicle_tv_camera
    nullptr,  nullptr,
    "wander",    // wander_camera
    nullptr,
};
constexpr uint32_t DRIVING = 0x2fe;  // 1..7, 9: the ones a player picks with the camera keys
constexpr int NAME_COUNT = sizeof NAMES / sizeof *NAMES;

uint8_t *manager() {
    __try {
        uint8_t *ctrl = (uint8_t *)game_ctrl();
        return ctrl ? field<uint8_t *>(ctrl, CTRL_CAMERA) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
int read_i32(size_t offset) {
    uint8_t *mgr = manager();
    if (!mgr) return -1;
    __try {
        return field<int32_t>(mgr, offset);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}
const char *class_name(void *camera) {  // the camera unit's class (core_camera_u subclasses)
    __try {
        return camera ? desc_name(unit_desc(camera)) : "-";
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "?";
    }
}
}  // namespace

int current() { return read_i32(MGR_MODE); }
int requested() { return read_i32(MGR_REQUEST); }

bool request(int mode) {
    uint8_t *mgr = manager();
    if (!mgr || mode < 0 || mode >= NAME_COUNT) return false;
    __try {
        if ((uint64_t)mode >= field<uint64_t>(mgr, MGR_COUNT) || !field<void **>(mgr, MGR_ARRAY)[mode]) return false;
        field<int32_t>(mgr, MGR_REQUEST) = mode;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool cancel() {
    uint8_t *mgr = manager();
    if (!mgr) return false;
    __try {
        field<int32_t>(mgr, MGR_REQUEST) = NONE;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool overridden() {
    uint8_t *mgr = manager();
    if (!mgr) return false;
    __try {
        return field<uint64_t>(mgr, MGR_OVERRIDE_ON) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

const char *name(int mode) { return mode >= 0 && mode < NAME_COUNT ? NAMES[mode] : nullptr; }
int by_name(const char *text) {
    for (int i = 0; i < NAME_COUNT; i++)
        if (NAMES[i] && !_stricmp(text, NAMES[i])) return i;
    return -1;
}
bool driving(int mode) { return mode >= 0 && mode < 32 && (DRIVING >> mode) & 1; }
int count() { return NAME_COUNT; }

void init(const ot_host *host) { g_host = host; }

void cmd(const char *args) {
    while (*args == ' ') args++;
    uint8_t *mgr = manager();
    if (!mgr) {
        g_host->log("[cam] no camera manager (no profile loaded?)");
        return;
    }
    if (!strncmp(args, "list", 4)) {
        uint64_t n = 0;
        void **cams = nullptr;
        __try {
            n = field<uint64_t>(mgr, MGR_COUNT);
            cams = field<void **>(mgr, MGR_ARRAY);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        g_host->log("[cam] mode %d, requested %d, %llu cameras", current(), requested(), (unsigned long long)n);
        for (uint64_t i = 0; i < n && i < 32 && cams; i++)
            g_host->log("[cam]   %2llu %-8s %p %s", (unsigned long long)i, name((int)i) ? name((int)i) : "", cams[i],
                        class_name(cams[i]));
        return;
    }
    if (!strncmp(args, "set", 3)) {
        const char *arg = args + 3;
        while (*arg == ' ') arg++;
        int mode = by_name(arg);
        if (mode < 0 && *arg >= '0' && *arg <= '9') mode = atoi(arg);
        g_host->log(request(mode) ? "[cam] requested mode %d" : "[cam] can't request mode %d", mode);
        return;
    }
    g_host->log("[cam] usage: cam list | cam set <mode|name>");
}
}  // namespace cammode

// Interface between the plugin host (opentruck.dll, loaded by ATS) and the hot-reloadable core (opentruck_core.dll).
#pragma once
#include <stddef.h>
#include <stdint.h>

#define OT_API_VERSION 1

struct ot_job {             // names as the SDK gives them, cut to a token's 12 characters
    int32_t on;             // 0 = no job
    char cargo[16], src_company[16], src_city[16], dst_company[16], dst_city[16];
    float km;               // planned
    int64_t income;
    int32_t loaded;         // the cargo is on the trailer
};
struct ot_state {
    uint32_t size;          // sizeof(ot_state)
    int32_t paused;         // telemetry paused (menu, loading)
    uint64_t frame;         // frame_end counter
    double time_s;          // host clock, seconds since plugin init
    // Truck world placement (SCS telemetry truck.world.placement). Orientation is in turns (0..1), as the SDK gives it.
    double x, y, z;
    float heading, pitch, roll;
    float speed;            // m/s, signed
    uintptr_t game_base;    // GetModuleHandle(NULL); game VA v maps to game_base + (v - 0x140000000)
    // ---- added 2026-10-17 (driver inputs + vehicle sizes, docs/18 "Contact"): only when OT_STATE_HAS(s, field); older
    // hosts end above ----
    float throttle, brake, clutch;  // truck.effective.*, 0..1 (includes cruise control and the game's own braking)
    int32_t gear;                   // truck.engine.gear: > 0 forward, < 0 reverse, 0 neutral
    float rpm;                      // truck.engine.rpm
    // From the telemetry configuration (vehicle space, metres, -z = forward): the wheel spread, for a size estimate.
    // wheels = 0: not known (no configuration yet, or no trailer).
    int32_t truck_wheels, trailer_wheels;
    float truck_wheel_min_z, truck_wheel_max_z, truck_wheel_max_x;
    float trailer_wheel_min_z, trailer_wheel_max_z, trailer_wheel_max_x, trailer_hook_z;
    // ---- added 2026-12-29 (finished jobs, net/stats.h): the SDK's job.delivered event ----
    uint32_t jobs_delivered;  // +1 per delivery since the plugin started
    float job_km;             // how far the last one was
    // ---- added 2027-01-01 (job reports, world/job_events.cpp): the SDK's job configuration and job.cancelled ----
    uint32_t job_changes;     // +1 when the next ones change
    ot_job job;               // the job the player is on
    ot_job last_job;          // the last one they were on: what a delivery or cancellation is about
    uint32_t jobs_cancelled;  // +1 per cancelled job since the plugin started
    int64_t job_money;        // of the last delivery (what the game paid) or cancellation (the penalty)
    float job_damage;         // the cargo's, last delivery, 0..1
};
// Does this host's ot_state include `field`? (The core may be newer than the plugin dll.)
#define OT_STATE_HAS(s, field) ((s)->size >= offsetof(ot_state, field) + sizeof(((ot_state *)0)->field))

struct ot_host {
    uint32_t size;          // sizeof(ot_host)
    uint32_t api_version;   // OT_API_VERSION
    void (*log)(const char *fmt, ...);
    const char *data_dir;   // %LOCALAPPDATA%\opentruck, with trailing backslash
    // ---- added 2026-10-16 (chat, docs/14 "Chat"): check `size` before using these; older hosts end above ----
    // Ask for a UI mode (OT_UI_*), any thread; applied at the start of the next overlay frame.
    void (*ui_request_mode)(int mode);
    // The chat open key (a Windows VK code, 0 = off). While the UI is closed, its key press switches to OT_UI_CHAT and is
    // hidden from the game (and its character from the chat box). The core turns it off when chat makes no sense (not joined,
    // paused or in a menu: the game's own text boxes need that letter). Any thread.
    void (*ui_set_chat_key)(int vk);
    // ---- added 2026-12-25 (test tools, docs/21): check `size` ----
    // A host command, same syntax as host_cmd.txt (shot ..., input ..., quit, ping), any thread. 1 = understood.
    int (*host_cmd)(const char *line);
};
#define OT_HOST_HAS(h, field) ((h)->size >= offsetof(ot_host, field) + sizeof(((ot_host *)0)->field))
// UI modes. OT_UI_PANEL = F2. OT_UI_CHAT = typing in chat: the same input blocking as F2, but the core draws only the chat.
enum { OT_UI_CLOSED = 0, OT_UI_PANEL = 1, OT_UI_CHAT = 2 };

// Core exports (extern "C"):
//   int  ot_core_init(const ot_host *host);    // non-zero = ok
//   void ot_core_frame(const ot_state *state); // called on every telemetry frame_end
//   void ot_core_shutdown(void);               // before unload / reload
//   void ot_core_unhook(void);                 // optional: after a core fault, remove code hooks only (no game calls)
//   void ot_core_ui(const ot_ui_ctx *ui);      // optional: draw the overlay (render thread, see below)
typedef int (*ot_core_init_fn)(const ot_host *);
typedef void (*ot_core_frame_fn)(const ot_state *);
typedef void (*ot_core_shutdown_fn)(void);
typedef void (*ot_core_unhook_fn)(void);

// ---- in-game UI overlay (docs/14-ui-overlay.md) ----
// The host owns the Dear ImGui context, the DX11/Win32 backends, the Present hook and input. Once per presented frame, on the
// game's RENDER thread (inside IDXGISwapChain::Present, between ImGui::NewFrame and ImGui::Render), it calls the core's
// optional export:
//   void ot_core_ui(const ot_ui_ctx *ui);
// The core must first call ImGui::SetAllocatorFunctions(alloc_fn, free_fn, alloc_user) and ImGui::SetCurrentContext(imgui_ctx)
// (each dll has its own CRT heap and ImGui globals), then draw with normal ImGui calls. Both dlls must be built from the same
// ImGui version (tools/fetch_imgui.ps1). Older cores without the export still load; they just draw nothing.
typedef struct ot_ui_ctx {
    void *imgui_ctx;        // ImGuiContext *
    void *alloc_fn;         // ImGuiMemAllocFunc
    void *free_fn;          // ImGuiMemFreeFunc
    void *alloc_user;
    float screen_w, screen_h;  // back buffer size in pixels
    int ui_open;            // 1 = UI mode (F2 or chat): cursor shown, ImGui has mouse + keyboard, the game gets no input
    int ui_mode;            // OT_UI_*. Only from hosts whose ot_host has ui_request_mode (check ot_host.size); else read ui_open
} ot_ui_ctx;
typedef void (*ot_core_ui_fn)(const ot_ui_ctx *);

// In-game UI (docs/14-ui-overlay.md). The host owns ImGui, the Present hook and input; the core draws through ot_core_ui.
//
// THREADS (important):
//   - Draw callbacks (ui_register) run on the game's RENDER thread, inside IDXGISwapChain::Present, between ImGui::NewFrame
//     and ImGui::Render, with the ImGui context already current. They run every presented frame, with the UI open or not
//     (check ui->ui_open; name tags draw always, windows usually only while open).
//   - ot_core_frame (and so all game, net and props code) runs on the GAME thread. It is a different thread.
//   - So a draw callback must NOT call game code or net:: directly. Read data the game thread published with a
//     ui_shared<T> snapshot, and send actions back with ui_post_command (runs as a cmd.txt line on the game thread).
//   - Never block in a draw callback (the game thread can be waiting for the host's UI lock during a hot reload).
#pragma once
#include <windows.h>
#include "../../common/ot_api.h"

typedef void (*ui_draw_fn)(const ot_ui_ctx *ui);

void ui_init(const ot_host *host);  // ot_core_init (game thread): registers the built-in "opentruck" window
void ui_shutdown();               // ot_core_shutdown (game thread): drops all callbacks
// Game thread, once per ot_core_frame: publishes the built-in window's snapshot and runs commands posted by the UI.
void ui_frame(const ot_state *s, void (*run_command)(const ot_state *s, char *line));
void ui_draw(const ot_ui_ctx *ui); // ot_core_ui (render thread): sets the ImGui context, calls every callback

// UI mode (OT_UI_*) of this frame: OT_UI_CHAT only from hosts that have it (older hosts: open = panel).
int ui_mode(const ot_ui_ctx *ui);
// Any thread: the UI (F2 panel or chat) was open in the last presented frame (false when no frame was drawn for 1 s).
bool ui_is_open();
// Ask the host for a mode / set the chat open key (VK, 0 = off), any thread. False on an older host without chat mode.
bool ui_request_mode(int mode);
bool ui_set_chat_key(int vk);
// A client plugin holds the input (core/plugins/api_input.cpp): it borrows OT_UI_CHAT's input blocking, and the chat window
// then draws as if closed (no input box). Any thread.
void ui_set_plugin_capture(bool on);
bool ui_plugin_capture();

// Add/remove a draw callback (any thread; usually from a module's init/shutdown). Up to 32; order = registration order.
// Each callback is SEH-guarded: one that faults is dropped (logged) and the ImGui stack is repaired.
bool ui_register(ui_draw_fn fn);
void ui_unregister(ui_draw_fn fn);

// One `key = value` from %LOCALAPPDATA%\opentruck\config.ini (any thread; reads the file). False if missing or empty.
bool ui_config_read(const char *key, char *out, size_t out_size);
// Set `key = value` in config.ini (replaces the key's line, or appends it). Any thread. The core's own copy (core.cpp g_config)
// only changes after a `config refresh` command.
bool ui_config_write(const char *key, const char *value);

// ---- look (render thread only, inside a draw callback) ----
// Fonts are added to the host's atlas by the core on first draw (Segoe UI + Segoe icons merged in); null if a file is missing,
// in which case ImGui's default font is used. Sizes are in pixels; pass them to ImGui::PushFont(font, size).
struct ImFont;
struct ui_fonts {
    ImFont *regular, *semibold, *bold;
};
const ui_fonts &ui_font();
// Layout scale (1 = 1080p at 100 % UI size). Font sizes passed to PushFont are scaled by ImGui (style.FontScaleMain); raw
// pixel geometry and ImDrawList text sizes must be multiplied by ui_scale() by the caller.
float ui_scale();
void ui_set_user_scale(float scale);  // the player's "UI size" (0.6..2), any thread; applied on the next frame
float ui_user_scale();
// Palette (ImU32, ABGR like IM_COL32)
namespace ui_col {
constexpr unsigned BG = 0xF71A1512, PANEL = 0xFF201A17, CARD = 0xFF2E2621, CARD_HOVER = 0xFF3A3029, LINE = 0xFF3D342E,
                   TEXT = 0xFFF5F0ED, MUTED = 0xFFAFA49B, DIM = 0xFF786E66, ACCENT = 0xFF1A8CFF, ACCENT_HI = 0xFF40A2FF,
                   ACCENT_LO = 0xFF0F6FD9, GOOD = 0xFF6BD94D, BAD = 0xFF5A5AF2, WARN = 0xFF33C8F5;
}
// Segoe MDL2 / Fluent icon code points, UTF-8 (render with the regular/semibold font)
namespace ui_icon {
constexpr const char *GLOBE = "\xee\x9d\xb4";
constexpr const char *PEOPLE = "\xee\x9c\x96";
constexpr const char *SETTINGS = "\xee\x9c\x93";
constexpr const char *REFRESH = "\xee\x9c\xac";
constexpr const char *ADD = "\xee\x9c\x90";
constexpr const char *DELETE_ = "\xee\x9d\x8d";
constexpr const char *STAR = "\xee\x9c\xb5";
constexpr const char *PLAY = "\xee\x9d\xa8";
constexpr const char *POWER = "\xee\x9f\xa8";
constexpr const char *INFO = "\xee\xa5\x86";
constexpr const char *WARNING = "\xee\x9e\xba";
constexpr const char *CONTACT = "\xee\x9d\xbb";
constexpr const char *CHECK = "\xee\xa3\xbb";
constexpr const char *WIFI = "\xee\x9c\x81";
constexpr const char *STAR_OUTLINE = "\xee\x9c\xb4";
constexpr const char *CONSOLE = "\xee\x9d\x96";  // CommandPrompt
constexpr const char *CANCEL = "\xee\x9c\x91";   // X
constexpr const char *LOCK = "\xee\x9c\xae";
}

// Queue a command line (same syntax as cmd.txt, e.g. "net connect 1.2.3.4 42870 bob") from the render thread. It runs on
// the game thread on the next ot_core_frame. False if the queue (16) is full.
bool ui_post_command(const char *line);

// ---- console (F2 -> Console, docs/14): the core's log lines, newest last ----
// console_push: any thread (core.cpp's log wrapper calls it for every g_host->log line). console_read: copies the ring into out
// (CONSOLE_LINES lines of CONSOLE_COLS) when its seq differs from *seq, oldest first; returns the line count, or -1 if unchanged.
constexpr int CONSOLE_LINES = 400, CONSOLE_COLS = 240;
void console_push(const char *line);
int console_read(char (*out)[CONSOLE_COLS], unsigned *seq);
void console_clear();

// Latest-value snapshot for data that crosses threads. The writer (usually the game thread) calls publish(); readers (draw
// callbacks) call read(), which copies under a short lock. T must be trivially copyable; keep it small (it's copied whole
// both ways every frame). seq() changes on every publish (0 = never published).
template <class T> struct ui_shared {
    void publish(const T &value) {
        AcquireSRWLockExclusive(&lock_);
        val_ = value;
        seq_++;
        ReleaseSRWLockExclusive(&lock_);
    }
    unsigned read(T *out) const {  // returns seq(); *out untouched while seq is 0
        AcquireSRWLockShared(&lock_);
        unsigned seq = seq_;
        if (seq) *out = val_;
        ReleaseSRWLockShared(&lock_);
        return seq;
    }
    unsigned seq() const { return *(volatile const unsigned *)&seq_; }
private:
    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    T val_{};
    unsigned seq_ = 0;
};

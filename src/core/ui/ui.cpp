// Core side of the in-game UI (docs/14-ui-overlay.md): draw-callback registry, render->game command queue, fonts + theme,
// and the kick/ban notice. The main menu panel is menu.cpp, the server browser model servers.cpp. Threads: see ui.h.
#include "ui.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <stddef.h>  // offsetof

#include "imgui.h"
#include "imgui_internal.h"  // ErrorRecoveryStoreState / TryToRecoverState
#include "../net/net.h"
#include "menu.h"
#include "shared/otp.h"
#include "../../common/ini.h"

static const ot_host *g_host;

// ---- draw callbacks ----
static SRWLOCK g_callback_lock = SRWLOCK_INIT;
static ui_draw_fn g_callbacks[32];
static int g_callback_count;

bool ui_register(ui_draw_fn fn) {
    bool ok = false;
    AcquireSRWLockExclusive(&g_callback_lock);
    bool duplicate = false;
    for (int i = 0; i < g_callback_count; i++) duplicate |= g_callbacks[i] == fn;
    if (!duplicate && g_callback_count < (int)(sizeof g_callbacks / sizeof g_callbacks[0])) {
        g_callbacks[g_callback_count++] = fn;
        ok = true;
    }
    ReleaseSRWLockExclusive(&g_callback_lock);
    return ok || duplicate;
}

void ui_unregister(ui_draw_fn fn) {
    AcquireSRWLockExclusive(&g_callback_lock);
    for (int i = 0; i < g_callback_count; i++)
        if (g_callbacks[i] == fn) {
            memmove(&g_callbacks[i], &g_callbacks[i + 1], (g_callback_count - i - 1) * sizeof g_callbacks[0]);
            g_callback_count--;
            break;
        }
    ReleaseSRWLockExclusive(&g_callback_lock);
}

// ---- render thread -> game thread commands ----
static SRWLOCK g_queue_lock = SRWLOCK_INIT;
static char g_queue[16][256];
static int g_queued;

bool ui_post_command(const char *line) {
    bool ok = false;
    AcquireSRWLockExclusive(&g_queue_lock);
    if (g_queued < 16) {
        snprintf(g_queue[g_queued++], sizeof g_queue[0], "%s", line);
        ok = true;
    }
    ReleaseSRWLockExclusive(&g_queue_lock);
    return ok;
}

// ---- console ring ----
static SRWLOCK g_console_lock = SRWLOCK_INIT;
static char g_console[CONSOLE_LINES][CONSOLE_COLS];
static int g_console_head, g_console_count;  // head: next slot to write
static unsigned g_console_seq = 1;

void console_push(const char *line) {
    AcquireSRWLockExclusive(&g_console_lock);
    snprintf(g_console[g_console_head], CONSOLE_COLS, "%s", line);
    g_console_head = (g_console_head + 1) % CONSOLE_LINES;
    if (g_console_count < CONSOLE_LINES) g_console_count++;
    g_console_seq++;
    ReleaseSRWLockExclusive(&g_console_lock);
}

int console_read(char (*out)[CONSOLE_COLS], unsigned *seq) {
    AcquireSRWLockShared(&g_console_lock);
    int count = -1;
    if (*seq != g_console_seq) {
        count = g_console_count;
        int first = (g_console_head - count + CONSOLE_LINES) % CONSOLE_LINES;
        for (int i = 0; i < count; i++) memcpy(out[i], g_console[(first + i) % CONSOLE_LINES], CONSOLE_COLS);
        *seq = g_console_seq;
    }
    ReleaseSRWLockShared(&g_console_lock);
    return count;
}

void console_clear() {
    AcquireSRWLockExclusive(&g_console_lock);
    g_console_count = 0;
    g_console_seq++;
    ReleaseSRWLockExclusive(&g_console_lock);
}

static ui_shared<net::removal> g_removal;  // kicked/banned (net::removed), published when its seq changes

// ---- config.ini (same `key = value` format as core.cpp's config_load) ----
bool ui_config_read(const char *key, char *out, size_t out_size) {
    if (!g_host || !out_size) return false;
    out[0] = 0;
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%sconfig.ini", g_host->data_dir);
    FILE *in = fopen(path, "rt");
    if (!in) return false;
    char line[512];
    while (fgets(line, sizeof line, in)) {
        char *line_key, *value;
        if (!ini::split(line, &line_key, &value) || _stricmp(line_key, key)) continue;
        snprintf(out, out_size, "%s", value);
    }
    fclose(in);
    return out[0] != 0;
}

bool ui_config_write(const char *key, const char *value) {
    static SRWLOCK lock = SRWLOCK_INIT;
    if (!g_host) return false;
    char path[MAX_PATH], tmp[MAX_PATH];
    snprintf(path, sizeof path, "%sconfig.ini", g_host->data_dir);
    snprintf(tmp, sizeof tmp, "%sconfig.ini.new", g_host->data_dir);
    AcquireSRWLockExclusive(&lock);
    FILE *in = fopen(path, "rt"), *out = fopen(tmp, "wt");
    bool done = false;
    if (out) {
        char line[512];
        bool line_open = false;  // the last line had no line break (a file edited by hand)
        while (in && fgets(line, sizeof line, in)) {
            line_open = !strchr(line, '\n');
            if (!done && ini::match_key(line, key)) {
                fprintf(out, "%s = %s\n", key, value);
                done = true;
            } else {
                fputs(line, out);
            }
        }
        if (!done) fprintf(out, "%s%s = %s\n", line_open ? "\n" : "", key, value);
        fclose(out);
    }
    if (in) fclose(in);
    bool ok = out && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING);
    ReleaseSRWLockExclusive(&lock);
    g_host->log("[core] ui: config %s = %s%s", key, value, ok ? "" : " (write FAILED)");
    return ok;
}

void ui_frame(const ot_state *s, void (*run_command)(const ot_state *s, char *line)) {
    // Commands posted from the UI: copy out under the lock, run outside it (they may take a while).
    char queue[16][256];
    int count;
    AcquireSRWLockExclusive(&g_queue_lock);
    count = g_queued;
    memcpy(queue, g_queue, count * sizeof queue[0]);
    g_queued = 0;
    ReleaseSRWLockExclusive(&g_queue_lock);
    for (int i = 0; i < count; i++) run_command(s, queue[i]);

    static uint32_t removal_seq;
    net::removal removal;
    if (net::removed(&removal) && removal.seq != removal_seq) {
        removal_seq = removal.seq;
        g_removal.publish(removal);
    }
    menu_frame(s);
}

// ---- fonts + theme (render thread) ----
// The fonts go into the HOST's atlas (it owns the context; ImGui 1.92 with a RendererHasTextures backend allows adding fonts
// mid-frame). The atlas' font loader is the host's, so nothing in the atlas points into this dll after a reload. Each font is
// tagged with a name and looked up first, so a reloaded core reuses what an earlier one added instead of adding it again.
static ui_fonts g_fonts;
static void *g_fonts_ctx;

static ImFont *find_font(const char *tag) {
    ImFontAtlas *atlas = ImGui::GetIO().Fonts;
    for (ImFont *font : atlas->Fonts)
        if (!strcmp(font->GetDebugName(), tag)) return font;
    return nullptr;
}

static ImFont *add_font(const char *tag, const char *file, float px) {
    if (ImFont *font = find_font(tag)) return font;
    char windows_dir[MAX_PATH], path[MAX_PATH], icons[MAX_PATH];
    GetWindowsDirectoryA(windows_dir, MAX_PATH);
    snprintf(path, sizeof path, "%s\\Fonts\\%s", windows_dir, file);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
        g_host->log("[core] ui: font %s missing", path);
        return nullptr;
    }
    ImFontConfig config;
    snprintf(config.Name, sizeof config.Name, "%s", tag);
    ImFont *font = ImGui::GetIO().Fonts->AddFontFromFileTTF(path, px, &config);
    if (!font) return nullptr;
    // Icons: Segoe Fluent Icons (Windows 11), else Segoe MDL2 Assets (Windows 10). Same code points.
    snprintf(icons, sizeof icons, "%s\\Fonts\\SegoeIcons.ttf", windows_dir);
    if (GetFileAttributesA(icons) == INVALID_FILE_ATTRIBUTES) snprintf(icons, sizeof icons, "%s\\Fonts\\segmdl2.ttf", windows_dir);
    if (GetFileAttributesA(icons) != INVALID_FILE_ATTRIBUTES) {
        ImFontConfig icon_config;
        icon_config.MergeMode = true;
        icon_config.GlyphOffset = ImVec2(0, px * 0.12f);  // MDL2 glyphs sit high next to Segoe UI text
        snprintf(icon_config.Name, sizeof icon_config.Name, "%s+icons", tag);
        ImGui::GetIO().Fonts->AddFontFromFileTTF(icons, px, &icon_config);
    }
    g_host->log("[core] ui: font %s (%s, %.0f px)", tag, file, (double)px);
    return font;
}

static void apply_theme(float scale) {
    ImGuiStyle &style = ImGui::GetStyle();
    ImGuiStyle clean;  // ScaleAllSizes multiplies what is there, so every size starts over. Only the font in use right now stays
    clean.FontSizeBase = style.FontSizeBase;
    clean._NextFrameFontSizeBase = style._NextFrameFontSizeBase;
    style = clean;
    style.WindowRounding = 12;
    style.ChildRounding = 10;
    style.FrameRounding = 7;
    style.PopupRounding = 10;
    style.GrabRounding = 7;
    style.ScrollbarRounding = 7;
    style.TabRounding = 7;
    style.WindowBorderSize = 0;
    style.ChildBorderSize = 0;
    style.PopupBorderSize = 1;
    style.FrameBorderSize = 0;
    style.WindowPadding = ImVec2(18, 16);
    style.FramePadding = ImVec2(12, 8);
    style.ItemSpacing = ImVec2(10, 9);
    style.ItemInnerSpacing = ImVec2(8, 6);
    style.ScrollbarSize = 10;
    style.GrabMinSize = 12;
    style.WindowTitleAlign = ImVec2(0.5f, 0.5f);
    ImVec4 *colors = style.Colors;
    auto rgba = [](unsigned color) { return ImGui::ColorConvertU32ToFloat4(color); };
    colors[ImGuiCol_Text] = rgba(ui_col::TEXT);
    colors[ImGuiCol_TextDisabled] = rgba(ui_col::DIM);
    colors[ImGuiCol_WindowBg] = rgba(ui_col::BG);
    colors[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_PopupBg] = rgba(ui_col::PANEL);
    colors[ImGuiCol_Border] = rgba(ui_col::LINE);
    colors[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_FrameBg] = rgba(0xFF16120F);
    colors[ImGuiCol_FrameBgHovered] = rgba(0xFF1E1916);
    colors[ImGuiCol_FrameBgActive] = rgba(0xFF221C18);
    colors[ImGuiCol_TitleBg] = rgba(ui_col::PANEL);
    colors[ImGuiCol_TitleBgActive] = rgba(ui_col::PANEL);
    colors[ImGuiCol_TitleBgCollapsed] = rgba(ui_col::PANEL);
    colors[ImGuiCol_MenuBarBg] = rgba(ui_col::PANEL);
    colors[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_ScrollbarGrab] = rgba(ui_col::LINE);
    colors[ImGuiCol_ScrollbarGrabHovered] = rgba(ui_col::DIM);
    colors[ImGuiCol_ScrollbarGrabActive] = rgba(ui_col::MUTED);
    colors[ImGuiCol_CheckMark] = rgba(0xFF140F0C);  // dark tick on the orange box
    colors[ImGuiCol_CheckboxSelectedBg] = rgba(ui_col::ACCENT);
    colors[ImGuiCol_SliderGrab] = rgba(ui_col::ACCENT);
    colors[ImGuiCol_SliderGrabActive] = rgba(ui_col::ACCENT_HI);
    colors[ImGuiCol_Button] = rgba(ui_col::CARD_HOVER);
    colors[ImGuiCol_ButtonHovered] = rgba(ui_col::LINE);
    colors[ImGuiCol_ButtonActive] = rgba(ui_col::DIM);
    colors[ImGuiCol_Header] = rgba(ui_col::CARD);
    colors[ImGuiCol_HeaderHovered] = rgba(ui_col::CARD_HOVER);
    colors[ImGuiCol_HeaderActive] = rgba(ui_col::CARD_HOVER);
    colors[ImGuiCol_Separator] = rgba(ui_col::LINE);
    colors[ImGuiCol_SeparatorHovered] = rgba(ui_col::ACCENT);
    colors[ImGuiCol_SeparatorActive] = rgba(ui_col::ACCENT);
    colors[ImGuiCol_ResizeGrip] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_ResizeGripHovered] = rgba(ui_col::ACCENT);
    colors[ImGuiCol_ResizeGripActive] = rgba(ui_col::ACCENT_HI);
    colors[ImGuiCol_Tab] = rgba(ui_col::CARD);
    colors[ImGuiCol_TabHovered] = rgba(ui_col::CARD_HOVER);
    colors[ImGuiCol_TabSelected] = rgba(ui_col::CARD_HOVER);
    colors[ImGuiCol_TextSelectedBg] = ImGui::ColorConvertU32ToFloat4((ui_col::ACCENT & 0x00FFFFFF) | 0x66000000);
    colors[ImGuiCol_NavCursor] = rgba(ui_col::ACCENT);
    colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.55f);
    style.ScaleAllSizes(scale);
    style.FontScaleMain = scale;
    if (style.MouseCursorScale < 1) style.MouseCursorScale = 1;  // it's rounded down, below 100 % the mouse would be gone
    ImGui::GetIO().ConfigDebugHighlightIdConflicts = false;  // a player should never see ImGui's programmer popup
}

const ui_fonts &ui_font() { return g_fonts; }

// UI scale: the layout is authored for 1080p; it grows with the back buffer height (never below 1) times the player's own
// "UI size" (config ui_scale, percent). Style sizes and font sizes are re-applied whenever it changes.
static volatile float g_user_scale = 1.0f;
static float g_scale = 1.0f, g_applied_scale;
float ui_scale() { return g_scale; }
void ui_set_user_scale(float scale) { g_user_scale = scale < 0.6f ? 0.6f : scale > 2.0f ? 2.0f : scale; }
float ui_user_scale() { return g_user_scale; }

static void ensure_look(float screen_h) {
    void *ctx = ImGui::GetCurrentContext();
    if (g_fonts_ctx != ctx) {
        g_fonts_ctx = ctx;
        g_applied_scale = 0;
        g_fonts.regular = add_font("ot-regular", "segoeui.ttf", 18);
        g_fonts.semibold = add_font("ot-semibold", "seguisb.ttf", 18);
        g_fonts.bold = add_font("ot-bold", "segoeuib.ttf", 18);
        if (!g_fonts.semibold) g_fonts.semibold = g_fonts.regular;
        if (!g_fonts.bold) g_fonts.bold = g_fonts.semibold;
        if (g_fonts.regular) ImGui::GetIO().FontDefault = g_fonts.regular;  // from the next frame (name tags too)
    }
    float screen_scale = screen_h > 1080 ? screen_h / 1080.0f : 1.0f;
    float scale = screen_scale * g_user_scale;
    scale = floorf(scale * 20 + 0.5f) / 20;  // 5 % steps: no re-layout every frame while a window is being resized
    if (scale == g_applied_scale) return;
    g_applied_scale = g_scale = scale;
    apply_theme(scale);
    if (g_host)
        g_host->log("[core] ui: scale %.2f (screen %.0f px high, UI size %.0f%%)", (double)scale, (double)screen_h,
                    (double)g_user_scale * 100);
}

// Kicked / banned notice (net::removed, docs/04 "Admin"). Shown with the UI open or not; dismissed with OK (UI mode) and,
// for a kick, after 30 s. The net side has already closed the session and paused auto-connect: this only displays.
static void draw_removal(const ot_ui_ctx *ui) {
    static unsigned seen;
    static double shown_at;
    static net::removal removal;
    static bool visible;
    unsigned seq = g_removal.seq();
    if (seq != seen && g_removal.read(&removal)) {
        seen = seq;
        visible = true;
        shown_at = ImGui::GetTime();
    }
    if (!visible) return;
    bool banned = removal.kind == otp::RM_BANNED;
    if (!banned && ImGui::GetTime() - shown_at > 30) {
        visible = false;
        return;
    }
    const ui_fonts &fonts = ui_font();
    ImGui::SetNextWindowPos(ImVec2(ui->screen_w * 0.5f, ui->screen_h * 0.3f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(480, 0), ImGuiCond_Always);
    ImGui::Begin("###ot_removal", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImDrawList *draw = ImGui::GetWindowDrawList();
    ImVec2 window_pos = ImGui::GetWindowPos(), window_size = ImGui::GetWindowSize();
    unsigned tint = banned ? ui_col::BAD : ui_col::WARN;
    draw->AddRectFilled(window_pos, ImVec2(window_pos.x + 6, window_pos.y + window_size.y), tint, ImGui::GetStyle().WindowRounding,
                        ImDrawFlags_RoundCornersLeft);
    ImGui::PushFont(fonts.bold, 24);
    ImGui::PushStyleColor(ImGuiCol_Text, tint);
    ImGui::TextUnformatted(ui_icon::WARNING);
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::TextUnformatted(banned ? "Banned from the server" : "Kicked from the server");
    ImGui::PopFont();
    if (removal.reason[0]) {
        ImGui::PushStyleColor(ImGuiCol_Text, ui_col::MUTED);
        ImGui::TextWrapped("Reason: %s", removal.reason);
        ImGui::PopStyleColor();
    }
    ImGui::Spacing();
    ImGui::TextWrapped("You can keep driving in single player. Multiplayer is off.");
    ImGui::Spacing();
    if (ui->ui_open) {
        if (ImGui::Button("OK", ImVec2(120, 0))) visible = false;
    } else {
        ImGui::TextDisabled("F2, then OK, to dismiss.");
    }
    ImGui::End();
}

// ---- UI mode (F2 panel / chat) ----
static bool host_has_modes() {
    return g_host && g_host->size >= offsetof(ot_host, ui_set_chat_key) + sizeof g_host->ui_set_chat_key;
}
int ui_mode(const ot_ui_ctx *ui) {
    if (!ui->ui_open) return OT_UI_CLOSED;
    return host_has_modes() && ui->ui_mode == OT_UI_CHAT ? OT_UI_CHAT : OT_UI_PANEL;
}
static volatile bool g_plugin_capture;
void ui_set_plugin_capture(bool on) { g_plugin_capture = on; }
bool ui_plugin_capture() { return g_plugin_capture; }
bool ui_request_mode(int mode) {
    if (!host_has_modes()) return false;
    g_host->ui_request_mode(mode);
    return true;
}
bool ui_set_chat_key(int vk) {
    if (!host_has_modes()) return false;
    g_host->ui_set_chat_key(vk);
    return true;
}

// ---- lifecycle ----
void ui_init(const ot_host *host) {
    g_host = host;
    menu_init(host);  // registers the main panel first (drawn under the notice)
    ui_register(draw_removal);
}

void ui_shutdown() {
    menu_shutdown();  // stops the server browser thread
    AcquireSRWLockExclusive(&g_callback_lock);
    g_callback_count = 0;
    ReleaseSRWLockExclusive(&g_callback_lock);
    AcquireSRWLockExclusive(&g_queue_lock);
    g_queued = 0;
    ReleaseSRWLockExclusive(&g_queue_lock);
}

// ---- ot_core_ui ----
static int guarded_look(float screen_h) {
    static bool dead;
    if (dead) return 0;
    __try {
        ensure_look(screen_h);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        dead = true;
        if (g_host) g_host->log("[core] ui: font/theme setup faulted (0x%08lx); core UI off", GetExceptionCode());
        return 0;
    }
}

static int guarded_callback(ui_draw_fn fn, const ot_ui_ctx *ui) {
    __try {
        fn(ui);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (g_host) g_host->log("[core] ui: draw callback %p faulted (0x%08lx); removed", (void *)fn, GetExceptionCode());
        return 0;
    }
}

static volatile LONG g_ui_open;
static volatile ULONGLONG g_ui_seen_ms;
bool ui_is_open() { return g_ui_open && GetTickCount64() - g_ui_seen_ms < 1000; }

void ui_draw(const ot_ui_ctx *ui) {
    g_ui_open = ui->ui_open != 0;
    g_ui_seen_ms = GetTickCount64();
    // Each dll has its own ImGui globals and CRT heap: adopt the host's context and allocator first.
    ImGui::SetAllocatorFunctions((ImGuiMemAllocFunc)ui->alloc_fn, (ImGuiMemFreeFunc)ui->free_fn, ui->alloc_user);
    ImGui::SetCurrentContext((ImGuiContext *)ui->imgui_ctx);
    if (!guarded_look(ui->screen_h)) return;
    ui_draw_fn callbacks[32];
    AcquireSRWLockShared(&g_callback_lock);
    int count = g_callback_count;
    memcpy(callbacks, g_callbacks, count * sizeof callbacks[0]);
    ReleaseSRWLockShared(&g_callback_lock);
    for (int i = 0; i < count; i++) {
        ImGuiErrorRecoveryState state;
        ImGui::ErrorRecoveryStoreState(&state);
        if (!guarded_callback(callbacks[i], ui)) {
            ImGui::ErrorRecoveryTryToRecoverState(&state);
            ui_unregister(callbacks[i]);
        }
    }
}

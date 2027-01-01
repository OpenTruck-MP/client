// Chat window in the overlay (docs/14 "Chat"), render thread. Bottom left: the last lines, fading out when nobody types;
// with the chat key (OT_UI_CHAT) or F2 open, the whole history (scrollable) plus an input box (with F2, only beside the panel,
// hidden when there's no room). Enter sends (and closes chat
// mode), Esc closes. After a / the commands that fit show above the box (chat_complete.h): Tab fills in, Up/Down picks. Lines come from net/chat.cpp; sending goes back as a `chat say` command (ui_post_command).
#include "chat_ui.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <float.h>

#include "imgui.h"
#include "ui.h"
#include "menu.h"
#include "../net/chat.h"
#include "chat_complete.h"
#include "shared/otp.h"

static chat::history g_lines;  // render thread's copy
static unsigned g_seq;
static char g_input[otp::MAX_CHAT + 1];
static int g_last_mode = OT_UI_CLOSED;
static bool g_scroll_down;
static bool g_enabled = true;  // config ui_chat (draw the window at all)

constexpr uint64_t SHOW_MS = 10000, FADE_MS = 2000;  // closed: a line stays 10 s, then fades out over 2 s
constexpr int SHOW_CLOSED = 8;                       // closed: at most this many recent lines

static ImU32 rgb_color(uint32_t rgb, float alpha) {
    return IM_COL32((rgb >> 16) & 0xff, (rgb >> 8) & 0xff, rgb & 0xff, (int)(255 * alpha));
}
static ImU32 with_alpha(ImU32 col, float alpha) {
    return (col & 0x00ffffff) | ((ImU32)(((col >> 24) & 0xff) * alpha) << 24);
}

// A chat line is coloured segments ("[Role] ", "Name: ", text) word-wrapped as one string at the content width, so wrapped
// lines start at the left edge (ImGui's TextWrapped after SameLine would indent them under the name).
struct segments {
    char text[400];
    int len = 0, count = 0;
    int start[6];
    ImU32 col[6];
    void add(ImU32 c, const char *s) {
        if (count == 6) return;
        start[count] = len;
        col[count++] = c;
        len += snprintf(text + len, sizeof text - len, "%s", s);
        if (len >= (int)sizeof text) len = sizeof text - 1;
    }
};
static void draw_segments(const segments &line) {
    ImFont *font = ImGui::GetFont();
    float size = ImGui::GetFontSize(), width = ImGui::GetContentRegionAvail().x, line_h = ImGui::GetTextLineHeight();
    ImDrawList *draw = ImGui::GetWindowDrawList();
    ImVec2 pos = ImGui::GetCursorScreenPos();
    const char *text = line.text, *end = line.text + line.len, *at = text;
    int rows = 0;
    while (at < end) {
        const char *wrap = font->CalcWordWrapPosition(size, at, end, width);
        if (wrap == at) wrap = at + 1;  // a word wider than the window: at least one byte per row
        float x = pos.x;
        for (int i = 0; i < line.count; i++) {  // the parts of [at, wrap) in each segment's colour
            const char *seg_a = text + line.start[i], *seg_b = i + 1 < line.count ? text + line.start[i + 1] : end;
            const char *a = seg_a > at ? seg_a : at, *b = seg_b < wrap ? seg_b : wrap;
            if (a >= b) continue;
            draw->AddText(font, size, ImVec2(x, pos.y + rows * line_h), line.col[i], a, b);
            x += font->CalcTextSizeA(size, FLT_MAX, 0, a, b).x;
        }
        rows++;
        at = wrap;
        while (at < end && *at == ' ') at++;  // no leading space on a wrapped row
    }
    ImGui::Dummy(ImVec2(width, rows * line_h));
}

static void draw_line(const chat::line &item, float alpha) {
    segments line;
    auto seg = [&](ImU32 col, const char *text) { line.add(col, text); };
    char buf[64];
    ImU32 text_col = with_alpha(ui_col::TEXT, alpha);
    switch (item.kind) {
    case chat::SERVER:
        seg(with_alpha(ui_col::ACCENT, alpha), "[Server] ");
        text_col = with_alpha(ui_col::ACCENT_HI, alpha);
        break;
    case chat::SYSTEM:
    case chat::LOCAL: text_col = with_alpha(ui_col::WARN, alpha); break;
    case chat::PRIVATE:
        seg(with_alpha(0xFFDC8CFF, alpha), item.outgoing ? "[PM to " : "[PM from ");
        seg(with_alpha(0xFFDC8CFF, alpha), item.peer);
        seg(with_alpha(0xFFDC8CFF, alpha), "] ");
        text_col = with_alpha(0xFFF0C8FF, alpha);
        break;
    default:
        if (item.role[0]) {
            snprintf(buf, sizeof buf, "[%s] ", item.role);
            seg(rgb_color(item.role_rgb, alpha), buf);
        }
        snprintf(buf, sizeof buf, "%s: ", item.name);
        seg(rgb_color(item.name_rgb == otp::NAME_RGB_DEFAULT ? 0xffffff : item.name_rgb, alpha), buf);
        break;
    }
    line.add(text_col, item.text);
    draw_segments(line);
}

// ---- filling in commands ----
constexpr int SHOW_SUGGESTIONS = 8, SHOW_USAGE = 3;
static chat_complete::command_list g_commands;
static std::vector<chat_complete::named_player> g_players;
static unsigned g_commands_seq;
static chat_complete::answer g_fits;  // for g_fits_line
static std::string g_fits_line;
static int g_picked;

static void find_fits() {
    bool changed = chat::read_commands(&g_commands, &g_players, &g_commands_seq);
    if (!changed && g_fits_line == g_input) return;
    std::string was = (size_t)g_picked < g_fits.suggestions.size() && g_fits_line == g_input ? g_fits.suggestions[g_picked].text : "";
    g_fits_line = g_input;
    g_fits = chat_complete::complete(g_commands, g_players, g_fits_line);
    g_picked = 0;
    for (size_t i = 0; i < g_fits.suggestions.size(); i++)
        if (g_fits.suggestions[i].text == was) g_picked = (int)i;  // the list came again while picking
}
static int fits_rows() {
    int suggestions = (int)g_fits.suggestions.size();
    return suggestions ? (suggestions < SHOW_SUGGESTIONS ? suggestions : SHOW_SUGGESTIONS) : (int)g_fits.usage.size() < SHOW_USAGE ? (int)g_fits.usage.size() : SHOW_USAGE;
}
static void draw_fits(float s) {
    ImDrawList *draw = ImGui::GetWindowDrawList();
    float line_h = ImGui::GetTextLineHeight(), width = ImGui::GetContentRegionAvail().x;
    int rows = fits_rows(), count = (int)g_fits.suggestions.size();
    int first = g_picked < rows ? 0 : g_picked - rows + 1;
    for (int row = 0; row < rows; row++) {
        ImVec2 pos = ImGui::GetCursorScreenPos(), end(pos.x + width, pos.y + line_h);
        ImGui::PushClipRect(pos, end, true);
        if (count) {
            const chat_complete::suggestion &item = g_fits.suggestions[first + row];
            bool picked = first + row == g_picked;
            if (picked) draw->AddRectFilled(pos, end, ui_col::CARD_HOVER, 4 * s);
            draw->AddText(ImVec2(pos.x + 6 * s, pos.y), picked ? ui_col::ACCENT : ui_col::TEXT, item.shown.c_str());
            float help_x = pos.x + 6 * s + ImGui::CalcTextSize(item.shown.c_str()).x + 14 * s;
            draw->AddText(ImVec2(help_x > pos.x + 130 * s ? help_x : pos.x + 130 * s, pos.y), ui_col::DIM, item.help.c_str());
            if (row == rows - 1 && count > rows) {
                char more[24];
                snprintf(more, sizeof more, "%d of %d", g_picked + 1, count);
                draw->AddText(ImVec2(end.x - ImGui::CalcTextSize(more).x - 6 * s, pos.y), ui_col::MUTED, more);
            }
        } else {
            draw->AddText(ImVec2(pos.x + 6 * s, pos.y), ui_col::MUTED, g_fits.usage[row].c_str());
        }
        ImGui::PopClipRect();
        ImGui::Dummy(ImVec2(width, line_h));
    }
}
static int on_input(ImGuiInputTextCallbackData *data) {
    int count = (int)g_fits.suggestions.size();
    if (!count || g_fits_line != std::string(data->Buf, data->BufTextLen)) return 0;  // typed since: the next frame knows
    if (data->EventFlag == ImGuiInputTextFlags_CallbackHistory) {
        g_picked = (g_picked + (data->EventKey == ImGuiKey_UpArrow ? count - 1 : 1)) % count;
    } else if (data->EventFlag == ImGuiInputTextFlags_CallbackCompletion) {
        const chat_complete::suggestion &item = g_fits.suggestions[g_picked];
        std::string line = g_fits_line.substr(0, g_fits.from) + item.text + (item.more ? " " : "");
        if ((int)line.size() >= data->BufSize) return 0;
        data->DeleteChars(0, data->BufTextLen);
        data->InsertChars(0, line.c_str());
    }
    return 0;
}

static void draw_chat(const ot_ui_ctx *ui) {
    if (chat::read(&g_lines, &g_seq)) g_scroll_down = true;
    int mode = ui_mode(ui);
    if (mode == OT_UI_CHAT && ui_plugin_capture()) mode = OT_UI_CLOSED;  // a plugin borrowed chat mode's input (no chat box)
    bool typing = mode != OT_UI_CLOSED;
    bool opened = mode == OT_UI_CHAT && g_last_mode != OT_UI_CHAT;
    g_last_mode = mode;
    if (!g_enabled && mode != OT_UI_CHAT) return;

    float s = ui_scale();
    uint64_t now = GetTickCount64();
    int first = 0;
    float max_alpha = 1;
    if (!typing) {  // only recent lines, fading
        max_alpha = 0;
        first = g_lines.count > SHOW_CLOSED ? g_lines.count - SHOW_CLOSED : 0;
        while (first < g_lines.count && now - g_lines.lines[first].at_ms >= SHOW_MS + FADE_MS) first++;
        if (first == g_lines.count) return;
        for (int i = first; i < g_lines.count; i++) {
            uint64_t age = now - g_lines.lines[i].at_ms;
            float a = age <= SHOW_MS ? 1.0f : 1.0f - (float)(age - SHOW_MS) / FADE_MS;
            if (a > max_alpha) max_alpha = a;
        }
    }

    float width = 520 * s, history_h = 230 * s;
    float panel_x0, panel_y0, panel_x1, panel_y1;
    if (menu_panel_rect(&panel_x0, &panel_y0, &panel_x1, &panel_y1)) {  // F2 open: stay in the space left of the panel
        float room = panel_x0 - 32 * s;
        if (room < 300 * s) return;  // too narrow (small screen or big UI size): no chat while the panel is open
        if (width > room) width = room;
    }
    ImGui::SetNextWindowPos(ImVec2(16 * s, ui->screen_h - 150 * s), ImGuiCond_Always, ImVec2(0, 1));
    ImGui::SetNextWindowSize(ImVec2(width, 0), ImGuiCond_Always);  // height 0 = fit the content every frame
    ImGui::SetNextWindowBgAlpha(typing ? 0.85f : 0.45f * max_alpha);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                             ImGuiWindowFlags_NoNav;
    if (!typing) flags |= ImGuiWindowFlags_NoInputs;
    ImGui::PushFont(ui_font().regular, 17);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 3 * s));
    if (!ImGui::Begin("##ot_chat", nullptr, flags)) {
        ImGui::End();
        ImGui::PopStyleVar();
        ImGui::PopFont();
        return;
    }
    if (typing) {
        find_fits();
        int rows = fits_rows();
        static int s_rows;
        if (rows != s_rows) s_rows = rows, g_scroll_down = true;  // the newest lines stay above the list
        if (rows) history_h -= rows * (ImGui::GetTextLineHeight() + ImGui::GetStyle().ItemSpacing.y);  // the window stays as big as it is
        ImGui::BeginChild("##lines", ImVec2(width - ImGui::GetStyle().WindowPadding.x * 2, history_h));
        if (!g_lines.count) ImGui::TextDisabled("No messages yet.");
        for (int i = 0; i < g_lines.count; i++) draw_line(g_lines.lines[i], 1.0f);
        if (g_scroll_down || opened) ImGui::SetScrollHereY(1.0f);
        g_scroll_down = false;
        ImGui::EndChild();
        draw_fits(s);

        if (opened) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        bool enter = ImGui::InputTextWithHint("##input", "Say something (/help for commands)", g_input, sizeof g_input,
                                              ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackCompletion |
                                                  ImGuiInputTextFlags_CallbackHistory,
                                              on_input);
        if (enter) {
            if (g_input[0]) {
                char line[16 + sizeof g_input];
                snprintf(line, sizeof line, "chat say %s", g_input);
                ui_post_command(line);
                g_input[0] = 0;
            }
            if (mode == OT_UI_CHAT) ui_request_mode(OT_UI_CLOSED);
            else ImGui::SetKeyboardFocusHere(-1);  // panel: keep typing
        }
        if (mode == OT_UI_CHAT && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ui_request_mode(OT_UI_CLOSED);
        if (mode == OT_UI_CHAT) {
            ImGui::PushStyleColor(ImGuiCol_Text, ui_col::DIM);
            ImGui::TextUnformatted(g_fits.suggestions.empty() ? "Enter: send   Esc: close   F2: menu" : "Tab: fill in   Up/Down: pick   Enter: send   Esc: close");
            ImGui::PopStyleColor();
        }
    } else {
        for (int i = first; i < g_lines.count; i++) {
            uint64_t age = now - g_lines.lines[i].at_ms;
            draw_line(g_lines.lines[i], age <= SHOW_MS ? 1.0f : 1.0f - (float)(age - SHOW_MS) / FADE_MS);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopFont();
}

void chat_ui_init() {
    char value[8];
    g_enabled = !(ui_config_read("ui_chat", value, sizeof value) && value[0] == '0');
    ui_register(draw_chat);
}
void chat_ui_shutdown() { ui_unregister(draw_chat); }
void chat_ui_set_enabled(bool on) { g_enabled = on; }
bool chat_ui_enabled() { return g_enabled; }

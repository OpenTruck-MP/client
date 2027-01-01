// The opentruck main panel (F2): a launcher-style window with a sidebar (Servers / Players / Report problem / Settings /
// Console), the community server browser (servers.cpp) and the connection status; plus, with the panel closed, a small status
// bar and join/leave toasts.
// See menu.h; threads: ui.h (draw on the render thread, act through ui_post_command, read the game thread's data through
// ui_shared snapshots). All geometry is authored for 1080p and goes through scaled() (ui_scale()).
#define IMGUI_DEFINE_MATH_OPERATORS
#include "menu.h"
#include "menu_draw.h"
#include "menu_pages.h"
#include "logo.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>

#include "imgui.h"
#include "../net/net.h"
#include "servers.h"
#include "nametags.h"
#include "../net/update.h"
#include "../net/logsend.h"
#include "../net/identity.h"
#include "../net/server_password.h"
#include "../net/srv.h"
#include "../net/recovery_key.h"
#include "shared/otp.h"
#include "shared/games.h"
#include "shared/password.h"

static const ot_host *g_host;

// ---- data published by the game thread ----
struct menu_snapshot {
    bool active;                  // a session exists (joining or joined)
    uint16_t my_id;               // 0 until joined
    char status[192];
    int remote_count;
    uint16_t ids[32];
    char names[32][otp::MAX_NAME + 1];
    int pings[32], my_ping;       // ms, -1 = unknown (older server or client)
    float game_fps;
    bool have_server;             // host/port/name below are the live session's
    char host[64];
    uint16_t port;
    char name[otp::MAX_NAME + 1];
    bool untrusted;               // stopped: not the server we know
    bool old_server;              // stopped: only has the old login, ask once
    bool wants_password;          // stopped: `question` is what it said
    net::password_question question;
    uint8_t recovery_state;       // otp::RS_*, what the server says about our recovery code
    uint64_t tick;                // GetTickCount64 at publish: stale = no game frames (main menu)
};
static ui_shared<menu_snapshot> g_menu_snapshot;

void menu_frame(const ot_state *s) {
    static double next_publish, fps_start_time;
    static uint64_t fps_start_frame;
    static float game_fps;
    if (s->time_s - fps_start_time >= 1.0) {
        if (fps_start_time > 0) game_fps = (float)((double)(s->frame - fps_start_frame) / (s->time_s - fps_start_time));
        fps_start_time = s->time_s;
        fps_start_frame = s->frame;
    }
    if (s->time_s < next_publish) return;
    next_publish = s->time_s + 0.1;  // 10 Hz is plenty for a status panel
    menu_snapshot snap;
    memset(&snap, 0, sizeof snap);
    snap.active = net::active();
    snap.my_id = net::my_id();
    snap.my_ping = net::ping(snap.my_id);
    snprintf(snap.status, sizeof snap.status, "%s", net::status_text());
    snap.remote_count = net::remotes(snap.ids, 32);
    for (int i = 0; i < snap.remote_count; i++) {
        const char *name = net::remote_name(snap.ids[i]);
        snprintf(snap.names[i], sizeof snap.names[i], "%s", name ? name : "?");
        snap.pings[i] = net::ping(snap.ids[i]);
    }
    snap.game_fps = game_fps;
    net::persist session;
    if (net::get_persist(&session)) {
        snap.have_server = true;
        snprintf(snap.host, sizeof snap.host, "%s", session.host);
        snap.port = session.port;
        snprintf(snap.name, sizeof snap.name, "%s", session.name);
    }
    snap.untrusted = net::untrusted();
    snap.old_server = net::old_server();
    snap.wants_password = net::wants_password(&snap.question);
    snap.recovery_state = net::recovery_state();
    snap.tick = GetTickCount64();
    g_menu_snapshot.publish(snap);
}

static ImVec2 g_panel_min, g_panel_max;  // render thread: the panel's rect this frame (menu_panel_rect)
static bool g_panel_shown;

// ---- settings (config.ini), read at init on the game thread, then owned by the render thread ----
static char g_name[otp::MAX_NAME + 1], g_list_url[256];
static bool g_autoconnect = true, g_toasts_on = true, g_status_bar_on = true, g_upload_logs = true;
static int g_public_map;    // 0 on, 1 minimal, 2 off
static bool g_map_notice;   // they haven't been told yet that they're on the public map

static void read_settings() {
    char value[256];
    if (ui_config_read("name", value, sizeof value)) {
        snprintf(g_name, sizeof g_name, "%s", value);
    } else {
        DWORD size = sizeof g_name;
        if (!GetComputerNameA(g_name, &size)) snprintf(g_name, sizeof g_name, "player");
    }
    g_autoconnect = !ui_config_read("autoconnect", value, sizeof value) || atoi(value) != 0;
    g_toasts_on = !ui_config_read("ui_toasts", value, sizeof value) || atoi(value) != 0;
    g_status_bar_on = !ui_config_read("ui_statusbar", value, sizeof value) || atoi(value) != 0;
    g_upload_logs = !ui_config_read("upload_logs", value, sizeof value) || atoi(value) != 0;
    // the same rules as config_load: nothing there = on, something we don't know = off
    g_public_map = !ui_config_read("public_map", value, sizeof value) || !_stricmp(value, "on") || !strcmp(value, "1") ? 0
                   : !_stricmp(value, "minimal")                                                                       ? 1
                                                                                                                       : 2;
    g_map_notice = !ui_config_read("map_notice", value, sizeof value);
    if (ui_config_read("ui_scale", value, sizeof value) && atoi(value) > 0) ui_set_user_scale(atoi(value) / 100.0f);
    ui_config_read("server_list", g_list_url, sizeof g_list_url);
}

// ---- drawing helpers ----
// 1080p pixels -> screen pixels
float scaled(float px) { return px * ui_scale(); }
ImVec2 scaled_vec(float x, float y) { return ImVec2(x * ui_scale(), y * ui_scale()); }
static ImFont *font_or_default(ImFont *font) { return font ? font : ImGui::GetFont(); }

// px are 1080p sizes (scaled here), like PushFont's
void text_at(ImDrawList *draw, ImFont *font, float px, ImVec2 pos, ImU32 color, const char *text, const char *end) {
    draw->AddText(font_or_default(font), scaled(px), pos, color, text, end);
}
ImVec2 text_size(ImFont *font, float px, const char *text, const char *end) {
    return font_or_default(font)->CalcTextSizeA(scaled(px), FLT_MAX, 0, text, end);
}
// Text clipped to max_w with "..." (drawn at pos)
void text_fit(ImDrawList *draw, ImFont *font, float px, ImVec2 pos, ImU32 color, const char *text, float max_w) {
    if (text_size(font, px, text).x <= max_w) {
        text_at(draw, font, px, pos, color, text);
        return;
    }
    char clipped[256];
    size_t len = strlen(text);
    if (len > sizeof clipped - 4) len = sizeof clipped - 4;
    while (len > 0) {
        len--;
        while (len > 0 && ((unsigned char)text[len] & 0xC0) == 0x80) len--;  // don't cut a UTF-8 sequence
        memcpy(clipped, text, len);
        strcpy(clipped + len, "...");
        if (text_size(font, px, clipped).x <= max_w) break;
    }
    text_at(draw, font, px, pos, color, clipped);
}
ImU32 alpha(ImU32 color, float factor) {  // color with its alpha multiplied by factor
    unsigned a = (unsigned)((color >> 24) * (factor < 0 ? 0 : factor > 1 ? 1 : factor));
    return (color & 0x00FFFFFF) | (a << 24);
}

static void label(ImFont *font, float px, ImU32 color, const char *fmt, ...) {
    char text[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    ImGui::PushFont(font, px);
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

bool button(const char *text, ImVec2 size, button_style style, bool enabled) {
    const ui_fonts &fonts = ui_font();
    unsigned normal, hovered, pressed, text_color;
    if (!enabled) style = BUTTON_GHOST;  // a disabled accent button reads as "clickable": grey it out
    switch (style) {
    case BUTTON_ACCENT:
        normal = ui_col::ACCENT;
        hovered = ui_col::ACCENT_HI;
        pressed = ui_col::ACCENT_LO;
        text_color = 0xFF140F0C;
        break;
    case BUTTON_DANGER:
        normal = 0xFF3A3AB4;
        hovered = ui_col::BAD;
        pressed = 0xFF2A2A8C;
        text_color = ui_col::TEXT;
        break;
    default:
        normal = ui_col::CARD_HOVER;
        hovered = ui_col::LINE;
        pressed = ui_col::DIM;
        text_color = ui_col::TEXT;
        break;
    }
    ImGui::PushFont(fonts.semibold, 16);
    ImGui::PushStyleColor(ImGuiCol_Button, normal);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hovered);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, pressed);
    ImGui::PushStyleColor(ImGuiCol_Text, text_color);
    ImGui::BeginDisabled(!enabled);
    bool clicked = ImGui::Button(text, size);
    ImGui::EndDisabled();
    ImGui::PopStyleColor(4);
    ImGui::PopFont();
    return clicked;
}

static ImU32 name_color(const char *name) {  // stable avatar colour per name
    static const ImU32 PALETTE[] = {0xFF1A8CFF, 0xFFE0A040, 0xFF6BD94D, 0xFFD070C0, 0xFF5A5AF2, 0xFF40C8E0, 0xFFF08060, 0xFF90A0FF};
    return PALETTE[otp::fnv1a(name, strlen(name)) % (sizeof PALETTE / sizeof PALETTE[0])];
}

static void avatar(ImDrawList *draw, ImVec2 center, float radius_px, const char *name) {  // radius_px: 1080p radius
    const ui_fonts &fonts = ui_font();
    draw->AddCircleFilled(center, scaled(radius_px), name_color(name), 32);
    char initial[8] = "?";
    if (name[0]) {  // first UTF-8 character, upper-cased if ASCII
        int len = 1;
        while (name[len] && ((unsigned char)name[len] & 0xC0) == 0x80 && len < 4) len++;
        memcpy(initial, name, len);
        initial[len] = 0;
        if (len == 1 && initial[0] >= 'a' && initial[0] <= 'z') initial[0] -= 32;
    }
    float px = radius_px * 1.05f;
    ImVec2 initial_size = text_size(fonts.bold, px, initial);
    text_at(draw, fonts.bold, px, ImVec2(center.x - initial_size.x * 0.5f, center.y - initial_size.y * 0.5f), 0xFF140F0C, initial);
}

static void keycap(ImDrawList *draw, ImVec2 pos, const char *key, const char *after) {  // [F2] after
    const ui_fonts &fonts = ui_font();
    ImVec2 key_size = text_size(fonts.semibold, 13, key);
    ImVec2 cap_max = pos + ImVec2(key_size.x + scaled(16), scaled(22));
    draw->AddRect(pos, cap_max, ui_col::LINE, scaled(5), scaled(1.5f));
    text_at(draw, fonts.semibold, 13, pos + scaled_vec(8, 3), ui_col::MUTED, key);
    if (after) text_at(draw, fonts.regular, 14, ImVec2(cap_max.x + scaled(8), pos.y + scaled(2)), ui_col::DIM, after);
}

// ---- panel state (render thread) ----
enum page_id { P_SERVERS, P_PLAYERS, P_SETTINGS, P_CONSOLE, P_REPORT, P_PLUGIN };
static int g_page = P_SERVERS;
static std::string g_plugin;  // P_PLUGIN: whose page
static servers::snapshot g_servers;  // last read (copied only when it changes)
static unsigned g_servers_seq;

// Game frames stop on the main menu, so a stale snapshot means "no profile loaded" (commands would wait until one is).
static bool in_game(const menu_snapshot &snap) { return snap.tick && GetTickCount64() - snap.tick < 1500; }

static void join(const menu_snapshot &snap, const char *host, uint16_t port) {
    char command[200], port_text[8] = "";  // port 0 = none given: the domain says which (net/srv.h)
    if (snap.active) ui_post_command("net disconnect");
    snprintf(command, sizeof command, "net connect %s %u %s", host, port, g_name);
    ui_post_command(command);
    // remember it: auto-connect rejoins this server next time
    if (port) snprintf(port_text, sizeof port_text, "%u", port);
    ui_config_write("server", host);
    ui_config_write("port", port_text);
    ui_post_command("config refresh");
}

static bool is_current(const menu_snapshot &snap, const servers::entry &entry) {
    return snap.have_server && snap.port == entry.port && !_stricmp(snap.host, entry.host);
}

static const char *entry_title(const servers::entry &entry) {
    return entry.name[0] ? entry.name : entry.live_name[0] ? entry.live_name : entry.host;
}

// Name of the server we're on: the list's name if it's listed, else the address
static const char *server_name(const char *host, uint16_t port) {
    if (servers::seq() != g_servers_seq) g_servers_seq = servers::read(&g_servers);
    for (int i = 0; i < g_servers.count; i++)
        if (g_servers.entries[i].port == port && !_stricmp(g_servers.entries[i].host, host)) return entry_title(g_servers.entries[i]);
    return host;
}
static const char *current_server_name(const menu_snapshot &snap) { return server_name(snap.host, snap.port); }

// ---- toasts (join/leave/connect), drawn on the foreground with the panel open or not ----
struct toast {
    char text[120];
    ImU32 tint;
    const char *icon;
    double start_time;
};
static toast g_toasts[5];
static int g_toast_count;

static void toast_push(ImU32 tint, const char *icon, const char *fmt, ...) {
    if (!g_toasts_on) return;
    if (g_toast_count == 5) {
        memmove(&g_toasts[0], &g_toasts[1], 4 * sizeof g_toasts[0]);
        g_toast_count--;
    }
    toast &added = g_toasts[g_toast_count++];
    va_list args;
    va_start(args, fmt);
    vsnprintf(added.text, sizeof added.text, fmt, args);
    va_end(args);
    added.tint = tint;
    added.icon = icon;
    added.start_time = ImGui::GetTime();
}

// Compare the roster with the last snapshot: who joined, who left, did we connect or drop.
static void watch_roster(const menu_snapshot &snap, unsigned seq) {
    static unsigned last_seq;
    static bool initialized;
    static uint16_t my_id, ids[32];
    static char names[32][otp::MAX_NAME + 1];
    static int count;
    if (seq == last_seq) return;
    last_seq = seq;
    if (initialized) {
        if (!my_id && snap.my_id) {
            toast_push(ui_col::GOOD, ui_icon::WIFI, "Connected to %s", current_server_name(snap));
            if (g_map_notice && g_toasts_on && g_public_map == 0) {  // once
                g_map_notice = false;
                ui_config_write("map_notice", "1");
                toast_push(ui_col::ACCENT, ui_icon::GLOBE, "You're on the live map at opentruck.xyz/map (F2, Settings to hide)");
            }
        } else if (my_id && !snap.my_id) {
            toast_push(ui_col::BAD, ui_icon::WIFI, "Disconnected from the server");
        } else if (my_id && snap.my_id) {  // same session: diff the roster (a fresh join lists everyone; don't toast those)
            for (int i = 0; i < snap.remote_count; i++) {
                bool had = false;
                for (int k = 0; k < count; k++) had |= ids[k] == snap.ids[i];
                if (!had) toast_push(ui_col::ACCENT, ui_icon::CONTACT, "%s joined", snap.names[i]);
            }
            for (int k = 0; k < count; k++) {
                bool still_here = false;
                for (int i = 0; i < snap.remote_count; i++) still_here |= ids[k] == snap.ids[i];
                if (!still_here) toast_push(ui_col::DIM, ui_icon::CONTACT, "%s left", names[k]);
            }
        }
    }
    initialized = true;
    my_id = snap.my_id;
    count = snap.remote_count;
    memcpy(ids, snap.ids, sizeof ids);
    memcpy(names, snap.names, sizeof names);
}

static void draw_toasts(const ot_ui_ctx *ui, float top) {
    const ui_fonts &fonts = ui_font();
    ImDrawList *draw = ImGui::GetForegroundDrawList();
    double now = ImGui::GetTime();
    const float LIFE = 5.0f, FADE = 0.35f;
    int kept = 0;
    for (int i = 0; i < g_toast_count; i++)
        if (now - g_toasts[i].start_time < LIFE) g_toasts[kept++] = g_toasts[i];
    g_toast_count = kept;
    float y = top;
    for (int i = g_toast_count - 1; i >= 0; i--) {  // newest on top
        const toast &shown = g_toasts[i];
        float age = (float)(now - shown.start_time);
        float opacity = age < FADE ? age / FADE : age > LIFE - FADE ? (LIFE - age) / FADE : 1.0f;
        float width = text_size(fonts.semibold, 16, shown.text).x + scaled(66), height = scaled(44);
        float x = ui->screen_w * 0.5f - width * 0.5f;
        float slide = (1 - opacity) * scaled(-8);
        ImVec2 box_min(x, y + slide), box_max(x + width, y + slide + height);
        draw->AddRectFilled(box_min + scaled_vec(0, 3), box_max + scaled_vec(0, 3), alpha(0xFF000000, 0.35f * opacity), scaled(22));  // shadow
        draw->AddRectFilled(box_min, box_max, alpha(ui_col::PANEL, 0.96f * opacity), scaled(22));
        draw->AddRect(box_min, box_max, alpha(ui_col::LINE, opacity), scaled(22), scaled(1));
        draw->AddCircleFilled(box_min + scaled_vec(24, 22), scaled(13), alpha(shown.tint, 0.25f * opacity), 24);
        ImVec2 icon_size = text_size(fonts.regular, 15, shown.icon);
        text_at(draw, fonts.regular, 15, box_min + scaled_vec(24, 22) - icon_size * 0.5f + scaled_vec(0, 1), alpha(shown.tint, opacity),
                shown.icon);
        text_at(draw, fonts.semibold, 16, box_min + scaled_vec(46, 12), alpha(ui_col::TEXT, opacity), shown.text);
        y += height + scaled(8);
    }
}

// ---- status bar (panel closed): who's on, and that F2 opens the panel ----
static ImU32 ping_color(int ms) { return ms < 80 ? ui_col::GOOD : ms < 160 ? ui_col::WARN : ui_col::BAD; }
static float draw_status_bar(const ot_ui_ctx *ui, const menu_snapshot &snap) {
    if (!g_status_bar_on || !in_game(snap)) return scaled(12);
    const ui_fonts &fonts = ui_font();
    ImDrawList *draw = ImGui::GetForegroundDrawList();
    char text[160], ping[16] = "";
    if (snap.my_ping >= 0) snprintf(ping, sizeof ping, "%d ms", snap.my_ping);
    ImU32 dot;
    if (snap.my_id) {
        snprintf(text, sizeof text, "%s  -  %d player%s", current_server_name(snap), snap.remote_count + 1, snap.remote_count ? "s" : "");
        dot = ui_col::GOOD;
    } else if (snap.active) {
        snprintf(text, sizeof text, "Connecting...");
        dot = ui_col::WARN;
    } else {
        snprintf(text, sizeof text, "Single player");
        dot = ui_col::DIM;
    }
    ImVec2 text_dim = text_size(fonts.semibold, 14, text), key_dim = text_size(fonts.semibold, 12, "F2");
    float name_w = text_dim.x;
    if (ping[0]) text_dim.x += scaled(12) + text_size(fonts.semibold, 14, ping).x;
    float width = scaled(30) + text_dim.x + scaled(14) + key_dim.x + scaled(14) + scaled(10), height = scaled(28);
    ImVec2 bar_min(ui->screen_w * 0.5f - width * 0.5f, scaled(10)), bar_max = bar_min + ImVec2(width, height);
    draw->AddRectFilled(bar_min, bar_max, alpha(ui_col::PANEL, 0.82f), scaled(14));
    draw->AddCircleFilled(bar_min + scaled_vec(16, 14), scaled(4), dot, 12);
    text_at(draw, fonts.semibold, 14, bar_min + scaled_vec(28, 5), ui_col::TEXT, text);
    if (ping[0]) text_at(draw, fonts.semibold, 14, bar_min + ImVec2(scaled(40) + name_w, scaled(5)), ping_color(snap.my_ping), ping);
    ImVec2 key_min(bar_min.x + scaled(30) + text_dim.x + scaled(12), bar_min.y + scaled(5)),
        key_max = key_min + ImVec2(key_dim.x + scaled(12), scaled(18));
    draw->AddRect(key_min, key_max, ui_col::DIM, scaled(4), scaled(1.2f));
    text_at(draw, fonts.semibold, 12, key_min + scaled_vec(6, 2), ui_col::MUTED, "F2");
    return bar_max.y + scaled(10);
}

// ---- Add server popup ----
static void add_server_popup() {
    static char host[64], port[8];
    if (ImGui::IsWindowAppearing()) host[0] = port[0] = 0;
    const ui_fonts &fonts = ui_font();
    ImGui::PushFont(fonts.bold, 22);
    ImGui::TextUnformatted("Add a server");
    ImGui::PopFont();
    label(fonts.regular, 15, ui_col::MUTED, "It goes into your favourites and stays in the list. Leave the port empty if you didn't get one.");
    ImGui::Spacing();
    ImGui::SetNextItemWidth(scaled(300));
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::InputTextWithHint("##host", "Address (IP or host name)", host, sizeof host, ImGuiInputTextFlags_CharsNoBlank);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(scaled(90));
    ImGui::InputTextWithHint("##port", "Port", port, sizeof port, ImGuiInputTextFlags_CharsDecimal);
    ImGui::Spacing();
    if (char *colon = strchr(host, ':')) {  // pasted as host:port
        snprintf(port, sizeof port, "%.7s", colon + 1);
        *colon = 0;
        ImGui::SetKeyboardFocusHere(-1);
    }
    int port_number = atoi(port);
    bool ok = host[0] && (port[0] ? port_number > 0 && port_number < 65536 : true);
    if (button("Add", scaled_vec(120, 0), BUTTON_ACCENT, ok) || (ok && ImGui::IsKeyPressed(ImGuiKey_Enter))) {
        servers::add_favorite(host, (uint16_t)port_number);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (button("Cancel", scaled_vec(120, 0), BUTTON_GHOST) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
}

// Which server the password box is for. It opens before joining one with a lock, and again when the server says no.
static struct {
    char host[64], name[64], said[96];
    uint16_t port;
    bool open;
} g_ask;
static void ask_password(const char *host, uint16_t port, const char *name, const char *said) {
    snprintf(g_ask.host, sizeof g_ask.host, "%s", host);
    snprintf(g_ask.name, sizeof g_ask.name, "%s", name);
    snprintf(g_ask.said, sizeof g_ask.said, "%s", said);
    g_ask.port = port;
    g_ask.open = true;
}
static void password_popup(const menu_snapshot &snap, bool can_join) {
    static char text[password::MAX_LENGTH + 1];
    static bool keep = true, show;
    if (ImGui::IsWindowAppearing()) {
        SecureZeroMemory(text, sizeof text);
        show = false;
        ImGui::SetKeyboardFocusHere();
    }
    const ui_fonts &fonts = ui_font();
    ImGui::PushFont(fonts.bold, 22);
    ImGui::TextUnformatted("Password");
    ImGui::PopFont();
    label(fonts.regular, 15, ui_col::MUTED, "%s", g_ask.name);
    if (g_ask.said[0]) label(fonts.regular, 15, ui_col::BAD, "%s", g_ask.said);
    ImGui::Spacing();
    ImGui::SetNextItemWidth(scaled(340));
    ImGui::InputTextWithHint("##password", "Password of this server", text, sizeof text, show ? 0 : ImGuiInputTextFlags_Password);
    ImGui::Checkbox("Show it", &show);
    ImGui::SameLine(0, scaled(20));
    ImGui::Checkbox("Remember it on this PC", &keep);
    bool good = password::text_ok(text);
    if (text[0] && !good) label(fonts.regular, 15, ui_col::BAD, "Only English letters, digits, spaces and signs.");
    ImGui::Spacing();
    bool close = false;
    if (button("Join", scaled_vec(120, 0), BUTTON_ACCENT, good && can_join) || (good && can_join && ImGui::IsKeyPressed(ImGuiKey_Enter))) {
        server_password::set(server_password::address_of(g_ask.host, g_ask.port), text, keep);  // not in the command, those are logged
        join(snap, g_ask.host, g_ask.port);
        close = true;
    }
    ImGui::SameLine();
    if (button("Cancel", scaled_vec(120, 0), BUTTON_GHOST) || ImGui::IsKeyPressed(ImGuiKey_Escape)) close = true;
    if (close) {
        SecureZeroMemory(text, sizeof text);
        ImGui::CloseCurrentPopup();
    }
}
static void join_or_ask(const menu_snapshot &snap, const servers::entry &entry) {
    if (servers::needs_password(entry)) ask_password(entry.host, entry.port, entry_title(entry), "");
    else join(snap, entry.host, entry.port);
}

// ---- pages ----
void page_header(const char *title, const char *subtitle) {
    const ui_fonts &fonts = ui_font();
    ImGui::PushFont(fonts.bold, 30);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    if (subtitle) label(fonts.regular, 16, ui_col::MUTED, "%s", subtitle);
    ImGui::Dummy(scaled_vec(0, 6));
}

// A full-width status banner (tinted card) with an optional button on its right
static void banner(ImU32 tint, const char *icon, const char *title, const char *subtitle, float button_w, const char *button_text,
                   button_style style, bool *clicked) {
    const ui_fonts &fonts = ui_font();
    ImDrawList *draw = ImGui::GetWindowDrawList();
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float width = ImGui::GetContentRegionAvail().x, height = scaled(subtitle ? 64.0f : 48.0f);
    button_w = scaled(button_w);
    draw->AddRectFilled(pos, pos + ImVec2(width, height), alpha(tint, 0.15f), scaled(10));
    draw->AddRectFilled(pos, pos + ImVec2(scaled(4), height), tint, scaled(10), ImDrawFlags_RoundCornersLeft);
    text_at(draw, fonts.regular, 22, pos + ImVec2(scaled(18), (height - scaled(22)) * 0.5f), tint, icon);
    float text_x = scaled(52), text_y = scaled(subtitle ? 12.0f : 14.0f);
    text_fit(draw, fonts.semibold, 17, pos + ImVec2(text_x, text_y), ui_col::TEXT, title, width - text_x - button_w - scaled(30));
    if (subtitle)
        text_fit(draw, fonts.regular, 15, pos + ImVec2(text_x, text_y + scaled(22)), ui_col::MUTED, subtitle,
                 width - text_x - button_w - scaled(30));
    if (button_text) {
        ImGui::SetCursorScreenPos(pos + ImVec2(width - button_w - scaled(14), (height - scaled(36)) * 0.5f));
        *clicked = button(button_text, ImVec2(button_w, scaled(36)), style);
    }
    ImGui::SetCursorScreenPos(pos);
    ImGui::Dummy(ImVec2(width, height));
    ImGui::Dummy(scaled_vec(0, 2));
}

// Small rounded label at x on a server card. Returns its width.
static float card_chip(ImDrawList *draw, ImVec2 pos, const char *text, ImU32 fill, ImU32 color) {
    const ui_fonts &fonts = ui_font();
    float width = text_size(fonts.semibold, 12, text).x + scaled(14);
    draw->AddRectFilled(pos, pos + ImVec2(width, scaled(18)), fill, scaled(9));
    text_at(draw, fonts.semibold, 12, pos + scaled_vec(7, 2), color, text);
    return width;
}

// The row of tags at the bottom of a card, from what the server says it does. draw null = only: is there one?
static bool card_tags(ImDrawList *draw, ImVec2 pos, float max_w, const servers::server_info &info) {
    struct tag {
        const char *text;
        bool on;
        ImU32 color;
    };
    const tag tags[] = {
        {servers::mode_name(info.mode), info.mode != otp::SM_NONE, ui_col::ACCENT_HI},
        {"Old server", info.old, ui_col::WARN},
        {"Password", (info.flags & otp::IF_PASSWORD) != 0, ui_col::BAD},
        {"Allowlist", (info.flags & otp::IF_ALLOWLIST) != 0, ui_col::BAD},
        {"AI traffic", (info.flags & otp::IF_TRAFFIC) != 0, ui_col::MUTED},
        {"Plugins", (info.flags & otp::IF_PLUGINS) != 0, ui_col::MUTED},
        {"Speed limit", (info.flags & otp::IF_SPEED_LIMIT) != 0, ui_col::MUTED},
        {"Fatigue", (info.flags & otp::IF_FATIGUE) != 0, ui_col::MUTED},
        {"Fines", (info.flags & otp::IF_FINES) != 0, ui_col::MUTED},
        {"Fuel use", (info.flags & otp::IF_FUEL) != 0, ui_col::MUTED},
    };
    float x = pos.x;
    for (const tag &t : tags) {
        if (!t.on) continue;
        if (!draw) return true;
        if (x + text_size(ui_font().semibold, 12, t.text).x + scaled(14) > pos.x + max_w) break;
        x += card_chip(draw, ImVec2(x, pos.y), t.text, alpha(t.color, 0.15f), t.color) + scaled(6);
    }
    return false;
}

static void server_card(const menu_snapshot &snap, const servers::entry &entry, int index, bool can_join, int *context_index) {
    const ui_fonts &fonts = ui_font();
    ImDrawList *draw = ImGui::GetWindowDrawList();
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float width = ImGui::GetContentRegionAvail().x, height = scaled(card_tags(nullptr, ImVec2(), 0, entry.info) ? 100 : 76);
    bool current = is_current(snap, entry);
    bool hovered = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(pos, pos + ImVec2(width, height));
    draw->AddRectFilled(pos, pos + ImVec2(width, height), hovered ? ui_col::CARD_HOVER : ui_col::CARD, scaled(10));
    if (current) draw->AddRect(pos, pos + ImVec2(width, height), ui_col::GOOD, scaled(10), scaled(1.5f));

    // status dot
    bool our_game = entry.info.game == games::running().id;
    ImU32 dot = entry.state == servers::Q_ONLINE ? (entry.proto == otp::VERSION && our_game ? ui_col::GOOD : ui_col::WARN)
                : entry.state == servers::Q_WAIT ? ui_col::DIM
                                                 : ui_col::BAD;
    ImVec2 dot_center = pos + ImVec2(scaled(24), height * 0.5f);
    if (entry.state == servers::Q_WAIT) {
        float phase = (float)fmod(ImGui::GetTime() * 2.0, 2.0 * 3.14159);
        draw->AddCircleFilled(dot_center, scaled(5 + 2 * (0.5f + 0.5f * sinf(phase))), alpha(ui_col::DIM, 0.3f), 16);
    } else if (entry.state == servers::Q_ONLINE) {
        draw->AddCircleFilled(dot_center, scaled(9), alpha(dot, 0.2f), 16);
    }
    draw->AddCircleFilled(dot_center, scaled(5), dot, 16);

    // right side: [players] [ping] [star] [Join]
    const float button_w = scaled(112), right = pos.x + width - scaled(16);
    float x_button = right - button_w;
    float x_star = x_button - scaled(40);
    float x_ping = x_star - scaled(70);
    float x_players = x_ping - scaled(104);
    float center_y = pos.y + height * 0.5f;
    char text[64];
    if (entry.state == servers::Q_ONLINE) {
        snprintf(text, sizeof text, "%u / %u", entry.players, entry.max_players);
        text_at(draw, fonts.regular, 16, ImVec2(x_players, center_y - scaled(19)), ui_col::MUTED, ui_icon::PEOPLE);
        text_at(draw, fonts.semibold, 17, ImVec2(x_players + scaled(24), center_y - scaled(20)), ui_col::TEXT, text);
        float fill = entry.max_players ? (float)entry.players / entry.max_players : 0;
        ImVec2 bar_min(x_players, center_y + scaled(8)), bar_max(x_players + scaled(84), center_y + scaled(13));
        draw->AddRectFilled(bar_min, bar_max, ui_col::LINE, scaled(3));
        if (fill > 0)
            draw->AddRectFilled(bar_min, ImVec2(bar_min.x + (bar_max.x - bar_min.x) * (fill > 1 ? 1 : fill), bar_max.y),
                                fill >= 1 ? ui_col::BAD : fill > 0.8f ? ui_col::WARN : ui_col::ACCENT, scaled(3));
        snprintf(text, sizeof text, "%d ms", entry.ping_ms);
        text_at(draw, fonts.semibold, 16, ImVec2(x_ping, center_y - scaled(10)), ping_color(entry.ping_ms), text);
    } else {
        const char *state = entry.state == servers::Q_WAIT       ? "Checking..."
                            : entry.state == servers::Q_BAD_HOST ? "Unknown address"
                                                                 : "Offline";
        ImVec2 state_size = text_size(fonts.semibold, 16, state);
        text_at(draw, fonts.semibold, 16, ImVec2(x_star - scaled(16) - state_size.x, center_y - scaled(10)),
                entry.state == servers::Q_WAIT ? ui_col::DIM : ui_col::BAD, state);
    }

    // star (favourite toggle)
    ImGui::SetCursorScreenPos(ImVec2(x_star, center_y - scaled(16)));
    ImGui::PushID(index);
    ImGui::PushStyleColor(ImGuiCol_Button, 0u);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ui_col::LINE);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ui_col::DIM);
    ImGui::PushStyleColor(ImGuiCol_Text, entry.favorite ? ui_col::ACCENT : ui_col::DIM);
    ImGui::PushFont(fonts.regular, 17);
    if (ImGui::Button(entry.favorite ? ui_icon::STAR : ui_icon::STAR_OUTLINE, scaled_vec(32, 32))) {
        if (entry.favorite) servers::remove_favorite(entry.host, entry.port);
        else servers::add_favorite(entry.host, entry.port);
    }
    ImGui::PopFont();
    ImGui::PopStyleColor(4);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip(entry.favorite ? "Remove from favourites" : "Add to favourites");

    // join / leave
    ImGui::SetCursorScreenPos(ImVec2(x_button, center_y - scaled(19)));
    bool joinable = servers::joinable(entry);
    if (current) {
        if (button("Leave", ImVec2(button_w, scaled(38)), BUTTON_DANGER)) ui_post_command("net disconnect");
    } else {
        snprintf(text, sizeof text, "%s  Join", ui_icon::PLAY);
        if (button(text, ImVec2(button_w, scaled(38)), BUTTON_ACCENT, joinable && can_join)) join_or_ask(snap, entry);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (entry.state == servers::Q_ONLINE && entry.proto != otp::VERSION)
                ImGui::SetTooltip("This server runs protocol %u, your client speaks %u", entry.proto, otp::VERSION);
            else if (entry.state == servers::Q_ONLINE && !our_game)
                ImGui::SetTooltip("This server is for %s", games::get((games::id_t)entry.info.game).name);
            else if (entry.state == servers::Q_ONLINE && entry.players >= entry.max_players) ImGui::SetTooltip("Server is full");
            else if (entry.state != servers::Q_ONLINE) ImGui::SetTooltip("The server isn't answering");
            else if (!can_join) ImGui::SetTooltip("Load your profile first (you're on the main menu)");
        }
    }
    ImGui::PopID();

    // left: name, tag and region chips, description
    float text_x = pos.x + scaled(46), max_w = x_players - text_x - scaled(16);
    const char *title = entry_title(entry);
    if (entry.info.flags & otp::IF_PASSWORD) {
        text_at(draw, fonts.regular, 15, ImVec2(text_x, pos.y + scaled(17)), ui_col::BAD, ui_icon::LOCK);
        text_x += scaled(24);
        max_w -= scaled(24);
    }
    float title_w = max_w - (entry.tag != servers::TAG_NONE ? scaled(70) : 0);  // a long name never pushes the tag out
    text_fit(draw, fonts.semibold, 19, ImVec2(text_x, pos.y + scaled(14)), ui_col::TEXT, title, title_w);
    float shown_w = text_size(fonts.semibold, 19, title).x;
    float chip_x = text_x + (shown_w < title_w ? shown_w : title_w) + scaled(10);
    if (entry.tag != servers::TAG_NONE) {
        bool official = entry.tag == servers::TAG_OFFICIAL;
        ImVec2 chip(chip_x, pos.y + scaled(17));
        float chip_w = card_chip(draw, chip, official ? "Official" : "Verified", official ? ui_col::ACCENT : alpha(ui_col::GOOD, 0.19f),
                                 official ? ui_col::BG : ui_col::GOOD);
        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(chip, chip + ImVec2(chip_w, scaled(18))))
            ImGui::SetTooltip(official ? "Run by the opentruck team" : "Run by someone we trust");
        chip_x += chip_w + scaled(6);
    }
    if (entry.region[0] && chip_x + scaled(60) < text_x + max_w)
        card_chip(draw, ImVec2(chip_x, pos.y + scaled(17)), entry.region, alpha(ui_col::ACCENT, 0.19f), ui_col::ACCENT_HI);
    if (entry.info.flags & otp::IF_PASSWORD) {  // the rows below the name start at the left again
        text_x -= scaled(24);
        max_w += scaled(24);
    }
    card_tags(draw, ImVec2(text_x, pos.y + scaled(68)), max_w, entry.info);
    const char *desc = entry.info.desc[0] ? entry.info.desc : entry.desc;
    if (desc[0]) {
        text_fit(draw, fonts.regular, 15, ImVec2(text_x, pos.y + scaled(42)), ui_col::MUTED, desc, max_w);
    } else {
        snprintf(text, sizeof text, "%s", srv::address(entry.host, entry.port).c_str());
        text_fit(draw, fonts.regular, 15, ImVec2(text_x, pos.y + scaled(42)), ui_col::DIM, text, max_w);
    }

    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) *context_index = index;
    if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && !current && joinable && can_join)
        join_or_ask(snap, entry);
    ImGui::SetCursorScreenPos(pos);
    ImGui::Dummy(ImVec2(width, height));
}

static servers::filter g_filter;
constexpr int FILTER_FROM = 5;  // fewer servers than this don't need one

static void filter_row() {
    ImGui::Dummy(scaled_vec(0, 2));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ui_col::CARD);  // on the page itself, not on a card like in the settings
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ui_col::CARD_HOVER);
    ImGui::SetNextItemWidth(scaled(260));
    ImGui::InputTextWithHint("##find", "Search", g_filter.text, sizeof g_filter.text);
    ImGui::SameLine(0, scaled(10));
    ImGui::SetNextItemWidth(scaled(150));
    if (ImGui::BeginCombo("##kind", g_filter.mode ? servers::mode_name(g_filter.mode) : "Any kind")) {
        for (uint8_t mode = 0; mode <= otp::SM_ROLEPLAY; mode++)
            if (ImGui::Selectable(mode ? servers::mode_name(mode) : "Any kind", g_filter.mode == mode)) g_filter.mode = mode;
        ImGui::EndCombo();
    }
    ImGui::SameLine(0, scaled(16));
    ImGui::Checkbox("Has players", &g_filter.with_players);
    ImGui::SameLine(0, scaled(16));
    ImGui::Checkbox("I can join", &g_filter.can_join);
    ImGui::PopStyleColor(2);
    ImGui::Dummy(scaled_vec(0, 2));
}

static void page_servers(const menu_snapshot &snap) {
    const ui_fonts &fonts = ui_font();
    servers::viewed();
    if (servers::seq() != g_servers_seq) g_servers_seq = servers::read(&g_servers);
    bool can_join = in_game(snap);

    // header row: title left, buttons right
    ImVec2 top = ImGui::GetCursorScreenPos();
    float width = ImGui::GetContentRegionAvail().x;
    page_header("Servers", "Community servers. Pick one and drive.");
    ImVec2 after_header = ImGui::GetCursorScreenPos();
    char text[96];
    ImGui::SetCursorScreenPos(ImVec2(top.x + width - scaled(300), top.y + scaled(6)));
    snprintf(text, sizeof text, "%s  Add server", ui_icon::ADD);
    if (button(text, scaled_vec(150, 38), BUTTON_GHOST)) ImGui::OpenPopup("add_server");
    ImGui::SameLine(0, scaled(10));
    snprintf(text, sizeof text, "%s  Refresh", ui_icon::REFRESH);
    if (button(text, scaled_vec(140, 38), BUTTON_GHOST, !g_servers.busy)) servers::refresh(true);
    ImGui::SetCursorScreenPos(after_header);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, scaled_vec(24, 22));
    if (ImGui::BeginPopupModal("add_server", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize)) {
        add_server_popup();
        ImGui::EndPopup();
    }
    static uint32_t seen_question;
    if (snap.wants_password && snap.question.seq != seen_question) {
        seen_question = snap.question.seq;
        ask_password(snap.question.host, snap.question.port, server_name(snap.question.host, snap.question.port), snap.question.text);
    }
    if (g_ask.open) ImGui::OpenPopup("password");
    g_ask.open = false;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("password", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize)) {
        password_popup(snap, can_join);
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();

    // connection banner
    bool clicked = false;
    if (snap.my_id) {
        char title[160], subtitle[96];
        snprintf(title, sizeof title, "Playing on %s", current_server_name(snap));
        snprintf(subtitle, sizeof subtitle, "%d player%s online  -  you are #%u as %s", snap.remote_count + 1,
                 snap.remote_count ? "s" : "", snap.my_id, snap.name);
        banner(ui_col::GOOD, ui_icon::WIFI, title, subtitle, 130, "Disconnect", BUTTON_DANGER, &clicked);
        if (clicked) ui_post_command("net disconnect");
    } else if (snap.active) {
        banner(ui_col::WARN, ui_icon::REFRESH, "Connecting...", snap.status, 110, "Cancel", BUTTON_GHOST, &clicked);
        if (clicked) ui_post_command("net disconnect");
    } else if (snap.old_server) {
        banner(ui_col::WARN, ui_icon::INFO, "Old server", "Its login is less safe. Only join if you know the host.", 110, "Join anyway", BUTTON_ACCENT, &clicked);
        if (clicked) ui_post_command("net trust");
    } else if (snap.untrusted) {
        banner(ui_col::BAD, ui_icon::INFO, "This may not be the server you know", "Its key changed or is missing. Ask the host if that's right before you trust it.", 110,
               "Trust it", BUTTON_DANGER, &clicked);
        if (clicked) ui_post_command("net trust");
    } else if (snap.wants_password) {
        banner(ui_col::WARN, ui_icon::LOCK, server_name(snap.question.host, snap.question.port), snap.question.text, 150, "Enter password",
               BUTTON_ACCENT, &clicked);
        if (clicked) ask_password(snap.question.host, snap.question.port, server_name(snap.question.host, snap.question.port), "");
    } else if (!can_join) {
        banner(ui_col::ACCENT, ui_icon::INFO, "Load your profile to join a server", "You can browse the list from here.", 0, nullptr,
               BUTTON_GHOST, &clicked);
    }

    if (g_servers.count >= FILTER_FROM) filter_row();
    else g_filter = {};

    // list
    float footer_h = scaled(26);
    ImGui::BeginChild("list", ImVec2(0, ImGui::GetContentRegionAvail().y - footer_h), ImGuiChildFlags_None);
    int context_index = -1;
    static int menu_index = -1;
    if (g_servers.count == 0) {
        ImDrawList *draw = ImGui::GetWindowDrawList();
        ImVec2 pos = ImGui::GetCursorScreenPos();
        float content_w = ImGui::GetContentRegionAvail().x;
        float y = pos.y + scaled(50);
        ImVec2 icon_size = text_size(fonts.regular, 48, ui_icon::GLOBE);
        text_at(draw, fonts.regular, 48, ImVec2(pos.x + (content_w - icon_size.x) * 0.5f, y), ui_col::DIM, ui_icon::GLOBE);
        const char *heading = g_servers.list_state == servers::L_LOADING ? "Loading the server list..." : "No servers yet";
        ImVec2 heading_size = text_size(fonts.semibold, 20, heading);
        text_at(draw, fonts.semibold, 20, ImVec2(pos.x + (content_w - heading_size.x) * 0.5f, y + scaled(70)), ui_col::TEXT, heading);
        const char *detail = g_servers.list_msg[0] ? g_servers.list_msg : "Add a server by its address, or set a server list in Settings.";
        heading_size = text_size(fonts.regular, 15, detail);
        float detail_x = heading_size.x < content_w ? pos.x + (content_w - heading_size.x) * 0.5f : pos.x;
        text_fit(draw, fonts.regular, 15, ImVec2(detail_x, y + scaled(102)), ui_col::MUTED, detail, content_w);
    }
    int shown = 0;
    for (int i = 0; i < g_servers.count; i++) {
        if (!servers::matches(g_filter, g_servers.entries[i])) continue;
        shown++;
        server_card(snap, g_servers.entries[i], i, can_join, &context_index);
        ImGui::Dummy(scaled_vec(0, 2));
    }
    if (g_servers.count && !shown) {
        label(fonts.regular, 16, ui_col::MUTED, "No server fits your filters.");
        if (button("Show all", scaled_vec(110, 0), BUTTON_GHOST)) g_filter = {};
    }
    if (context_index >= 0) {
        menu_index = context_index;
        ImGui::OpenPopup("card_ctx");
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, scaled_vec(8, 8));
    if (ImGui::BeginPopup("card_ctx")) {
        if (menu_index >= 0 && menu_index < g_servers.count) {
            const servers::entry &entry = g_servers.entries[menu_index];
            ImGui::TextDisabled("%s", srv::address(entry.host, entry.port).c_str());
            ImGui::Separator();
            if (ImGui::MenuItem(entry.favorite ? "Remove from favourites" : "Add to favourites")) {
                if (entry.favorite) servers::remove_favorite(entry.host, entry.port);
                else servers::add_favorite(entry.host, entry.port);
            }
            std::string address_key = server_password::address_of(entry.host, entry.port);
            if (server_password::get(address_key, nullptr) && ImGui::MenuItem("Forget the password")) server_password::forget(address_key);
            if (ImGui::MenuItem("Copy address")) {
                ImGui::SetClipboardText(srv::address(entry.host, entry.port).c_str());
            }
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    ImGui::EndChild();

    // footer
    int online = 0, players = 0;
    for (int i = 0; i < g_servers.count; i++)
        if (g_servers.entries[i].state == servers::Q_ONLINE) {
            online++;
            players += g_servers.entries[i].players;
        }
    char footer[256];
    if (g_servers.busy) {
        snprintf(footer, sizeof footer, "Checking servers...");
    } else if (g_servers.pinged_at) {
        unsigned ago = (unsigned)((GetTickCount64() - g_servers.pinged_at) / 1000);
        snprintf(footer, sizeof footer, "%d of %d online  -  %d player%s  -  updated %us ago%s%s", online, g_servers.count, players,
                 players == 1 ? "" : "s", ago, g_servers.list_state == servers::L_CACHED ? "  -  " : "",
                 g_servers.list_state == servers::L_CACHED ? g_servers.list_msg : "");
    } else {
        footer[0] = 0;
    }
    label(fonts.regular, 14, g_servers.list_state == servers::L_CACHED ? ui_col::WARN : ui_col::DIM, "%s", footer);
}

static void page_players(const menu_snapshot &snap) {
    const ui_fonts &fonts = ui_font();
    char subtitle[160];
    if (snap.my_id) snprintf(subtitle, sizeof subtitle, "%d on %s", snap.remote_count + 1, current_server_name(snap));
    else snprintf(subtitle, sizeof subtitle, "Join a server to see who's driving.");
    page_header("Players", subtitle);
    if (!snap.my_id) return;
    ImGui::BeginChild("players", ImVec2(0, 0));
    ImDrawList *draw = ImGui::GetWindowDrawList();
    for (int i = -1; i < snap.remote_count; i++) {  // -1 = ourselves
        const char *name = i < 0 ? snap.name : snap.names[i];
        uint16_t id = i < 0 ? snap.my_id : snap.ids[i];
        ImVec2 pos = ImGui::GetCursorScreenPos();
        float width = ImGui::GetContentRegionAvail().x, height = scaled(54);
        bool hovered = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(pos, pos + ImVec2(width, height));
        draw->AddRectFilled(pos, pos + ImVec2(width, height), hovered ? ui_col::CARD_HOVER : ui_col::CARD, scaled(10));
        avatar(draw, pos + ImVec2(scaled(30), height * 0.5f), 16, name);
        text_fit(draw, fonts.semibold, 17, pos + scaled_vec(58, 16), ui_col::TEXT, name, width - scaled(270));
        char id_text[16];
        snprintf(id_text, sizeof id_text, "#%u", id);
        ImVec2 id_size = text_size(fonts.regular, 15, id_text);
        float x = pos.x + width - scaled(18) - id_size.x;
        text_at(draw, fonts.regular, 15, ImVec2(x, pos.y + scaled(18)), ui_col::DIM, id_text);
        int ping = i < 0 ? snap.my_ping : snap.pings[i];
        if (ping >= 0) {  // a column of its own, left of the YOU chip and the id
            char ping_text[16];
            snprintf(ping_text, sizeof ping_text, "%d ms", ping);
            float ping_w = text_size(fonts.semibold, 15, ping_text).x;
            text_at(draw, fonts.semibold, 15, ImVec2(pos.x + width - scaled(140) - ping_w, pos.y + scaled(18)), ping_color(ping), ping_text);
        }
        if (i < 0) {
            ImVec2 you_size = text_size(fonts.semibold, 12, "YOU");
            ImVec2 chip_min(x - you_size.x - scaled(26), pos.y + scaled(17)), chip_max(x - scaled(12), pos.y + scaled(37));
            draw->AddRectFilled(chip_min, chip_max, alpha(ui_col::ACCENT, 0.19f), scaled(9));
            text_at(draw, fonts.semibold, 12, chip_min + scaled_vec(7, 3), ui_col::ACCENT_HI, "YOU");
        }
        ImGui::Dummy(ImVec2(width, height));
        ImGui::Dummy(scaled_vec(0, 1));
    }
    ImGui::EndChild();
}

// A settings group: title + body in a card. Call settings_end() after the body.
static ImVec2 g_group_start;
static void settings_begin(const char *icon, const char *title) {
    const ui_fonts &fonts = ui_font();
    ImGui::Dummy(scaled_vec(0, 4));
    g_group_start = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->ChannelsSplit(2);
    ImGui::GetWindowDrawList()->ChannelsSetCurrent(1);
    ImGui::Indent(scaled(18));
    ImGui::Dummy(scaled_vec(0, 8));
    ImGui::PushFont(fonts.semibold, 18);
    ImGui::PushStyleColor(ImGuiCol_Text, ui_col::ACCENT);
    ImGui::TextUnformatted(icon);
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
}
static void settings_end() {
    ImGui::Dummy(scaled_vec(0, 6));
    ImGui::Unindent(scaled(18));
    ImDrawList *draw = ImGui::GetWindowDrawList();
    draw->ChannelsSetCurrent(0);
    ImVec2 end = ImGui::GetCursorScreenPos();
    draw->AddRectFilled(g_group_start, ImVec2(g_group_start.x + ImGui::GetContentRegionAvail().x, end.y), ui_col::CARD, scaled(10));
    draw->ChannelsMerge();
}
static void hint(const char *text) { label(ui_font().regular, 14, ui_col::DIM, "%s", text); }

static void settings_recovery(uint8_t server_says) {
    const ui_fonts &fonts = ui_font();
    static char typed[80];
    static bool sure_new, sure_use;
    recovery_key::info info;
    recovery_key::status(&info);
    settings_begin(ui_icon::CHECK, "Recovery code");
    if (info.code[0]) {
        label(fonts.semibold, 20, ui_col::TEXT, "%s", info.code);
        hint("Write it on paper and keep it safe. Whoever has it can take your roles and money on every server, and I can't show it again.");
        if (button("I wrote it down", scaled_vec(160, 0))) ui_post_command("key recovery hide");
    } else {
        if (info.have) label(fonts.regular, 15, ui_col::TEXT, "You have one since %s.", info.since);
        hint("Gets your roles and money back if your player key is lost or stolen. Each server learns about it when you join.");
        if (button(!info.have ? "Make a code" : sure_new ? "Yes, make a new one" : "Make a new one", scaled_vec(180, 0), info.have ? BUTTON_GHOST : BUTTON_ACCENT)) {
            if (!info.have || sure_new) ui_post_command("key recovery make");
            sure_new = info.have && !sure_new;
        }
        if (sure_new) hint("Servers that know your old code keep it. Their hosts have to forget it first, so only do this if you lost your code.");
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - scaled(130));
        if (ImGui::InputTextWithHint("##recovery", "Your recovery code", typed, sizeof typed)) sure_use = false;
        ImGui::SameLine();
        if (button(sure_use ? "Yes, use it" : "Use it", scaled_vec(110, 0), sure_use ? BUTTON_DANGER : BUTTON_GHOST, typed[0] != 0)) {
            if (sure_use) {
                recovery_key::type(typed);
                SecureZeroMemory(typed, sizeof typed);
                ui_post_command("key recovery use");
            }
            sure_use = !sure_use;
        }
        if (sure_use) hint("Your old player key stops working on every server you join from now on. Only do this if it's lost or stolen.");
    }
    const char *says = server_says == otp::RS_OTHER  ? "This server knows another recovery code for you. If that wasn't you, tell the host, your key may be stolen."
                       : server_says == otp::RS_HOST ? "This server's host has to give you your old account back. Ask them."
                       : server_says == otp::RS_TIME ? "This server didn't take your recovery code. Check the clock of your PC and use the code again."
                                                     : nullptr;
    if (says) label(fonts.regular, 15, ui_col::BAD, "%s", says);
    if (info.text[0]) label(fonts.regular, 15, info.failed ? ui_col::BAD : ui_col::GOOD, "%s", info.text);
    settings_end();
}
static void page_settings(const menu_snapshot &snap) {
    const ui_fonts &fonts = ui_font();
    page_header("Settings", "Saved to config.ini right away.");
    ImGui::BeginChild("settings", ImVec2(0, 0));
    ImGui::PushItemWidth(scaled(320));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, scaled_vec(10, 10));

    settings_begin(ui_icon::CONTACT, "Profile");
    static char name[otp::MAX_NAME + 1];
    if (ImGui::IsWindowAppearing()) snprintf(name, sizeof name, "%s", g_name);
    ImGui::InputTextWithHint("##name", "Your name", name, sizeof name, ImGuiInputTextFlags_CharsNoBlank);
    ImGui::SameLine();
    bool changed = name[0] && strcmp(name, g_name);
    if (button("Save##name", scaled_vec(90, 0), BUTTON_ACCENT, changed)) {
        snprintf(g_name, sizeof g_name, "%s", name);
        ui_config_write("name", g_name);
        ui_post_command("config refresh");
    }
    hint("Shown above your truck. Used the next time you join.");
    settings_end();

    settings_begin(ui_icon::CHECK, "Player key");
    {
        identity::key_status key;
        identity::status(&key);
        label(fonts.regular, 15, ui_col::TEXT, "Your key ID: %s", key.key_id[0] ? key.key_id : "none");
        hint("Servers know you by this key. Your roles belong to it.");
        if (button("Link account", scaled_vec(130, 0), BUTTON_ACCENT, key.key_id[0] != 0)) ui_post_command("key link");
        if (key.link_code[0]) {
            ImGui::SameLine();
            if (button("Copy link", scaled_vec(110, 0), BUTTON_GHOST)) ImGui::SetClipboardText(key.link);
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            label(fonts.semibold, 17, ui_col::TEXT, "Code for the browser: %s", key.link_code);
        }
        hint("Adds this key to your account on client.opentruck.xyz. You don't need one to play.");
        if (button("Export key", scaled_vec(130, 0), BUTTON_GHOST, key.key_id[0] != 0)) ui_post_command("key export");
        hint("Saves it to your Documents folder. You need that file on another PC and after reinstalling Windows. Don't give it to anyone, they could play as you.");
        static char file[240];
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - scaled(130));
        ImGui::InputTextWithHint("##keyfile", "Path of an exported key file", file, sizeof file);
        ImGui::SameLine();
        if (button("Import", scaled_vec(100, 0), BUTTON_GHOST, file[0] != 0)) {
            char line[256];
            snprintf(line, sizeof line, "key import %s", file);
            ui_post_command(line);
            file[0] = 0;
        }
        hint("Replaces the key on this PC. The old one is kept next to it.");
        if (key.text[0]) label(fonts.regular, 15, key.failed ? ui_col::BAD : ui_col::GOOD, "%s", key.text);
    }
    settings_end();
    settings_recovery(snap.recovery_state);

    settings_begin(ui_icon::WIFI, "Connection");
    if (ImGui::Checkbox("Rejoin my last server when I load a profile", &g_autoconnect)) {
        ui_config_write("autoconnect", g_autoconnect ? "1" : "0");
        ui_post_command("config refresh");
    }
    hint("Joining from the server list makes that server the one to rejoin.");
    settings_end();

    settings_begin(ui_icon::GLOBE, "Server list");
    static char url[256];
    if (ImGui::IsWindowAppearing()) snprintf(url, sizeof url, "%s", g_list_url);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - scaled(120));
    ImGui::InputTextWithHint("##url", "https://.../servers.json (empty = https://client.opentruck.xyz/servers.json)", url, sizeof url);
    ImGui::SameLine();
    if (button("Save##url", scaled_vec(90, 0), BUTTON_ACCENT, strcmp(url, g_list_url) != 0)) {
        snprintf(g_list_url, sizeof g_list_url, "%s", url);
        ui_config_write("server_list", g_list_url);
        servers::refresh(true);
    }
    settings_end();

    settings_begin(ui_icon::REFRESH, "Updates");
    {
        char status[200];
        upd::status(status, sizeof status);
        label(fonts.regular, 15, ui_col::TEXT, "%s", status);
        bool enabled = upd::enabled(), auto_install = upd::autoinstall();
        if (ImGui::Checkbox("Install updates by myself", &auto_install)) {
            ui_config_write("auto_update", auto_install ? "1" : "0");
            ui_post_command("config refresh");
        }
        if (button("Check now", scaled_vec(120, 0), BUTTON_GHOST, enabled)) ui_post_command("update check");
        if (upd::available() && !auto_install) {
            ImGui::SameLine();
            if (button("Install", scaled_vec(120, 0), BUTTON_ACCENT, enabled)) ui_post_command("update install");
        }
        hint("Updates go in when you leave the server or restart the game.");
    }
    settings_end();

    settings_begin(ui_icon::GLOBE, "Live map and stats");
    {
        static const char *const VALUES[] = {"on", "minimal", "off"};
        static const char *const LABELS[] = {"On: show me on opentruck.xyz/map and count me", "Minimal: only count me and my finished jobs",
                                             "Off: send nothing"};
        ImGui::PushStyleColor(ImGuiCol_CheckMark, ui_col::ACCENT);  // the theme's dark tick is for orange boxes
        for (int i = 0; i < 3; i++)
            if (ImGui::RadioButton(LABELS[i], &g_public_map, i)) {
                ui_config_write("public_map", VALUES[i]);
                ui_post_command("config refresh");
            }
        ImGui::PopStyleColor();
        hint("The map shows your name, your truck and your server. Minimal sends no name, position or server.");
        hint("Please keep it on Minimal at least if you're okay with it! It's how we know if people like opentruck.");
    }
    settings_end();

    settings_begin(ui_icon::INFO, "Logs");
    {
        if (ImGui::Checkbox("Upload logs", &g_upload_logs)) {
            ui_config_write("upload_logs", g_upload_logs ? "1" : "0");
            ui_post_command("config refresh");
        }
        hint("Sends your opentruck and ATS log to the opentruck server about every five minutes so problems can be looked "
             "at. Your Windows user name and PC name are taken out. Your player name and key ID go with it.");
        char status[200];
        logsend::live_status(status, sizeof status);
        label(fonts.regular, 14, ui_col::MUTED, "Live upload: %s", status);
        logsend::report_state report;
        logsend::report_status(&report);
        bool busy = report.state == logsend::S_SENDING;
        if (button("Send logs", scaled_vec(130, 0), BUTTON_GHOST, !busy)) logsend::send(nullptr, nullptr, nullptr, true);
        if (report.state != logsend::S_IDLE && !report.report) {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::PushStyleColor(ImGuiCol_Text, report.state == logsend::S_SENT     ? ui_col::GOOD
                                                 : report.state == logsend::S_FAILED ? ui_col::BAD
                                                                                     : ui_col::MUTED);
            ImGui::TextUnformatted(report.text);
            ImGui::PopStyleColor();
        }
        hint("Sends the same logs once, kept for the developers. To say what went wrong, use Report problem.");
    }
    settings_end();

    settings_begin(ui_icon::SETTINGS, "Interface");
    static int percent = -1;
    if (percent < 0 || !ImGui::IsAnyItemActive()) percent = (int)(ui_user_scale() * 100 + 0.5f);
    ImGui::SliderInt("UI size", &percent, 60, 200, "%d%%");
    if (ImGui::IsItemDeactivatedAfterEdit()) {  // apply on release: re-scaling under the mouse while dragging fights the slider
        char value[8];
        snprintf(value, sizeof value, "%d", percent);
        ui_set_user_scale(percent / 100.0f);
        ui_config_write("ui_scale", value);
    }
    bool tags = nametags_enabled();
    if (ImGui::Checkbox("Name tags above players", &tags)) ui_post_command(tags ? "nametags on" : "nametags off");
    if (ImGui::Checkbox("Join and leave messages", &g_toasts_on)) ui_config_write("ui_toasts", g_toasts_on ? "1" : "0");
    if (ImGui::Checkbox("Status bar at the top of the screen", &g_status_bar_on))
        ui_config_write("ui_statusbar", g_status_bar_on ? "1" : "0");
    settings_end();

    ImGui::Dummy(scaled_vec(0, 8));
    label(fonts.regular, 13, ui_col::DIM, "opentruck  -  protocol v%u  -  Dear ImGui %s  -  %.0f fps render, %.0f fps game", otp::VERSION,
          IMGUI_VERSION, ImGui::GetIO().Framerate, snap.game_fps);
    ImGui::PopStyleVar();
    ImGui::PopItemWidth();
    ImGui::EndChild();
}

// Report problem: category, title, what happened, and the logs (logsend.h). The upload runs on a worker thread; the page
// shows its progress and the report id, and clears the form once it's sent.
static void page_report() {
    const ui_fonts &fonts = ui_font();
    page_header("Report a problem", "Tell us what went wrong. Your logs help us find it.");
    static const char *const CATEGORIES[] = {"Bug", "Crash", "Sync", "Performance", "Other"};
    static const char *const CATEGORY_IDS[] = {"bug", "crash", "sync", "performance", "other"};
    static int category = 0;
    static char title[121], note[2001];  // the server's limits are characters; bytes are never fewer
    static bool with_logs = true;
    static unsigned cleared_seq;
    logsend::report_state report;
    logsend::report_status(&report);
    if (report.state == logsend::S_SENT && report.report && report.seq != cleared_seq) {  // sent: start over
        cleared_seq = report.seq;
        category = 0;
        title[0] = note[0] = 0;
        with_logs = true;
    }
    bool busy = report.state == logsend::S_SENDING;

    ImGui::BeginChild("report", ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, scaled_vec(8, 8));
    label(fonts.semibold, 16, ui_col::TEXT, "What kind of problem?");
    for (int i = 0; i < 5; i++) {
        if (i) ImGui::SameLine();
        ImGui::PushID(i);
        if (button(CATEGORIES[i], scaled_vec(132, 34), category == i ? BUTTON_ACCENT : BUTTON_GHOST)) category = i;
        ImGui::PopID();
    }
    ImGui::Dummy(scaled_vec(0, 4));
    label(fonts.semibold, 16, ui_col::TEXT, "Title");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    ImGui::InputTextWithHint("##title", "One line, e.g. \"Other trucks jump on the highway\"", title, sizeof title);
    label(fonts.semibold, 16, ui_col::TEXT, "What happened?");
    ImGui::InputTextMultiline("##note", note, sizeof note, ImVec2(ImGui::GetContentRegionAvail().x, scaled(170)));
    label(fonts.regular, 13, ui_col::DIM, "%d / 2000", (int)strlen(note));
    ImGui::Checkbox("Include my logs", &with_logs);
    hint(with_logs ? "Your opentruck log from this game session, ATS's game.log.txt, a crash log from the last day, and your "
                     "settings. Your Windows user and PC name are removed."
                   : "Only your text, the build and your settings are sent.");
    ImGui::Dummy(scaled_vec(0, 4));
    bool ready = title[0] && !busy;
    char button_label[48];
    snprintf(button_label, sizeof button_label, "%s##send", busy ? "Sending..." : "Send report");
    if (button(button_label, scaled_vec(160, 40), BUTTON_ACCENT, ready)) logsend::send(CATEGORY_IDS[category], title, note, with_logs);
    if (!title[0] && !busy && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Give it a title first");
    if (report.state != logsend::S_IDLE && report.report) {
        ImGui::SameLine(0, scaled(16));
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + scaled(9));
        ImU32 color = report.state == logsend::S_SENT     ? ui_col::GOOD
                      : report.state == logsend::S_FAILED ? ui_col::BAD
                                                          : ui_col::MUTED;
        ImGui::PushFont(fonts.semibold, 16);
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::TextUnformatted(report.text);
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
    ImGui::PopStyleVar();
    ImGui::EndChild();
}

// Console: the core's log and a command line (same commands as cmd.txt; `help` lists them). Up/Down walk the history.
static char g_console_lines[CONSOLE_LINES][CONSOLE_COLS];
static int g_console_count;
static unsigned g_console_seq;
static uint64_t g_console_stick_until;  // until then, new lines scroll to the bottom (the output of a command just run)
static int g_last_page = -1;
static char g_history[32][256];
static int g_history_count, g_history_pos = -1;  // pos: -1 = editing a new line

static bool g_cursor_to_end;  // a preset filled the box: put the cursor after it instead of selecting it all

static int console_input_callback(ImGuiInputTextCallbackData *data) {
    if (data->EventFlag == ImGuiInputTextFlags_CallbackAlways) {
        if (g_cursor_to_end) {
            data->CursorPos = data->SelectionStart = data->SelectionEnd = data->BufTextLen;
            g_cursor_to_end = false;
        }
        return 0;
    }
    if (data->EventFlag != ImGuiInputTextFlags_CallbackHistory || !g_history_count) return 0;
    int pos = g_history_pos;
    if (data->EventKey == ImGuiKey_UpArrow) pos = pos < 0 ? g_history_count - 1 : pos > 0 ? pos - 1 : 0;
    else if (data->EventKey == ImGuiKey_DownArrow) pos = pos < 0 || pos + 1 >= g_history_count ? -1 : pos + 1;
    if (pos == g_history_pos) return 0;
    g_history_pos = pos;
    data->DeleteChars(0, data->BufTextLen);
    if (pos >= 0) data->InsertChars(0, g_history[pos]);
    return 0;
}

static ImU32 console_color(const char *line) {
    if (strstr(line, "cmd: ")) return ui_col::ACCENT_HI;
    if (strstr(line, "FAULT") || strstr(line, "FAILED") || strstr(line, "failed") || strstr(line, "unknown command") ||
        strstr(line, "refused"))
        return ui_col::BAD;
    if (strstr(line, "warning") || strstr(line, "WARN")) return ui_col::WARN;
    return ui_col::MUTED;
}

// Run a console line: post it to the game thread and remember it for Up/Down. `clear` only empties the view.
static void console_submit(const char *line) {
    char trimmed[256];
    snprintf(trimmed, sizeof trimmed, "%s", line);
    char *text = trimmed;
    while (*text == ' ') text++;
    for (char *end = text + strlen(text); end > text && end[-1] == ' ';) *--end = 0;
    if (!*text) return;
    if (!strcmp(text, "clear")) console_clear();
    else if (!ui_post_command(text)) console_push("[console] busy, try again");
    if (!g_history_count || strcmp(g_history[g_history_count - 1], text)) {
        if (g_history_count == 32) {
            memmove(g_history[0], g_history[1], sizeof g_history[0] * 31);
            g_history_count--;
        }
        snprintf(g_history[g_history_count++], sizeof g_history[0], "%s", text);
    }
    g_history_pos = -1;
    g_console_stick_until = GetTickCount64() + 1500;
}

// Preset buttons above the log. A command ending in a space needs arguments: it goes into the box instead of running.
struct console_preset {
    const char *label, *command;
};
static const console_preset PRESETS[] = {
    {"Help", "help"},
    {"Connection", "net status"},
    {"Position", "pos"},
    {"Damage", "damage"},
    {"Repair all", "repair all"},
    {"Weather", "weather"},
    {"Time of day", "clock"},
    {"Settings", "config"},
    {"Check for update", "update check"},
    {"Mark GPS spot", "gps mark"},
    {"Route to mark", "gps to mark"},
    {"Clear route", "gps clear"},
    {"Route to x z...", "gps to "},
    {"Connect to...", "net connect "},
    {"Disconnect", "net disconnect"},
};

static void page_console(const menu_snapshot &snap) {
    const ui_fonts &fonts = ui_font();
    page_header("Console", in_game(snap) ? "Same commands as cmd.txt. Type help for the list."
                                         : "Same commands as cmd.txt. They run once a profile is loaded. Type help for the list.");
    int count = console_read(g_console_lines, &g_console_seq);
    bool grew = count >= 0;
    if (count >= 0) g_console_count = count;

    static char line[256];
    static bool refocus = true;
    {
        float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, scaled_vec(6, 6));
        ImGui::PushFont(fonts.regular, 14);
        for (int i = 0; i < (int)(sizeof PRESETS / sizeof PRESETS[0]); i++) {
            const console_preset &preset = PRESETS[i];
            float width = text_size(fonts.semibold, 16, preset.label).x + scaled(26);  // button() draws semibold 16
            if (i > 0) {
                ImGui::SameLine();
                if (ImGui::GetCursorScreenPos().x + width > right) ImGui::NewLine();
            }
            ImGui::PushID(i);
            bool clicked = button(preset.label, ImVec2(width, scaled(30)), BUTTON_GHOST);
            ImGui::PopID();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", preset.command);
            if (!clicked) continue;
            size_t len = strlen(preset.command);
            if (preset.command[len - 1] == ' ') {
                snprintf(line, sizeof line, "%s", preset.command);
                refocus = g_cursor_to_end = true;
            } else {
                console_submit(preset.command);
            }
        }
        ImGui::PopFont();
        ImGui::PopStyleVar();
        ImGui::Dummy(scaled_vec(0, 2));
    }

    float input_h = ImGui::GetFrameHeight() + 2 * ImGui::GetStyle().ItemSpacing.y + scaled(2);  // dummy + input row below
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ui_col::CARD);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, scaled(10));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, scaled_vec(12, 10));
    ImGui::BeginChild("con_log", ImVec2(0, -input_h), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar(2);
    ImGui::PushFont(fonts.regular, 14);
    bool at_bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - scaled(4);
    ImGui::PushTextWrapPos(0.0f);
    for (int i = 0; i < g_console_count; i++) {  // few hundred lines: no clipper, so long lines can wrap
        ImGui::PushStyleColor(ImGuiCol_Text, console_color(g_console_lines[i]));
        ImGui::TextUnformatted(g_console_lines[i]);
        ImGui::PopStyleColor();
    }
    ImGui::PopTextWrapPos();
    if (grew && (at_bottom || GetTickCount64() < g_console_stick_until)) ImGui::SetScrollHereY(1.0f);
    if (ImGui::BeginPopupContextWindow("con_ctx")) {
        if (ImGui::MenuItem("Copy all")) {
            ImGui::LogToClipboard();
            for (int i = 0; i < g_console_count; i++) ImGui::LogText("%s\n", g_console_lines[i]);
            ImGui::LogFinish();
        }
        if (ImGui::MenuItem("Clear")) console_clear();
        ImGui::EndPopup();
    }
    ImGui::PopFont();
    ImGui::EndChild();
    ImGui::PopStyleColor();

    ImGui::Dummy(scaled_vec(0, 2));
    if (ImGui::IsWindowAppearing() || g_last_page != P_CONSOLE) refocus = true;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - scaled(100));
    if (refocus) {
        ImGui::SetKeyboardFocusHere();
        refocus = false;
    }
    bool enter = ImGui::InputTextWithHint("##cmd", "Command (e.g. net status, help)", line, sizeof line,
                                          ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackHistory |
                                              ImGuiInputTextFlags_CallbackAlways,
                                          console_input_callback);
    ImGui::SameLine();
    bool run = button("Run", scaled_vec(90, 0), BUTTON_ACCENT, line[0] != 0);
    if ((enter || run) && line[0]) {
        console_submit(line);
        line[0] = 0;
        refocus = true;
    }
}

// ---- the panel ----
static void draw_panel(const ot_ui_ctx *ui, const menu_snapshot &snap) {
    const ui_fonts &fonts = ui_font();
    // dim the game behind the panel
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), ImVec2(ui->screen_w, ui->screen_h), IM_COL32(0, 0, 0, 120));

    float panel_w = ui->screen_w - scaled(80), panel_h = ui->screen_h - scaled(80);
    float max_w = scaled(1060), min_w = scaled(760), max_h = scaled(680), min_h = scaled(480);
    panel_w = panel_w > max_w ? max_w : panel_w < min_w ? min_w : panel_w;
    panel_h = panel_h > max_h ? max_h : panel_h < min_h ? min_h : panel_h;
    ImGui::SetNextWindowPos(ImVec2(ui->screen_w * 0.5f, ui->screen_h * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(panel_w, panel_h), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    bool open = ImGui::Begin("###ot_menu", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                                 ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleVar();
    if (!open) {
        ImGui::End();
        return;
    }
    ImDrawList *draw = ImGui::GetWindowDrawList();
    ImVec2 origin = ImGui::GetWindowPos();
    const float SIDEBAR_W = scaled(230);
    g_panel_min = origin;
    g_panel_max = origin + ImVec2(panel_w, panel_h);
    g_panel_shown = true;

    // sidebar
    draw->AddRectFilled(origin, origin + ImVec2(SIDEBAR_W, panel_h), ui_col::PANEL, ImGui::GetStyle().WindowRounding,
                        ImDrawFlags_RoundCornersLeft);
    draw->AddLine(origin + ImVec2(SIDEBAR_W, 0), origin + ImVec2(SIDEBAR_W, panel_h), ui_col::LINE);
    // brand: mark + wordmark
    ImVec2 mark_min = origin + scaled_vec(22, 26), mark_max = mark_min + scaled_vec(38, 38);
    if (!logo_draw(draw, mark_min, mark_max.x - mark_min.x, scaled(8))) {
        draw->AddRectFilledMultiColor(mark_min, mark_max, ui_col::ACCENT_HI, ui_col::ACCENT, ui_col::ACCENT_LO, ui_col::ACCENT);
        ImVec2 mark_text = text_size(fonts.bold, 18, "OT");
        text_at(draw, fonts.bold, 18, mark_min + (mark_max - mark_min - mark_text) * 0.5f, 0xFF140F0C, "OT");
    }
    float word_x = mark_max.x + scaled(12);
    text_at(draw, fonts.bold, 22, ImVec2(word_x, mark_min.y - scaled(1)), ui_col::TEXT, "OPEN");
    text_at(draw, fonts.bold, 22, ImVec2(word_x + text_size(fonts.bold, 22, "OPEN").x, mark_min.y - scaled(1)), ui_col::ACCENT, "TRUCK");
    char tagline[32];
    snprintf(tagline, sizeof tagline, "%s multiplayer", games::running().short_name);
    text_at(draw, fonts.regular, 13, ImVec2(word_x, mark_min.y + scaled(24)), ui_col::DIM, tagline);

    // nav
    struct nav_item {
        const char *icon, *text;
        int page;
    };
    static const nav_item NAV[] = {{ui_icon::GLOBE, "Servers", P_SERVERS},
                                   {ui_icon::PEOPLE, "Players", P_PLAYERS},
                                   {ui_icon::WARNING, "Report problem", P_REPORT},
                                   {ui_icon::SETTINGS, "Settings", P_SETTINGS},
                                   {ui_icon::CONSOLE, "Console", P_CONSOLE}};
    std::vector<nav_item> nav(std::begin(NAV), std::end(NAV));
    const std::vector<server_menu::shown> &plugins = menu_pages();
    for (auto &p : plugins) nav.insert(nav.begin() + 2 + (&p - plugins.data()), {ui_icon::PLAY, p.page->title.c_str(), P_PLUGIN + (int)(&p - plugins.data())});
    float nav_y = origin.y + scaled(104), nav_step = (panel_h - scaled(104 + 120)) / nav.size();  // closer together when there are many
    if (nav_step > scaled(50)) nav_step = scaled(50);
    const float nav_h = nav_step - scaled(nav_step < scaled(40) ? 2.0f : 6.0f), nav_up = (scaled(44) - nav_h) * 0.5f;  // nav_up: a lower item's text moves up
    for (const nav_item &item : nav) {
        const char *plugin = item.page >= P_PLUGIN ? plugins[item.page - P_PLUGIN].plugin.c_str() : "";
        ImVec2 item_min(origin.x + scaled(12), nav_y), item_max(origin.x + SIDEBAR_W - scaled(12), nav_y + nav_h);
        ImGui::SetCursorScreenPos(item_min);
        ImGui::PushID(item.page);
        if (ImGui::InvisibleButton("nav", item_max - item_min)) g_page = item.page < P_PLUGIN ? item.page : P_PLUGIN, g_plugin = plugin;
        bool hovered = ImGui::IsItemHovered();
        ImGui::PopID();
        bool active = item.page < P_PLUGIN ? g_page == item.page : g_page == P_PLUGIN && g_plugin == plugin;
        if (active || hovered) draw->AddRectFilled(item_min, item_max, active ? ui_col::CARD_HOVER : ui_col::CARD, scaled(8));
        if (active)
            draw->AddRectFilled(ImVec2(item_min.x, item_min.y + scaled(10)), ImVec2(item_min.x + scaled(4), item_max.y - scaled(10)),
                                ui_col::ACCENT, scaled(2));
        ImU32 text_color = active || hovered ? ui_col::TEXT : ui_col::MUTED;
        text_at(draw, fonts.regular, 18, item_min + scaled_vec(18, 12) - ImVec2(0, nav_up), active ? ui_col::ACCENT : text_color, item.icon);
        text_fit(draw, active ? fonts.semibold : fonts.regular, 17, item_min + scaled_vec(50, 11) - ImVec2(0, nav_up), text_color, item.text, item_max.x - item_min.x - scaled(60));
        if (item.page == P_PLAYERS && snap.my_id) {
            char count[8];
            snprintf(count, sizeof count, "%d", snap.remote_count + 1);
            ImVec2 count_size = text_size(fonts.semibold, 13, count);
            ImVec2 chip_min(item_max.x - scaled(14) - count_size.x - scaled(14), item_min.y + scaled(12) - nav_up),
                chip_max(item_max.x - scaled(14), item_min.y + scaled(32) - nav_up);
            draw->AddRectFilled(chip_min, chip_max, ui_col::LINE, scaled(10));
            text_at(draw, fonts.semibold, 13, chip_min + scaled_vec(7, 2), ui_col::TEXT, count);
        }
        nav_y += nav_step;
    }

    // close hint + profile block at the bottom of the sidebar
    keycap(draw, ImVec2(origin.x + scaled(24), origin.y + panel_h - scaled(114)), "F2", "close the menu");
    {
        ImVec2 block_min(origin.x + scaled(12), origin.y + panel_h - scaled(78)),
            block_max(origin.x + SIDEBAR_W - scaled(12), origin.y + panel_h - scaled(14));
        draw->AddRectFilled(block_min, block_max, ui_col::CARD, scaled(10));
        const char *name = snap.my_id ? snap.name : g_name;
        avatar(draw, ImVec2(block_min.x + scaled(30), (block_min.y + block_max.y) * 0.5f), 17, name);
        text_fit(draw, fonts.semibold, 16, block_min + scaled_vec(56, 12), ui_col::TEXT, name, block_max.x - block_min.x - scaled(66));
        ImU32 state_color = snap.my_id ? ui_col::GOOD : snap.active ? ui_col::WARN : ui_col::DIM;
        const char *state = snap.my_id ? "Online" : snap.active ? "Connecting" : in_game(snap) ? "Single player" : "Main menu";
        draw->AddCircleFilled(block_min + scaled_vec(60, 44), scaled(4), state_color, 12);
        text_at(draw, fonts.regular, 14, block_min + scaled_vec(70, 35), ui_col::MUTED, state);
    }

    // content
    ImGui::SetCursorScreenPos(origin + ImVec2(SIDEBAR_W + scaled(32), scaled(28)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("page", ImVec2(panel_w - SIDEBAR_W - scaled(64), panel_h - scaled(50)), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();
    ImGui::PushFont(fonts.regular, 17);
    if (g_page == P_PLUGIN && !menu_pages_draw(g_plugin)) g_page = P_SERVERS;  // its page went away
    if (g_page == P_PLUGIN) {
    } else if (g_page == P_SERVERS) page_servers(snap);
    else if (g_page == P_PLAYERS) page_players(snap);
    else if (g_page == P_CONSOLE) page_console(snap);
    else if (g_page == P_REPORT) page_report();
    else page_settings(snap);
    g_last_page = g_page;
    ImGui::PopFont();
    ImGui::EndChild();

    // close button, top right (a controller has no F2 or Esc; the mouse cursor can click this)
    {
        ImVec2 btn_max(origin.x + panel_w - scaled(10), origin.y + scaled(10) + scaled(36)),
            btn_min(btn_max.x - scaled(36), origin.y + scaled(10));
        ImGui::SetCursorScreenPos(btn_min);
        if (ImGui::InvisibleButton("close", btn_max - btn_min)) ui_request_mode(OT_UI_CLOSED);
        bool hovered = ImGui::IsItemHovered();
        if (hovered) draw->AddRectFilled(btn_min, btn_max, ImGui::IsItemActive() ? ui_col::BAD : ui_col::CARD_HOVER, scaled(8));
        ImVec2 icon = text_size(fonts.regular, 16, ui_icon::CANCEL);
        text_at(draw, fonts.regular, 16, btn_min + (btn_max - btn_min - icon) * 0.5f - ImVec2(0, scaled(2)),
                hovered ? ui_col::TEXT : ui_col::MUTED, ui_icon::CANCEL);
        if (hovered) ImGui::SetTooltip("Close (F2)");
    }
    ImGui::End();
}

bool menu_panel_rect(float *x0, float *y0, float *x1, float *y1) {
    if (!g_panel_shown) return false;
    *x0 = g_panel_min.x, *y0 = g_panel_min.y, *x1 = g_panel_max.x, *y1 = g_panel_max.y;
    return true;
}

// A plugin asked to open the menu on its page (after a command, usually). Never while they drive or type: F2 takes the controls away.
static void open_for_plugin(const ot_ui_ctx *ui) {
    std::string plugin;
    bool driving;
    if (!server_menu::take_open(&plugin, &driving)) return;
    for (auto &p : menu_pages()) {
        if (p.plugin != plugin) continue;
        g_page = P_PLUGIN, g_plugin = plugin;
        if (ui_mode(ui) == OT_UI_PANEL) return;
        if (driving || ui_mode(ui) != OT_UI_CLOSED || !ui_request_mode(OT_UI_PANEL)) toast_push(ui_col::ACCENT, ui_icon::INFO, "%s: press F2", p.page->title.c_str());
        return;
    }
}

static void draw_menu(const ot_ui_ctx *ui) {
    menu_snapshot snap;
    unsigned seq = g_menu_snapshot.read(&snap);
    if (!seq) memset(&snap, 0, sizeof snap);
    watch_roster(snap, seq);
    open_for_plugin(ui);
    float toast_top = scaled(12);
    g_panel_shown = false;
    if (ui_mode(ui) != OT_UI_PANEL) toast_top = draw_status_bar(ui, snap);  // closed or typing in chat
    else draw_panel(ui, snap);
    draw_toasts(ui, toast_top);
}

// ---- lifecycle ----
void menu_init(const ot_host *host) {
    g_host = host;
    read_settings();
    ui_register(draw_menu);
    servers::start(host);
}

void menu_debug_page(int page) { g_page = page; }

void menu_shutdown() {
    servers::stop();
}

// Client plugin HUD: toasts and banners that plugins set (ot.ui), and the "this server uses plugins" consent prompt.
// Game thread: hud_toast / hud_banner / hud_consent change the lists, hud_frame publishes them. Render thread: draw() reads
// the snapshots (ui.h THREADS) and answers the prompt with ui_post_command("plugins accept|decline").
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <deque>

#include "imgui.h"
#include "plugins_internal.h"

namespace cplug {
namespace {
constexpr int MAX_TOASTS_SHOWN = 4, MAX_TOASTS_QUEUED = 16, MAX_BANNERS = 16, BANNERS_PER_PLUGIN = 4;

struct hud_view {
    int toasts;
    struct {
        char text[161];
        uint8_t kind;
        uint64_t start_ms, until_ms;
    } toast[MAX_TOASTS_SHOWN];
    int banners;
    struct {
        char text[121];
        uint8_t kind;
    } banner[MAX_BANNERS];
};
ui_shared<hud_view> g_view;
ui_shared<consent_view> g_consent;

struct toast_item {
    std::string text;
    hud_kind kind;
    double seconds;
    uint64_t start_ms = 0, until_ms = 0;
};
struct banner_item {
    std::string plugin, key, text;
    hud_kind kind;
};
std::deque<toast_item> g_queue;  // waiting
std::vector<toast_item> g_shown;
std::vector<banner_item> g_banners;
bool g_dirty = true;

unsigned kind_color(uint8_t kind) {
    switch (kind) {
    case HK_GOOD: return ui_col::GOOD;
    case HK_WARN: return ui_col::WARN;
    case HK_BAD: return ui_col::BAD;
    default: return ui_col::ACCENT;
    }
}
unsigned with_alpha(unsigned col, float alpha) {
    unsigned a = (unsigned)((col >> 24) * std::clamp(alpha, 0.0f, 1.0f));
    return (col & 0x00FFFFFF) | (a << 24);
}

// One pill: a coloured bar on the left, text on a dark card. Returns its height.
float pill(ImDrawList *draw, ImFont *font, float size, float cx, float y, const char *text, uint8_t kind, float alpha) {
    float s = ui_scale();
    ImVec2 text_size = font->CalcTextSizeA(size, FLT_MAX, 0, text);
    float pad_x = 14 * s, pad_y = 7 * s, bar = 4 * s;
    float w = text_size.x + pad_x * 2 + bar, h = text_size.y + pad_y * 2;
    ImVec2 a(cx - w / 2, y), b(cx + w / 2, y + h);
    draw->AddRectFilled(a, b, with_alpha(ui_col::BG, alpha * 0.92f), 6 * s);
    draw->AddRectFilled(a, ImVec2(a.x + bar, b.y), with_alpha(kind_color(kind), alpha), 6 * s, ImDrawFlags_RoundCornersLeft);
    draw->AddText(font, size, ImVec2(a.x + bar + pad_x, a.y + pad_y), with_alpha(ui_col::TEXT, alpha), text);
    return h;
}

const char *const PERM_TEXT[otp::PLUGIN_PERM_COUNT] = {
    "show messages and panels on your screen",
    "change name tags",
    "read your truck's position, speed, pedals, gear and ghost state",
    "see where you aim and place objects only you can see",
    "take a few keys and the mouse while you use it (Esc gives them back)",
    "talk to its own server plugin",
    "keep a little data on your PC",
    "see and change your camera view, and limit which views you can pick",
    "change your sleep and mandatory break timers",
};

void draw_consent(const ot_ui_ctx *ui, const consent_view &view) {
    float s = ui_scale();
    bool panel = ui_mode(ui) == OT_UI_PANEL;
    ImGui::SetNextWindowPos(ImVec2(ui->screen_w / 2, ui->screen_h * 0.38f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(520 * s, 0), ImGuiCond_Always);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoSavedSettings;
    if (!panel) flags |= ImGuiWindowFlags_NoInputs;
    ImGui::PushFont(ui_font().regular, 17);
    if (ImGui::Begin("Server plugins##ot_consent", nullptr, flags)) {
        ImGui::TextWrapped("%s uses the following plugins. They run on your PC, in a sandbox, with only these permissions.",
                           view.server[0] ? view.server : "This server");
        ImGui::Spacing();
        for (int i = 0; i < view.count; i++) {
            auto &e = view.entries[i];
            ImGui::PushFont(ui_font().semibold, 17);
            ImGui::Text("%s %s", e.name, e.version);
            ImGui::PopFont();
            ImGui::SameLine();
            ImGui::TextDisabled("(%s)", e.id);
            if (!e.perms) ImGui::BulletText("no permissions");
            for (int bit = 0; bit < otp::PLUGIN_PERM_COUNT; bit++)
                if (e.perms & (1u << bit)) ImGui::BulletText("%s: %s", otp::PLUGIN_PERM_NAMES[bit], PERM_TEXT[bit]);
            ImGui::Spacing();
        }
        ImGui::Separator();
        if (!panel) {
            ImGui::PushStyleColor(ImGuiCol_Text, ui_col::WARN);
            ImGui::TextUnformatted("Press F2 to choose.");
            ImGui::PopStyleColor();
        }
        if (ImGui::Button("Join with plugins", ImVec2(200 * s, 0))) ui_post_command("plugins accept");
        ImGui::SameLine();
        if (ImGui::Button("Leave server", ImVec2(150 * s, 0))) ui_post_command("plugins decline");
        ImGui::TextDisabled("Your answer is remembered for this server until its plugins or permissions change.");
    }
    ImGui::End();
    ImGui::PopFont();
}

void draw(const ot_ui_ctx *ui) {
    static hud_view view;
    static consent_view consent;
    g_view.read(&view);
    g_consent.read(&consent);
    if (consent.active) draw_consent(ui, consent);
    if (!view.toasts && !view.banners) return;
    ImDrawList *draw = ImGui::GetForegroundDrawList();
    ImFont *font = ui_font().semibold ? ui_font().semibold : ImGui::GetFont();
    float s = ui_scale(), size = 18 * s, y = 64 * s, cx = ui->screen_w / 2;
    for (int i = 0; i < view.banners; i++) y += pill(draw, font, size, cx, y, view.banner[i].text, view.banner[i].kind, 1) + 6 * s;
    uint64_t now = GetTickCount64();
    for (int i = 0; i < view.toasts; i++) {
        auto &t = view.toast[i];
        if (now >= t.until_ms) continue;
        float fade_in = (now - t.start_ms) / 200.0f, fade_out = (t.until_ms - now) / 400.0f;
        y += pill(draw, font, size, cx, y, t.text, t.kind, std::min(fade_in, fade_out)) + 6 * s;
    }
}
}  // namespace

bool hud_kind_parse(const char *name, hud_kind *out) {
    static const char *const NAMES[] = {"info", "good", "warn", "bad"};
    for (int i = 0; i < 4; i++)
        if (!strcmp(name, NAMES[i])) {
            *out = (hud_kind)i;
            return true;
        }
    return false;
}

void hud_toast(const std::string &plugin_id, const char *text, double seconds, hud_kind kind) {
    if (g_queue.size() >= MAX_TOASTS_QUEUED) return;  // a plugin spamming toasts loses them, nothing else
    g_queue.push_back({text, kind, seconds});
    g_host->log("[plugin %s] toast: %s", plugin_id.c_str(), text);
}

bool hud_banner(const std::string &plugin_id, const std::string &key, const char *text, hud_kind kind) {
    auto it = std::find_if(g_banners.begin(), g_banners.end(), [&](const banner_item &b) { return b.plugin == plugin_id && b.key == key; });
    g_dirty = true;
    if (!text) {
        if (it != g_banners.end()) g_banners.erase(it);
        return true;
    }
    if (it != g_banners.end()) {
        it->text = text;
        it->kind = kind;
        return true;
    }
    int mine = (int)std::count_if(g_banners.begin(), g_banners.end(), [&](const banner_item &b) { return b.plugin == plugin_id; });
    if (mine >= BANNERS_PER_PLUGIN || (int)g_banners.size() >= MAX_BANNERS) return false;
    g_banners.push_back({plugin_id, key, text, kind});
    return true;
}

void hud_drop(const std::string &plugin_id) {
    g_banners.erase(std::remove_if(g_banners.begin(), g_banners.end(), [&](const banner_item &b) { return b.plugin == plugin_id; }),
                    g_banners.end());
    g_dirty = true;
}

void hud_frame() {
    uint64_t now = GetTickCount64();
    size_t before = g_shown.size();
    g_shown.erase(std::remove_if(g_shown.begin(), g_shown.end(), [&](const toast_item &t) { return now >= t.until_ms; }), g_shown.end());
    bool changed = g_dirty || g_shown.size() != before;
    while ((int)g_shown.size() < MAX_TOASTS_SHOWN && !g_queue.empty()) {
        toast_item t = g_queue.front();
        g_queue.pop_front();
        t.start_ms = now;
        t.until_ms = now + (uint64_t)(t.seconds * 1000);
        g_shown.push_back(t);
        changed = true;
    }
    if (!changed) return;
    g_dirty = false;
    hud_view view = {};
    for (auto &t : g_shown) {
        auto &out = view.toast[view.toasts++];
        snprintf(out.text, sizeof out.text, "%s", t.text.c_str());
        out.kind = t.kind;
        out.start_ms = t.start_ms;
        out.until_ms = t.until_ms;
    }
    for (auto &b : g_banners) {
        auto &out = view.banner[view.banners++];
        snprintf(out.text, sizeof out.text, "%s", b.text.c_str());
        out.kind = b.kind;
    }
    g_view.publish(view);
}

void hud_consent(const consent_view &view) { g_consent.publish(view); }

void hud_init() { ui_register(draw); }
void hud_shutdown() {
    ui_unregister(draw);
    g_queue.clear();
    g_shown.clear();
    g_banners.clear();
}
}  // namespace cplug

void hud_notice(const char *text, double seconds, bool warn) { cplug::hud_toast("opentruck", text, seconds, warn ? cplug::HK_WARN : cplug::HK_INFO); }

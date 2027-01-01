// The host's zones (ZONES, docs/04 "Host zones") on the world map and minimap, under the player dots: a light fill and an outline, ghost
// zones in their own colour like on the website, names on the world map.
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "mapzones.h"
#include "../game.h"
#include "../net/net.h"
#include "../plugins/plugins.h"
#include "poly_clip.h"
#include "ui.h"
#include "zone_label.h"
#include "zones_state.h"

static const ot_host *g_host;
static zones_state g_zones;             // game thread
static ui_shared<zone_list> g_shared;
static volatile bool g_on = true;
static zone_label_state g_label;        // game thread

static void check_visit() {
    net::persist session = {};
    uint32_t nonce = net::get_persist(&session) ? session.nonce : 0;
    if (nonce != g_zones.visit) g_label.clear();
    if (g_zones.tick(nonce)) g_shared.publish(g_zones.now);
}
static void on_zones(const uint8_t *body, int body_len) {
    check_visit();
    if (!g_zones.take(body, body_len)) return;
    g_host->log("[mapzones] %d zone(s) from the server", g_zones.now.count);
    g_shared.publish(g_zones.now);
}
static void on_label(const uint8_t *body, int body_len) {
    check_visit();
    if (g_label.take(body, body_len, GetTickCount64() / 1000.0)) hud_notice(g_label.shown, 5, false);
}
void mapzones_frame() { check_visit(); }
int mapzones_limit(double x, double z) {
    static int s_last;
    return s_last = g_zones.now.limit_at(x, z, s_last);
}

// ---- render thread ----
constexpr float NEAR_PART = 0.02f;  // of the middle's w: closer to the camera than this is cut off
constexpr int ROUND_STEPS = 64;
constexpr float NAME_MIN_PX = 14;   // no name on a zone smaller than this

struct screen_point {
    float x, y;
    static screen_point lerp(const screen_point &a, const screen_point &b, float t) { return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t}; }
};

static void draw_zone(const map_canvas &c, const map_zone &zone, float middle_w) {
    static std::vector<map_point> shape;
    static std::vector<screen_point> area;
    static std::vector<ImVec2> points;
    shape.clear();
    if (zone.corners)
        for (int i = 0; i < zone.corners; i++) shape.push_back(map_to_clip(c, zone.corner[i][0], zone.corner[i][1]));
    else
        for (int i = 0; i < ROUND_STEPS; i++) {
            float angle = i * (6.2831853f / ROUND_STEPS);
            shape.push_back(map_to_clip(c, zone.x + zone.r * cosf(angle), zone.z + zone.r * sinf(angle)));
        }
    float sign = middle_w < 0 ? -1.0f : 1.0f, near_w = fabsf(middle_w) * NEAR_PART;
    cut_shape(shape, [&](const map_point &p) { return p.w * sign - near_w; });
    if (shape.size() < 3) return;
    ImVec2 low(1e9f, 1e9f), high(-1e9f, -1e9f);
    area.clear();
    points.clear();
    for (const map_point &p : shape) {
        ImVec2 at = map_to_screen(c, p);
        if (!(fabsf(at.x) < 1e7f && fabsf(at.y) < 1e7f)) return;
        low = ImVec2(fminf(low.x, at.x), fminf(low.y, at.y));
        high = ImVec2(fmaxf(high.x, at.x), fmaxf(high.y, at.y));
        area.push_back({at.x, at.y});
        points.push_back(at);
    }
    if (high.x < c.clip_min.x || low.x > c.clip_max.x || high.y < c.clip_min.y || low.y > c.clip_max.y) return;

    cut_shape(area, [&](const screen_point &p) { return p.x - c.clip_min.x; });
    cut_shape(area, [&](const screen_point &p) { return c.clip_max.x - p.x; });
    cut_shape(area, [&](const screen_point &p) { return p.y - c.clip_min.y; });
    cut_shape(area, [&](const screen_point &p) { return c.clip_max.y - p.y; });
    ImU32 rgb = zone.ghost ? IM_COL32(0xc7, 0x9b, 0xf0, 0) : IM_COL32(0x6d, 0xb7, 0xea, 0);
    c.draw->AddPolyline(points.data(), (int)points.size(), rgb | (ImU32)220 << IM_COL32_A_SHIFT, (c.big ? 2.0f : 1.5f) * c.scale, ImDrawFlags_Closed);
    if (area.size() >= 3) {
        points.clear();
        for (const screen_point &p : area) points.push_back(ImVec2(p.x, p.y));
        c.draw->AddConcavePolyFilled(points.data(), (int)points.size(), rgb | (ImU32)46 << IM_COL32_A_SHIFT);
    }
    if (!c.big || !zone.name[0] || high.x - low.x < NAME_MIN_PX * c.scale) return;
    map_point middle = map_to_clip(c, zone.x, zone.z);
    if (middle.w * sign <= near_w) return;
    ImVec2 at = map_to_screen(c, middle);
    ImFont *font = ImGui::GetFont();
    float size = ImGui::GetFontSize() * 0.85f;
    char label[64];
    if (zone.limit_kmh) snprintf(label, sizeof label, "%s, %d km/h (%.0f mph)", zone.name, zone.limit_kmh, zone.limit_kmh / 1.609344);
    else snprintf(label, sizeof label, "%s", zone.name);
    ImVec2 text = font->CalcTextSizeA(size, FLT_MAX, 0.0f, label);
    ImVec2 pos(floorf(at.x - text.x * 0.5f), floorf(at.y - text.y * 0.5f));
    c.draw->AddText(font, size, ImVec2(pos.x + 1, pos.y + 1), IM_COL32(0, 0, 0, 220), label);
    c.draw->AddText(font, size, pos, rgb | (ImU32)255 << IM_COL32_A_SHIFT, label);
}

void mapzones_draw(const map_canvas &canvas) {
    static zone_list list;
    static unsigned seq;
    if (!g_on) return;
    if (g_shared.seq() != seq) seq = g_shared.read(&list);
    if (!list.count) return;
    float middle_w = map_middle(canvas).w;
    if (!middle_w) return;
    for (int i = 0; i < list.count; i++) draw_zone(canvas, list.zones[i], middle_w);
}

void mapzones_cmd(const char *args) {
    while (*args == ' ') args++;
    if (!strcmp(args, "on")) g_on = true;
    else if (!strcmp(args, "off")) g_on = false;
    g_host->log("[mapzones] %s, %d zone(s)", g_on ? "on" : "off", g_zones.now.count);
    for (int i = 0; i < g_zones.now.count; i++) {
        const map_zone &z = g_zones.now.zones[i];
        g_host->log("[mapzones]   '%s' %.0f %.0f, %.0f m, %d corners, limit %d%s", z.name, z.x, z.z, z.r, z.corners, z.limit_kmh, z.ghost ? ", ghost" : "");
    }
}

void mapzones_init(const ot_host *host) {
    g_host = host;
    net::set_zones_handler(on_zones);
    net::set_zone_label_handler(on_label);
}
void mapzones_shutdown() {
    net::set_zones_handler(nullptr);
    net::set_zone_label_handler(nullptr);
}

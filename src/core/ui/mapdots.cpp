// Other players as dots on the game's world map and minimap (docs/15 "Map dots"). Blue by default; the server's MAP_STYLE
// (a plugin's p:setMapColor / p:setMapHidden, docs/18) gives a player another colour or hides them.
//
// Game side (static 2026-10-20, 1.61.3.1 VAs): every ui_map widget (world map, route advisor minimap, job/garage maps) draws
// through 0x14100eec0(ui_map *map, draw_ctx *ctx) (1.61.3.18 0x14100f680), the pass that puts the convoy members' names on
// the map. It projects a world point like this, and so do we (with the game's own vector helpers):
//   p = (x, 0, z) as a placement-style vector (0x1401310b0 splits a float into a 512 m cell + local)
//   if *(u8*)0x14304fb8a and x in [-60720, -31100] and z in [-56315, -5450]: x = x*0.75 - 8332.5, z = z*0.75 - 1000
//   p -= map centre (map+0x1a8 x, +0x1ac y, +0x1b0 z; 0x1401303e0)
//   p = rotate(p, map+0x1d0 quaternion block)          (0x140130b20; the minimap turns with the truck)
//   v = M * (p.x + cx*512, p.y, p.z + cz*512, 1)       (M: 4x4 row-major floats at map+0x7dc)
//   ui = ((v.x/v.w + 1)/2 * |r0-r1| + r0, (v.y/v.w + 1)/2 * |r2-r3| + r2)   (r = ctx+0x20..0x2c, clip ctx+0x30..0x3c)
// The detour copies those fields after each call; the overlay (render thread) projects the players with the copies.
//
// The host's zones go under the dots (mapzones.cpp).
//
// `mapdots on|off | self on|off | flip on|off | zones on|off | dump`  (self: also draw our own truck, to check against the game's arrow;
// flip: UI y is up (default) or down; dump: the maps drawn in the last second)
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "imgui.h"
#include "../game.h"
#include "../hook.h"
#include "../net/net.h"
#include "../core_internal.h"
#include "ui.h"
#include "mapdots.h"
#include "mapzones.h"
#include "shared/otp.h"

using namespace game;

static const ot_host *g_host;

// ---- game ----
constexpr uint64_t FN_MAP_LABELS = 0x14100eec0;
// mov r11, rsp; push rbp; push rsi; push rdi; push r13; lea rbp, [r11-0x4f8] (position independent, same in 1.61.3.18)
static const uint8_t MAP_LABELS_PROLOGUE[] = {0x4c, 0x8b, 0xdc, 0x55, 0x56, 0x57, 0x41, 0x55, 0x49, 0x8d, 0xab, 0x08, 0xfb, 0xff, 0xff};
constexpr uint64_t FN_SPLIT = 0x1401310b0;   // float (s16 *cell, float v): v = cell*512 + result
constexpr uint64_t FN_PL_SUB = 0x1401303e0;  // (vec *a, const vec *b): a -= b, cells carried
constexpr uint64_t FN_PL_ROT = 0x140130b20;  // (vec *out, const vec *in, const float block[4])
constexpr uint64_t INSET_FLAG = 0x14304fb8a; // u8: the map draws the inset region shifted (see above)
constexpr size_t MAP_CENTRE = 0x1a8, MAP_ROT = 0x1d0, MAP_MATRIX = 0x7dc, CTX_RECT = 0x20, CTX_CLIP = 0x30;
constexpr float CELL = 512.0f;
constexpr float UI_HEIGHT = 900.0f;  // the game's UI coordinates are a virtual screen this tall (scaled to the back buffer)

struct alignas(16) pl_vec {  // the game's placement-style vector (16 bytes)
    float x, y, z;
    int16_t cx, cz;
};

struct map_view {
    uintptr_t map;
    float rect[4], clip[4];  // x0 x1 y0 y1 (UI units)
    float matrix[16], centre[3];
    alignas(16) float rot[4];
    uintptr_t vtable;
    ULONGLONG tick;
    DWORD thread;
    unsigned calls;
};
constexpr int VIEW_MAX = 8;
// A map not drawn for this long is closed, except a big one whose widget is still alive: the world map only redraws while the
// mouse moves (in-game 2026-10-20), and its ui_map is freed when it closes (vtable gone).
constexpr ULONGLONG VIEW_TTL_MS = 200;
static SRWLOCK g_view_lock = SRWLOCK_INIT;
static map_view g_views[VIEW_MAX];

static inline_hook g_hook;
static void (*g_orig)(void *, void *);
static bool g_hook_tried;
static volatile LONG g_in_detour;
static volatile bool g_enabled = true, g_self, g_flip = true;

static void capture(uint8_t *map, uint8_t *ctx) {
    map_view view;
    __try {
        view.map = (uintptr_t)map;
        view.vtable = *(uintptr_t *)map;
        memcpy(view.rect, ctx + CTX_RECT, sizeof view.rect);
        memcpy(view.clip, ctx + CTX_CLIP, sizeof view.clip);
        memcpy(view.matrix, map + MAP_MATRIX, sizeof view.matrix);
        memcpy(view.centre, map + MAP_CENTRE, sizeof view.centre);
        memcpy(view.rot, map + MAP_ROT, sizeof view.rot);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    view.tick = GetTickCount64();
    view.thread = GetCurrentThreadId();
    AcquireSRWLockExclusive(&g_view_lock);
    int slot = -1;
    for (int i = 0; i < VIEW_MAX; i++)  // the same map again, else a free or stale slot, else the oldest
        if (g_views[i].map == view.map) {
            slot = i;
            break;
        }
    if (slot < 0)
        for (int i = 0; i < VIEW_MAX; i++)
            if (slot < 0 || g_views[i].tick < g_views[slot].tick) slot = i;
    view.calls = g_views[slot].map == view.map ? g_views[slot].calls + 1 : 1;
    g_views[slot] = view;
    ReleaseSRWLockExclusive(&g_view_lock);
}

static void labels_detour(void *map, void *ctx) {
    InterlockedIncrement(&g_in_detour);
    g_orig(map, ctx);
    if (g_enabled && map && ctx) capture((uint8_t *)map, (uint8_t *)ctx);
    InterlockedDecrement(&g_in_detour);
}

static void hook_tick() {
    if (g_hook.target || g_hook_tried || !build_ok()) return;
    g_hook_tried = true;
    void *tramp = g_hook.install(game_addr(FN_MAP_LABELS), MAP_LABELS_PROLOGUE, sizeof MAP_LABELS_PROLOGUE, (void *)labels_detour);
    g_orig = (void (*)(void *, void *))tramp;
    g_host->log("[mapdots] map hook %s", tramp ? "installed" : "NOT installed (prologue differs: no players on the map)");
}

void mapdots_unhook() {
    if (!g_hook.target) return;
    g_hook.remove();
    for (int i = 0; i < 200 && g_in_detour; i++) Sleep(1);  // a map drawing on another thread finishes in our code first
    g_hook_tried = false;
}

// The view's widget still exists (same vtable, unit alive bit). Reads possibly freed memory, hence the SEH.
static bool widget_alive(const map_view &view) {
    __try {
        return *(const uintptr_t *)view.map == view.vtable && (*(const uint32_t *)(view.map + UNIT_REFWORD) & REF_ALIVE);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// A map drawn into a texture: most likely the truck's in-dash GPS screen (in-game 2026-12-25, ATS 1.62.3.2, interior camera:
// rect 0..1024 x 0..1024, clip 0..1044 x -40..1024, drawn every frame; the HUD minimap kept its on-screen rect). Its rect is
// texture pixels, not UI units, so such a view gets no dots (they floated mid-screen, at the texture coordinates).
static bool offscreen(const map_view &view) {
    return view.rect[0] == 0.0f && view.rect[2] == 0.0f && view.rect[1] == view.rect[3] && view.rect[1] >= 256.0f;
}

// World (x, z) -> the view's clip space, UI units from there. Pure math (any thread).
static map_point to_clip(const map_view &view, double world_x, double world_z) {
    float x = (float)world_x, z = (float)world_z;
    if (*(const uint8_t *)game_addr(INSET_FLAG) && x >= -60720.0f && x <= -31100.0f && z >= -56315.0f && z <= -5450.0f) {
        x = x * 0.75f - 8332.5f;
        z = z * 0.75f - 1000.0f;
    }
    auto split = game_fn<float(int16_t *, float)>(FN_SPLIT);
    pl_vec point = {}, centre = {}, turned = {};
    point.x = split(&point.cx, x);
    point.z = split(&point.cz, z);
    centre.x = split(&centre.cx, view.centre[0]);
    centre.y = view.centre[1];
    centre.z = split(&centre.cz, view.centre[2]);
    game_fn<void *(pl_vec *, const pl_vec *)>(FN_PL_SUB)(&point, &centre);
    game_fn<void *(pl_vec *, const pl_vec *, const float *)>(FN_PL_ROT)(&turned, &point, view.rot);
    const float in[4] = {turned.x + turned.cx * CELL, turned.y, turned.z + turned.cz * CELL, 1.0f};
    float v[4];
    for (int row = 0; row < 4; row++) {
        const float *m = view.matrix + row * 4;
        v[row] = m[0] * in[0] + m[1] * in[1] + m[2] * in[2] + m[3] * in[3];
    }
    return {v[0], v[1], v[3]};
}
static ImVec2 to_units(const map_view &view, const map_point &p) {
    float w = p.w != 0.0f ? p.w : 1.0f;
    return ImVec2((p.x / w + 1.0f) * 0.5f * fabsf(view.rect[0] - view.rect[1]) + view.rect[0],
                  (p.y / w + 1.0f) * 0.5f * fabsf(view.rect[2] - view.rect[3]) + view.rect[2]);
}
static bool project(const map_view &view, double world_x, double world_z, float out[2]) {  // false = outside the map's clip rect
    ImVec2 at = to_units(view, to_clip(view, world_x, world_z));
    out[0] = at.x;
    out[1] = at.y;
    return out[0] >= view.clip[0] && out[0] < view.clip[1] && out[1] >= view.clip[2] && out[1] < view.clip[3];
}

map_point map_to_clip(const map_canvas &canvas, double world_x, double world_z) { return to_clip(*canvas.view, world_x, world_z); }
map_point map_middle(const map_canvas &canvas) { return to_clip(*canvas.view, canvas.view->centre[0], canvas.view->centre[2]); }
ImVec2 map_to_screen(const map_canvas &canvas, const map_point &point) {
    ImVec2 at = to_units(*canvas.view, point);
    return ImVec2(at.x * canvas.px_per_unit, canvas.flip ? canvas.screen_h - at.y * canvas.px_per_unit : at.y * canvas.px_per_unit);
}

// ---- styles (MAP_STYLE, game thread) ----
struct style {
    uint16_t player;
    uint8_t flags;
    uint32_t rgb;
};
struct style_list {
    style styles[otp::MAX_MAP_STYLES];
    int count;
};
static style_list g_styles[2];  // MAP_STYLE, MAP_STYLE_MORE (what had no room in the first)
static uint16_t g_style_session;  // our id when the list arrived (a new session starts with no styles)

static void on_map_style(const uint8_t *body, int body_len, bool more) {
    if (body_len < 1 || body_len < 1 + body[0] * (int)sizeof(otp::map_style_entry)) return;
    int count = body[0] < otp::MAX_MAP_STYLES ? body[0] : otp::MAX_MAP_STYLES;
    if (g_style_session != net::my_id()) g_styles[0].count = g_styles[1].count = 0;
    style_list &list = g_styles[more];
    for (int i = 0; i < count; i++) {
        otp::map_style_entry entry;
        memcpy(&entry, body + 1 + i * sizeof entry, sizeof entry);
        list.styles[i] = {entry.player, entry.flags, (uint32_t)entry.rgb[0] << 16 | (uint32_t)entry.rgb[1] << 8 | entry.rgb[2]};
    }
    if (count != list.count) g_host->log("[mapdots] server map styles: %d player(s)%s", count, more ? " more" : "");
    list.count = count;
    if (!more && count < otp::SEND_MAP_STYLES) g_styles[1].count = 0;
    g_style_session = net::my_id();
}

static const style *style_of(uint16_t id) {
    if (g_style_session != net::my_id()) return nullptr;
    for (const style_list &list : g_styles)
        for (int i = 0; i < list.count; i++)
            if (list.styles[i].player == id) return &list.styles[i];
    return nullptr;
}

// ---- snapshot for the render thread ----
constexpr int DOT_MAX = 128;
struct dot {
    double x, z;
    uint32_t rgb;
    char name[33];
};
struct dot_snapshot {
    int count;
    dot dots[DOT_MAX];
};
static ui_shared<dot_snapshot> g_snapshot;

void mapdots_frame(const ot_state *s) {
    hook_tick();
    mapzones_frame();
    static dot_snapshot snapshot;
    snapshot.count = 0;
    if (g_enabled && g_self) snapshot.dots[snapshot.count++] = {s->x, s->z, 0xffd020, "(you)"};
    uint16_t ids[DOT_MAX];
    int count = g_enabled ? net::remotes(ids, DOT_MAX) : 0;
    for (int i = 0; i < count && snapshot.count < DOT_MAX; i++) {
        const style *st = style_of(ids[i]);
        if (st && (st->flags & otp::MS_HIDDEN)) continue;
        net::pose pose;
        if (!net::sample(ids[i], s->time_s, &pose)) continue;
        dot &d = snapshot.dots[snapshot.count++];
        d.x = pose.pos[0];
        d.z = pose.pos[2];
        d.rgb = st && (st->flags & otp::MS_COLOR) ? st->rgb : otp::MAP_RGB_DEFAULT;
        const char *name = net::remote_name(ids[i]);
        snprintf(d.name, sizeof d.name, "%s", name ? name : "?");
    }
    g_snapshot.publish(snapshot);
}

// ---- render thread ----
static ImU32 rgb_color(uint32_t rgb, int alpha) { return IM_COL32((rgb >> 16) & 0xff, (rgb >> 8) & 0xff, rgb & 0xff, alpha); }

static void draw_maps(const ot_ui_ctx *ui) {
    if (!g_enabled || !g_hook.target) return;
    static dot_snapshot snapshot;
    static map_view views[VIEW_MAX];
    if (!g_snapshot.read(&snapshot)) return;
    AcquireSRWLockShared(&g_view_lock);
    memcpy(views, g_views, sizeof views);
    ReleaseSRWLockShared(&g_view_lock);
    ULONGLONG now = GetTickCount64();
    ImDrawList *draw = ImGui::GetBackgroundDrawList();
    ImFont *font = ImGui::GetFont();
    float scale = ui_scale();
    // UI units: a virtual screen UI_HEIGHT tall (1600 x 900 at 16:9, in-game 2026-10-20), y up from the bottom edge
    float px_per_unit = ui->screen_h / UI_HEIGHT;
    auto to_px_x = [&](float x) { return x * px_per_unit; };
    auto to_px_y = [&](float y) { return g_flip ? ui->screen_h - y * px_per_unit : y * px_per_unit; };
    for (const map_view &view : views) {
        if (!view.map || offscreen(view)) continue;
        float w = fabsf(view.clip[1] - view.clip[0]);
        if (w < 8.0f) continue;
        bool big = w > UI_HEIGHT * ui->screen_w / ui->screen_h * 0.45f;  // the world map: bigger dots and names
        if (now - view.tick > VIEW_TTL_MS && !(big && widget_alive(view))) continue;
        float y0 = to_px_y(view.clip[2]), y1 = to_px_y(view.clip[3]);
        map_canvas canvas = {draw, &view, big, scale, px_per_unit, ui->screen_h, g_flip};
        canvas.clip_min = ImVec2(to_px_x(view.clip[0]), fminf(y0, y1));
        canvas.clip_max = ImVec2(to_px_x(view.clip[1]), fmaxf(y0, y1));
        draw->PushClipRect(canvas.clip_min, canvas.clip_max, true);
        mapzones_draw(canvas);
        float radius = (big ? 6.0f : 4.5f) * scale;
        for (int i = 0; i < snapshot.count; i++) {
            const dot &d = snapshot.dots[i];
            float at[2];
            if (!project(view, d.x, d.z, at)) continue;
            ImVec2 c(to_px_x(at[0]), to_px_y(at[1]));
            draw->AddCircleFilled(c, radius + 1.5f * scale, IM_COL32(10, 14, 22, 230));
            draw->AddCircleFilled(c, radius, rgb_color(d.rgb, 255));
            if (big) {
                float size = ImGui::GetFontSize() * 0.9f;
                ImVec2 text = font->CalcTextSizeA(size, FLT_MAX, 0.0f, d.name);
                ImVec2 pos(floorf(c.x - text.x * 0.5f), floorf(c.y - radius - 2.0f * scale - text.y));
                draw->AddText(font, size, ImVec2(pos.x + 1, pos.y + 1), IM_COL32(0, 0, 0, 220), d.name);
                draw->AddText(font, size, pos, IM_COL32(255, 255, 255, 255), d.name);
            }
        }
        draw->PopClipRect();
    }
}

// ---- commands ----
static void dump() {
    map_view views[VIEW_MAX];
    AcquireSRWLockShared(&g_view_lock);
    memcpy(views, g_views, sizeof views);
    ReleaseSRWLockShared(&g_view_lock);
    ULONGLONG now = GetTickCount64();
    g_host->log("[mapdots] %s, hook %s, self %s, flip %s, game thread %lu", g_enabled ? "on" : "off",
                g_hook.target ? "in" : "out", g_self ? "on" : "off", g_flip ? "on" : "off", GetCurrentThreadId());
    for (const map_view &view : views) {
        if (!view.map) continue;
        g_host->log("[mapdots] map %p (%u calls, thread %lu): rect %.1f %.1f %.1f %.1f clip %.1f %.1f %.1f %.1f centre %.1f %.1f "
                    "%.1f rot %.3f %.3f %.3f %.3f", (void *)view.map, view.calls, view.thread, view.rect[0], view.rect[1],
                    view.rect[2], view.rect[3], view.clip[0], view.clip[1], view.clip[2], view.clip[3], view.centre[0],
                    view.centre[1], view.centre[2], view.rot[0], view.rot[1], view.rot[2], view.rot[3]);
        if (offscreen(view)) g_host->log("[mapdots]   drawn into a texture (in-dash GPS?): no dots");
        float at[2] = {};
        bool in = false;
        __try {
            uint64_t head[4];
            memcpy(head, (void *)view.map, sizeof head);
            g_host->log("[mapdots]   head %llx (vt rva %llx) %llx %llx %llx", head[0], head[0] - module_base, head[1], head[2], head[3]);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_host->log("[mapdots]   head unreadable");
        }
        __try {
            dot_snapshot *snapshot = new dot_snapshot;
            if (g_snapshot.read(snapshot))
                for (int i = 0; i < snapshot->count; i++) {
                    in = project(view, snapshot->dots[i].x, snapshot->dots[i].z, at);
                    g_host->log("[mapdots]   '%s' %.0f %.0f -> %.1f %.1f %s", snapshot->dots[i].name, snapshot->dots[i].x,
                                snapshot->dots[i].z, at[0], at[1], in ? "" : "(outside)");
                }
            delete snapshot;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_host->log("[mapdots]   projection faulted");
        }
    }
}

void mapdots_cmd(const char *args) {
    while (*args == ' ') args++;
    auto onoff = [](const char *word, volatile bool *flag) {
        while (*word == ' ') word++;
        if (!strcmp(word, "on")) *flag = true;
        else if (!strcmp(word, "off")) *flag = false;
    };
    if (!strcmp(args, "on") || !strcmp(args, "off")) onoff(args, &g_enabled);
    else if (!strncmp(args, "self", 4)) onoff(args + 4, &g_self);
    else if (!strncmp(args, "flip", 4)) onoff(args + 4, &g_flip);
    else if (!strncmp(args, "zones", 5)) return mapzones_cmd(args + 5);
    else if (*args && strcmp(args, "dump")) {
        g_host->log("[mapdots] usage: mapdots on|off | self on|off | flip on|off | zones on|off | dump");
        return;
    }
    dump();
}

void mapdots_init(const ot_host *host) {
    g_host = host;
    net::set_map_style_handler(on_map_style);
    mapzones_init(host);
    ui_register(draw_maps);
}

void mapdots_shutdown() {
    ui_unregister(draw_maps);
    mapzones_shutdown();
    net::set_map_style_handler(nullptr);
    mapdots_unhook();
}

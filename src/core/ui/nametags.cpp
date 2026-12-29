// Name tags above remote players' trucks (docs/15-camera-nametags.md).
//
// Camera (in-game 2026-10-13):
//   mgr = *(game_ctrl+0x960)                 camera manager (persistent)
//   cam = mgr+0x70 ? **(mgr+0x68)            override camera, else
//         (*(mgr+0x38))[*(i32*)(mgr+0x10)]  active camera by index (count at mgr+0x40; 14 cameras, chase = 1)
//   cam+0x38 f32 horizontal fov, +0x3c vertical fov (degrees; 77.40 / 48.52 at 16:9)
//   cam+0x40 placement_t (x, y, z, i16 sx, i16 sz, quat w x y z at +0x50)
//   cam+0xa0 / +0xb4 = tan(hfov/2) / tan(vfov/2) (start of an inverse projection matrix)
// Camera axes: forward = q*(0,0,-1), right = q*(1,0,0), up = q*(0,1,0). (Per-frame draw contexts, game_ctrl+0x1678 views ->
// view+8, carry the same placement at +0x24 but are reallocated every frame, so we don't read those.)
// The game thread copies these into a snapshot; the draw callback (render thread, ui.h) projects with them.
//
// `cam dump [len] [+off ...]`  read-only float/hex dump: default the camera; with offsets, a chain from game_ctrl like `peek`
// `cam w2s`                    log the camera and the projected screen position of our truck and every remote
// `nametags on|off|dist <m>`   toggle / max distance (default on, 500 m)
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "imgui.h"
#include "../game.h"
#include "../quat.h"
#include "../net/net.h"
#include "ui.h"
#include "nametags.h"
#include "../world/camera_mode.h"
#include "shared/otp.h"

using namespace game;

static const ot_host *g_host;

// camera manager (game_ctrl + CTRL_CAMERA) and camera fields
static constexpr size_t MGR_INDEX = 0x10, MGR_ARRAY = 0x38, MGR_COUNT = 0x40, MGR_OVERRIDE = 0x68, MGR_OVERRIDE_ON = 0x70;
static constexpr size_t CAM_FOV_H = 0x38, CAM_FOV_V = 0x3c, CAM_PLACEMENT = 0x40;
static constexpr float TAG_HEIGHT = 4.5f;  // metres above the remote's pose origin
static constexpr int TAG_MAX = 64;

struct name_tag {
    uint16_t player;
    char name[33];
    char role[25];                // "" = plain member (no role tag)
    uint32_t role_rgb, name_rgb;  // 0xRRGGBB; name_rgb otp::NAME_RGB_DEFAULT = white
    double pos[3];                // where the tag sits (world)
};

struct tag_snapshot {
    bool camera_ok;
    camera_view camera;
    int count;
    name_tag tags[TAG_MAX];
};

static ui_shared<tag_snapshot> g_snapshot;
static volatile bool g_enabled = true;
static volatile float g_max_dist = 500.0f;


static void *camera_obj() {
    __try {
        uint8_t *ctrl = (uint8_t *)game_ctrl();
        uint8_t *manager = ctrl ? field<uint8_t *>(ctrl, CTRL_CAMERA) : nullptr;
        if (!manager) return nullptr;
        if (field<uint64_t>(manager, MGR_OVERRIDE_ON)) return *field<void **>(manager, MGR_OVERRIDE);
        int index = field<int32_t>(manager, MGR_INDEX);
        if (index < 0 || (uint64_t)index >= field<uint64_t>(manager, MGR_COUNT)) return nullptr;
        return field<void **>(manager, MGR_ARRAY)[index];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

static bool camera_read_raw(uint8_t *camera, camera_view *out) {
    __try {
        const placement_t &place = *(const placement_t *)(camera + CAM_PLACEMENT);
        out->pos[0] = world_x(place);
        out->pos[1] = place.y;
        out->pos[2] = world_z(place);
        const float q[4] = {place.qw, place.qx, place.qy, place.qz};
        static const float FORWARD[3] = {0, 0, -1}, RIGHT[3] = {1, 0, 0}, UP[3] = {0, 1, 0};
        quat_rotate_f(q, FORWARD, out->forward);
        quat_rotate_f(q, RIGHT, out->right);
        quat_rotate_f(q, UP, out->up);
        float fov_h = field<float>(camera, CAM_FOV_H), fov_v = field<float>(camera, CAM_FOV_V);
        if (!(fov_h > 1.0f && fov_h < 179.0f && fov_v > 1.0f && fov_v < 179.0f)) return false;
        out->tan_h = tanf(fov_h * 0.5f * 3.14159265f / 180.0f);
        out->tan_v = tanf(fov_v * 0.5f * 3.14159265f / 180.0f);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool camera_read(camera_view *out) {
    uint8_t *camera = (uint8_t *)camera_obj();
    return camera && camera_read_raw(camera, out);
}

bool camera_get(camera_view *out) { return camera_read(out); }

// World -> screen pixels. False when behind the camera (or too close to the eye). *depth = distance along the view axis.
static bool world_to_screen(const camera_view &camera, const double world[3], float screen_w, float screen_h, float out[2],
                            float *depth) {
    float rel[3] = {(float)(world[0] - camera.pos[0]), (float)(world[1] - camera.pos[1]), (float)(world[2] - camera.pos[2])};
    float z = rel[0] * camera.forward[0] + rel[1] * camera.forward[1] + rel[2] * camera.forward[2];
    if (depth) *depth = z;
    if (z < 0.1f) return false;
    float x = rel[0] * camera.right[0] + rel[1] * camera.right[1] + rel[2] * camera.right[2];
    float y = rel[0] * camera.up[0] + rel[1] * camera.up[1] + rel[2] * camera.up[2];
    out[0] = (x / (z * camera.tan_h) + 1.0f) * 0.5f * screen_w;
    out[1] = (1.0f - y / (z * camera.tan_v)) * 0.5f * screen_h;
    return true;
}

bool camera_project(const camera_view &camera, const double world[3], float screen_w, float screen_h, float out[2], float *depth) {
    return world_to_screen(camera, world, screen_w, screen_h, out, depth);
}

// ---- game thread ----

void nametags_frame(const ot_state *s) {
    (void)s;
    static tag_snapshot snapshot;  // big-ish; not on the stack
    snapshot.camera_ok = camera_read(&snapshot.camera);
    snapshot.count = 0;
    uint16_t ids[TAG_MAX];
    int count = net::remotes(ids, TAG_MAX);
    for (int i = 0; i < count && snapshot.count < TAG_MAX; i++) {
        net::pose pose;
        if (!net::sample(ids[i], s->time_s, &pose)) continue;
        name_tag &tag = snapshot.tags[snapshot.count++];
        tag.player = ids[i];
        const char *name = net::remote_name(ids[i]);
        snprintf(tag.name, sizeof tag.name, "%s", name ? name : "?");
        const char *role = "";
        tag.role_rgb = 0xffffff;
        tag.name_rgb = otp::NAME_RGB_DEFAULT;
        net::remote_role(ids[i], &role, &tag.role_rgb, &tag.name_rgb);
        snprintf(tag.role, sizeof tag.role, "%s", role);
        tag.pos[0] = pose.pos[0];
        tag.pos[1] = pose.pos[1] + TAG_HEIGHT;
        tag.pos[2] = pose.pos[2];
    }
    g_snapshot.publish(snapshot);
}

// ---- render thread ----

static void text_outlined(ImDrawList *draw, ImFont *font, float size, ImVec2 pos, ImU32 color, const char *text) {
    ImU32 shadow = IM_COL32(0, 0, 0, (color >> IM_COL32_A_SHIFT) & 0xff);
    for (int dx = -1; dx <= 1; dx++)
        for (int dy = -1; dy <= 1; dy++)
            if (dx || dy) draw->AddText(font, size, ImVec2(pos.x + dx, pos.y + dy), shadow, text);
    draw->AddText(font, size, pos, color, text);
}

static ImU32 rgb_color(uint32_t rgb, int alpha) { return IM_COL32((rgb >> 16) & 0xff, (rgb >> 8) & 0xff, rgb & 0xff, alpha); }

static void draw_tags(const ot_ui_ctx *ui) {
    if (!g_enabled) return;
    static tag_snapshot snapshot;  // render thread only
    if (!g_snapshot.read(&snapshot) || !snapshot.camera_ok) return;
    ImDrawList *draw = ImGui::GetBackgroundDrawList();
    ImFont *font = ImGui::GetFont();
    float max_dist = g_max_dist;
    for (int i = 0; i < snapshot.count; i++) {
        const name_tag &tag = snapshot.tags[i];
        float screen[2], depth;
        if (!world_to_screen(snapshot.camera, tag.pos, ui->screen_w, ui->screen_h, screen, &depth)) continue;
        double dx = tag.pos[0] - snapshot.camera.pos[0], dy = tag.pos[1] - snapshot.camera.pos[1],
               dz = tag.pos[2] - snapshot.camera.pos[2];
        float dist = (float)sqrt(dx * dx + dy * dy + dz * dz);
        if (dist > max_dist) continue;
        // Full size up close, shrinking to 60 % at the limit; fade out over the last 20 %.
        float fraction = dist / max_dist;
        float size = ImGui::GetFontSize() * (1.35f - 0.55f * fraction);
        int alpha = fraction < 0.8f ? 255 : (int)(255 * (1.0f - (fraction - 0.8f) / 0.2f));
        // "[Role] Name": the role tag in the role colour, the name in the name colour (server-assigned, PLAYER_ROLE).
        char role_tag[32] = "";
        if (tag.role[0]) snprintf(role_tag, sizeof role_tag, "[%s] ", tag.role);
        ImVec2 role_size = role_tag[0] ? font->CalcTextSizeA(size, FLT_MAX, 0.0f, role_tag) : ImVec2(0, 0);
        ImVec2 name_size = font->CalcTextSizeA(size, FLT_MAX, 0.0f, tag.name);
        float x = floorf(screen[0] - (role_size.x + name_size.x) * 0.5f), y = floorf(screen[1] - name_size.y);
        if (role_tag[0]) text_outlined(draw, font, size, ImVec2(x, y), rgb_color(tag.role_rgb, alpha), role_tag);
        uint32_t name_rgb = tag.name_rgb == otp::NAME_RGB_DEFAULT ? 0xffffff : tag.name_rgb;
        text_outlined(draw, font, size, ImVec2(x + role_size.x, y), rgb_color(name_rgb, alpha), tag.name);
    }
}

// ---- commands ----

// args: [len hex] [+off ...]: with no offsets, dump the camera; otherwise start at game_ctrl and follow the chain like
// `peek` (each +off: p = *(p) + off; the first one is relative to game_ctrl itself), e.g. `cam dump 200 +1678 +8 +0`.
static void cam_dump(const char *args) {
    char *end;
    unsigned len = (unsigned)strtoul(args, &end, 16);
    if (!len) len = 0xc0;
    while (*end == ' ') end++;
    void *obj;
    if (*end == '+') {
        uintptr_t addr = (uintptr_t)game_ctrl();
        if (!addr) {
            g_host->log("[cam] no game_ctrl");
            return;
        }
        bool first = true;
        while (*end == '+') {
            uint64_t offset = strtoull(end + 1, &end, 16), value;
            if (first) {
                addr += offset;
                first = false;
            } else {
                if (!peek_u64(addr, &value) || !value) {
                    g_host->log("[cam] chain: null/unreadable at %p", (void *)addr);
                    return;
                }
                addr = (uintptr_t)value + offset;
            }
            while (*end == ' ') end++;
        }
        obj = (void *)addr;
    } else {
        obj = camera_obj();
    }
    if (!obj) {
        g_host->log("[cam] no camera (no profile loaded?)");
        return;
    }
    g_host->log("[cam] dump %p", obj);
    for (unsigned offset = 0; offset < len; offset += 16) {
        uint64_t low, high;
        if (!peek_u64((uintptr_t)obj + offset, &low) || !peek_u64((uintptr_t)obj + offset + 8, &high)) {
            g_host->log("[cam] unreadable at +%x", offset);
            return;
        }
        uint32_t words[4] = {(uint32_t)low, (uint32_t)(low >> 32), (uint32_t)high, (uint32_t)(high >> 32)};
        float floats[4];
        memcpy(floats, words, sizeof floats);
        g_host->log("[cam] +%03x: %08x %08x %08x %08x | %11.4f %11.4f %11.4f %11.4f", offset, words[0], words[1], words[2],
                    words[3], floats[0], floats[1], floats[2], floats[3]);
    }
}

static void cam_w2s() {
    camera_view camera;
    if (!camera_read(&camera)) {
        g_host->log("[cam] no camera / bad fov");
        return;
    }
    g_host->log("[cam] pos %.2f %.2f %.2f fwd %.3f %.3f %.3f tan_h %.4f tan_v %.4f", camera.pos[0], camera.pos[1], camera.pos[2],
                camera.forward[0], camera.forward[1], camera.forward[2], camera.tan_h, camera.tan_v);
    const float screen_w = 1920, screen_h = 1080;  // log only; the overlay uses the real back buffer size
    if (void *truck = local_truck()) {
        double world[3] = {};
        placement_t place;
        if (vcall<bool>(truck, V_GET_PLACEMENT, &place)) {
            world[0] = world_x(place);
            world[1] = place.y;
            world[2] = world_z(place);
        }
        float screen[2] = {}, depth;
        bool ok = world_to_screen(camera, world, screen_w, screen_h, screen, &depth);
        g_host->log("[cam] our truck %.1f %.1f %.1f -> %s %.0f, %.0f (depth %.1f m, 1920x1080)", world[0], world[1], world[2],
                    ok ? "screen" : "BEHIND", screen[0], screen[1], depth);
    }
    tag_snapshot *snapshot = new tag_snapshot;
    if (g_snapshot.read(snapshot))
        for (int i = 0; i < snapshot->count; i++) {
            float screen[2] = {}, depth;
            bool ok = world_to_screen(camera, snapshot->tags[i].pos, screen_w, screen_h, screen, &depth);
            g_host->log("[cam] tag %u '%s' [%s] -> %s %.0f, %.0f (depth %.1f m)", snapshot->tags[i].player, snapshot->tags[i].name,
                        snapshot->tags[i].role, ok ? "screen" : "BEHIND", screen[0], screen[1], depth);
        }
    delete snapshot;
}

void nametags_init(const ot_host *host) {
    g_host = host;
    cammode::init(host);
    ui_register(draw_tags);
}

void nametags_shutdown() { ui_unregister(draw_tags); }

void nametags_cmd(const char *args) {
    while (*args == ' ') args++;
    if (!strncmp(args, "dump", 4)) {
        cam_dump(args + 4);
        return;
    }
    if (!strncmp(args, "w2s", 3)) {
        cam_w2s();
        return;
    }
    if (!strncmp(args, "list", 4) || !strncmp(args, "set", 3)) {
        cammode::cmd(args);
        return;
    }
    g_host->log("[cam] usage: cam dump [len] [+off ...] | cam w2s | cam list | cam set <mode|name>");
}

bool nametags_enabled() { return g_enabled; }

void nametags_tags_cmd(const char *args) {
    while (*args == ' ') args++;
    if (!strcmp(args, "on")) {
        g_enabled = true;
    } else if (!strcmp(args, "off")) {
        g_enabled = false;
    } else if (!strncmp(args, "dist ", 5)) {
        float dist = (float)atof(args + 5);
        if (dist > 10) g_max_dist = dist;
    } else if (*args) {
        g_host->log("[nametags] usage: nametags on|off|dist <m>");
        return;
    }
    g_host->log("[nametags] %s, max %.0f m", g_enabled ? "on" : "off", (double)g_max_dist);
}

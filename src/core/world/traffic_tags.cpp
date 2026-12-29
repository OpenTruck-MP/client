// Debug labels over AI cars (`traffic tags on|off|dist <m>`, default off): whose car it is, speed, and what the jam cleanup
// (traffic_cleanup.cpp) thinks of it. Own cars: "P<me> #<game id> <chain>", speed or time standing still, the cleanup rule and
// its clock. Received cars: "P<owner> <name> #<net id> <chain>", the owner's speed, drawn by a pool car or not, packet age.
// The game thread builds a snapshot every frame; the render thread (ui.h) projects and draws it like the name tags.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "imgui.h"
#include "traffic.h"
#include "traffic_cars.h"
#include "../core_internal.h"
#include "../net/net.h"
#include "../ui/ui.h"
#include "../ui/nametags.h"

constexpr int TAG_MAX = 192, LINES = 3;
constexpr float TAG_HEIGHT = 3.5f;  // metres above the car's origin

struct car_tag {
    double pos[3];
    char line[LINES][72];
    ImU32 color[LINES];
};
struct tags_snapshot {
    bool camera_ok;
    camera_view camera;
    int count;
    car_tag tags[TAG_MAX];
};
static ui_shared<tags_snapshot> g_snapshot;
static volatile bool g_enabled;
static volatile float g_max_dist = 250.0f;

constexpr ImU32 C_OWN = IM_COL32(140, 255, 140, 255), C_REMOTE = IM_COL32(120, 210, 255, 255), C_TEXT = IM_COL32(235, 235, 235, 255),
                C_DIM = IM_COL32(170, 170, 170, 255), C_CLOCK = IM_COL32(255, 210, 80, 255), C_DUE = IM_COL32(255, 90, 90, 255);

static const char *short_chain(const char *chain) { return strncmp(chain, "traffic.", 8) ? chain : chain + 8; }

static void own_tag(car_tag &tag, const game_car &car, uint16_t me) {
    char chain[128] = "?";
    uint16_t variant;
    uint32_t seed;
    traffic_car_spec(car.vehicle, chain, sizeof chain, &variant, &seed);
    snprintf(tag.line[0], sizeof tag.line[0], "P%u (me) #%u %s", me, car.id, short_chain(chain));
    tag.color[0] = C_OWN;
    cleanup_status st;
    if (!traffic_cleanup_status(car.vehicle, car.id, &st)) {
        snprintf(tag.line[1], sizeof tag.line[1], "cleanup not tracking");
        tag.color[1] = C_DIM;
        tag.line[2][0] = 0;
        return;
    }
    if (st.still >= 2) snprintf(tag.line[1], sizeof tag.line[1], "stopped %.0f s%s", st.still, st.crashed ? ", CRASHED" : "");
    else snprintf(tag.line[1], sizeof tag.line[1], "%.0f mph%s", st.speed * 2.23694f, st.crashed ? ", CRASHED" : "");
    tag.color[1] = st.crashed ? C_DUE : C_TEXT;
    static const char *const RULE[] = {"", "in a queue (car ahead)", "queue head", "crashed", "inside a car of P"};
    char rule[48];
    if (st.rule == CR_OVERLAP) snprintf(rule, sizeof rule, "%s%u", RULE[st.rule], st.overlap_owner);
    else snprintf(rule, sizeof rule, "%s", RULE[st.rule]);
    if (st.rule == CR_MOVING) {
        tag.line[2][0] = 0;
    } else if (st.rule == CR_QUEUED) {
        snprintf(tag.line[2], sizeof tag.line[2], "%s", rule);
        tag.color[2] = C_DIM;
    } else if (st.left > 0) {
        snprintf(tag.line[2], sizeof tag.line[2], "%s: remove in %.0f s%s", rule, st.left, st.enabled ? "" : " (cleanup OFF)");
        tag.color[2] = C_CLOCK;
    } else {
        if (!st.enabled) snprintf(tag.line[2], sizeof tag.line[2], "%s: DUE, cleanup OFF", rule);
        else if (!st.seen || st.stage == CS_FORCE) snprintf(tag.line[2], sizeof tag.line[2], "%s: DUE, removing", rule);
        else snprintf(tag.line[2], sizeof tag.line[2], "%s: DUE, seen%s; forced in %.0f s", rule,
                      st.stage == CS_RELAXED ? " (relaxed)" : "", st.force_in);
        tag.color[2] = C_DUE;
    }
}

static void remote_tag(car_tag &tag, const recv_debug &d) {
    const char *name = net::remote_name(d.owner);
    snprintf(tag.line[0], sizeof tag.line[0], "P%u %s #%u %s", d.owner, name ? name : "?", d.car, short_chain(d.chain));
    tag.color[0] = C_REMOTE;
    snprintf(tag.line[1], sizeof tag.line[1], "%.0f mph (owner's)", d.speed * 2.23694f);
    tag.color[1] = C_TEXT;
    if (d.ai >= 0) snprintf(tag.line[2], sizeof tag.line[2], "drawn (pool %d)%s", d.ai, d.on_lane ? ", on lane" : "");
    else snprintf(tag.line[2], sizeof tag.line[2], "not drawn");
    if (d.age > 0.5f) {
        size_t len = strlen(tag.line[2]);
        snprintf(tag.line[2] + len, sizeof tag.line[2] - len, ", last packet %.1f s ago", d.age);
    }
    tag.color[2] = d.age > 0.5f ? C_DUE : C_DIM;
}

// ---- game thread ----
void traffic_tags_frame(const ot_state *s) {
    if (!g_enabled) return;
    static tags_snapshot snap;
    snap.camera_ok = camera_get(&snap.camera);
    snap.count = 0;
    if (!snap.camera_ok) {
        g_snapshot.publish(snap);
        return;
    }
    double range_sq = (double)g_max_dist * g_max_dist;
    auto near_camera = [&](const double p[3]) {
        double dx = p[0] - snap.camera.pos[0], dy = p[1] - snap.camera.pos[1], dz = p[2] - snap.camera.pos[2];
        return dx * dx + dy * dy + dz * dz < range_sq;
    };
    static game_car cars[MAX_CARS];
    int count = traffic_read_cars(cars, MAX_CARS);
    uint16_t me = net::my_id();
    for (int i = 0; i < count && snap.count < TAG_MAX; i++) {
        if (cars[i].mode != 0) continue;  // pool cars drawing received ones: tagged from the receiver below
        double w[3];
        traffic_car_world(cars[i], w);
        if (!near_camera(w)) continue;
        car_tag &tag = snap.tags[snap.count++];
        memcpy(tag.pos, w, sizeof w);
        tag.pos[1] += TAG_HEIGHT;
        own_tag(tag, cars[i], me);
    }
    static recv_debug received[256];
    int n = traffic_recv_debug(received, 256);
    for (int i = 0; i < n && snap.count < TAG_MAX; i++) {
        if (!near_camera(received[i].pos)) continue;
        car_tag &tag = snap.tags[snap.count++];
        memcpy(tag.pos, received[i].pos, sizeof tag.pos);
        tag.pos[1] += TAG_HEIGHT;
        remote_tag(tag, received[i]);
    }
    (void)s;
    g_snapshot.publish(snap);
}

// ---- render thread ----
static void text_outlined(ImDrawList *draw, ImFont *font, float size, ImVec2 pos, ImU32 color, const char *text) {
    for (int dx = -1; dx <= 1; dx++)
        for (int dy = -1; dy <= 1; dy++)
            if (dx || dy) draw->AddText(font, size, ImVec2(pos.x + dx, pos.y + dy), IM_COL32(0, 0, 0, 255), text);
    draw->AddText(font, size, pos, color, text);
}
static void draw_tags(const ot_ui_ctx *ui) {
    if (!g_enabled) return;
    static tags_snapshot snap;  // render thread only
    if (!g_snapshot.read(&snap) || !snap.camera_ok) return;
    ImDrawList *draw = ImGui::GetBackgroundDrawList();
    ImFont *font = ImGui::GetFont();
    for (int i = 0; i < snap.count; i++) {
        const car_tag &tag = snap.tags[i];
        float screen[2], depth;
        if (!camera_project(snap.camera, tag.pos, ui->screen_w, ui->screen_h, screen, &depth)) continue;
        float size = ImGui::GetFontSize() * (depth < 30 ? 1.0f : depth > 200 ? 0.7f : 1.0f - 0.3f * (depth - 30) / 170);
        int lines = 0;
        for (int k = 0; k < LINES; k++) lines += tag.line[k][0] != 0;
        float y = floorf(screen[1] - lines * size);
        for (int k = 0; k < LINES; k++) {
            if (!tag.line[k][0]) continue;
            ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, tag.line[k]);
            text_outlined(draw, font, size, ImVec2(floorf(screen[0] - extent.x * 0.5f), y), tag.color[k], tag.line[k]);
            y += size;
        }
    }
}

// ---- entry points ----
void traffic_tags_init() { ui_register(draw_tags); }
void traffic_tags_shutdown() { ui_unregister(draw_tags); }

void traffic_tags_cmd(const char *args) {
    while (*args == ' ') args++;
    if (!strcmp(args, "on")) {
        g_enabled = true;
    } else if (!strcmp(args, "off")) {
        g_enabled = false;
    } else if (!strncmp(args, "dist ", 5)) {
        float dist = (float)atof(args + 5);
        if (dist > 10) g_max_dist = dist;
    } else if (*args) {
        g_host->log("[traffic] usage: traffic tags on|off|dist <m>");
        return;
    }
    g_host->log("[traffic] debug tags %s, within %.0f m of the camera", g_enabled ? "on" : "off", (double)g_max_dist);
}

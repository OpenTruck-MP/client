// Test tooling commands in the core (docs/21-test-tools.md): `status` (one JSON line), `shot` / `shot at <who>`, `input ...`,
// `quit`. Screenshots, input and quit are done by the plugin host (host/devtools.cpp); these only pass them on, and `shot at`
// adds the crop around a player from the game camera. Game thread.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "core_internal.h"
#include "ui/nametags.h"
#include "ot_rev.h"

using namespace game;

const char *g_cmd_reply_id;  // set by poll_commands while an "@<id> <command>" line runs (core.cpp)
static double g_fps, g_fps_window_start;
static uint64_t g_fps_window_frames;

void devcmd_frame(const ot_state *s) {
    if (g_fps_window_start == 0 || s->time_s < g_fps_window_start) {
        g_fps_window_start = s->time_s;
        g_fps_window_frames = s->frame;
        return;
    }
    if (s->time_s - g_fps_window_start >= 1.0) {
        g_fps = (double)(s->frame - g_fps_window_frames) / (s->time_s - g_fps_window_start);
        g_fps_window_start = s->time_s;
        g_fps_window_frames = s->frame;
    }
}
double devcmd_fps() { return g_fps; }

static void json_str(char *out, size_t size, const char *in) {
    size_t n = 0;
    if (size < 3) return;
    out[n++] = '"';
    for (; in && *in && n + 8 < size; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') {
            out[n++] = '\\';
            out[n++] = (char)c;
        } else if (c < 0x20) {
            n += snprintf(out + n, size - n, "\\u%04x", c);
        } else {
            out[n++] = (char)c;
        }
    }
    out[n++] = '"';
    out[n] = 0;
}

static bool host_has_cmd() { return g_host && OT_HOST_HAS(g_host, host_cmd) && g_host->host_cmd; }

// Pass a host command on, with our reply id (so replies\h<id>.json comes from the host).
static bool host_send(const char *command, char *host_id, size_t host_id_size) {
    if (!host_has_cmd()) {
        g_host->log("[core] this plugin dll is too old for host commands (shot/input/quit): reinstall opentruck.dll (docs/21)");
        return false;
    }
    static unsigned counter;
    snprintf(host_id, host_id_size, "%s%s%u", g_cmd_reply_id ? g_cmd_reply_id : "c", g_cmd_reply_id ? "_" : "", ++counter);
    char line[600];
    snprintf(line, sizeof line, "@%s %s", host_id, command);
    return g_host->host_cmd(line) != 0;
}

// `status`: "[core] status {json}" with everything a test script asks first.
void cmd_status(const ot_state *s) {
    static char out[8192];
    size_t n = 0;
    char text[600], host[80], name[80];
    const build_t *b = build_ok() ? current_build() : nullptr;
    json_str(text, sizeof text, net::status_text());
    n += snprintf(out + n, sizeof out - n,
                  "{\"rev\":\"%s\",\"game\":\"%s\",\"build_ok\":%s,\"version\":\"%s\",\"frame\":%llu,\"time\":%.3f,\"fps\":%.1f,"
                  "\"paused\":%d,\"x\":%.2f,\"y\":%.2f,\"z\":%.2f,\"heading\":%.4f,\"speed\":%.2f,\"spawn_state\":%d,"
                  "\"net\":{\"active\":%s,\"id\":%u,\"status\":%s",
                  OT_GIT_REV, games::running().short_name, b ? "true" : "false", b ? b->version : "", (unsigned long long)s->frame,
                  s->time_s, g_fps, s->paused, s->x, s->y, s->z, s->heading, s->speed, (int)g_spawn_state,
                  net::active() ? "true" : "false", net::my_id(), text);
    net::persist me;
    if (net::get_persist(&me)) {
        json_str(host, sizeof host, me.host);
        json_str(name, sizeof name, me.name);
        n += snprintf(out + n, sizeof out - n, ",\"server\":%s,\"port\":%u,\"name\":%s", host, me.port, name);
    }
    n += snprintf(out + n, sizeof out - n, ",\"remotes\":[");
    uint16_t ids[64];
    int count = net::my_id() ? net::remotes(ids, 64) : 0;
    for (int i = 0; i < count && n + 200 < sizeof out; i++) {
        net::pose pose;
        bool have = net::sample(ids[i], s->time_s, &pose);
        json_str(name, sizeof name, net::remote_name(ids[i]));
        if (have)
            n += snprintf(out + n, sizeof out - n, "%s{\"id\":%u,\"name\":%s,\"x\":%.1f,\"z\":%.1f,\"dist\":%.1f}", i ? "," : "", ids[i], name,
                          pose.pos[0], pose.pos[2], hypot(pose.pos[0] - s->x, pose.pos[2] - s->z));
        else n += snprintf(out + n, sizeof out - n, "%s{\"id\":%u,\"name\":%s}", i ? "," : "", ids[i], name);
    }
    snprintf(out + n, sizeof out - n, "]}}");
    g_host->log("[core] status %s", out);
}

static bool find_player(const char *who, const ot_state *s, double now, double pos[3], char *label, size_t label_size) {
    if (!strcmp(who, "me")) {
        pos[0] = s->x, pos[1] = s->y + 1.5, pos[2] = s->z;
        snprintf(label, label_size, "me");
        return true;
    }
    uint16_t ids[256];
    int count = net::my_id() ? net::remotes(ids, 256) : 0;
    char *end;
    long wanted = strtol(who, &end, 10);
    for (int i = 0; i < count; i++) {
        bool match = (*end == 0 && end != who) ? ids[i] == wanted : _stricmp(net::remote_name(ids[i]), who) == 0;
        if (!match) continue;
        net::pose pose;
        if (!net::sample(ids[i], now, &pose)) {
            g_host->log("[core] shot at: player %u has no position yet", ids[i]);
            return false;
        }
        pos[0] = pose.pos[0], pos[1] = pose.pos[1] + 1.5, pos[2] = pose.pos[2];
        snprintf(label, label_size, "%u", ids[i]);
        return true;
    }
    g_host->log("[core] shot at: no player '%s' (users lists them; `me` = our truck)", who);
    return false;
}

// `shot [name] [scale] [png|jpg] [crop ...]` (straight to the host) | `shot at <me|id|name> [metres] [name] [scale] [png|jpg]`
// (crop around that player: about `metres` wide at its distance, default 30).
void cmd_shot(const ot_state *s, const char *args) {
    while (*args == ' ') args++;
    char command[600], host_id[64];
    if (!strncmp(args, "at ", 3)) {
        char who[64] = {0};
        int used = 0;
        if (sscanf(args + 3, "%63s%n", who, &used) != 1) {
            g_host->log("[core] shot at <me|id|name> [metres] [name] [scale] [png|jpg]");
            return;
        }
        const char *rest = args + 3 + used;
        double metres = 30;
        char *end;
        double number = strtod(rest, &end);
        if (end != rest && number > 0) {
            metres = number;
            rest = end;
        }
        double pos[3];
        char label[32];
        if (!build_ok()) {
            g_host->log("[core] shot at: needs game memory (the camera), refused on this game build");
            return;
        }
        if (!find_player(who, s, s->time_s, pos, label, sizeof label)) return;
        camera_view camera;
        if (!camera_get(&camera)) {
            g_host->log("[core] shot at: no game camera");
            return;
        }
        float screen[2], depth;
        if (!camera_project(camera, pos, 1.0f, 1.0f, screen, &depth) || screen[0] < -0.2f || screen[0] > 1.2f || screen[1] < -0.2f ||
            screen[1] > 1.2f) {
            g_host->log("[core] shot at %s: not in view (behind the camera or off screen); full frame instead", who);
            snprintf(command, sizeof command, "shot %s", rest);
        } else {
            float size = (float)(metres / (depth * camera.tan_h * 2.0));  // fraction of the screen width (and height: same aspect)
            size = size < 0.15f ? 0.15f : size > 1 ? 1 : size;
            float x = screen[0] - size / 2, y = screen[1] - size / 2;
            x = x < 0 ? 0 : x + size > 1 ? 1 - size : x;
            y = y < 0 ? 0 : y + size > 1 ? 1 - size : y;
            bool has_scale = false;  // a token that is all number
            char token[96];
            for (int pos = 0, used2; sscanf(rest + pos, "%95s%n", token, &used2) == 1; pos += used2) {
                char *token_end;
                strtod(token, &token_end);
                if (token_end != token && *token_end == 0) has_scale = true;
            }
            snprintf(command, sizeof command, "shot %s%s crop %.4f %.4f %.4f %.4f", rest, has_scale ? "" : " 1", x, y, size, size);
            g_host->log("[core] shot at %s: %.0f m away, screen (%.2f, %.2f), crop %.2f of the frame", label, depth, screen[0], screen[1], size);
        }
    } else {
        snprintf(command, sizeof command, "shot %s", args);
    }
    if (host_send(command, host_id, sizeof host_id)) g_host->log("[core] shot: queued in the host, host reply h%s", host_id);
}

// `input ...` and `quit`: straight to the host.
void cmd_host(const char *line) {
    char host_id[64];
    if (host_send(line, host_id, sizeof host_id)) g_host->log("[core] %s: passed to the host (reply h%s)", line, host_id);
}

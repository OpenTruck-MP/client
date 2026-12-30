// Runs the core's network module (client/src/core/net.cpp) outside the game against a real server, e.g. with
// the server repo's tools/fake_client.py driving a circle. Checks join, roster, interpolated samples and the hot-reload rejoin (same nonce).
//   net_selftest [ip] [port] [seconds] [key file] [expected role]
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <string>

#include "../src/core/net/net.h"
#include "../src/core/world/rules_state.h"

static void log_line(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
    fflush(stdout);
}

static double now_s() {
    static LARGE_INTEGER freq, start;
    LARGE_INTEGER count;
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
    }
    QueryPerformanceCounter(&count);
    return (double)(count.QuadPart - start.QuadPart) / (double)freq.QuadPart;
}

int main(int argc, char **argv) {
    const char *ip = argc > 1 ? argv[1] : "127.0.0.1";
    uint16_t port = (uint16_t)(argc > 2 ? atoi(argv[2]) : 42870);
    double secs = argc > 3 ? atof(argv[3]) : 6;
    net::set_log(log_line);
    net::set_map_share(true);  // a server with --public-map shows us (its tools/map_test.py checks the rest)
    // optional: [key file] [expected role]: player key auth + PLAYER_ROLE (docs/04 "Player keys and roles")
    const char *key_file = argc > 4 ? argv[4] : nullptr, *want_role = argc > 5 ? argv[5] : nullptr;
    if (key_file && !net::load_identity(key_file)) return 1;
    const char *accessories[] = {"/def/vehicle/truck/selftest/chassis.sii", "/def/vehicle/truck/selftest/cabin.sii"};
    net::set_accessories(0, accessories, 2);
    // CLIENT_UPDATE (server_cmd.txt `update ...` while this runs): every copy is reported (the server sends 3)
    static rules_state rules;  // printed when they change (world/rules.cpp is the game's side)
    net::set_rules_handler([](const uint8_t *body, int body_len) {
        if (!rules.take(body, body_len, now_s())) return;
        log_line("[selftest] RULES fatigue %d fines %d fuel %d speed-limit %d traffic-density %d", rules.value[otp::RULE_FATIGUE], rules.value[otp::RULE_FINES],
                 rules.value[otp::RULE_FUEL], rules.value[otp::RULE_SPEED_LIMIT], rules.value[otp::RULE_TRAFFIC_DENSITY]);
    });
    net::set_update_handler([](const char *build) { log_line("[selftest] CLIENT_UPDATE received (build '%s')", build); });
    if (!net::connect(ip, port, "selftest", 0, now_s())) return 1;
    uint16_t first_id = 0, reload_id = 0;
    bool reloaded = false;
    int samples = 0, moving = 0;
    double next_send = 0, next_sample = 0, last_x = 0;
    while (now_s() < secs) {
        double now = now_s();
        net::poll(now);
        if (now >= next_send) {
            next_send = now + 0.1;
            net::pose pose = {};
            pose.flags = 4;
            pose.pos[0] = 10;
            pose.pos[2] = 20;
            pose.q[0] = 1;
            net::send_state(now, pose);
        }
        if (!first_id && net::my_id()) first_id = net::my_id();
        // halfway: simulate a core reload (close without LEAVE, reconnect with the same nonce from a new socket)
        if (!reloaded && now > secs / 2 && first_id) {
            reloaded = true;
            net::persist saved;
            net::get_persist(&saved);
            net::disconnect(false);
            net::connect(saved.host, saved.port, saved.name, saved.nonce, now);
        }
        if (reloaded && !reload_id && net::my_id()) reload_id = net::my_id();
        if (now >= next_sample && net::roster_ready(now)) {
            next_sample = now + 0.5;
            uint16_t ids[8];
            int count = net::remotes(ids, 8);
            for (int i = 0; i < count; i++) {
                net::pose pose;
                if (!net::sample(ids[i], now, &pose)) continue;
                samples++;
                if (fabs(pose.pos[0] - last_x) > 0.01) moving++;
                last_x = pose.pos[0];
                printf("  t=%.1f player %u '%s' at (%.2f, %.2f, %.2f) q=(%.3f %.3f %.3f %.3f) steer %.2f%s\n", now, ids[i],
                       net::remote_name(ids[i]), pose.pos[0], pose.pos[1], pose.pos[2], pose.q[0], pose.q[1], pose.q[2], pose.q[3],
                       pose.steer, pose.trailer ? " +trailer" : "");
            }
        }
        Sleep(5);
    }
    net::status(now_s());
    // assembled accessory sets (what the core builds a remote's definition from): each entry must be a non-empty string and
    // the list must hash to the announced FNV-1a
    int acc_sets = 0, acc_bad = 0;
    uint16_t ids[64];
    int remote_count = net::remotes(ids, 64);
    for (int i = 0; i < remote_count; i++) {
        uint32_t announced_hash;
        const char *list;
        int count;
        if (!net::accessories(ids[i], 0, &announced_hash, &list, &count)) continue;
        uint32_t hash = 2166136261u;  // FNV-1a over every entry including its terminating zero
        const char *entry = list;
        for (int k = 0; k < count; k++, entry += strlen(entry) + 1) {
            if (!*entry) acc_bad++;
            for (const char *c = entry;; c++) {
                hash = (hash ^ (uint8_t)*c) * 16777619u;
                if (!*c) break;
            }
            if (k < 3 || k == count - 1) printf("  player %u acc[%d] %s\n", ids[i], k, entry);
        }
        if (hash != announced_hash) acc_bad++;
        printf("  player %u: %d accessory entries, hash %08x (%s)\n", ids[i], count, announced_hash,
               hash == announced_hash ? "matches" : "MISMATCH");
        acc_sets++;
    }
    for (int i = 0; i < remote_count; i++) {
        const char *role;
        uint32_t role_color, name_color;
        if (net::remote_role(ids[i], &role, &role_color, &name_color))
            printf("  player %u role '%s' colour %06x name %08x\n", ids[i], role, role_color, name_color);
    }
    std::string my_role = net::my_role();  // copied before disconnect
    bool role_ok = !want_role || my_role == want_role;
    printf("  our role '%s'%s\n", my_role.c_str(), want_role ? (role_ok ? " (as expected)" : " (UNEXPECTED)") : "");
    net::disconnect(true);
    bool ok = first_id && reload_id == first_id && samples > 0 && moving > 0 && !acc_bad && role_ok;
    printf("RESULT %s: id %u, id after reload %u, %d samples (%d moving), %d accessory sets (%d bad)\n", ok ? "PASS" : "FAIL",
           first_id, reload_id, samples, moving, acc_sets, acc_bad);
    return ok ? 0 : 1;
}

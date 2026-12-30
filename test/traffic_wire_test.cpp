// TRAFFIC_CREATE through a real server (started with --traffic shared --auth optional): run `traffic_wire_test recv [ip] [port]` and
// `traffic_wire_test send [ip] [port]` together. The receiver checks the spec, body offset and cargo token of every kind of tail.
#include <windows.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/core/net/net.h"
#include "shared/otp.h"

static void log_line(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
    fflush(stdout);
}
static double now_s() { return GetTickCount64() / 1000.0; }

constexpr uint64_t CARGO = 0xc720;  // "hay"
// car 1: offset + cargo, 2: cargo only, 3: offset only, 4: neither
static net::traffic_create_msg car(uint32_t id) {
    net::traffic_create_msg msg = {};
    msg.car = id;
    msg.count = 1;
    strcpy(msg.paths[0], "/def/vehicle/ai/test/chassis.sii");
    msg.has_spec = true;
    strcpy(msg.chain, "traffic.pet579_c");
    strcpy(msg.trailer_chain, "truck_semi");
    msg.variant = 0xffff;
    msg.seed = 0x1234abcd;
    if (id == 1 || id == 3) msg.has_body_off = true, msg.body_off[1] = 0.31f, msg.body_off[2] = 2.5f;
    if (id == 1 || id == 2) msg.cargo = CARGO;
    return msg;
}
static int g_good, g_bad;
static uint32_t g_seen;
static void on_create(uint16_t, const net::traffic_create_msg &got) {
    if (got.car < 1 || got.car > 4) return;
    net::traffic_create_msg want = car(got.car);
    bool ok = got.has_spec && !strcmp(got.chain, want.chain) && !strcmp(got.trailer_chain, want.trailer_chain) && got.variant == want.variant &&
              got.seed == want.seed && got.has_body_off == want.has_body_off && fabs(got.body_off[2] - want.body_off[2]) < 0.002 &&
              got.cargo == want.cargo;
    log_line("[wire] car %u: offset %d (%.2f) cargo %llx: %s", got.car, got.has_body_off, got.body_off[2], (unsigned long long)got.cargo,
             ok ? "ok" : "WRONG");
    ok ? g_good++ : g_bad++;
    g_seen |= 1u << got.car;
}
static void on_state(uint16_t, uint32_t, const net::traffic_car_msg *, int) {}
static void on_remove(uint16_t, const uint32_t *, int, bool) {}

int main(int argc, char **argv) {
    bool send = argc > 1 && !strcmp(argv[1], "send");
    const char *ip = argc > 2 ? argv[2] : "127.0.0.1";
    uint16_t port = (uint16_t)(argc > 3 ? atoi(argv[3]) : 42870);
    static const net::traffic_handlers handlers = {on_create, on_state, on_remove};
    net::set_log(log_line);
    net::set_traffic_handlers(&handlers);
    net::set_traffic_caps(otp::TC_SHARED);
    double start = now_s(), next = 0, next_create = start + 2;
    if (!net::connect(ip, port, send ? "wire_send" : "wire_recv", 0, start)) return 1;
    while (now_s() - start < 8) {
        double now = now_s();
        net::poll(now);
        if (now >= next) {
            next = now + 0.1;
            net::pose pose = {};
            pose.flags = 4;
            pose.q[0] = 1;
            net::send_state(now, pose);
        }
        if (send && net::my_id() && now >= next_create) {
            next_create = now + 2;
            for (uint32_t id = 1; id <= 4; id++) if (!net::send_traffic_create(car(id))) log_line("[wire] car %u not sent", id);
        }
        Sleep(5);
    }
    net::disconnect(true);
    if (send) return 0;
    bool ok = g_seen == 0x1e && !g_bad;
    log_line("[wire] %d good, %d bad: %s", g_good, g_bad, ok ? "PASS" : "FAIL");
    return !ok;
}

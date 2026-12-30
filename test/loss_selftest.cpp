// The core's network module (net/net.cpp) over a bad connection, against a real server behind the server repo's tools/netem.py:
//   loss_selftest <ip> <port> <key file> [props]
// Asks for props that mustn't get lost or doubled. The server needs --prop-roles all. test/loss_test.py starts all of it.
// Exit code = failures.
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <set>
#include <string>

#include "../src/core/net/net.h"

static void log_line(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("  (%.1f)\n", GetTickCount64() / 1000.0);
    fflush(stdout);
}
static double now_s() { return GetTickCount64() / 1000.0; }
static std::set<uint32_t> g_props;
static uint16_t g_id;
static void on_prop(const net::prop_msg &msg) {
    if (msg.owner == g_id) g_props.insert(msg.id);
}
static void on_remove(uint32_t) {}
static std::set<uint32_t> g_listed;
static int g_lists;
static void on_list(const uint32_t *ids, int count) {
    g_listed = std::set<uint32_t>(ids, ids + count);
    g_lists++;
}

static void run(double secs) {
    for (double end = now_s() + secs; now_s() < end; Sleep(5)) net::poll(now_s());
}
int main(int argc, char **argv) {
    if (argc < 4) return 2;
    int want = argc > 4 ? atoi(argv[4]) : 20, failed = 0;
    net::set_log(log_line);
    net::prop_handlers handlers = {on_prop, on_remove, on_list};
    net::set_prop_handlers(&handlers);
    if (!net::load_identity(argv[3]) || !net::connect(argv[1], (uint16_t)atoi(argv[2]), "lossy", 0, now_s())) return 1;
    for (int i = 0; i < 200 && !net::my_id(); i++) run(0.1);
    g_id = net::my_id();
    run(3);  // the key proof may need a few tries, and until then nothing of ours counts
    for (int i = 0; i < want; i++) {
        net::prop_msg msg = {};
        msg.q[0] = 1;
        msg.pos[0] = i;
        strcpy(msg.path, "/model/test.pmd");
        net::send_prop(msg);
        run(0.1);
    }
    run(11);  // the last repeats
    g_lists = 0;
    for (int i = 0; i < 60 && !g_lists; i++) run(0.5);  // a list from after that. It comes every 5 s, and may be lost too
    if (!g_lists) printf("no list came\n");
    printf("%d asked, %d seen, %d on the server\n", want, (int)g_props.size(), (int)g_listed.size());
    failed += !g_lists || (int)g_listed.size() != want;
    net::disconnect(true);
    printf("%s\n", failed ? "FAILED" : "passed");
    return failed;
}

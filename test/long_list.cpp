// The longest accessory lists through a real server, for test/long_list_test.py: long_list send|recv <port> <key file> <seconds>
// recv prints how long both lists of the sender took and exits with 0 once they are complete and right.
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/core/net/net.h"

static void quiet(const char *, ...) {}
static double now_s() { return GetTickCount64() / 1000.0; }
constexpr int COUNT = 128;
static void path(int kind, int i, char out[224]) {  // 222 long, so a packet holds 5
    int at = snprintf(out, 224, "/def/vehicle/truck/peterbilt.389/accessory/%d_%03d_", kind, i);
    memset(out + at, 'a' + i % 26, 156 - at);
    snprintf(out + 156, 68, ".sii;p=00ff00ffffff00ff00ffffff00ff00ffffff;o=%d;x=%015d", i % 60, i);
}

int main(int argc, char **argv) {
    if (argc < 5) return 2;
    bool send = !strcmp(argv[1], "send");
    net::set_log(quiet);
    if (!net::load_identity(argv[3])) return 2;
    static char texts[2][COUNT][224];
    for (int kind = 0; kind < 2; kind++) {
        const char *list[COUNT];
        for (int i = 0; i < COUNT; i++) path(kind, i, texts[kind][i]), list[i] = texts[kind][i];
        if (send) net::set_accessories(kind, list, COUNT);
    }
    double start = now_s();
    if (!net::connect("127.0.0.1", (uint16_t)atoi(argv[2]), send ? "sender" : "receiver", 0, start)) return 2;
    int good = 0;
    for (double end = start + atof(argv[4]); now_s() < end && good < 2; Sleep(5)) {
        net::poll(now_s());
        if (net::old_server() && net::trust_server()) net::join_again(now_s());
        uint16_t ids[8];
        if (send || net::remotes(ids, 8) < 1) continue;
        good = 0;
        for (int kind = 0; kind < 2; kind++) {
            uint32_t hash;
            const char *list;
            int count;
            if (!net::accessories(ids[0], kind, &hash, &list, &count) || count != COUNT) continue;
            bool same = true;
            for (int i = 0; i < COUNT; i++, list += strlen(list) + 1) same = same && !strcmp(list, texts[kind][i]);
            good += same;
        }
    }
    if (!send) printf("%d lists after %.1f s\n", good, now_s() - start);
    net::disconnect(true);
    return send || good == 2 ? 0 : 1;
}

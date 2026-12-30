// The recovery code from the menu to the server, for test/recovery_client_test.py: recovery_client <data dir\> <port> <seconds> [make | use <code>]
// Prints the code it made, what the server said, and with which key it ended up.
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/core/net/device_key.h"
#include "../src/core/net/identity.h"
#include "../src/core/net/net.h"
#include "../src/core/net/recovery_key.h"

static void log_line(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
}
static double now_s() { return GetTickCount64() / 1000.0; }

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    ot_host host = {sizeof host, OT_API_VERSION, log_line, argv[1]};
    net::set_log(log_line);
    identity::init(&host);
    device_key::init(&host);
    bool make = argc > 4 && !strcmp(argv[4], "make"), use = argc > 5 && !strcmp(argv[4], "use");
    if (!net::connect("127.0.0.1", (uint16_t)atoi(argv[2]), "olga", 0, now_s())) return 2;
    int joins = 0;
    uint16_t id = 0;
    uint8_t said = 0, device = 0;
    recovery_key::info info = {};
    for (double end = now_s() + atof(argv[3]); now_s() < end; Sleep(5)) {
        net::poll(now_s());
        if (net::my_id() && net::my_id() != id) joins++;
        id = net::my_id();
        if (net::recovery_state()) said = net::recovery_state();
        if (net::device_state()) device = net::device_state();
        if (id && make) {  // while playing, like in the game
            make = false;
            identity::command(" recovery make");
            recovery_key::status(&info);
            printf("CODE %s\n", info.code);
            identity::command(" recovery hide");
        }
        if (id && use) {
            use = false;
            recovery_key::type(argv[5]);
            identity::command(" recovery use");
        }
    }
    recovery_key::status(&info);
    char key[17] = "";
    net::my_key_id(key);
    printf("PING %d\nDEVICE %d\n", net::ping(id), device);
    printf("RESULT id=%u joins=%d said=%u key=%s have=%d failed=%d shown=%d\n", id, joins, said, key, info.have, info.failed, info.code[0] != 0);
    net::disconnect(true);
    return 0;
}

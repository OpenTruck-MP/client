// The core's network module joining one server, for test/secure_client_test.py:
//   secure_client <host> <port> <key file> <known servers file> <seconds> [trust | password <text>] (SERVER_PASSWORDS = where to keep it)
// Prints what came out of it. trust: when it stops because the server isn't the known one, say it's fine and join again.
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/core/net/net.h"
#include "../src/core/net/secure_session.h"
#include "../src/core/net/server_password.h"

static void log_line(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
}
static double now_s() { return GetTickCount64() / 1000.0; }

int main(int argc, char **argv) {
    if (argc < 6) return 2;
    bool trust = argc > 6 && !strcmp(argv[6], "trust"), stopped = false;
    net::set_log(log_line);
    if (!net::load_identity(argv[3])) return 2;
    secure_session::load_known(argv[4]);
    uint16_t port = (uint16_t)atoi(argv[2]);
    if (const char *path = getenv("SERVER_PASSWORDS")) server_password::load(path);
    if (argc > 7 && !strcmp(argv[6], "password")) server_password::set(server_password::address_of(argv[1], port), argv[7], true);
    net::password_question ask = {};
    if (!net::connect(argv[1], port, "secure", 0, now_s())) return 2;
    int joins = 0;
    uint16_t id = 0;
    char server[33] = "";
    bool encrypted = false;
    double next_state = 0;
    for (double end = now_s() + atof(argv[5]); now_s() < end; Sleep(5)) {
        net::poll(now_s());
        net::wants_password(&ask);
        if (net::my_id() && !id) joins++;
        id = net::my_id();
        if (id) net::secure_with(server), encrypted = secure_session::encrypted();
        if (now_s() >= next_state) {
            next_state = now_s() + 0.05;
            net::pose pose = {};
            pose.flags = otp::SF_VALID;
            pose.q[0] = 1;
            net::send_state(now_s(), pose);
        }
        if (net::untrusted()) {
            stopped = true;
            if (trust && net::trust_server()) net::connect(argv[1], port, "secure", 0, now_s());
        }
    }
    printf("RESULT id=%u joins=%d server=%s stopped=%d\n", id, joins, server[0] ? server : "-", stopped);
    printf("ENCRYPTED %d\n", encrypted);
    printf("PASSWORD %u %s\n", ask.seq, ask.text);
    net::disconnect(true);
    return 0;
}

// Test of the SRV lookup (src/core/net/srv.h). srv_selftest.exe [full record name] also asks DNS for that record.
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <string>

#include "../src/core/net/srv.h"

static int fails;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    fails += !ok;
}
static uint32_t next_random;
static uint32_t fixed() { return next_random; }
static srv::target make(int priority, int weight, int port) { return {(uint16_t)priority, (uint16_t)weight, (uint16_t)port, "x"}; }

int main(int argc, char **argv) {
    check(srv::wanted("example.com") && srv::wanted("play.example.com"), "domains are looked up");
    check(!srv::wanted("10.0.0.1") && !srv::wanted("localhost") && !srv::wanted("") && !srv::wanted(".com") && !srv::wanted("my-pc"), "IPs and LAN names aren't");
    check(!srv::wanted((std::string(200, 'a') + ".com").c_str()), "a name that's too long isn't");

    check(srv::address("Example.com", 0) == "Example.com" && srv::address("example.com", 42870) == "example.com:42870", "with and without a port isn't the same");
    check(srv::address("10.0.0.1", 0) == "10.0.0.1:42870" && srv::address("localhost", 0) == "localhost:42870", "except for an IP");

    char host[srv::MAX_HOST];
    check(srv::host_from_dns(L"play.example.com.", host) && !strcmp(host, "play.example.com"), "the dot at the end goes");
    check(!srv::host_from_dns(L".", host) && !srv::host_from_dns(L"", host) && !srv::host_from_dns(nullptr, host), "no server there");
    check(!srv::host_from_dns(L"a b.com", host) && !srv::host_from_dns(L"a\n.com", host) && !srv::host_from_dns(L"\x0441.com", host), "names that aren't host names");
    check(!srv::host_from_dns(std::wstring(srv::MAX_HOST, L'a').c_str(), host) && srv::host_from_dns(std::wstring(srv::MAX_HOST - 1, L'a').c_str(), host), "the longest name");

    srv::answer a = {4, {make(20, 0, 1), make(10, 0, 2), make(0, 5, 3), make(10, 0, 4)}};
    srv::sort(&a, fixed);
    check(a.targets[0].port == 3 && a.targets[1].port == 2 && a.targets[2].port == 4 && a.targets[3].port == 1, "lowest priority first");
    int first[2] = {};
    for (next_random = 0; next_random < 100; next_random++) {
        srv::answer b = {2, {make(0, 75, 1), make(0, 25, 2)}};
        srv::sort(&b, fixed);
        first[b.targets[0].port - 1]++;
        if (b.targets[0].port == b.targets[1].port) fails++;
    }
    check(first[0] == 75 && first[1] == 25, "weight picks between equal ones");
    srv::answer none = {};
    srv::sort(&none, fixed);
    check(none.count == 0, "nothing to sort");

    srv::lookup l;
    srv::answer found;
    check(!l.start("127.0.0.1") && !l.running() && !l.poll(&found), "no lookup for an IP");
    check(l.start("opentruck.invalid") && l.running(), "a lookup starts");
    l.cancel();
    check(!l.running() && !l.poll(&found), "and can be dropped");
    uint64_t before = GetTickCount64();
    check(l.start("opentruck.invalid"), "another one");
    check(GetTickCount64() - before < 50, "it doesn't wait");
    bool done = false;
    while (!(done = l.poll(&found)) && GetTickCount64() - before < 30000) Sleep(10);
    check(done && !found.count && !l.running(), "a domain that doesn't exist has no record");

    if (argc > 1) {
        bool ok = srv::find_record(argv[1], &found);
        for (int i = 0; i < found.count; i++) printf("%u %u %s:%u\n", found.targets[i].priority, found.targets[i].weight, found.targets[i].host, found.targets[i].port);
        check(ok, argv[1]);
    }
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}

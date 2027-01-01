// Offline test of what the server browser reads from INFO and of its text filter (src/core/ui/server_info.h).
#include <stdio.h>
#include <string>

#include "../src/core/ui/server_info.h"

static int fails;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    fails += !ok;
}
static servers::server_info read(const std::string &b) { return servers::read_info((const uint8_t *)b.data(), (int)b.size()); }
static std::string info(uint8_t game, uint8_t flags, uint8_t mode, const std::string &desc) {
    return std::string{(char)game, (char)flags, (char)mode, (char)desc.size()} + desc;
}

int main() {
    using namespace otp;
    auto old = read("");
    check(old.game == games::ATS && !old.flags && !old.mode && !old.desc[0], "a server that stops after its name");
    check(read(std::string(1, (char)games::ETS2)).game == games::ETS2, "one that only says its game");
    auto full = read(info(games::ETS2, IF_PASSWORD | IF_TRAFFIC, SM_CONVOY, "Convoys at 20:00, caf\xc3\xa9") + std::string(4, '\1'));
    check(full.game == games::ETS2 && full.flags == (IF_PASSWORD | IF_TRAFFIC) && full.mode == SM_CONVOY && !strcmp(full.desc, "Convoys at 20:00, caf\xc3\xa9"), "everything, and more after it");
    check(!strcmp(read(info(0, 0, 0, "a\n\x01\xff\xc3(b\xe2\x82")).desc, "a(b"), "control characters and broken letters are left out");
    check(!read(info(0, 0, 0, std::string(121, 'x'))).desc[0], "too long: none");
    check(strlen(read(info(0, 0, 0, std::string(120, 'x'))).desc) == 120, "the longest one fits");
    std::string secure(1, '\1');
    secure += std::string(3, '\0');
    check(read("").old && read(info(0, 0, 0, "hello")).old && read(info(0, 0, 0, "hello") + std::string(4, '\0')).old, "no secure login: an old server");
    check(!read(info(0, 0, 0, "hello") + secure).old && !read(info(0, 0, 0, "") + secure).old, "with it: not an old one");
    check(read(info(0, 0, 0, "hello") + secure.substr(0, 3)).old, "cut off: old");
    std::string cut = info(0, IF_PLUGINS, 9, "hello");
    for (size_t n = 0; n < cut.size(); n++) check(!read(cut.substr(0, n)).desc[0], "cut off: no description");
    check(read(cut).mode == SM_NONE && read(cut).flags == IF_PLUGINS, "a kind of server from the future is none");
    check(servers::filter::holds("OpenTruck Official", "truck off") && servers::filter::holds("x", "") && !servers::filter::holds("abc", "abcd") && !servers::filter::holds("", "a"), "searching");
    printf("%s\n", fails ? "failed" : "all passed");
    return fails;
}

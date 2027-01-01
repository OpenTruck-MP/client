// The client's side of plugins' F2 pages (net/server_menu.cpp, ui/menu_fields.h) against a real server behind the server repo's
// tools/netem.py, with the server repo's tools/plugin_tests/menu:
//   menu_client <ip> <port> <key file>
// test/menu_client_test.py starts all of it and looks at what the plugin got. Exit code = failures.
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <functional>

#include "../src/core/net/net.h"
#include "../src/core/net/server_menu.h"
#include "../src/core/ui/menu_fields.h"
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
static int g_failures;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    g_failures += !ok;
}
static std::vector<server_menu::shown> g_pages;
static unsigned g_seq;
static std::string g_say;
static uint32_t g_cid = 1;
static double g_next_say;
static float g_speed;
static bool until(const std::function<bool()> &done, double secs = 15) {
    for (double end = now_s() + secs; now_s() < end; Sleep(5)) {
        ot_state state = {};
        state.size = sizeof state, state.time_s = now_s(), state.speed = g_speed;
        net::poll(now_s());
        server_menu::frame(&state);
        server_menu::read(&g_pages, &g_seq);
        if (!g_say.empty() && now_s() >= g_next_say) {  // the same line until what it's for happened, the server takes it once
            uint8_t body[300];
            otp::chat_send_body head = {g_cid, (uint8_t)g_say.size()};
            memcpy(body, &head, sizeof head);
            memcpy(body + sizeof head, g_say.data(), g_say.size());
            net::send_chat(body, (int)(sizeof head + g_say.size()));
            g_next_say = now_s() + 0.3;
        }
        if (done()) return true;
    }
    return false;
}
static void say(const char *text) { g_say = text, g_cid++, g_next_say = 0; }
static bool shows(const char *title) { return g_pages.size() == 1 && g_pages[0].plugin == "menu" && g_pages[0].page->title == title; }

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    static ot_host host = {};
    host.size = sizeof host, host.log = log_line;
    net::set_log(log_line);
    server_menu::init(&host);
    if (!net::load_identity(argv[3]) || !net::connect(argv[1], (uint16_t)atoi(argv[2]), "menus", 0, now_s())) return 1;
    until([] { return net::my_id() != 0; });
    until([] { return false; }, 3);  // the key proof may need a few tries
    g_cid = (uint32_t)GetTickCount64();

    say("/page big");
    check(until([] { return shows("Big"); }) && g_pages[0].page->items[0].options.size() == 270, "270 cities arrive");
    say("/page form");
    check(until([] { return shows("Form \xc3\xa9"); }), "another page in its place");
    menu_fields::fields fields;
    fields.take(*g_pages[0].page, g_pages[0].version);
    menu_fields::fields::set_text(&fields.values["note"], "typed");
    fields.values["pay"].number = 250;
    fields.values["city"].choice = "la";
    for (int i = 0; i < 5; i++) {
        fields.values["pay"].number = 250 + i;
        server_menu::send("menu", fields.event(*g_pages[0].page, menu_page::CLICK, "send"));
    }
    server_menu::send("menu", fields.event(*g_pages[0].page, menu_page::CLICK, "drivers", "1"));
    server_menu::send("menu", fields.event(*g_pages[0].page, menu_page::CHANGE, "city"));
    std::string plugin;
    bool driving = true;
    say("/page open");
    check(until([&] { return server_menu::take_open(&plugin, &driving); }) && plugin == "menu" && !driving, "the plugin opens the menu");
    g_speed = 20;
    until([] { return false; }, 3.5);  // the chat drops the same line within 3 s
    say("/page open");
    check(until([&] { return server_menu::take_open(&plugin, &driving); }) && driving, "and only says so while driving");
    say("/page hide");
    check(until([] { return g_pages.empty(); }), "the page goes");
    say("/page big");
    until([] { return shows("Big"); });
    g_say.clear();
    net::disconnect(true);
    check(until([] { return g_pages.empty(); }, 3), "and when we leave the server");
    printf("%d failures\n", g_failures);
    return g_failures;
}

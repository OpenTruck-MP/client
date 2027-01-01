// The pages that server plugins put in the F2 menu (MENU_*, docs/18 "Menus"): gets them from the server, and sends back what the player
// does on them. Drawn by ui/menu_pages.cpp.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "../../common/ot_api.h"
#include "shared/menu_page.h"

namespace server_menu {
constexpr size_t MAX_MENUS = 8;  // plugins with a page, more are left out
struct shown {
    std::string plugin;
    uint32_t version;  // changes with every page, also from another server
    std::shared_ptr<const menu_page::page> page;
};
void init(const ot_host *host);
void frame(const ot_state *s);  // game thread
void shutdown();

// Any thread:
bool read(std::vector<shown> *pages, unsigned *seq);  // false = nothing new since *seq
void send(const std::string &plugin, menu_page::event &&event);
// A plugin would like the menu to open on its page. True once per wish. *driving: not now, only say that it's there.
bool take_open(std::string *plugin, bool *driving);
}  // namespace server_menu

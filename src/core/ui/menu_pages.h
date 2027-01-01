// Server plugins' pages in the F2 panel (docs/18 "Menus"). Render thread.
#pragma once
#include <string>
#include <vector>

#include "../net/server_menu.h"

const std::vector<server_menu::shown> &menu_pages();       // the pages there are, for the sidebar
bool menu_pages_draw(const std::string &plugin);           // false: that plugin has no page (any more)

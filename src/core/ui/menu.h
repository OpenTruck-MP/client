// The opentruck main panel (F2): server browser, players, settings (docs/14 "Main panel"). Threads: see ui.h.
#pragma once
#include "ui.h"

void menu_init(const ot_host *host); // from ui_init: registers the panel, starts the server browser
void menu_shutdown();                // from ui_shutdown: stops the server browser
void menu_frame(const ot_state *s);  // from ui_frame (game thread): publishes the panel's snapshot
// Render thread: the panel's screen rect this frame (false while it is closed). The panel draws before chat_ui, so chat can
// keep out of its way.
bool menu_panel_rect(float *x0, float *y0, float *x1, float *y1);
void menu_debug_page(int page);     // open on a page (0 servers, 1 players, 2 settings); for test/ui_preview.cpp

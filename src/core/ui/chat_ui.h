// Chat window in the overlay (docs/14 "Chat"). Draws on the render thread; data from net/chat.h.
#pragma once

void chat_ui_init();      // ot_core_init, after ui_init: registers the draw callback (config ui_chat = 0 hides it)
void chat_ui_shutdown();
void chat_ui_set_enabled(bool on);
bool chat_ui_enabled();

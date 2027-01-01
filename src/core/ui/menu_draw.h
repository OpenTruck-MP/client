// The F2 panel's own look, for the files that draw pages of it (menu.cpp has the code). Render thread, inside the panel. px are 1080p sizes.
#pragma once
#include "ui.h"
#include "imgui.h"

float scaled(float px);
ImVec2 scaled_vec(float x, float y);
ImU32 alpha(ImU32 color, float factor);  // color with its alpha multiplied by factor
ImVec2 text_size(ImFont *font, float px, const char *text, const char *end = nullptr);
void text_at(ImDrawList *draw, ImFont *font, float px, ImVec2 pos, ImU32 color, const char *text, const char *end = nullptr);
void text_fit(ImDrawList *draw, ImFont *font, float px, ImVec2 pos, ImU32 color, const char *text, float max_w);  // cut to max_w with "..."
enum button_style { BUTTON_ACCENT, BUTTON_GHOST, BUTTON_DANGER };
bool button(const char *text, ImVec2 size, button_style style = BUTTON_ACCENT, bool enabled = true);
void page_header(const char *title, const char *subtitle);

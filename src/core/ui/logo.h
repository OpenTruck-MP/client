#pragma once
struct ImDrawList;
struct ImVec2;

// Render thread. Draws the logo as a square of `size` pixels. False if it couldn't be loaded, nothing is drawn then.
bool logo_draw(ImDrawList *draw, ImVec2 pos, float size, float rounding);

// The host's zones on the game's world map and minimap (ui/mapzones.cpp). mapdots.cpp owns the maps and calls it for each one.
#pragma once
#include "imgui.h"
#include "../../common/ot_api.h"

struct map_view;
struct map_canvas {  // one map that is on the screen now
    ImDrawList *draw;
    const map_view *view;
    bool big;        // the world map, not the minimap
    float scale;     // ui_scale()
    float px_per_unit, screen_h;
    bool flip;       // y goes up in the game's UI
    ImVec2 clip_min, clip_max;
};
// mapdots.cpp, any thread: a world position to the map's clip space (x, y, w), and from there to the screen. w has another sign than
// at the middle of the map = behind the camera.
struct map_point {
    float x, y, w;
    static map_point lerp(const map_point &a, const map_point &b, float t) { return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.w + (b.w - a.w) * t}; }
};
map_point map_to_clip(const map_canvas &canvas, double world_x, double world_z);
map_point map_middle(const map_canvas &canvas);
ImVec2 map_to_screen(const map_canvas &canvas, const map_point &point);

void mapzones_init(const ot_host *host);
void mapzones_shutdown();
void mapzones_frame();                         // game thread: the list ends with the visit
void mapzones_draw(const map_canvas &canvas);  // render thread, inside the map's clip rect
int mapzones_limit(double x, double z);        // game thread: the lowest speed limit there in km/h, 0 = none
void mapzones_cmd(const char *args);           // `mapdots zones [on|off]`

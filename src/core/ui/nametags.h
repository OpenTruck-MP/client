// Name tags above remote players' trucks, and the game camera they are projected with (docs/15-camera-nametags.md).
#pragma once
#include "../../common/ot_api.h"

void nametags_init(const ot_host *host);  // registers the draw callback (ui.h)
void nametags_shutdown();
void nametags_frame(const ot_state *s); // game thread: publishes camera + roster for the render thread
void nametags_cmd(const char *args);    // "cam ..." command, args after "cam"
void nametags_tags_cmd(const char *args); // "nametags ..." command, args after "nametags"
bool nametags_enabled();                  // any thread (the settings page shows it)

// The active game camera (docs/15), game thread. Screen point (sx, sy in -1..1, +y up) -> ray direction:
// forward + right * sx * tan_h + up * sy * tan_v.
struct camera_view {
    double pos[3];  // world metres
    float forward[3], right[3], up[3];
    float tan_h, tan_v;  // tan(fov/2)
};
bool camera_get(camera_view *out);
// World -> screen pixels with a camera_get() view (any thread). False when behind the camera. *depth = along the view axis.
bool camera_project(const camera_view &camera, const double world[3], float screen_w, float screen_h, float out[2], float *depth);

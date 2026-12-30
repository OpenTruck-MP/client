// Runs the real plugin and core without the game (docs/16): loads <opentruck.dll>, feeds it empty telemetry frames like a
// loaded profile does, then shuts it down like quitting. Set LOCALAPPDATA to a scratch folder first: the data dir is there.
//   build\client\Release\plugin_run.exe <path\opentruck.dll> <seconds> [<second>:<command>]...
// Commands go to the core through cmd.txt. test/update_restart.py uses it to test updates across restarts.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "scssdk_telemetry.h"

// The core reads the game's globals at fixed offsets from the exe. Zeros there mean nothing is loaded.
static volatile char g_game_memory[96 << 20];

static scs_telemetry_event_callback_t g_frame_end;
static SCSAPI_VOID on_log(const scs_log_type_t, const scs_string_t) {}
static SCSAPI_RESULT add_event(const scs_event_t event, const scs_telemetry_event_callback_t callback, const scs_context_t) {
    if (event == SCS_TELEMETRY_EVENT_frame_end) g_frame_end = callback;
    return SCS_RESULT_ok;
}
static SCSAPI_RESULT remove_event(const scs_event_t) { return SCS_RESULT_ok; }
static SCSAPI_RESULT add_channel(const scs_string_t, const scs_u32_t, const scs_value_type_t, const scs_u32_t,
                                 const scs_telemetry_channel_callback_t, const scs_context_t) {
    return SCS_RESULT_ok;
}
static SCSAPI_RESULT remove_channel(const scs_string_t, const scs_u32_t, const scs_value_type_t) { return SCS_RESULT_ok; }

int main(int argc, char **argv) {
    if (argc < 3) {
        printf("usage: plugin_run <opentruck.dll> <seconds> [<second>:<command>]...\n");
        return 2;
    }
    g_game_memory[0] = 0;  // keeps the linker from dropping it
    HMODULE plugin = LoadLibraryA(argv[1]);
    if (!plugin) {
        printf("can't load %s (%lu)\n", argv[1], GetLastError());
        return 1;
    }
    auto init = (decltype(&scs_telemetry_init))GetProcAddress(plugin, "scs_telemetry_init");
    auto shutdown = (decltype(&scs_telemetry_shutdown))GetProcAddress(plugin, "scs_telemetry_shutdown");
    scs_telemetry_init_params_v101_t params = {};
    params.common.game_name = "plugin_run";
    params.common.game_id = "ats";
    params.common.log = on_log;
    params.register_for_event = add_event;
    params.unregister_from_event = remove_event;
    params.register_for_channel = add_channel;
    params.unregister_from_channel = remove_channel;
    if (init(SCS_TELEMETRY_VERSION_1_01, &params) != SCS_RESULT_ok || !g_frame_end) {
        printf("plugin init failed\n");
        return 1;
    }
    char command_path[MAX_PATH];
    snprintf(command_path, sizeof command_path, "%s\\opentruck\\cmd.txt", getenv("LOCALAPPDATA"));
    ULONGLONG start = GetTickCount64(), end = (ULONGLONG)(atof(argv[2]) * 1000);
    int next = 3;
    while (GetTickCount64() - start < end) {
        if (next < argc && GetTickCount64() - start >= (ULONGLONG)(atof(argv[next]) * 1000)) {
            const char *command = strchr(argv[next++], ':');
            FILE *file = command ? fopen(command_path, "wt") : nullptr;
            if (file) {
                fprintf(file, "%s\n", command + 1);
                fclose(file);
            }
        }
        g_frame_end(SCS_TELEMETRY_EVENT_frame_end, nullptr, nullptr);
        Sleep(16);
    }
    shutdown();
    return 0;
}

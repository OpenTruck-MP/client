// Test tooling in the plugin host (docs/21-test-tools.md). Lives in opentruck.dll, not the core, so it also works in the main
// menu and on the loading screens (no telemetry frames there, so the core does not run):
//   host_cmd.txt  one command per line, consumed by a worker thread every 100 ms (any game state):
//                   ping | shot [name] [scale] [png|jpg] [crop fx fy fw fh] | input <...> | quit | help
//                   a line "@<id> <command>" also writes replies\h<id>.json with the lines it logged
//   host.json     heartbeat, rewritten every 0.5 s: presents, telemetry frames, pause, core, UI mode, input device
//   shots\        screenshots (the game's own back buffer, overlay included, so they work over SSH and under Proton)
// Input: a semantical SCS input device ("opentruck") that drives game mixes by name with no binding (steering, aforward,
// abackward, activate, quickload, ...; list in semantical_inputs.h). Only with `test_input = 1` in config.ini, never for players.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <windows.h>

struct IDXGISwapChain;

struct dev_hooks {
    void (*log)(const char *fmt, ...);
    // Extra fields for host.json, written as `"key":value,` pairs (no braces), any thread.
    void (*status_json)(char *out, size_t size);
    // The game's main window (null until known): quit posts WM_CLOSE to it.
    HWND (*game_window)();
};

void dev_init(const char *data_dir, const dev_hooks *hooks);
void dev_shutdown();
// Render thread, once per presented frame, after our overlay was drawn (it is in the shot).
void dev_present(IDXGISwapChain *swap_chain);
// One host command line (same syntax as host_cmd.txt), any thread. Returns 1 if it was understood.
int dev_command(const char *line);
// SCS input API (exported by host.cpp as scs_input_init / scs_input_shutdown).
int dev_input_init(unsigned version, const void *params);
void dev_input_shutdown();

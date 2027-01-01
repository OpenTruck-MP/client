// opentruck.dll: SCS telemetry plugin for ATS and ETS2 (bin\win_x64\plugins\). Owns the telemetry feed and hot-reloads opentruck_core.dll.
//
// Data dir: %LOCALAPPDATA%\opentruck\
//   opentruck.log            log (host + core), flushed per line
//   core\opentruck_core.dll  staging copy; when its mtime changes the host unloads the old core and loads a fresh copy
//   imgui.ini                overlay window positions
//
// It also owns the in-game UI overlay (docs/14): Present/ResizeBuffers hooks, the Dear ImGui context and backends, the F2
// "UI mode" toggle and input blocking. All of that has to survive a core hot reload, so none of it lives in the core.
#include <windows.h>
#include <stdio.h>
#include <math.h>
#include <stdarg.h>
#include <string.h>
#include <share.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_4.h>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>

#include "imgui.h"
#include "imgui_internal.h"  // ErrorRecoveryStoreState / TryToRecoverState
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

#include "shared/games.h"
#include "scssdk_telemetry.h"
#include "amtrucks/scssdk_ats.h"
#include "amtrucks/scssdk_telemetry_ats.h"
#include "eurotrucks2/scssdk_eut2.h"
#include "eurotrucks2/scssdk_telemetry_eut2.h"
#include "common/scssdk_telemetry_common_channels.h"
#include "common/scssdk_telemetry_truck_common_channels.h"
#include "common/scssdk_telemetry_common_configs.h"
#include "common/scssdk_telemetry_common_gameplay_events.h"

#include "../common/ot_api.h"
#include "../common/ini.h"
#include "../common/otupd.h"
#include "devtools.h"
#include "scssdk_input.h"
#include "ot_rev.h"  // OT_GIT_REV (generated, cmake/git_rev.cmake)
#include "ot_core_sha.h"  // OT_CORE_SHA256 (generated, cmake/core_sha.cmake)

static FILE *g_log;
static char g_data_dir[MAX_PATH];
static scs_log_t g_game_log;
static ot_state g_state;
static LARGE_INTEGER g_perf_freq, g_start_count;

static void host_log(const char *fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME now;
    GetLocalTime(&now);
    fprintf(g_log, "%02d:%02d:%02d.%03d ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    va_list args;
    va_start(args, fmt);
    vfprintf(g_log, fmt, args);
    va_end(args);
    fputc('\n', g_log);
    fflush(g_log);
}

// ---- core hot reload ----
static HMODULE g_core;
static ot_core_init_fn g_core_init;
static ot_core_frame_fn g_core_frame;
static ot_core_shutdown_fn g_core_shutdown;
static ot_core_unhook_fn g_core_unhook;
static ot_core_ui_fn g_core_ui;     // read and written only under g_ui_lock (the render thread calls it)
static CRITICAL_SECTION g_ui_lock;    // guards the ImGui context, the RTV and g_core_ui (recursive)
static FILETIME g_core_mtime;
static unsigned g_core_gen;
static double g_next_check;
static ot_host g_host;

// SEH guards: a fault inside the core disables it instead of taking the game down (when the fault is catchable).
static int guarded_init() {
    __try {
        return g_core_init(&g_host);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        host_log("[host] core init faulted (0x%08lx)", GetExceptionCode());
        return 0;
    }
}
static int guarded_frame() {
    __try {
        g_core_frame(&g_state);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        host_log("[host] core frame faulted (0x%08lx); core disabled until next build", GetExceptionCode());
        return 0;
    }
}
static void guarded_shutdown() {
    __try {
        g_core_shutdown();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        host_log("[host] core shutdown faulted (0x%08lx)", GetExceptionCode());
    }
}

static void core_unload();

static int guarded_unhook() {
    __try {
        g_core_unhook();
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        host_log("[host] core unhook faulted (0x%08lx)", GetExceptionCode());
        return 0;
    }
}

static void clear_core_exports() {
    g_core_init = NULL;
    g_core_frame = NULL;
    g_core_shutdown = NULL;
    g_core_unhook = NULL;
}

// After a fault: shutdown isn't safe (it may touch game state), but the core's code hooks must go before the DLL is freed,
// else the game jumps into unloaded memory on its next render pass (crash 2026-10-11). If they can't be removed, the DLL
// stays loaded (leaked) so the hooks keep pointing at live code.
// Stop the render thread from calling into the core: once we hold the lock, no ot_core_ui call is in progress.
static void core_ui_set(ot_core_ui_fn fn) {
    EnterCriticalSection(&g_ui_lock);
    g_core_ui = fn;
    LeaveCriticalSection(&g_ui_lock);
}

static void core_unload_after_fault() {
    if (!g_core) return;
    core_ui_set(NULL);
    if (!g_core_unhook || !guarded_unhook()) {
        host_log("[host] core hooks may still be installed; keeping the faulted core loaded");
        g_core = NULL;
        clear_core_exports();
        return;
    }
    host_log("[host] core hooks removed after the fault");
    g_core_shutdown = NULL;
    core_unload();
}

static void core_unload() {
    if (!g_core) return;
    core_ui_set(NULL);  // before shutdown: the core's UI state is torn down there
    if (g_core_shutdown) guarded_shutdown();
    FreeLibrary(g_core);
    g_core = NULL;
    clear_core_exports();
}

static void core_check_reload() {
    char staged[MAX_PATH];
    snprintf(staged, sizeof staged, "%score\\opentruck_core.dll", g_data_dir);
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    if (!GetFileAttributesExA(staged, GetFileExInfoStandard, &attributes)) return;
    if (CompareFileTime(&attributes.ftLastWriteTime, &g_core_mtime) == 0) return;
    g_core_mtime = attributes.ftLastWriteTime;

    core_unload();
    // Load a uniquely named copy so the staging file stays writable for the next build.
    char loaded[MAX_PATH];
    snprintf(loaded, sizeof loaded, "%score\\loaded_%u.dll", g_data_dir, ++g_core_gen);
    if (!CopyFileA(staged, loaded, FALSE)) {
        host_log("[host] copy core failed (%lu)", GetLastError());
        return;
    }
    char previous[MAX_PATH];
    snprintf(previous, sizeof previous, "%score\\loaded_%u.dll", g_data_dir, g_core_gen - 1);
    DeleteFileA(previous);

    g_core = LoadLibraryA(loaded);
    if (!g_core) {
        host_log("[host] LoadLibrary core failed (%lu)", GetLastError());
        return;
    }
    g_core_init = (ot_core_init_fn)GetProcAddress(g_core, "ot_core_init");
    g_core_frame = (ot_core_frame_fn)GetProcAddress(g_core, "ot_core_frame");
    g_core_shutdown = (ot_core_shutdown_fn)GetProcAddress(g_core, "ot_core_shutdown");
    g_core_unhook = (ot_core_unhook_fn)GetProcAddress(g_core, "ot_core_unhook");  // optional (older cores lack it)
    if (!g_core_init || !g_core_frame || !g_core_shutdown) {
        host_log("[host] core is missing exports");
        core_unload();
        return;
    }
    if (!guarded_init()) {
        host_log("[host] core init failed");
        g_core_shutdown = NULL;
        core_unload();
        return;
    }
    ot_core_ui_fn ui = (ot_core_ui_fn)GetProcAddress(g_core, "ot_core_ui");  // optional (older cores lack it)
    core_ui_set(ui);
    host_log("[host] core generation %u loaded%s", g_core_gen, ui ? "" : " (no ot_core_ui: overlay draws nothing from the core)");
}

// =====================================================================================================================
// ---- UI overlay (docs/14-ui-overlay.md) ----
// Threads: Present (and so the whole ImGui frame + ot_core_ui) runs on the game's render thread. The WndProc runs on the
// window thread. DirectInput polling runs on the game's input thread. ResizeBuffers may come from either. g_ui_lock
// serialises everything that touches the ImGui context or the RTV; it is never held while calling into the game or DXGI.

static volatile LONG g_ui_open;     // UI mode (F2 or chat): ImGui gets input, the game gets none
static volatile LONG g_ui_mode;     // OT_UI_*: which UI; g_ui_open = mode != closed
static volatile LONG g_ui_mode_request = -1;  // from the core (ot_host.ui_request_mode), applied at the next frame start
static volatile LONG g_chat_vk;     // chat open key (ot_host.ui_set_chat_key), 0 = off
static bool g_eat_chat_char;        // window thread: the WM_CHAR of the key that opened chat must not reach the chat box
static volatile ULONGLONG g_last_frame_tick;  // last telemetry frame_end: none run in the main menu, where the chat key
                                              // must reach the game's text boxes (the core can't switch it off there)
static volatile LONG g_overlay_on;  // hooks installed and the overlay not disabled by a fault
static volatile LONG g_threads_in_detours;    // threads inside one of our detours (waited out on shutdown)
static volatile LONG g_present_seen;
static bool g_imgui_ready;
static HWND g_hwnd;
static WNDPROC g_game_wndproc;
static IDXGISwapChain *g_swap_chain;         // the game's swap chain (not referenced: only compared)
static ID3D11Device *g_device;
static ID3D11DeviceContext *g_context;
static ID3D11RenderTargetView *g_rtv;
static UINT g_backbuffer_w, g_backbuffer_h;
static char g_ini_path[MAX_PATH];
// Our draw runs in its own device-context state (ID3D11DeviceContext1::SwapDeviceContextState), so not one bit of the game's
// pipeline state changes across our Present. Without it, ImGui's DX11 backend nulls the CS/HS/DS shaders and our render-target
// restore drops OM UAVs; the game caches what it thinks is bound, and the route advisor's info line flickered to "0 min; 0 mi".
// config.ini `overlay_isolate = 0` falls back to the old save/restore path; `overlay = 0` installs no overlay hooks at all.
static ID3D11DeviceContext1 *g_context1;
static ID3DDeviceContextState *g_ui_context_state;
static bool g_isolate_state = true;
static double g_overlay_wait_start;

struct scoped_inflight {
    scoped_inflight() { InterlockedIncrement(&g_threads_in_detours); }
    ~scoped_inflight() { InterlockedDecrement(&g_threads_in_detours); }
};

// A vtable slot in a system dll's .rdata (shared by every object of that class). Composes with other hookers: we keep
// whatever was in the slot as "original" and only put it back if the slot still points at us.
struct vtable_hook {
    void **slot = nullptr;
    void *orig = nullptr;
    void *fn = nullptr;
    bool install(void **vtable, int index, void *detour) {
        void **target = vtable + index;
        if (*target == detour) return true;
        DWORD protect;
        if (!VirtualProtect(target, sizeof(void *), PAGE_READWRITE, &protect)) return false;
        orig = *target;  // set before the swap: a call that races the swap must find a valid original
        fn = detour;
        InterlockedExchangePointer(target, detour);
        VirtualProtect(target, sizeof(void *), protect, &protect);
        slot = target;
        return true;
    }
    void remove() {
        if (!slot) return;
        DWORD protect;
        if (*slot == fn && VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &protect)) {
            InterlockedExchangePointer(slot, orig);
            VirtualProtect(slot, sizeof(void *), protect, &protect);
        }
        slot = nullptr;  // orig stays valid for a thread that is still inside the detour
    }
};

static const char *module_of(const void *address) {
    static char name[MAX_PATH];
    HMODULE module = NULL;
    strcpy(name, "?");
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)address,
                           &module) &&
        module)
        GetModuleFileNameA(module, name, sizeof name);
    const char *base_name = strrchr(name, '\\');
    return base_name ? base_name + 1 : name;
}

// ---- IAT hooks on amtrucks.exe (cursor): while the UI is open the game must not re-clip, re-centre or hide the cursor ----
struct iat_hook {
    void **slot = nullptr;
    void *orig = nullptr;
    bool install(const char *dll, const char *fn, void *detour) {
        uint8_t *image = (uint8_t *)GetModuleHandleA(NULL);
        IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(image + ((IMAGE_DOS_HEADER *)image)->e_lfanew);
        IMAGE_DATA_DIRECTORY imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!imports.VirtualAddress) return false;
        for (IMAGE_IMPORT_DESCRIPTOR *desc = (IMAGE_IMPORT_DESCRIPTOR *)(image + imports.VirtualAddress); desc->Name; desc++) {
            if (_stricmp((const char *)(image + desc->Name), dll) || !desc->OriginalFirstThunk) continue;
            IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(image + desc->OriginalFirstThunk);
            IMAGE_THUNK_DATA *addrs = (IMAGE_THUNK_DATA *)(image + desc->FirstThunk);
            for (; names->u1.AddressOfData; names++, addrs++) {
                if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
                if (strcmp(((IMAGE_IMPORT_BY_NAME *)(image + names->u1.AddressOfData))->Name, fn)) continue;
                void **target = (void **)&addrs->u1.Function;
                DWORD protect;
                if (!VirtualProtect(target, sizeof(void *), PAGE_READWRITE, &protect)) return false;
                orig = *target;
                InterlockedExchangePointer(target, detour);
                VirtualProtect(target, sizeof(void *), protect, &protect);
                slot = target;
                return true;
            }
        }
        return false;
    }
    void remove() {
        if (!slot) return;
        DWORD protect;
        if (VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &protect)) {
            InterlockedExchangePointer(slot, orig);
            VirtualProtect(slot, sizeof(void *), protect, &protect);
        }
        slot = nullptr;
    }
};
static iat_hook g_iat_setcursorpos, g_iat_clipcursor, g_iat_setcursor;
static RECT g_game_clip;
static volatile LONG g_game_clip_on;  // the game's last ClipCursor wish (re-applied when the UI closes)

static BOOL WINAPI hook_SetCursorPos(int x, int y) {
    if (g_ui_open) return TRUE;
    return ((BOOL(WINAPI *)(int, int))g_iat_setcursorpos.orig)(x, y);
}
static BOOL WINAPI hook_ClipCursor(const RECT *rect) {
    if (rect) g_game_clip = *rect;
    InterlockedExchange(&g_game_clip_on, rect ? 1 : 0);
    if (g_ui_open) return TRUE;
    return ((BOOL(WINAPI *)(const RECT *))g_iat_clipcursor.orig)(rect);
}
static HCURSOR WINAPI hook_SetCursor(HCURSOR cursor) {
    if (g_ui_open) return GetCursor();  // ImGui owns the cursor while open (WM_SETCURSOR in our WndProc)
    return ((HCURSOR(WINAPI *)(HCURSOR))g_iat_setcursor.orig)(cursor);
}

// ---- DirectInput (ATS reads keyboard and mouse through dinput8, game.log "[di8]") ----
// While the UI is open the game's keyboard and mouse are unacquired (so Windows gets a normal cursor back) and every read
// returns "nothing pressed". Wheels and pads are left alone. F2 is hidden from the game at all times (ATS binds it to
// "show mirrors").
enum { DIK_KIND_OTHER = 0, DIK_KIND_KEYBOARD = 1, DIK_KIND_MOUSE = 2 };
struct di_device {
    void *dev;
    int kind;  // DIK_KIND_*
    bool unacquired;
    bool lost_pending;
};
static di_device g_di_devices[16];
static int g_di_count;
static SRWLOCK g_di_lock = SRWLOCK_INIT;
enum { DI_VT_MAX = 4 };
static vtable_hook g_di_acquire[DI_VT_MAX], g_di_state[DI_VT_MAX], g_di_data[DI_VT_MAX];  // one per distinct device vtable
static volatile LONG g_di_logged[3][2];  // first GetDeviceState/GetDeviceData per kind, for the docs

typedef HRESULT(STDMETHODCALLTYPE *di_acquire_fn)(void *);
typedef HRESULT(STDMETHODCALLTYPE *di_state_fn)(void *, DWORD, void *);
typedef HRESULT(STDMETHODCALLTYPE *di_data_fn)(void *, DWORD, DIDEVICEOBJECTDATA *, DWORD *, DWORD);

static const char *di_kind_name(int kind) { return kind == DIK_KIND_KEYBOARD ? "keyboard" : kind == DIK_KIND_MOUSE ? "mouse" : "other"; }

static di_device *di_find(void *dev) {
    AcquireSRWLockShared(&g_di_lock);
    di_device *found = nullptr;
    for (int i = 0; i < g_di_count; i++) {
        if (g_di_devices[i].dev == dev) {
            found = &g_di_devices[i];
            break;
        }
    }
    ReleaseSRWLockShared(&g_di_lock);
    if (found) return found;
    // GetCapabilities (slot 3, not hooked) is the same for the A and W interfaces.
    DIDEVCAPS caps = {sizeof caps};
    int kind = DIK_KIND_OTHER;
    if (SUCCEEDED(((IDirectInputDevice8W *)dev)->GetCapabilities(&caps))) {
        BYTE type = GET_DIDEVICE_TYPE(caps.dwDevType);
        kind = type == DI8DEVTYPE_KEYBOARD ? DIK_KIND_KEYBOARD : type == DI8DEVTYPE_MOUSE ? DIK_KIND_MOUSE : DIK_KIND_OTHER;
    }
    AcquireSRWLockExclusive(&g_di_lock);
    if (g_di_count < (int)(sizeof g_di_devices / sizeof g_di_devices[0])) {
        found = &g_di_devices[g_di_count++];
        found->dev = dev;
        found->kind = kind;
        found->unacquired = false;
        found->lost_pending = false;
    }
    ReleaseSRWLockExclusive(&g_di_lock);
    if (found)
        host_log("[host] ui: dinput device %p is %s", dev,
                 kind == DIK_KIND_KEYBOARD ? "keyboard" : kind == DIK_KIND_MOUSE ? "mouse" : "other (left alone)");
    return found;
}

// UI open: release the device (once) so Windows owns the mouse again.
static void di_block(di_device *device) {
    if (device->unacquired) return;
    ((IDirectInputDevice8W *)device->dev)->Unacquire();
    device->unacquired = true;
    device->lost_pending = true;
}
// UI closed: take the device back. Returns true once after a block, so buffered readers can be told their input was lost
// (keys held when the UI opened would otherwise never see their key-up).
static bool di_unblock(di_device *device, int vtable_index) {
    if (!device->unacquired) return false;
    if (FAILED(((di_acquire_fn)g_di_acquire[vtable_index].orig)(device->dev))) return false;  // not foreground yet: the game retries
    device->unacquired = false;
    bool lost = device->lost_pending;
    device->lost_pending = false;
    return lost;
}

// V: which of the hooked device vtables this detour belongs to (g_di_acquire[V] etc. hold its originals).
template <int V> static HRESULT STDMETHODCALLTYPE hook_di_acquire(void *dev) {
    scoped_inflight in;
    di_device *device = di_find(dev);
    if (device && device->kind && g_ui_open) {  // pretend; di_unblock acquires for real later
        device->unacquired = true;
        return DI_OK;
    }
    HRESULT result = ((di_acquire_fn)g_di_acquire[V].orig)(dev);
    if (device && SUCCEEDED(result)) device->unacquired = false;
    return result;
}

template <int V> static HRESULT STDMETHODCALLTYPE hook_di_state(void *dev, DWORD size, void *data) {
    scoped_inflight in;
    di_device *device = di_find(dev);
    int kind = device ? device->kind : 0;
    if (!InterlockedExchange(&g_di_logged[kind][0], 1))
        host_log("[host] ui: game reads %s with GetDeviceState(%lu bytes)", di_kind_name(kind), size);
    if (kind && g_ui_open) {
        di_block(device);
        if (data) memset(data, 0, size);
        return DI_OK;
    }
    if (kind) di_unblock(device, V);
    HRESULT result = ((di_state_fn)g_di_state[V].orig)(dev, size, data);
    if (SUCCEEDED(result) && kind == DIK_KIND_KEYBOARD && data && size > DIK_F2) ((BYTE *)data)[DIK_F2] = 0;
    return result;
}

template <int V>
static HRESULT STDMETHODCALLTYPE hook_di_data(void *dev, DWORD record_size, DIDEVICEOBJECTDATA *records, DWORD *count, DWORD flags) {
    scoped_inflight in;
    di_device *device = di_find(dev);
    int kind = device ? device->kind : 0;
    if (!InterlockedExchange(&g_di_logged[kind][1], 1))
        host_log("[host] ui: game reads %s with GetDeviceData(%lu-byte records)", di_kind_name(kind), record_size);
    if (kind && g_ui_open) {
        di_block(device);
        if (count) *count = 0;
        return DI_OK;
    }
    if (kind && di_unblock(device, V)) {
        if (count) *count = 0;
        host_log("[host] ui: %s back to the game (DIERR_INPUTLOST once so held keys reset)", kind == DIK_KIND_KEYBOARD ? "keyboard" : "mouse");
        return DIERR_INPUTLOST;
    }
    HRESULT result = ((di_data_fn)g_di_data[V].orig)(dev, record_size, records, count, flags);
    if (SUCCEEDED(result) && kind == DIK_KIND_KEYBOARD && records && count && record_size >= sizeof(DWORD)) {  // drop F2 records
        DWORD kept = 0;
        for (DWORD i = 0; i < *count; i++) {
            uint8_t *record = (uint8_t *)records + (size_t)i * record_size;
            if (*(DWORD *)record == DIK_F2) continue;
            if (kept != i) memmove((uint8_t *)records + (size_t)kept * record_size, record, record_size);
            kept++;
        }
        *count = kept;
    }
    return result;
}

// ---- DXGI ----
typedef HRESULT(STDMETHODCALLTYPE *present_fn)(IDXGISwapChain *, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE *present1_fn)(IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);
typedef HRESULT(STDMETHODCALLTYPE *resize_fn)(IDXGISwapChain *, UINT, UINT, UINT, DXGI_FORMAT, UINT);
typedef HRESULT(STDMETHODCALLTYPE *resize1_fn)(IDXGISwapChain3 *, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT *, IUnknown *const *);
static vtable_hook g_vt_present, g_vt_present1, g_vt_resize, g_vt_resize1;
static thread_local int t_in_present;  // Present1 may be implemented on top of Present (or the reverse): draw once

// Swap chain vtable slots (IDXGISwapChain / IDXGISwapChain1 / IDXGISwapChain3).
enum { VT_PRESENT = 8, VT_RESIZE_BUFFERS = 13, VT_PRESENT1 = 22, VT_RESIZE_BUFFERS1 = 39 };
// IDirectInputDevice8 vtable slots.
enum { VT_DI_ACQUIRE = 7, VT_DI_GET_DEVICE_STATE = 9, VT_DI_GET_DEVICE_DATA = 10 };

static void rtv_release() {
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = NULL;
    }
}

static bool rtv_create(IDXGISwapChain *swap_chain) {
    ID3D11Texture2D *back_buffer = NULL;
    if (FAILED(swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back_buffer)) || !back_buffer) return false;
    D3D11_TEXTURE2D_DESC desc;
    back_buffer->GetDesc(&desc);
    HRESULT result = g_device->CreateRenderTargetView(back_buffer, NULL, &g_rtv);
    back_buffer->Release();
    if (FAILED(result)) {
        g_rtv = NULL;
        return false;
    }
    if (desc.Width != g_backbuffer_w || desc.Height != g_backbuffer_h)
        host_log("[host] ui: back buffer %ux%u format %d", desc.Width, desc.Height, (int)desc.Format);
    g_backbuffer_w = desc.Width;
    g_backbuffer_h = desc.Height;
    return true;
}

static LRESULT CALLBACK hook_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

static void ui_backends_down() {
    ImGui_ImplDX11_Shutdown();
    if (g_ui_context_state) {
        g_ui_context_state->Release();
        g_ui_context_state = NULL;
    }
    if (g_context1) {
        g_context1->Release();
        g_context1 = NULL;
    }
    ImGui_ImplWin32_Shutdown();
    rtv_release();
    if (g_context) {
        g_context->Release();
        g_context = NULL;
    }
    if (g_device) {
        g_device->Release();
        g_device = NULL;
    }
}

static bool ui_backends_up(IDXGISwapChain *swap_chain) {
    if (FAILED(swap_chain->GetDevice(__uuidof(ID3D11Device), (void **)&g_device)) || !g_device) {
        host_log("[host] ui: the swap chain has no D3D11 device (dx12?); overlay off");
        g_device = NULL;
        return false;
    }
    g_device->GetImmediateContext(&g_context);
    if (g_isolate_state) {
        ID3D11Device1 *device1 = NULL;
        HRESULT hr = g_device->QueryInterface(__uuidof(ID3D11Device1), (void **)&device1);
        if (SUCCEEDED(hr)) hr = g_context->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)&g_context1);
        if (SUCCEEDED(hr)) {
            D3D_FEATURE_LEVEL feature_level = g_device->GetFeatureLevel();
            UINT state_flags = (g_device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
                                   ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED
                                   : 0;
            hr = device1->CreateDeviceContextState(state_flags, &feature_level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), NULL,
                                                   &g_ui_context_state);
        }
        if (device1) device1->Release();
        if (FAILED(hr)) {
            if (g_context1) {
                g_context1->Release();
                g_context1 = NULL;
            }
            g_ui_context_state = NULL;
        }
        host_log("[host] ui: own device-context state %s (0x%08lx)", g_ui_context_state ? "ready" : "FAILED, using save/restore", hr);
    }
    DXGI_SWAP_CHAIN_DESC desc;
    swap_chain->GetDesc(&desc);
    if (desc.OutputWindow != g_hwnd) {
        if (g_hwnd && g_game_wndproc && (WNDPROC)GetWindowLongPtrW(g_hwnd, GWLP_WNDPROC) == hook_wndproc)
            SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, (LONG_PTR)g_game_wndproc);
        g_hwnd = desc.OutputWindow;
        // Store the original first: the window thread may dispatch a message the instant the new proc is in.
        g_game_wndproc = (WNDPROC)GetWindowLongPtrW(g_hwnd, GWLP_WNDPROC);
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, (LONG_PTR)hook_wndproc);
        host_log("[host] ui: game window %p subclassed (orig wndproc %p in %s)", g_hwnd, g_game_wndproc, module_of((void *)g_game_wndproc));
    }
    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);
    ImGui::GetPlatformIO().Platform_SetImeDataFn = NULL;  // the Win32 IME calls could block on the window thread
    g_swap_chain = swap_chain;
    return true;
}

static bool ui_setup(IDXGISwapChain *swap_chain) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = g_ini_path;
    io.LogFilename = NULL;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange;  // UI closed
    char font[MAX_PATH];
    GetWindowsDirectoryA(font, MAX_PATH);
    strcat_s(font, "\\Fonts\\segoeui.ttf");
    if (GetFileAttributesA(font) == INVALID_FILE_ATTRIBUTES || !io.Fonts->AddFontFromFileTTF(font, 18.0f)) io.Fonts->AddFontDefault();
    ImGui::StyleColorsDark();
    ImGui::GetStyle().WindowRounding = 4.0f;
    if (!ui_backends_up(swap_chain)) {
        ImGui::DestroyContext();
        return false;
    }
    g_imgui_ready = true;
    host_log("[host] ui: ImGui %s ready on render thread %lu (F2 toggles UI mode)", IMGUI_VERSION, GetCurrentThreadId());
    return true;
}

typedef BOOL(WINAPI *clip_cursor_fn)(const RECT *);

// Under g_ui_lock (render or window thread). Panel <-> chat keeps the input blocking as it is.
static void ui_set_mode(int mode) {
    bool open = mode != OT_UI_CLOSED, was_open = g_ui_open != 0;
    InterlockedExchange(&g_ui_mode, mode);
    if (open == was_open) {
        if (open) host_log("[host] ui: UI mode -> %s", mode == OT_UI_CHAT ? "chat" : "panel");
        return;
    }
    ImGuiIO &io = ImGui::GetIO();
    InterlockedExchange(&g_ui_open, open ? 1 : 0);
    if (open) {
        io.ConfigFlags &= ~(ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange);
        io.MouseDrawCursor = true;  // the game hides the OS cursor; ImGui draws its own (WM_SETCURSOR hides the OS one)
        ((clip_cursor_fn)(g_iat_clipcursor.orig ? g_iat_clipcursor.orig : (void *)ClipCursor))(NULL);
    } else {
        io.ClearInputKeys();
        io.ClearInputMouse();
        io.ConfigFlags |= ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange;
        io.MouseDrawCursor = false;
        if (g_game_clip_on && g_iat_clipcursor.orig) ((clip_cursor_fn)g_iat_clipcursor.orig)(&g_game_clip);
    }
    host_log("[host] ui: UI mode %s", open ? (mode == OT_UI_CHAT ? "CHAT (game input blocked)" : "ON (game input blocked)") : "off");
}

static void host_ui_request_mode(int mode) {
    if (mode >= OT_UI_CLOSED && mode <= OT_UI_CHAT) InterlockedExchange(&g_ui_mode_request, mode);
}
static void host_ui_set_chat_key(int vk) { InterlockedExchange(&g_chat_vk, vk > 0 && vk < 256 ? vk : 0); }

static int guarded_core_ui(const ot_ui_ctx *ctx) {
    __try {
        g_core_ui(ctx);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        host_log("[host] core ui faulted (0x%08lx); core UI disabled until next build", GetExceptionCode());
        return 0;
    }
}

static void ui_frame_body(IDXGISwapChain *swap_chain) {
    if (!g_imgui_ready) {
        if (!ui_setup(swap_chain)) {
            InterlockedExchange(&g_overlay_on, 0);
            return;
        }
    } else if (swap_chain != g_swap_chain) {
        DXGI_SWAP_CHAIN_DESC desc;
        if (FAILED(swap_chain->GetDesc(&desc)) || desc.OutputWindow != g_hwnd) return;  // some other swap chain: not ours to draw on
        ID3D11Device *device = NULL;
        swap_chain->GetDevice(__uuidof(ID3D11Device), (void **)&device);
        host_log("[host] ui: the game made a new swap chain %p (device %s)", swap_chain, device == g_device ? "same" : "new");
        if (device != g_device) {
            ui_backends_down();
            if (!ui_backends_up(swap_chain)) {
                if (device) device->Release();
                InterlockedExchange(&g_overlay_on, 0);
                return;
            }
        } else {
            rtv_release();
            g_swap_chain = swap_chain;
        }
        if (device) device->Release();
    }
    if (!g_rtv && !rtv_create(swap_chain)) return;

    // F2, polled so it works whether or not the key reaches the WndProc (DirectInput may own the keyboard).
    static bool f2_was_down;
    bool f2_down = (GetAsyncKeyState(VK_F2) & 0x8000) != 0 && GetForegroundWindow() == g_hwnd;
    LONG request = InterlockedExchange(&g_ui_mode_request, -1);
    if (request >= OT_UI_CLOSED && request <= OT_UI_CHAT && request != g_ui_mode) ui_set_mode(request);
    if (f2_down && !f2_was_down) ui_set_mode(g_ui_mode == OT_UI_PANEL ? OT_UI_CLOSED : OT_UI_PANEL);  // chat -> panel
    f2_was_down = f2_down;

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)g_backbuffer_w, (float)g_backbuffer_h);
    ImGui::NewFrame();

    ot_ui_ctx ctx;
    ctx.imgui_ctx = ImGui::GetCurrentContext();
    ImGui::GetAllocatorFunctions((ImGuiMemAllocFunc *)&ctx.alloc_fn, (ImGuiMemFreeFunc *)&ctx.free_fn, &ctx.alloc_user);
    ctx.screen_w = (float)g_backbuffer_w;
    ctx.screen_h = (float)g_backbuffer_h;
    ctx.ui_open = g_ui_open ? 1 : 0;
    ctx.ui_mode = g_ui_mode;
    if (g_core_ui) {
        ImGuiErrorRecoveryState recovery;
        ImGui::ErrorRecoveryStoreState(&recovery);
        if (!guarded_core_ui(&ctx)) {
            g_core_ui = NULL;
            ImGui::ErrorRecoveryTryToRecoverState(&recovery);  // close whatever Begin/Push the core left open
        }
    } else if (g_ui_open) {
        ImGui::SetNextWindowPos(ImVec2(20, 20), ImGuiCond_FirstUseEver);
        ImGui::Begin("opentruck");
        ImGui::TextUnformatted(g_core ? "This core has no UI (ot_core_ui)." : "No core loaded.");
        ImGui::TextUnformatted("F2 closes UI mode.");
        ImGui::End();
    }
    ImGui::Render();

    if (g_ui_context_state && g_context1) {  // isolated: the game's whole pipeline state is parked and comes back untouched
        ID3DDeviceContextState *game_state = NULL;
        g_context1->SwapDeviceContextState(g_ui_context_state, &game_state);
        g_context->OMSetRenderTargets(1, &g_rtv, NULL);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_context1->SwapDeviceContextState(game_state, NULL);
        if (game_state) game_state->Release();
        return;
    }
    ID3D11RenderTargetView *old_rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView *old_dsv = NULL;
    g_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, old_rtv, &old_dsv);
    g_context->OMSetRenderTargets(1, &g_rtv, NULL);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    g_context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, old_rtv, old_dsv);
    for (ID3D11RenderTargetView *view : old_rtv)
        if (view) view->Release();
    if (old_dsv) old_dsv->Release();
}

static int guarded_ui_frame(IDXGISwapChain *swap_chain) {
    __try {
        ui_frame_body(swap_chain);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        host_log("[host] ui: overlay faulted (0x%08lx); overlay off until restart", GetExceptionCode());
        return 0;
    }
}

static void ui_frame(IDXGISwapChain *swap_chain) {
    if (!g_overlay_on || t_in_present) return;
    if (!InterlockedExchange(&g_present_seen, 1))
        host_log("[host] ui: first Present on thread %lu (swap chain %p)", GetCurrentThreadId(), swap_chain);
    t_in_present = 1;
    EnterCriticalSection(&g_ui_lock);
    if (!guarded_ui_frame(swap_chain)) InterlockedExchange(&g_overlay_on, 0);
    LeaveCriticalSection(&g_ui_lock);
    t_in_present = 0;
}

static HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain *swap_chain, UINT sync_interval, UINT flags) {
    scoped_inflight in;
    if (!(flags & DXGI_PRESENT_TEST)) ui_frame(swap_chain);
    if (!(flags & DXGI_PRESENT_TEST) && !t_in_present) dev_present(swap_chain);  // screenshots (docs/21), overlay included
    int was_in_present = t_in_present;
    t_in_present = 1;
    HRESULT result = ((present_fn)g_vt_present.orig)(swap_chain, sync_interval, flags);
    t_in_present = was_in_present;
    return result;
}

static HRESULT STDMETHODCALLTYPE hook_present1(IDXGISwapChain1 *swap_chain, UINT sync_interval, UINT flags,
                                               const DXGI_PRESENT_PARAMETERS *params) {
    scoped_inflight in;
    if (!(flags & DXGI_PRESENT_TEST)) ui_frame(swap_chain);
    if (!(flags & DXGI_PRESENT_TEST) && !t_in_present) dev_present(swap_chain);
    int was_in_present = t_in_present;
    t_in_present = 1;
    HRESULT result = ((present1_fn)g_vt_present1.orig)(swap_chain, sync_interval, flags, params);
    t_in_present = was_in_present;
    return result;
}

// Resolution / fullscreen changes: the back buffers can only be resized once nobody holds a view of them.
static void ui_before_resize(IDXGISwapChain *swap_chain) {
    EnterCriticalSection(&g_ui_lock);
    if (swap_chain == g_swap_chain) rtv_release();
    LeaveCriticalSection(&g_ui_lock);
}

static HRESULT STDMETHODCALLTYPE hook_resize(IDXGISwapChain *swap_chain, UINT buffer_count, UINT width, UINT height, DXGI_FORMAT format,
                                             UINT flags) {
    scoped_inflight in;
    ui_before_resize(swap_chain);
    HRESULT result = ((resize_fn)g_vt_resize.orig)(swap_chain, buffer_count, width, height, format, flags);
    host_log("[host] ui: ResizeBuffers %ux%u (flags %x) -> 0x%08lx", width, height, flags, result);
    return result;
}

static HRESULT STDMETHODCALLTYPE hook_resize1(IDXGISwapChain3 *swap_chain, UINT buffer_count, UINT width, UINT height, DXGI_FORMAT format,
                                              UINT flags, const UINT *node_mask, IUnknown *const *present_queues) {
    scoped_inflight in;
    ui_before_resize(swap_chain);
    HRESULT result =
        ((resize1_fn)g_vt_resize1.orig)(swap_chain, buffer_count, width, height, format, flags, node_mask, present_queues);
    host_log("[host] ui: ResizeBuffers1 %ux%u (flags %x) -> 0x%08lx", width, height, flags, result);
    return result;
}

// ---- window messages (window thread) ----
static bool is_input_msg(UINT msg) {
    return (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) || (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) || msg == WM_INPUT;
}

static LRESULT CALLBACK hook_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    scoped_inflight in;
    static volatile LONG logged;
    if (!InterlockedExchange(&logged, 1)) host_log("[host] ui: window messages on thread %lu", GetCurrentThreadId());
    if ((msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) && wparam == VK_F2) return 0;  // our toggle
    // Chat key (ot_host.ui_set_chat_key): a fresh press, no modifiers, UI closed -> chat mode. Its WM_KEYDOWN never reaches
    // the game (ATS binds Y to its own convoy chat), and the WM_CHAR TranslateMessage makes from it is dropped too.
    if (msg == WM_KEYDOWN && g_chat_vk && (int)wparam == g_chat_vk && !g_ui_open && g_imgui_ready && g_overlay_on &&
        !g_state.paused && GetTickCount64() - g_last_frame_tick < 500 &&
        !(lparam & (1 << 30)) && !(GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000)) {
        EnterCriticalSection(&g_ui_lock);
        if (ImGui::GetCurrentContext()) ui_set_mode(OT_UI_CHAT);
        LeaveCriticalSection(&g_ui_lock);
        g_eat_chat_char = true;
        return 0;
    }
    if (g_eat_chat_char && (msg == WM_CHAR || msg == WM_KEYDOWN)) {
        g_eat_chat_char = false;
        if (msg == WM_CHAR) return 0;
    }
    bool open = g_ui_open != 0;
    bool input = is_input_msg(msg);
    if (g_imgui_ready && g_overlay_on && (open || !input)) {
        EnterCriticalSection(&g_ui_lock);
        LRESULT result = ImGui::GetCurrentContext() ? ImGui_ImplWin32_WndProcHandler(hwnd, msg, wparam, lparam) : 0;
        LeaveCriticalSection(&g_ui_lock);
        if (open && msg == WM_SETCURSOR && result) return result;
    }
    if (open && input && !(msg == WM_SYSKEYDOWN && wparam == VK_F4)) {  // Alt+F4 still reaches the game
        if (msg == WM_INPUT) return DefWindowProcW(hwnd, msg, wparam, lparam);
        return 0;
    }
    return CallWindowProcW(g_game_wndproc, hwnd, msg, wparam, lparam);
}

// ---- install / remove ----
static LRESULT CALLBACK dummy_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

// The swap chain vtable lives in dxgi.dll and is shared by every swap chain, so a throwaway one on a hidden window finds
// the slots the game's swap chain uses too (created long before the plugin loads).
static bool hook_dxgi() {
    HINSTANCE instance = GetModuleHandleW(NULL);
    WNDCLASSEXW window_class = {sizeof window_class};
    window_class.lpfnWndProc = dummy_wndproc;
    window_class.hInstance = instance;
    window_class.lpszClassName = L"opentruck_dxgi_probe";
    RegisterClassExW(&window_class);
    HWND window = CreateWindowExW(0, window_class.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, NULL, NULL, instance, NULL);
    bool ok = false;
    ID3D11Device *device = NULL;
    IDXGIDevice *dxgi_device = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIFactory2 *factory = NULL;
    IDXGISwapChain1 *swap_chain = NULL;
    IDXGISwapChain3 *swap_chain3 = NULL;
    D3D_FEATURE_LEVEL feature_level;
    HRESULT result = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &device, &feature_level, NULL);
    if (FAILED(result))
        result = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &device, &feature_level, NULL);
    if (window && SUCCEEDED(result) && SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_device)) &&
        SUCCEEDED(dxgi_device->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory2), (void **)&factory))) {
        DXGI_SWAP_CHAIN_DESC1 desc = {};
        desc.Width = 64;
        desc.Height = 64;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;  // what ATS uses (it resizes with ALLOW_TEARING, flip model only)
        result = factory->CreateSwapChainForHwnd(device, window, &desc, NULL, NULL, &swap_chain);
        if (SUCCEEDED(result)) {
            void **vtable = *(void ***)swap_chain;
            ok = g_vt_present.install(vtable, VT_PRESENT, (void *)hook_present) &&
                 g_vt_resize.install(vtable, VT_RESIZE_BUFFERS, (void *)hook_resize) &&
                 g_vt_present1.install(vtable, VT_PRESENT1, (void *)hook_present1);
            if (SUCCEEDED(swap_chain->QueryInterface(__uuidof(IDXGISwapChain3), (void **)&swap_chain3)) && *(void ***)swap_chain3 == vtable)
                g_vt_resize1.install(vtable, VT_RESIZE_BUFFERS1, (void *)hook_resize1);
            host_log("[host] ui: swap chain vtable %p (%s): Present %p ResizeBuffers %p Present1 %p ResizeBuffers1 %s", vtable,
                     module_of(vtable), g_vt_present.orig, g_vt_resize.orig, g_vt_present1.orig, g_vt_resize1.slot ? "hooked" : "-");
        } else {
            host_log("[host] ui: probe swap chain failed (0x%08lx)", result);
        }
    } else {
        host_log("[host] ui: probe device failed (0x%08lx)", result);
    }
    if (swap_chain3) swap_chain3->Release();
    if (swap_chain) swap_chain->Release();
    if (factory) factory->Release();
    if (adapter) adapter->Release();
    if (dxgi_device) dxgi_device->Release();
    if (device) device->Release();
    if (window) DestroyWindow(window);
    UnregisterClassW(window_class.lpszClassName, instance);
    return ok;
}

typedef HRESULT(WINAPI *dinput8_create_fn)(HINSTANCE, DWORD, REFIID, LPVOID *, LPUNKNOWN);

static bool hook_dinput() {
    HMODULE dinput8 = GetModuleHandleW(L"dinput8.dll");
    if (!dinput8) dinput8 = LoadLibraryW(L"dinput8.dll");
    auto create = dinput8 ? (dinput8_create_fn)GetProcAddress(dinput8, "DirectInput8Create") : nullptr;
    if (!create) {
        host_log("[host] ui: no DirectInput8Create");
        return false;
    }
    HINSTANCE self = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&hook_dinput, &self);
    // With the Steam overlay loaded, DirectInput8Create hands out Steam's wrapper devices (vtable in
    // gameoverlayrenderer64.dll), but the game's devices can be plain dinput8 ones (created before Steam wrapped it, first
    // run 2026-10-13: our wrapper hooks never fired). So hook every distinct vtable we can reach: the probe device's own and
    // that of any dinput8 object the wrapper points at (its inner device).
    void *dinput8_start = dinput8, *dinput8_end = NULL;
    {
        IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((uint8_t *)dinput8 + ((IMAGE_DOS_HEADER *)dinput8)->e_lfanew);
        dinput8_end = (uint8_t *)dinput8 + nt->OptionalHeader.SizeOfImage;
    }
    void **vtables[DI_VT_MAX] = {};
    int vtable_count = 0;
    auto add_vtable = [&](void **vtable) {
        for (int i = 0; i < vtable_count; i++)
            if (vtables[i] == vtable) return;
        if (vtable_count < DI_VT_MAX) vtables[vtable_count++] = vtable;
    };
    for (int ansi = 0; ansi < 2; ansi++) {
        IUnknown *dinput = NULL, *dev = NULL;
        HRESULT result = create(self, DIRECTINPUT_VERSION, ansi ? IID_IDirectInput8A : IID_IDirectInput8W, (void **)&dinput, NULL);
        if (SUCCEEDED(result))
            result = ansi ? ((IDirectInput8A *)dinput)->CreateDevice(GUID_SysKeyboard, (IDirectInputDevice8A **)&dev, NULL)
                          : ((IDirectInput8W *)dinput)->CreateDevice(GUID_SysKeyboard, (IDirectInputDevice8W **)&dev, NULL);
        if (SUCCEEDED(result)) {
            void **vtable = *(void ***)dev;
            add_vtable(vtable);
            if ((void *)vtable < dinput8_start || (void *)vtable >= dinput8_end) {  // a wrapper: look for the inner dinput8 device
                void **fields = (void **)dev;
                for (int i = 1; i < 32 && !IsBadReadPtr(&fields[i], sizeof(void *)); i++) {
                    void *inner = fields[i];
                    if (!inner || IsBadReadPtr(inner, sizeof(void *))) continue;
                    void *inner_vtable = *(void **)inner;
                    if (inner_vtable >= dinput8_start && inner_vtable < dinput8_end && !IsBadReadPtr(inner_vtable, 11 * sizeof(void *))) {
                        host_log("[host] ui: dinput probe %c is a wrapper (%s); inner device at +0x%x, vtable %p (dinput8.dll)",
                                 ansi ? 'A' : 'W', module_of(vtable), i * 8, inner_vtable);
                        add_vtable((void **)inner_vtable);
                    }
                }
            }
        } else {
            host_log("[host] ui: dinput probe %c failed (0x%08lx)", ansi ? 'A' : 'W', result);
        }
        if (dev) dev->Release();
        if (dinput) dinput->Release();
    }
    void *acquire_hooks[DI_VT_MAX] = {(void *)hook_di_acquire<0>, (void *)hook_di_acquire<1>, (void *)hook_di_acquire<2>,
                                      (void *)hook_di_acquire<3>};
    void *state_hooks[DI_VT_MAX] = {(void *)hook_di_state<0>, (void *)hook_di_state<1>, (void *)hook_di_state<2>, (void *)hook_di_state<3>};
    void *data_hooks[DI_VT_MAX] = {(void *)hook_di_data<0>, (void *)hook_di_data<1>, (void *)hook_di_data<2>, (void *)hook_di_data<3>};
    for (int i = 0; i < vtable_count; i++) {
        bool ok = g_di_acquire[i].install(vtables[i], VT_DI_ACQUIRE, acquire_hooks[i]) &&
                  g_di_state[i].install(vtables[i], VT_DI_GET_DEVICE_STATE, state_hooks[i]) &&
                  g_di_data[i].install(vtables[i], VT_DI_GET_DEVICE_DATA, data_hooks[i]);
        host_log("[host] ui: dinput device vtable %p (%s) %s", vtables[i], module_of(vtables[i]), ok ? "hooked" : "HOOK FAILED");
    }
    return vtable_count > 0;
}

// `key = <int>` from config.ini (same format as the core's config_load), fallback if missing.
static int host_config_int(const char *key, int fallback) {
    char path[MAX_PATH], line[256];
    snprintf(path, sizeof path, "%sconfig.ini", g_data_dir);
    FILE *config = fopen(path, "rt");
    if (!config) return fallback;
    while (fgets(line, sizeof line, config)) {
        if (const char *value = ini::match_key(line, key)) {
            fallback = atoi(value);
            break;
        }
    }
    fclose(config);
    return fallback;
}

static void overlay_install() {
    snprintf(g_ini_path, sizeof g_ini_path, "%simgui.ini", g_data_dir);
    if (!host_config_int("overlay", 1)) {
        host_log("[host] ui: overlay off (config.ini overlay = 0)");
        return;
    }
    g_isolate_state = host_config_int("overlay_isolate", 1) != 0;
    if (!hook_dxgi()) {
        host_log("[host] ui: Present hook failed; no overlay");
        return;
    }
    hook_dinput();
    bool set_cursor_pos = g_iat_setcursorpos.install("user32.dll", "SetCursorPos", (void *)hook_SetCursorPos);
    bool clip_cursor = g_iat_clipcursor.install("user32.dll", "ClipCursor", (void *)hook_ClipCursor);
    bool set_cursor = g_iat_setcursor.install("user32.dll", "SetCursor", (void *)hook_SetCursor);
    host_log("[host] ui: cursor imports SetCursorPos %s, ClipCursor %s, SetCursor %s", set_cursor_pos ? "ok" : "-",
             clip_cursor ? "ok" : "-", set_cursor ? "ok" : "-");
    g_overlay_wait_start = 0;
    InterlockedExchange(&g_overlay_on, 1);
}

// Game exit (plugin unload): unhook first, wait out threads inside our detours, then tear ImGui down.
static void overlay_remove() {
    InterlockedExchange(&g_overlay_on, 0);
    InterlockedExchange(&g_ui_open, 0);
    InterlockedExchange(&g_ui_mode, OT_UI_CLOSED);
    InterlockedExchange(&g_chat_vk, 0);
    g_vt_present.remove();
    g_vt_present1.remove();
    g_vt_resize.remove();
    g_vt_resize1.remove();
    for (int i = 0; i < DI_VT_MAX; i++) {
        g_di_acquire[i].remove();
        g_di_state[i].remove();
        g_di_data[i].remove();
    }
    g_iat_setcursorpos.remove();
    g_iat_clipcursor.remove();
    g_iat_setcursor.remove();
    if (g_hwnd && g_game_wndproc && (WNDPROC)GetWindowLongPtrW(g_hwnd, GWLP_WNDPROC) == hook_wndproc)
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, (LONG_PTR)g_game_wndproc);
    for (int i = 0; i < 100 && g_threads_in_detours > 0; i++) Sleep(10);
    EnterCriticalSection(&g_ui_lock);
    if (g_imgui_ready) {
        ui_backends_down();
        ImGui::DestroyContext();
        g_imgui_ready = false;
    }
    LeaveCriticalSection(&g_ui_lock);
}

// ---- telemetry callbacks ----
static double now_s() {
    LARGE_INTEGER count;
    QueryPerformanceCounter(&count);
    return (double)(count.QuadPart - g_start_count.QuadPart) / (double)g_perf_freq.QuadPart;
}

SCSAPI_VOID on_frame_end(const scs_event_t, const void *const, const scs_context_t) {
    g_state.frame++;
    g_state.time_s = now_s();
    g_last_frame_tick = GetTickCount64();
    if (g_overlay_on && !g_present_seen) {  // the hook missed the game's swap chain (different vtable?)
        if (g_overlay_wait_start == 0) {
            g_overlay_wait_start = g_state.time_s;
            host_log("[host] game frames on thread %lu", GetCurrentThreadId());
        } else if (g_state.time_s - g_overlay_wait_start > 10) {
            g_overlay_wait_start = 1e300;
            host_log("[host] ui: no Present seen in 10 s of game frames; the overlay hook did not catch the game's swap chain");
        }
    }
    if (g_state.time_s >= g_next_check) {
        g_next_check = g_state.time_s + 0.5;
        core_check_reload();
    }
    if (g_core && g_core_frame && !guarded_frame()) {
        core_unload_after_fault();  // no shutdown: don't call game code from a core that just faulted
    }
}

SCSAPI_VOID on_pause(const scs_event_t event, const void *const, const scs_context_t) {
    g_state.paused = (event == SCS_TELEMETRY_EVENT_paused);
    host_log("[host] %s", g_state.paused ? "paused" : "started");
}

SCSAPI_VOID on_placement(const scs_string_t, const scs_u32_t, const scs_value_t *const value, const scs_context_t) {
    if (!value || value->type != SCS_VALUE_TYPE_dplacement) return;
    g_state.x = value->value_dplacement.position.x;
    g_state.y = value->value_dplacement.position.y;
    g_state.z = value->value_dplacement.position.z;
    g_state.heading = value->value_dplacement.orientation.heading;
    g_state.pitch = value->value_dplacement.orientation.pitch;
    g_state.roll = value->value_dplacement.orientation.roll;
}

SCSAPI_VOID on_speed(const scs_string_t, const scs_u32_t, const scs_value_t *const value, const scs_context_t) {
    if (value && value->type == SCS_VALUE_TYPE_float) g_state.speed = value->value_float.value;
}
// Driver inputs (docs/18 "Contact"): context = the ot_state field to write.
SCSAPI_VOID on_float(const scs_string_t, const scs_u32_t, const scs_value_t *const value, const scs_context_t context) {
    if (value && value->type == SCS_VALUE_TYPE_float) *(float *)context = value->value_float.value;
}
SCSAPI_VOID on_gear(const scs_string_t, const scs_u32_t, const scs_value_t *const value, const scs_context_t) {
    if (value && value->type == SCS_VALUE_TYPE_s32) g_state.gear = value->value_s32.value;
}
// Truck / first trailer configuration: the wheel spread (and the trailer's kingpin) for the size estimate the server's contact
// events use. Sent on load, on a truck change and on (un)coupling; an empty attribute list = no such vehicle.
// The job the player is on, no attributes = none.
static void on_job_configuration(const scs_telemetry_configuration_t *config) {
    ot_job job = {};
    const struct {
        const char *name;
        char *out;
    } texts[] = {{SCS_TELEMETRY_CONFIG_ATTRIBUTE_cargo_id, job.cargo},
                 {SCS_TELEMETRY_CONFIG_ATTRIBUTE_source_company_id, job.src_company},
                 {SCS_TELEMETRY_CONFIG_ATTRIBUTE_source_city_id, job.src_city},
                 {SCS_TELEMETRY_CONFIG_ATTRIBUTE_destination_company_id, job.dst_company},
                 {SCS_TELEMETRY_CONFIG_ATTRIBUTE_destination_city_id, job.dst_city}};
    for (const scs_named_value_t *a = config->attributes; a && a->name; a++) {
        if (a->value.type == SCS_VALUE_TYPE_string && a->value.value_string.value)
            for (auto &text : texts)
                if (!strcmp(a->name, text.name)) snprintf(text.out, 13, "%s", a->value.value_string.value);
        if (!strcmp(a->name, SCS_TELEMETRY_CONFIG_ATTRIBUTE_income) && a->value.type == SCS_VALUE_TYPE_u64) job.income = (int64_t)a->value.value_u64.value;
        if (!strcmp(a->name, SCS_TELEMETRY_CONFIG_ATTRIBUTE_planned_distance_km) && a->value.type == SCS_VALUE_TYPE_u32)
            job.km = (float)a->value.value_u32.value;
        if (!strcmp(a->name, SCS_TELEMETRY_CONFIG_ATTRIBUTE_is_cargo_loaded) && a->value.type == SCS_VALUE_TYPE_bool) job.loaded = a->value.value_bool.value != 0;
    }
    job.on = job.cargo[0] && job.dst_city[0];
    if (!job.on) job = {};
    if (!memcmp(&job, &g_state.job, sizeof job)) return;
    g_state.job = job;
    if (job.on) g_state.last_job = job;
    g_state.job_changes++;
    if (job.on)
        host_log("[host] job: %s, %s.%s -> %s.%s, %.0f km%s", job.cargo, job.src_company, job.src_city, job.dst_company, job.dst_city, job.km,
                 job.loaded ? ", loaded" : "");
    else host_log("[host] job: none");
}
SCSAPI_VOID on_configuration(const scs_event_t, const void *const event_info, const scs_context_t) {
    const scs_telemetry_configuration_t *config = (const scs_telemetry_configuration_t *)event_info;
    if (!config || !config->id) return;
    if (!strcmp(config->id, SCS_TELEMETRY_CONFIG_job)) {
        on_job_configuration(config);
        return;
    }
    bool truck = !strcmp(config->id, SCS_TELEMETRY_CONFIG_truck);
    if (!truck && strcmp(config->id, SCS_TELEMETRY_CONFIG_trailer)) return;  // "trailer" = trailer.0
    int wheels = 0;
    float min_z = 0, max_z = 0, max_x = 0, hook_z = 0;
    for (const scs_named_value_t *a = config->attributes; a && a->name; a++) {
        if (a->value.type != SCS_VALUE_TYPE_fvector) continue;
        const scs_value_fvector_t &v = a->value.value_fvector;
        if (!strcmp(a->name, SCS_TELEMETRY_CONFIG_ATTRIBUTE_wheel_position)) {
            if (!wheels || v.z < min_z) min_z = v.z;
            if (!wheels || v.z > max_z) max_z = v.z;
            if (fabsf(v.x) > max_x) max_x = fabsf(v.x);
            wheels++;
        } else if (!strcmp(a->name, SCS_TELEMETRY_CONFIG_ATTRIBUTE_hook_position)) {
            hook_z = v.z;
        }
    }
    if (truck) {
        g_state.truck_wheels = wheels;
        g_state.truck_wheel_min_z = min_z, g_state.truck_wheel_max_z = max_z, g_state.truck_wheel_max_x = max_x;
    } else {
        g_state.trailer_wheels = wheels;
        g_state.trailer_wheel_min_z = min_z, g_state.trailer_wheel_max_z = max_z, g_state.trailer_wheel_max_x = max_x;
        g_state.trailer_hook_z = hook_z;
    }
    host_log("[host] %s configuration: %d wheels, z %.2f..%.2f, half track %.2f%s", config->id, wheels, min_z, max_z, max_x,
             truck ? "" : (wheels ? "" : " (no trailer)"));
}

// A delivered job, for the job count on the website (core/net/stats.h), and a cancelled one. Both also go to the server (world/job_events.cpp). The game sends this for its own jobs and ours.
SCSAPI_VOID on_gameplay(const scs_event_t, const void *const event_info, const scs_context_t) {
    const scs_telemetry_gameplay_event_t *event = (const scs_telemetry_gameplay_event_t *)event_info;
    if (!event || !event->id) return;
    bool delivered = !strcmp(event->id, SCS_TELEMETRY_GAMEPLAY_EVENT_job_delivered);
    if (!delivered && strcmp(event->id, SCS_TELEMETRY_GAMEPLAY_EVENT_job_cancelled)) return;
    if (delivered) g_state.job_km = 0;
    g_state.job_money = 0;
    g_state.job_damage = 0;
    const char *money = delivered ? SCS_TELEMETRY_GAMEPLAY_EVENT_ATTRIBUTE_revenue : SCS_TELEMETRY_GAMEPLAY_EVENT_ATTRIBUTE_cancel_penalty;
    for (const scs_named_value_t *a = event->attributes; a && a->name; a++) {
        if (!strcmp(a->name, money) && a->value.type == SCS_VALUE_TYPE_s64) g_state.job_money = a->value.value_s64.value;
        if (a->value.type != SCS_VALUE_TYPE_float) continue;
        if (!strcmp(a->name, SCS_TELEMETRY_GAMEPLAY_EVENT_ATTRIBUTE_distance_km)) g_state.job_km = a->value.value_float.value;
        if (!strcmp(a->name, SCS_TELEMETRY_GAMEPLAY_EVENT_ATTRIBUTE_cargo_damage)) g_state.job_damage = a->value.value_float.value;
    }
    if (!delivered) {
        g_state.jobs_cancelled++;
        host_log("[host] job cancelled");
        return;
    }
    g_state.jobs_delivered++;
    host_log("[host] job delivered, %.0f km", g_state.job_km);
}

// ---- test tooling (devtools.cpp, docs/21) ----
static void dev_status_json(char *out, size_t size) {
    ULONGLONG last = g_last_frame_tick;
    snprintf(out, size,
             "\"plugin_rev\":\"%s\",\"game\":\"%s\",\"frame\":%llu,\"telemetry_age_ms\":%lld,\"paused\":%d,\"core_loaded\":%s,"
             "\"core_gen\":%u,\"ui_mode\":%ld,\"overlay\":%s,\"backbuffer_w\":%u,\"backbuffer_h\":%u,",
             OT_GIT_REV, games::running().short_name, (unsigned long long)g_state.frame,
             last ? (long long)(GetTickCount64() - last) : -1LL, g_state.paused, g_core ? "true" : "false", g_core_gen, g_ui_mode,
             g_overlay_on ? "true" : "false", g_backbuffer_w, g_backbuffer_h);
}
static HWND dev_game_window() { return g_hwnd; }
static int host_cmd(const char *line) { return line ? dev_command(line) : 0; }

// ---- plugin entry points ----
SCSAPI_RESULT scs_input_init(const scs_u32_t version, const scs_input_init_params_t *const params) {
    return (scs_result_t)dev_input_init(version, params);
}
SCSAPI_VOID scs_input_shutdown(void) { dev_input_shutdown(); }

// A core the updater downloaded last time (docs/16). With autoconnect the player is on a server before the download is done
// and no frames run in the main menu, so for most players this is the only place it can go in.
static void install_staged_core() {
    char dev_marker[MAX_PATH];
    snprintf(dev_marker, sizeof dev_marker, "%score\\dev", g_data_dir);  // tools\deploy_client.ps1
    if (strstr(OT_GIT_REV, "-dirty") || GetFileAttributesA(dev_marker) != INVALID_FILE_ATTRIBUTES) return;
    if (!host_config_int("auto_update", 1)) return;
    char text[300];
    if (otupd::install_staged(g_data_dir, OT_API_VERSION, OT_CORE_SHA256, text, sizeof text) != otupd::STAGED_NONE)
        host_log("[host] update: %s", text);
}

SCSAPI_RESULT scs_telemetry_init(const scs_u32_t version, const scs_telemetry_init_params_t *const params) {
    if (version != SCS_TELEMETRY_VERSION_1_01 && version != SCS_TELEMETRY_VERSION_1_00) return SCS_RESULT_unsupported;
    const scs_telemetry_init_params_v100_t *init = (const scs_telemetry_init_params_v100_t *)params;

    char local_app_data[MAX_PATH];
    if (!GetEnvironmentVariableA("LOCALAPPDATA", local_app_data, sizeof local_app_data)) return SCS_RESULT_generic_error;
    snprintf(g_data_dir, sizeof g_data_dir, "%s\\opentruck\\", local_app_data);
    CreateDirectoryA(g_data_dir, NULL);
    char core_dir[MAX_PATH];
    snprintf(core_dir, sizeof core_dir, "%score", g_data_dir);
    CreateDirectoryA(core_dir, NULL);
    char log_path[MAX_PATH];
    snprintf(log_path, sizeof log_path, "%sopentruck.log", g_data_dir);
    g_log = _fsopen(log_path, "at", _SH_DENYWR);

    g_game_log = init->common.log;
    QueryPerformanceFrequency(&g_perf_freq);
    QueryPerformanceCounter(&g_start_count);
    memset(&g_state, 0, sizeof g_state);
    g_state.size = sizeof g_state;
    g_state.paused = 1;
    g_state.game_base = (uintptr_t)GetModuleHandleA(NULL);

    host_log("[host] ---- init: game '%s' (%s) telemetry %u.%u game %u.%u, base %p, opentruck build %s",
             init->common.game_id, init->common.game_name, SCS_GET_MAJOR_VERSION(version), SCS_GET_MINOR_VERSION(version),
             SCS_GET_MAJOR_VERSION(init->common.game_version), SCS_GET_MINOR_VERSION(init->common.game_version),
             (void *)g_state.game_base, OT_GIT_REV);
    const games::game_t *sdk_game = games::find(init->common.game_id);
    host_log("[host] game: %s (exe %s)%s", games::running().name, games::running().exe,
             sdk_game && sdk_game->id != games::running().id ? " -- the SDK says otherwise" : "");

    bool ok = init->register_for_event(SCS_TELEMETRY_EVENT_frame_end, on_frame_end, NULL) == SCS_RESULT_ok &&
              init->register_for_event(SCS_TELEMETRY_EVENT_paused, on_pause, NULL) == SCS_RESULT_ok &&
              init->register_for_event(SCS_TELEMETRY_EVENT_started, on_pause, NULL) == SCS_RESULT_ok;
    if (!ok) {
        host_log("[host] event registration failed");
        return SCS_RESULT_generic_error;
    }
    init->register_for_channel(SCS_TELEMETRY_TRUCK_CHANNEL_world_placement, SCS_U32_NIL, SCS_VALUE_TYPE_dplacement,
                            SCS_TELEMETRY_CHANNEL_FLAG_none, on_placement, NULL);
    init->register_for_channel(SCS_TELEMETRY_TRUCK_CHANNEL_speed, SCS_U32_NIL, SCS_VALUE_TYPE_float,
                            SCS_TELEMETRY_CHANNEL_FLAG_none, on_speed, NULL);
    init->register_for_channel(SCS_TELEMETRY_TRUCK_CHANNEL_effective_throttle, SCS_U32_NIL, SCS_VALUE_TYPE_float,
                            SCS_TELEMETRY_CHANNEL_FLAG_none, on_float, &g_state.throttle);
    init->register_for_channel(SCS_TELEMETRY_TRUCK_CHANNEL_effective_brake, SCS_U32_NIL, SCS_VALUE_TYPE_float,
                            SCS_TELEMETRY_CHANNEL_FLAG_none, on_float, &g_state.brake);
    init->register_for_channel(SCS_TELEMETRY_TRUCK_CHANNEL_effective_clutch, SCS_U32_NIL, SCS_VALUE_TYPE_float,
                            SCS_TELEMETRY_CHANNEL_FLAG_none, on_float, &g_state.clutch);
    init->register_for_channel(SCS_TELEMETRY_TRUCK_CHANNEL_engine_rpm, SCS_U32_NIL, SCS_VALUE_TYPE_float,
                            SCS_TELEMETRY_CHANNEL_FLAG_none, on_float, &g_state.rpm);
    init->register_for_channel(SCS_TELEMETRY_TRUCK_CHANNEL_engine_gear, SCS_U32_NIL, SCS_VALUE_TYPE_s32,
                            SCS_TELEMETRY_CHANNEL_FLAG_none, on_gear, NULL);
    init->register_for_event(SCS_TELEMETRY_EVENT_configuration, on_configuration, NULL);
    if (init->register_for_event(SCS_TELEMETRY_EVENT_gameplay, on_gameplay, NULL) != SCS_RESULT_ok)
        host_log("[host] this game doesn't tell us about finished jobs");

    g_host.size = sizeof g_host;
    g_host.api_version = OT_API_VERSION;
    g_host.log = host_log;
    g_host.ui_request_mode = host_ui_request_mode;
    g_host.ui_set_chat_key = host_ui_set_chat_key;
    g_host.data_dir = g_data_dir;
    g_host.host_cmd = host_cmd;
    {
        dev_hooks hooks = {host_log, dev_status_json, dev_game_window};
        dev_init(g_data_dir, &hooks);  // host_cmd.txt, host.json, shots (docs/21)
    }
    InitializeCriticalSection(&g_ui_lock);  // never deleted: a straggling detour may still enter it during unload
    {   // the updater stages a core built for a newer plugin API as .next (docs/16): this plugin is that newer one, so use it
        char text[300];
        if (otupd::install_next(g_data_dir, OT_CORE_SHA256, text, sizeof text) != otupd::STAGED_NONE) host_log("[host] update: %s", text);
    }
    install_staged_core();
    core_check_reload();
    overlay_install();
    if (g_game_log) g_game_log(SCS_LOG_TYPE_message, "[opentruck] plugin loaded");
    return SCS_RESULT_ok;
}

SCSAPI_VOID scs_telemetry_shutdown(void) {
    overlay_remove();  // before the core goes: no more ot_core_ui calls
    dev_shutdown();    // after the Present hooks are gone
    core_unload();
    host_log("[host] ---- shutdown");
    g_game_log = NULL;
    if (g_log) {
        fclose(g_log);
        g_log = NULL;
    }
}

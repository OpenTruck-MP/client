// Test tooling in the plugin host: host_cmd.txt, host.json, screenshots, the semantical input device (devtools.h, docs/21).
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wincodec.h>

#include "scssdk_input.h"
#include "devtools.h"
#include "semantical_inputs.h"
#include "../common/ini.h"

static char g_dir[MAX_PATH];
static dev_hooks g_hooks;
static HANDLE g_thread, g_stop;
static volatile LONG g_running;

#define DEV_LOG(...)                            \
    do {                                        \
        if (g_hooks.log) g_hooks.log(__VA_ARGS__); \
    } while (0)

static unsigned long long unix_ms() {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER value;
    value.LowPart = now.dwLowDateTime;
    value.HighPart = now.dwHighDateTime;
    return (value.QuadPart - 116444736000000000ull) / 10000ull;
}

// JSON string body (no quotes) of `in`, cut to fit.
static void json_escape(const char *in, char *out, size_t size) {
    size_t n = 0;
    for (; *in && n + 7 < size; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') {
            out[n++] = '\\';
            out[n++] = (char)c;
        } else if (c < 0x20) {
            n += snprintf(out + n, size - n, "\\u%04x", c);
        } else {
            out[n++] = (char)c;
        }
    }
    out[n] = 0;
}

static void write_atomic(const char *rel, const char *text) {
    char path[MAX_PATH], tmp[MAX_PATH];
    snprintf(path, sizeof path, "%s%s", g_dir, rel);
    snprintf(tmp, sizeof tmp, "%s%s.tmp", g_dir, rel);
    FILE *out = fopen(tmp, "wb");
    if (!out) return;
    fputs(text, out);
    fclose(out);
    MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING);
}

// replies\h<id>.json: {"id":..,"ok":..,"msg":..[,extra]}
static void reply(const char *id, bool ok, const char *msg, const char *extra = "") {
    if (!id || !id[0]) return;
    char escaped[4400], body[5200], rel[96];
    json_escape(msg ? msg : "", escaped, sizeof escaped);
    snprintf(body, sizeof body, "{\"id\":\"%s\",\"ok\":%s,\"msg\":\"%s\"%s%s}\n", id, ok ? "true" : "false", escaped, extra[0] ? "," : "",
             extra);
    snprintf(rel, sizeof rel, "replies\\h%s.json", id);
    write_atomic(rel, body);
}

// =====================================================================================================================
// ---- semantical input device ----
static const int IN_COUNT = (int)(sizeof SEMANTICAL_INPUTS / sizeof SEMANTICAL_INPUTS[0]);
static scs_input_device_input_t g_in_desc[IN_COUNT];
static float g_in_target[IN_COUNT], g_in_sent[IN_COUNT];
static ULONGLONG g_in_until[IN_COUNT];  // 0 = held until changed, else back to 0 at this tick (after it was sent once)
static int g_in_scan;
static SRWLOCK g_in_lock = SRWLOCK_INIT;
static volatile LONG g_in_active, g_in_events;
static const int IN_NOT_CALLED = -1000, IN_OFF = -1001;
static int g_in_register_result = IN_NOT_CALLED;  // SCS_RESULT of register_device, or why there is none
static bool g_in_logged;

static int input_find(const char *name) {
    for (int i = 0; i < IN_COUNT; i++)
        if (!strcmp(SEMANTICAL_INPUTS[i].name, name)) return i;
    return -1;
}

SCSAPI_VOID input_active(const scs_u8_t active, const scs_context_t) {
    InterlockedExchange(&g_in_active, active ? 1 : 0);
    DEV_LOG("[host] input: device %s", active ? "active" : "inactive");
}

// Game thread, repeatedly per frame until not_found: one event per input whose wanted value differs from what we last sent.
SCSAPI_RESULT input_event(scs_input_event_t *const event, const scs_u32_t flags, const scs_context_t) {
    AcquireSRWLockExclusive(&g_in_lock);
    if (flags & SCS_INPUT_EVENT_CALLBACK_FLAG_first_in_frame) {
        ULONGLONG now = GetTickCount64();
        for (int i = 0; i < IN_COUNT; i++) {
            if (g_in_until[i] && now >= g_in_until[i] && g_in_sent[i] == g_in_target[i]) {
                g_in_target[i] = 0;
                g_in_until[i] = 0;
            }
        }
        g_in_scan = 0;
    }
    if (flags & SCS_INPUT_EVENT_CALLBACK_FLAG_first_after_activation)
        for (int i = 0; i < IN_COUNT; i++) g_in_sent[i] = 0;  // the game starts a freshly active device at rest
    for (; g_in_scan < IN_COUNT; g_in_scan++) {
        int i = g_in_scan;
        if (g_in_target[i] == g_in_sent[i]) continue;
        event->input_index = (scs_u32_t)i;
        if (SEMANTICAL_INPUTS[i].analog) event->value_float.value = g_in_target[i];
        else event->value_bool.value = g_in_target[i] != 0 ? 1 : 0;
        g_in_sent[i] = g_in_target[i];
        g_in_scan++;
        ReleaseSRWLockExclusive(&g_in_lock);
        InterlockedIncrement(&g_in_events);
        return SCS_RESULT_ok;
    }
    ReleaseSRWLockExclusive(&g_in_lock);
    return SCS_RESULT_not_found;
}

// config.ini `test_input = 1`. Off for players: the game changes how keys work when a device offers a control (an ignition
// control stopped the engine key from turning the engine off). Finds the file itself, this can run before dev_init.
static bool input_wanted() {
    char local[MAX_PATH], path[MAX_PATH], line[512];
    DWORD len = GetEnvironmentVariableA("LOCALAPPDATA", local, sizeof local);
    if (!len || len >= sizeof local) return false;
    snprintf(path, sizeof path, "%s\\opentruck\\config.ini", local);
    FILE *in = fopen(path, "rt");
    if (!in) return false;
    bool wanted = false;
    while (fgets(line, sizeof line, in))
        if (const char *value = ini::match_key(line, "test_input")) wanted = atoi(value) != 0;
    fclose(in);
    return wanted;
}

int dev_input_init(unsigned version, const void *params) {
    if (version != SCS_INPUT_VERSION_1_00) return SCS_RESULT_unsupported;
    if (!input_wanted()) {
        g_in_register_result = IN_OFF;
        return SCS_RESULT_ok;
    }
    const scs_input_init_params_v100_t *init = (const scs_input_init_params_v100_t *)params;
    for (int i = 0; i < IN_COUNT; i++) {
        g_in_desc[i].name = SEMANTICAL_INPUTS[i].name;
        g_in_desc[i].display_name = SEMANTICAL_INPUTS[i].name;
        g_in_desc[i].value_type = SEMANTICAL_INPUTS[i].analog ? SCS_VALUE_TYPE_float : SCS_VALUE_TYPE_bool;
        g_in_target[i] = g_in_sent[i] = 0;
        g_in_until[i] = 0;
    }
    scs_input_device_t device = {};
    device.name = "opentruck";
    device.display_name = "opentruck test input";
    device.type = SCS_INPUT_DEVICE_TYPE_semantical;
    device.input_count = (scs_u32_t)IN_COUNT;
    device.inputs = g_in_desc;
    device.input_active_callback = input_active;
    device.input_event_callback = input_event;
    g_in_register_result = init->register_device(&device);
    if (init->common.log)
        init->common.log(SCS_LOG_TYPE_message, g_in_register_result == SCS_RESULT_ok ? "[opentruck] input device registered"
                                                                                    : "[opentruck] input device registration FAILED");
    // The telemetry init (which opens our log) may come before or after this: the worker logs the result once.
    return SCS_RESULT_ok;
}

void dev_input_shutdown() {
    InterlockedExchange(&g_in_active, 0);
}

// `input set <name> <value> [ms] | pulse <name> [ms] | release [name|all] | status | list`. Message -> msg.
static bool input_command(const char *args, char *msg, size_t size) {
    char verb[32] = {0}, name[64] = {0};
    double value = 0, ms = 0;
    int count = sscanf(args, "%31s %63s", verb, name);
    if (count < 1) verb[0] = 0;
    if (g_in_register_result != SCS_RESULT_ok && strcmp(verb, "list")) {
        if (g_in_register_result == IN_OFF)
            snprintf(msg, size, "the test input device is off: put test_input = 1 in config.ini and restart the game");
        else
            snprintf(msg, size, "input device not registered (result %d; plugin loaded without scs_input_init?)", g_in_register_result);
        return false;
    }
    if (!strcmp(verb, "set") || !strcmp(verb, "pulse")) {
        bool pulse = !strcmp(verb, "pulse");
        const char *rest = args;
        while (*rest == ' ') rest++;
        rest += strlen(verb);
        while (*rest == ' ') rest++;
        rest += strlen(name);
        if (pulse) {
            value = 1;
            ms = 150;
            sscanf(rest, "%lf", &ms);
        } else if (sscanf(rest, "%lf %lf", &value, &ms) < 1) {
            snprintf(msg, size, "input set <name> <value> [ms]");
            return false;
        }
        int index = input_find(name);
        if (index < 0) {
            snprintf(msg, size, "no input '%s' (input list)", name);
            return false;
        }
        if (SEMANTICAL_INPUTS[index].analog) value = value < -1 ? -1 : value > 1 ? 1 : value;
        else value = value != 0 ? 1 : 0;
        AcquireSRWLockExclusive(&g_in_lock);
        g_in_target[index] = (float)value;
        g_in_until[index] = ms > 0 ? GetTickCount64() + (ULONGLONG)ms : 0;
        ReleaseSRWLockExclusive(&g_in_lock);
        if (ms > 0) snprintf(msg, size, "%s = %.3f for %.0f ms%s", name, value, ms, g_in_active ? "" : " (device not active yet)");
        else snprintf(msg, size, "%s = %.3f (held)%s", name, value, g_in_active ? "" : " (device not active yet)");
        return true;
    }
    if (!strcmp(verb, "release")) {
        int index = count >= 2 && strcmp(name, "all") ? input_find(name) : -1;
        if (count >= 2 && strcmp(name, "all") && index < 0) {
            snprintf(msg, size, "no input '%s'", name);
            return false;
        }
        AcquireSRWLockExclusive(&g_in_lock);
        for (int i = 0; i < IN_COUNT; i++) {
            if (index >= 0 && i != index) continue;
            g_in_target[i] = 0;
            g_in_until[i] = 0;
        }
        ReleaseSRWLockExclusive(&g_in_lock);
        snprintf(msg, size, "released %s", index >= 0 ? name : "all");
        return true;
    }
    if (!strcmp(verb, "status") || !verb[0]) {
        size_t n = (size_t)snprintf(msg, size, "device %s, %ld events sent; held:", g_in_active ? "active" : "inactive", g_in_events);
        AcquireSRWLockShared(&g_in_lock);
        int held = 0;
        for (int i = 0; i < IN_COUNT && n + 40 < size; i++) {
            if (g_in_target[i] == 0) continue;
            n += snprintf(msg + n, size - n, " %s=%.2f", SEMANTICAL_INPUTS[i].name, g_in_target[i]);
            held++;
        }
        ReleaseSRWLockShared(&g_in_lock);
        if (!held) snprintf(msg + n, size - n, " none");
        return true;
    }
    if (!strcmp(verb, "list")) {
        size_t n = 0;
        for (int i = 0; i < IN_COUNT && n + 24 < size; i++)
            n += snprintf(msg + n, size - n, "%s%s%s", i ? " " : "", SEMANTICAL_INPUTS[i].name, SEMANTICAL_INPUTS[i].analog ? "~" : "");
        return true;
    }
    snprintf(msg, size, "input set <name> <value> [ms] | pulse <name> [ms] | release [name|all] | status | list");
    return false;
}

// =====================================================================================================================
// ---- screenshots ----
// Request (any thread) -> the render thread copies the back buffer into a staging texture, maps it one or more frames later
// (no stall while the GPU catches up), converts the crop to 24-bit BGR -> the worker scales and encodes it with WIC.
struct shot_req {
    char id[40];
    char name[80];
    float scale;
    bool jpeg;
    float crop[4];  // fractions x, y, w, h
    ULONGLONG asked;
};
static SRWLOCK g_shot_lock = SRWLOCK_INIT;
static bool g_shot_pending;
static shot_req g_shot_queued;
// render thread
enum { SH_IDLE, SH_COPIED };
static int g_sh_state = SH_IDLE;
static shot_req g_sh_cur;
static ID3D11Device *g_sh_device;
static ID3D11Texture2D *g_sh_staging, *g_sh_resolve;
static D3D11_TEXTURE2D_DESC g_sh_desc;
static int g_sh_tries;
// render -> worker
static shot_req g_enc_req;
static uint8_t *g_enc_pixels;  // null = failed, g_enc_error says why
static UINT g_enc_w, g_enc_h, g_enc_stride, g_enc_full_w, g_enc_full_h;
static char g_enc_error[160];
static volatile LONG g_enc_ready;
static volatile LONGLONG g_presents;
static volatile ULONGLONG g_last_present;

static void shot_fail(const char *why) {
    g_enc_req = g_sh_cur;
    g_enc_pixels = nullptr;
    snprintf(g_enc_error, sizeof g_enc_error, "%s", why);
    InterlockedExchange(&g_enc_ready, 1);
}

static void shot_release_textures() {
    if (g_sh_staging) g_sh_staging->Release();
    if (g_sh_resolve) g_sh_resolve->Release();
    if (g_sh_device) g_sh_device->Release();
    g_sh_staging = g_sh_resolve = nullptr;
    g_sh_device = nullptr;
}

static bool shot_copy(IDXGISwapChain *swap_chain) {
    ID3D11Texture2D *back_buffer = nullptr;
    if (FAILED(swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back_buffer)) || !back_buffer) {
        shot_fail("no D3D11 back buffer");
        return false;
    }
    D3D11_TEXTURE2D_DESC desc;
    back_buffer->GetDesc(&desc);
    ID3D11Device *device = nullptr;
    back_buffer->GetDevice(&device);
    if (device != g_sh_device || desc.Width != g_sh_desc.Width || desc.Height != g_sh_desc.Height || desc.Format != g_sh_desc.Format ||
        desc.SampleDesc.Count != g_sh_desc.SampleDesc.Count) {
        shot_release_textures();
        g_sh_device = device;
        device->AddRef();
        g_sh_desc = desc;
        D3D11_TEXTURE2D_DESC staging = desc;
        staging.MipLevels = 1;
        staging.ArraySize = 1;
        staging.SampleDesc.Count = 1;
        staging.SampleDesc.Quality = 0;
        staging.Usage = D3D11_USAGE_STAGING;
        staging.BindFlags = 0;
        staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        staging.MiscFlags = 0;
        HRESULT hr = device->CreateTexture2D(&staging, nullptr, &g_sh_staging);
        if (SUCCEEDED(hr) && desc.SampleDesc.Count > 1) {
            D3D11_TEXTURE2D_DESC resolve = staging;
            resolve.Usage = D3D11_USAGE_DEFAULT;
            resolve.CPUAccessFlags = 0;
            hr = device->CreateTexture2D(&resolve, nullptr, &g_sh_resolve);
        }
        if (FAILED(hr)) {
            device->Release();
            back_buffer->Release();
            shot_release_textures();
            g_sh_desc = {};
            char why[96];
            snprintf(why, sizeof why, "CreateTexture2D failed 0x%08lx (format %d)", hr, (int)desc.Format);
            shot_fail(why);
            return false;
        }
    }
    device->Release();  // g_sh_device holds its own reference
    ID3D11DeviceContext *context = nullptr;
    g_sh_device->GetImmediateContext(&context);
    if (g_sh_resolve) {
        context->ResolveSubresource(g_sh_resolve, 0, back_buffer, 0, desc.Format);
        context->CopyResource(g_sh_staging, g_sh_resolve);
    } else {
        context->CopyResource(g_sh_staging, back_buffer);
    }
    context->Release();
    back_buffer->Release();
    return true;
}

static float half_to_float(uint16_t h) {
    uint32_t sign = (h >> 15) & 1, exponent = (h >> 10) & 31, mantissa = h & 1023;
    float value = exponent == 0 ? ldexpf((float)mantissa, -24) : exponent == 31 ? 65504.f : ldexpf((float)(mantissa | 1024), (int)exponent - 25);
    return sign ? -value : value;
}

static uint8_t to_byte(float linear) {  // scRGB (linear) -> sRGB-ish byte
    if (!(linear > 0)) return 0;
    if (linear >= 1) return 255;
    return (uint8_t)(powf(linear, 1 / 2.2f) * 255.f + 0.5f);
}

// Returns false to try again next frame (the GPU is still copying).
static bool shot_map() {
    ID3D11DeviceContext *context = nullptr;
    g_sh_device->GetImmediateContext(&context);
    D3D11_MAPPED_SUBRESOURCE mapped;
    HRESULT hr = context->Map(g_sh_staging, 0, D3D11_MAP_READ, g_sh_tries < 8 ? D3D11_MAP_FLAG_DO_NOT_WAIT : 0, &mapped);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
        g_sh_tries++;
        context->Release();
        return false;
    }
    if (FAILED(hr)) {
        context->Release();
        char why[64];
        snprintf(why, sizeof why, "Map failed 0x%08lx", hr);
        shot_fail(why);
        return true;
    }
    UINT full_w = g_sh_desc.Width, full_h = g_sh_desc.Height;
    const float *crop = g_sh_cur.crop;
    UINT x0 = (UINT)(crop[0] * full_w), y0 = (UINT)(crop[1] * full_h);
    UINT w = (UINT)(crop[2] * full_w), h = (UINT)(crop[3] * full_h);
    if (x0 >= full_w) x0 = 0;
    if (y0 >= full_h) y0 = 0;
    if (w < 8 || x0 + w > full_w) w = full_w - x0;
    if (h < 8 || y0 + h > full_h) h = full_h - y0;
    UINT stride = (w * 3 + 3) & ~3u;
    uint8_t *out = (uint8_t *)malloc((size_t)stride * h);
    DXGI_FORMAT format = g_sh_desc.Format;
    bool ok = out != nullptr;
    for (UINT y = 0; ok && y < h; y++) {
        const uint8_t *row = (const uint8_t *)mapped.pData + (size_t)(y0 + y) * mapped.RowPitch;
        uint8_t *dst = out + (size_t)y * stride;
        for (UINT x = 0; x < w; x++, dst += 3) {
            UINT sx = x0 + x;
            switch (format) {
            case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM:
            case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS: {
                const uint8_t *p = row + sx * 4;
                dst[0] = p[0], dst[1] = p[1], dst[2] = p[2];
                break;
            }
            case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: {
                const uint8_t *p = row + sx * 4;
                dst[0] = p[2], dst[1] = p[1], dst[2] = p[0];
                break;
            }
            case DXGI_FORMAT_R10G10B10A2_UNORM: {
                uint32_t v = *(const uint32_t *)(row + sx * 4);
                dst[2] = (uint8_t)((v & 1023) >> 2), dst[1] = (uint8_t)(((v >> 10) & 1023) >> 2), dst[0] = (uint8_t)(((v >> 20) & 1023) >> 2);
                break;
            }
            case DXGI_FORMAT_R16G16B16A16_FLOAT: {
                const uint16_t *p = (const uint16_t *)(row + sx * 8);
                dst[2] = to_byte(half_to_float(p[0])), dst[1] = to_byte(half_to_float(p[1])), dst[0] = to_byte(half_to_float(p[2]));
                break;
            }
            default:
                ok = false;
                break;
            }
            if (!ok) break;
        }
    }
    context->Unmap(g_sh_staging, 0);
    context->Release();
    if (!ok) {
        free(out);
        char why[64];
        snprintf(why, sizeof why, out ? "unsupported back buffer format %d" : "out of memory", (int)format);
        shot_fail(why);
        return true;
    }
    g_enc_req = g_sh_cur;
    g_enc_pixels = out;
    g_enc_w = w, g_enc_h = h, g_enc_stride = stride, g_enc_full_w = full_w, g_enc_full_h = full_h;
    InterlockedExchange(&g_enc_ready, 1);
    return true;
}

static void dev_present_body(IDXGISwapChain *swap_chain) {
    if (g_sh_state == SH_COPIED) {
        if (shot_map()) g_sh_state = SH_IDLE;
        return;
    }
    if (g_enc_ready) return;  // the worker is still encoding the last one
    AcquireSRWLockExclusive(&g_shot_lock);
    bool take = g_shot_pending;
    if (take) {
        g_sh_cur = g_shot_queued;
        g_shot_pending = false;
    }
    ReleaseSRWLockExclusive(&g_shot_lock);
    if (!take) return;
    g_sh_tries = 0;
    if (shot_copy(swap_chain)) g_sh_state = SH_COPIED;
}

void dev_present(IDXGISwapChain *swap_chain) {
    InterlockedIncrement64(&g_presents);
    g_last_present = GetTickCount64();
    __try {
        dev_present_body(swap_chain);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_sh_state = SH_IDLE;
        shot_fail("screenshot faulted on the render thread");
    }
}

static bool wic_save(IWICImagingFactory *factory, const shot_req &req, const wchar_t *path, UINT *out_w, UINT *out_h) {
    IWICBitmap *bitmap = nullptr;
    IWICBitmapScaler *scaler = nullptr;
    IWICStream *stream = nullptr;
    IWICBitmapEncoder *encoder = nullptr;
    IWICBitmapFrameEncode *frame = nullptr;
    IPropertyBag2 *props = nullptr;
    UINT w = (UINT)(g_enc_w * req.scale + 0.5f), h = (UINT)(g_enc_h * req.scale + 0.5f);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    HRESULT hr = factory->CreateBitmapFromMemory(g_enc_w, g_enc_h, GUID_WICPixelFormat24bppBGR, g_enc_stride, g_enc_stride * g_enc_h,
                                                 g_enc_pixels, &bitmap);
    IWICBitmapSource *source = bitmap;
    if (SUCCEEDED(hr) && (w != g_enc_w || h != g_enc_h)) {
        hr = factory->CreateBitmapScaler(&scaler);
        if (SUCCEEDED(hr)) hr = scaler->Initialize(bitmap, w, h, WICBitmapInterpolationModeFant);
        source = scaler;
    }
    if (SUCCEEDED(hr)) hr = factory->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path, GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = factory->CreateEncoder(req.jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(stream, WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, &props);
    if (SUCCEEDED(hr) && req.jpeg && props) {
        PROPBAG2 option = {};
        option.pstrName = (LPOLESTR)L"ImageQuality";
        VARIANT quality;
        VariantInit(&quality);
        quality.vt = VT_R4;
        quality.fltVal = 0.88f;
        props->Write(1, &option, &quality);
    }
    if (SUCCEEDED(hr)) hr = frame->Initialize(props);
    if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
    if (SUCCEEDED(hr)) hr = frame->WriteSource(source, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    if (props) props->Release();
    if (frame) frame->Release();
    if (encoder) encoder->Release();
    if (stream) stream->Release();
    if (scaler) scaler->Release();
    if (bitmap) bitmap->Release();
    if (FAILED(hr)) {
        snprintf(g_enc_error, sizeof g_enc_error, "WIC encode failed 0x%08lx", hr);
        return false;
    }
    *out_w = w;
    *out_h = h;
    return true;
}

static void shot_encode(IWICImagingFactory *factory) {
    shot_req req = g_enc_req;
    if (!g_enc_pixels) {
        DEV_LOG("[host] shot %s: %s", req.name, g_enc_error);
        reply(req.id, false, g_enc_error);
        return;
    }
    char rel[160], path[MAX_PATH], tmp[MAX_PATH];
    snprintf(rel, sizeof rel, "shots\\%s.%s", req.name, req.jpeg ? "jpg" : "png");
    snprintf(path, sizeof path, "%s%s", g_dir, rel);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    wchar_t wide[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, tmp, -1, wide, MAX_PATH);
    UINT w = 0, h = 0;
    bool ok = factory && wic_save(factory, req, wide, &w, &h) && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING);
    if (!factory) snprintf(g_enc_error, sizeof g_enc_error, "no WIC imaging factory");
    free(g_enc_pixels);
    g_enc_pixels = nullptr;
    if (!ok) {
        DeleteFileA(tmp);
        DEV_LOG("[host] shot %s: %s", req.name, g_enc_error);
        reply(req.id, false, g_enc_error);
        return;
    }
    DEV_LOG("[host] shot: %s (%ux%u of a %ux%u back buffer, %.0f ms after the request)", path, w, h, g_enc_full_w, g_enc_full_h,
            (double)(GetTickCount64() - req.asked));
    char escaped[400], extra[600];
    json_escape(rel, escaped, sizeof escaped);
    snprintf(extra, sizeof extra, "\"file\":\"%s\",\"w\":%u,\"h\":%u,\"full_w\":%u,\"full_h\":%u", escaped, w, h, g_enc_full_w, g_enc_full_h);
    reply(req.id, true, path, extra);
}

// `shot [name] [scale] [png|jpg] [crop fx fy fw fh]`
static bool shot_command(const char *id, const char *args, char *msg, size_t size) {
    shot_req req = {};
    snprintf(req.id, sizeof req.id, "%s", id ? id : "");
    req.scale = 0.5f;
    req.crop[2] = req.crop[3] = 1;
    char token[96];
    int pos = 0, used;
    while (sscanf(args + pos, "%95s%n", token, &used) == 1) {
        pos += used;
        char *end;
        double number = strtod(token, &end);
        if (!strcmp(token, "png") || !strcmp(token, "jpg") || !strcmp(token, "jpeg")) {
            req.jpeg = token[0] == 'j';
        } else if (!strcmp(token, "crop")) {
            float c[4];
            int n = 0;
            if (sscanf(args + pos, "%f %f %f %f%n", &c[0], &c[1], &c[2], &c[3], &n) == 4) {
                pos += n;
                for (int i = 0; i < 4; i++) req.crop[i] = c[i] < 0 ? 0 : c[i] > 1 ? 1 : c[i];
            }
        } else if (*end == 0 && end != token) {
            req.scale = (float)number;
        } else {
            int n = 0;
            for (const char *c = token; *c && n < (int)sizeof req.name - 1; c++)
                if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_' || *c == '-' || *c == '.')
                    req.name[n++] = *c;
            req.name[n] = 0;
        }
    }
    if (req.scale < 0.05f) req.scale = 0.05f;
    if (req.scale > 1) req.scale = 1;
    if (!req.name[0]) snprintf(req.name, sizeof req.name, "shot_%llu", unix_ms());
    req.asked = GetTickCount64();
    AcquireSRWLockExclusive(&g_shot_lock);
    bool busy = g_shot_pending;
    if (!busy) {
        g_shot_queued = req;
        g_shot_pending = true;
    }
    ReleaseSRWLockExclusive(&g_shot_lock);
    if (busy) {
        snprintf(msg, size, "a screenshot is already waiting");
        return false;
    }
    snprintf(msg, size, "shot %s queued", req.name);
    return true;
}

// A request no Present picked up (overlay off, game minimised or still starting): fail it after 5 s.
static void shot_timeout() {
    AcquireSRWLockExclusive(&g_shot_lock);
    bool stale = g_shot_pending && GetTickCount64() - g_shot_queued.asked > 5000;
    shot_req req = g_shot_queued;
    if (stale) g_shot_pending = false;
    ReleaseSRWLockExclusive(&g_shot_lock);
    if (!stale) return;
    const char *why = g_presents ? "no Present for 5 s (game minimised or hung?)" : "no Present seen (overlay off: config.ini overlay = 0?)";
    DEV_LOG("[host] shot %s: %s", req.name, why);
    reply(req.id, false, why);
}

// =====================================================================================================================
// ---- commands, heartbeat, worker ----
static BOOL CALLBACK find_game_window(HWND window, LPARAM out) {
    DWORD pid;
    GetWindowThreadProcessId(window, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(window) || GetWindow(window, GW_OWNER)) return TRUE;
    RECT rect;
    GetWindowRect(window, &rect);
    if (rect.right - rect.left < 200) return TRUE;
    *(HWND *)out = window;
    return FALSE;
}

static int dev_command_id(const char *id, const char *line) {
    char msg[4096];
    msg[0] = 0;
    while (*line == ' ') line++;
    bool ok = true;
    if (!strcmp(line, "ping")) {
        snprintf(msg, sizeof msg, "pong");
        DEV_LOG("[host] pong");
    } else if (!strncmp(line, "shot", 4) && (line[4] == 0 || line[4] == ' ')) {
        ok = shot_command(id, line + 4, msg, sizeof msg);
        if (ok) return 1;  // replied once it is written
    } else if (!strncmp(line, "input", 5) && (line[5] == 0 || line[5] == ' ')) {
        ok = input_command(line + 5, msg, sizeof msg);
        DEV_LOG("[host] input: %s", msg);
    } else if (!strcmp(line, "quit")) {
        HWND window = g_hooks.game_window ? g_hooks.game_window() : nullptr;
        if (!window) EnumWindows(find_game_window, (LPARAM)&window);
        ok = window && PostMessageW(window, WM_CLOSE, 0, 0);
        snprintf(msg, sizeof msg, ok ? "WM_CLOSE posted to the game window" : "no game window found");
        DEV_LOG("[host] quit: %s", msg);
    } else if (!strcmp(line, "help") || !line[0]) {
        snprintf(msg, sizeof msg, "ping | shot [name] [scale] [png|jpg] [crop fx fy fw fh] | input set|pulse|release|status|list ... | quit");
        DEV_LOG("[host] %s", msg);
    } else {
        ok = false;
        snprintf(msg, sizeof msg, "unknown host command '%s'", line);
        DEV_LOG("[host] %s", msg);
    }
    reply(id, ok, msg);
    return ok ? 1 : 0;
}

// "[@<id> ]<command>": with an id the result also goes to replies\h<id>.json.
int dev_command(const char *line) {
    char id[40] = {0};
    while (*line == ' ') line++;
    if (line[0] == '@') {
        int n = 0;
        sscanf(line + 1, "%39s%n", id, &n);
        line += 1 + n;
    }
    return dev_command_id(id[0] ? id : nullptr, line);
}

static void poll_host_commands() {
    char path[MAX_PATH], taken[MAX_PATH];
    snprintf(path, sizeof path, "%shost_cmd.txt", g_dir);
    snprintf(taken, sizeof taken, "%shost_cmd.txt.taken", g_dir);
    DeleteFileA(taken);
    if (!MoveFileA(path, taken)) return;
    FILE *in = fopen(taken, "rt");
    if (!in) return;
    char line[512];
    while (fgets(line, sizeof line, in)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0]) dev_command(line);
    }
    fclose(in);
    DeleteFileA(taken);
}

static void write_heartbeat() {
    char extra[1024] = "";
    if (g_hooks.status_json) g_hooks.status_json(extra, sizeof extra);
    ULONGLONG now = GetTickCount64();
    char body[1600];
    snprintf(body, sizeof body,
             "{%s\"unix_ms\":%llu,\"pid\":%lu,\"presents\":%lld,\"present_age_ms\":%lld,\"input_registered\":%s,"
             "\"input_active\":%s,\"input_events\":%ld}\n",
             extra, unix_ms(), GetCurrentProcessId(), g_presents, g_last_present ? (long long)(now - g_last_present) : -1LL,
             g_in_register_result == SCS_RESULT_ok ? "true" : "false", g_in_active ? "true" : "false", g_in_events);
    write_atomic("host.json", body);
}

static DWORD WINAPI worker(void *) {
    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory *factory = nullptr;
    HRESULT wic = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(wic)) DEV_LOG("[host] dev: no WIC imaging factory (0x%08lx): screenshots will fail", wic);
    ULONGLONG next_beat = 0;
    while (WaitForSingleObject(g_stop, 100) == WAIT_TIMEOUT) {
        if (!g_in_logged) {
            g_in_logged = true;
            if (g_in_register_result == SCS_RESULT_ok)
                DEV_LOG("[host] input: semantical device 'opentruck' registered (%d inputs, `input list`)", IN_COUNT);
            else if (g_in_register_result == IN_OFF) DEV_LOG("[host] input: test device off (config.ini test_input)");
            else if (g_in_register_result == IN_NOT_CALLED)
                DEV_LOG("[host] input: scs_input_init was not called (game without input SDK?): no input device");
            else DEV_LOG("[host] input: device registration failed (%d)", g_in_register_result);
        }
        poll_host_commands();
        if (g_enc_ready) {
            shot_encode(factory);
            InterlockedExchange(&g_enc_ready, 0);
        }
        shot_timeout();
        ULONGLONG now = GetTickCount64();
        if (now >= next_beat) {
            next_beat = now + 500;
            write_heartbeat();
        }
    }
    if (factory) factory->Release();
    if (SUCCEEDED(com)) CoUninitialize();
    return 0;
}

void dev_init(const char *data_dir, const dev_hooks *hooks) {
    snprintf(g_dir, sizeof g_dir, "%s", data_dir);
    g_hooks = *hooks;
    char sub[MAX_PATH];
    snprintf(sub, sizeof sub, "%sshots", g_dir);
    CreateDirectoryA(sub, nullptr);
    snprintf(sub, sizeof sub, "%sreplies", g_dir);
    CreateDirectoryA(sub, nullptr);
    g_stop = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
    InterlockedExchange(&g_running, 1);
}

void dev_shutdown() {
    if (!g_running) return;
    InterlockedExchange(&g_running, 0);
    SetEvent(g_stop);
    if (g_thread && WaitForSingleObject(g_thread, 3000) == WAIT_OBJECT_0) {
        CloseHandle(g_thread);
        CloseHandle(g_stop);
        if (g_enc_pixels) free(g_enc_pixels);
        g_enc_pixels = nullptr;
    }
    g_thread = nullptr;
    shot_release_textures();  // the render thread has stopped presenting through us (overlay_remove ran first)
}

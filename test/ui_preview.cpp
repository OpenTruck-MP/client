// Offline preview of the in-game UI (docs/14): runs the core's real ui/menu/servers code against stub net data, renders a few
// frames offscreen with D3D11 and writes a PNG. No game needed, so the panel can be checked while ATS is busy.
//
//   ui_preview.exe <out.png> [page 0|1|2|3] [width height] [mouse_x mouse_y] [connected 0|1] [wheel clicks down]
//   page 10 = a server plugin's page
//   page 8 = driving (UI closed) with chat lines, page 9 = chat typing mode (the chat key)
//
// OT_PREVIEW_SIZES=1: also changes the UI size to 60, 200 and back to 100 %, and checks that the mouse stays visible and nothing drifts.
//
// OT_PREVIEW_TYPE="/zone gh\\t": types this into the chat (page 9), \\t = Tab, \\v = arrow down.
//
// OT_PREVIEW_CLICK=1: clicks at the mouse position (frame 8, before OT_PREVIEW_TYPE), prints what a plugin's page sends to the server.
//
// Data dir: build\client\ui_preview\ (made on first run; put a servers.json there, or it copies the one from
// %LOCALAPPDATA%\opentruck). The server browser pings the listed servers for real.
#include <windows.h>
#include <d3d11.h>
#include <wincodec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include "imgui.h"
#include "backends/imgui_impl_dx11.h"
#include "../src/core/ui/ui.h"
#include "../src/core/ui/menu.h"
#include "../src/core/net/net.h"
#include "../src/core/net/identity.h"
#include "../src/core/net/recovery_key.h"
#include "../src/core/net/chat.h"
#include "../src/core/net/server_menu.h"
#include "shared/plugin_msg.h"
#include "../src/core/ui/chat_ui.h"
#include "shared/otp.h"

// ---- stubs for what the UI reads from the rest of the core ----
static bool g_connected = true;
namespace net {
bool active() { return g_connected; }
uint16_t my_id() { return g_connected ? 2 : 0; }
const char *status_text() { return g_connected ? "joined 192.0.2.10:42870 as player 2" : "offline"; }
int remotes(uint16_t *ids, int max) {
    if (!g_connected) return 0;
    static const uint16_t remote_ids[] = {1, 3, 4, 7};
    int count = max < 4 ? max : 4;
    memcpy(ids, remote_ids, count * sizeof remote_ids[0]);
    return count;
}
const char *remote_name(uint16_t id) {
    switch (id) {
    case 1: return "AirplaneGobrr";
    case 3: return "Hauler_Jim";
    case 4: return "night_owl";
    default: return "Ziggy";
    }
}
bool removed(removal *) { return false; }
bool old_server() { return !g_connected && getenv("OT_PREVIEW_OLD_SERVER"); }
bool untrusted() { return !g_connected && getenv("OT_PREVIEW_UNTRUSTED"); }
bool wants_password(password_question *out) {
    const char *said = getenv("OT_PREVIEW_PASSWORD");
    if (g_connected || !said) return false;
    *out = {"192.0.2.10", 42870, "", 1};
    snprintf(out->text, sizeof out->text, "%s", said);
    return true;
}
bool load_identity(const char *) { return true; }
identity_note last_identity_note() { return IN_NONE; }
bool sign_text(const char *, uint8_t *, uint8_t *) { return true; }
bool my_public_key(uint8_t out[32]) { return memset(out, 7, 32) != nullptr; }
void set_recovery(const otp::recovery_set_body *) {}
uint8_t recovery_state() { return getenv("OT_PREVIEW_RECOVERY") ? (uint8_t)atoi(getenv("OT_PREVIEW_RECOVERY")) : 0; }
void rejoin() {}
int ping(uint16_t id) { return id == 2 ? 42 : id == 1 ? 9 : id == 3 ? 118 : id == 4 ? 243 : -1; }
bool my_key_id(char out[17]) {
    strcpy(out, "0123456789abcdef");
    return true;
}
chat_handler g_chat_handler;
void set_chat_handler(chat_handler handler) { g_chat_handler = handler; }
bool send_chat(const void *, int) { return g_connected; }
plugin_handler g_menu_handler;
uint32_t g_menu_session;
void set_menu_handler(plugin_handler handler) { g_menu_handler = handler; }
bool send_menu(uint8_t type, const void *body, int body_len) {
    plugin_msg::parsed msg;
    if (type == otp::MENU_HELLO) memcpy(&g_menu_session, body, 4);
    if (type == otp::MENU_MSG && plugin_msg::read_body((const uint8_t *)body, body_len, true, &msg)) {
        static uint32_t last;
        menu_page::reader r(msg.value + sizeof(menu_page::part_head) + 5, msg.len - sizeof(menu_page::part_head) - 5);
        menu_page::event e;
        if (msg.mid != last && menu_page::read(r, &e)) {
            printf("[preview] %s: %s %s %s", msg.id.c_str(), e.kind == menu_page::CLICK ? "click" : "change", e.id.c_str(), e.row.c_str());
            for (auto &f : e.fields) printf(" %s='%s'/%g", f.id.c_str(), f.text.c_str(), f.number);
            putchar('\n');
        }
        last = msg.mid;
    }
    return g_connected;
}
bool get_persist(persist *out) {
    if (!g_connected) return false;
    memset(out, 0, sizeof *out);
    strcpy(out->host, "192.0.2.10");
    out->port = 42870;
    strcpy(out->name, "Player2");
    return true;
}
}  // namespace net
bool nametags_enabled() { return true; }

static void log_line(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    putchar('\n');
}
static void run_cmd(const ot_state *, char *line) { printf("[preview] command: %s\n", line); }
static void host_request_mode(int mode) { printf("[preview] ui mode request %d\n", mode); }
static void host_chat_key(int) {}

// Sample chat lines through the real CHAT_MSG parser (net/chat.cpp).
static void fake_chat(uint8_t kind, uint16_t from, uint16_t to, const char *name, const char *role, uint32_t role_rgb,
                      uint32_t name_rgb, const char *text) {
    static uint32_t mid = 1;
    otp::chat_msg_body head = {mid++, kind, to, role_rgb, name_rgb, (uint8_t)strlen(name), (uint8_t)strlen(role),
                               (uint8_t)strlen(text)};
    uint8_t body[600];
    memcpy(body, &head, sizeof head);
    memcpy(body + sizeof head, name, head.name_len);
    memcpy(body + sizeof head + head.name_len, role, head.role_len);
    memcpy(body + sizeof head + head.name_len + head.role_len, text, head.text_len);
    net::g_chat_handler(otp::CHAT_MSG, from, body, (int)(sizeof head + head.name_len + head.role_len + head.text_len));
}

// A command list through the real COMMANDS parser.
static void fake_commands() {
    static const char *const lines[] = {"help\tLists the commands", "list\tWho is online", "msg <player> <text>\tA private message", "report <player> <reason>\tTell the people who run this server",
                                        "group invite <player>\tAsk someone into your group", "group leave\tLeave your group", "zones\tEvery zone", "zone add <name> <radius>\tA circle where you are, in metres",
                                        "zone ghost <zone> on|off\tPlayers in it drive through each other", "zone label <zone> <text>\tShown on the screen of who drives in",
                                        "roll [sides]\troll a die for everyone to see", "where\tyour position", "barrier\tputs one on the road", "<zone>\tdepot\tyard"};
    otp::commands_head head = {7, 0, 1, (uint8_t)(sizeof lines / sizeof lines[0])};
    std::string body((const char *)&head, sizeof head);
    for (const char *line : lines) body += (char)strlen(line), body += line;
    net::g_chat_handler(otp::COMMANDS, 0, (const uint8_t *)body.data(), (int)body.size());
}
// A plugin's page, through the real receiver. Version 2 is the same with other drivers, as when the plugin sends it again.
static void fake_menu(const std::string &plugin, const std::string &title, int version) {
    using namespace menu_page;
    page p;
    p.title = title;
    auto add = [&](item_type type, const char *id, const char *text, uint8_t flags = 0, uint8_t style = ST_PLAIN) -> item & {
        item i;
        i.type = type, i.id = id, i.text = text, i.flags = flags, i.style = style;
        p.items.push_back(i);
        return p.items.back();
    };
    add(TEXT, "", "Give a driver a job", 0, ST_TITLE);
    add(TEXT, "", "They see it in their freight market, and the GPS goes to the pickup. 100% of the pay is yours to choose, %s and %n are just text.", 0, ST_DIM);
    item &from = add(SELECT, "from", "Pickup");
    for (int i = 0; i < 270; i++) from.options.push_back({"c" + std::to_string(i), i == 3 ? "Tucson, Arizona" : "City " + std::to_string(i) + ", Texas", "", "", false});
    from.value = "c3";
    item &to = add(SELECT, "to", "Destination", IF_SAME_LINE);
    to.hint = "Any city", to.options = {{"la", "Los Angeles", "", "", false}};
    item &pay = add(NUMBER, "pay", "Pay");
    pay.number = 500, pay.lo = 0, pay.hi = 5000, pay.step = 50;
    add(menu_page::INPUT, "note", "Note", IF_SAME_LINE | IF_LIVE).hint = "For the driver";
    add(BUTTON, "find", "Find loads", IF_SAME_LINE, ST_ACCENT);
    add(TOGGLE, "auto", "Give jobs by myself").number = 1;
    add(LINE, "", "");
    add(TEXT, "", "2 drivers are waiting", 0, ST_WARN);
    item &list = add(LIST, "drivers", "", IF_SEARCH);
    list.options = {{"1", version == 1 ? "Hauler_Jim" : "Hauler_Jim (again)", "Near Tucson, no job", "Send", false}, {"3", "night_owl", "To Phoenix, 120 km left", "Send", true}, {"4", "Ziggy", "", "", false}};
    for (int i = 0; i < 12; i++) list.options.push_back({"x" + std::to_string(i), "Driver " + std::to_string(i), "Somewhere", "Send", false});
    add(BUTTON, "all", "Take all jobs back", 0, ST_BAD);
    if (const char *wrong = check(p)) printf("FAIL the preview's page: %s\n", wrong);
    static std::map<std::string, uint32_t> mids;
    auto message = [&](const writer &w) {
        sender s;
        s.message = (uint16_t)mids[plugin];
        s.waiting.push_back(w.out);
        s.pump([&](std::string &&part) {
            uint8_t body[1300];
            int len = plugin_msg::write_body(body, sizeof body, plugin, 77, ++mids[plugin], &part);
            net::g_menu_handler(otp::MENU_MSG, body, len);
            return true;
        });
    };
    writer w, open;
    w.u8(MM_SHOW), w.u32(5), w.u32(version), write(w, p);
    message(w);
    open.u8(MM_OPEN), open.u32(5);
    if (version == 1) message(open);
}
static void type_key(const char *text, int frame) {  // one key per frame, from frame 10
    static ImGuiKey down = ImGuiKey_None;
    ImGuiIO &io = ImGui::GetIO();
    if (down != ImGuiKey_None) io.AddKeyEvent(down, false), down = ImGuiKey_None;
    int at = frame - 10;
    if (at < 0 || at >= (int)strlen(text)) return;
    if (text[at] == '\t') io.AddKeyEvent(down = ImGuiKey_Tab, true);
    else if (text[at] == '\v') io.AddKeyEvent(down = ImGuiKey_DownArrow, true);
    else io.AddInputCharacter((unsigned char)text[at]);
}

static bool save_png(const wchar_t *path, const uint8_t *bgra, UINT width, UINT height, UINT pitch) {
    IWICImagingFactory *factory = nullptr;
    IWICStream *stream = nullptr;
    IWICBitmapEncoder *encoder = nullptr;
    IWICBitmapFrameEncode *frame = nullptr;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
              SUCCEEDED(factory->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path, GENERIC_WRITE)) &&
              SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
              SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache)) && SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) &&
              SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->SetSize(width, height));
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    ok = ok && SUCCEEDED(frame->SetPixelFormat(&format)) && SUCCEEDED(frame->WritePixels(height, pitch, pitch * height, (BYTE *)bgra)) &&
         SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
    if (frame) frame->Release();
    if (encoder) encoder->Release();
    if (stream) stream->Release();
    if (factory) factory->Release();
    return ok;
}

// OT_PREVIEW_SIZES: the steps of that check, by frame
static bool g_sizes_ok = true;
static void check_sizes(int frame) {
    static ImGuiStyle first;
    const ImGuiStyle &now = ImGui::GetStyle();
    auto check = [](bool ok, const char *what) {
        printf("%s %s\n", ok ? "PASS" : "FAIL", what);
        g_sizes_ok &= ok;
    };
    if (frame == 15) first = now, ui_set_user_scale(0.6f);
    if (frame == 20) check(now.MouseCursorScale >= 1, "60 %: the mouse is visible"), ui_set_user_scale(2);
    if (frame == 25) check(now.MouseCursorScale >= 1, "200 %: the mouse is visible"), ui_set_user_scale(1);
    if (frame == 30)
        check(now.MouseCursorScale == first.MouseCursorScale && now.IndentSpacing == first.IndentSpacing && now.WindowPadding.x == first.WindowPadding.x &&
                  now.WindowMinSize.x == first.WindowMinSize.x && now.SeparatorTextPadding.x == first.SeparatorTextPadding.x && now.FontSizeBase == first.FontSizeBase,
              "back at 100 %: the same as before");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("usage: ui_preview <out.png> [page] [w h] [mx my] [connected]\n");
        return 1;
    }
    int page = argc > 2 ? atoi(argv[2]) : 0;
    int width = argc > 4 ? atoi(argv[3]) : 1920, height = argc > 4 ? atoi(argv[4]) : 1080;
    float mouse_x = argc > 6 ? (float)atof(argv[5]) : -1, mouse_y = argc > 6 ? (float)atof(argv[6]) : -1;
    g_connected = argc > 7 ? atoi(argv[7]) != 0 : true;
    float wheel = argc > 8 ? (float)atof(argv[8]) : 0;  // needs the mouse over the page
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    // data dir next to the exe's build folder
    char exe[MAX_PATH], dir[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    *strrchr(exe, '\\') = 0;
    snprintf(dir, sizeof dir, "%s\\..\\ui_preview\\", exe);
    CreateDirectoryA(dir, nullptr);
    char servers_json[MAX_PATH], source[MAX_PATH];
    snprintf(servers_json, sizeof servers_json, "%sservers.json", dir);
    if (GetFileAttributesA(servers_json) == INVALID_FILE_ATTRIBUTES) {
        ExpandEnvironmentStringsA("%LOCALAPPDATA%\\opentruck\\servers.json", source, MAX_PATH);
        CopyFileA(source, servers_json, TRUE);
    }

    ID3D11Device *device;
    ID3D11DeviceContext *context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)) &&
        FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context))) {
        printf("no D3D11 device\n");
        return 1;
    }
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *render_target, *staging;
    device->CreateTexture2D(&desc, nullptr, &render_target);
    desc.BindFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    device->CreateTexture2D(&desc, nullptr, &staging);
    ID3D11RenderTargetView *rtv;
    device->CreateRenderTargetView(render_target, nullptr, &rtv);

    // same setup as the host (host.cpp ui_setup)
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    char font[MAX_PATH];
    GetWindowsDirectoryA(font, MAX_PATH);
    strcat_s(font, "\\Fonts\\segoeui.ttf");
    if (!io.Fonts->AddFontFromFileTTF(font, 18.0f)) io.Fonts->AddFontDefault();
    ImGui::StyleColorsDark();
    ImGui_ImplDX11_Init(device, context);

    ot_host host = {sizeof host, OT_API_VERSION, log_line, dir, host_request_mode, host_chat_key};
    ui_init(&host);
    identity::init(&host);
    identity::link_account(false);
    if (getenv("OT_PREVIEW_CODE")) recovery_key::make();
    chat::init(&host);
    chat_ui_init();
    server_menu::init(&host);
    const uint32_t D = otp::NAME_RGB_DEFAULT;
    fake_chat(otp::CK_SERVER, 0, 0, "", "", 0xffffff, D, "Welcome to Airplane LAN! Be nice, drive safe.");
    fake_chat(otp::CK_PLAYER, 1, 0, "AirplaneGobrr", "Admin", 0xff4040, 0xffd0d0, "anyone heading to Phoenix?");
    fake_chat(otp::CK_PLAYER, 3, 0, "Hauler_Jim", "", 0xffffff, D, "yeah, leaving Tucson now with a reefer");
    fake_chat(otp::CK_PLAYER, 4, 0, "night_owl", "Trucker", 0x40c0ff, D,
              "careful on the I-10, there's a jam near the junction and it's raining hard there right now, slow down");
    fake_chat(otp::CK_PRIVATE, 1, 2, "AirplaneGobrr", "Admin", 0xff4040, 0xffd0d0, "wanna convoy?");
    fake_chat(otp::CK_PRIVATE, 2, 1, "Player2", "", 0xffffff, D, "sure, wait at the truck stop");
    fake_chat(otp::CK_SYSTEM, 0, 0, "", "", 0xffffff, D, "Unknown command /tp. /help lists the commands.");
    fake_chat(otp::CK_PLAYER, 7, 0, "Ziggy", "", 0xffffff, D, "\xc3\xa9t\xc3\xa9 \xe2\x82\xac 42 \xe2\x9c\x93");
    fake_commands();
    static const char *const sample_lines[] = {"[core] init (build preview)",
                                               "[core] cmd: net status",
                                               "[core] net: joined as #3, 2 remote(s)",
                                               "[core] cmd: spawnx",
                                               "[core] unknown command",
                                               "[core] cmd: help",
                                               "[core] commands (same as cmd.txt):",
                                               "  ping | pos | build | threads | info | local | config | config reload"};
    for (const char *line : sample_lines) console_push(line);  // sample lines for the Console page
    menu_debug_page(page >= 8 ? 0 : page);
    int extra = getenv("OT_PREVIEW_MENUS") ? atoi(getenv("OT_PREVIEW_MENUS")) : 0;  // more plugins with a page
    ot_state state = {};
    state.size = sizeof state;
    ot_ui_ctx ui_ctx = {};
    ui_ctx.imgui_ctx = ImGui::GetCurrentContext();
    ImGui::GetAllocatorFunctions((ImGuiMemAllocFunc *)&ui_ctx.alloc_fn, (ImGuiMemFreeFunc *)&ui_ctx.free_fn, &ui_ctx.alloc_user);
    ui_ctx.screen_w = (float)width;
    ui_ctx.screen_h = (float)height;
    ui_ctx.ui_open = page != 8;
    ui_ctx.ui_mode = page == 8 ? OT_UI_CLOSED : page == 9 ? OT_UI_CHAT : OT_UI_PANEL;

    std::string type = getenv("OT_PREVIEW_TYPE") ? getenv("OT_PREVIEW_TYPE") : "";
    for (size_t at; (at = type.find('\\')) != std::string::npos && at + 1 < type.size();) type.replace(at, 2, type[at + 1] == 'v' ? "\v" : "\t");
    const int frames = 40;  // ~3 s: the list loads and the first ping round finishes
    for (int i = 0; i < frames; i++) {
        state.frame++;
        state.time_s += 0.08;
        ui_frame(&state, run_cmd);
        server_menu::frame(&state);
        if (page == 10 && i == 2) {
            for (int k = 0; k < extra; k++) fake_menu("extra" + std::to_string(k), "Another plugin " + std::to_string(k), 1);
            fake_menu("dispatcher", "Dispatcher", 1);
        }
        if (page == 10 && i == 30) fake_menu("dispatcher", "Dispatcher", 2);
        io.DisplaySize = ImVec2((float)width, (float)height);
        io.DeltaTime = 0.08f;
        io.AddMousePosEvent(mouse_x, mouse_y);
        if (getenv("OT_PREVIEW_CLICK") && (i == 8 || i == 9)) io.AddMouseButtonEvent(0, i == 8);
        if (i == 10 && wheel) io.AddMouseWheelEvent(0, -wheel);
        if (!type.empty()) type_key(type.c_str(), i);
        ImGui_ImplDX11_NewFrame();
        ImGui::NewFrame();
        // a stand-in for the game behind the panel
        ImDrawList *background = ImGui::GetBackgroundDrawList();
        background->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2((float)width, (float)height), IM_COL32(90, 120, 150, 255),
                                            IM_COL32(110, 130, 150, 255), IM_COL32(60, 60, 55, 255), IM_COL32(50, 50, 45, 255));
        ui_draw(&ui_ctx);
        ImGui::Render();
        float clear[4] = {0, 0, 0, 1};
        context->ClearRenderTargetView(rtv, clear);
        context->OMSetRenderTargets(1, &rtv, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        if (getenv("OT_PREVIEW_SIZES")) check_sizes(i);
        Sleep(80);
    }

    context->CopyResource(staging, render_target);
    D3D11_MAPPED_SUBRESOURCE mapped;
    context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    uint8_t *pixels = (uint8_t *)malloc((size_t)mapped.RowPitch * height);
    memcpy(pixels, mapped.pData, (size_t)mapped.RowPitch * height);
    context->Unmap(staging, 0);
    for (int y = 0; y < height; y++) {  // RGBA -> BGRA
        for (int x = 0; x < width; x++) {
            uint8_t *pixel = pixels + (size_t)y * mapped.RowPitch + x * 4;
            uint8_t red = pixel[0];
            pixel[0] = pixel[2];
            pixel[2] = red;
        }
    }
    wchar_t out[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, out, MAX_PATH);
    bool ok = save_png(out, pixels, width, height, mapped.RowPitch);
    printf("[preview] %s %s\n", ok ? "wrote" : "FAILED to write", argv[1]);

    ui_shutdown();
    ImGui_ImplDX11_Shutdown();
    ImGui::DestroyContext();
    return ok && g_sizes_ok ? 0 : 1;
}

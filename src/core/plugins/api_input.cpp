// ot.input for client plugins (permission "input", docs/18 "Client input API"): a plugin can hold the keyboard and mouse
// the way chat does. It borrows the host's OT_UI_CHAT input blocking (the game gets nothing, the cursor shows; chat_ui
// draws as closed meanwhile) and gets only a fixed set of keys (KEYS below: no letters for typing, so it can't log text).
// Esc and F2 always end a capture: that check runs here, not in the plugin. One plugin at a time.
//
// Threads: the render-thread callback (draw_capture) reads ImGui's key state and queues events; input_frame (game thread)
// hands them to the plugin. The game thread publishes the capture (owner, label) with a ui_shared snapshot; the render
// thread publishes the held keys, cursor and UI mode back the same way.
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "imgui.h"
#include "plugins_internal.h"
#include "../net/net.h"

namespace cplug {
namespace {
struct key_def {
    const char *name;
    ImGuiKey key, alt;  // ImGuiKey_None for the mouse rows (handled by index)
};
const key_def KEYS[] = {
    {"Q", ImGuiKey_Q}, {"E", ImGuiKey_E}, {"R", ImGuiKey_R}, {"F", ImGuiKey_F}, {"G", ImGuiKey_G}, {"T", ImGuiKey_T},
    {"X", ImGuiKey_X}, {"Z", ImGuiKey_Z}, {"C", ImGuiKey_C}, {"V", ImGuiKey_V}, {"1", ImGuiKey_1}, {"2", ImGuiKey_2},
    {"3", ImGuiKey_3}, {"4", ImGuiKey_4}, {"5", ImGuiKey_5}, {"6", ImGuiKey_6}, {"7", ImGuiKey_7}, {"8", ImGuiKey_8},
    {"9", ImGuiKey_9}, {"Enter", ImGuiKey_Enter, ImGuiKey_KeypadEnter}, {"Space", ImGuiKey_Space}, {"Tab", ImGuiKey_Tab},
    {"Backspace", ImGuiKey_Backspace}, {"Delete", ImGuiKey_Delete}, {"Up", ImGuiKey_UpArrow}, {"Down", ImGuiKey_DownArrow},
    {"Left", ImGuiKey_LeftArrow}, {"Right", ImGuiKey_RightArrow}, {"PageUp", ImGuiKey_PageUp}, {"PageDown", ImGuiKey_PageDown},
    {"Home", ImGuiKey_Home}, {"End", ImGuiKey_End},
    {"WheelUp"}, {"WheelDown"}, {"MouseLeft"}, {"MouseRight"},
};
constexpr int KEY_COUNT = sizeof KEYS / sizeof *KEYS;
constexpr int K_WHEEL_UP = KEY_COUNT - 4, K_WHEEL_DOWN = KEY_COUNT - 3, K_MOUSE_LEFT = KEY_COUNT - 2, K_MOUSE_RIGHT = KEY_COUNT - 1;
static_assert(KEY_COUNT <= 64, "held keys are a u64 mask");
const char *const END_NAMES[] = {"esc", "f2", "plugin", "paused", "left", "refused"};
enum end_why { END_ESC, END_F2, END_PLUGIN, END_PAUSED, END_LEFT, END_REFUSED };

// game thread -> render thread
struct capture_view {
    bool active;
    uint32_t serial;  // +1 per capture: events of an older one are dropped
    char text[160];   // "<plugin name>: <label>"
};
ui_shared<capture_view> g_view;
// render thread -> game thread
struct live_view {
    uint32_t serial;
    int mode;         // ui_mode() this frame
    uint64_t held;    // bit per KEYS index
    float cursor[2];  // -1..1, +y up
};
ui_shared<live_view> g_live;

struct event {
    uint32_t serial;
    int8_t key;       // KEYS index, -1 = the capture ended (why)
    bool down;
    uint8_t mods;     // 1 shift, 2 ctrl, 4 alt
    uint8_t why;
};
SRWLOCK g_queue_lock = SRWLOCK_INIT;
std::vector<event> g_queue;  // under g_queue_lock
void post(const event &e) {
    AcquireSRWLockExclusive(&g_queue_lock);
    if (g_queue.size() < 256) g_queue.push_back(e);
    ReleaseSRWLockExclusive(&g_queue_lock);
}

// game thread state
std::string g_owner;  // plugin id, "" = nobody holds the input
uint32_t g_serial;
int g_mode_now = OT_UI_CLOSED;
bool g_paused;

void publish(const char *text) {
    capture_view v = {};
    v.active = !g_owner.empty();
    v.serial = g_serial;
    snprintf(v.text, sizeof v.text, "%s", text);
    g_view.publish(v);
    ui_set_plugin_capture(v.active);
}
// Ends the current capture: onCaptureEnd(why) for its owner; asks for the UI to close unless the player left it already.
void end_capture(end_why why) {
    if (g_owner.empty()) return;
    std::string owner = g_owner;
    g_owner.clear();
    publish("");
    if (why == END_PLUGIN || why == END_PAUSED || why == END_LEFT) ui_request_mode(OT_UI_CLOSED);
    if (plugin *p = running_plugin(owner))
        runtime_fire(*p, EV_CAPTURE_END, [&](lua_State *T) {
            lua_pushstring(T, END_NAMES[why]);
            return 1;
        });
}

// ---- render thread ----
void draw_capture(const ot_ui_ctx *ui) {
    static uint32_t serial, ended;
    static bool seen_chat;
    static ULONGLONG started;
    capture_view view;
    if (!g_view.read(&view) || !view.active) {
        seen_chat = false;
        live_view idle = {0, ui_mode(ui), 0, {0, 0}};
        g_live.publish(idle);
        return;
    }
    int mode = ui_mode(ui);
    if (view.serial != serial) {
        serial = view.serial;
        seen_chat = false;
        started = GetTickCount64();
    }
    live_view live = {serial, mode, 0, {0, 0}};
    if (ended == serial) {
        g_live.publish(live);
        return;
    }
    if (mode != OT_UI_CHAT) {
        if (seen_chat) {  // the player left it: F2 opens the panel; anything else closed it
            ended = serial;
            post({serial, -1, false, 0, (uint8_t)(mode == OT_UI_PANEL ? END_F2 : END_ESC)});
        } else if (GetTickCount64() - started > 1500) {  // the host never switched (older host, overlay off)
            ended = serial;
            post({serial, -1, false, 0, (uint8_t)END_REFUSED});
        }
        g_live.publish(live);
        return;
    }
    seen_chat = true;
    ImGuiIO &io = ImGui::GetIO();
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        ended = serial;
        post({serial, -1, false, 0, (uint8_t)END_ESC});
        ui_request_mode(OT_UI_CLOSED);
        g_live.publish(live);
        return;
    }
    uint8_t mods = (io.KeyShift ? 1 : 0) | (io.KeyCtrl ? 2 : 0) | (io.KeyAlt ? 4 : 0);
    for (int i = 0; i < K_WHEEL_UP; i++) {
        const key_def &k = KEYS[i];
        bool pressed = ImGui::IsKeyPressed(k.key, false) || (k.alt != ImGuiKey_None && ImGui::IsKeyPressed(k.alt, false));
        bool released = ImGui::IsKeyReleased(k.key) || (k.alt != ImGuiKey_None && ImGui::IsKeyReleased(k.alt));
        if (pressed) post({serial, (int8_t)i, true, mods});
        if (released) post({serial, (int8_t)i, false, mods});
        if (ImGui::IsKeyDown(k.key) || (k.alt != ImGuiKey_None && ImGui::IsKeyDown(k.alt))) live.held |= 1ull << i;
    }
    if (io.MouseWheel > 0) post({serial, (int8_t)K_WHEEL_UP, true, mods});
    if (io.MouseWheel < 0) post({serial, (int8_t)K_WHEEL_DOWN, true, mods});
    for (int button = 0; button < 2; button++) {
        int8_t key = (int8_t)(button ? K_MOUSE_RIGHT : K_MOUSE_LEFT);
        if (ImGui::IsMouseClicked(button)) post({serial, key, true, mods});
        if (ImGui::IsMouseReleased(button)) post({serial, key, false, mods});
        if (ImGui::IsMouseDown(button)) live.held |= 1ull << key;
    }
    if (ui->screen_w > 0 && ui->screen_h > 0) {
        live.cursor[0] = io.MousePos.x / ui->screen_w * 2 - 1;
        live.cursor[1] = 1 - io.MousePos.y / ui->screen_h * 2;
    }
    g_live.publish(live);

    // the strip: who holds the input and how to get out
    float s = ui_scale();
    ImGui::SetNextWindowPos(ImVec2(ui->screen_w * 0.5f, 12 * s), ImGuiCond_Always, ImVec2(0.5f, 0));
    ImGui::SetNextWindowBgAlpha(0.85f);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs |
                             ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_AlwaysAutoResize;
    ImGui::PushFont(ui_font().semibold, 17);
    if (ImGui::Begin("##ot_plugin_capture", nullptr, flags)) {
        ImGui::PushStyleColor(ImGuiCol_Text, ui_col::TEXT);
        ImGui::TextUnformatted(view.text);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ui_col::DIM);
        ImGui::TextUnformatted("   Esc: exit");
        ImGui::PopStyleColor();
    }
    ImGui::End();
    ImGui::PopFont();
}

// ---- the API ----
int key_index(lua_State *L, int arg) {
    const char *name = luaL_checkstring(L, arg);
    for (int i = 0; i < KEY_COUNT; i++)
        if (!strcmp(KEYS[i].name, name)) return i;
    luaL_argerror(L, arg, "not a Key (see the Key type)");
    return -1;
}
int l_capture(lua_State *L) {  // capture(on, label?) -> (boolean, string?)
    luaL_checktype(L, 1, LUA_TBOOLEAN);
    bool on = lua_toboolean(L, 1) != 0;
    size_t len = 0;
    const char *label = luaL_optlstring(L, 2, "", &len);
    plugin &p = *plugin_of(L);
    if (!on) {
        if (g_owner == p.id) end_capture(END_PLUGIN);
        lua_pushboolean(L, 1);
        return 1;
    }
    const char *err = nullptr;
    if (!net::my_id()) err = "not joined";
    else if (g_paused) err = "the game is paused";
    else if (!g_owner.empty() && g_owner != p.id) err = "another plugin holds the input";
    // Chat mode is fine: it is the blocking a capture uses, and right after `/place` in chat the mode we last saw is often
    // still chat (Enter closes it a frame or two before the server's answer arrives). Only the F2 panel refuses.
    else if (g_owner.empty() && g_mode_now == OT_UI_PANEL) err = "the F2 menu is open";
    else if (g_owner.empty() && !ui_request_mode(OT_UI_CHAT)) err = "this game has an older opentruck plugin DLL (no input modes)";
    if (err) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, err);
        return 2;
    }
    std::string text = p.name + (len ? ": " + clean(label, len, 100) : "");
    if (g_owner.empty()) {
        g_owner = p.id;
        g_serial++;
        g_host->log("[plugin %s] holds the input (%s)", p.id.c_str(), text.c_str());
    }
    publish(text.c_str());  // same owner: a new label
    lua_pushboolean(L, 1);
    return 1;
}
int l_capturing(lua_State *L) {
    lua_pushboolean(L, g_owner == plugin_of(L)->id);
    return 1;
}
int l_down(lua_State *L) {
    int key = key_index(L, 1);
    live_view live;
    bool held = g_owner == plugin_of(L)->id && g_live.read(&live) && live.serial == g_serial && ((live.held >> key) & 1);
    lua_pushboolean(L, held);
    return 1;
}
const binding BINDINGS[] = {
    {"input", "capture", l_capture},
    {"input", "capturing", l_capturing},
    {"input", "down", l_down},
};
}  // namespace

const binding_list INPUT_BINDINGS = {BINDINGS, sizeof BINDINGS / sizeof *BINDINGS};

void input_init() { ui_register(draw_capture); }
void input_shutdown() {
    if (!g_owner.empty()) {  // a core reload: give the input back (the plugin's onUnload already ran)
        g_owner.clear();
        publish("");
        ui_request_mode(OT_UI_CLOSED);
    }
    ui_unregister(draw_capture);
}

void input_frame(const ot_state *s) {
    g_paused = s->paused != 0;
    live_view live;
    if (g_live.read(&live)) g_mode_now = live.mode;
    std::vector<event> events;
    AcquireSRWLockExclusive(&g_queue_lock);
    events.swap(g_queue);
    ReleaseSRWLockExclusive(&g_queue_lock);
    if (g_owner.empty()) return;
    if (!net::my_id()) return end_capture(END_LEFT);
    if (g_paused) return end_capture(END_PAUSED);
    for (auto &e : events) {
        if (e.serial != g_serial || g_owner.empty()) continue;
        if (e.key < 0) {
            end_capture((end_why)e.why);
            continue;
        }
        plugin *p = running_plugin(g_owner);
        if (!p) continue;
        runtime_fire(*p, EV_KEY, [&](lua_State *T) {
            lua_pushstring(T, KEYS[e.key].name);
            lua_pushboolean(T, e.down);
            lua_createtable(T, 0, 3);
            lua_pushboolean(T, e.mods & 1);
            lua_setfield(T, -2, "shift");
            lua_pushboolean(T, (e.mods & 2) != 0);
            lua_setfield(T, -2, "ctrl");
            lua_pushboolean(T, (e.mods & 4) != 0);
            lua_setfield(T, -2, "alt");
            return 3;
        });
    }
}

void input_plugin_gone(const plugin &p) {
    if (g_owner != p.id) return;
    g_owner.clear();  // no onCaptureEnd: the plugin is gone
    publish("");
    ui_request_mode(OT_UI_CLOSED);
}

bool input_cursor(const plugin &p, float *sx, float *sy) {
    live_view live;
    if (g_owner != p.id || !g_live.read(&live) || live.serial != g_serial) return false;
    *sx = live.cursor[0];
    *sy = live.cursor[1];
    return true;
}
}  // namespace cplug

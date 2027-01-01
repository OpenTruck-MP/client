// Text chat, game-thread side (docs/04 "Chat"). See chat.h.
#include "chat.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

#include "net.h"
#include "../ui/ui.h"
#include "shared/otp.h"

namespace chat {

static const ot_host *g_host;
static SRWLOCK g_lock = SRWLOCK_INIT;  // g_history + g_seq (read from the render thread)
static history g_history;
static unsigned g_seq;
static double g_now;
static int g_key = 'Y';
static int g_key_sent = -1;            // last value given to the host

// Outgoing lines, resent until CHAT_ACK: at once, then after 0.5, 1, 2, 4 s; dropped (with a note) after 5 tries.
struct pending {
    uint32_t cid;
    uint8_t len;
    char text[otp::MAX_CHAT];
    double next;
    int tries;
};
static pending g_pending[8];
static int g_pending_count;
static uint32_t g_last_cid;
static uint32_t g_seen[64];            // recent server line ids (every CHAT_MSG comes twice)
static int g_seen_next;

static void add(const line &item) {
    AcquireSRWLockExclusive(&g_lock);
    if (g_history.count == KEEP) memmove(g_history.lines, g_history.lines + 1, (KEEP - 1) * sizeof(line));
    else g_history.count++;
    g_history.lines[g_history.count - 1] = item;
    g_seq++;
    ReleaseSRWLockExclusive(&g_lock);
}
static void add_note(uint8_t kind, const char *text) {
    line item = {};
    item.at_ms = GetTickCount64();
    item.kind = kind;
    item.name_rgb = otp::NAME_RGB_DEFAULT;
    snprintf(item.text, sizeof item.text, "%s", text);
    add(item);
}

void note(const char *text) { add_note(LOCAL, text); }

bool read(history *out, unsigned *seq) {
    AcquireSRWLockShared(&g_lock);
    bool changed = g_seq != *seq;
    if (changed) {
        *out = g_history;
        *seq = g_seq;
    }
    ReleaseSRWLockShared(&g_lock);
    return changed;
}

// ---- net ----
static void copy_text(char *out, size_t out_size, const uint8_t *data, int len) {
    size_t n = (size_t)len < out_size - 1 ? (size_t)len : out_size - 1;
    memcpy(out, data, n);
    out[n] = 0;
}

static chat_complete::receiver g_commands;                  // game thread
static uint16_t g_commands_as;                              // our id when they came, 0 = none
static chat_complete::command_list g_shown_commands;        // these three: g_lock
static std::vector<chat_complete::named_player> g_players;
static unsigned g_commands_seq = 1;

static void share_commands() {
    AcquireSRWLockExclusive(&g_lock);
    g_shown_commands = g_commands.now;
    g_commands_seq++;
    ReleaseSRWLockExclusive(&g_lock);
}
bool read_commands(chat_complete::command_list *commands, std::vector<chat_complete::named_player> *players, unsigned *seq) {
    AcquireSRWLockShared(&g_lock);
    bool changed = g_commands_seq != *seq;
    if (changed) {
        *commands = g_shown_commands;
        *players = g_players;
        *seq = g_commands_seq;
    }
    ReleaseSRWLockShared(&g_lock);
    return changed;
}
static void commands_frame() {
    if (g_commands_as && net::my_id() != g_commands_as) {  // another server, or none
        g_commands.clear();
        g_commands_as = 0;
        share_commands();
    }
    static double s_next;
    if (g_now < s_next && s_next - g_now < 1) return;
    s_next = g_now + 0.5;
    uint16_t ids[256];
    int count = net::remotes(ids, 256);
    std::vector<chat_complete::named_player> players;
    for (int i = 0; i < count; i++) players.push_back({net::remote_name(ids[i]), ids[i]});
    if (players == g_players) return;  // only this thread writes it
    AcquireSRWLockExclusive(&g_lock);
    g_players = players;
    g_commands_seq++;
    ReleaseSRWLockExclusive(&g_lock);
}

static void on_net(uint8_t type, uint16_t about, const uint8_t *body, int body_len) {
    if (type == otp::SERVER_TEXT) {  // net.cpp checked the length
        char text[otp::MAX_SERVER_TEXT + 1];
        copy_text(text, sizeof text, body + 1, body[0]);
        add_note(SYSTEM, text);
        return;
    }
    if (type == otp::CHAT_ACK) {
        uint32_t cid;
        if (body_len < 4) return;
        memcpy(&cid, body, 4);
        for (int i = 0; i < g_pending_count; i++)
            if (g_pending[i].cid == cid) {
                g_pending[i] = g_pending[--g_pending_count];
                break;
            }
        return;
    }
    if (type == otp::COMMANDS) {
        if (g_commands.take(body, body_len)) {
            g_commands_as = net::my_id();
            share_commands();
        }
        return;
    }
    otp::chat_msg_body head;
    if (body_len < (int)sizeof head) return;
    memcpy(&head, body, sizeof head);
    if (body_len < (int)sizeof head + head.name_len + head.role_len + head.text_len || !head.text_len) return;
    for (uint32_t mid : g_seen)
        if (mid == head.mid) return;
    g_seen[g_seen_next++ % 64] = head.mid;
    const uint8_t *p = body + sizeof head;
    line item = {};
    item.at_ms = GetTickCount64();
    item.kind = head.kind <= otp::CK_PRIVATE ? head.kind : SYSTEM;
    item.from = about;
    item.role_rgb = head.role_rgb;
    item.name_rgb = head.name_rgb;
    copy_text(item.name, sizeof item.name, p, head.name_len);
    copy_text(item.role, sizeof item.role, p + head.name_len, head.role_len);
    copy_text(item.text, sizeof item.text, p + head.name_len + head.role_len, head.text_len);
    // Strip control characters a server might still send (the overlay would draw them as boxes).
    for (char *c = item.text; *c; c++)
        if ((uint8_t)*c < 0x20) *c = ' ';
    if (item.kind == PRIVATE) {
        item.outgoing = about == net::my_id() && head.to != about;
        snprintf(item.peer, sizeof item.peer, "%s", item.outgoing ? net::remote_name(head.to) : item.name);
    }
    add(item);
    if (item.kind == PLAYER || item.kind == PRIVATE)
        g_host->log("[chat] %s%s%s%s%s: %s", item.role[0] ? "[" : "", item.role, item.role[0] ? "] " : "",
                    item.kind == PRIVATE ? (item.outgoing ? "(pm to) " : "(pm) ") : "", item.outgoing ? item.peer : item.name,
                    item.text);
    else
        g_host->log("[chat] %s%s", item.kind == SERVER ? "[server] " : "", item.text);
}

static void send_pending(pending &item) {
    uint8_t body[sizeof(otp::chat_send_body) + otp::MAX_CHAT];
    otp::chat_send_body head = {item.cid, item.len};
    memcpy(body, &head, sizeof head);
    memcpy(body + sizeof head, item.text, item.len);
    net::send_chat(body, (int)sizeof head + item.len);
    item.tries++;
    item.next = g_now + 0.5 * (1 << (item.tries - 1));
}

static void say(const char *text) {
    while (*text == ' ') text++;
    size_t len = strlen(text);
    while (len && text[len - 1] == ' ') len--;
    if (!len) return;
    if (!net::my_id()) {
        add_note(LOCAL, "Not connected to a server.");
        return;
    }
    if (g_pending_count == (int)(sizeof g_pending / sizeof g_pending[0])) {
        add_note(LOCAL, "Still sending your last lines; try again in a moment.");
        return;
    }
    if (len > (size_t)otp::MAX_CHAT) {  // cut at a UTF-8 character boundary
        len = otp::MAX_CHAT;
        while (len && ((uint8_t)text[len] & 0xc0) == 0x80) len--;
    }
    // cid: rises across core reloads (the host clock keeps running) and the server drops anything not newer.
    uint32_t cid = (uint32_t)(g_now * 1000.0);
    if (otp::seq_diff(cid, g_last_cid) <= 0) cid = g_last_cid + 1;
    g_last_cid = cid;
    pending &item = g_pending[g_pending_count++];
    item = {cid, (uint8_t)len};
    memcpy(item.text, text, len);
    send_pending(item);
}

// ---- key ----
static int parse_key(const char *name) {
    if (!_stricmp(name, "off") || !strcmp(name, "0") || !*name) return 0;
    if ((name[0] == 'F' || name[0] == 'f') && isdigit((uint8_t)name[1])) {
        int n = atoi(name + 1);
        return n >= 1 && n <= 12 && n != 2 ? VK_F1 + n - 1 : -1;  // F2 is the panel
    }
    if (!name[1] && isalnum((uint8_t)name[0])) return toupper((uint8_t)name[0]);
    if (!_stricmp(name, "enter")) return VK_RETURN;
    return -1;
}
int key() { return g_key; }
const char *key_name() {
    static char name[8];
    if (!g_key) return "off";
    if (g_key >= VK_F1 && g_key <= VK_F12) snprintf(name, sizeof name, "F%d", g_key - VK_F1 + 1);
    else if (g_key == VK_RETURN) snprintf(name, sizeof name, "Enter");
    else snprintf(name, sizeof name, "%c", (char)g_key);
    return name;
}

// ---- lifecycle ----
void init(const ot_host *host) {
    g_host = host;
    char value[16];
    if (ui_config_read("chat_key", value, sizeof value)) {
        int vk = parse_key(value);
        if (vk >= 0) g_key = vk;
    }
    g_key_sent = -1;
    net::set_chat_handler(on_net);
}

void shutdown() {
    net::set_chat_handler(nullptr);
    ui_set_chat_key(0);  // the next core sets it again
}

void frame(const ot_state *s) {
    g_now = s->time_s;
    commands_frame();
    for (int i = 0; i < g_pending_count; i++) {
        pending &item = g_pending[i];
        if (g_now < item.next) continue;
        if (item.tries >= 5 || !net::my_id()) {
            char note[260];
            snprintf(note, sizeof note, "Not delivered: %.*s", (int)item.len, item.text);
            add_note(LOCAL, note);
            g_pending[i--] = g_pending[--g_pending_count];
            continue;
        }
        send_pending(item);
    }
    // The key only opens chat while joined and driving; elsewhere the game's own text boxes need that letter. (The host also
    // ignores it while paused or when no telemetry frames run, e.g. the main menu.)
    int want = net::my_id() && !s->paused ? g_key : 0;
    if (want != g_key_sent && ui_set_chat_key(want)) g_key_sent = want;
}

void command(const char *args) {
    while (*args == ' ') args++;
    if (!strncmp(args, "say ", 4)) {
        say(args + 4);
    } else if (!strcmp(args, "clear")) {
        AcquireSRWLockExclusive(&g_lock);
        g_history.count = 0;
        g_seq++;
        ReleaseSRWLockExclusive(&g_lock);
    } else if (!strncmp(args, "key", 3) && (args[3] == 0 || args[3] == ' ')) {
        const char *name = args + 3;
        while (*name == ' ') name++;
        if (*name) {
            int vk = parse_key(name);
            if (vk < 0) {
                g_host->log("[chat] key: a letter, a digit, F1/F3..F12, enter or off");
                return;
            }
            g_key = vk;
            g_key_sent = -1;
            ui_config_write("chat_key", key_name());
        }
        g_host->log("[chat] open key: %s", key_name());
    } else if (!*args) {
        g_host->log("[chat] %d lines, %d unsent, key %s, %s", g_history.count, g_pending_count, key_name(),
                    net::my_id() ? "joined" : "not joined");
    } else {
        say(args);  // `chat <text>`
    }
}

}  // namespace chat

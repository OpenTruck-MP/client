// Text chat (docs/04 "Chat", docs/14 "Chat"): the game-thread side. Sends CHAT_SEND (resent until CHAT_ACK), keeps the last
// CHAT_KEEP lines (CHAT_MSG + SERVER_TEXT) for ui/chat_ui.cpp, and switches the host's chat key on while joined and driving.
#pragma once
#include <stdint.h>
#include "../../common/ot_api.h"
#include "../ui/chat_complete.h"

namespace chat {

constexpr int KEEP = 50;
enum line_kind : uint8_t { PLAYER = 0, SERVER = 1, SYSTEM = 2, PRIVATE = 3, LOCAL = 4 /* our own notes: not sent */ };
struct line {
    uint64_t at_ms;             // GetTickCount64() when it arrived (fading)
    uint8_t kind;               // line_kind
    bool outgoing;              // PRIVATE that we sent (peer = recipient), else peer = sender
    uint16_t from;
    uint32_t role_rgb, name_rgb;  // 0xRRGGBB; name_rgb otp::NAME_RGB_DEFAULT = default
    char name[33], role[25], peer[33];
    char text[201];
};
struct history {
    int count;                  // lines[0..count), oldest first
    line lines[KEEP];
};

void init(const ot_host *host);      // ot_core_init: net handler, config chat_key
void shutdown();
void frame(const ot_state *s);       // every ot_core_frame: resends, chat key on/off
void command(const char *args);      // `chat <text>` | `chat say <text>` | `chat clear` | `chat key <key|off>` | `chat`
void note(const char *text);         // a LOCAL line (ours, not sent), e.g. why a command was refused. Game thread.
// Render thread: copy the history when it changed since *seq (returns false = unchanged, *out untouched).
bool read(history *out, unsigned *seq);
// Render thread: what can be typed after a / (from the server) and who is online, when it changed since *seq.
bool read_commands(chat_complete::command_list *commands, std::vector<chat_complete::named_player> *players, unsigned *seq);
int key();                           // the chat open key (VK), 0 = off
const char *key_name();              // e.g. "Y"

}  // namespace chat

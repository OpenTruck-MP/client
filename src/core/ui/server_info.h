// What a server says about itself after its name in INFO (docs/04 "Server list"), and the browser's filters. No game or window code in
// here, so test/servers_selftest.cpp can check it.
#pragma once
#include <stdint.h>
#include <string.h>
#include "../../../shared/games.h"
#include "../../../shared/otp.h"

namespace servers {

struct server_info {
    uint8_t game;   // games::id_t, ATS when it doesn't say
    uint8_t flags;  // otp::info_flags
    uint8_t mode;   // otp::server_mode
    bool old;       // no secure login (shared/secure.h): an old server
    char desc[otp::MAX_DESCRIPTION + 1];
};

// Length of the good UTF-8 letter at `at`, 0 = bad or a control character
inline int letter_len(const uint8_t *at, const uint8_t *end) {
    if (*at < 0x80) return *at >= ' ' && *at != 0x7f;
    int len = *at >= 0xc2 && *at < 0xe0 ? 2 : *at >= 0xe0 && *at < 0xf0 ? 3 : *at >= 0xf0 && *at < 0xf5 ? 4 : 0;
    if (!len || end - at < len) return 0;
    for (int i = 1; i < len; i++)
        if ((at[i] & 0xc0) != 0x80) return 0;
    return len;
}

// `at` = right after the name. Older servers stop somewhere on the way, the rest stays 0.
inline server_info read_info(const uint8_t *at, int len) {
    server_info out = {};
    out.old = true;
    out.game = len > 0 ? at[0] : (uint8_t)games::ATS;
    if (len < 4) return out;
    out.flags = at[1];
    out.mode = at[2] <= otp::SM_ROLEPLAY ? at[2] : (uint8_t)otp::SM_NONE;
    int desc_len = at[3], n = 0;
    if (desc_len > otp::MAX_DESCRIPTION || desc_len > len - 4) return out;
    uint32_t more = 0;
    if (len - 4 - desc_len >= (int)sizeof more) memcpy(&more, at + 4 + desc_len, sizeof more);
    out.old = !(more & otp::IM_SECURE);
    for (const uint8_t *p = at + 4, *end = p + desc_len; p < end;) {
        int letter = letter_len(p, end);
        if (!letter) {
            p++;
            continue;
        }
        memcpy(out.desc + n, p, letter);
        n += letter;
        p += letter;
    }
    return out;
}

inline const char *mode_name(uint8_t mode) {
    static const char *const NAMES[] = {"", "Free roam", "Convoy", "Company", "Roleplay"};
    return NAMES[mode <= otp::SM_ROLEPLAY ? mode : 0];
}

struct filter {
    char text[48];      // in the name, description or region
    uint8_t mode;       // otp::server_mode, 0 = any
    bool with_players;
    bool can_join;      // online, our game and version, not full, and we have its password

    bool on() const { return text[0] || mode || with_players || can_join; }
    static bool holds(const char *where, const char *what) {  // any case (a-z)
        auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; };
        for (; *where; where++) {
            int i = 0;
            while (what[i] && lower(where[i]) == lower(what[i])) i++;
            if (!what[i]) return true;
        }
        return !*what;
    }
};

}  // namespace servers

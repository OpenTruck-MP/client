// The label of the zone we're in (ZONE_LABEL, docs/04 "Host zones"): what to show on the screen, and when. No game code in here, so
// test/zones_selftest.cpp can check it.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../../shared/otp.h"

struct zone_label_state {
    static constexpr double AGAIN = 30;  // seconds: driving in and out on the edge isn't shown every time
    char shown[otp::MAX_ZONE_LABEL + 48] = "";  // the last one on the screen

    // True = show `shown` now. The server repeats what it said, a broken one is ignored.
    bool take(const uint8_t *body, int len, double now) {
        otp::zone_label_head head;
        if (len < (int)sizeof head) return false;
        memcpy(&head, body, sizeof head);
        if (head.len > otp::MAX_ZONE_LABEL || len < (int)sizeof head + head.len) return false;
        char text[otp::MAX_ZONE_LABEL + 1] = "", line[sizeof shown] = "";
        for (int i = 0; i < head.len; i++) {
            uint8_t c = body[sizeof head + i];
            text[i] = c < ' ' || c == 127 ? ' ' : (char)c;
        }
        if (text[0]) {
            int n = snprintf(line, sizeof line, "%s", text);
            if (head.limit_kmh >= 20 && head.limit_kmh <= 200) n += snprintf(line + n, sizeof line - n, ", %d km/h (%.0f mph)", head.limit_kmh, head.limit_kmh / 1.609344);
            if (head.flags & otp::ZF_GHOST) snprintf(line + n, sizeof line - n, ", no collisions");
        }
        if (!strcmp(line, in_)) return false;
        strcpy(in_, line);
        if (!line[0] || (!strcmp(line, shown) && now - shown_at_ < AGAIN)) return false;
        strcpy(shown, line);
        shown_at_ = now;
        return true;
    }
    void clear() { in_[0] = shown[0] = 0; }  // another server, or none

private:
    char in_[sizeof shown] = "";  // where we are now
    double shown_at_ = 0;
};

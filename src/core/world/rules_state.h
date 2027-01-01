// What the server's RULES say right now (docs/04 "Rules"). No game code in here, so test/rules_selftest.cpp can check it.
#pragma once
#include <stdint.h>
#include <string.h>
#include "../../../shared/otp.h"

struct rules_state {
    static constexpr int COUNT = otp::RULE_GAME_JOBS + 1, PLAYER = -1;  // PLAYER: up to the player
    static constexpr double KEEP = 20, FIRST = 7;  // seconds; the server repeats the list every 5
    int value[COUNT] = {PLAYER, PLAYER, PLAYER, PLAYER, PLAYER, PLAYER, PLAYER, PLAYER};      // by otp::rule_id
    double heard = 0;
    uint16_t id = 0;  // our player id, 0 = not joined

    static bool ok(int rule, int v) {
        if (rule == otp::RULE_SPEED_LIMIT) return v == 0 || (v >= 20 && v <= 200);
        if (rule == otp::RULE_ZONE_LIMIT) return v >= 20 && v <= 200;
        return v <= (rule == otp::RULE_TRAFFIC_DENSITY ? 10 : 1);
    }
    // The limit of a zone comes and goes while driving, so it isn't one of the server's rules here
    bool any() const {
        for (int i = 0; i < COUNT; i++)
            if (i != otp::RULE_ZONE_LIMIT && value[i] != PLAYER) return true;
        return false;
    }
    bool clear() {  // true = something changed
        bool had = any();
        for (int &v : value) v = PLAYER;
        return had;
    }
    // RULES: the whole list. A broken one is ignored, a rule we don't know or with a bad value is skipped.
    bool take(const uint8_t *body, int len, double now) {
        if (len < 1 || len < 1 + body[0] * (int)sizeof(otp::rule_entry)) return false;
        int next[COUNT] = {PLAYER, PLAYER, PLAYER, PLAYER, PLAYER, PLAYER, PLAYER, PLAYER};
        for (int i = 0; i < body[0]; i++) {
            otp::rule_entry entry;
            memcpy(&entry, body + 1 + i * sizeof entry, sizeof entry);
            if (entry.id >= 1 && entry.id < COUNT && ok(entry.id, entry.value)) next[entry.id] = entry.value;
        }
        heard = now;
        bool changed = false;
        for (int i = 0; i < COUNT; i++) changed = changed || (i != otp::RULE_ZONE_LIMIT && next[i] != value[i]);
        memcpy(value, next, sizeof value);
        return changed;
    }
    // Every frame. The rules end when we disconnect or haven't heard them for a while, so a short dropout doesn't flip settings.
    // On a new join the old ones only stay until the new server had time to send its own.
    bool tick(bool active, uint16_t my_id, double now) {
        if (my_id && my_id != id) heard = now - KEEP + FIRST;
        id = my_id;
        return (!active || now - heard > KEEP) && clear();
    }
};

// When to say on screen why the truck won't go faster: once it is held at the server's limit for a moment, then not again for a while.
struct limit_notice {
    static constexpr double NEAR_KMH = 3, HELD = 1.5, AGAIN = 300;  // seconds
    int limit = rules_state::PLAYER;
    double since = -1, next = 0;

    bool tick(int now_limit, double kmh, double now) {
        if (now_limit != limit) limit = now_limit, since = -1, next = 0;
        if (limit <= 0 || kmh < limit - NEAR_KMH) {
            since = -1;
            return false;
        }
        if (since < 0) since = now;
        if (now - since < HELD || now < next) return false;
        next = now + AGAIN;
        return true;
    }
};

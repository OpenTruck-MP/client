// The host's zones as the server sends them (ZONES, docs/04 "Host zones"): puts the pages of a list together. No game code in here,
// so test/zones_selftest.cpp can check it.
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "../../../shared/otp.h"

struct map_zone {
    char name[otp::MAX_ZONE_NAME + 1];
    bool ghost;
    uint8_t corners;  // 0 = a circle
    uint8_t limit_kmh;  // 0 = none
    float x, z, r;    // the circle, or one around all corners
    float corner[otp::MAX_ZONE_CORNERS][2];

    bool holds(double px, double pz, double margin) const {  // like the server's zone_shape.h
        double middle = hypot(px - x, pz - z);
        if (!corners || middle > r + margin) return middle <= r + margin;
        bool in = false;
        for (int i = 0, j = corners - 1; i < corners; j = i++) {
            double ax = corner[i][0], az = corner[i][1], bx = corner[j][0], bz = corner[j][1], ex = bx - ax, ez = bz - az;
            if ((az > pz) != (bz > pz) && px < ex * (pz - az) / ez + ax) in = !in;
            double len2 = ex * ex + ez * ez, t = len2 > 0 ? fmin(1, fmax(0, ((px - ax) * ex + (pz - az) * ez) / len2)) : 0;
            if (margin > 0 && hypot(px - ax - ex * t, pz - az - ez * t) <= margin) return true;
        }
        return in;
    }
};
struct zone_list {
    int count = 0;
    map_zone zones[otp::MAX_ZONES];

    // The lowest speed limit at this place, 0 = none. `last` = what it said before: that zone ends 2 m later, so its edge doesn't flicker.
    int limit_at(double x, double z, int last) const {
        int lowest = 0;
        for (int i = 0; i < count; i++) {
            int limit = zones[i].limit_kmh;
            if (limit && (!lowest || limit < lowest) && zones[i].holds(x, z, limit == last ? 2 : 0)) lowest = limit;
        }
        return lowest;
    }
};

struct zones_state {
    zone_list now;      // what counts
    uint32_t visit = 0; // the session's nonce. Not the player id: that is often 1 on two servers in a row

    // One page. True = `now` changed. A broken page is ignored, a list counts once all its pages are here.
    bool take(const uint8_t *body, int len) {
        otp::zones_head head;
        if (len < (int)sizeof head) return false;
        memcpy(&head, body, sizeof head);
        if (!head.pages || head.page >= head.pages || (have_ && head.version == version_)) return false;
        if (!loading_ || head.version != next_version_ || head.pages != pages_) {
            loading_ = true;
            next_version_ = head.version;
            pages_ = head.pages;
            memset(seen_, 0, sizeof seen_);
            next_.count = 0;
        }
        if (seen_[head.page]) return false;
        int before = next_.count;
        const uint8_t *at = body + sizeof head, *end = body + len;
        for (int i = 0; i < head.count; i++) {
            int size = at < end ? *at++ : 0;
            if (!size || size > end - at || !read(at, size)) {
                next_.count = before;
                return false;
            }
            at += size;
        }
        seen_[head.page] = true;
        for (int i = 0; i < pages_; i++)
            if (!seen_[i]) return false;
        now = next_;
        version_ = next_version_;
        have_ = true;
        loading_ = false;
        return true;
    }
    // Every frame and before each page. 0 = not on a server. A server without zones never says so, so they end with the visit.
    bool tick(uint32_t nonce) {
        bool over = nonce != visit;
        visit = nonce;
        return over && clear();
    }
    bool clear() {
        bool had = now.count > 0;
        now.count = 0;
        have_ = loading_ = false;
        return had;
    }

private:
    bool read(const uint8_t *at, int size) {
        otp::zone_entry entry;
        if (size < (int)sizeof entry) return false;
        memcpy(&entry, at, sizeof entry);
        int corner_bytes = entry.corners * (int)sizeof(float) * 2;
        if (entry.name_len > otp::MAX_ZONE_NAME || entry.corners > otp::MAX_ZONE_CORNERS || (entry.corners && entry.corners < 3) ||
            size < (int)sizeof entry + entry.name_len + corner_bytes || next_.count >= otp::MAX_ZONES || !place(entry.x) || !place(entry.z) ||
            !(entry.r > 0 && entry.r < 1e6f))
            return false;
        map_zone &zone = next_.zones[next_.count];
        zone = {};
        for (int i = 0; i < entry.name_len; i++) {
            char c = (char)at[sizeof entry + i];
            zone.name[i] = c >= ' ' && c < 127 ? c : '?';
        }
        zone.ghost = entry.flags & otp::ZF_GHOST;
        zone.corners = entry.corners;
        zone.limit_kmh = entry.limit_kmh >= 20 && entry.limit_kmh <= 200 ? entry.limit_kmh : 0;
        zone.x = entry.x, zone.z = entry.z, zone.r = entry.r;
        memcpy(zone.corner, at + sizeof entry + entry.name_len, corner_bytes);
        for (int i = 0; i < entry.corners; i++)
            if (!place(zone.corner[i][0]) || !place(zone.corner[i][1])) return false;
        next_.count++;
        return true;
    }
    static bool place(float v) { return fabsf(v) <= 1.1e7f; }  // also false for NaN

    zone_list next_;
    uint32_t version_ = 0, next_version_ = 0;
    uint8_t pages_ = 0;
    bool have_ = false, loading_ = false, seen_[256] = {};
};

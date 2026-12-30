// Playback of received AI traffic: when and where to draw a car from its owner's keyframes. Plain maths, no game or Windows
// calls (offline test: test/traffic_play_test.cpp). Times are milliseconds. Used by traffic_recv.cpp; the sim clock also stamps
// what traffic_send.cpp sends.
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

namespace tplay {

constexpr int KEYS = 8;
constexpr double EXTRAPOLATE_MS = 500;      // past the newest key: coast this long, then hold
constexpr double TURN_AHEAD_MS = 250;       // the heading coasts for less
constexpr double MAX_SPEED = 100;           // m/s: anything faster is a re-placed car, not motion
constexpr double FADE_MS = 200;             // a correction shrinks to 1/e in this time
constexpr double MAX_CORRECTION = 15;       // metres: further than this is a teleport, shown at once
constexpr double DELAY_MIN = 120, DELAY_MAX = 500, DELAY_MARGIN = 20;
constexpr double MAX_SLEW = 0.05;           // the playback clock runs at most this much fast or slow
constexpr double SNAP_MS = 600;             // further off than this: jump

// The game moves everything in fixed steps, so a position belongs to the time of its step, not to the frame that reads it.
// at() = the sim clock moved onto the wall clock with a slow offset: it advances by whole steps, as the positions do.
struct sim_clock {
    bool have = false;
    double offset = 0, last_wall = 0;
    double at(double sim_ms, double wall_ms) {
        double now = wall_ms - sim_ms;
        if (!have || fabs(now - offset) > 100 || wall_ms < last_wall) offset = now, have = true;  // first use, pause, long hitch
        else offset += (now - offset) * (1 - exp(-(wall_ms - last_wall) / 1000));
        last_wall = wall_ms;
        return sim_ms + offset;
    }
};

// One per owner. base = local - owner time of the least delayed packets; delay = how far behind that we draw, from the packet
// gap and the jitter; head = the owner time being drawn, which follows base + delay smoothly.
struct owner_clock {
    uint16_t owner = 0;  // 0 = free
    double last = 0;     // seconds, the last packet (the caller's clock)
    double base = 0, gap = 0, jitter = 0, delay = 200;
    double newest = 0;   // owner time of the newest packet
    double head = 0, last_now = 0;
    bool have_head = false;

    void start(uint16_t id, double owner_ms, double local_ms) {
        *this = owner_clock{};
        owner = id;
        base = local_ms - owner_ms;
        newest = owner_ms;
        gap = 100;
    }
    // Returns false after a clock jump (the owner restarted): the caller's older keys are on another clock
    bool packet(double owner_ms, double local_ms) {
        double offset = local_ms - owner_ms;
        if (fabs(offset - base) > 10000) {
            start(owner, owner_ms, local_ms);
            return false;
        }
        if (offset < base) base = offset;
        else base += (offset - base) * 0.002;  // follows clock drift
        double late = offset - base;
        jitter = late > jitter ? jitter + (late - jitter) * 0.25 : jitter + (late - jitter) * 0.01;  // up fast, down slowly
        double step = owner_ms - newest;       // (a big state comes in several packets with one time)
        if (step > 0) {
            newest = owner_ms;
            if (step < 1000) gap += (step - gap) * 0.1;
        }
        double want = gap + 1.5 * jitter + DELAY_MARGIN;
        delay = want < DELAY_MIN ? DELAY_MIN : want > DELAY_MAX ? DELAY_MAX : want;
        return true;
    }
    // The owner time to draw at local time now_ms (call once per frame). True in *jumped: not continuous with the last one.
    double advance(double now_ms, bool *jumped) {
        double target = now_ms - base - delay, dt = now_ms - last_now;
        // (several frames can share one sim step: dt is then about 0, and can be slightly negative)
        *jumped = !have_head || dt < -SNAP_MS || fabs(target - (head + dt)) > SNAP_MS;
        if (*jumped) {
            head = target;
        } else {
            double error = target - (head + dt), most = MAX_SLEW * fabs(dt), step = error * fabs(dt) / 1000;
            head += dt + (step > most ? most : step < -most ? -most : step);
        }
        have_head = true;
        last_now = now_ms;
        return head;
    }
};

struct key {
    double t, pos[3];
    float q[4];    // w x y z
    uint32_t tag;  // carried along (the lamps)
};
struct pose {
    double pos[3];
    float q[4], vel[3];
    uint32_t tag;  // of the key at or before the time
};
// One moving body: a car or one of its trailers
struct track {
    key keys[KEYS];
    int count;
    double fix[3];  // added to the keys' position, fading: keeps the drawn path continuous when new keys change it

    double newest() const { return count ? keys[count - 1].t : -1e18; }
    static bool segment_velocity(const key &a, const key &b, double v[3]) {  // m per ms; false = not motion
        double span = b.t - a.t, d2 = 0;
        for (int k = 0; k < 3; k++) v[k] = span > 0 ? (b.pos[k] - a.pos[k]) / span : 0, d2 += v[k] * v[k];
        if (span > 0 && d2 < MAX_SPEED * MAX_SPEED / 1e6) return true;
        v[0] = v[1] = v[2] = 0;
        return false;
    }
    // The velocity at key i, from its neighbours (weighted by how near they are)
    void key_velocity(int i, double v[3]) const {
        double before[3], after[3];
        bool has_before = i > 0 && segment_velocity(keys[i - 1], keys[i], before);
        bool has_after = i + 1 < count && segment_velocity(keys[i], keys[i + 1], after);
        if (has_before && has_after) {
            double b = keys[i].t - keys[i - 1].t, a = keys[i + 1].t - keys[i].t;
            for (int k = 0; k < 3; k++) v[k] = (before[k] * a + after[k] * b) / (a + b);
        } else {
            for (int k = 0; k < 3; k++) v[k] = has_before ? before[k] : has_after ? after[k] : 0;
        }
    }
    static void turn(const float a[4], const float b[4], double f, float out[4]) {
        double dot = 0, len = 0, r[4];
        for (int k = 0; k < 4; k++) dot += (double)a[k] * b[k];
        for (int k = 0; k < 4; k++) r[k] = a[k] + ((dot < 0 ? -1.0 : 1.0) * b[k] - a[k]) * f, len += r[k] * r[k];
        len = sqrt(len);
        for (int k = 0; k < 4; k++) out[k] = len > 1e-6 ? (float)(r[k] / len) : a[k];
    }
    bool raw(double t, pose *out) const {
        if (!count) return false;
        const key &last = keys[count - 1];
        double v[3] = {0, 0, 0};
        out->tag = (t >= last.t ? last : keys[0]).tag;
        if (t <= keys[0].t) {
            memcpy(out->pos, keys[0].pos, sizeof out->pos);
            memcpy(out->q, keys[0].q, sizeof out->q);
        } else if (t >= last.t) {
            double ahead = t - last.t;
            if (count > 1) segment_velocity(keys[count - 2], last, v);
            bool moving = v[0] || v[1] || v[2];
            double run = ahead < EXTRAPOLATE_MS ? ahead : EXTRAPOLATE_MS;
            for (int k = 0; k < 3; k++) out->pos[k] = last.pos[k] + v[k] * run;
            if (moving) {
                const key &prev = keys[count - 2];
                turn(prev.q, last.q, 1 + (ahead < TURN_AHEAD_MS ? ahead : TURN_AHEAD_MS) / (last.t - prev.t), out->q);
            } else {
                memcpy(out->q, last.q, sizeof out->q);
            }
            if (ahead >= EXTRAPOLATE_MS) v[0] = v[1] = v[2] = 0;
        } else {
            int i = 1;
            while (keys[i].t <= t) i++;
            const key &a = keys[i - 1], &b = keys[i];
            double span = b.t - a.t, f = (t - a.t) / span;
            out->tag = a.tag;
            if (!segment_velocity(a, b, v)) {  // re-placed: stay, then be there
                memcpy(out->pos, a.pos, sizeof out->pos);
                memcpy(out->q, a.q, sizeof out->q);
            } else {
                double va[3], vb[3], f2 = f * f, f3 = f2 * f;
                key_velocity(i - 1, va);
                key_velocity(i, vb);
                for (int k = 0; k < 3; k++)
                    out->pos[k] = (2 * f3 - 3 * f2 + 1) * a.pos[k] + (f3 - 2 * f2 + f) * span * va[k] + (3 * f2 - 2 * f3) * b.pos[k] +
                                  (f3 - f2) * span * vb[k];
                turn(a.q, b.q, f, out->q);
            }
        }
        for (int k = 0; k < 3; k++) out->vel[k] = (float)(v[k] * 1000);
        return true;
    }
    // The pose to draw at owner time t, `later` ms after the last fade()
    bool at(double t, pose *out, double later = 0) const {
        if (!raw(t, out)) return false;
        double left = later > 0 ? exp(-later / FADE_MS) : 1;
        for (int k = 0; k < 3; k++) out->pos[k] += fix[k] * left;
        return true;
    }
    void fade(double dt_ms) {
        double left = dt_ms > 0 ? exp(-dt_ms / FADE_MS) : 1;
        for (double &f : fix) f *= left;
    }
    // Keep showing `shown` at time t; the difference to the keys then fades
    void hold(double t, const pose &shown) {
        pose now;
        double d2 = 0;
        fix[0] = fix[1] = fix[2] = 0;
        if (!raw(t, &now)) return;
        for (int k = 0; k < 3; k++) fix[k] = shown.pos[k] - now.pos[k], d2 += fix[k] * fix[k];
        if (!(d2 < MAX_CORRECTION * MAX_CORRECTION)) fix[0] = fix[1] = fix[2] = 0;
    }
    // drawn: the car is on screen at owner time `head`, so what the new key changes there is faded in
    bool add(const key &k, bool drawn, double head) {
        if (count && k.t <= newest()) return false;  // late or repeated
        pose before;
        bool keep = drawn && at(head, &before);
        if (count == KEYS) memmove(keys, keys + 1, sizeof(key) * (KEYS - 1)), count--;
        keys[count++] = k;
        if (keep) hold(head, before);
        return true;
    }
    void shift(double ms) {
        for (int i = 0; i < count; i++) keys[i].t += ms;
    }
    void clear() { memset(this, 0, sizeof *this); }
};

}  // namespace tplay

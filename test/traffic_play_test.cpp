// Offline check of AI traffic playback (src/core/world/traffic_play.h): traffic_play_test.exe. A car drives a known path in a
// 60 Hz sim; the sender samples it, the packets get delay, jitter and loss, a second 60 Hz sim draws it. Reports how uneven the
// drawn motion is per sim step for the old method and the new one, and fails when the new one is not clearly better or leaves
// its limits.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <deque>
#include <vector>

#include "../src/core/world/traffic_play.h"

using namespace tplay;
static double rnd() { return rand() / (RAND_MAX + 1.0); }
static const double STEP = 1000.0 / 60;

struct net_case {
    const char *name;
    double delay, jitter, loss, fps, clock_skew;
};
static void path(double ms, double p[3], float q[4]) {  // 25 m/s with speed changes, a stop, and curves
    static std::vector<key> pts;
    if (pts.empty()) {
        double x = 0, z = 0, v = 25;
        for (int i = 0; i < 60 * 70; i++) {
            double t = i / 60.0, want = t > 30 && t < 40 ? 0 : 25 + 3 * sin(t * 0.7), a = want - v, h = 0.6 * sin(t * 0.25);
            a = a > 2.5 ? 2.5 : a < -4 ? -4 : a;
            v += a / 60;
            if (v < 0) v = 0;
            x += v * sin(h) / 60, z += v * cos(h) / 60;
            pts.push_back({i * STEP, {x, 0, z}, {(float)cos(h / 2), 0, (float)sin(h / 2), 0}});
        }
    }
    size_t i = (size_t)(ms / STEP + 1e-6);
    if (i >= pts.size()) i = pts.size() - 1;
    memcpy(p, pts[i].pos, sizeof pts[i].pos);
    memcpy(q, pts[i].q, sizeof pts[i].q);
}
struct packet {
    double arrive;
    key k;
};
// The sender: frames at 60 fps on the wall clock; positions are those of the last sim step
static std::deque<packet> send(const net_case &c, bool fresh, double owner_ahead) {
    std::deque<packet> out;
    sim_clock sim;
    double next = 0;
    for (double wall = 0; wall < 65000; wall += 1000.0 / 61.3 + (rnd() - 0.5) * 3) {
        double sim_ms = floor(wall / STEP) * STEP, aligned = sim.at(sim_ms, wall);
        if (wall < next) continue;
        next = fresh ? (next + 100 > wall ? next + 100 : wall + 100) : wall + 100;
        packet p;
        path(sim_ms, p.k.pos, p.k.q);
        for (double &v : p.k.pos) v = round(v * 100) / 100;  // cm on the wire
        p.k.t = floor(owner_ahead + (fresh ? aligned : wall));
        p.arrive = wall + c.delay + c.jitter * rnd() * rnd() * 2;
        if (rnd() >= c.loss) out.push_back(p);
    }
    return out;
}
struct result {
    double rms, worst, offpath;
};
static result measure(const std::vector<key> &drawn) {  // drawn: per sim step
    result r = {0, 0, 0};
    int n = 0;
    for (size_t i = 2; i < drawn.size(); i++) {
        double d2 = 0;
        for (int k = 0; k < 3; k++) {
            double jerk = drawn[i].pos[k] - 2 * drawn[i - 1].pos[k] + drawn[i - 2].pos[k];
            d2 += jerk * jerk;
        }
        r.rms += d2, n++;
        if (d2 > r.worst) r.worst = d2;
    }
    r.rms = sqrt(r.rms / n) * 100, r.worst = sqrt(r.worst) * 100;  // cm: change of the step length between two steps
    return r;
}
static result run(const net_case &c, bool fresh, bool old_sender = false) {
    srand(1234);
    const double ahead = 5000;
    std::deque<packet> packets = send(c, fresh && !old_sender, ahead);
    owner_clock clock;
    sim_clock sim;
    track tr;
    tr.clear();
    double old_offset = 1e18, last_step = -1, last_now = 0, off = 0;
    std::vector<key> drawn;
    for (double wall = 0; wall < 60000; wall += 1000.0 / c.fps + (rnd() - 0.5) * 3) {
        double rx = wall * c.clock_skew, sim_ms = floor(wall / STEP) * STEP, now = sim.at(sim_ms, wall) * c.clock_skew;
        while (!packets.empty() && packets.front().arrive <= wall) {
            packet p = packets.front();
            packets.pop_front();
            double offset = rx - p.k.t;
            if (old_offset > 1e17 || offset < old_offset) old_offset = offset;
            else old_offset += (offset - old_offset) * 0.002;
            if (!clock.owner) clock.start(1, p.k.t, rx);
            else clock.packet(p.k.t, rx);
            tr.add(p.k, fresh && clock.have_head, clock.head);
        }
        if (!tr.count) continue;
        bool jumped = false;
        double t = fresh ? clock.advance(now, &jumped) : rx - old_offset - 200;
        if (fresh) tr.fade(now - last_now);
        last_now = now;
        // The game steps its physics until it has caught up with the wall clock; each step asks for the pose
        for (double step = last_step < 0 ? sim_ms : last_step + STEP; step <= sim_ms + 1e-6; step += STEP) {
            key k;
            k.t = step;
            pose p;
            if (fresh) {
                double later = step - sim_ms;  // (the hook interpolates between now and +66 ms; here directly)
                tr.at(t + later, &p, later);
            } else {
                const key *a = &tr.keys[0], *b = a;  // linear between keys, coast past the newest
                for (int i = 0; i + 1 < tr.count; i++)
                    if (tr.keys[i].t <= t) a = &tr.keys[i], b = &tr.keys[i + 1];
                double f = b->t > a->t ? (t - a->t) / (b->t - a->t) : 0;
                f = f < 0 ? 0 : f;
                for (int j = 0; j < 3; j++) p.pos[j] = a->pos[j] + (b->pos[j] - a->pos[j]) * f;
            }
            memcpy(k.pos, p.pos, sizeof k.pos);
            if (step > 5000) {
                drawn.push_back(k);
                double best = 1e18;  // distance from the road the car really drove
                for (double s = step - 1200; s < step + 100; s += STEP) {
                    double q[3], d = 0;
                    float r[4];
                    path(s < 0 ? 0 : s, q, r);
                    for (int j = 0; j < 3; j++) d += (q[j] - k.pos[j]) * (q[j] - k.pos[j]);
                    if (d < best) best = d;
                }
                if (best > off) off = best;
            }
            last_step = step;
        }
    }
    result r = measure(drawn);
    r.offpath = sqrt(off);
    return r;
}

int main() {
    const net_case cases[] = {
        {"LAN, 60 fps", 5, 5, 0, 60.0, 1.0},          {"internet, 60 fps", 40, 40, 0.01, 59.7, 1.0},
        {"internet, 144 fps", 40, 40, 0.01, 144, 1.0}, {"internet, 35 fps", 40, 40, 0.01, 35, 1.0},
        {"bad line, 60 fps", 80, 150, 0.05, 60.0, 1.0}, {"clock 100 ppm off", 40, 40, 0, 60.0, 1.0001},
    };
    int bad = 0;
    printf("change of step length between sim steps, cm (the true path: about 0.1)\n%-20s %8s %8s | %8s %8s %9s\n", "", "old rms", "worst",
           "new rms", "worst", "off path");
    for (const net_case &c : cases) {
        result was = run(c, false), now = run(c, true), mixed = run(c, true, true);
        bool ok = now.rms < was.rms / 3 && now.worst < was.worst && now.offpath < 0.75;
        bad += !ok;
        printf("%-20s %8.2f %8.1f | %8.2f %8.1f %7.2f m  %s   (old sender: %.2f, %.1f)\n", c.name, was.rms, was.worst, now.rms, now.worst, now.offpath, ok ? "ok" : "FAIL", mixed.rms,
               mixed.worst);
    }
    // A teleport is shown at once, a small correction is not
    track tr;
    tr.clear();
    pose p;
    for (int i = 0; i < 4; i++) tr.add({i * 100.0, {i * 2.0, 0, 0}, {1, 0, 0, 0}}, false, 0);
    tr.add({400, {200, 0, 0}, {1, 0, 0, 0}}, true, 350);
    tr.at(401, &p);
    bool jump_ok = fabs(p.pos[0] - 200) < 1.2;  // (the 1 m the car had coasted ahead still fades)
    tr.at(390, &p);
    jump_ok = jump_ok && fabs(p.pos[0] - 6) < 1.2;
    printf("teleport: %s\n", jump_ok ? "ok" : "FAIL");
    return bad || !jump_ok;
}

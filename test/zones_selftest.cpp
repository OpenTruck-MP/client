// Offline test of the zone list (src/core/ui/zones_state.h) and of cutting shapes to a map (poly_clip.h).
#include <stdio.h>
#include <string>
#include <vector>

#include "../src/core/ui/poly_clip.h"
#include "../src/core/ui/zone_label.h"
#include "../src/core/ui/zones_state.h"

static int fails;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    fails += !ok;
}
template <class T> static void put(std::string &out, const T &v) { out.append((const char *)&v, sizeof v); }
static std::string zone(const char *name, float x, float r, int corners = 0, uint8_t flags = 0, int extra = 0, int limit = 0) {
    std::string one;
    put(one, otp::zone_entry{flags, (uint8_t)strlen(name), (uint8_t)corners, (uint8_t)limit, x, 2, r});
    one += name;
    for (int i = 0; i < corners; i++) put(one, x + i), put(one, 5.0f * i);
    one.append(extra, 'x');
    return (char)one.size() + one;
}
static std::string page(uint32_t version, int at, int pages, std::vector<std::string> zones) {
    std::string out;
    put(out, otp::zones_head{version, (uint8_t)at, (uint8_t)pages, (uint8_t)zones.size()});
    for (auto &z : zones) out += z;
    return out;
}
static zones_state s;
static bool take(const std::string &b) { return s.take((const uint8_t *)b.data(), (int)b.size()); }

struct point {
    float x, y;
    static point lerp(const point &a, const point &b, float t) { return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t}; }
};
static float area(const std::vector<point> &p) {
    float sum = 0;
    for (size_t i = 0; i < p.size(); i++) sum += p[i].x * p[(i + 1) % p.size()].y - p[(i + 1) % p.size()].x * p[i].y;
    return fabsf(sum) / 2;
}

int main() {
    s.tick(77);
    check(take(page(1, 0, 1, {zone("depot", 10, 50, 0, otp::ZF_GHOST), zone("yard", 20, 60, 4)})) && s.now.count == 2, "a list of one page");
    auto &depot = s.now.zones[0], &yard = s.now.zones[1];
    check(!strcmp(depot.name, "depot") && depot.ghost && !depot.corners && depot.x == 10 && depot.z == 2 && depot.r == 50, "the circle's values");
    check(!yard.ghost && yard.corners == 4 && yard.corner[3][0] == 23 && yard.corner[3][1] == 15, "the corners");
    check(!take(page(1, 0, 1, {zone("other", 1, 20)})) && s.now.count == 2, "the same version again changes nothing");
    check(!take(page(2, 1, 3, {zone("b", 1, 20)})) && !take(page(2, 1, 3, {zone("b", 1, 20)})) && !take(page(2, 0, 3, {zone("a", 1, 20)})) && s.now.count == 2, "the old list stays until all pages are here");
    check(take(page(2, 2, 3, {zone("c", 1, 20)})) && s.now.count == 3, "in any order, one twice");
    take(page(3, 0, 2, {zone("a", 1, 20)}));
    check(!take(page(4, 1, 2, {zone("b", 1, 20)})) && take(page(4, 0, 2, {zone("a", 1, 20)})) && s.now.count == 2, "a newer list halfway: no mix of the two");
    check(take(page(5, 0, 1, {zone("new", 1, 20, 3, 0x80, 12), zone("after", 2, 20)})) && !strcmp(s.now.zones[1].name, "after"), "more at the end of a zone, from a newer server");

    std::string good = page(6, 0, 1, {zone("a", 1, 20, 3), zone("b", 1, 20)});
    bool any = false;
    for (size_t n = 0; n < good.size(); n++) any |= take(good.substr(0, n));
    check(!any && s.now.count == 2 && !strcmp(s.now.zones[0].name, "new"), "cut off anywhere: ignored");
    check(take(good) && !strcmp(s.now.zones[0].name, "a"), "the whole one after that counts");
    check(!take(page(7, 0, 0, {})) && !take(page(7, 2, 2, {})) && !take(page(7, 0, 1, {zone("a", 1, 20, 2)})) && !take(page(7, 0, 1, {zone("a", 1, 20, 25)})) &&
              !take(page(7, 0, 1, {zone("a", NAN, 20)})) && !take(page(7, 0, 1, {zone("a", 1, INFINITY)})) && !take(page(7, 0, 1, {zone("a", 1, -5)})) &&
              !take(page(7, 0, 1, {zone("a name that is far too long", 1, 20)})) && s.now.count == 2,
          "bad pages, corners, numbers and names: ignored");
    std::vector<std::string> many(100, zone("m", 1, 20));
    check(!take(page(8, 0, 3, many)) && !take(page(8, 1, 3, many)) && !take(page(8, 2, 3, many)) && s.now.count == 2, "more than 200 zones: ignored");
    check(take(page(9, 0, 1, {zone("a\n%s\x01", 1, 20)})) && !strcmp(s.now.zones[0].name, "a?%s?"), "odd letters in a name");
    check(!s.tick(77) && s.now.count == 1, "they stay during the visit");
    check(s.tick(78) && !s.now.count, "another server starts without");
    check(take(page(9, 0, 1, {zone("a", 1, 20)})) && take(page(10, 0, 1, {})) && !s.now.count, "an empty list");
    take(page(11, 0, 1, {zone("a", 1, 20)}));
    check(s.tick(0) && !s.now.count && !s.tick(0), "over when we disconnect");

    s.tick(79);
    zone_list &l = s.now;
    take(page(12, 0, 1, {zone("big", 0, 1000, 0, 0, 0, 80), zone("small", 0, 100, 0, 0, 0, 30), zone("free", 5000, 100), zone("odd", 9000, 100, 0, 0, 0, 7)}));
    check(l.limit_at(0, 2, 0) == 30 && l.limit_at(500, 2, 0) == 80 && !l.limit_at(1500, 2, 0) && !l.limit_at(5000, 2, 0) && !l.limit_at(9000, 2, 0), "speed limits: the lowest one counts, a wrong one is none");
    check(l.limit_at(101, 2, 30) == 30 && l.limit_at(101, 2, 80) == 80 && l.limit_at(103, 2, 30) == 80, "a zone ends 2 m past its edge");
    map_zone hall = {};
    float spots[6][2] = {{0, 0}, {100, 0}, {100, 20}, {20, 20}, {20, 100}, {0, 100}};
    hall.corners = 6, hall.x = hall.z = 50, hall.r = 71;
    memcpy(hall.corner, spots, sizeof spots);
    check(hall.holds(90, 10, 0) && hall.holds(10, 90, 0) && !hall.holds(60, 60, 0) && !hall.holds(21, 60, 0) && hall.holds(21, 60, 2) && !hall.holds(200, 10, 2), "inside a zone with corners");

    zone_label_state sign;
    auto label = [&](const char *text, double now, int limit = 0, uint8_t flags = 0, int cut = 0) {
        std::string body;
        put(body, otp::zone_label_head{flags, (uint8_t)limit, (uint8_t)strlen(text)});
        body += text;
        return sign.take((const uint8_t *)body.data(), (int)body.size() - cut, now);
    };
    check(!label("", 0) && label("Dallas City", 1, 60, otp::ZF_GHOST) && !strcmp(sign.shown, "Dallas City, 60 km/h (37 mph), no collisions"), "a label with its limit and ghosts");
    check(!label("Dallas City", 6, 60, otp::ZF_GHOST), "the repeats aren't shown");
    check(!label("", 7) && !label("Dallas City", 8, 60, otp::ZF_GHOST), "out and in again right away: not shown");
    check(!label("", 40) && label("Dallas City", 41, 60, otp::ZF_GHOST), "a while later it is");
    check(label("Port", 42) && !strcmp(sign.shown, "Port") && label("Dallas City", 43), "from one zone into another");
    check(!label("Yard", 50, 0, 0, 1) && !label(std::string(49, 'x').c_str(), 50) && !strcmp(sign.shown, "Dallas City"), "cut off or too long: ignored");
    check(label("a\n%s", 51, 7) && !strcmp(sign.shown, "a %s"), "odd letters and a wrong limit");
    check(label(std::string(48, 'x').c_str(), 52, 200, otp::ZF_GHOST) && strstr(sign.shown, "x, 200 km/h (124 mph), no collisions"), "the longest one fits");
    sign.clear();
    check(label("Port", 53) && !label("Port", 54), "another server shows its own");

    std::vector<point> box = {{0, 0}, {10, 0}, {10, 10}, {0, 10}};
    cut_shape(box, [](const point &p) { return p.x - 4; });
    check(fabsf(area(box) - 60) < 1e-3f, "a square cut on one side");
    std::vector<point> hook = {{0, 0}, {10, 0}, {10, 10}, {8, 10}, {8, 2}, {2, 2}, {2, 10}, {0, 10}};
    cut_shape(hook, [](const point &p) { return p.y - 5; });
    check(fabsf(area(hook) - 20) < 1e-3f, "a U cut into two pieces keeps its area");
    cut_shape(hook, [](const point &p) { return p.y - 50; });
    check(hook.empty(), "all of it outside: nothing left");
    printf("%s\n", fails ? "failed" : "all passed");
    return fails;
}

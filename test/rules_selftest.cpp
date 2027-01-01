// Checks world/rules_state.h: which server rules count, and when they end (docs/04 "Rules"). Prints PASS/FAIL, exit code = failures.
#include <stdio.h>
#include <vector>

#include "../src/core/world/rules_state.h"

static int fails;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    fails += !ok;
}
static std::vector<uint8_t> body(std::vector<otp::rule_entry> entries) {
    std::vector<uint8_t> out{(uint8_t)entries.size()};
    for (auto &e : entries) out.insert(out.end(), (uint8_t *)&e, (uint8_t *)&e + sizeof e);
    return out;
}
static bool take(rules_state &r, const std::vector<uint8_t> &b, double now) { return r.take(b.data(), (int)b.size(), now); }

int main() {
    using namespace otp;
    rules_state r;
    check(!r.any() && !r.tick(false, 0, 0) && !r.tick(true, 0, 1), "nothing without a server");
    r.tick(true, 5, 10);
    check(take(r, body({{RULE_FATIGUE, 0}, {RULE_SPEED_LIMIT, 90}}), 10.1), "the first list is a change");
    check(r.value[RULE_FATIGUE] == 0 && r.value[RULE_SPEED_LIMIT] == 90 && r.value[RULE_FUEL] == -1 && r.any(), "its values, the rest is the player's");
    check(!take(r, body({{RULE_SPEED_LIMIT, 90}, {RULE_FATIGUE, 0}}), 15), "the same list again isn't one");
    check(take(r, body({{RULE_SPEED_LIMIT, 90}}), 20) && r.value[RULE_FATIGUE] == -1, "a rule that is gone is the player's again");
    check(!r.tick(true, 0, 30) && !r.tick(true, 5, 32) && r.value[RULE_SPEED_LIMIT] == 90, "a short dropout keeps them");
    check(!r.tick(true, 5, 38.9) && r.tick(true, 5, 39.1) && !r.any(), "joined again, but the server has none: over after 7 s");
    take(r, body({{RULE_FUEL, 0}}), 50);
    check(!r.tick(true, 5, 69) && r.tick(true, 5, 70.5) && !r.any(), "silence for 20 s ends them");
    take(r, body({{RULE_FUEL, 0}}), 80);
    check(r.tick(false, 0, 80.1) && !r.any(), "disconnecting ends them at once");
    take(r, body({{RULE_FATIGUE, 2}, {RULE_FINES, 65535}, {RULE_SPEED_LIMIT, 19}, {RULE_TRAFFIC_DENSITY, 11}, {0, 1}, {99, 1}, {255, 1}, {RULE_FUEL, 1}}), 90);
    int set = 0;
    for (int v : r.value) set += v != -1;
    check(set == 1 && r.value[RULE_FUEL] == 1, "bad values and rules from the future are skipped");
    take(r, body({{RULE_SPEED_LIMIT, 0}, {RULE_TRAFFIC_DENSITY, 10}, {RULE_TRAFFIC_DENSITY, 0}}), 91);
    check(r.value[RULE_SPEED_LIMIT] == 0 && r.value[RULE_TRAFFIC_DENSITY] == 0, "no limiter and no traffic are values too");
    auto cut = body({{RULE_FATIGUE, 1}, {RULE_FINES, 1}});
    cut.pop_back();
    check(!take(r, cut, 92) && !take(r, {}, 92) && r.value[RULE_FATIGUE] == -1, "a cut off message changes nothing");
    check(take(r, body({}), 93) && !r.any(), "an empty list ends them all");
    check(!take(r, body({{RULE_ZONE_LIMIT, 60}}), 94) && r.value[RULE_ZONE_LIMIT] == 60 && !r.any(), "a zone's speed limit counts, but isn't news");
    check(!take(r, body({{RULE_ZONE_LIMIT, 19}}), 95) && r.value[RULE_ZONE_LIMIT] == -1, "a wrong one is none");
    take(r, body({{RULE_ZONE_LIMIT, 60}}), 96);
    check(!r.tick(false, 0, 97) && r.value[RULE_ZONE_LIMIT] == -1, "and it ends with the visit");
    check(take(r, body({{RULE_GAME_JOBS, 0}, {RULE_ZONE_LIMIT, 60}}), 98) && r.value[RULE_GAME_JOBS] == 0 && r.any(), "only the server's jobs");
    check(!take(r, body({{RULE_GAME_JOBS, 0}}), 99) && !take(r, body({{RULE_GAME_JOBS, 0}, {RULE_ZONE_LIMIT, 70}}), 100), "next to a zone that comes and goes");
    check(take(r, body({{RULE_GAME_JOBS, 2}}), 101) && !r.any(), "a wrong value is up to the player");
    limit_notice n;
    check(!n.tick(-1, 200, 0) && !n.tick(0, 200, 5), "no notice without a limit");
    check(!n.tick(90, 80, 10) && !n.tick(90, 88, 20) && !n.tick(90, 88, 21) && n.tick(90, 88, 21.6), "at the limit for a moment: the notice");
    check(!n.tick(90, 89, 30) && !n.tick(90, 50, 40) && !n.tick(90, 89, 200) && !n.tick(90, 89, 300) && n.tick(90, 89, 322), "not again for 5 minutes");
    check(!n.tick(50, 89, 323) && n.tick(50, 50, 325), "a new limit gets its own");
    printf("%s\n", fails ? "failed" : "all passed");
    return fails;
}

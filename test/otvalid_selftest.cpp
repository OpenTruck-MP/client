// Unit cases for the shared input validation (shared/otvalid.h, docs/04 "Input validation"), plus real data:
//   otvalid_selftest [file...]
// Each file: one accessory entry per line (`defdump` output), or `chain <name>` / `trailer <chain>` lines (from logs). Every
// real line must pass unchanged, so the rules never refuse an honest player. Exit code = failures.
#include <stdio.h>
#include <string.h>

#include "shared/otvalid.h"

static int g_failures;
static void check(bool ok, const char *what, const char *input) {
    if (!ok) {
        g_failures++;
        printf("FAIL %s: '%s'\n", what, input);
    }
}
// Entry kept unchanged / kept with n fields stripped (and the cleaned text) / dropped.
static void entry_case(const char *in, int want_stripped, const char *want_out = nullptr) {
    char out[otv::MAX_ENTRY + 1];
    int stripped = -1;
    const char *why = otv::clean_entry(in, strlen(in), out, sizeof out, &stripped);
    if (want_stripped < 0) {
        check(why != nullptr, "should drop", in);
        return;
    }
    check(!why, why ? why : "", in);
    if (why) return;
    check(stripped == want_stripped, "stripped count", in);
    check(!strcmp(out, want_out ? want_out : in), want_out ? "cleaned text" : "unchanged text", in);
}

static void unit_cases() {
    const char *base = "/def/vehicle/truck/mack.pinnacle/data.sii";
    entry_case(base, 0);
    entry_case("/def/vehicle/r_tire/1.sii;o=2", 0);
    entry_case("/def/vehicle/truck/mack.pinnacle/paint_job/color5.sii;p=ff000000ff000000ff868dff00000901006a", 0);
    entry_case("/def/vehicle/cargo/meat/accessory_auxiliary_only.sii;k=cargo.meat;s=2a6b;m=7,2,2;h=90,90,90;u=0.248433;n=1;"
               "d=0.01,0.01,0.01", 0);
    entry_case("/def/vehicle/Mod_Dir/x-y.sii;zz=future,1.5", 0);  // unknown field: kept
    // dropped: the path
    entry_case("", -1);
    entry_case("/model/truck.sii", -1);
    entry_case("def/vehicle/a.sii", -1);
    entry_case("/def/vehicle/a.pmd", -1);
    entry_case("/def/vehicle/../../../windows.sii", -1);
    entry_case("/def/vehicle//a.sii", -1);
    entry_case("/def/vehicle/./a.sii", -1);
    entry_case("/def/vehicle/a..b.sii", -1);
    entry_case("/def/vehicle/a b.sii", -1);
    entry_case("/def/vehicle/\xc3\xa9.sii", -1);
    entry_case("/def/vehicle/a\\b.sii", -1);
    char longp[300] = "/def/";
    memset(longp + 5, 'a', 200);
    strcpy(longp + 205, ".sii");
    entry_case(longp, -1);
    // stripped fields (the entry stays)
    entry_case("/def/vehicle/r_tire/1.sii;o=999", 1, "/def/vehicle/r_tire/1.sii");
    entry_case("/def/vehicle/r_tire/1.sii;o=-1", 1, "/def/vehicle/r_tire/1.sii");
    entry_case("/def/vehicle/r_tire/1.sii;o=2;o=4", 1, "/def/vehicle/r_tire/1.sii;o=2");
    entry_case("/def/vehicle/p.sii;p=ff00", 1, "/def/vehicle/p.sii");
    entry_case("/def/vehicle/p.sii;p=zz000000ff000000ff868dff00000901006a", 1, "/def/vehicle/p.sii");
    entry_case("/def/vehicle/c.sii;k=meat", 1, "/def/vehicle/c.sii");                  // not cargo.*
    entry_case("/def/vehicle/c.sii;k=cargo.abcdefghijklmn", 1, "/def/vehicle/c.sii");  // token > 12
    entry_case("/def/vehicle/c.sii;k=cargo..meat", 1, "/def/vehicle/c.sii");
    entry_case("/def/vehicle/c.sii;k=cargo.Meat", 1, "/def/vehicle/c.sii");
    entry_case("/def/vehicle/c.sii;k=cargo.meat;m=7,2", 1, "/def/vehicle/c.sii;k=cargo.meat");
    entry_case("/def/vehicle/c.sii;k=cargo.meat;m=7,2,2000", 1, "/def/vehicle/c.sii;k=cargo.meat");
    entry_case("/def/vehicle/c.sii;k=cargo.meat;h=nan,0,0", 1, "/def/vehicle/c.sii;k=cargo.meat");
    entry_case("/def/vehicle/c.sii;k=cargo.meat;h=1e999,0,0", 1, "/def/vehicle/c.sii;k=cargo.meat");
    entry_case("/def/vehicle/c.sii;k=cargo.meat;d=1,2,3,4", 1, "/def/vehicle/c.sii;k=cargo.meat");
    entry_case("/def/vehicle/c.sii;k=cargo.meat;u=-1", 1, "/def/vehicle/c.sii;k=cargo.meat");
    entry_case("/def/vehicle/c.sii;k=cargo.meat;n=100000", 1, "/def/vehicle/c.sii;k=cargo.meat");
    entry_case("/def/vehicle/c.sii;k=cargo.meat;s=12345678901234567", 1, "/def/vehicle/c.sii;k=cargo.meat");
    entry_case("/def/vehicle/c.sii;;=;o", 3, "/def/vehicle/c.sii");
    entry_case("/def/vehicle/c.sii;Q=1", 1, "/def/vehicle/c.sii");
    entry_case("/def/vehicle/c.sii;zz=a/b", 1, "/def/vehicle/c.sii");
    entry_case("/def/vehicle/c.sii;z=\x01", 1, "/def/vehicle/c.sii");

    // whole lists
    char list[1024];
    int at = 0;
    auto add = [&](const char *e) {
        strcpy(list + at, e);
        at += (int)strlen(e) + 1;
    };
    otv::list_report rep;
    at = 0;
    add(base), add("/def/vehicle/r_tire/1.sii;o=0"), add("/def/x/../y.sii"), add("/def/vehicle/r_tire/1.sii;o=2"),
        add("/def/vehicle/f_tire/1.sii;o=0");
    int kept = otv::clean_list(list, 5, &rep);
    check(kept == 4 && rep.dropped == 1 && rep.first_bad == 2, "one bad entry dropped, rest kept", "list A");
    check(!strcmp(list + strlen(base) + 1 + strlen("/def/vehicle/r_tire/1.sii;o=0") + 1, "/def/vehicle/r_tire/1.sii;o=2"),
          "list compacted in order", "list A");
    at = 0;
    add("/bad.sii"), add("/def/vehicle/r_tire/1.sii;o=0");
    check(otv::clean_list(list, 2, &rep) < 0, "bad base entry refuses the list", "list B");
    at = 0;
    add(base), add("x"), add("y"), add("/def/vehicle/r_tire/1.sii");
    check(otv::clean_list(list, 4, &rep) < 0, "half bad refuses the list", "list C");
    check(otv::clean_list(list, 200, &rep) < 0, "too many entries", "list D");

    // tokens, names, chains
    check(otv::token_ok(otp::token("company")) && otv::token_ok(otp::token("cargo_meat12")), "token_ok", "token");
    check(otv::token_ok(otp::token("abcdefghijkl")) && !otv::token_ok(~0ull) && !otv::token_ok(38) && otv::token_ok(0),
          "token_ok edge", "token");
    check(!otv::unit_name("traffic.hoddlen.suv.luxury25.offroad", 35, 2), "5-part chain", "chain");
    check(otv::unit_name("traffic", 7, 2) && otv::unit_name("traffic.", 8, 2) && otv::unit_name("cargo.a b", 9, 2), "bad names",
          "chain");
    check(!otv::trailer_chain("truck_semi", 10) && !otv::trailer_chain("", 0) && otv::trailer_chain("a;b", 3) &&
              otv::trailer_chain("abcdefghijklm", 13),
          "trailer chains", "trailer");

    // packets: an ACCESSORIES part whose count lies, and one with an entry running past the end
    uint8_t pkt[64] = {};
    otp::acc_head head = {1, 0, 0, 1, 3};
    memcpy(pkt, &head, sizeof head);
    const char *e = "/def/vehicle/a.sii";
    pkt[8] = (uint8_t)strlen(e);
    memcpy(pkt + 9, e, strlen(e));
    int len = 9 + (int)strlen(e), bad;
    check(otv::acc_part(pkt, len, &bad) != nullptr, "count lie refused", "acc_part");
    head.count = 1;
    memcpy(pkt, &head, sizeof head);
    check(otv::acc_part(pkt, len, &bad) == nullptr, "honest part passes", "acc_part");
    pkt[8] = 200;
    check(otv::acc_part(pkt, len, &bad) != nullptr, "length lie refused", "acc_part");
}

static void file_cases(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
        printf("FAIL can't open %s\n", path);
        g_failures++;
        return;
    }
    char line[512];
    int lines = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0]) continue;
        lines++;
        if (!strncmp(line, "chain ", 6)) {
            const char *why = otv::unit_name(line + 6, strlen(line + 6), 2);
            check(!why, why ? why : "", line);
        } else if (!strncmp(line, "trailer ", 8)) {
            const char *why = otv::trailer_chain(line + 8, strlen(line + 8));
            check(!why, why ? why : "", line);
        } else {
            entry_case(line, 0);
        }
    }
    fclose(f);
    printf("%s: %d real lines checked\n", path, lines);
}

int main(int argc, char **argv) {
    unit_cases();
    for (int i = 1; i < argc; i++) file_cases(argv[i]);
    printf("RESULT %s: %d failures\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures;
}

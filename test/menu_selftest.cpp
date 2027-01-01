// Offline test of server plugins' F2 pages (docs/18 "Menus"): the bytes of a page and what a broken one does (shared/menu_page.h), and what
// happens to what the player typed when the plugin sends the page again (ui/menu_fields.h). Exit code = failures.
#include <stdio.h>
#include <random>

#include "../src/core/ui/menu_fields.h"

using namespace menu_page;
static int g_failures;
static void check_that(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    g_failures += !ok;
}
static page sample() {
    page p;
    p.title = "Dispatcher";
    item i;
    i.type = TEXT, i.text = "Two\nlines";
    p.items.push_back(i);
    i = item(), i.type = INPUT, i.id = "note", i.max = 10;
    p.items.push_back(i);
    i = item(), i.type = NUMBER, i.id = "pay", i.number = 100, i.lo = 0, i.hi = 500;
    p.items.push_back(i);
    i = item(), i.type = SELECT, i.id = "city", i.value = "a", i.options = {{"a", "Tucson", "", "", false}, {"b", "Phoenix", "", "", false}};
    p.items.push_back(i);
    i = item(), i.type = TOGGLE, i.id = "auto", i.number = 1;
    p.items.push_back(i);
    i = item(), i.type = LIST, i.id = "rows", i.options = {{"1", "ann", "near", "Send", false}, {"2", "bo", "", "Send", true}};
    p.items.push_back(i);
    i = item(), i.type = BUTTON, i.id = "go", i.text = "Go";
    p.items.push_back(i);
    return p;
}
static std::string bytes(const page &p) {
    writer w;
    write(w, p);
    return w.out;
}
static bool reads(const std::string &data, page *out) {
    reader r(data.data(), data.size());
    return read(r, out);
}

static void test_bytes() {
    page p = sample(), back;
    std::string data = bytes(p);
    check_that(reads(data, &back) && bytes(back) == data && back.items.size() == 7 && back.items[3].options[1].text == "Phoenix", "a page comes out as it went in");
    bool cut = false;
    for (size_t size = 0; size < data.size(); size++) cut |= reads(data.substr(0, size), &back);
    check_that(!cut && !reads(data + "x", &back), "a page that's cut off or too long is refused");
    std::mt19937 rng(5);
    int taken = 0, bad = 0;
    for (int n = 0; n < 200000; n++) {
        std::string broken = data;
        for (int k = 1 + rng() % 3; k; k--) broken[rng() % broken.size()] = (char)rng();
        if (reads(broken, &back)) taken++, bad += check(back) != nullptr;
    }
    check_that(taken > 0 && !bad, "200000 broken ones: whatever is taken is a page within the limits");
    check_that(text_ok("h\xc3\xa9 \xe2\x82\xac", 99) && !text_ok("\xff", 9) && !text_ok("\xc3", 9) && !text_ok("\xc0\x80", 9) && !text_ok("\xed\xa0\x80", 9) && !text_ok("a\nb", 9) && text_ok("a\nb", 9, true) && !text_ok("\xc2\x9b", 9), "text: UTF-8 without control characters");

    sender s;
    receiver r;
    std::string big(5000, 'x');
    big[4321] = 'y';
    s.waiting = {big, "small"};
    std::vector<std::string> parts, got;
    int room = 2;
    auto put = [&](std::string &&part) { return room-- > 0 ? parts.push_back(part), true : false; };
    while (!s.waiting.empty()) room = 2, s.pump(put);
    for (auto &part : parts)
        if (r.take((const uint8_t *)part.data(), part.size(), 6000)) got.push_back(r.data);
    check_that(parts.size() == 7 && got == std::vector<std::string>({big, "small"}), "a big message in parts, two at a time");
    got.clear();
    for (size_t n = 0; n < parts.size(); n++)
        if (n != 2 && r.take((const uint8_t *)parts[n].data(), parts[n].size(), 6000)) got.push_back(r.data);
    check_that(got == std::vector<std::string>({"small"}), "a part that's missing: that message is dropped, the next one comes");
    got.clear();
    for (auto &part : parts)
        if (r.take((const uint8_t *)part.data(), part.size(), 4000)) got.push_back(r.data);
    check_that(got == std::vector<std::string>({"small"}), "a message over the limit is dropped");
}

static void test_fields() {
    page p = sample();
    menu_fields::fields f;
    f.take(p, 1);
    menu_fields::fields::set_text(&f.values["note"], "typing");
    f.values["pay"].number = 250, f.values["city"].choice = "b", f.values["auto"].number = 0;
    unsigned generation = f.values["note"].generation;
    p.items[5].options[0].text = "someone else";
    f.take(p, 2);
    check_that(!strcmp(f.values["note"].text, "typing") && f.values["pay"].number == 250 && f.values["city"].choice == "b" && !f.values["auto"].number && f.values["note"].generation == generation,
               "the page comes again: what they typed and chose stays, and the cursor too");
    p.items[1].value = "from us", p.items[2].number = 300;
    f.take(p, 3);
    check_that(!strcmp(f.values["note"].text, "from us") && f.values["pay"].number == 300 && f.values["city"].choice == "b" && f.values["note"].generation != generation, "fields the plugin gave another value have that");
    menu_fields::fields::set_text(&f.values["note"], "h\xc3\xa9\xc3\xa9");
    p.items[1].max = 4;
    f.take(p, 4);
    check_that(!strcmp(f.values["note"].text, "h\xc3\xa9"), "a shorter field cuts between two letters");
    p.items[2].hi = 200;
    p.items[3].options = {{"c", "El Paso", "", "", false}};
    f.take(p, 5);
    check_that(f.values["pay"].number == 200 && f.values["city"].choice.empty(), "a number gets inside the new limits, a choice that's gone is gone");
    p.reset = true;
    f.take(p, 6);
    check_that(!strcmp(f.values["note"].text, "from") && f.values["auto"].number == 1, "reset: everything as the plugin says");
    menu_fields::fields::set_text(&f.values["note"], "new");
    f.take(p, 6);
    check_that(!strcmp(f.values["note"].text, "new"), "only once per page");
    p.reset = false;
    p.items.erase(p.items.begin() + 1);
    f.take(p, 7);
    check_that(!f.values.count("note"), "a field that's gone is forgotten");

    p = sample();
    menu_fields::fields g;
    g.take(p, 1);
    g.values["pay"].number = 1e9;
    event e = g.event(p, CLICK, "rows", "1"), back;
    writer w;
    write(w, e);
    reader r(w.out.data(), w.out.size());
    check_that(read(r, &back) && settle(p, &back) && back.fields.size() == 4 && back.fields[1].number == 500 && back.fields[2].text == "a", "a press gets to the server with every field");
    e = g.event(p, CLICK, "rows", "2");
    check_that(!settle(p, &e), "a row that's off can't be pressed");
    check_that(menu_fields::contains("Tucson, Arizona", "ARI") && menu_fields::contains("x", "") && !menu_fields::contains("Tu", "tuc"), "search");
}

int main() {
    test_bytes();
    test_fields();
    printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures;
}

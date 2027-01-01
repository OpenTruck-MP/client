// Offline test of filling in chat commands (src/core/ui/chat_complete.h).
#include <stdio.h>
#include <string>
#include <vector>

#include "../src/core/ui/chat_complete.h"

using namespace chat_complete;

static int fails;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    fails += !ok;
}
static std::string page(uint32_t version, int at, int pages, const std::vector<std::string> &lines) {
    otp::commands_head head = {version, (uint8_t)at, (uint8_t)pages, (uint8_t)lines.size()};
    std::string out((const char *)&head, sizeof head);
    for (auto &line : lines) out += (char)line.size(), out += line;
    return out;
}
static receiver r;
static bool take(const std::string &b) { return r.take((const uint8_t *)b.data(), (int)b.size()); }
static const std::vector<named_player> PLAYERS = {{"Ziggy", 7}, {"Hauler Jim", 3}, {"anna", 4}, {"Andy", 12}};

// What typing `line` offers, and what the line is after Tab on the first one.
static std::string offers(const std::string &line) {
    std::string out;
    for (auto &s : complete(r.now, PLAYERS, line).suggestions) out += (out.empty() ? "" : " ") + s.shown;
    return out;
}
static std::string tab(const std::string &line) {
    answer a = complete(r.now, PLAYERS, line);
    return a.suggestions.empty() ? line : line.substr(0, a.from) + a.suggestions[0].text + (a.suggestions[0].more ? " " : "");
}
static std::string usage(const std::string &line) {
    std::string out;
    for (auto &u : complete(r.now, PLAYERS, line).usage) out += (out.empty() ? "" : "; ") + u;
    return out;
}

int main() {
    const std::vector<std::string> first = {"help\tLists them", "msg <player> <text>\tPrivate", "zones\tAll", "zone add <name> <radius>\tA circle"};
    const std::vector<std::string> second = {"zone ghost <zone> on|off\tGhosts", "zone label <zone> <text>\tLabel", "roll [how many sides]\tA die", "leave", "<zone>\tdepot\tyard", "<zone>\tdock"};
    check(!take(page(1, 1, 2, second)) && r.now.commands.empty(), "nothing until all pages are here");
    check(take(page(1, 0, 2, first)) && r.now.commands.size() == 8 && r.now.values["<zone>"].size() == 3, "both pages");
    check(!take(page(1, 0, 2, first)), "the same list again");
    check(!take(page(2, 0, 2, {"a"})) && !take(page(3, 1, 2, {"b"})) && r.now.commands.size() == 8, "two halves of different lists");

    check(offers("") == "" && offers("hello /z") == "" && usage("hi") == "", "normal chat isn't touched");
    check(offers("/") == "help leave msg roll zone zones", "only a slash: every command once");
    check(usage("/") == "", "and no list of usages");
    check(offers("/Z") == "zone zones" && tab("/z") == "/zone ", "start of a name, any case");
    check(tab("/h") == "/help", "no space after one that takes nothing");
    check(offers("/zone ") == "add ghost label" && tab("/zone g") == "/zone ghost ", "the second word");
    check(offers("/zone ghost ") == "depot dock yard" && tab("/zone ghost y") == "/zone ghost yard ", "zone names");
    check(offers("/zone ghost yard ") == "off on" && tab("/zone ghost yard of") == "/zone ghost yard off", "one of two words");
    check(offers("/zone ghost yard off") == "" && usage("/zone ghost yard off") == "/zone ghost <zone> on|off   Ghosts", "done: shows what it is");
    check(offers("/msg a") == "Andy anna" && tab("/msg z") == "/msg Ziggy ", "players");
    check(tab("/msg hau") == "/msg 3 ", "a player with a space in the name: their number");
    check(offers("/msg Ziggy ") == "" && usage("/msg Ziggy hello there you") == "/msg <player> <text>   Private", "free text goes on");
    check(offers("/zone add ") == "" && usage("/zone add depot ") == "/zone add <name> <radius>   A circle", "a value with no list");
    check(usage("/roll ") == "/roll [how many sides]   A die" && usage("/roll 20 ") != "", "a space inside the brackets");
    check(offers("/nope") == "" && usage("/nope") == "" && offers("/nope ") == "" && offers("/help me") == "", "unknown, or too much");
    check(offers("/zones") == "" && offers("/zone") == "zone zones", "a whole word that is also the start of another");

    std::string good = page(9, 0, 1, {"one\x01two\thelp", "three"});
    bool any = false;
    for (size_t n = 0; n < good.size(); n++) any |= take(good.substr(0, n));
    check(!any && r.now.commands.size() == 8, "cut off anywhere: ignored");
    check(take(good) && r.now.commands[0].usage[0] == "one", "control characters are spaces");
    srand(1);
    for (int i = 0; i < 20000; i++) {
        std::string junk = page(i + 10, rand() % 3, rand() % 3, {"zone <"});
        for (int k = 0; k < rand() % 30; k++) junk += (char)rand();
        junk[rand() % junk.size()] = (char)rand();
        take(junk);
        complete(r.now, PLAYERS, "/" + junk.substr(0, rand() % junk.size()));
    }
    check(true, "20000 broken ones");
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}

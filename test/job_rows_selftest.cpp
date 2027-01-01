// Checks world/job_rows.h: which rows stay, and that every row is destroyed exactly once. Prints PASS/FAIL, exit code = failures.
#include <stdio.h>
#include <new>
#include <string>

#include "../src/core/world/job_rows.h"

static int fails, g_alive;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    fails += !ok;
}
// Like the game's: a pointer into itself, so a plain copy of the bytes would break it
struct row {
    char *text, buffer[16];
    row(char c) : text(buffer), buffer{c} { g_alive++; }
    row &operator=(const row &other) {
        buffer[0] = other.text[0];
        return *this;
    }
    ~row() {
        if (text != buffer) fails++, printf("FAIL a row was copied as bytes\n");
        text = nullptr;
        g_alive--;
    }
};
static std::string run(const std::string &from, const std::string &wanted) {
    alignas(row) static uint8_t rows[64 * sizeof(row)];
    g_alive = 0;
    size_t count = 0;
    for (char c : from) new (rows + count++ * sizeof(row)) row(c);
    job_rows_keep(
        rows, sizeof(row), &count, [&](uint8_t *r) { return wanted.find(((row *)r)->text[0]) != std::string::npos; },
        [](uint8_t *to, uint8_t *src) { *(row *)to = *(row *)src; }, [](uint8_t *r) { ((row *)r)->~row(); });
    std::string left;
    for (size_t i = 0; i < count; i++) left += ((row *)(rows + i * sizeof(row)))->text[0];
    if (g_alive != (int)count) left += " leak";
    return left;
}

int main() {
    check(run("", "a").empty(), "an empty list");
    check(run("bcd", "a").empty(), "nothing to keep");
    check(run("aaaa", "a") == "aaaa", "all kept");
    check(run("abcde", "a") == "a", "the first one");
    check(run("bcdea", "a") == "a", "the last one");
    check(run("xaxxbxcx", "abc") == "abc", "some, in order");
    printf("%s\n", fails ? "failed" : "all passed");
    return fails;
}

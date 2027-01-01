// Keeps some rows of one of the game's job lists and removes the rest, in order. No game code in here, so
// test/job_rows_selftest.cpp can check it.
#pragma once
#include <stddef.h>
#include <stdint.h>

// A row points into itself (short strings) and holds references, so it's only moved with the game's own assign and destroy.
// `count` always covers exactly the rows that exist, also when destroy faults halfway.
template <class Keep, class Assign, class Destroy>
void job_rows_keep(uint8_t *rows, size_t size, size_t *count, Keep keep, Assign assign, Destroy destroy) {
    size_t kept = 0;
    for (size_t i = 0; i < *count; i++) {
        uint8_t *row = rows + i * size;
        if (!keep(row)) continue;
        if (kept != i) assign(rows + kept * size, row);
        kept++;
    }
    while (*count > kept) destroy(rows + --*count * size);
}

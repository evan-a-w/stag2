#include "stag_ffi.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void check_word(uint64_t actual, uint64_t expected) {
    if (actual != expected) {
        fprintf(stderr, "expected %" PRIu64 ", got %" PRIu64 "\n", expected, actual);
        abort();
    }
}

uint8_t truth(uint8_t a, int16_t b) {
    return a == 255 && b == -2 ? 2 : 0;
}

stag_str_t two_strings(stag_str_t input, stag_str_t *out) {
    if (stag_str_len(input) != 3 || memcmp(stag_str_data(input), "a\0b", 3)) abort();
    const uint8_t text[] = "012345678901234567890123456789012345678";
    stag_str_t saved = stag_str_new(text, sizeof text - 1);
    stag_str_t second = stag_str_new(stag_str_data(input), 3);
    if (memcmp(stag_str_data(saved), text, sizeof text - 1)) abort();
    *out = saved;
    return second;
}

uint64_t bool_word(uint8_t value) { return value; }

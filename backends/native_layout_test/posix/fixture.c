#include "stag_ffi.h"
#include <stdio.h>

uint8_t stag_test_abi_matches(stag_str_t rendered) {
    FILE *f = fopen("backends/native/runtime/stag_abi.h", "rb");
    if (!f) return 0;
    const uint8_t *s = stag_str_data(rendered);
    size_t length = stag_str_len(rendered), i = 0;
    while (i < length && fgetc(f) == s[i]) ++i;
    int equal = i == length && fgetc(f) == EOF && !ferror(f);
    fclose(f);
    return equal;
}

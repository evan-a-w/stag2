#include "stag_ffi.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static int token;
void *open_token(void) { return &token; }
uint8_t check_token(void *x) { return x == &token; }
void clear_token(void **x) { *x = NULL; }
uint8_t set_flag(uint8_t *p) { *p = 255; return 2; }
uint8_t negate_flag(uint8_t x) { return !x; }
int64_t plus(int64_t x, int64_t y) { return x + y; }
int64_t add_local(int64_t *p, int64_t k) { return *p + k; }
void increment(int64_t *a, int64_t *b) {
    if (a != b) abort();
    *a += 1;
    *b += 1;
}
stag_str_t replace_string(stag_str_t *a, stag_str_t *b) {
    if (a != b) abort();
    *a = stag_str_new((const uint8_t *)"first", 5);
    stag_str_t s = stag_str_new((const uint8_t *)"second", 6);
    if (stag_str_len(*b) != 5 || memcmp(stag_str_data(*b),"first",5)) abort();
    *b = s;
    return stag_str_new((const uint8_t *)"third", 5);
}
uint8_t letter(uint8_t c) { return (uint8_t)(c+1); }
int8_t pass_int8(int8_t x) { return x; }
uint8_t pass_uint8(uint8_t x) { return x; }
int16_t pass_int16(int16_t x) { return x; }
uint16_t pass_uint16(uint16_t x) { return x; }
int32_t pass_int32(int32_t x) { return x; }
uint32_t pass_uint32(uint32_t x) { return x; }
int64_t pass_int64(int64_t x) { return x; }
uint64_t pass_uint64(uint64_t x) { return x; }
float pass_float(float x) { return x; }
double pass_double(double x) { return x; }

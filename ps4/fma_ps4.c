#include "cpu.h"
#include <math.h>

typedef double F64x4 __attribute__((vector_size(32)));
typedef uint64_t U64x4 __attribute__((vector_size(32)));

// Jaguar has AVX but no hardware FMA. A binary32 product is exact in binary64.
// For a normal finite sum, rounding twice can change the result only if the
// binary64 sum landed exactly halfway between two binary32 values.
float ps4_fma_f32(float a, float b, float c) {
#pragma STDC FP_CONTRACT OFF
    double product = (double)a * (double)b;
    double sum = product + (double)c;
    uint64_t magnitude = __builtin_bit_cast(uint64_t, sum) & 0x7fffffffffffffffull;
    unsigned exponent = (unsigned)(magnitude >> 52);
    const unsigned min_float_exp = 1023 - 126;
    const unsigned max_float_exp = 1023 + 127;
    // 29 more fraction bits in binary64. Leave midpoint, subnormal, overflow
    // and non-finite handling to the existing library.
    int halfway = (magnitude & 0x1fffffffull) == 0x10000000ull;
    int edge = ((exponent < min_float_exp) || (exponent >= max_float_exp)) && (magnitude != 0);
    if (__builtin_expect(halfway || edge, 0))
        return fmaf(a, b, c);
    return (float)sum;
}

vf32 ps4_fma_f32x4(vf32 b, vf32 d, vf32 a) {
#pragma STDC FP_CONTRACT OFF
    F64x4 product = __builtin_convertvector(b, F64x4) * __builtin_convertvector(d, F64x4);
    F64x4 sum = product + __builtin_convertvector(a, F64x4);
    U64x4 magnitude = __builtin_bit_cast(U64x4, sum) & 0x7fffffffffffffffull;
    U64x4 exponent = magnitude >> 52;
    const unsigned min_float_exp = 1023 - 126;
    const unsigned max_float_exp = 1023 + 127;
    // 29 more fraction bits in binary64. Leave midpoint, subnormal, overflow
    // and non-finite handling to the existing library.
    U64x4 halfway = (magnitude & 0x1fffffffull) == 0x10000000ull;
    U64x4 edge = ((exponent < min_float_exp) | (exponent >= max_float_exp)) & (magnitude != 0);
    if (__builtin_expect(__builtin_reduce_or(halfway | edge) != 0, 0))
        return __builtin_elementwise_fma(b, d, a);
    return __builtin_convertvector(sum, vf32);
}

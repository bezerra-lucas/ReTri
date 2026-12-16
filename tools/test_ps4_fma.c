// Unit test for the Jaguar PS4 FMA software fast paths (ps4/fma_ps4.c).
// Checks every scalar and vector result bit-for-bit (including -0.0 and NaN payloads) against libm fmaf.
//   clang -O2 -ffp-contract=off -mno-fma -Iruntime tools/test_ps4_fma.c -o build/test-ps4-fma
// (Windows clang links fmaf from the CRT; on Unix add -lm if the driver asks for it.)
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef float vf32 __attribute__((vector_size(16), may_alias));
#include "../ps4/fma_ps4.c"

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;
static uint32_t rnd32(void) {
    uint64_t x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return (uint32_t)((x * 0x2545f4914f6cdd1dull) >> 32);
}

static float fbits(uint32_t u) {
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}
static uint32_t bitsf(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static uint64_t checks, mismatches;
static int printed;

static void report(const char *kind, float a, float b, float c, float got, float ref) {
    mismatches++;
    if (printed++ < 20)
        printf("MISMATCH %s a=%08x b=%08x c=%08x got=%08x ref=%08x\n", kind, bitsf(a), bitsf(b), bitsf(c),
               bitsf(got), bitsf(ref));
}

static void check(float a, float b, float c) {
    checks++;
    float got = ps4_fma_f32(a, b, c);
    float ref = fmaf(a, b, c);
    if (bitsf(got) != bitsf(ref)) report("scalar", a, b, c, got, ref);
}

static void check4(float a0, float a1, float a2, float a3, float b0, float b1, float b2, float b3, float c0,
                   float c1, float c2, float c3) {
    vf32 va = {a0, a1, a2, a3}, vb = {b0, b1, b2, b3}, vc = {c0, c1, c2, c3};
    vf32 got = ps4_fma_f32x4(va, vb, vc);
    float a[4] = {a0, a1, a2, a3}, b[4] = {b0, b1, b2, b3}, c[4] = {c0, c1, c2, c3};
    for (int i = 0; i < 4; i++) {
        checks++;
        float ref = fmaf(a[i], b[i], c[i]);
        if (bitsf(got[i]) != bitsf(ref)) report("vector", a[i], b[i], c[i], got[i], ref);
    }
}

static float rand_finite(int emin, int emax) {
    uint32_t sign = (rnd32() & 1u) << 31;
    int e = emin + (int)(rnd32() % (uint32_t)(emax - emin + 1));
    uint32_t frac = rnd32() & 0x7fffffu;
    return fbits(sign | ((uint32_t)(e + 127) << 23) | frac);
}

static float rand_any(void) { return fbits(rnd32()); }

int main(void) {
    static const uint32_t special_bits[] = {
        0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x00000002u, 0x007fffffu, 0x807fffffu,
        0x00800000u, 0x80800000u, 0x3f800000u, 0xbf800000u, 0x3f7fffffu, 0x3f800001u, 0x40000000u,
        0xc0000000u, 0x3f000000u, 0x7f000000u, 0x7f7fffffu, 0xff7fffffu, 0x7f800000u, 0xff800000u,
        0x7fc00000u, 0xffc00001u, 0x7f800001u, 0xff800001u, 0x7fc00001u, 0x00000003u, 0x007ffffeu,
    };
    const int nsp = (int)(sizeof special_bits / sizeof special_bits[0]);
    float sp[32];
    for (int i = 0; i < nsp; i++) sp[i] = fbits(special_bits[i]);

    // All special-value triples and pairs with random operands.
    for (int i = 0; i < nsp; i++)
        for (int j = 0; j < nsp; j++)
            for (int k = 0; k < nsp; k++) check(sp[i], sp[j], sp[k]);
    for (int i = 0; i < nsp; i++) {
        for (int t = 0; t < 4000; t++) {
            float r1 = rand_any(), r2 = rand_any();
            check(sp[i], r1, r2);
            check(r1, sp[i], r2);
            check(r1, r2, sp[i]);
        }
    }

    // Fully random bit patterns (includes NaNs, infinities, subnormals, signed zeros).
    for (int t = 0; t < 1000000; t++) check(rand_any(), rand_any(), rand_any());

    // Finite normal operands, wide exponent range.
    for (int t = 0; t < 1000000; t++) check(rand_finite(-126, 127), rand_finite(-126, 127), rand_finite(-126, 127));

    // Subnormal-heavy operands.
    for (int t = 0; t < 500000; t++) {
        float a = fbits(((rnd32() & 1u) << 31) | (rnd32() & 0x7fffffu));
        float b = fbits(((rnd32() & 1u) << 31) | (rnd32() & 0x7fffffu));
        float c = fbits(((rnd32() & 1u) << 31) | (rnd32() & 0x7fffffu));
        check(a, b, c);
    }

    // Cancellation: c near -(a*b), stressing subnormal/zero results and signed zero.
    for (int t = 0; t < 500000; t++) {
        float a = rand_finite(-60, 60), b = rand_finite(-60, 60);
        double p = (double)a * (double)b;
        float c = (float)(-p);
        uint32_t jump = rnd32() % 5u;
        uint32_t cb = bitsf(c);
        if (jump) cb += jump == 1 ? 1u : jump == 2 ? (uint32_t)-1 : jump == 3 ? 2u : (uint32_t)-2;
        check(a, b, fbits(cb));
    }

    // Crafted exact binary32 midpoints: odd k*m in [2^24, 2^25) has a 25-bit product that is exactly halfway between
    // two binary32 values. Scaling and adding a tiny float exercises both sides of double rounding and tie-to-even.
    for (int t = 0; t < 500000; t++) {
        uint32_t k = 4097u + 2u * (rnd32() % 848u);
        uint32_t m = 4097u + 2u * (rnd32() % 848u);
        int s = (int)(rnd32() % 81u) - 40;
        float a = ldexpf((float)k, s);
        float b = ldexpf((float)m, s);
        if (rnd32() & 1u) a = -a;
        if (rnd32() & 1u) b = -b;
        static const int delta[] = {-60, -45, -40, -35, -30, -29, -28, -27, -1, 0, 1};
        int d = delta[rnd32() % (sizeof delta / sizeof delta[0])];
        float c = ldexpf(1.0f, 2 * s + d);
        if (rnd32() & 1u) c = -c;
        check(a, b, c);
    }
    // Deterministic double-rounding hazard: 4097*4099 is an odd 25-bit midpoint whose lower float is odd, so
    // tie-to-even rounds up; subtracting 2^-100 (below the binary64 half-ulp) must still round down.
    check(4097.0f, 4099.0f, -0x1p-100f);
    check(4097.0f, 4099.0f, 0x1p-100f);
    check(4097.0f, 4099.0f, -0x1p-120f);
    check(4097.0f, 4099.0f, 0x1p-120f);
    check(4097.0f, 4099.0f, 0.0f);
    check(-4097.0f, 4099.0f, -0x1p-100f);
    check(-4097.0f, 4099.0f, 0x1p-100f);

    // Vector lanes: random bit patterns, finite values, and crafted midpoint quads.
    for (int t = 0; t < 250000; t++)
        check4(rand_any(), rand_any(), rand_any(), rand_any(), rand_any(), rand_any(), rand_any(), rand_any(),
               rand_any(), rand_any(), rand_any(), rand_any());
    for (int t = 0; t < 250000; t++)
        check4(rand_finite(-30, 30), rand_finite(-30, 30), rand_finite(-30, 30), rand_finite(-30, 30),
               rand_finite(-30, 30), rand_finite(-30, 30), rand_finite(-30, 30), rand_finite(-30, 30),
               rand_finite(-30, 30), rand_finite(-30, 30), rand_finite(-30, 30), rand_finite(-30, 30));
    for (int t = 0; t < 250000; t++) {
        float a[4], b[4], c[4];
        for (int i = 0; i < 4; i++) {
            uint32_t k = 4097u + 2u * (rnd32() % 848u);
            uint32_t m = 4097u + 2u * (rnd32() % 848u);
            int s = (int)(rnd32() % 41u) - 20;
            a[i] = ldexpf((float)k, s);
            b[i] = ldexpf((float)m, s);
            if (rnd32() & 1u) a[i] = -a[i];
            if (rnd32() & 1u) b[i] = -b[i];
            c[i] = ldexpf(1.0f, 2 * s + ((rnd32() & 1u) ? -40 : -29));
            if (rnd32() & 1u) c[i] = -c[i];
        }
        check4(a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], c[0], c[1], c[2], c[3]);
    }

    printf("test_ps4_fma: %llu checks, %llu mismatches\n", (unsigned long long)checks, (unsigned long long)mismatches);
    return mismatches ? 1 : 0;
}

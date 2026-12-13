// clang -O1 -march=btver2 -D__ORBIS__ -I runtime tools/test_ps4_simd_tbl.c -o /tmp/test-ps4-simd-tbl
// Exercise the eight- and sixteen-lane forms, every byte index and wrapped/aliased registers.
#include <assert.h>
#include <stdio.h>

#include "simd.h"

static uint32_t sample = 0x145dc43fu;

static uint8_t next_byte(void) {
    sample ^= sample << 13;
    sample ^= sample >> 17;
    sample ^= sample << 5;
    return sample >> 24;
}

static void check_tbl(int q, int len, int tbx, int d, int n, int m) {
    for (int start = 0; start < 256; start += 8) {
        Cpu cpu = {0};
        uint8_t *registers = (uint8_t *)cpu.v;
        for (size_t i = 0; i < sizeof cpu.v; i++)
            registers[i] = next_byte();
        for (int lane = 0; lane < 16; lane++)
            registers[16 * m + lane] = (uint8_t)(start + lane * 17);

        Cpu expected = cpu;
        uint8_t *out = (uint8_t *)&expected.v[d];
        for (int lane = 0; lane < (8 << q); lane++) {
            unsigned index = registers[16 * m + lane];
            if (index < (unsigned)(16 * (len + 1)))
                out[lane] = registers[16 * ((n + index / 16) & 31) + index % 16];
            else if (!tbx)
                out[lane] = 0;
        }
        if (!q) memset(out + 8, 0, 8);
        sv_tbl(&cpu, q, len, tbx, d, n, m);
        assert(memcmp(cpu.v, expected.v, sizeof cpu.v) == 0);
    }
}

int main(void) {
    const int starts[] = {0, 29, 31};
    for (int q = 0; q < 2; q++)
        for (int len = 0; len < 4; len++)
            for (int tbx = 0; tbx < 2; tbx++)
                for (size_t i = 0; i < sizeof starts / sizeof starts[0]; i++) {
                    int n = starts[i];
                    check_tbl(q, len, tbx, 9, n, 7);
                    check_tbl(q, len, tbx, n, n, 7);
                    check_tbl(q, len, tbx, 9, n, 9);
                    check_tbl(q, len, tbx, 9, n, n);
                    check_tbl(q, len, tbx, (n + len) & 31, n, (n + len) & 31);
                }
    puts("PASS: 7680 TBL/TBX cases, all widths, table lengths, index values and register aliases");
}

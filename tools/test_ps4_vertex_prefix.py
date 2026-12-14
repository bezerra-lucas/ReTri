"""Check PS4 indexed vertex prefix bounds without a Vulkan device."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'runtime/nvn/vulkan/exec.c').read_text()
start = source.index('static VkSpan ps4_snapshot_indices(')
prefix = source.index('static bool ps4_bind_indexed_vertex_prefix(', start)
end = source.index('\n}\n', prefix) + 3
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { uint64_t addr, size; } Range;
typedef uint64_t VkBuffer, VkDeviceSize;
typedef uint16_t __attribute__((aligned(1), may_alias)) u16u;
typedef uint32_t __attribute__((aligned(1), may_alias)) u32u;
typedef struct { VkBuffer buf; VkDeviceSize off; void *ptr; } VkSpan;
static uint8_t snapshot[256];
static VkSpan vk_transient(uint64_t size, uint64_t align) {
    assert(size <= sizeof snapshot && align == 4);
    memset(snapshot, 0xcc, sizeof snapshot);
    return (VkSpan){17, 0, snapshot};
}
static uint64_t stat_vertex_prefix_tries, stat_vertex_prefix_hits;
static bool gc_lazy = true, mirror, copy;
static int heap_cc;
static const uint64_t chunk = 1ull << 24;
static uint64_t seen;
static bool gmir_on(void) { return mirror; }

static bool guest_direct(int kind, uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    assert(kind == 0 && addr && size);
    seen = size;
    if (copy || (addr - 1) / chunk != (addr - 1 + size - 1) / chunk) return false;
    *buf = 1 + (addr - 1) / chunk;
    *off = (addr - 1) % chunk;
    return true;
}
''' + source[start:end] + r'''
int main(void) {
    const uint32_t stride = 32;
    const int32_t base = 250;
    // RADV's UINT32_MAX device limit would reject this binding before consulting the actual layout.
    const uint32_t attr_end = 2047 + 32;
    const uint64_t bound = (UINT16_MAX + (uint64_t)base) * stride + attr_end;
    VkBuffer buf = 0;
    VkDeviceSize off = 0;
    Range v = {chunk - bound + 1, 2 * bound};   // starts in one chunk, all possible fetches fit
    assert(ps4_bind_indexed_vertex_prefix(v, stride, attr_end, UINT16_MAX, base, &buf, &off));
    assert(seen == bound && buf == 1 && off == chunk - bound);
    assert(stat_vertex_prefix_tries == 1 && stat_vertex_prefix_hits == 1);

    v.addr++;   // the last byte of the conservative prefix would cross the chunk
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, attr_end, UINT16_MAX, base, &buf, &off));
    copy = true;
    v.addr--;
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, attr_end, UINT16_MAX, base, &buf, &off));
    copy = false;
    assert(stat_vertex_prefix_tries == 3 && stat_vertex_prefix_hits == 1);

    v.size = bound;  // the existing full-range bind already handles this case
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, attr_end, UINT16_MAX, base, &buf, &off));
    v.size = 2 * bound;
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, attr_end, UINT16_MAX, -1, &buf, &off));
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, attr_end, UINT16_MAX, INT32_MAX, &buf, &off));
    assert(!ps4_bind_indexed_vertex_prefix((Range){0, v.size}, stride, attr_end, UINT16_MAX, base, &buf, &off));
    gc_lazy = false;
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, attr_end, UINT16_MAX, base, &buf, &off));
    gc_lazy = true; mirror = true;
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, attr_end, UINT16_MAX, base, &buf, &off));
    mirror = false; heap_cc = 1;
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, attr_end, UINT16_MAX, base, &buf, &off));
    heap_cc = -1;
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, attr_end, UINT16_MAX, base, &buf, &off));
    assert(stat_vertex_prefix_tries == 3 && stat_vertex_prefix_hits == 1);
    heap_cc = 0;
    // A zero stride keeps the range small even at the largest signed base vertex.
    const int32_t last_base = INT32_MAX - UINT16_MAX;
    assert(ps4_bind_indexed_vertex_prefix(v, 0, attr_end, UINT16_MAX, last_base, &buf, &off));
    assert(seen == attr_end);
    assert(!ps4_bind_indexed_vertex_prefix(v, 0, attr_end, UINT16_MAX, last_base + 1, &buf, &off));
    assert(stat_vertex_prefix_tries == 4 && stat_vertex_prefix_hits == 2);
    const uint16_t src16[] = {4, UINT16_MAX, 912, 0x1122, 0x3344};
    const uint32_t src32[] = {47, UINT32_MAX, 94000, 0x99887766};
    uint8_t unaligned[sizeof src32 + 1];
    uint32_t legacy, exact;
    memcpy(unaligned + 1, src16, sizeof src16);
    VkSpan span = ps4_snapshot_indices(unaligned + 1, 3, 2, UINT16_MAX, &legacy, &exact);
    assert(span.ptr == snapshot && legacy == 912 && exact == UINT16_MAX);
    assert(memcmp(snapshot, src16, sizeof src16) == 0 && snapshot[sizeof src16] == 0xcc);
    memcpy(unaligned + 1, src32, sizeof src32);
    span = ps4_snapshot_indices(unaligned + 1, 3, 4, UINT32_MAX, &legacy, &exact);
    assert(span.ptr == snapshot && legacy == 94000 && exact == UINT32_MAX);
    assert(memcmp(snapshot, src32, sizeof src32) == 0 && snapshot[sizeof src32] == 0xcc);
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, attr_end, exact, 0, &buf, &off));
    const uint64_t wide_bound = 94000ull * stride + attr_end;
    assert(ps4_bind_indexed_vertex_prefix((Range){chunk - wide_bound + 1, chunk}, stride, attr_end, 94000, 0, &buf, &off));
    assert(seen == wide_bound);
    const uint32_t small_end = 48;
    assert(ps4_bind_indexed_vertex_prefix((Range){chunk - 300, 2048}, 16, small_end, 12, 0, &buf, &off));
    assert(seen == 240);
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, 0, 12, 0, &buf, &off));
    puts("PASS: indexed vertex bounds, index snapshots with restart markers, chunk boundaries and fallback");
}
'''
build = root / 'build'
build.mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(prefix='ps4-vertex-prefix-', dir=build) as directory:
    temp = Path(directory)
    cfile = temp / 'test.c'
    cfile.write_text(harness)
    exe = temp / ('test.exe' if os.name == 'nt' else 'test')
    cc = shlex.split(os.environ.get('CC', 'clang'))
    subprocess.run(cc + ['-std=c11', '-Wall', '-Wextra', '-Werror', '-O2', str(cfile), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

"""Check PS4 indexed vertex prefix bounds without a Vulkan device."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'runtime/nvn/vulkan/exec.c').read_text()
start = source.index('static bool ps4_bind_indexed_vertex_prefix(')
end = source.index('\n}\n', start) + 3
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef struct { uint64_t addr, size; } Range;
typedef uint64_t VkBuffer, VkDeviceSize;
static uint64_t stat_vertex_prefix_tries, stat_vertex_prefix_hits;
static bool gc_lazy = true, mirror, copy;
static int heap_cc;
static const uint64_t chunk = 1ull << 24;
static uint64_t seen;
static struct { struct { struct { uint32_t maxVertexInputAttributeOffset; } limits; } props; } g_vk;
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
    g_vk.props.limits.maxVertexInputAttributeOffset = 2047;
    const uint64_t bound = (UINT16_MAX + (uint64_t)base) * stride + 2047 + 32;
    VkBuffer buf = 0;
    VkDeviceSize off = 0;
    Range v = {chunk - bound + 1, 2 * bound};   // starts in one chunk, all possible fetches fit
    assert(ps4_bind_indexed_vertex_prefix(v, stride, base, &buf, &off));
    assert(seen == bound && buf == 1 && off == chunk - bound);
    assert(stat_vertex_prefix_tries == 1 && stat_vertex_prefix_hits == 1);

    v.addr++;   // the last byte of the conservative prefix would cross the chunk
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, base, &buf, &off));
    copy = true;
    v.addr--;
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, base, &buf, &off));
    copy = false;
    assert(stat_vertex_prefix_tries == 3 && stat_vertex_prefix_hits == 1);

    v.size = bound;  // the existing full-range bind already handles this case
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, base, &buf, &off));
    v.size = 2 * bound;
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, -1, &buf, &off));
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, INT32_MAX, &buf, &off));
    assert(!ps4_bind_indexed_vertex_prefix((Range){0, v.size}, stride, base, &buf, &off));
    gc_lazy = false;
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, base, &buf, &off));
    gc_lazy = true; mirror = true;
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, base, &buf, &off));
    mirror = false; heap_cc = 1;
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, base, &buf, &off));
    heap_cc = -1;
    assert(!ps4_bind_indexed_vertex_prefix(v, stride, base, &buf, &off));
    assert(stat_vertex_prefix_tries == 3 && stat_vertex_prefix_hits == 1);
    heap_cc = 0;
    // A zero stride keeps the range small even at the largest signed base vertex.
    const int32_t last_base = INT32_MAX - UINT16_MAX;
    assert(ps4_bind_indexed_vertex_prefix(v, 0, last_base, &buf, &off));
    assert(seen == 2047 + 32);
    assert(!ps4_bind_indexed_vertex_prefix(v, 0, last_base + 1, &buf, &off));
    assert(stat_vertex_prefix_tries == 4 && stat_vertex_prefix_hits == 2);
    puts("PASS: indexed vertex range, chunk boundaries, signed base limits and fallback");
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

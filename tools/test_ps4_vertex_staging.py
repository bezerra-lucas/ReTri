#!/usr/bin/env python3
"""Check larger vertex snapshots can serve shorter draws until the submission or data changes."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'runtime/nvn/vulkan/exec.c').read_text()
start = source.index('#define GCOPY_TAB')
end = source.index('\n}\n', source.index('static VkSpan guest_vertex_copy(', start)) + 3
harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define __ORBIS__
#define RETRI_PS4_VERTEX_STAGING_REUSE
typedef struct { uint64_t buf, off; void *ptr; } VkSpan;
static uint64_t pending = 1, bytes, stat_vertex_prefix_reuse_bytes, scans;
static uint8_t staging[1024];
static uint64_t vk_pending_seq(void) { return pending; }
static uint64_t gmem_heap_size(void) { return 0x10000; }
static bool gc_scan_needed(void) { return true; }
static void gc_scan_pointers(const uint32_t *words, uint64_t size);
static VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    assert(align == 256 && bytes + size <= sizeof staging);
    const uint64_t off = bytes;
    memcpy(staging + off, data, size);
    bytes += size;
    return (VkSpan){1, off, staging + off};
}
"""
harness += source[start:end] + r"""
static void gc_scan_pointers(const uint32_t *words, uint64_t size) {
    assert(words && size);
    scans++;
    prof_scan_calls++;
    prof_scan_bytes += size;
}
int main(void) {
    uint32_t src[8] = {1,2,3,4,5,6,7,8};
    const uint64_t addr = (uintptr_t)src;
    VkSpan large = guest_vertex_copy(addr, 20);
    VkSpan small = guest_vertex_copy(addr, 12);
    assert(small.ptr == large.ptr && bytes == 20 && stat_vertex_prefix_reuse_bytes == 12);
    assert(memcmp(small.ptr, src, 12) == 0);
    VkSpan bigger = guest_vertex_copy(addr, 32);
    assert(bigger.ptr != large.ptr && memcmp(large.ptr, src, 20) == 0 && bytes == 52);
    assert(guest_vertex_copy(addr, 32).ptr == bigger.ptr && bytes == 52 && stat_vertex_prefix_reuse_bytes == 12);

    // Non-vertex reads still require exact ranges and preserve the pointer-scanning path.
    VkSpan uniform = guest_copy(addr, 16);
    assert(bytes == 68 && memcmp(uniform.ptr, src, 16) == 0);
    assert(guest_copy_ex(addr, 16, true, false).ptr == uniform.ptr && scans == 1);
    assert(guest_copy_ex(addr, 16, true, false).ptr == uniform.ptr && scans == 1);

    src[0] = 99;
    guest_copy_flush();
    assert(memcmp(guest_vertex_copy(addr, 12).ptr, src, 12) == 0 && bytes == 80);
    pending++;
    src[0] = 77;
    assert(memcmp(guest_vertex_copy(addr, 12).ptr, src, 12) == 0 && bytes == 92);
    assert(*(uint8_t *)large.ptr == 1);
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / 'vertex_staging.c'
    binary = path.with_suffix('')
    path.write_text(harness)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c17', '-O2', '-Wall', '-Wextra', '-Werror',
                    str(path), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print('PS4 vertex snapshot prefix reuse, generation invalidation and uniform scans passed')

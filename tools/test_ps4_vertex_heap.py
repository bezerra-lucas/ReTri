#!/usr/bin/env python3
"""Exercise the PS4 heap commit and cross-chunk vertex binding against mocked mappings."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
platform = (ROOT / 'runtime/platform/ps4.c').read_text()
renderer = (ROOT / 'runtime/nvn/vulkan/exec.c').read_text()

def function(source, name):
    match = re.search(r'^(?:static )?bool ' + name + r'\([^\n]+\) \{', source, re.M)
    assert match, f'missing {name}'
    return source[match.start():source.index('\n}\n', match.end()) + 3]

source = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>

#define MiB (1ull << 20)
#define HEAP_OFF (128ull * MiB)
#define HEAP_MAX (256ull * MiB)
#define HEAP_BASE (g_lo + HEAP_OFF)
#define PS4_HEAP_CHUNK (16ull * MiB)
#define PS4_COMMIT_PAGE 0x10000ull
#define PS4_CPU_RUN_MAX (4ull * MiB)
#define PLAT_PS4_VERTEX_HEAP_GROUP (64ull * MiB)
#define PS4_MAP_FIXED 16
#define PS4_WB_ONION 0
#define PS4_PROT_GUEST 0x33
#define RETRI_PS4_CONTIGUOUS_VERTEX_HEAP 1

static const uint64_t g_lo = 1ull << 32;
static _Atomic uint8_t g_commit_bits[(HEAP_OFF + HEAP_MAX) / PS4_COMMIT_PAGE / 8];
static _Atomic uint64_t g_commit_bytes, g_heap_bytes, g_grouped_vertex_heap;
static int groups, pages, releases, import_calls;
static bool reject_group_alloc, reject_group_map, reject_import;

static off_t ps4_sceKernelGetDirectMemorySize(void) { return 5ull << 30; }
static int ps4_sceKernelAllocateDirectMemory(off_t lo, off_t hi, size_t size, size_t align, int flags, off_t *out) {
    assert(lo == 0 && hi > 0 && !(size % align) && flags == PS4_WB_ONION);
    if (size == PLAT_PS4_VERTEX_HEAP_GROUP) {
        groups++;
        if (reject_group_alloc) return -1;
    } else {
        pages++;
    }
    *out = size;
    return 0;
}
static int ps4_sceKernelMapDirectMemory(void **addr, size_t size, int prot, int flags, off_t phys, size_t align) {
    assert((uint64_t)*addr >= g_lo && phys == (off_t)size && align == PS4_COMMIT_PAGE);
    assert(prot == PS4_PROT_GUEST && flags == PS4_MAP_FIXED);
    return reject_group_map && size == PLAT_PS4_VERTEX_HEAP_GROUP ? -1 : 0;
}
static void ps4_sceKernelMunmap(void *addr, size_t len) { (void)addr; (void)len; assert(false); }
static void ps4_sceKernelReleaseDirectMemory(off_t phys, size_t len) { assert(phys == (off_t)len); releases++; }
static void clear_mock(void *ptr, int value, size_t len) { assert(ptr && !value && len); }
#define memset clear_mock
#define tracef(...) assert(false)

typedef uint64_t VkBuffer;
typedef uint64_t VkDeviceMemory;
typedef uint64_t VkDeviceSize;
static int heap_cc;
static uint64_t heap_size = HEAP_MAX;
static uint64_t gmem_heap_size(void) { return heap_size; }
static struct { VkBuffer buf; VkDeviceMemory mem; bool refused; } vertex_heap[HEAP_MAX / PLAT_PS4_VERTEX_HEAP_GROUP];
static uint64_t stat_vertex_heap_tries, stat_vertex_heap_hits;
static bool host_import(uint64_t off, uint64_t size, VkBuffer *buf, VkDeviceMemory *mem, bool bda) {
    assert(off % PLAT_PS4_VERTEX_HEAP_GROUP == 0 && size == PLAT_PS4_VERTEX_HEAP_GROUP && !bda);
    import_calls++;
    if (reject_import) return false;
    *buf = off + 1;
    *mem = off + 2;
    return true;
}
"""
for name in ('page_is_committed', 'plat_ps4_vertex_heap_grouped', 'map_guest_run', 'commit_range_locked'):
    source += function(platform, name)
source += function(renderer, 'ps4_vertex_heap_direct')
source += r"""
int main(void) {
    const uint64_t heap = HEAP_BASE, group = PLAT_PS4_VERTEX_HEAP_GROUP, chunk = PS4_HEAP_CHUNK;
    VkBuffer buf = 0;
    VkDeviceSize off = 0;

    assert(commit_range_locked(heap, heap + group + chunk));
    assert(groups == 1 && pages == 1 && g_heap_bytes == group + chunk);
    assert(plat_ps4_vertex_heap_grouped(0) && !plat_ps4_vertex_heap_grouped(group));
    assert(!plat_ps4_vertex_heap_grouped(1) && !plat_ps4_vertex_heap_grouped(HEAP_MAX));
    assert(page_is_committed(heap + group - PS4_COMMIT_PAGE));
    assert(!page_is_committed(heap + group + chunk));
    assert(ps4_vertex_heap_direct(chunk - 16, 32, &buf, &off) && buf == 1 && off == chunk - 16);
    assert(ps4_vertex_heap_direct(chunk - 32, 64, &buf, &off) && import_calls == 1);
    assert(!ps4_vertex_heap_direct(group - 16, 32, &buf, &off));
    assert(!ps4_vertex_heap_direct(0, 0, &buf, &off));
    assert(!ps4_vertex_heap_direct(UINT64_MAX, 2, &buf, &off));
    heap_cc = 1;
    assert(!ps4_vertex_heap_direct(chunk - 16, 32, &buf, &off));
    heap_cc = 0;
    heap_size = chunk;
    assert(!ps4_vertex_heap_direct(chunk - 16, 32, &buf, &off));
    heap_size = HEAP_MAX;

    assert(commit_range_locked(heap + group, heap + 2 * group));
    assert(groups == 1 && pages == 4 && g_heap_bytes == 2 * group);
    assert(!plat_ps4_vertex_heap_grouped(group));
    reject_group_alloc = true;
    assert(commit_range_locked(heap + 2 * group, heap + 3 * group));
    assert(groups == 2 && pages == 8 && releases == 0 && g_heap_bytes == 3 * group);
    assert(!plat_ps4_vertex_heap_grouped(2 * group));

    reject_group_alloc = false;
    reject_group_map = true;
    assert(commit_range_locked(heap + 3 * group, heap + 4 * group));
    assert(groups == 3 && pages == 12 && releases == 1 && g_heap_bytes == HEAP_MAX);
    assert(!plat_ps4_vertex_heap_grouped(3 * group));

    atomic_fetch_or(&g_grouped_vertex_heap, 8);
    reject_import = true;
    assert(!ps4_vertex_heap_direct(3 * group + chunk - 16, 32, &buf, &off));
    assert(!ps4_vertex_heap_direct(3 * group + chunk - 16, 32, &buf, &off) && import_calls == 2);
    assert(stat_vertex_heap_tries == 2 && stat_vertex_heap_hits == 2);
    puts("PS4 grouped heap mapping, fallback, import bounds and reuse passed");
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    case = Path(tmp) / 'vertex_heap.c'
    exe = case.with_suffix('')
    case.write_text(source)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c17', '-Wall', '-Wextra', '-Werror',
                    '-O2', str(case), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

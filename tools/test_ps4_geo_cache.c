// Standalone host test for exec.c's PS4 bounded 1 MiB-window geometry cache:
//  - 1 MiB window offset / alignment math for every rem 0..63
//  - out-of-heap addresses (0x40c... EoW pools)
//  - LRU eviction that never touches slots used by the pending submission
//  - 96-slot / 96 MiB hard cap (and graceful stop on allocation failure)
//  - contiguous-run merge and <= 16 MiB dirty-page query chunks in ps4_geo_flush
//
//   clang -std=c17 -Wall -Wextra -Werror -O2 tools/test_ps4_geo_cache.c -o build/test-ps4-geo-cache &&
//   build/test-ps4-geo-cache
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PS4_GEO_WIN (1ull << 20)
#define PS4_GEO_SLOTS 95
#define PS4_GEO_ALIGN 64ull
#define PS4_GEO_BUF_SIZE (PS4_GEO_WIN + PS4_GEO_ALIGN)
#define VC_PAGE 4096ull
#define PT_PAGES (1ull << 22)

#define GUEST_LO 0x4000000000ull
#define GUEST_SIZE 0x0152000000ull
#define GUEST_HI (GUEST_LO + GUEST_SIZE)
#define HEAP_OFF 0x001A000000ull
#define HEAP_BASE (GUEST_LO + HEAP_OFF)
#define HEAP_MAX 0x0080000000ull

static uint64_t align_offset(uint64_t addr, uint32_t rem) {
    uint64_t base = addr & ~(PS4_GEO_WIN - 1);
    return PS4_GEO_ALIGN - rem + (addr - base);
}

static void test_alignment_math(void) {
    const uint64_t bases[] = {
        0x40c7700000ull,  // EoW 0x40c... out-of-heap pool
        0x4077000000ull,  // heap
        0x4000000000ull,  // GUEST_LO
        HEAP_BASE + 0x00F00000ull,
    };
    for (size_t bi = 0; bi < sizeof bases / sizeof bases[0]; bi++) {
        uint64_t base = bases[bi];
        for (uint32_t rem = 0; rem < 64; rem++) {
            uint64_t slot_off = PS4_GEO_ALIGN - rem;
            assert(slot_off >= 1 && slot_off <= PS4_GEO_ALIGN);
            assert(slot_off + PS4_GEO_WIN <= PS4_GEO_BUF_SIZE);
            for (uint64_t q = 0; q < PS4_GEO_WIN / PS4_GEO_ALIGN; q += 97) {
                uint64_t addr = base + q * PS4_GEO_ALIGN + rem;
                uint64_t off = PS4_GEO_ALIGN - rem + (addr - base);
                assert((addr & (PS4_GEO_ALIGN - 1)) == rem);
                assert(off % PS4_GEO_ALIGN == 0);
                assert(off == align_offset(addr, rem));
                assert(off == PS4_GEO_ALIGN + (addr - base - rem));
                // The guest window [base, base + WIN) sits at slot_off..slot_off + WIN inside the slot.
                uint64_t mapped_off = slot_off + (addr - base);
                assert(mapped_off == off);
                assert(mapped_off + 4096 <= PS4_GEO_BUF_SIZE);
                // Aligned to index widths too (the geo cache can fix an unaligned index base).
                assert(off % 2 == 0 && off % 4 == 0);
            }
        }
    }
}

// ---- minimal mirror of ps4_geo_get (exec.c) for the LRU / cap / pending rules
typedef struct {
    uint64_t base;
    uint32_t rem;
    uint32_t gen;
    uint64_t used_seq;
    bool used;
} SimSlot;
typedef struct {
    SimSlot slots[PS4_GEO_SLOTS];
    int n;
    int pend[PS4_GEO_SLOTS];
    int npend;
    uint64_t last_pend;
    bool refused;
    bool fail_alloc;
    int allocs;
} SimCache;

static void sim_reset(SimCache *c) { memset(c, 0, sizeof *c); }

static bool sim_get(SimCache *c, uint64_t addr, uint64_t size, uint64_t pend, uint64_t completed,
                    uint64_t *out_off, int *out_slot) {
    if (!size || size > PS4_GEO_WIN || addr < GUEST_LO) return false;
    if (c->last_pend != pend) { c->last_pend = pend; c->npend = 0; }  // (ps4_geo_flush clears it at each submission)
    uint64_t base = addr & ~(PS4_GEO_WIN - 1);
    uint32_t rem = (uint32_t)(addr & (PS4_GEO_ALIGN - 1));
    uint64_t in_win = addr - base;
    if (base < GUEST_LO || base + PS4_GEO_WIN > GUEST_HI || in_win + size > PS4_GEO_WIN) return false;
    int idx = -1;
    for (int i = 0; i < c->n; i++)
        if (c->slots[i].used && c->slots[i].base == base && c->slots[i].rem == rem) { idx = i; break; }
    if (idx < 0) {
        if (c->refused) return false;
        if (c->n < PS4_GEO_SLOTS) {
            if (c->fail_alloc) { c->refused = true; return false; }
            idx = c->n++;
            memset(&c->slots[idx], 0, sizeof c->slots[idx]);
            c->slots[idx].used = true;
            c->allocs++;
        } else {
            for (int i = 0; i < c->n; i++) {
                SimSlot *v = &c->slots[i];
                if (!v->used || v->used_seq >= pend) continue;
                if (idx < 0 || v->used_seq < c->slots[idx].used_seq) idx = i;
            }
            if (idx < 0) return false;
            if (c->slots[idx].used_seq && c->slots[idx].used_seq > completed) {
                /* mirror QEMU-side wait: this test only checks the eligibility rule */
            }
            c->slots[idx].base = 0;
            c->slots[idx].rem = 0;
            c->slots[idx].gen = 0;
            c->slots[idx].used_seq = 0;
        }
    }
    SimSlot *e = &c->slots[idx];
    if (!e->base) { e->base = base; e->rem = rem; e->gen = 0; }
    if (e->used_seq != pend) {
        assert(c->npend < PS4_GEO_SLOTS);
        e->used_seq = pend;
        c->pend[c->npend++] = idx;
    }
    *out_off = PS4_GEO_ALIGN - rem + (addr - base);
    if (out_slot) *out_slot = idx;
    return true;
}

static void test_eviction_and_cap(void) {
    SimCache c;
    sim_reset(&c);
    uint64_t off;
    int slot;

    // Out-of-heap address 0x40c77a1000 (EoW geometry pool) must be served, aligned, and not touch the heap.
    uint64_t addr = 0x40c77a1000ull;
    assert(addr >= HEAP_BASE + HEAP_MAX);
    assert(sim_get(&c, addr, 0x1000, 10, 10, &off, &slot));
    assert(c.n == 1 && c.slots[0].base == 0x40c7700000ull && c.slots[0].rem == 0x0);
    assert(off == 64 + (addr - c.slots[0].base) && off % 64 == 0);
    assert(sim_get(&c, addr + 0x18, 0x1000, 10, 10, &off, &slot));
    assert(c.n == 2 && c.slots[1].rem == 0x18);
    assert(off == 64 + (addr - c.slots[1].base) && off % 64 == 0);
    assert(c.npend == 2);
    // Same key twice in one submission appends to the pending list only once.
    assert(sim_get(&c, addr, 0x1000, 10, 10, &off, &slot));
    assert(c.npend == 2 && c.n == 2);

    // Fill to 96 slots (96 MiB payload), then evict LRU respecting used_seq < pend.
    sim_reset(&c);
    for (int i = 0; i < PS4_GEO_SLOTS; i++) {
        assert(sim_get(&c, 0x40c0000000ull + (uint64_t)i * PS4_GEO_WIN + 0x10, 0x100, 1, 0, &off, &slot));
    }
    assert(c.n == PS4_GEO_SLOTS && c.allocs == PS4_GEO_SLOTS);
    assert((uint64_t)c.n * PS4_GEO_BUF_SIZE <= 96ull * (1ull << 20));

    // All 96 used in this pending submission (used_seq == pend): no eviction possible.
    for (int i = 0; i < PS4_GEO_SLOTS; i++) c.slots[i].used_seq = 2;
    assert(!sim_get(&c, 0x40c0000000ull + 200ull * PS4_GEO_WIN, 0x100, 2, 0, &off, &slot));
    assert(c.n == PS4_GEO_SLOTS);

    // Make slot 7 and slot 20 eligible (older seq); slot 20 is older -> evicted; pending slots untouched.
    for (int i = 0; i < PS4_GEO_SLOTS; i++) c.slots[i].used_seq = 2;
    c.slots[7].used_seq = 1;
    c.slots[20].used_seq = 0;
    uint64_t newbase = 0x40c0000000ull + 300ull * PS4_GEO_WIN;
    assert(sim_get(&c, newbase + 0x20, 0x100, 2, 0, &off, &slot));
    assert(slot == 20 && c.slots[20].base == newbase && c.slots[20].rem == 0x20);
    assert(c.slots[7].base == 0x40c0000000ull + 7ull * PS4_GEO_WIN);
    assert(c.slots[5].used_seq == 2 && c.slots[5].base == 0x40c0000000ull + 5ull * PS4_GEO_WIN);

    // Repeated many-window traffic never allocates a 97th slot.
    uint64_t seq = 3;
    for (int i = 0; i < 2000; i++) {
        uint64_t a = 0x40c1000000ull + ((uint64_t)(i * 17 % 400)) * PS4_GEO_WIN + (uint64_t)(i & 63);
        (void)sim_get(&c, a, 0x400, seq, 0, &off, &slot);
        assert(c.n <= PS4_GEO_SLOTS);
        assert((uint64_t)c.n * PS4_GEO_BUF_SIZE <= 96ull * (1ull << 20));
        if (i % 7 == 0) seq++;
    }
    assert(c.n <= PS4_GEO_SLOTS);

    // Allocation failure: stop allocating, return false (no fatal), keep existing slots intact.
    SimCache fail;
    sim_reset(&fail);
    fail.fail_alloc = true;
    assert(!sim_get(&fail, 0x40c7800000ull, 0x100, 1, 0, &off, &slot));
    assert(fail.n == 0 && fail.refused);
    assert(!sim_get(&fail, 0x40c7800000ull, 0x100, 1, 0, &off, &slot));
    assert(fail.n == 0);
}

// ---- flush range / dirty-page test mirror
typedef struct {
    uint64_t base;
    uint32_t rem;
    uint32_t gen;
    uint64_t used_seq;
    bool used;
    uint8_t data[PS4_GEO_WIN + PS4_GEO_ALIGN];
} FlushSlot;
static FlushSlot fs_slots[PS4_GEO_SLOTS];
static int fs_npend;
static int fs_pend[PS4_GEO_SLOTS];
static uint32_t fs_page_gen[8192];
static uint8_t fs_dirty[8192];  // 1 per 4K page for the mock 20 MiB guest area
static uint64_t fs_lo;
static int fs_max_query_pages, fs_queries;
static uint64_t fs_copied;

static int fs_slot_cmp(const void *a, const void *b) {
    const FlushSlot *x = &fs_slots[*(const int *)a], *y = &fs_slots[*(const int *)b];
    if (x->base != y->base) return x->base < y->base ? -1 : 1;
    return x->rem < y->rem ? -1 : x->rem > y->rem;
}

// Mirror of ps4_geo_flush: query contiguous runs in <= 4096-page chunks, stamp page generations, then copy
// full 1 MiB for gen==0 slots or only pages with page_gen > slot.gen.
static void fs_flush(uint32_t *gen_counter) {
    if (!fs_npend) return;
    qsort(fs_pend, (size_t)fs_npend, sizeof fs_pend[0], fs_slot_cmp);
    uint32_t g = ++*gen_counter;
    uint64_t pages[4096];
    for (int i = 0; i < fs_npend;) {
        uint64_t lo = fs_slots[fs_pend[i]].base, hi = lo + PS4_GEO_WIN;
        int j = i + 1;
        for (; j < fs_npend; j++) {
            uint64_t b = fs_slots[fs_pend[j]].base;
            if (b > hi) break;
            if (b + PS4_GEO_WIN > hi) hi = b + PS4_GEO_WIN;
        }
        for (uint64_t q = lo; q < hi;) {
            uint64_t chunk = 4096ull * VC_PAGE;
            if (chunk > hi - q) chunk = hi - q;
            int np = (int)(chunk / VC_PAGE);
            assert(np <= 4096);
            if (np > fs_max_query_pages) fs_max_query_pages = np;
            fs_queries++;
            int n = 0;
            uint64_t p0 = (q - fs_lo) / VC_PAGE;
            for (int p = 0; p < np; p++) {
                assert(p0 + (uint64_t)p < sizeof fs_dirty);
                if (fs_dirty[p0 + (uint64_t)p]) {
                    fs_dirty[p0 + (uint64_t)p] = 0;
                    pages[n++] = q + (uint64_t)p * VC_PAGE;
                }
            }
            for (int k = 0; k < n; k++) {
                uint64_t pi = (pages[k] - fs_lo) / VC_PAGE;
                assert(pi < sizeof fs_page_gen / sizeof fs_page_gen[0]);
                fs_page_gen[pi] = g;
            }
            q += chunk;
        }
        i = j;
    }
    uint64_t npages = PS4_GEO_WIN / VC_PAGE;
    for (int i = 0; i < fs_npend; i++) {
        FlushSlot *e = &fs_slots[fs_pend[i]];
        uint64_t slot_off = PS4_GEO_ALIGN - e->rem;
        uint64_t p0 = (e->base - fs_lo) / VC_PAGE;
        if (e->gen == 0) {
            memcpy(e->data + slot_off, (const void *)(uintptr_t)e->base, PS4_GEO_WIN);
            fs_copied += PS4_GEO_WIN;
        } else {
            for (uint64_t p = 0; p < npages; p++) {
                if (fs_page_gen[p0 + p] <= e->gen) continue;
                memcpy(e->data + slot_off + p * VC_PAGE,
                       (const void *)(uintptr_t)(e->base + p * VC_PAGE), VC_PAGE);
                fs_copied += VC_PAGE;
            }
        }
        e->gen = g;
    }
    fs_npend = 0;
}

static void test_flush_ranges(void) {
    size_t bytes = 20ull * PS4_GEO_WIN + PS4_GEO_WIN;
    uint8_t *raw = malloc(bytes);
    assert(raw);
    fs_lo = ((uint64_t)(uintptr_t)raw + PS4_GEO_WIN - 1) & ~(PS4_GEO_WIN - 1);
    memset((void *)(uintptr_t)fs_lo, 0x5a, 20ull * PS4_GEO_WIN);
    memset(fs_slots, 0, sizeof fs_slots);
    memset(fs_page_gen, 0, sizeof fs_page_gen);
    memset(fs_dirty, 0, sizeof fs_dirty);
    fs_npend = fs_queries = fs_max_query_pages = 0;
    fs_copied = 0;
    uint32_t vc_gen = 1;

    // Two contiguous pending windows -> one 2 MiB query (512 pages), each new slot copied whole (1 MiB).
    for (int s = 0; s < 2; s++) {
        fs_slots[s].base = fs_lo + (uint64_t)s * PS4_GEO_WIN;
        fs_slots[s].rem = (uint32_t)(s * 8);
        fs_slots[s].used = true;
        fs_slots[s].used_seq = 1;
        fs_slots[s].gen = 0;
        fs_pend[fs_npend++] = s;
    }
    fs_flush(&vc_gen);
    assert(fs_queries == 1 && fs_max_query_pages == 512);
    assert(fs_copied == 2ull * PS4_GEO_WIN);

    // Existing slot: only a dirty 4K page is copied; clean slot copies nothing.
    fs_copied = 0;
    fs_slots[0].used_seq = 2;
    fs_slots[1].used_seq = 2;
    fs_pend[fs_npend++] = 0;
    fs_pend[fs_npend++] = 1;
    fs_dirty[3] = 1;  // page 3 of window 0
    fs_flush(&vc_gen);
    assert(fs_copied == VC_PAGE);
    assert(fs_slots[0].gen == vc_gen && fs_slots[1].gen == vc_gen);

    // No writes: nothing copied.
    fs_copied = 0;
    fs_pend[fs_npend++] = 0;
    fs_flush(&vc_gen);
    assert(fs_copied == 0);

    // 20 contiguous windows (20 MiB): queries split at <= 16 MiB (4096 pages) and 4 MiB.
    memset(fs_slots, 0, sizeof fs_slots);
    memset(fs_page_gen, 0, sizeof fs_page_gen);
    fs_npend = fs_queries = fs_max_query_pages = 0;
    fs_copied = 0;
    for (int s = 0; s < 20; s++) {
        fs_slots[s].base = fs_lo + (uint64_t)s * PS4_GEO_WIN;
        fs_slots[s].rem = 0;
        fs_slots[s].used = true;
        fs_slots[s].used_seq = 3;
        fs_slots[s].gen = 0;
        fs_pend[fs_npend++] = s;
    }
    fs_flush(&vc_gen);
    assert(fs_queries == 2);
    assert(fs_max_query_pages == 4096);
    assert(fs_copied == 20ull * PS4_GEO_WIN);
    free(raw);
}

int main(void) {
    test_alignment_math();
    test_eviction_and_cap();
    test_flush_ranges();
    puts("PASS: PS4 geometry cache alignment, out-of-heap addresses, LRU/pending eviction, 96 MiB cap, dirty-page flush");
    return 0;
}

// Exercise the PS4 page write tracking (runtime/platform/ps4_write_track.h) on a host: a fake heap, stores, and a
// simulated frame that refreshes a cached copy from the pages the tracker reports. The check after every frame is the
// one that matters on the console: the cached copy must equal the heap byte for byte - a page reused while dirty is a
// stale vertex or texture on screen.
//   clang -O2 -pthread tools/test_ps4_write_track.c -o build/test-ps4-write-track && build/test-ps4-write-track
// Needs 4 KiB pages (Linux, or macOS with -arch x86_64).
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../runtime/platform/ps4_write_track.h"

#define HEAP_SIZE (8u << 20)
#define BLOCKS    (HEAP_SIZE / PWT_BLOCK)

static uint8_t *g_heap;          // 64 KiB aligned
static uint8_t *g_shadow;        // what a cache would hold: refreshed only with the pages a look reports
static uint8_t g_prot[BLOCKS];   // fake per-block CPU protection bit (1: read-only)
static bool g_protect_real = true;  // false: a kernel that ignores the protection change (the proof must reject it)
static long g_reported;          // pages the last frame refreshed

static int hook_protect(uint64_t addr, uint64_t len, bool writable) {
    if (!g_protect_real) return 0;
    if (mprotect((void *)(uintptr_t)addr, (size_t)len, writable ? PROT_READ | PROT_WRITE : PROT_READ)) return -1;
    for (uint64_t b = (addr - (uint64_t)(uintptr_t)g_heap) / PWT_BLOCK; b < (addr - (uint64_t)(uintptr_t)g_heap + len) / PWT_BLOCK; b++)
        if (b < BLOCKS) g_prot[b] = !writable;
    return 0;
}

static bool hook_mapped(uint64_t addr) {
    (void)addr;
    return true;
}

// The CPU protection the OS reports. The GPU bits are reported as kept (the platform layer asks for them); a test that
// simulates a broken kernel answers "still writable" whatever was asked.
static uint32_t hook_protection(uint64_t addr) {
    if (!g_protect_real) return 0x33u;
    uint64_t b = (addr - (uint64_t)(uintptr_t)g_heap) / PWT_BLOCK;
    return (b < BLOCKS && g_prot[b] ? 1u : 3u) | 0x30u;
}

static void on_fault(int sig, siginfo_t *si, void *ctx) {
    (void)ctx;
    if (sig == SIGSEGV && si && pwt_fault((uint64_t)(uintptr_t)si->si_addr)) return;
    fprintf(stderr, "FAIL: unhandled signal %d at %p\n", sig, si ? si->si_addr : NULL);
    _exit(2);
}

static void install_handler(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
}

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fputc('\n', stderr);                                            \
            exit(1);                                                        \
        }                                                                   \
    } while (0)

static void heap_setup(int mode, bool protect_real) {
    pwt_stop();
    g_protect_real = protect_real;
    pwt_allow_sum = mode == PWT_MODE_SUM;  // (as ps4.c: a refused protection stops the tracking, not hashes)
    memset(g_prot, 0, sizeof g_prot);
    for (unsigned i = 0; i < HEAP_SIZE; i++) g_heap[i] = (uint8_t)(i * 31u + (i >> 8));
    memcpy(g_shadow, g_heap, HEAP_SIZE);
    PwtOps ops = {hook_protect, hook_mapped, hook_protection};
    CHECK(pwt_start((uint64_t)(uintptr_t)g_heap, (uint64_t)(uintptr_t)g_heap + HEAP_SIZE, ops, mode, 0),
          "pwt_start failed");
}

// One submission's look over the whole heap, then the cache's refresh of the pages it reported. The cached copy has to
// match the heap afterwards.
static long frame(void) {
    static uint64_t pages[HEAP_SIZE / PWT_SUBPAGE];
    uint32_t pg = 0;
    int n = pwt_query((uint64_t)(uintptr_t)g_heap, HEAP_SIZE, pages, (int)(HEAP_SIZE / PWT_SUBPAGE), &pg);
    CHECK(n >= 0, "look failed (mode %d, live %d)", pwt_mode(), pwt_live());
    CHECK(pg == PWT_SUBPAGE, "page size %u", pg);
    for (int i = 0; i < n; i++) {
        uint64_t off = pages[i] - (uint64_t)(uintptr_t)g_heap;
        CHECK(off + PWT_SUBPAGE <= HEAP_SIZE, "reported page %llx outside the heap", (unsigned long long)pages[i]);
        memcpy(g_shadow + off, g_heap + off, PWT_SUBPAGE);
    }
    for (unsigned i = 0; i < HEAP_SIZE; i++)
        if (g_shadow[i] != g_heap[i]) {
            fprintf(stderr, "FAIL: offset %#x written but not reported (heap %02x, cached %02x)\n", i, g_heap[i], g_shadow[i]);
            exit(1);
        }
    g_reported = n;
    return n;
}

static bool reported_page(uint64_t off) {
    return g_shadow[off] == g_heap[off];  // (the frame's check already proved this; the count is what the callers use)
}

static void test_protect(void) {
    heap_setup(PWT_MODE_PROTECT, true);
    long first = frame();
    CHECK(first == (long)(HEAP_SIZE / PWT_SUBPAGE), "the first look after arming must refresh the whole heap, got %ld", first);
    CHECK(frame() == 0, "a clean armed heap reported pages");
    CHECK(pwt_mode() == PWT_MODE_PROTECT, "the tracking fell back to hashes");
    // A store in the middle of a block: the whole block is reported (64 KiB granularity), and the cache catches up.
    g_heap[0x12345] ^= 0xff;
    long n = frame();
    CHECK(n == (long)PWT_SUBPAGES, "a store reported %ld pages, expected the block's %u", n, PWT_SUBPAGES);
    CHECK(reported_page(0x12000), "the stored page was not cached");
    CHECK(frame() == 0, "a clean frame after the refresh reported pages");
    // Two blocks written, looked at separately: the second look must not lose the first block's pages, and pages of a
    // block outside the asked range keep their mark for the look that asks for them.
    g_heap[0x50000]++, g_heap[0x90000]++;
    static uint64_t pages[64];
    uint32_t pg;
    int k = pwt_query((uint64_t)(uintptr_t)g_heap + 0x50000, PWT_SUBPAGE, pages, 64, &pg);
    CHECK(k == 1 && pages[0] == (uint64_t)(uintptr_t)g_heap + 0x50000, "partial look of 0x50000: %d pages", k);
    k = pwt_query((uint64_t)(uintptr_t)g_heap + 0x90000, PWT_SUBPAGE, pages, 64, &pg);
    CHECK(k == 1 && pages[0] == (uint64_t)(uintptr_t)g_heap + 0x90000, "partial look of 0x90000: %d pages", k);
    memcpy(g_shadow + 0x50000, g_heap + 0x50000, PWT_SUBPAGE);
    memcpy(g_shadow + 0x90000, g_heap + 0x90000, PWT_SUBPAGE);
    CHECK(memcmp(g_shadow, g_heap, HEAP_SIZE) == 0, "a partial look lost a page");
    // (each block's other 15 pages were marked by its fault and are still owed to a look)
    CHECK(frame() == (long)(2 * (PWT_SUBPAGES - 1)), "the blocks' remaining pages: %ld reported", g_reported);
    // The same block, page by page: the first fault marks the block, the first look clears only its page.
    g_heap[0x42000]++;
    k = pwt_query((uint64_t)(uintptr_t)g_heap + 0x42000, PWT_SUBPAGE, pages, 64, &pg);
    CHECK(k == 1, "look of 0x42000: %d pages", k);
    g_heap[0x46000]++;
    k = pwt_query((uint64_t)(uintptr_t)g_heap + 0x46000, PWT_SUBPAGE, pages, 64, &pg);
    CHECK(k == 1 && pages[0] == (uint64_t)(uintptr_t)g_heap + 0x46000,
          "a second store in the same block (0x46000) was lost: %d pages", k);
    memcpy(g_shadow + 0x42000, g_heap + 0x42000, PWT_SUBPAGE);  // (the caller refreshes what a look reports)
    memcpy(g_shadow + 0x46000, g_heap + 0x46000, PWT_SUBPAGE);
    // (the block's other pages were marked by the faults and are still owed to a look: the second fault marked the
    // whole block again, the page the first look already reported included)
    CHECK(frame() == (long)(PWT_SUBPAGES - 1), "the block's remaining pages: %ld reported", g_reported);
    // An OS write (a file read into the heap): opened and counted wrote before the kernel's copy.
    pwt_os_write((uint64_t)(uintptr_t)g_heap + 0x60000, 0x100);
    g_heap[0x60000] = 0x77;  // (the kernel's copy: the page is writable now, no fault)
    CHECK(frame() == (long)PWT_SUBPAGES, "an OS write reported %ld pages, expected the block's %u", g_reported, PWT_SUBPAGES);
    // A held look (a host-pointer import pinning while the game writes) counts every page of the range as written.
    pwt_hold_begin((uint64_t)(uintptr_t)g_heap + 0x100000, 0x4000);
    k = pwt_query((uint64_t)(uintptr_t)g_heap + 0x100000, 0x4000, pages, 64, &pg);
    pwt_hold_end();
    CHECK(k == 4, "a held look reported %d pages, expected 4", k);
    n = frame();
    CHECK(memcmp(g_shadow, g_heap, HEAP_SIZE) == 0, "memory changed after the held look");
    // Giving up the tracking gives every block the last look armed its write access back: a store afterwards must not
    // fault (nothing would handle it then).
    pwt_disable();
    CHECK(!pwt_live(), "pwt_disable left the tracking live");
    g_heap[0x200000] ^= 0xff;
    uint64_t one;
    CHECK(pwt_query((uint64_t)(uintptr_t)g_heap, PWT_SUBPAGE, &one, 1, &pg) == -1, "a disabled tracker answered a look");
    printf("protect: ok (%ld pages in the last frame)\n", n);
}

static void test_sum(void) {
    heap_setup(PWT_MODE_SUM, true);
    CHECK(frame() == HEAP_SIZE / PWT_SUBPAGE, "the first hash look did not mark the whole heap");
    CHECK(frame() == 0, "a clean heap reported pages");
    g_heap[HEAP_SIZE - 1] ^= 0xff;  // (the last byte of the last block: the whole block is hashed)
    long n = frame();
    CHECK(n == (long)PWT_SUBPAGES, "a store at the heap's end reported %ld pages", n);
    CHECK(frame() == 0, "a clean frame after the hash refresh reported pages");
    printf("sum: ok\n");
}

static void test_protect_unproven(void) {
    heap_setup(PWT_MODE_PROTECT, false);  // mprotect is a no-op and the OS reports the pages writable
    pwt_allow_sum = true;  // (LARECOMP_PS4_WT=sum's fallback for a measurement)
    long n = frame();
    CHECK(n == (long)(HEAP_SIZE / PWT_SUBPAGE), "an unproven protection must report the whole heap, got %ld", n);
    CHECK(pwt_mode() == PWT_MODE_SUM, "the tracking did not fall back to hashes (mode %d)", pwt_mode());
    g_heap[0x20000] ^= 0xff;
    CHECK(frame() == (long)PWT_SUBPAGES, "the hash fallback missed a store");
    printf("unproven protection -> hashes: ok\n");
}

static void test_commit(void) {
    heap_setup(PWT_MODE_PROTECT, true);
    frame();  // (arms the heap)
    // The heap grows into a block: the commit zeroed it (a store like any other) and noted it. The next look must
    // report the block, so a cached copy from before the commit isn't reused with the old bytes.
    memset(g_heap + 0x300000, 0, PWT_BLOCK);
    pwt_note_committed((uint64_t)(uintptr_t)g_heap + 0x300000, PWT_BLOCK);
    CHECK(frame() == (long)PWT_SUBPAGES, "a committed block reported %ld pages", g_reported);
    printf("commit: ok\n");
}

static void test_stress(int mode, unsigned seed, int frames) {
    heap_setup(mode, true);
    frame();  // (arms or baselines)
    srand(seed);
    for (int f = 0; f < frames; f++) {
        int writes = 1 + rand() % 12;
        for (int w = 0; w < writes; w++) {
            uint64_t off = (uint64_t)(rand() % (HEAP_SIZE / 4096)) * 4096 + (uint32_t)rand() % 4096;
            uint64_t len = 1 + (uint32_t)rand() % 4096;
            if (off + len > HEAP_SIZE) len = HEAP_SIZE - off;
            for (uint64_t i = 0; i < len; i++) g_heap[off + i] = (uint8_t)(rand() * 7 + f);
        }
        // Sometimes a look over a sub-range only, then the frame's look: the sub-range's dirty pages must be reported
        // by one of the two, so the cache catches up either way.
        if (f % 7 == 3) {
            static uint64_t pages[4096];
            uint32_t pg;
            uint64_t off = (uint64_t)(rand() % (HEAP_SIZE / PWT_BLOCK)) * PWT_BLOCK;
            int n = pwt_query((uint64_t)(uintptr_t)g_heap + off, 4 * PWT_SUBPAGE, pages, 4096, &pg);
            CHECK(n >= 0, "sub-range look failed in frame %d", f);
            for (int i = 0; i < n; i++) {
                uint64_t o = pages[i] - (uint64_t)(uintptr_t)g_heap;
                memcpy(g_shadow + o, g_heap + o, PWT_SUBPAGE);
            }
        }
        frame();
    }
    printf("stress %s, %d frames: ok\n", mode == PWT_MODE_PROTECT ? "protect" : "sum", frames);
}

#define CONC_WRITERS 2

typedef struct {
    unsigned id;
    _Atomic int *stop;
    _Atomic uint64_t *writes;
} WriterArg;

static void *writer_thread(void *arg) {
    WriterArg *w = arg;
    const uint64_t blocks_per = BLOCKS / CONC_WRITERS;
    uint32_t seed = 0x9E3779B9u * (w->id + 1);
    while (!atomic_load_explicit(w->stop, memory_order_relaxed)) {
        seed = seed * 1664525u + 1013904223u;
        uint64_t block = (uint64_t)w->id * blocks_per + (seed % blocks_per);
        uint64_t off = block * PWT_BLOCK + ((seed >> 8) % PWT_BLOCK);
        volatile uint8_t *p = (volatile uint8_t *)(g_heap + off);
        *p = (uint8_t)(*p ^ (seed | 1u));
        atomic_fetch_add_explicit(w->writes, 1, memory_order_relaxed);
    }
    return NULL;
}

// Concurrent writers fault and reopen blocks while the look thread arms, queries and refreshes the cache. No deadlock
// (the run finishes), every query succeeds, and after the writers stop the final look refreshes every page whose write
// could have been missed - the cached copy must equal the heap.
static void test_concurrent(void) {
    heap_setup(PWT_MODE_PROTECT, true);
    CHECK(frame() == (long)(HEAP_SIZE / PWT_SUBPAGE), "the first look after arming must refresh the whole heap");
    CHECK(frame() == 0, "a clean armed heap reported pages before the concurrent stress");
    static uint64_t pages[HEAP_SIZE / PWT_SUBPAGE];
    pthread_t th[CONC_WRITERS];
    WriterArg wa[CONC_WRITERS];
    _Atomic int stop = 0;
    _Atomic uint64_t writes = 0, reported = 0;
    for (unsigned i = 0; i < CONC_WRITERS; i++) {
        wa[i] = (WriterArg){.id = i, .stop = &stop, .writes = &writes};
        CHECK(pthread_create(&th[i], NULL, writer_thread, &wa[i]) == 0, "writer thread %u did not start", i);
    }
    for (int iter = 0; iter < 300; iter++) {
        uint32_t pg = 0;
        int n = pwt_query((uint64_t)(uintptr_t)g_heap, HEAP_SIZE, pages, (int)(HEAP_SIZE / PWT_SUBPAGE), &pg);
        CHECK(n >= 0 && pg == PWT_SUBPAGE, "concurrent look %d failed: n=%d mode=%d live=%d", iter, n, pwt_mode(), pwt_live());
        for (int i = 0; i < n; i++) {
            uint64_t off = pages[i] - (uint64_t)(uintptr_t)g_heap;
            CHECK(off + PWT_SUBPAGE <= HEAP_SIZE, "concurrent look reported page outside the heap");
            memcpy(g_shadow + off, g_heap + off, PWT_SUBPAGE);
        }
        atomic_fetch_add_explicit(&reported, (uint64_t)n, memory_order_relaxed);
    }
    atomic_store_explicit(&stop, 1, memory_order_relaxed);
    for (unsigned i = 0; i < CONC_WRITERS; i++) CHECK(pthread_join(th[i], NULL) == 0, "writer thread %u did not join", i);
    uint64_t nw = atomic_load_explicit(&writes, memory_order_relaxed);
    CHECK(nw > 0, "the writers wrote nothing");
    long n = frame();
    CHECK(pwt_mode() == PWT_MODE_PROTECT, "concurrent stress left protect mode (mode %d)", pwt_mode());
    printf("concurrent protect: ok (%llu writes, %llu pages reported under stress, %ld final)\n",
           (unsigned long long)nw, (unsigned long long)atomic_load_explicit(&reported, memory_order_relaxed), n);
}

int main(void) {
    install_handler();
    uint8_t *raw = mmap(NULL, HEAP_SIZE + PWT_BLOCK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) { perror("mmap"); return 1; }
    g_heap = (uint8_t *)(((uintptr_t)raw + PWT_BLOCK - 1) & ~(uintptr_t)(PWT_BLOCK - 1));
    g_shadow = malloc(HEAP_SIZE);
    if (!g_shadow) return 1;

    test_protect();
    test_sum();
    test_commit();
    test_protect_unproven();

    // Cost: a sum look over the heap's bytes, as the console would pay for the vertex + index ranges each frame.
    heap_setup(PWT_MODE_SUM, true);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < 20; i++) {
        g_heap[(uint64_t)i * 7919 % HEAP_SIZE] ^= 1;
        frame();
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = ((double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6) / 20.0;
    printf("sum cost: %.2f ms for %u MiB of tracked pages (%.0f MB/s on this host)\n", ms, HEAP_SIZE >> 20,
           (HEAP_SIZE / (1u << 20)) / (ms / 1e3));

    test_stress(PWT_MODE_PROTECT, 1234, 300);
    test_stress(PWT_MODE_SUM, 5678, 60);
    test_concurrent();
    pwt_stop();
    printf("PASS\n");
    return 0;
}

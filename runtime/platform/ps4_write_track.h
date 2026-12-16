// PS4 page write tracking for the guest heap (platform/ps4.c), on its own so tools/test_ps4_write_track.c can run it
// on a host. Its answers feed plat_written_pages: which heap pages the CPU wrote since a range was last looked at,
// asked at submission by the vertex cache (exec.c vc_flush) and by the texture upload checks (vk_pages_changed).
//
// Blocks of 64 KiB, each tracked in 4 KiB pages (the vertex cache's page): 64 KiB is both the granularity the Orbis
// kernel commits direct memory in (ps4.c PS4_COMMIT_PAGE) and the coarsest page size the port runs on, so arming a
// block never depends on the kernel rounding a protection change outward. A store anywhere in a block marks the whole
// block written: at most 15 pages are copied that didn't change, never one that did.
//
// Two ways to see a store:
// - PWT_MODE_PROTECT (default): the block is protected read-only for the CPU and stays fully accessible to the GPU
//   (ps4.c keeps the GPU's protection bits). The CPU's first store faults; ps4.c's SIGSEGV handler calls pwt_fault,
//   which marks the block written and gives it its write access back. One fault per written block and look, none
//   for a block nobody wrote. This is exact: a store that the CPU completes is marked before it completes.
// - PWT_MODE_SUM: no protection, a 64-bit content hash per block compared at each look (the whole block by default;
//   LARECOMP_PS4_WT_SAMPLE hashes only that many leading bytes, which can miss a store and is for measurement only).
//   For consoles where a protection fault doesn't reach the handler intact. Cost: every look reads every tracked
//   block, so the queried bytes cross the memory bus a second time (13.7 MiB of vertices and indices a frame on the
//   PS4 Slim: 210 blocks, roughly 1-2 ms of a Jaguar core at 5-8 GB/s, against the 12 MiB a frame the copies it
//   saves would memcpy anyway). The log reports the measured time at run time.
//
// Either way the answer is conservative: a page is reported written if a store in its block was seen at any time since
// the last look that reported it, dirty bits for pages outside the looked range are kept for the range that asks for
// them later, and every failure (mprotect refused, untracked pages) disables the tracking, after which
// plat_written_pages says -1 and callers treat the range as written (copies, uploads: the safe side).

#pragma once
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef __ORBIS__
#include <sched.h>
#endif

#define PWT_BLOCK    65536ull  // protection and dirty granularity
#define PWT_SUBPAGE  4096ull   // the page the callers track (exec.c VC_PAGE)
#define PWT_SUBPAGES 16u
#define PWT_ALL      0xFFFFu

enum { PWT_MODE_OFF, PWT_MODE_PROTECT, PWT_MODE_SUM };
enum { PWT_LOCAL, PWT_ARMED, PWT_RELEASING, PWT_OPEN };  // (LOCAL: never protected, writable)

// What the platform layer provides. protect: 0 on success, the block writable / read-only for the CPU (the GPU's
// access must stay as it was). mapped: false where the range isn't backed yet (left alone; its pages count written).
// protection: the OS's current protection bits for an address, 0 when it can't tell (then PWT_MODE_PROTECT isn't
// trusted and the tracking falls back to hashes).
typedef struct {
    int (*protect)(uint64_t addr, uint64_t len, bool writable);
    bool (*mapped)(uint64_t addr);
    uint32_t (*protection)(uint64_t addr);
} PwtOps;

static struct {
    PwtOps ops;
    uint64_t lo, hi;
    uint32_t blocks;
    _Atomic uint8_t *state;   // (PWT_MODE_PROTECT: one per block)
    _Atomic uint16_t *dirty;  // one bit per 4 KiB page
    _Atomic uint64_t *sum;    // (PWT_MODE_SUM)
    _Atomic uint8_t *sum_ok;
    _Atomic int mode;
    uint32_t sample;
} pwt = {.mode = PWT_MODE_OFF};
static _Atomic int pwt_lock_, pwt_inflight_, pwt_hold_, pwt_live_ = 1, pwt_proven_;
static _Atomic uint64_t pwt_faults_, pwt_arms_, pwt_queries_, pwt_hashed_;
static bool pwt_allow_sum = true;  // (ps4.c LARECOMP_PS4_WT=mprotect: no silent fallback to hashes)

static void pwt_backoff(int *spins) {
    if ((*spins)++ < 64) {
#if defined(__x86_64__) || defined(__i386__)
        __asm__ volatile("pause");
#else
        atomic_signal_fence(memory_order_seq_cst);
#endif
    } else {
        nanosleep(&(struct timespec){0, 50000}, NULL);
    }
}

// Async-signal-safe backoff for pwt_fault() inside the SIGSEGV handler (never calls libc nanosleep).
static void pwt_fault_backoff(int *spins) {
    if ((*spins)++ < 64) {
#if defined(__x86_64__) || defined(__i386__)
        __asm__ volatile("pause");
#else
        atomic_signal_fence(memory_order_seq_cst);
#endif
    } else {
#ifdef __ORBIS__
        extern int32_t ps4_sceKernelUsleep(uint32_t us) __asm__("sceKernelUsleep");
        ps4_sceKernelUsleep(50);
#else
        sched_yield();
#endif
    }
}

static void pwt_lock(void) {
    int spins = 0;
    while (atomic_exchange_explicit(&pwt_lock_, 1, memory_order_acquire)) pwt_backoff(&spins);
}
static void pwt_unlock(void) { atomic_store_explicit(&pwt_lock_, 0, memory_order_release); }

static bool pwt_live(void) { return atomic_load_explicit(&pwt.mode, memory_order_acquire) != PWT_MODE_OFF && atomic_load(&pwt_live_); }
static int pwt_mode(void) { return atomic_load_explicit(&pwt.mode, memory_order_acquire); }

// Give every block the last look armed its write access back. Called with the query lock held, before the tracking is
// given up: a page left read-only with nothing handling its fault would end the process on the game's next store.
static void pwt_quiesce(void) {
    if (!pwt.state) return;
    for (uint32_t b = 0; b < pwt.blocks; b++)
        if (atomic_load(&pwt.state[b]) == PWT_ARMED) {
            pwt.ops.protect(pwt.lo + (uint64_t)b * PWT_BLOCK, PWT_BLOCK, true);
            atomic_store(&pwt.state[b], PWT_OPEN);
        }
}
static void pwt_disable_locked(void) {
    pwt_quiesce();
    atomic_store(&pwt_live_, 0);
}
static void pwt_disable(void) {
    pwt_lock();
    pwt_disable_locked();
    pwt_unlock();
}

static void pwt_mark(uint32_t b, uint16_t mask) { atomic_fetch_or(&pwt.dirty[b], mask); }

static uint16_t pwt_mask(uint64_t base, uint64_t a, uint64_t z) {
    uint32_t first = (uint32_t)((a - base) / PWT_SUBPAGE), last = (uint32_t)((z - 1 - base) / PWT_SUBPAGE);
    uint32_t m = (last >= PWT_SUBPAGES - 1 ? PWT_ALL : ((1u << (last + 1)) - 1)) & ~((1u << first) - 1);
    return (uint16_t)m;
}

// A block's write access, marking it written: the fault handler, plat_os_write and the fallback paths.
static void pwt_open(uint32_t b) {
    int spins = 0;
    for (;;) {
        uint8_t st = atomic_load(&pwt.state[b]);
        if (st == PWT_LOCAL || st == PWT_OPEN) break;
        if (st == PWT_RELEASING) { pwt_backoff(&spins); continue; }
        if (atomic_compare_exchange_strong(&pwt.state[b], &st, PWT_RELEASING)) {
            pwt_mark(b, PWT_ALL);
            if (pwt.ops.protect(pwt.lo + (uint64_t)b * PWT_BLOCK, PWT_BLOCK, true)) atomic_store(&pwt_live_, 0);
            atomic_store(&pwt.state[b], PWT_OPEN);
            break;
        }
    }
    pwt_mark(b, PWT_ALL);
}

static uint64_t pwt_hash(const uint8_t *p, uint64_t n) {
    // Four independent FNV-1a lanes: one lane's multiply chain serializes at a few cycles per word (2.6 GB/s on a
    // desktop core), four keep the memory the limit.
    uint64_t a = 1469598103934665603ull, b = 1469598103934665603ull ^ 0x9E3779B97F4A7C15ull;
    uint64_t c = 1469598103934665603ull ^ 0xC2B2AE3D27D4EB4Full, d = 1469598103934665603ull ^ 0x165667B19E3779F9ull;
    uint64_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p + i, 8), memcpy(&w1, p + i + 8, 8), memcpy(&w2, p + i + 16, 8), memcpy(&w3, p + i + 24, 8);
        a = (a ^ w0) * 1099511628211ull, b = (b ^ w1) * 1099511628211ull;
        c = (c ^ w2) * 1099511628211ull, d = (d ^ w3) * 1099511628211ull;
    }
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        a = (a ^ w) * 1099511628211ull;
    }
    for (; i < n; i++) a = (a ^ p[i]) * 1099511628211ull;
    return (a ^ (b * 0x9E3779B97F4A7C15ull)) ^ (c * 0xC2B2AE3D27D4EB4Full) ^ (d * 0x165667B19E3779F9ull);
}

static bool pwt_to_sum(void) {
    if (atomic_load_explicit(&pwt.mode, memory_order_acquire) == PWT_MODE_SUM) return true;
    if (!pwt_allow_sum) return false;
    if (!pwt.sum) {
        pwt.sum = calloc(pwt.blocks, sizeof *pwt.sum);
        if (!pwt.sum) return false;
    }
    if (!pwt.sum_ok) {
        pwt.sum_ok = calloc(pwt.blocks, 1);
        if (!pwt.sum_ok) return false;
    }
    // (state / dirty stay allocated: a fault may still be running on another thread; it sees PWT_MODE_SUM and leaves)
    atomic_store_explicit(&pwt.mode, PWT_MODE_SUM, memory_order_release);
    return true;
}

static bool pwt_start(uint64_t lo, uint64_t hi, PwtOps ops, int mode, uint32_t sample) {
    if (atomic_load_explicit(&pwt.mode, memory_order_acquire) != PWT_MODE_OFF) return true;
    lo &= ~(PWT_BLOCK - 1);
    hi = (hi + PWT_BLOCK - 1) & ~(PWT_BLOCK - 1);
    if (hi <= lo || (hi - lo) / PWT_BLOCK >= UINT32_MAX) return false;
    if (mode != PWT_MODE_PROTECT && mode != PWT_MODE_SUM) return false;
    uint32_t blocks = (uint32_t)((hi - lo) / PWT_BLOCK);
    _Atomic uint16_t *dirty = calloc(blocks, sizeof *dirty);
    if (!dirty) return false;
    _Atomic uint8_t *state = NULL, *sum_ok = NULL;
    _Atomic uint64_t *sum = NULL;
    if (mode == PWT_MODE_PROTECT) {
        state = calloc(blocks, sizeof *state);
        if (!state) { free((void *)dirty); return false; }
    } else {
        sum = calloc(blocks, sizeof *sum);
        sum_ok = calloc(blocks, 1);
        if (!sum || !sum_ok) { free((void *)dirty); free((void *)sum); free((void *)sum_ok); return false; }
    }
    pwt.ops = ops;
    pwt.lo = lo, pwt.hi = hi, pwt.blocks = blocks;
    pwt.sample = sample;
    pwt.dirty = dirty;
    pwt.state = state;
    pwt.sum = sum;
    pwt.sum_ok = sum_ok;
    atomic_store(&pwt_live_, 1);
    atomic_store(&pwt_proven_, 0);
    atomic_store_explicit(&pwt.mode, mode, memory_order_release);
    return true;
}

// (tests: no fault may be in flight)
static void __attribute__((unused)) pwt_stop(void) {
    if (atomic_load_explicit(&pwt.mode, memory_order_acquire) == PWT_MODE_PROTECT && pwt.state && pwt.ops.protect) {  // (give back the pages the last look armed)
        for (uint32_t b = 0; b < pwt.blocks; b++)
            if (atomic_load(&pwt.state[b]) == PWT_ARMED) pwt.ops.protect(pwt.lo + (uint64_t)b * PWT_BLOCK, PWT_BLOCK, true);
    }
    atomic_store_explicit(&pwt.mode, PWT_MODE_OFF, memory_order_release);
    free((void *)pwt.state), free((void *)pwt.dirty), free((void *)pwt.sum), free((void *)pwt.sum_ok);
    pwt.state = NULL, pwt.dirty = NULL, pwt.sum = NULL, pwt.sum_ok = NULL;
    atomic_store(&pwt_live_, 1);
    atomic_store(&pwt_proven_, 0);
    atomic_store(&pwt_hold_, 0);
    atomic_store(&pwt_inflight_, 0);
    atomic_store(&pwt_lock_, 0);
}

static void pwt_stats(uint64_t *queries, uint64_t *arms, uint64_t *faults, uint64_t *hashed) {
    if (queries) *queries = atomic_load(&pwt_queries_);
    if (arms) *arms = atomic_load(&pwt_arms_);
    if (faults) *faults = atomic_load(&pwt_faults_);
    if (hashed) *hashed = atomic_load(&pwt_hashed_);
}

// Is the 64 KiB block writable for the CPU (its GPU access untouched)? The proof the heap accepts a protection change
// at all, so PWT_MODE_PROTECT isn't trusted before it passed.
static bool pwt_prove(uint64_t a, uint64_t z) {
    uint32_t b0 = (uint32_t)((a - pwt.lo) / PWT_BLOCK), b1 = (uint32_t)((z - 1 - pwt.lo) / PWT_BLOCK);
    for (uint32_t b = b0; b <= b1; b++) {
        uint64_t base = pwt.lo + (uint64_t)b * PWT_BLOCK;
        if (!pwt.ops.mapped(base) || atomic_load(&pwt.state[b]) != PWT_LOCAL) continue;
        if (!pwt.ops.protection) return false;
        uint32_t before = pwt.ops.protection(base);
        if (!before || pwt.ops.protect(base, PWT_BLOCK, false)) return false;
        uint32_t after = pwt.ops.protection(base);
        if (pwt.ops.protect(base, PWT_BLOCK, true)) {  // (left read-only: no tracking can be safe over it)
            atomic_store(&pwt_live_, 0);
            return false;
        }
        if (!after || (after & 2u)) return false;                    // (still CPU-writable: no protection happened)
        if ((before & 0x30u) != (after & 0x30u)) return false;       // (the GPU's access changed: not ours to touch)
        atomic_store(&pwt_proven_, 1);
        return true;
    }
    return true;  // (nothing backed here yet: the first backed block proves it)
}

static int pwt_flush_arm(uint32_t first, uint32_t count) {
    uint64_t base = pwt.lo + (uint64_t)first * PWT_BLOCK, len = (uint64_t)count * PWT_BLOCK;
    if (!pwt.ops.protect(base, len, false)) {
        atomic_fetch_add(&pwt_arms_, count);
        return 0;
    }
    // (a refused protection change: the pages may be left read-only in part, so make the run writable again before
    // giving up, and give back every block the earlier runs of this look armed: nothing would handle their faults)
    pwt.ops.protect(base, len, true);
    for (uint32_t b = first; b < first + count; b++) atomic_store(&pwt.state[b], PWT_OPEN), pwt_mark(b, PWT_ALL);
    pwt_disable_locked();
    return -1;
}

// Protect every backed block of [a, z) read-only for the CPU. Runs of blocks go in one call; a block another thread
// has open/armed already is left to it.
static int pwt_arm(uint64_t a, uint64_t z) {
    uint32_t b0 = (uint32_t)((a - pwt.lo) / PWT_BLOCK), b1 = (uint32_t)((z - 1 - pwt.lo) / PWT_BLOCK);
    uint32_t run = 0, n = 0;
    for (uint32_t b = b0; b <= b1; b++) {
        uint64_t base = pwt.lo + (uint64_t)b * PWT_BLOCK;
        bool arm = false;
        if (!pwt.ops.mapped(base)) pwt_mark(b, PWT_ALL);
        else {
            uint8_t st = atomic_load(&pwt.state[b]);
            if (st == PWT_LOCAL || st == PWT_OPEN) {
                if (atomic_compare_exchange_strong(&pwt.state[b], &st, PWT_ARMED)) {
                    pwt_mark(b, PWT_ALL);  // (a store can race the mprotect below: conservative for this look)
                    arm = true;
                }
            }
        }
        if (arm) {
            if (!n) run = b;
            n++;
        } else if (n) {
            if (pwt_flush_arm(run, n)) return -1;
            n = 0;
        }
    }
    return n ? pwt_flush_arm(run, n) : 0;
}

// Pages of [a, z) marked written, cleared as they are reported (a page outside [a, z) keeps its mark for the look
// that covers it).
static int pwt_collect(uint64_t a, uint64_t z, uint64_t *pages, int max) {
    uint32_t b0 = (uint32_t)((a - pwt.lo) / PWT_BLOCK), b1 = (uint32_t)((z - 1 - pwt.lo) / PWT_BLOCK);
    int n = 0;
    for (uint32_t b = b0; b <= b1; b++) {
        uint64_t base = pwt.lo + (uint64_t)b * PWT_BLOCK;
        uint64_t la = a > base ? a : base, lz = z < base + PWT_BLOCK ? z : base + PWT_BLOCK;
        if (la >= lz) continue;
        uint16_t m = pwt_mask(base, la, lz);
        uint16_t got = atomic_fetch_and(&pwt.dirty[b], (uint16_t)~m) & m;
        while (got) {
            int s = __builtin_ctz(got);
            got &= (uint16_t)(got - 1);
            if (n < max) pages[n] = base + (uint64_t)s * PWT_SUBPAGE;
            n++;
        }
    }
    return n > max ? max : n;
}

static int pwt_query_sum(uint64_t a, uint64_t z) {
    uint32_t b0 = (uint32_t)((a - pwt.lo) / PWT_BLOCK), b1 = (uint32_t)((z - 1 - pwt.lo) / PWT_BLOCK);
    uint64_t len = pwt.sample && pwt.sample < PWT_BLOCK ? pwt.sample : PWT_BLOCK;
    for (uint32_t b = b0; b <= b1; b++) {
        uint64_t base = pwt.lo + (uint64_t)b * PWT_BLOCK;
        if (!pwt.ops.mapped(base)) { pwt_mark(b, PWT_ALL); continue; }
        uint64_t h = pwt_hash((const uint8_t *)(uintptr_t)base, len);
        atomic_fetch_add(&pwt_hashed_, len);
        if (!atomic_load(&pwt.sum_ok[b]) || atomic_load(&pwt.sum[b]) != h) {
            atomic_store(&pwt.sum[b], h);
            atomic_store(&pwt.sum_ok[b], 1);
            pwt_mark(b, PWT_ALL);  // (the whole block: a later look over another part must still see it)
        }
    }
    return 0;
}

static int pwt_query(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint32_t *page) {
    if (page) *page = (uint32_t)PWT_SUBPAGE;
    if (!pwt_live() || !size || max <= 0 || addr < pwt.lo || size > pwt.hi - addr) return -1;
    for (int pass = 0; pass < 2; pass++) {
        pwt_lock();
        if (!pwt_live()) { pwt_unlock(); return -1; }
        if (atomic_load_explicit(&pwt.mode, memory_order_acquire) == PWT_MODE_PROTECT && !atomic_load(&pwt_proven_) && !pwt_prove(addr, addr + size)) {
            bool ok = atomic_load(&pwt_live_) ? pwt_to_sum() : false;
            if (!ok) pwt_disable_locked();  // (with the lock held: every armed block goes back to writable)
            pwt_unlock();
            if (!ok) return -1;
            continue;
        }
        atomic_fetch_add(&pwt_inflight_, 1);
        int n;
        if (atomic_load_explicit(&pwt.mode, memory_order_acquire) == PWT_MODE_PROTECT && atomic_load(&pwt_hold_)) {
            n = 0;
            for (uint64_t p = addr & ~(PWT_SUBPAGE - 1); p < addr + size; p += PWT_SUBPAGE) {
                if (n < max) pages[n] = p;
                n++;
            }
        } else {
            int r = 0;
            if (atomic_load_explicit(&pwt.mode, memory_order_acquire) == PWT_MODE_PROTECT) r = pwt_arm(addr, addr + size);
            if (r) { atomic_fetch_sub(&pwt_inflight_, 1); pwt_unlock(); return -1; }  // (live is off: all written)
            if (atomic_load_explicit(&pwt.mode, memory_order_acquire) == PWT_MODE_SUM) pwt_query_sum(addr, addr + size);
            n = pwt_collect(addr, addr + size, pages, max);
        }
        atomic_fetch_sub(&pwt_inflight_, 1);
        pwt_unlock();
        atomic_fetch_add(&pwt_queries_, 1);
        return n > max ? max : n;
    }
    return -1;
}

// A CPU store faulted on a protected block: mark it written and give it its write access back. Handled: the store
// retries and completes.
static bool pwt_fault(uint64_t fa) {
    if (atomic_load_explicit(&pwt.mode, memory_order_acquire) != PWT_MODE_PROTECT || !atomic_load(&pwt_live_) || fa < pwt.lo || fa >= pwt.hi) return false;
    uint32_t b = (uint32_t)((fa - pwt.lo) / PWT_BLOCK);
    uint8_t st = atomic_load(&pwt.state[b]);
    if (st == PWT_LOCAL) return false;  // (not ours)
    if (st == PWT_RELEASING) {
        int spins = 0;
        while (atomic_load(&pwt.state[b]) == PWT_RELEASING) pwt_fault_backoff(&spins);
        return true;
    }
    if (st == PWT_OPEN) return true;  // (a late fault: the page is writable again, the store retries)
    if (!atomic_compare_exchange_strong(&pwt.state[b], &st, PWT_RELEASING)) return true;
    pwt_mark(b, PWT_ALL);
    atomic_fetch_add(&pwt_faults_, 1);
    if (pwt.ops.protect(pwt.lo + (uint64_t)b * PWT_BLOCK, PWT_BLOCK, true)) atomic_store(&pwt_live_, 0);
    atomic_store(&pwt.state[b], PWT_OPEN);
    return true;
}

// (a debug watch protecting a tracked page: the tracking must stop claiming its faults, or the watch never sees one)
static void pwt_unwatch(uint64_t addr, uint64_t size) {
    if (!pwt_live() || atomic_load_explicit(&pwt.mode, memory_order_acquire) != PWT_MODE_PROTECT || !size || addr >= pwt.hi || addr + size <= pwt.lo) return;
    uint64_t a = addr < pwt.lo ? pwt.lo : addr, z = addr + size > pwt.hi ? pwt.hi : addr + size;
    pwt_lock();
    uint32_t b0 = (uint32_t)((a - pwt.lo) / PWT_BLOCK), b1 = (uint32_t)((z - 1 - pwt.lo) / PWT_BLOCK);
    for (uint32_t b = b0; b <= b1; b++) {
        pwt_mark(b, PWT_ALL);
        atomic_store(&pwt.state[b], PWT_LOCAL);  // (a later look arms it again)
    }
    pwt_unlock();
}

// The OS is about to write [addr, addr + size) (a file read into the heap): its blocks become writable and count as
// written before the write lands.
static void pwt_os_write(uint64_t addr, uint64_t size) {
    if (!pwt_live() || !size || addr >= pwt.hi || addr + size <= pwt.lo) return;
    uint64_t a = addr < pwt.lo ? pwt.lo : addr, z = addr + size > pwt.hi ? pwt.hi : addr + size;
    pwt_lock();
    uint32_t b0 = (uint32_t)((a - pwt.lo) / PWT_BLOCK), b1 = (uint32_t)((z - 1 - pwt.lo) / PWT_BLOCK);
    for (uint32_t b = b0; b <= b1; b++) {
        pwt_mark(b, PWT_ALL);
        if (atomic_load_explicit(&pwt.mode, memory_order_acquire) == PWT_MODE_PROTECT) pwt_open(b);
        else atomic_store(&pwt.sum_ok[b], 0);
    }
    if (!atomic_load(&pwt_live_)) pwt_disable_locked();  // (a failed unprotect: give back the rest too)
    pwt_unlock();
}

// [addr, addr + size) was just mapped and zeroed by the heap's own commit: what a look would have cached from there is
// stale (and its pages were never protected: they weren't backed).
static void pwt_note_committed(uint64_t addr, uint64_t size) {
    if (!pwt_live() || !size || addr >= pwt.hi || addr + size <= pwt.lo) return;
    uint64_t a = addr < pwt.lo ? pwt.lo : addr, z = addr + size > pwt.hi ? pwt.hi : addr + size;
    uint32_t b0 = (uint32_t)((a - pwt.lo) / PWT_BLOCK), b1 = (uint32_t)((z - 1 - pwt.lo) / PWT_BLOCK);
    for (uint32_t b = b0; b <= b1; b++) pwt_mark(b, PWT_ALL);
}

// A kernel driver is about to pin [addr, addr + size) for writing (a host-pointer import). Looks neither protect nor
// arm meanwhile, and the range counts as written (the safe side).
static void pwt_hold_begin(uint64_t addr, uint64_t size) {
    if (!pwt_live()) return;
    atomic_fetch_add(&pwt_hold_, 1);
    int spins = 0;
    while (atomic_load(&pwt_inflight_)) pwt_backoff(&spins);
    pwt_os_write(addr, size);
}
static void pwt_hold_end(void) {
    if (atomic_load_explicit(&pwt.mode, memory_order_acquire) != PWT_MODE_OFF) atomic_fetch_sub(&pwt_hold_, 1);
}

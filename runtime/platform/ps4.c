// PlayStation 4 (Orbis OS / OpenOrbis + ps4-kit) host layer (runtime/platform.h).
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <dirent.h>
#include <time.h>
#include <unistd.h>
#include <unwind.h>

#include <orbis/libkernel.h>
#include "ps4_kit.h"
#include "ps4_kit_diag.h"

extern int ps4_lazy_stack_fault(uint64_t address);

#include "../paths.h"
#include "../platform.h"
#include "../rt.h"

// Direct kernel bindings (avoid header mismatch across OpenOrbis versions)
extern int32_t ps4_sceKernelReserveVirtualRange(void **addr, size_t len, int32_t flags, size_t alignment)
    __asm__("sceKernelReserveVirtualRange");
extern int32_t ps4_sceKernelAllocateDirectMemory(off_t start, off_t end, size_t len, size_t align, int32_t type,
                                                 off_t *physOut) __asm__("sceKernelAllocateDirectMemory");
extern int32_t ps4_sceKernelMapDirectMemory(void **addr, size_t len, int32_t prot, int32_t flags, off_t phys,
                                            size_t align) __asm__("sceKernelMapDirectMemory");
extern int32_t ps4_sceKernelReleaseDirectMemory(off_t start, size_t len) __asm__("sceKernelReleaseDirectMemory");
extern size_t ps4_sceKernelGetDirectMemorySize(void) __asm__("sceKernelGetDirectMemorySize");
extern int32_t ps4_sceKernelMunmap(void *addr, size_t len) __asm__("sceKernelMunmap");
extern int32_t ps4_sceKernelMprotect(const void *addr, size_t len, int32_t prot) __asm__("sceKernelMprotect");
extern int32_t ps4_sceKernelUsleep(uint32_t us) __asm__("sceKernelUsleep");

// ---- ps4-kit heap configuration (runs before static constructors)

static void tracef(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    ps4_boot_trace(buf);
}

void ps4_kit_configure_heap(ps4_kit_heap_options *o) {
    // The kit's heap is in direct memory: this runs right before its first mapping (loadOptions, from the
    // first malloc in a static constructor), so aliasing is on before the process maps direct memory once.
    extern void plat_dmem_aliasing(void);
    plat_dmem_aliasing();
    o->log_tag = "retri";
    // eboot.bin (~324 MiB with static EoW game code) lives in flexible memory, so place the host heap in direct memory.
    o->source_order = PS4_KIT_HEAP_DIRECT_FIRST;
    o->direct_max = 384u << 20;
    o->max_overflow_heaps = 4;
    // A small overflow heap can still fit after the guest and RADV have fragmented direct memory.
    o->overflow_direct_max = 64u << 20;
    o->overflow_direct_reserve = 64u << 20;
}

// ---- guest virtual address space
// Imported shader storage needs a single direct allocation per 16 MiB heap chunk. Other guest regions
// are CPU-backed in 64 KiB pages so a small TLS, stack or alias access does not allocate 16 MiB.
#define PS4_COMMIT_PAGE   0x10000ull
#define PS4_HEAP_CHUNK    0x1000000ull
#define PS4_CPU_RUN_MAX   (4ull << 20)
#define PS4_COMMIT_PAGES  (GUEST_SIZE / PS4_COMMIT_PAGE)
_Static_assert(HEAP_OFF % PS4_HEAP_CHUNK == 0 && HEAP_MAX % PS4_HEAP_CHUNK == 0, "GPU heap chunk boundaries");
_Static_assert(GUEST_SIZE % PS4_COMMIT_PAGE == 0, "guest page boundaries");
#define PS4_WB_ONION     0
#define PS4_MAP_FIXED    0x10
#define PS4_PROT_RW      0x03  // SCE_KERNEL_PROT_CPU_READ | SCE_KERNEL_PROT_CPU_WRITE
/* The GPU's access bits (SCE_KERNEL_PROT_GPU_READ | SCE_KERNEL_PROT_GPU_WRITE). The guest heap is
 * imported into Vulkan as host pointers and RADV uses the guest addresses themselves as GPU virtual
 * addresses (ac_ps4_drm.c: ac_drm_create_bo_from_user_mem): without these the GPU faults on every
 * buffer, descriptor set and command buffer the game hands it. */
#define PS4_PROT_GPU_RW  0x30
#define PS4_PROT_GUEST   (PS4_PROT_RW | PS4_PROT_GPU_RW)

static uint64_t g_lo, g_hi;
static _Atomic uint8_t g_commit_bits[(PS4_COMMIT_PAGES + 7) / 8];
static pthread_mutex_t g_commit_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_commit_bytes, g_heap_bytes;
#ifdef RETRI_PS4_CONTIGUOUS_VERTEX_HEAP
_Static_assert(HEAP_MAX % PLAT_PS4_VERTEX_HEAP_GROUP == 0 && HEAP_MAX / PLAT_PS4_VERTEX_HEAP_GROUP <= 64,
               "vertex heap group bitmap");
_Static_assert(PLAT_PS4_VERTEX_HEAP_GROUP % PS4_HEAP_CHUNK == 0, "vertex heap group alignment");
static _Atomic uint64_t g_grouped_vertex_heap;

bool plat_ps4_vertex_heap_grouped(uint64_t offset) {
    if (offset >= HEAP_MAX || offset % PLAT_PS4_VERTEX_HEAP_GROUP) return false;
    return (atomic_load_explicit(&g_grouped_vertex_heap, memory_order_acquire) >>
            (offset / PLAT_PS4_VERTEX_HEAP_GROUP)) & 1u;
}
#endif

static bool page_is_committed(uint64_t addr) {
    uint64_t page = (addr - g_lo) / PS4_COMMIT_PAGE;
    return atomic_load_explicit(&g_commit_bits[page >> 3], memory_order_relaxed) & (1u << (page & 7));
}

static bool map_guest_run(uint64_t base, uint64_t len, uint64_t align, off_t dmem_total, bool quiet) {
    off_t phys = 0;
    int32_t r = ps4_sceKernelAllocateDirectMemory(0, dmem_total, len, align, PS4_WB_ONION, &phys);
    if (r != 0) {
        if (!quiet)
            tracef("[retri] sceKernelAllocateDirectMemory(%llu) failed: 0x%x", (unsigned long long)len, (unsigned)r);
        return false;
    }
    void *va = (void *)(uintptr_t)base;
    r = ps4_sceKernelMapDirectMemory(&va, len, PS4_PROT_GUEST, PS4_MAP_FIXED, phys, PS4_COMMIT_PAGE);
    if (r != 0 || va != (void *)(uintptr_t)base) {
        if (!quiet)
            tracef("[retri] sceKernelMapDirectMemory(%p, %llu) failed: 0x%x",
                   (void *)(uintptr_t)base, (unsigned long long)len, (unsigned)r);
        if (r == 0) ps4_sceKernelMunmap(va, len);
        ps4_sceKernelReleaseDirectMemory(phys, len);
        return false;
    }
    return true;
}

static bool commit_range_locked(uint64_t start, uint64_t end) {
    const uint64_t heap_start = g_lo + HEAP_OFF, heap_end = heap_start + HEAP_MAX;
    const off_t dmem_total = (off_t)ps4_sceKernelGetDirectMemorySize();
    while (start < end) {
        const bool in_heap = start >= heap_start && start < heap_end;
        const uint64_t step = in_heap ? PS4_HEAP_CHUNK : PS4_COMMIT_PAGE;
        const uint64_t base = start & ~(step - 1);
        start = base + step;
        if (page_is_committed(base)) continue;
        if (!in_heap) {
            const uint64_t limit = base < heap_start && heap_start < end ? heap_start : end;
            while (start < limit && start - base < PS4_CPU_RUN_MAX && !page_is_committed(start))
                start += step;
        }

        bool grouped = false;
#ifdef RETRI_PS4_CONTIGUOUS_VERTEX_HEAP
        const uint64_t group_size = PLAT_PS4_VERTEX_HEAP_GROUP;
        const uint64_t group_end = base + group_size;
        if (in_heap && (base - heap_start) % group_size == 0 && group_end <= end && group_end <= heap_end) {
            // Orbis imports must fit one direct mapping. Group only chunks this call would commit anyway.
            uint64_t addr = start;
            while (addr < group_end && !page_is_committed(addr)) addr += PS4_HEAP_CHUNK;
            if (addr == group_end && map_guest_run(base, group_size, step, dmem_total, true)) {
                grouped = true;
                start = group_end;
            }
        }
#endif
        const uint64_t len = start - base;
        if (!grouped && !map_guest_run(base, len, step, dmem_total, false)) return false;
        memset((void *)(uintptr_t)base, 0, len);
        for (uint64_t addr = base; addr < start; addr += PS4_COMMIT_PAGE) {
            const uint64_t page = (addr - g_lo) / PS4_COMMIT_PAGE;
            const uint8_t bits = atomic_load_explicit(&g_commit_bits[page >> 3], memory_order_relaxed);
            atomic_store_explicit(&g_commit_bits[page >> 3], bits | (1u << (page & 7)), memory_order_relaxed);
        }
        atomic_fetch_add_explicit(&g_commit_bytes, len, memory_order_relaxed);
        if (in_heap) atomic_fetch_add_explicit(&g_heap_bytes, len, memory_order_relaxed);
#ifdef RETRI_PS4_CONTIGUOUS_VERTEX_HEAP
        if (grouped) {
            uint64_t bit = UINT64_C(1) << ((base - heap_start) / PLAT_PS4_VERTEX_HEAP_GROUP);
            atomic_fetch_or_explicit(&g_grouped_vertex_heap, bit, memory_order_release);
        }
#endif
    }
    return true;
}

static bool lazy_commit(uint64_t addr) {
    if (addr < g_lo || addr >= g_hi || page_is_committed(addr)) return false;
    pthread_mutex_lock(&g_commit_lock);
    bool ok = commit_range_locked(addr, addr + 1);
    pthread_mutex_unlock(&g_commit_lock);
    return ok;
}

bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    uint64_t size = hi - lo;
    void *addr = (void *)(uintptr_t)lo;
    int32_t r = ps4_sceKernelReserveVirtualRange(&addr, size, PS4_MAP_FIXED, 0);
    if (r != 0 || (uint64_t)(uintptr_t)addr != lo) {
        tracef("[retri] reserve %llx-%llx failed: 0x%x (got %p)",
                       (unsigned long long)lo, (unsigned long long)hi, (unsigned)r, addr);
        return false;
    }
    g_lo = lo;
    g_hi = hi;
    memset(g_commit_bits, 0, sizeof g_commit_bits);
    atomic_store(&g_commit_bytes, 0);
    atomic_store(&g_heap_bytes, 0);
#ifdef RETRI_PS4_CONTIGUOUS_VERTEX_HEAP
    atomic_store(&g_grouped_vertex_heap, 0);
#endif
    tracef("[retri] reserved guest window %llx-%llx (%llu MiB)",
                   (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)(size >> 20));
    return true;
}

uint64_t plat_place_guest(uint64_t size) {
    // 1 GiB-aligned candidates well above libkernel's 0x200000000 and below 2^39 (0x80_0000_0000)
    static const uint64_t candidates[] = {
        0x4000000000ull, 0x5000000000ull, 0x6000000000ull, 0x3000000000ull, 0x2000000000ull
    };
    for (size_t i = 0; i < sizeof candidates / sizeof *candidates; i++) {
        uint64_t lo = candidates[i];
        if (lo + size > (1ull << 39)) continue;
        if (plat_reserve_guest(lo, lo + size)) return lo;
    }
    return 0;
}

void plat_commit(uint64_t addr, uint64_t size) {
    if (!size || addr < g_lo || addr >= g_hi) return;
    pthread_mutex_lock(&g_commit_lock);
    const uint64_t end = size < g_hi - addr ? addr + size : g_hi;
    commit_range_locked(addr, end);
    pthread_mutex_unlock(&g_commit_lock);
}

bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    pthread_mutex_lock(&g_commit_lock);
    if (lo < g_lo) lo = g_lo;
    if (hi > g_hi) hi = g_hi;
    // Keep the mappings for a fast reboot and clear each contiguous run intersecting the range.
    uint64_t start = lo;
    while (start < hi) {
        uint64_t end = (start & ~(PS4_COMMIT_PAGE - 1)) + PS4_COMMIT_PAGE;
        if (page_is_committed(start)) {
            while (end < hi && page_is_committed(end)) end += PS4_COMMIT_PAGE;
            if (end > hi) end = hi;
            memset((void *)(uintptr_t)start, 0, end - start);
        }
        start = end;
    }
    pthread_mutex_unlock(&g_commit_lock);
    return true;
}

int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    (void)addr; (void)size; (void)pages; (void)max; (void)page;
    return -1;  // no kernel write-watch on Orbis; RADV placed heap reads in place
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    if (addr >= g_lo && addr < g_hi) plat_commit(addr, size);
    int32_t p = prot == PLAT_PROT_NONE ? 0 : prot == PLAT_PROT_READ ? 1 : 3;
    return ps4_sceKernelMprotect((const void *)(uintptr_t)addr, size, p) == 0 ? 0 : -1;
}

// ---- time & scheduling
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void plat_sleep_until_ns(uint64_t target) {
    for (;;) {
        uint64_t now = plat_now_ns();
        if (now >= target) break;
        uint64_t rem = target - now;
        if (rem > 2000000ull) {
            ps4_sceKernelUsleep((uint32_t)((rem - 1000000ull) / 1000ull));
        } else if (rem > 100000ull) {
            ps4_sceKernelUsleep(50);
        } else {
            __asm__ volatile("pause");
        }
    }
}

void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    // Higher priority than default (700) on PS4 (lower number = higher priority)
    struct sched_param sp = {.sched_priority = 400};
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

int plat_thread_realtime_check(uint64_t period_ns) { (void)period_ns; return -1; }

int plat_cpu_count(void) { return 6; }  // PS4 apps get 6 Jaguar cores (cores 0-5; 6-7 reserved for OS)

void plat_thread_guest(int prio) {
    // Map Switch priority (0..63, lower = more urgent) -> PS4 range (450..720)
    int p = 450 + (prio < 0 ? 0 : prio > 63 ? 63 : prio) * 4;
    if (p > 720) p = 720;
    struct sched_param sp = {.sched_priority = p};
    pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
}

uint64_t plat_thread_cpu_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    return 0;
}

uint64_t plat_mem_used_bytes(void) {
    return atomic_load_explicit(&g_commit_bytes, memory_order_relaxed);
}

void plat_ps4_log_memory(const char *why) {
    int overflow_heaps;
    const size_t used = ps4_heap_in_use_mib(&overflow_heaps);
    const uint64_t guest = plat_mem_used_bytes();
    const uint64_t heap = atomic_load_explicit(&g_heap_bytes, memory_order_relaxed);
    LOG("[ps4] memory (%s): host heap %zu MiB used (%d overflow heaps), guest %llu MiB heap + %llu MiB other\n",
        why, used, overflow_heaps, (unsigned long long)(heap >> 20),
        (unsigned long long)((guest >= heap ? guest - heap : 0) >> 20));
}

// Direct memory that is already mapped (the guest heap) is mapped a second time by the Vulkan import path;
// the kernel refuses that unless aliasing was turned on (sceKernelEnableDmemAliasing). 0x80020010 is EBUSY -
// "the physical range is mapped already" - which is exactly what every import got without this.
// Once, as early as possible: this runs as a constructor(101), before any other constructor and so before the
// kit's direct-memory heap (mapped at the first malloc), and again from ps4_kit_configure_heap and plat_init.
extern int sceKernelEnableDmemAliasing(void) __asm__("sceKernelEnableDmemAliasing");
static int g_dmem_aliasing;  // 0 not asked yet, 1 on, -1 refused (logged by plat_init)
void plat_dmem_aliasing(void) __attribute__((constructor(101)));
void plat_dmem_aliasing(void) {
    if (g_dmem_aliasing) return;
    const int r = sceKernelEnableDmemAliasing();
    g_dmem_aliasing = r ? -1 : 1;
}

// Separate the frame thread and Vulkan recorder from the guest's background work.
extern void *retri_sce_pthread_self(void) __asm__("scePthreadSelf");
extern int retri_sce_pthread_setaffinity(void *thread, uint64_t mask) __asm__("scePthreadSetaffinity");
#define CORE_GUEST  0x0Fu
#define CORE_GAME   0x10u
#define CORE_RENDER 0x20u

static bool ps4_affinity_enabled(void) {
    const char *value = getenv("LARECOMP_PCORE");
    return !value || atoi(value) != 0;
}

static void ps4_set_affinity(uint64_t mask) {
    int result = retri_sce_pthread_setaffinity(retri_sce_pthread_self(), mask);
    if (result) {
        static atomic_bool warned;
        if (!atomic_exchange_explicit(&warned, true, memory_order_relaxed))
            LOG("[ps4] affinity mask %#llx refused (%#x)\n", (unsigned long long)mask, (unsigned)result);
    }
}

void plat_thread_perf_core(int role) {
    if (!ps4_affinity_enabled()) return;
    static const uint64_t masks[] = {CORE_GAME, CORE_RENDER, CORE_RENDER};
    static const int priorities[] = {400, 340, 310};
    ps4_set_affinity(masks[role]);
    ps4_kit_set_thread_priority(priorities[role]);
}

void plat_thread_default_core(void) {
    if (ps4_affinity_enabled()) ps4_set_affinity(CORE_GUEST);
}

// ---- process & logging
// WSI normally logs to the kit's boot trace. Keep the display measurements with the game's frame
// times too, including process uptime so a visible-content flip can be timed on the console.
extern void ps4kit_set_log(void (*log_line)(const char *));
static void ps4_video_log(const char *line) {
    ps4_boot_trace(line);
    LOG("[ps4] t=%.3f %s\n", (double)sceKernelGetProcessTime() / 1e6, line);
}

void plat_init(void) {
    mkdir("/data/retri", 0777);
    mkdir("/data/retri/save", 0777);
    mkdir("/data/retri/cache", 0777);
    mkdir("/data/retri/cache/spirv", 0777);
    mkdir("/data/retri/cache/radv", 0777);
    setenv("MESA_SHADER_CACHE_DIR", "/data/retri/cache/radv", 0);
    setenv("LARECOMP_DATA_HOME", "/data/retri", 0);

    // Redirect fd 1/2 directly to /data/retri/eowrecomp.log so all LOG()/stderr/Mesa lines persist on PS4 HDD
    int log_fd = open("/data/retri/eowrecomp.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (log_fd >= 0) {
        dup2(log_fd, STDERR_FILENO);
        dup2(log_fd, STDOUT_FILENO);
        if (log_fd > 2) close(log_fd);
    } else {
        freopen("/data/retri/eowrecomp.log", "w", stderr);
    }
    setvbuf(stderr, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);
    LOG("[ps4] package %s\n", RETRI_PS4_PACKAGE_VERSION);
#ifdef RETRI_PS4_RENDER_PROFILE
    if (setenv("LARECOMP_VK_PROF", "1", 1) == 0) LOG("[ps4] detailed Vulkan profiling enabled\n");
    else LOG("[ps4] could not enable detailed Vulkan profiling\n");
#endif
    ps4kit_set_log(ps4_video_log);
    plat_dmem_aliasing();  // (idempotent; already on from the constructor - see above)
    tracef("[retri] direct memory aliasing %s", g_dmem_aliasing > 0 ? "on" : "refused");
    tracef("[retri] plat_init complete; direct mem=%zu MiB",
                   ps4_sceKernelGetDirectMemorySize() >> 20);
    // Keep thread stacks out of the remaining flexible memory pool (~63 MiB after eboot.bin):
    // normal threads allocate stacks from the direct-memory heap; large guest threads (>= 4 MiB)
    // reserve virtual space and demand-back 1 MiB initially in direct memory via ps4_lazy_stack_fault.
    ps4_kit_set_thread_stacks_from_heap(1);
    ps4_kit_set_lazy_thread_stacks(4u << 20, 1u << 20);
    // Start ps4-kit starvation guard so busy-wait guest threads never starve render/audio threads on Jaguar
    ps4_kit_start_starvation_guard(50, 200, 350, -1);
    plat_crash_handler_install();
}

void plat_cli_begin(void) {}
bool plat_cli_write(const char *s, size_t n) { (void)s; (void)n; return false; }
bool plat_cli_tty(void) { return false; }

void plat_system_info(PlatSysInfo *si) {
    memset(si, 0, sizeof *si);
    snprintf(si->os, sizeof si->os, "PlayStation 4 (Orbis OS / ps4-kit)");
    snprintf(si->cpu, sizeof si->cpu, "AMD Jaguar (btver2)");
    si->cores = 6;
    si->threads = 6;
    si->ram = (uint64_t)ps4_sceKernelGetDirectMemorySize();
    si->package = ".pkg";
}

bool plat_exe_path(char *buf, size_t size) {
    snprintf(buf, size, "/app0/eboot.bin");
    return true;
}

void plat_exec(char *const argv[]) {
    (void)argv;
    tracef("[retri] plat_exec unsupported on PS4");
}

void plat_terminate(void) { _exit(0); }
void plat_terminate_code(int code) { _exit(code); }

// ---- child processes (unsupported on Orbis OS)
PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log) {
    (void)argv; (void)log_path; (void)append_log;
    return 0;
}
int plat_proc_wait(PlatProc p, bool block) { (void)p; (void)block; return 255; }
void plat_proc_kill(PlatProc p) { (void)p; }

static bool rm_tree_rec(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT;
    if (!S_ISDIR(st.st_mode)) return unlink(path) == 0 || errno == ENOENT;
    DIR *d = opendir(path);
    if (!d) return false;
    bool ok = true;
    struct dirent *e;
    char child[1024];
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(child, sizeof child, "%s/%s", path, e->d_name);
        if (!rm_tree_rec(child)) ok = false;
    }
    closedir(d);
    return rmdir(path) == 0 && ok;
}

bool plat_remove_tree(const char *dir) { return rm_tree_rec(dir); }
const char *plat_cloud_synced(const char *dir) { (void)dir; return NULL; }

// ---- diagnostics & fault handling
const char *plat_symbol(uint64_t pc, uint64_t *offset) { (void)pc; (void)offset; return NULL; }
bool plat_module_name(uint64_t pc, char *out, size_t n) { (void)pc; snprintf(out, n, "eboot.bin"); return true; }
void plat_fatal_notice(void) { fflush(stderr); }

typedef struct { void **pcs; int n, max; } UnwindTrace;
static _Unwind_Reason_Code trace_cb(struct _Unwind_Context *ctx, void *arg) {
    UnwindTrace *t = (UnwindTrace *)arg;
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc && t->n < t->max) t->pcs[t->n++] = (void *)pc;
    return t->n < t->max ? _URC_NO_REASON : _URC_END_OF_STACK;
}

void plat_print_backtrace(void) {
    void *bt[48];
    UnwindTrace t = {bt, 0, 48};
    _Unwind_Backtrace(trace_cb, &t);
    for (int i = 0; i < t.n; i++) {
        fprintf(stderr, "  #%-2d %016llx\n", i, (unsigned long long)(uintptr_t)bt[i]);
    }
}

static struct sigaction g_prev_segv, g_prev_bus;

static void ps4_fault_handler(int sig, siginfo_t *si, void *ctx) {
    // FreeBSD/Orbis siginfo_t places si_addr at byte offset 24 (matches ps4-kit's ps4_crashlog.cpp)
    uint64_t fa = si ? *(const uint64_t *)((const char *)si + 24) : 0;
    if ((sig == SIGSEGV || sig == SIGBUS) && ps4_lazy_stack_fault(fa)) return;
    if ((sig == SIGSEGV || sig == SIGBUS) && lazy_commit(fa)) return;
    ucontext_t *uc = (ucontext_t *)ctx;
    uint64_t pc = uc ? (uint64_t)uc->uc_mcontext.mc_rip : 0;
    uint64_t sp = uc ? (uint64_t)uc->uc_mcontext.mc_rsp : 0;
    uint64_t lr = (sp && (fa & ~0x3FFFull) != (sp & ~0x3FFFull)) ? *(uint64_t *)(uintptr_t)sp : 0;
    if (rt_fault_watch(fa, pc)) return;
    tracef("[retri] FATAL sig=%d fa=0x%llx pc=0x%llx", sig,
                   (unsigned long long)fa, (unsigned long long)pc);
    struct sigaction *prev = (sig == SIGSEGV) ? &g_prev_segv : &g_prev_bus;
    if (prev->sa_sigaction && (prev->sa_flags & SA_SIGINFO)) {
        prev->sa_sigaction(sig, si, ctx);
        return;
    }
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    rt_fault_report(what, fa, pc, lr);
}

void plat_crash_handler_install(void) {
    static atomic_bool installed;
    if (atomic_exchange(&installed, true)) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = ps4_fault_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, &g_prev_segv);
    sigaction(SIGBUS, &sa, &g_prev_bus);
}

// Define trivial TLS init hooks referenced weakly by clang for lasgen thread_locals
// (OpenOrbis create-fself rejects undefined weak symbols as missing module imports).
void _ZTHN6lasgen8DYN_BASEE(void) {}
void _ZTHN6lasgen15PATCH_ADDRESSESE(void) {}

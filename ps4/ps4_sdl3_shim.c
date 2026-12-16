// Minimal SDL3 implementation for PlayStation 4 (Orbis OS / ps4-kit) covering ReTri's exact SDL3 surface:
//   - Vulkan surface via ps4_vk_wsi (VK_EXT_headless_surface)
//   - DualShock 4 input, rumble, and RGB light bar via libScePad
//   - 48 kHz float stereo audio pump via libSceAudioOut
//   - Monotonic timers, event queue, and stubs for desktop-only APIs
#include <SDL3/SDL.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <SDL3/SDL_vulkan.h>

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <orbis/AudioOut.h>
#include <orbis/Pad.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>

#include "ps4_kit.h"
#include "ps4_kit_diag.h"

extern void *ps4kit_vk_get_instance_proc_addr(void);
extern void ps4_boot_trace(const char *stage);

// SceMbus: the toolchain has no header for it. An AudioOut port belongs to the bus' device class of the user that
// opened it; without the handle on the bus the port is unowned (and the module keeps its ports).
int32_t sceMbusInit(int32_t, int32_t);
int32_t sceMbusAttachToApplicationByPid(int32_t pid, uint32_t deviceClass, int32_t);
int32_t sceMbusAddHandleByUserId(uint32_t deviceClass, int32_t handle, int32_t userId, int32_t, int32_t, int32_t);
int32_t sceMbusRemoveHandle(uint32_t deviceClass, int32_t handle);
#define AUDIO_OUT_MBUS_CLASS 0x20000006u
static void sdl_tracef(const char *fmt, ...) { char b[256]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap); ps4_boot_trace(b); }
extern int32_t ps4_shim_sceKernelUsleep(uint32_t us) __asm__("sceKernelUsleep");

// ---- Error string
static _Thread_local char g_sdl_err[256] = "";
const char *SDL_GetError(void) { return g_sdl_err; }
bool SDL_SetError(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_sdl_err, sizeof g_sdl_err, fmt, ap);
    va_end(ap);
    return false;
}
void SDL_free(void *mem) { free(mem); }
bool SDL_SetHint(const char *name, const char *value) { (void)name; (void)value; return true; }

// ---- CPU / RAM / Timers
int SDL_GetNumLogicalCPUCores(void) { return 6; }
int SDL_GetSystemRAM(void) { return 5120; }  // ~5 GiB usable by PS4 apps

static uint64_t g_t0_ns;
static uint64_t now_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
Uint64 SDL_GetTicksNS(void) {
    if (!g_t0_ns) g_t0_ns = now_mono_ns();
    return now_mono_ns() - g_t0_ns;
}
Uint64 SDL_GetTicks(void) { return SDL_GetTicksNS() / 1000000ull; }
void SDL_Delay(Uint32 ms) {
    if (ms) ps4_shim_sceKernelUsleep(ms * 1000u);
}
void SDL_DelayPrecise(Uint64 ns) {
    uint64_t target = now_mono_ns() + ns;
    for (;;) {
        uint64_t now = now_mono_ns();
        if (now >= target) break;
        uint64_t rem = target - now;
        if (rem > 200000ull) ps4_shim_sceKernelUsleep((uint32_t)((rem - 100000ull) / 1000ull));
        else if (rem > 50000ull) ps4_shim_sceKernelUsleep((uint32_t)((rem - 20000ull) / 1000ull));
        else __asm__ volatile("pause");
    }
}

// ---- Atomics & Spinlock
void SDL_LockSpinlock(SDL_SpinLock *lock) {
    while (__atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
}
void SDL_UnlockSpinlock(SDL_SpinLock *lock) { __atomic_store_n(lock, 0, __ATOMIC_RELEASE); }
int SDL_GetAtomicInt(SDL_AtomicInt *a) { return __atomic_load_n(&a->value, __ATOMIC_SEQ_CST); }
int SDL_SetAtomicInt(SDL_AtomicInt *a, int v) { return __atomic_exchange_n(&a->value, v, __ATOMIC_SEQ_CST); }

// ---- Event queue & watchers
#define EV_CAP 256
static SDL_Event g_ev[EV_CAP];
static int g_ev_head, g_ev_tail;
static pthread_mutex_t g_ev_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct { SDL_EventFilter fn; void *ud; } EvWatch;
static EvWatch g_watches[16];
static int g_nwatches;

typedef struct { SDL_MainThreadCallback fn; void *ud; bool done; pthread_mutex_t m; pthread_cond_t cv; } MainCall;
static MainCall *g_main_calls[32];
static int g_nmain_calls;
static pthread_mutex_t g_mc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_main_tid;

bool SDL_AddEventWatch(SDL_EventFilter filter, void *userdata) {
    pthread_mutex_lock(&g_ev_lock);
    if (g_nwatches < 16) { g_watches[g_nwatches].fn = filter; g_watches[g_nwatches].ud = userdata; g_nwatches++; }
    pthread_mutex_unlock(&g_ev_lock);
    return true;
}

bool SDL_PushEvent(SDL_Event *event) {
    if (!event) return false;
    event->common.timestamp = SDL_GetTicksNS();
    pthread_mutex_lock(&g_ev_lock);
    for (int i = 0; i < g_nwatches; i++) g_watches[i].fn(g_watches[i].ud, event);
    int next = (g_ev_tail + 1) % EV_CAP;
    if (next != g_ev_head) { g_ev[g_ev_tail] = *event; g_ev_tail = next; }
    pthread_mutex_unlock(&g_ev_lock);
    return true;
}

static void drain_main_calls(void) {
    pthread_mutex_lock(&g_mc_lock);
    while (g_nmain_calls > 0) {
        MainCall *mc = g_main_calls[0];
        memmove(&g_main_calls[0], &g_main_calls[1], (size_t)(--g_nmain_calls) * sizeof(MainCall *));
        pthread_mutex_unlock(&g_mc_lock);
        mc->fn(mc->ud);
        pthread_mutex_lock(&mc->m);
        mc->done = true;
        pthread_cond_signal(&mc->cv);
        pthread_mutex_unlock(&mc->m);
        pthread_mutex_lock(&g_mc_lock);
    }
    pthread_mutex_unlock(&g_mc_lock);
}

bool SDL_RunOnMainThread(SDL_MainThreadCallback callback, void *userdata, bool wait_complete) {
    if (!callback) return false;
    if (pthread_equal(pthread_self(), g_main_tid)) {
        callback(userdata);
        return true;
    }
    MainCall *mc = calloc(1, sizeof *mc);
    mc->fn = callback;
    mc->ud = userdata;
    pthread_mutex_init(&mc->m, NULL);
    pthread_cond_init(&mc->cv, NULL);
    pthread_mutex_lock(&g_mc_lock);
    if (g_nmain_calls < 32) g_main_calls[g_nmain_calls++] = mc;
    pthread_mutex_unlock(&g_mc_lock);
    if (wait_complete) {
        pthread_mutex_lock(&mc->m);
        while (!mc->done) pthread_cond_wait(&mc->cv, &mc->m);
        pthread_mutex_unlock(&mc->m);
        pthread_mutex_destroy(&mc->m);
        pthread_cond_destroy(&mc->cv);
        free(mc);
    }
    return true;
}

// ---- DualShock 4 (libScePad)
struct SDL_Gamepad {
    int32_t handle;
    SDL_JoystickID id;
    bool btn[SDL_GAMEPAD_BUTTON_COUNT];
    Sint16 axis[6];
    uint32_t prev_mask;
    uint8_t prev_lx, prev_ly, prev_rx, prev_ry, prev_l2, prev_r2;
};

static struct SDL_Gamepad g_ds4 = {.handle = -1, .id = 1};
static bool g_pad_ready;
static bool g_pad_announced;
static int32_t g_user_id = -1;

static void ensure_user_service(void) {
    static bool us_inited = false;
    if (us_inited) return;
    us_inited = true;
    OrbisUserServiceInitializeParams up = {.priority = ORBIS_KERNEL_PRIO_FIFO_LOWEST};
    int32_t ur = sceUserServiceInitialize(&up);
    if (sceUserServiceGetInitialUser(&g_user_id) < 0) g_user_id = ORBIS_USER_SERVICE_USER_ID_SYSTEM;
    sdl_tracef("[retri-sdl] UserService init=0x%x user=%d", (unsigned)ur, g_user_id);
}

static void init_ps4_pad(void) {
    if (g_pad_ready) return;
    g_pad_ready = true;
    ensure_user_service();
    scePadInit();
    g_ds4.handle = scePadOpen(g_user_id, ORBIS_PAD_PORT_TYPE_STANDARD, 0, NULL);
    sdl_tracef("[retri-sdl] DS4 pad user=%d handle=%d", g_user_id, g_ds4.handle);
}

static inline Sint16 stick_u8_to_s16(uint8_t v) {
    int s = ((int)v - 128) * 257;
    if (s < -32768) s = -32768;
    if (s > 32767) s = 32767;
    return (Sint16)s;
}
static inline Sint16 trig_u8_to_s16(uint8_t v) { return (Sint16)((int)v * 128); }

static void poll_ps4_pad(void) {
    init_ps4_pad();
    if (g_ds4.handle < 0) return;
    if (!g_pad_announced) {
        g_pad_announced = true;
        SDL_Event e;
        memset(&e, 0, sizeof e);
        e.type = SDL_EVENT_GAMEPAD_ADDED;
        e.gdevice.which = g_ds4.id;
        SDL_PushEvent(&e);
    }
    OrbisPadData d;
    memset(&d, 0, sizeof d);
    if (scePadReadState(g_ds4.handle, &d) != 0) return;

    static const struct { uint32_t mask; SDL_GamepadButton btn; } kMap[] = {
        {ORBIS_PAD_BUTTON_CROSS,          SDL_GAMEPAD_BUTTON_SOUTH},
        {ORBIS_PAD_BUTTON_CIRCLE,         SDL_GAMEPAD_BUTTON_EAST},
        {ORBIS_PAD_BUTTON_SQUARE,         SDL_GAMEPAD_BUTTON_WEST},
        {ORBIS_PAD_BUTTON_TRIANGLE,       SDL_GAMEPAD_BUTTON_NORTH},
        {ORBIS_PAD_BUTTON_TOUCH_PAD,      SDL_GAMEPAD_BUTTON_BACK},
        {ORBIS_PAD_BUTTON_OPTIONS,        SDL_GAMEPAD_BUTTON_START},
        {ORBIS_PAD_BUTTON_L3,             SDL_GAMEPAD_BUTTON_LEFT_STICK},
        {ORBIS_PAD_BUTTON_R3,             SDL_GAMEPAD_BUTTON_RIGHT_STICK},
        {ORBIS_PAD_BUTTON_L1,             SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
        {ORBIS_PAD_BUTTON_R1,             SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {ORBIS_PAD_BUTTON_UP,             SDL_GAMEPAD_BUTTON_DPAD_UP},
        {ORBIS_PAD_BUTTON_DOWN,           SDL_GAMEPAD_BUTTON_DPAD_DOWN},
        {ORBIS_PAD_BUTTON_LEFT,           SDL_GAMEPAD_BUTTON_DPAD_LEFT},
        {ORBIS_PAD_BUTTON_RIGHT,          SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
    };
    for (size_t i = 0; i < sizeof kMap / sizeof *kMap; i++) {
        bool down = (d.buttons & kMap[i].mask) != 0;
        if (down != g_ds4.btn[kMap[i].btn]) {
            g_ds4.btn[kMap[i].btn] = down;
            SDL_Event e;
            memset(&e, 0, sizeof e);
            e.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
            e.gbutton.which = g_ds4.id;
            e.gbutton.button = (Uint8)kMap[i].btn;
            e.gbutton.down = down;
            SDL_PushEvent(&e);
        }
    }
    Sint16 axes[6] = {
        stick_u8_to_s16(d.leftStick.x),
        stick_u8_to_s16(d.leftStick.y),
        stick_u8_to_s16(d.rightStick.x),
        stick_u8_to_s16(d.rightStick.y),
        trig_u8_to_s16(d.analogButtons.l2),
        trig_u8_to_s16(d.analogButtons.r2),
    };
    for (int a = 0; a < 6; a++) {
        if (abs((int)axes[a] - (int)g_ds4.axis[a]) > 256) {
            g_ds4.axis[a] = axes[a];
            SDL_Event e;
            memset(&e, 0, sizeof e);
            e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
            e.gaxis.which = g_ds4.id;
            e.gaxis.axis = (Uint8)a;
            e.gaxis.value = axes[a];
            SDL_PushEvent(&e);
        } else {
            g_ds4.axis[a] = axes[a];
        }
    }
}

void SDL_PumpEvents(void) {
    drain_main_calls();
    poll_ps4_pad();
}

bool SDL_PollEvent(SDL_Event *event) {
    SDL_PumpEvents();
    pthread_mutex_lock(&g_ev_lock);
    bool have = (g_ev_head != g_ev_tail);
    if (have) {
        if (event) *event = g_ev[g_ev_head];
        g_ev_head = (g_ev_head + 1) % EV_CAP;
    }
    pthread_mutex_unlock(&g_ev_lock);
    return have;
}

bool SDL_WaitEventTimeout(SDL_Event *event, Sint32 timeoutMS) {
    uint64_t end = timeoutMS > 0 ? SDL_GetTicks() + (uint64_t)timeoutMS : 0;
    for (;;) {
        if (SDL_PollEvent(event)) return true;
        if (timeoutMS == 0 || (timeoutMS > 0 && SDL_GetTicks() >= end)) return false;
        ps4_shim_sceKernelUsleep(2000);
    }
}

bool SDL_HasGamepad(void) { init_ps4_pad(); return g_ds4.handle >= 0; }
bool SDL_IsGamepad(SDL_JoystickID id) { return id == g_ds4.id && g_ds4.handle >= 0; }
SDL_JoystickID *SDL_GetGamepads(int *count) {
    init_ps4_pad();
    SDL_JoystickID *arr = calloc(2, sizeof(SDL_JoystickID));
    int n = (g_ds4.handle >= 0) ? 1 : 0;
    if (n) arr[0] = g_ds4.id;
    if (count) *count = n;
    return arr;
}
SDL_Gamepad *SDL_OpenGamepad(SDL_JoystickID id) {
    init_ps4_pad();
    return (id == g_ds4.id && g_ds4.handle >= 0) ? &g_ds4 : NULL;
}
void SDL_CloseGamepad(SDL_Gamepad *g) { (void)g; }
SDL_Gamepad *SDL_GetGamepadFromID(SDL_JoystickID id) { return (id == g_ds4.id && g_ds4.handle >= 0) ? &g_ds4 : NULL; }
SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad *g) { return g ? g->id : 0; }
const char *SDL_GetGamepadName(SDL_Gamepad *g) { return g ? "DualShock 4" : NULL; }
const char *SDL_GetGamepadNameForID(SDL_JoystickID id) { return id == g_ds4.id ? "DualShock 4" : NULL; }
SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad *g) { (void)g; return SDL_GAMEPAD_TYPE_PS4; }
SDL_GamepadType SDL_GetGamepadTypeForID(SDL_JoystickID id) { (void)id; return SDL_GAMEPAD_TYPE_PS4; }
int SDL_GetGamepadPlayerIndex(SDL_Gamepad *g) { (void)g; return 0; }
Uint16 SDL_GetGamepadVendorForID(SDL_JoystickID id) { (void)id; return 0x054C; }
Uint16 SDL_GetGamepadProductForID(SDL_JoystickID id) { (void)id; return 0x09CC; }
char *SDL_GetGamepadMappingForID(SDL_JoystickID id) { (void)id; return NULL; }
int SDL_AddGamepadMappingsFromFile(const char *file) { (void)file; return 0; }
bool SDL_SetGamepadMapping(SDL_JoystickID id, const char *mapping) { (void)id; (void)mapping; return false; }
SDL_PropertiesID SDL_GetGamepadProperties(SDL_Gamepad *g) { (void)g; return 1; }

bool SDL_GetGamepadButton(SDL_Gamepad *g, SDL_GamepadButton b) {
    if (!g || b < 0 || b >= SDL_GAMEPAD_BUTTON_COUNT) return false;
    return g->btn[b];
}
Sint16 SDL_GetGamepadAxis(SDL_Gamepad *g, SDL_GamepadAxis a) {
    if (!g || a < 0 || a >= 6) return 0;
    return g->axis[a];
}
SDL_GamepadAxis SDL_GetGamepadAxisFromString(const char *s) {
    if (!s) return SDL_GAMEPAD_AXIS_INVALID;
    if (!strcmp(s, "leftx")) return SDL_GAMEPAD_AXIS_LEFTX;
    if (!strcmp(s, "lefty")) return SDL_GAMEPAD_AXIS_LEFTY;
    if (!strcmp(s, "rightx")) return SDL_GAMEPAD_AXIS_RIGHTX;
    if (!strcmp(s, "righty")) return SDL_GAMEPAD_AXIS_RIGHTY;
    if (!strcmp(s, "lefttrigger")) return SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
    if (!strcmp(s, "righttrigger")) return SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
    return SDL_GAMEPAD_AXIS_INVALID;
}
SDL_GamepadButtonLabel SDL_GetGamepadButtonLabelForType(SDL_GamepadType t, SDL_GamepadButton b) {
    (void)t;
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return SDL_GAMEPAD_BUTTON_LABEL_CROSS;
    case SDL_GAMEPAD_BUTTON_EAST:  return SDL_GAMEPAD_BUTTON_LABEL_CIRCLE;
    case SDL_GAMEPAD_BUTTON_WEST:  return SDL_GAMEPAD_BUTTON_LABEL_SQUARE;
    case SDL_GAMEPAD_BUTTON_NORTH: return SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE;
    default: return SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
    }
}
bool SDL_RumbleGamepad(SDL_Gamepad *g, Uint16 lo, Uint16 hi, Uint32 duration_ms) {
    (void)duration_ms;
    if (!g || g->handle < 0) return false;
    OrbisPadVibeParam vp = {.lgMotor = (uint8_t)(lo >> 8), .smMotor = (uint8_t)(hi >> 8)};
    return scePadSetVibration(g->handle, &vp) == 0;
}
bool SDL_SetGamepadLED(SDL_Gamepad *g, Uint8 r, Uint8 gn, Uint8 b) {
    if (!g || g->handle < 0) return false;
    OrbisPadColor col = {.r = r, .g = gn, .b = b, .a = 255};
    return scePadSetLightBar(g->handle, &col) == 0;
}

// ---- Properties
bool SDL_GetBooleanProperty(SDL_PropertiesID props, const char *name, bool default_value) {
    if (props == 1 && name && !strcmp(name, SDL_PROP_GAMEPAD_CAP_RGB_LED_BOOLEAN)) return true;
    return default_value;
}
void *SDL_GetPointerProperty(SDL_PropertiesID props, const char *name, void *default_value) {
    (void)props; (void)name;
    return default_value;
}

// ---- Window, Display & Vulkan WSI
struct SDL_Window { int w, h; };
static struct SDL_Window g_win = {1920, 1080};
static SDL_DisplayMode g_mode = {.displayID = 1, .format = SDL_PIXELFORMAT_ABGR8888, .w = 1920, .h = 1080,
                                 .pixel_density = 1.0f, .refresh_rate = 60.0f};

bool SDL_Init(SDL_InitFlags flags) {
    g_main_tid = pthread_self();
    if (!g_t0_ns) g_t0_ns = now_mono_ns();
    if (flags & SDL_INIT_GAMEPAD) init_ps4_pad();
    return true;
}
bool SDL_InitSubSystem(SDL_InitFlags flags) { return SDL_Init(flags); }

SDL_Window *SDL_CreateWindow(const char *title, int w, int h, SDL_WindowFlags flags) {
    (void)title; (void)w; (void)h; (void)flags;
    g_win.w = 1920;
    g_win.h = 1080;
    return &g_win;
}
bool SDL_GetWindowSize(SDL_Window *w, int *pw, int *ph) {
    if (pw) *pw = w ? w->w : 1920;
    if (ph) *ph = w ? w->h : 1080;
    return true;
}
bool SDL_GetWindowSizeInPixels(SDL_Window *w, int *pw, int *ph) { return SDL_GetWindowSize(w, pw, ph); }
SDL_WindowFlags SDL_GetWindowFlags(SDL_Window *w) { (void)w; return SDL_WINDOW_FULLSCREEN | SDL_WINDOW_VULKAN | SDL_WINDOW_INPUT_FOCUS; }
float SDL_GetWindowPixelDensity(SDL_Window *w) { (void)w; return 1.0f; }
SDL_PropertiesID SDL_GetWindowProperties(SDL_Window *w) { (void)w; return 2; }
bool SDL_GetWindowPosition(SDL_Window *w, int *x, int *y) { (void)w; if (x) *x = 0; if (y) *y = 0; return true; }
bool SDL_SetWindowPosition(SDL_Window *w, int x, int y) { (void)w; (void)x; (void)y; return true; }
bool SDL_SetWindowSize(SDL_Window *w, int pw, int ph) { (void)w; (void)pw; (void)ph; return true; }
bool SDL_SetWindowFullscreen(SDL_Window *w, bool fs) { (void)w; (void)fs; return true; }
bool SDL_SetWindowIcon(SDL_Window *w, SDL_Surface *icon) { (void)w; (void)icon; return true; }
bool SDL_SyncWindow(SDL_Window *w) { (void)w; return true; }
bool SDL_GetWindowBordersSize(SDL_Window *w, int *t, int *l, int *b, int *r) {
    (void)w; if (t) *t = 0; if (l) *l = 0; if (b) *b = 0; if (r) *r = 0; return true;
}
bool SDL_GetWindowSafeArea(SDL_Window *w, SDL_Rect *rect) {
    (void)w; if (rect) { rect->x = 0; rect->y = 0; rect->w = 1920; rect->h = 1080; } return true;
}
SDL_DisplayID SDL_GetDisplayForWindow(SDL_Window *w) { (void)w; return 1; }
const SDL_DisplayMode *SDL_GetCurrentDisplayMode(SDL_DisplayID d) { (void)d; return &g_mode; }
bool SDL_GetDisplayUsableBounds(SDL_DisplayID d, SDL_Rect *r) {
    (void)d; if (r) { r->x = 0; r->y = 0; r->w = 1920; r->h = 1080; } return true;
}
SDL_DisplayOrientation SDL_GetCurrentDisplayOrientation(SDL_DisplayID d) { (void)d; return SDL_ORIENTATION_LANDSCAPE; }
SDL_Window *SDL_GetKeyboardFocus(void) { return &g_win; }
bool SDL_ShowCursor(void) { return true; }
bool SDL_HideCursor(void) { return true; }
bool SDL_CursorVisible(void) { return false; }
SDL_MouseButtonFlags SDL_GetMouseState(float *x, float *y) { if (x) *x = 0; if (y) *y = 0; return 0; }

const char *const *SDL_Vulkan_GetInstanceExtensions(Uint32 *count) {
    static const char *const kExt[] = {"VK_KHR_surface", "VK_EXT_headless_surface"};
    if (count) *count = 2;
    return kExt;
}

typedef VkResult (*PFN_vkCreateHeadlessSurfaceEXT_local)(VkInstance, const void *, const void *, VkSurfaceKHR *);
bool SDL_Vulkan_CreateSurface(SDL_Window *window, VkInstance instance, const struct VkAllocationCallbacks *allocator,
                              VkSurfaceKHR *surface) {
    (void)window;
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)ps4kit_vk_get_instance_proc_addr();
    PFN_vkCreateHeadlessSurfaceEXT_local fn =
        (PFN_vkCreateHeadlessSurfaceEXT_local)gipa(instance, "vkCreateHeadlessSurfaceEXT");
    if (!fn) { SDL_SetError("vkCreateHeadlessSurfaceEXT unavailable"); return false; }
    struct { uint32_t sType; const void *pNext; uint32_t flags; } ci = {1000256000u, NULL, 0};
    VkResult r = fn(instance, &ci, allocator, surface);
    if (r != VK_SUCCESS) { SDL_SetError("vkCreateHeadlessSurfaceEXT failed: %d", (int)r); return false; }
    return true;
}

// ---- Audio (libSceAudioOut 48 kHz float stereo pump thread)
// The device format is fixed here (48 kHz, F32, stereo: ORBIS_AUDIO_OUT_PARAM_FORMAT_FLOAT_STEREO takes exactly that);
// a source at another rate is resampled linearly on the way in. The ring is single producer / single consumer with
// atomic free-running positions, so neither the render thread nor the pump takes a lock to move audio: the mutex
// covers gain, paused, and the condition variable waiters.
#define AUDIO_GRAIN 512
#define AUDIO_RING_FRAMES 32768u  // (~683 ms stereo float ring; power of two: index by mask)
#define AUDIO_PRELOAD_GRAINS 2u
#define AUDIO_PORT_FULL 0x80260005

struct SDL_AudioStream {
    SDL_AudioSpec src;
    SDL_AudioStreamCallback callback;  // (filled by the pump when the ring runs low: SDL's stream callback)
    void *userdata;
    pthread_mutex_t lock;  // gain / paused / the pump's wait
    pthread_cond_t cv;     // (signalled by put and by the pump's consumption)
    float gain;
    bool paused;
    atomic_bool preload;  // (pump waits for the preload before resuming playback)
    atomic_bool quit;
    atomic_uint underruns;
    int32_t port;
    pthread_t thread;
    bool thread_started;
    // producer-only resampler state
    double phase;
    float last_l, last_r;
    bool have_last;
    atomic_size_t rpos, wpos;  // free-running stereo frames (masked into the ring)
    float ring[AUDIO_RING_FRAMES * 2];
};

// Wait on the stream condition for up to ms: false on timeout
static bool audio_cond_wait_ms(pthread_cond_t *cv, pthread_mutex_t *m, int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(cv, m, &ts) == 0;
}

// One source frame downmixed to stereo (S16 or float; 6 channels take centre and LFE in)
static inline void audio_decode_frame(const void *buf, int ch, bool is_s16, size_t i, float *l, float *r) {
    if (is_s16) {
        const int16_t *p = (const int16_t *)buf + i * (size_t)ch;
        *l = p[0] / 32768.0f;
        *r = (ch > 1 ? p[1] : p[0]) / 32768.0f;
        return;
    }
    const float *p = (const float *)buf + i * (size_t)ch;
    *l = p[0];
    *r = (ch > 1 ? p[1] : p[0]);
    if (ch >= 6) {
        *l += 0.707f * p[2] + 0.5f * p[4];
        *r += 0.707f * p[2] + 0.5f * p[5];
    }
}

static void audio_underrun_log(struct SDL_AudioStream *st) {
    unsigned n = atomic_fetch_add(&st->underruns, 1) + 1;
    static uint64_t last_ns;
    uint64_t now = SDL_GetTicksNS();
    if (n == 1 || now - last_ns > 1000000000ull) {
        last_ns = now;
        sdl_tracef("[retri-audio] underrun %u (ring empty)", n);
    }
}

static void *audio_pump_thread(void *arg) {
    struct SDL_AudioStream *st = (struct SDL_AudioStream *)arg;
    ps4_watch_thread("retri-audio");
    ps4_kit_set_thread_priority(400);
    float buf[AUDIO_GRAIN * 2];
    while (!atomic_load(&st->quit)) {
        pthread_mutex_lock(&st->lock);
        bool paused = st->paused;
        float gain = st->gain;
        pthread_mutex_unlock(&st->lock);

        size_t r = atomic_load_explicit(&st->rpos, memory_order_relaxed);
        size_t w = atomic_load_explicit(&st->wpos, memory_order_acquire);
        size_t avail = w - r;

        if (paused) {  // (what was queued is stale: dropped, and the ring is refilled before playing again)
            if (avail) atomic_store_explicit(&st->rpos, w, memory_order_release);
            atomic_store(&st->preload, true);
            memset(buf, 0, sizeof buf);
            pthread_mutex_lock(&st->lock);
            if (!avail) audio_cond_wait_ms(&st->cv, &st->lock, 20);
            pthread_mutex_unlock(&st->lock);
        } else {
            if (atomic_load(&st->preload)) {  // (2 grains before the first output: not a starving pump)
                if (st->callback && avail < AUDIO_PRELOAD_GRAINS * AUDIO_GRAIN)
                    st->callback(st->userdata, st, (int)((AUDIO_PRELOAD_GRAINS * AUDIO_GRAIN - avail) * 2 * sizeof(float)), 0);
                if (avail < AUDIO_PRELOAD_GRAINS * AUDIO_GRAIN) {
                    pthread_mutex_lock(&st->lock);
                    if (!st->paused && !atomic_load(&st->quit) && !st->callback)
                        audio_cond_wait_ms(&st->cv, &st->lock, 20);
                    pthread_mutex_unlock(&st->lock);
                    continue;  // (go around: avail is reloaded)
                }
                atomic_store(&st->preload, false);
            }
            else if (avail < AUDIO_PRELOAD_GRAINS * AUDIO_GRAIN) {
                if (st->callback)
                    st->callback(st->userdata, st, (int)((AUDIO_PRELOAD_GRAINS * AUDIO_GRAIN - avail) * 2 * sizeof(float)), 0);
                w = atomic_load_explicit(&st->wpos, memory_order_acquire);  // (the callback may have filled)
                avail = w - r;
            }
            size_t take = avail < AUDIO_GRAIN ? avail : AUDIO_GRAIN;
            for (size_t i = 0; i < take; i++) {
                size_t idx = (r + i) & (AUDIO_RING_FRAMES - 1);
                buf[i * 2 + 0] = st->ring[idx * 2 + 0] * gain;
                buf[i * 2 + 1] = st->ring[idx * 2 + 1] * gain;
            }
            if (take) {
                atomic_store_explicit(&st->rpos, r + take, memory_order_release);
                pthread_cond_broadcast(&st->cv);  // (a full grain: waiters that asked for space)
            }
            if (take < AUDIO_GRAIN) {  // (a whole grain goes out: the rest silence, and it is an underrun)
                memset(buf + take * 2, 0, (AUDIO_GRAIN - take) * 2 * sizeof(float));
                audio_underrun_log(st);
            }
        }

        // A full port (another handle of the app holds the device) leaves the grain unqueued: retry it.
        for (;;) {
            int32_t rc = sceAudioOutOutput(st->port, buf);
            if (rc == (int32_t)AUDIO_PORT_FULL) {
                if (atomic_load(&st->quit)) break;
                SDL_Delay(1);
                continue;
            }
            if (rc < 0) sdl_tracef("[retri-audio] output: 0x%x", (unsigned)rc);
            break;
        }
    }
    return NULL;
}

static bool g_audio_inited;
static int32_t audio_port_open(int32_t user_id) {
    return sceAudioOutOpen(user_id, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0, AUDIO_GRAIN, 48000,
                           ORBIS_AUDIO_OUT_PARAM_FORMAT_FLOAT_STEREO);
}

// The port is opened for the user and handed to the bus; a user it refuses gets the system user instead
static int32_t audio_port_open_on_bus(void) {
    int32_t port = audio_port_open(g_user_id);
    int32_t r = port < 0 ? port : sceMbusAddHandleByUserId(AUDIO_OUT_MBUS_CLASS, port, g_user_id, 0, 0, 0);
    sdl_tracef("[retri-audio] open user %d: port %d, mbus 0x%x", g_user_id, port, (unsigned)r);
    if (port >= 0 && r >= 0) return port;
    if (port >= 0) sceAudioOutClose(port);
    if (g_user_id == ORBIS_USER_SERVICE_USER_ID_SYSTEM) {
        if (port < 0) SDL_SetError("sceAudioOutOpen failed: 0x%x", (unsigned)port);
        return -1;
    }
    port = audio_port_open(ORBIS_USER_SERVICE_USER_ID_SYSTEM);
    r = port < 0 ? port : sceMbusAddHandleByUserId(AUDIO_OUT_MBUS_CLASS, port, ORBIS_USER_SERVICE_USER_ID_SYSTEM, 0, 0, 0);
    sdl_tracef("[retri-audio] open system user: port %d, mbus 0x%x", port, (unsigned)r);
    if (port < 0) SDL_SetError("sceAudioOutOpen failed: 0x%x", (unsigned)port);
    else if (r < 0) sdl_tracef("[retri-audio] system port %d left off the bus", port);
    return port;
}

SDL_AudioStream *SDL_OpenAudioDeviceStream(SDL_AudioDeviceID devid, const SDL_AudioSpec *spec,
                                           SDL_AudioStreamCallback callback, void *userdata) {
    (void)devid;
    ensure_user_service();
    if (!g_audio_inited) {
        g_audio_inited = true;
        int32_t mr = sceMbusInit(0, 0);
        int32_t ar = sceMbusAttachToApplicationByPid((int32_t)getpid(), AUDIO_OUT_MBUS_CLASS, 0);
        sdl_tracef("[retri-audio] Mbus init=0x%x attach=0x%x", (unsigned)mr, (unsigned)ar);
        sceAudioOutInit();
        sceAudioOutMbusInit();
    }
    int32_t port = audio_port_open_on_bus();
    if (port < 0) return NULL;
    int32_t vols[8] = {0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000};
    sceAudioOutSetVolume(port, 0x03, vols);
    struct SDL_AudioStream *st = calloc(1, sizeof *st);
    st->src = spec ? *spec : (SDL_AudioSpec){SDL_AUDIO_F32, 2, 48000};
    st->callback = callback;
    st->userdata = userdata;
    st->gain = 1.0f;
    st->paused = true;
    st->port = port;
    atomic_store(&st->preload, true);
    pthread_mutex_init(&st->lock, NULL);
    pthread_cond_init(&st->cv, NULL);
    if (pthread_create(&st->thread, NULL, audio_pump_thread, st) == 0) st->thread_started = true;
    return st;
}

// A port that never answers must not hang the teardown: 300 ms, then the stream is freed anyway
static void audio_join_timeout(pthread_t t, int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    if (pthread_timedjoin_np(t, NULL, &ts) != 0) sdl_tracef("[retri-audio] pump still busy after %d ms", ms);
}

void SDL_DestroyAudioStream(SDL_AudioStream *st) {
    if (!st) return;
    atomic_store(&st->quit, true);
    pthread_mutex_lock(&st->lock);
    pthread_cond_broadcast(&st->cv);
    pthread_mutex_unlock(&st->lock);
    if (st->thread_started) audio_join_timeout(st->thread, 300);
    if (st->port >= 0) {
        sceMbusRemoveHandle(AUDIO_OUT_MBUS_CLASS, st->port);
        sceAudioOutClose(st->port);
    }
    pthread_cond_destroy(&st->cv);
    pthread_mutex_destroy(&st->lock);
    free(st);
}
SDL_AudioDeviceID SDL_GetAudioStreamDevice(SDL_AudioStream *st) { return st ? 1 : 0; }
bool SDL_GetAudioDeviceFormat(SDL_AudioDeviceID devid, SDL_AudioSpec *spec, int *sample_frames) {
    (void)devid;
    if (spec) { spec->format = SDL_AUDIO_F32; spec->channels = 2; spec->freq = 48000; }
    if (sample_frames) *sample_frames = AUDIO_GRAIN;
    return true;
}
bool SDL_PauseAudioStreamDevice(SDL_AudioStream *st) {
    if (!st) return false;
    pthread_mutex_lock(&st->lock);
    st->paused = true;
    pthread_cond_broadcast(&st->cv);
    pthread_mutex_unlock(&st->lock);
    return true;
}
bool SDL_ResumeAudioStreamDevice(SDL_AudioStream *st) {
    if (!st) return false;
    pthread_mutex_lock(&st->lock);
    st->paused = false;
    atomic_store(&st->preload, true);
    pthread_cond_broadcast(&st->cv);
    pthread_mutex_unlock(&st->lock);
    return true;
}
float SDL_GetAudioStreamGain(SDL_AudioStream *st) { return st ? st->gain : 1.0f; }
bool SDL_SetAudioStreamGain(SDL_AudioStream *st, float gain) {
    if (!st) return false;
    pthread_mutex_lock(&st->lock); st->gain = gain; pthread_mutex_unlock(&st->lock);
    return true;
}

static size_t audio_frame_bytes(const struct SDL_AudioStream *st) {
    size_t ch = st->src.channels > 0 ? (size_t)st->src.channels : 2;
    return ch * (st->src.format == SDL_AUDIO_S16 ? sizeof(int16_t) : sizeof(float));
}

int SDL_GetAudioStreamQueued(SDL_AudioStream *st) {
    if (!st) return 0;
    size_t r = atomic_load_explicit(&st->rpos, memory_order_acquire);
    size_t w = atomic_load_explicit(&st->wpos, memory_order_acquire);
    return (int)((w - r) * audio_frame_bytes(st));
}

// Waits (on the pump's signal) until fewer than below_bytes are queued, or timeout_ms passes
bool SDL_Ps4AudioStreamWaitDrain(SDL_AudioStream *st, int below_bytes, int timeout_ms) {
    if (!st) return false;
    size_t fb = audio_frame_bytes(st);
    pthread_mutex_lock(&st->lock);
    for (;;) {
        size_t r = atomic_load_explicit(&st->rpos, memory_order_acquire);
        size_t w = atomic_load_explicit(&st->wpos, memory_order_acquire);
        if ((w - r) * fb < (size_t)below_bytes) break;
        if (!audio_cond_wait_ms(&st->cv, &st->lock, timeout_ms)) break;
    }
    pthread_mutex_unlock(&st->lock);
    return true;
}

bool SDL_PutAudioStreamData(SDL_AudioStream *st, const void *buf, int len) {
    if (!st || !buf || len <= 0) return false;
    int ch = st->src.channels > 0 ? st->src.channels : 2;
    size_t fb = audio_frame_bytes(st);
    bool is_s16 = (st->src.format == SDL_AUDIO_S16);
    size_t nframes = (size_t)len / fb;
    if (!nframes) return true;
    // The device is 48 kHz: another source rate is resampled linearly here (32 kHz would play fast otherwise)
    double step = st->src.freq > 0 && st->src.freq != 48000 ? (double)st->src.freq / 48000.0 : 1.0;
    size_t w = atomic_load_explicit(&st->wpos, memory_order_relaxed);
    size_t r = atomic_load_explicit(&st->rpos, memory_order_acquire);
    size_t space = (size_t)AUDIO_RING_FRAMES - (w - r);
    if (!space) return true;
    size_t wrote = 0;
    if (step == 1.0) {
        size_t n = nframes < space ? nframes : space;
        for (size_t i = 0; i < n; i++) {
            float L, R;
            audio_decode_frame(buf, ch, is_s16, i, &L, &R);
            size_t idx = (w + i) & (AUDIO_RING_FRAMES - 1);
            st->ring[idx * 2 + 0] = L;
            st->ring[idx * 2 + 1] = R;
        }
        wrote = n;
    } else {
        double t = st->phase;
        float last_l = st->last_l, last_r = st->last_r;
        while (t < (double)nframes && wrote < space) {
            long k = (long)floor(t);
            float f = (float)(t - (double)k);
            float a_l, a_r, b_l, b_r;
            if (k < 0) {
                if (st->have_last) a_l = last_l, a_r = last_r;
                else audio_decode_frame(buf, ch, is_s16, 0, &a_l, &a_r);
                audio_decode_frame(buf, ch, is_s16, 0, &b_l, &b_r);
            } else {
                size_t k0 = (size_t)k < nframes - 1 ? (size_t)k : nframes - 1;
                size_t k1 = k0 + 1 < nframes ? k0 + 1 : k0;
                audio_decode_frame(buf, ch, is_s16, k0, &a_l, &a_r);
                if (k1 == k0) { b_l = a_l; b_r = a_r; }
                else audio_decode_frame(buf, ch, is_s16, k1, &b_l, &b_r);
            }
            size_t idx = (w + wrote) & (AUDIO_RING_FRAMES - 1);
            st->ring[idx * 2 + 0] = a_l + (b_l - a_l) * f;
            st->ring[idx * 2 + 1] = a_r + (b_r - a_r) * f;
            wrote++;
            t += step;
        }
        st->phase = t - (double)nframes;
        if (st->phase < -1.0) st->phase = -1.0;
        audio_decode_frame(buf, ch, is_s16, nframes - 1, &st->last_l, &st->last_r);
        st->have_last = true;
    }
    if (wrote) {
        atomic_store_explicit(&st->wpos, w + wrote, memory_order_release);
        pthread_cond_broadcast(&st->cv);  // (the pump/idle waiters)
    }
    return true;
}

// ---- Desktop / keyboard / surface / dialog stubs
SDL_Surface *SDL_CreateSurfaceFrom(int w, int h, SDL_PixelFormat fmt, void *pixels, int pitch) {
    (void)w; (void)h; (void)fmt; (void)pixels; (void)pitch; return NULL;
}
void SDL_DestroySurface(SDL_Surface *s) { (void)s; }
SDL_Surface *SDL_LoadPNG(const char *file) { (void)file; return NULL; }
bool SDL_SavePNG(SDL_Surface *s, const char *file) { (void)s; (void)file; return false; }

bool SDL_ShowSimpleMessageBox(SDL_MessageBoxFlags flags, const char *title, const char *msg, SDL_Window *w) {
    (void)flags; (void)w;
    sdl_tracef("[retri-msgbox] %s: %s", title ? title : "", msg ? msg : "");
    return true;
}
bool SDL_ShowMessageBox(const SDL_MessageBoxData *data, int *buttonid) {
    if (data) sdl_tracef("[retri-msgbox] %s: %s", data->title ? data->title : "", data->message ? data->message : "");
    if (buttonid) *buttonid = 0;
    return true;
}
void SDL_ShowOpenFileDialog(SDL_DialogFileCallback cb, void *ud, SDL_Window *w, const SDL_DialogFileFilter *f,
                            int nf, const char *def, bool multi) {
    (void)w; (void)f; (void)nf; (void)def; (void)multi;
    if (cb) cb(ud, NULL, -1);
}
void SDL_ShowOpenFolderDialog(SDL_DialogFileCallback cb, void *ud, SDL_Window *w, const char *def, bool multi) {
    (void)w; (void)def; (void)multi;
    if (cb) cb(ud, NULL, -1);
}
void SDL_ShowSaveFileDialog(SDL_DialogFileCallback cb, void *ud, SDL_Window *w, const SDL_DialogFileFilter *f,
                            int nf, const char *def) {
    (void)w; (void)f; (void)nf; (void)def;
    if (cb) cb(ud, NULL, -1);
}
bool SDL_OpenURL(const char *url) { (void)url; return false; }

bool SDL_StartTextInput(SDL_Window *w) { (void)w; return false; }
bool SDL_StopTextInput(SDL_Window *w) { (void)w; return true; }
bool SDL_TextInputActive(SDL_Window *w) { (void)w; return false; }
bool SDL_SetTextInputArea(SDL_Window *w, const SDL_Rect *r, int c) { (void)w; (void)r; (void)c; return true; }
bool SDL_ScreenKeyboardShown(SDL_Window *w) { (void)w; return false; }

const char *SDL_GetScancodeName(SDL_Scancode sc) { (void)sc; return ""; }
SDL_Scancode SDL_GetScancodeFromName(const char *name) { (void)name; return SDL_SCANCODE_UNKNOWN; }
SDL_Scancode SDL_GetScancodeFromKey(SDL_Keycode key, SDL_Keymod *mod) { (void)key; if (mod) *mod = 0; return SDL_SCANCODE_UNKNOWN; }
SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode sc, SDL_Keymod mod, bool key_event) { (void)sc; (void)mod; (void)key_event; return 0; }

bool SDL_GetPathInfo(const char *path, SDL_PathInfo *info) {
    struct stat st;
    if (!path || stat(path, &st) != 0) return false;
    if (info) {
        memset(info, 0, sizeof *info);
        info->type = S_ISDIR(st.st_mode) ? SDL_PATHTYPE_DIRECTORY : S_ISREG(st.st_mode) ? SDL_PATHTYPE_FILE : SDL_PATHTYPE_OTHER;
        info->size = (Uint64)st.st_size;
    }
    return true;
}

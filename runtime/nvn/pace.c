// Frame pacing, shared by the Metal (metal.m) and Vulkan (vulkan/device.c) presents: each presented frame calls
// pace_frame() on the presenting thread, and the backends pass the game's timing counters through pace_end_counter().
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../game_addresses.h"
#include "../rt.h"
#include "../settings.h"
#include "hud_stats.h"
#include "interp.h"
#include "pace.h"
#include "slowframe.h"

// The game advances its world one fixed step per frame in its 60 fps mode, and two steps per frame in its 30 fps mode
// (measured: Link walks twice as far per frame there) - so a 60-mode frame that takes 20 ms plays in slow motion, while
// the 30 mode plays at full speed. The game picks the mode itself every frame (its frame controller f_700000c910, from
// 0x700000ca44): the extra vsyncs it waits next become those its last frame missed, one fewer when that frame's CPU time
// and GPU time (its timing counters) were both under its limits (13.33 / 14.17 ms), kept between a least and a most
// (0 and 1, on the game manager). One missed vsync takes it to 30, and one quick frame - or one that came a vsync early
// after a late one - back to 60: no hysteresis. Our frames can be slow for reasons its GPU time doesn't show (command
// translation, a slower CPU), and a machine near the edge flipped 60 / 30 every few frames (a Steam Deck at 1x: 35-45
// fps, issue #40), also while the counters below reported slow frames.
// So each presented frame's busy time is measured (present to present, minus the time the presenting thread was
// blocked in kernel waits, sleeps and the window's image: idle); when frames don't fit 60 (12 of the last 60 over
// 16.2 ms or, in gameplay, shown a vsync late - see pace_frame -, and the median frame within ~3 ms of that: a few
// hitches or spikes in frames that otherwise fit don't count), the game is held in its 30 fps mode: its least extra
// vsyncs becomes 1, and the counters report a frame of at least PACE_SLOW_NS as before (its own dynamic resolution,
// which read them too, is off: runtime/gen/patches.cpp GAME_DYNRES_SITE).
// Its 30 fps mode is two world steps a frame (+0x4e0 counts the extra one down) and a present interval of 2 (+0x4e1 + 1,
// to nvnWindowSetPresentInterval). On the Switch the display waits out that interval; here nothing did, so a held
// frame that fit in one vsync was still shown after one: the game asked for interval 2 the whole hold, yet a Steam
// Deck's held frames were half 16.7 ms apart (35-45 fps, issue #40) and a Mac's with headroom 9 in 10. So while held,
// the presenting thread waits out the interval itself (hold_cadence): two vsyncs a frame.
// It can't flip back on a quick frame then; we let it go back on headroom, by what a frame would cost at 60: the game
// thread's busy time less its second world step, or the render thread's CPU time for the frame when that's more (at 30
// a render-bound machine's game thread barely waits for it: its busy time alone would look like headroom):
//   clear: under 11 ms on average and none of the last 60 over 14.5 ms, 60 frames in a row (2 s at 30) times the
//     backoff up to 4x (a light scene after a heavy one doesn't wait long);
//   enough: the median under 13.5 ms and at most 4 of the last 60 over 16.2 ms, 150 frames in a row (5 s at 30) times
//     the backoff.
// Both count gameplay frames of one scene only (issue #92: a Vega 8 went back to 60 on the pause menu, ~13 passes a
// frame, then ran gameplay at 40-55 fps - slow motion - for 2-4 s until held again): frames without the world on screen
// (the pause menu, title, file select: no scene composite, mirror.c) don't count, and a scene change (level, camera
// zone - a dungeon room -, the menu opening or closing, a load) starts both over. And when the backend times the GPU
// (pace_gpu_ns), its time per frame must fit too, on average under PACE_GPU_MS: CPU headroom says nothing on a
// GPU-bound machine (under PACE_GPU_LATE_MS when frames shown late started the hold; the clear way back wants
// PACE_GPU_LATE_BACKOFF_MS when backing off). (Held, the game draws once per frame as at 60 - the second world step
// is CPU work only - so its GPU time per frame is what a frame at 60 would take, or more: a GPU at half load may
// clock down.)
// Backoff (issues #70, #40): a machine right at the edge (a handheld on a low power profile) gains headroom at 30 fps
// just by cooling down, goes back to 60, and doesn't fit again a few seconds later - 60 / 30 flicker. Falling back
// within 20 s of going back doubles the wait (up to 16x: 80 s for "enough"); a minute at 60 resets it. The backoff
// only ever lengthens the wait: a hold must end some time on a machine that fits 60 (an iPad Pro at a fixed
// resolution, GPU 11.3 ms a frame after a steady 60, stayed at 30 for minutes until a setting change: nothing lowers
// the GPU time at a fixed resolution, and a limit it never reaches is a hold for good).
// The GPU time at 30 is not always the GPU time at 60 (the same iPad: 11.8 ms a frame held, 13-16 at 60 after a few
// seconds there, the game thread waiting for its frames - busy - until held again): a clear way back the backoff
// never lengthened past 4x flickered 60 / 30 every 18 s for 8 minutes. So the clear way back after a failed return
// wants the GPU PACE_GPU_BACKOFF_UNDER_MS under what it was at that return (gpu_back): a lighter scene still gets
// back in 2 s times the backoff, the same scene takes the enough way (5 s times the backoff, up to 80 s).
// Hitches aren't frames that don't fit 60 (an M3 Max at 5120x1440, GPU 10-13 ms a frame, held at 30 after door jumps,
// save commits, bushes' items spawning, texture hash stalls): one stall makes the next frames come a vsync late in a
// burst (12 of 60, none by busy time), then the release waited for a GPU time it never reached. So:
// - for PACE_GRACE_NS after a hitch (pace_hitch: a level load or change, a door jump, a save commit, a movie, an item
//   spawned, a render scale change; or a frame over 100 ms) frames are left out of the count, late or busy;
// - the frames over must be spread through the window (some in each quarter of it: 15 frames, 1/4 s at 60), not
//   bunched as after a hitch nothing signalled.
// A render scale change (Dynamic resolution's step, output_scale.c) is taken when frames are already late, and on a
// paced GPU (a phone, a tablet: its clock follows the load) those late frames have a fallout - the game's own 30 fps
// mode gives the GPU idle time, its clock drops, and the frames come 2-4 vsyncs apart for 1-2.5 s whatever the factor
// (an iPhone 15 Pro at 0.90: game GPU 27-39 ms a frame against 13 on time, then 12.5 at a steady 30). The step
// itself costs nothing (a raise with frames on time: 60.0 fps, no GPU waits) - but the fallout ran past the
// second of grace, 35 of the next 60 frames were over, and the game was held at 30 for 10 s; then a probe for 60, a
// late frame, a step, the fallout, 30 again. So after a render scale change the grace lasts until the frames have
// settled - PACE_SETTLE_FRAMES in a row neither late nor busy - at least PACE_GRACE_NS and at most PACE_GRACE_MAX_NS:
// a GPU that doesn't fit 60 at all is held once Dynamic stops stepping (at its floor, or its fit), as before.
// Resolution first (with Dynamic resolution on): while Dynamic can still lower the render scale (it is above its floor,
// the Minimum resolution setting), frames the GPU makes late or slow don't hold the game at 30 - a lower resolution
// fixes those, a hold doesn't (output_scale_dynamic_state; Dynamic steps down, several steps at once when frames
// miss 60 outright). The hold comes once Dynamic is at its floor and frames still don't fit, or when the CPU is the
// limit at any factor: the game thread's or the render thread's CPU time for a frame (tc, rc: real CPU time, not this
// thread's busy time - 25 of the 35 "busy" frames of an iPhone's hold were the game thread waiting on the GPU) over
// 16.2 ms in 12 of the window's 60 frames, which no resolution helps. With Dynamic off, or at a fixed resolution, the
// hold is as before. Dynamic reads the CPU's count too (pace_cpu_frames): the CPU's late frames are no reason for a
// step down, nor a hold of the CPU's a reason to probe for 60 at a lower resolution.
// Dynamic resolution's hold (output_scale.c) and this one meet: Dynamic held at 30 raises its factor while 30 fits, and a
// GPU at half load clocks down (Turnip on a Retroid Pocket 5: G + W 17 ms at 360p held, 7 ms at 540p at 60), so the GPU
// time above never comes under 13 ms - the way back was Dynamic's look for 60 at its floor, which only lowered the
// resolution and left the game in its 30 fps mode: it failed every time and waited up to a minute between tries. That
// look now ends this hold too (pace_try_60), with a hitch's grace; frames that don't fit hold again as on a first try.
// A paced GPU (a phone, a tablet: its clock drops the longer it idles at 30, so the GPU time above only grows while
// held - an iPhone 15 Pro read 12 ms just held and 23 ms 15 s later) gets the same look from Dynamic at the factor it
// has (a step under it when the device is hot: the factor held at is the one whose clock was cut), once this hold has
// lasted Dynamic's probe wait (output_scale.c g_pace_hold_at); Dynamic sits still until then.
// A user setting that changes the GPU's load (the resolution, the upscaler, anti-aliasing: pace_settings_changed) starts
// the hold and the backoff over: they were learned under the old load (after 4x, where 60 was out of reach, a lower
// resolution stayed at 30 outdoors, backing off: up to 16x the wait). The hold ends and 60 gets a
// fresh try, with a hitch's grace; frames that don't fit hold again as on a first try. Dynamic's own steps are not
// a setting change: its scale follows the load, and a reset there would bring back the 60 / 30 flicker on the edge.
// LARECOMP_PACE=0: off (the game's own choice, flips and all).
// The console (PS4): its frames are not near the limit at all for whole scenes - 8.1 fps, 124 ms a frame in the log
// of 2026-12-11's overworld, where the 30 fps mode's two world steps a frame are the only thing that keeps it moving.
// Two rules written for machines that reach 60 broke there: a frame over 100 ms was a load / hitch and restarted the
// window (every frame at 8 fps is over 100 ms, so nothing filled and no hold ever happened - a 60 s log with no
// [pace] line at all), and the ways back counted frames (60 and 150), which at 8 fps are 7.4 s and 18 s rather than
// 2 and 5. So stalls are relative to what the machine has been doing, the hold also takes 30 frames over in a row
// with the median over two frames' budget (0.5 s, not 7.4 s), the ways back are times with a floor of frames, and the
// backoff resets after 30 s. EoW's own 30 / 60 switch was off (rt_other_fps_limit) - the hold is the game's 30 fps
// mode again.
#define PACE_SLOW_NS 20000000ull
// The values that paragraph is about (the console's own): no window, no 2 s / 5 s waits and no minute-long backoff at
// 8 fps - the times are the console's frames, not a 60 fps machine's. The GPU limits stay the ones below: the log's
// scenes are 3x over them, and nothing measured them at 1080p on the console's flip present yet.
#define PACE_BACKOFF_MAX 16
#define PACE_RESET_NS 30000000000ull  // (a backoff ends after this long at 60: see above)
#define PACE_HOLD_MED_MS 33.0f        // (a median over two frames' budget: 60 is out of reach, the 30 mode halves it)
#define PACE_FAST_HOLD 30             // (and this many frames over in a row: 0.5 s at 60, 3.7 s at 8 fps)
#define PACE_GPU_MS 15.0  // (16.7 ms a frame at 60, less some for the window image and jitter)
// A hold that frames shown late started (see pace_frame): the GPU's own time must leave room for the window's image and
// the present: 13 ms (78% of 16.7). Measured on an M3 Max at 5120x1440: back at 13.8 ms, slow motion at once; at
// 10-13 ms (5.2-6.7 in light scenes) a steady 60. After a failed return to 60 (backing off) the clear way back - 2 s
// at 30 times the backoff - wants 10: a GPU in between takes the enough way (5 s times the backoff, up to 80 s), so
// an edge that gains its headroom by cooling down doesn't flip every few seconds, and 10-13 ms still gets back.
#define PACE_GPU_LATE_MS 13.0
#define PACE_GPU_LATE_BACKOFF_MS 10.0
// A hold that busy frames started, after a failed return (backing off): the clear way back wants the GPU this much
// under its time at that return (see above; the iPad's returns read 11.4-13.0 ms, half a ms apart).
#define PACE_GPU_BACKOFF_UNDER_MS 2.0
#define PACE_GRACE_NS 1000000000ull
#define PACE_GRACE_MAX_NS 4000000000ull  // a render scale change's grace at most (see above)
#define PACE_SETTLE_FRAMES 10            // ... ends once this many frames in a row are on time
#define PACE_CPU_MS 16.2                 // a frame the CPU alone made slow: the game thread's or the render thread's time over this
// The two ways back to 60 count frames of clear headroom; on a slow machine 60 frames are not the 2 s they were meant to
// be (7.4 s at 8 fps), so each way is a time - and a floor of frames, so a burst of 3 clear frames at 8 fps doesn't do.
#define PACE_CLEAR_NS 2000000000ull
#define PACE_ENOUGH_NS 5000000000ull
#define PACE_CLEAR_MIN 40
#define PACE_ENOUGH_MIN 60
extern __thread uint64_t g_blocked_ns;  // kernel.c: this thread's time blocked in waits / sleeps
static _Atomic bool pace_slow;
static uint64_t stat_pace_over;
static int ncpu;  // frames of the last 60 over by CPU time (see "Resolution first")
int pace_cpu_frames(void) { return ncpu; }

// Holds the game in its 30 fps mode (see above): the least number of extra vsyncs its frame controller may choose
// (game manager +0x4e2, normally 0) is 1 while slow, the game's own value again after. Re-asserted every frame while held.
// Returns whether the game is held (not when it allows no 30 fps mode itself: its most, +0x4e3, is 0).
#define FW_MIN_EXTRA_VSYNCS 0x4e2  // (+0x4e3: the most, 1 - its 30 fps mode; +0x4e0 / +0x4e1: the current choice)
// FPS target (Video settings: Dynamic resolution's while it's on, else Resolution's FPS row - settings_fps_target): 30 keeps the game in its 30 fps mode, and
// "30 outdoors, 60 indoors" does it in the overworld (the level Field: Mabe Village, the beaches, the forest...) and
// not in houses, caves and dungeons. 60 is the pacer's own choice as before. Dynamic resolution follows the same
// target (output_scale.c dyn_update).
bool pace_target_30(void) {
#ifdef PACE_TEST
    return false;
#else
    extern const char *game_level_name(void);  // hle/widescreen.c
    extern const char *warp_other_current_level(void);  // hle/warp_other.c: another game's level, from its file read
    int t = settings_fps_target();
    // (EoW's overworld is a level named Field too: its level file, the last one read)
    return t == FPS_TARGET_30 ||
           (t == FPS_TARGET_MIXED && !strcmp(game_other() ? warp_other_current_level() : game_level_name(), "Field"));
#endif
}

static bool hold_30(bool on) {
    static bool held;
    on = on || pace_target_30();  // (the FPS target: held whatever the pacer measures)
    static uint8_t saved;
#ifdef PACE_TEST  // (tools/test_pace.c: a simulated game manager)
    extern uint64_t pace_test_game_mgr;
    uint64_t fw = pace_test_game_mgr;
#else
    uint64_t fw = game_other() ? 0 : *(volatile uint64_t *)(uintptr_t)GA(GAME_MGR);  // (another game: no LA state)
#endif
    if (!fw) return held = false;  // (between boots / before the game set up)
    volatile uint8_t *min = (volatile uint8_t *)(uintptr_t)(fw + FW_MIN_EXTRA_VSYNCS), *max = min + 1;
    if (on && *max >= 1) {
        if (!held) saved = *min, held = true;
        *min = 1;
    } else if (held) {
        *min = saved, held = false;
    }
    return held;
}

// The held 30 fps mode's present interval (see above): called last in each frame's pace_frame, after its present. The
// game then waits for the next vsync (a frame that took 20 ms is shown 33 ms after the one before it: the wait is
// for the next vsync, not one already passed). Held, a frame that started after vsync S may not let the game start
// the next one before S + 2: if vsync S + 1 hasn't come yet, wait for it here. (The time counts as blocked: idle.)
extern volatile uint64_t g_vsync_count, g_vsync_ns;  // runtime/hle/vi.c
// The vsync count the game last went on from here (its next frame: from the vsync after). Another game keeps its own
// (pace_other_cadence, at its acquire, with the game's interval): this wait would be a second one from a different
// anchor and add a vsync to every held frame there.
static uint64_t v_exit;
static void hold_cadence(bool held) {
    if (held && v_exit && !game_other()) {
        uint64_t target = v_exit + 2, t0 = plat_now_ns(), n;
        // (bounded: a stalled vsync timer must not stall the game - two vsyncs and a bit at most)
        for (;;) {
            uint64_t vt = __atomic_load_n(&g_vsync_ns, __ATOMIC_ACQUIRE);  // (first: the count is then at least its vsync's,
            n = __atomic_load_n(&g_vsync_count, __ATOMIC_ACQUIRE);          // so a vsync in between only wakes us early)
            if (n >= target || plat_now_ns() - t0 > 40000000ull) break;
            uint64_t at = vt + (target - n) * 16666667ull + 250000ull;
            uint64_t now = plat_now_ns();
            plat_sleep_until_ns(at > now + 100000ull ? at : now + 100000ull);
        }
        g_blocked_ns += plat_now_ns() - t0;
    }
    if (!game_other()) v_exit = __atomic_load_n(&g_vsync_count, __ATOMIC_ACQUIRE);
}

static float median60(const float *v) {
    float s[60];
    memcpy(s, v, sizeof s);
    for (int i = 1; i < 60; i++)  // (insertion sort: 60 floats a frame)
        for (int j = i; j > 0 && s[j - 1] > s[j]; j--) { float t = s[j]; s[j] = s[j - 1], s[j - 1] = t; }
    return (s[29] + s[30]) / 2;
}

// Any thread: a one-off stall (why: what, for the log) - the next PACE_GRACE_NS of frames don't count (see above).
static uint64_t hitch_at;
static const char *hitch_why;
void pace_hitch(const char *why) {
    __atomic_store_n(&hitch_why, why, __ATOMIC_RELAXED);
    __atomic_store_n(&hitch_at, plat_now_ns(), __ATOMIC_RELEASE);
}

// Any thread: a user setting changed the GPU's load (what: "resolution", "upscaler", "anti-aliasing"); pace_frame
// starts over on its next frame (see above).
static const char *reset_what;
void pace_settings_changed(const char *what) {
    pace_hitch(what[0] == 'r' ? "a resolution setting change" : what[0] == 'u' ? "an upscaler setting change"
                                                                               : "an anti-aliasing setting change");
    __atomic_store_n(&reset_what, what, __ATOMIC_RELEASE);
#ifndef PACE_TEST
    extern void interp_budget_reset(void);  // (frame interpolation's GPU budget: interp.c)
    interp_budget_reset();
#endif
}

static int try_60;
void pace_try_60(void) { __atomic_store_n(&try_60, 1, __ATOMIC_RELEASE); }

bool pace_is_slow(void) { return pace_slow; }
uint64_t pace_frames_over(void) {
    uint64_t n = stat_pace_over;
    stat_pace_over = 0;
    return n;
}

// LARECOMP_SPIKE_MS=<ms> [LARECOMP_SPIKE_EVERY=<frames>, default 60]: the presenting (game) thread sleeps that long
// every that many frames from frame 2700 on (in play after a scripted load): a CPU-side hitch with the GPU idle
// (dynamic resolution tests). LARECOMP_SPIKE_FROM / LARECOMP_SPIKE_UNTIL=<frame>: other first / last frames (with
// EVERY=1: a machine too slow for 60 for a while - the 30 fps hold and the way back, frame pacing tests).
// LARECOMP_SPIKE_IDLE=1: the sleep counts as idle (blocked), as a wait for the GPU's frame through the window's image
// does - frames shown late with a short busy time (a GPU-bound machine).
static void spike_test(void) {
    static long ms = -1, every, frame, from, until, idle;
    if (ms < 0) {
        idle = getenv("LARECOMP_SPIKE_IDLE") && atoi(getenv("LARECOMP_SPIKE_IDLE"));
        ms = getenv("LARECOMP_SPIKE_MS") ? atol(getenv("LARECOMP_SPIKE_MS")) : 0;
        every = getenv("LARECOMP_SPIKE_EVERY") ? atol(getenv("LARECOMP_SPIKE_EVERY")) : 60;
        if (every < 1) every = 60;
        from = getenv("LARECOMP_SPIKE_FROM") ? atol(getenv("LARECOMP_SPIKE_FROM")) : 2700;
        until = getenv("LARECOMP_SPIKE_UNTIL") ? atol(getenv("LARECOMP_SPIKE_UNTIL")) : 0;
    }
    if (ms > 0 && ++frame > from && (!until || frame <= until) && frame % every == 0) {
        uint64_t t0 = plat_now_ns();
        plat_sleep_until_ns(t0 + (uint64_t)ms * 1000000);
        if (idle) g_blocked_ns += plat_now_ns() - t0;
    }
}

// The scene a frame shows, for the way back to 60 (see above): 0 when it isn't gameplay (no save in play, or no world on
// screen: the pause menu, title, file select), else the level and camera zone, hashed.
// Another game has no LA save in play (game_in_play is LA's) and no LA camera zone: its level is the level file last
// read, and a level's jump request object is what "in play" is there (runtime/hle/warp_other.c). Without this every
// EoW frame was "not gameplay": the scene never armed, so the hold could be entered but never left, and slowframe.c
// filed the whole overworld under "during loads" (105 frames in the reference log).
static uint64_t pace_scene(void) {
    extern int game_in_play(void);              // hle/warp.c
    extern bool world_on_screen(void);          // hle/mirror.c
    extern const char *game_level_name(void);   // hle/widescreen.c
    extern uint64_t game_camera_zone(void);     // hle/widescreen.c
    extern int warp_other_in_play(void);            // hle/warp_other.c
    extern const char *warp_other_current_level(void);  // hle/warp_other.c
    bool play = game_other() ? warp_other_in_play() : game_in_play();
    if (!play || !world_on_screen()) return 0;
    uint64_t h = 1469598103934665603ull;  // (FNV-1a)
    for (const char *c = game_other() ? warp_other_current_level() : game_level_name(); *c; c++)
        h = (h ^ (uint8_t)*c) * 1099511628211ull;
    if (!game_other()) h = (h ^ game_camera_zone()) * 1099511628211ull;  // (no camera zone in another game)
    return h ? h : 1;
}

// Another game on the engine (experimental): the Switch's display waits out the present interval (1: every vsync, 2:
// every other), and nothing here did - it ran as fast as the Mac could. The wait is where the Switch's is: acquiring the
// next window texture (objects.c), not in the present - EoW times its frame across the present and, waiting there, it
// counted the wait as its own work and stayed in its 30 fps mode.
void pace_other_cadence(void) {
    extern int g_nvn_present_interval;
    static uint64_t v_exit;
    int interval = g_nvn_present_interval < 1 ? 1 : g_nvn_present_interval > 4 ? 4 : g_nvn_present_interval;
    // Held, the 30 fps mode's cadence is two vsyncs a frame whatever the game's own interval says right now (a hold
    // is set this frame, the game's nvnWindowSetPresentInterval follows a frame later; and at 8 fps it is the cadence
    // alone that keeps the 30 mode at 30 - otherwise two world steps in one vsync would run the game at double speed).
    if (pace_slow && interval < 2) interval = 2;
    if (v_exit) {
        uint64_t target = v_exit + (uint64_t)interval, t0 = plat_now_ns();
        for (;;) {  // (bounded, as hold_cadence: a stalled vsync timer must not stall the game)
            uint64_t vt = __atomic_load_n(&g_vsync_ns, __ATOMIC_ACQUIRE), n = __atomic_load_n(&g_vsync_count, __ATOMIC_ACQUIRE);
            if (n >= target || plat_now_ns() - t0 > (uint64_t)interval * 20000000ull) break;
            uint64_t at = vt + (target - n) * 16666667ull + 250000ull, now = plat_now_ns();
            plat_sleep_until_ns(at > now + 100000ull ? at : now + 100000ull);
        }
        g_blocked_ns += plat_now_ns() - t0;
    }
    v_exit = __atomic_load_n(&g_vsync_count, __ATOMIC_ACQUIRE);
}

// Show advanced information (hud_stats.h): each game frame's time, and the threads' and the GPU's busy share of it
static struct {
    uint64_t frames;
    double fps, cpu_game, cpu_render, gpu, work;
    float ms[HUD_FRAMES];
    int n, at;  // (a ring: the next slot)
} hud = {.cpu_render = -1, .gpu = -1};
static void hud_note(uint64_t p, uint64_t tc, uint64_t rc, bool render, double gpu_ms) {
    if (!p || p > 1000000000ull) return;  // (the first frame, or after a stop: no period)
    double ms = p / 1e6, k = 0.05;  // (the same ~20-frame average as the GPU time's)
    hud.frames++;
    hud.ms[hud.at] = (float)ms, hud.at = (hud.at + 1) % HUD_FRAMES;
    if (hud.n < HUD_FRAMES) hud.n++;
    double fps = 1000 / ms, cg = 100.0 * tc / p, cr = 100.0 * rc / p;
    hud.fps = hud.fps > 0 ? hud.fps + (fps - hud.fps) * k : fps;
    hud.cpu_game = hud.frames > 1 ? hud.cpu_game + (cg - hud.cpu_game) * k : cg;
    hud.cpu_render = !render ? -1 : hud.cpu_render >= 0 ? hud.cpu_render + (cr - hud.cpu_render) * k : cr;
    if (gpu_ms >= 0) {
        double g = 100 * gpu_ms / ms;
        hud.gpu = hud.gpu >= 0 ? hud.gpu + (g - hud.gpu) * k : g;
    }
    // what the frame took to make, without the wait for the display: the slowest of the three (they run side by side)
    double work = tc / 1e6;
    if (render && rc / 1e6 > work) work = rc / 1e6;
    if (gpu_ms > work) work = gpu_ms;
    hud.work = hud.frames > 1 ? hud.work + (work - hud.work) * k : work;
}
void pace_hud(PaceHud *h) {
    h->frames = hud.frames, h->fps = hud.fps, h->n = hud.n;
    for (int i = 0; i < hud.n; i++) h->frame_ms[i] = hud.ms[(hud.at - hud.n + i + HUD_FRAMES) % HUD_FRAMES];
    h->cpu_game = hud.cpu_game, h->cpu_render = hud.cpu_render, h->gpu = hud.gpu, h->work_ms = hud.work;
    h->hold30 = pace_is_slow();
}

// The game's own GPU time per frame (pace_frame's moving average, ms; -1: no GPU timer) - frame interpolation's
// in-betweens get what is left of a frame (metal.m ip_present)
static double gpu_avg = -1;
double pace_gpu_frame_ms(void) { return gpu_avg; }

// The GPU's total work for a game frame: the game's own frame plus, with frame generation active, its in-betweens'
// GPU cost (a mid's replay and compose). The 30 fps hold's headroom check uses this so it doesn't release into
// half-speed when the real + mid work still doesn't fit 60.
static double pace_gpu_total(void) {
#ifndef PACE_TEST
    if (gpu_avg >= 0 && interp_wanted() == INTERP_ON && interp_last_mids() > 0) {
        double img = interp_image_gpu_ms();
        if (img > 0) return gpu_avg + img;
        return gpu_avg * 2;  // (not measured yet: assume the mid costs as much as the game's frame)
    }
#endif
    return gpu_avg;
}

// The waits of the ways back, from their base and the backoff (the clear way capped at 4x, as its frame count was)
static uint64_t wait_ns(uint64_t base, int backoff, int cap) { return base * (uint64_t)(backoff < cap ? backoff : cap); }

// The early hold (see the constants): a median over two frames' budget and a run of frames over, without waiting for
// the window to fill. Dynamic resolution above its floor keeps the GPU's frames (Resolution first).
static bool fast_hold_wanted(float med, int over, int dyn) { return dyn != 2 && med >= PACE_HOLD_MED_MS && over >= PACE_FAST_HOLD; }

// LARECOMP_FPS_LOG[=<ms>] (default 10000): one "[fps]" line per interval - the frame rate, the frame times (median,
// p95, worst) and what a frame's time is made of. A console run is read from its log: a photo of the overlay misses
// the moment, and the log survives a crash. 0: off. ([slow], slowframe.c, has the frames themselves, its own limit.)
static void fps_log(uint64_t p, uint64_t tc, uint64_t rc, double gpu_ms, int gameplay) {
    static long every = -1;
    static uint64_t at, n, over, game_cpu, render_cpu;
    static float ring[120];
    static int nf, ri;
    if (every < 0) {
        const char *e = getenv("LARECOMP_FPS_LOG");
        every = e ? atol(e) : 10000;
        if (every < 0) every = 0;
    }
    if (!every) return;
    uint64_t now = plat_now_ns();
    if (!at) { at = now; return; }
    double ms = p / 1e6;
    n++, over += ms > 16.7;
    game_cpu += tc;
    render_cpu += rc;
    if (nf < 120) nf++;
    ring[ri] = (float)ms, ri = (ri + 1) % 120;
    if (now - at < (uint64_t)every * 1000000ull) return;
    int k = nf;
    float s[120];
    for (int i = 0; i < k; i++) s[i] = ring[(ri - k + i + 120) % 120];
    for (int i = 1; i < k; i++)  // (insertion sort: once per interval)
        for (int j = i; j > 0 && s[j - 1] > s[j]; j--) { float t = s[j]; s[j] = s[j - 1], s[j - 1] = t; }
    extern void slow_pipeline_totals(uint64_t *pipes, uint64_t *ns);  // (slowframe.c)
    static uint64_t last_pipes, last_pipe_ns;
    uint64_t pipes, pipe_ns;
    slow_pipeline_totals(&pipes, &pipe_ns);
    double secs = (now - at) / 1e9;
    int b0 = 0;
    char b[96];
    if (pipes != last_pipes)
        b0 = snprintf(b, sizeof b, ", %llu pipeline%s built (%.0f ms)", (unsigned long long)(pipes - last_pipes),
                      pipes - last_pipes == 1 ? "" : "s", (pipe_ns - last_pipe_ns) / 1e6);
    LOG("[fps] %.1f fps (%llu frames in %.1f s), median %.1f, p95 %.1f, worst %.1f ms, %llu over 16.7%s: gpu %.1f, game cpu %.1f, "
        "render cpu %.1f ms a frame%s\n", n / secs, (unsigned long long)n, secs, k ? s[k / 2] : 0.0,
        k ? s[k * 95 / 100] : 0.0, k ? s[k - 1] : 0.0, (unsigned long long)over,
        pace_target_30() ? " (target 30)" : pace_slow ? " (held at 30)" : gameplay ? "" : " (no gameplay)", gpu_ms, game_cpu / (n * 1e6),
        render_cpu / (n * 1e6), b0 ? b : "");
    at = now, n = over = game_cpu = render_cpu = 0, nf = 0, last_pipes = pipes, last_pipe_ns = pipe_ns;
}

void pace_frame(void) {
    spike_test();
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_PACE"); on = !e || atoi(e) != 0; }
    static uint64_t last, last_wait;
    static uint8_t over[60];  // (bit 0: over - busy or late; bit 1: over by busy time; bit 2: over by CPU time)
    static float recent[60];  // the last 60 frames' cost (ms at 60 fps)
    static int idx, nover, nbusy, calm, clear, backoff = 1;
    static double rc_avg;     // the render thread's CPU time per frame, moving average (~20 frames; a period holds more or
                              // less than one frame of its work)
    static bool late_hold;  // (the hold was started by frames shown late more than by busy ones)
    static uint64_t back_at;  // when frame pacing last went back to 60 (0: not yet)
    static bool try_back;     // (that was Dynamic's look for 60: a hold right after it keeps the backoff)
    static double gpu_back = -1;  // the GPU time per frame (gpu_avg) at that return (-1: not timed)
    static double avg;  // cost (ms at 60 fps), moving average (~20 frames)
    static double period_avg;  // the period (ms), moving average over ~60 frames: what this machine's frame is
    static int run_over;       // frames over in a row (the early hold, see PACE_FAST_HOLD)
    static uint64_t last_tcpu, last_rcpu;
    extern uint64_t rq_render_cpu_ns(void);  // rqueue.c: the render thread's CPU time so far (0: no render thread)
    uint64_t now = plat_now_ns(), w = g_blocked_ns, tcpu = plat_thread_cpu_ns(), rcpu = rq_render_cpu_ns();
    slow_frame_present(now, tcpu);  // (slowframe.c: the "[slow]" line of a frame over LARECOMP_SLOW_FRAME_MS)
    uint64_t p = now - last, wt = w - last_wait, tc = tcpu - last_tcpu, rc = rcpu - last_rcpu;
#ifndef PACE_TEST
    {   // (frame interpolation's replays on the render thread: extra images, not the game's frame - counted, the 30 fps
        // hold never let go: three in-betweens a game frame there kept the render thread too busy for 60 to look fine)
        extern uint64_t interp_replay_ns(uint64_t now);
        static uint64_t last_rp;
        uint64_t rp = interp_replay_ns(now), drp = last_rp && rp > last_rp ? rp - last_rp : 0;
        last_rp = rp;
        rc = rc > drp ? rc - drp : 0;
    }
#endif
    bool first = !last;
    last = now, last_wait = w, last_tcpu = tcpu, last_rcpu = rcpu;
    // Time to playable: the first gameplay frame, from the process's first presented frame (the start screen is up from
    // then, and what stands in front of the game - the shader preparation above all - runs there). The pipelines built
    // before it and their time are slowframe.c's: this is the number that says what the preparation cost this run.
    static uint64_t t_start;
    static int playable;
    if (first) t_start = now;
    if (!playable && !first && pace_scene()) {
        playable = 1;
        extern void slow_pipeline_totals(uint64_t *pipes, uint64_t *ns);  // (slowframe.c)
        uint64_t pipes, pipe_ns;
        slow_pipeline_totals(&pipes, &pipe_ns);
        LOG("[pace] first gameplay frame %.1f s after the first frame (%llu pipeline%s built in %.0f ms before it)\n",
            (now - t_start) / 1e9, (unsigned long long)pipes, pipes == 1 ? "" : "s", pipe_ns / 1e6);
    }
    static int busy_log = -1;  // LARECOMP_LOG_BUSY (experimental): cached, getenv is a libc call on every frame
    if (busy_log < 0) busy_log = getenv("LARECOMP_LOG_BUSY") != NULL;
    if (game_other() && !first && busy_log) {  // (experimental) the game thread's busy / CPU time
        static double sb, mb, sc, mc;  // per frame, and the render thread's CPU time, over each 60 frames
        static double sr;
        static int nb;
        double b = (p - wt) / 1e6, cpu = tc / 1e6;
        sb += b, sc += cpu, sr += rc / 1e6, nb++;
        if (b > mb) mb = b;
        if (cpu > mc) mc = cpu;
        if (nb == 60) {
            LOG("[busy] game thread busy avg %.1f max %.1f ms, cpu avg %.1f max %.1f ms, render cpu avg %.1f ms\n", sb / 60,
                mb, sc / 60, mc, sr / 60);
            sb = mb = sc = mc = sr = 0, nb = 0;
        }
    }
    // The game's own GPU time per frame (pace_gpu_ns: the backend's GPU timer, cumulative; -1 without one), moving average
    // (~20 frames). (A frame's GPU time is read a few frames late and in bursts: the average smooths that.)
    extern int64_t pace_gpu_ns(void);
    static int64_t last_gpu = -1;
    int64_t gpu = pace_gpu_ns();
    double gpu_ms = gpu >= 0 && last_gpu >= 0 && gpu >= last_gpu ? (gpu - last_gpu) / 1e6 : -1;
    last_gpu = gpu;
    static uint64_t scene;  // the scene clear / calm counted frames of (pace_scene; 0: none)
    static int gpu_said;    // (logged once per hold: the CPU had headroom but the GPU didn't)
    static int cpu_clear;   // gameplay frames in a row with clear headroom by CPU time alone
    static uint64_t clear_at, cpu_clear_at, calm_at;  // (when each of those runs started)
    const char *reset = __atomic_exchange_n(&reset_what, (const char *)NULL, __ATOMIC_ACQ_REL);
    if (reset && on) {  // a user setting changed the GPU's load: the hold and the backoff start over (see above)
        LOG("[pace] %s setting changed: back-off cleared, trying 60\n", reset);
        pace_slow = late_hold = false, backoff = 1, back_at = 0;
        clear = calm = cpu_clear = 0, scene = 0, gpu_said = 0;
        nover = nbusy = ncpu = 0;
        memset(over, 0, sizeof over);
        memset(recent, 0, sizeof recent);
    }
    if (__atomic_exchange_n(&try_60, 0, __ATOMIC_ACQ_REL) && on && pace_slow) {  // (see above)
        LOG("[pace] dynamic resolution looks for 60: trying 60\n");
        pace_slow = late_hold = false, back_at = now, try_back = true, gpu_back = pace_gpu_total();
        clear = calm = cpu_clear = 0, gpu_said = 0;
        nover = nbusy = ncpu = 0;
        memset(over, 0, sizeof over);
        memset(recent, 0, sizeof recent);
        pace_hitch("a try at 60");
    }
    // A frame over 100 ms is a stall (a load, a save, a hitch) - but only where the machine was near 60: on a machine
    // whose frames are all 100 ms and more (the console at 8 fps) every frame is over 100 ms, and as a stall each one
    // restarted the window: no count ever filled, nothing was held, and a 60 s overworld log had no [pace] line at all.
    // A stall is now a frame far outside what the machine has been doing (4x its period) or any frame over 2 s.
    double p_ms_avg = period_avg;  // (before this frame's period is folded in)
    bool stall = !first && p_ms_avg > 0 &&
                 (p / 1e6 > 4 * p_ms_avg || (p > 2000000000ull && p / 1e6 > 2 * p_ms_avg));
    if (!first) period_avg = period_avg ? period_avg + (p / 1e6 - period_avg) * (stall ? 0.02 : 0.0167) : p / 1e6;
    if (first || stall) {  // (loading, a hitch: not a pace, and maybe a new scene)
        run_over = 0;
        clear = calm = cpu_clear = 0, scene = 0;
        if (!first) {
            static char why[32];
            snprintf(why, sizeof why, "a %.0f ms frame", p / 1e6);
            __atomic_store_n(&hitch_why, (const char *)why, __ATOMIC_RELAXED);
            __atomic_store_n(&hitch_at, now, __ATOMIC_RELEASE);
        }
        hold_cadence(hold_30(pace_slow && on));
        return;
    }
    double busy = (p > wt ? p - wt : 0) / 1e6;
    // What the frame would cost at 60 fps: a frame of the game's 30 fps mode (two vsyncs or more) runs its world twice,
    // and the second step - about half this thread's CPU time then (measured: 3.0 -> 6.0 ms, 4.9 -> 9.3 ms) - is work
    // a 60 fps frame doesn't have. Without that, the 30 fps mode's frames looked 3-5 ms slower than they would be at 60
    // and the way back needed far more headroom than it should.
    double step2 = tc / 2e6 < busy / 2 ? tc / 2e6 : busy / 2;  // (at most half: a coarse thread clock can't take it all)
    double cost = p > 25000000ull ? busy - step2 : busy;
    // Held, the render thread has two vsyncs a frame and the game thread hardly waits for it: its CPU time for the frame
    // is what the frame would cost it at 60. (Not when free: there waiting for it is already in the busy time, and a
    // period can hold more or less than one frame of its work.)
    if (pace_slow && rc / 1e6 > cost && rc < 60000000ull) cost = rc / 1e6;
    avg = avg ? avg + (cost - avg) * 0.05 : cost;
    if (gpu_ms >= 0) gpu_avg = gpu_avg >= 0 ? gpu_avg + ((gpu_ms < 100 ? gpu_ms : 100) - gpu_avg) * 0.05 : gpu_ms;
    if (!first) hud_note(p, tc, rc, rcpu != 0, gpu_ms);
    if (!first) fps_log(p, tc, rc, gpu_ms, pace_scene() != 0);
    static int log = -1;  // LARECOMP_LOG_PACE=1: each frame's period, vsync wait and busy time
    if (log < 0) log = getenv("LARECOMP_LOG_PACE") != NULL;
    extern __thread uint64_t g_rq_wait_ns;  // rqueue.c: waits for the render thread (translation), counted as busy
    static uint64_t last_rq;
    uint64_t rqw = g_rq_wait_ns - last_rq;
    last_rq = g_rq_wait_ns;
    if (log) {  // (plus this thread's CPU time per frame and the render thread's: work, independent of waits; and where
                // this thread's frame went in the renderer's frontend - rqueue.h)
        extern __thread uint64_t g_rq_lock_ns, g_submit_ns, g_gpu_wait_ns, g_present_ns, g_hooks_ns;
        static uint64_t last_cpu, l_lock, l_sub, l_gpu, l_pres, l_hooks;
        uint64_t cpu = plat_thread_cpu_ns();
        LOG("[pace] period %.2f blocked %.2f busy %.2f cost %.2f ms (queue wait %.2f, cpu %.2f, render cpu %.2f, gpu %.2f, gpu wait %.2f, "
            "submit %.2f, present %.2f, hooks %.2f, lock %.2f)%s\n", p / 1e6, wt / 1e6, busy, cost, rqw / 1e6,
            last_cpu ? (cpu - last_cpu) / 1e6 : 0.0, rc / 1e6, gpu_ms, (g_gpu_wait_ns - l_gpu) / 1e6, (g_submit_ns - l_sub) / 1e6,
            (g_present_ns - l_pres) / 1e6, (g_hooks_ns - l_hooks) / 1e6, (g_rq_lock_ns - l_lock) / 1e6,
            pace_scene() ? "" : " (no gameplay)");
        last_cpu = cpu;
        l_lock = g_rq_lock_ns, l_sub = g_submit_ns, l_gpu = g_gpu_wait_ns, l_pres = g_present_ns, l_hooks = g_hooks_ns;
    }
    // Not held, a frame shown a vsync late (25 ms or more after the one before: not a 50 Hz display's 20 ms) didn't fit
    // 60 either, whatever its busy time: what made it late can be idle here (waiting for the GPU's frame through the
    // window's image or the present: a machine GPU-bound at a high resolution), and the game still runs its world one
    // step for it half the time (its frame controller takes a late frame whose own CPU and GPU time were under its
    // limits as a hiccup, and goes back to 60) - slow motion at a steady 30 fps (an M3 Max at 5120x1440: 30.0 fps,
    // the pacer at 60, 4 of 60 frames over by busy time). It counts as over, at its period (gameplay frames only: a
    // load or a menu shown late isn't slow motion).
    bool late = !pace_slow && !pace_target_30() && p >= 25000000ull && pace_scene();  // (target 30: 33 ms frames are the target's)
    int b = cost > 16.2, o = b || late;
    run_over = o ? run_over + 1 : 0;
    stat_pace_over += o;
    // Over by CPU time (see "Resolution first"): the game thread's CPU time for the frame less its second world step in
    // the game's 30 fps mode (as `cost`), or the render thread's per frame
    rc_avg = rc_avg ? rc_avg + (rc / 1e6 - rc_avg) * 0.05 : rc / 1e6;
    double tcpu_ms = tc / 1e6 - (p > 25000000ull ? step2 : 0);
    int c = tcpu_ms > PACE_CPU_MS || (rcpu && rc_avg > PACE_CPU_MS);
    // Within PACE_GRACE_NS of a hitch: left out (the window keeps the frames before it). Logged when the grace ends.
    // After a render scale change: until the frames have settled (see above).
    static uint64_t grace_of;  // the hitch the left-out frames below are from
    static int ign_late, ign_busy, ign_n, settled;  // (settled: frames on time in a row since that hitch)
    static const char *ign_why;
    uint64_t ha = __atomic_load_n(&hitch_at, __ATOMIC_ACQUIRE);
    const char *hw = __atomic_load_n(&hitch_why, __ATOMIC_RELAXED);
    // (settled_of: the scale change whose frames have settled. Its grace stays over: a late frame after that, within
    // PACE_GRACE_MAX_NS, reopened it - an iPhone log showed one change "left out" eight times, 1.3 s to 4.0 s)
    static uint64_t settled_of;
    if (ha && ha != grace_of) settled = 0;
    settled = o ? 0 : settled + 1;
    bool scale_change = hw && !strcmp(hw, "a render scale change");
    if (scale_change && settled >= PACE_SETTLE_FRAMES) settled_of = ha;
    bool grace = ha && ((int64_t)(now - ha) < (int64_t)PACE_GRACE_NS ||
                        (scale_change && ha != settled_of && (int64_t)(now - ha) < (int64_t)PACE_GRACE_MAX_NS));
    if ((ign_late || ign_busy) && (!grace || ha != grace_of)) {
        char s[48] = "";
        if (now - grace_of > PACE_GRACE_NS + 100000000ull)
            snprintf(s, sizeof s, settled_of == grace_of ? " (%.1f s until frames settled)" : " (%.1f s, frames still late)",
                     (now - grace_of) / 1e9);
        LOG("[pace] left out %d of %d frames after %s%s: %d late, %d busy\n", ign_late + ign_busy, ign_n, ign_why, s,
            ign_late, ign_busy);
        ign_late = ign_busy = 0;
    }
    if (grace) {
        if (ha != grace_of) grace_of = ha, ign_n = 0, ign_why = hw;
        ign_n++, ign_busy += b, ign_late += late && !b;
        if (!on) return;
        hold_cadence(hold_30(pace_slow));
        return;
    }
    nover += o - (over[idx] & 1);
    nbusy += b - (over[idx] >> 1 & 1);
    ncpu += c - (over[idx] >> 2);
    over[idx] = (uint8_t)(o | b << 1 | c << 2);
    recent[idx] = (float)(late && p / 1e6 > cost ? p / 1e6 : cost);
    idx = (idx + 1) % 60;
    if (!on) return;  // (measured and counted all the same: LARECOMP_LOG_PACE, the stats)
    float med = median60(recent);
    if (!pace_slow && back_at && backoff > 1 && now - back_at > PACE_RESET_NS) {
        backoff = 1;
        LOG("[pace] %.0f s at 60: headroom needed back to normal\n", PACE_RESET_NS / 1e9);
    }
    // Spread: frames over in each quarter of the window, oldest (idx) first - not one burst (see above).
    int quarters = 0;
    for (int q = 0; q < 4; q++) {
        int any = 0;
        for (int i = 0; i < 15 && !any; i++) any = over[(idx + q * 15 + i) % 60] & 1;
        quarters += any;
    }
    static bool bunch_said, dyn_said;
    if (nover < 12) bunch_said = dyn_said = false;
    if (!pace_slow && nover >= 12 && med >= 13.0f && quarters < 4 && !bunch_said) {
        bunch_said = true;
        LOG("[pace] %d of the last 60 frames over 16.2 ms busy or shown late (%d by busy time), but bunched in %d of 4 "
            "quarters: not holding (yet)\n", nover, nbusy, quarters);
    }
    // Resolution first (see above): Dynamic above its floor takes the GPU's frames; the CPU's hold here at any factor
    extern int output_scale_dynamic_state(void);  // output_scale.c: 0 off, 1 at its floor, 2 above it (tools/test_pace.c: the case's)
    int dyn = output_scale_dynamic_state();
    bool dyn_first = dyn == 2 && ncpu < 12;
    if (!pace_slow && nover >= 12 && med >= 13.0f && quarters == 4 && dyn_first && !dyn_said) {
        dyn_said = true;
        LOG("[pace] %d of the last 60 frames over 16.2 ms busy or shown late (%d by busy time, %d by CPU time): the GPU's, "
            "left to dynamic resolution (above its floor)\n", nover, nbusy, ncpu);
    }
    if (!pace_slow && nover >= 12 && med >= 13.0f && quarters == 4 && !dyn_first) {
        pace_slow = true, calm = clear = cpu_clear = 0, gpu_said = 0;
        late_hold = nbusy < 12;
        if (back_at && now - back_at < 20000000000ull && backoff < PACE_BACKOFF_MAX && !try_back) backoff *= 2;  // (flickering: wait longer)
        try_back = false;
        LOG("[pace] frames don't fit 60 fps (%d of the last 60 over 16.2 ms busy or shown late, %d by busy time, %d by CPU time, "
            "median %.1f): holding the game's 30 fps mode%s%s\n", nover, nbusy, ncpu, med,
            ncpu >= 12 ? " - the CPU's" : dyn == 1 ? " - dynamic resolution at its floor" : "", backoff > 1 ? " (backing off)" : "");
    } else if (!pace_slow && fast_hold_wanted(med, run_over, dyn)) {
        // A machine that can't get near 60 at all (see the constants): held without waiting for the window to fill - at
        // 8 fps that is 7.4 s of 60 fps slow motion - and without the quarters rule (at 8 fps the window is the scene).
        pace_slow = true, calm = clear = cpu_clear = 0, gpu_said = 0;
        late_hold = nbusy < 12;
        if (back_at && now - back_at < 20000000000ull && backoff < PACE_BACKOFF_MAX && !try_back) backoff *= 2;
        try_back = false;
        LOG("[pace] %d frames over in a row, median %.1f ms (over two frames' 16.7): holding the game's 30 fps mode early%s\n",
            run_over, med, backoff > 1 ? ", backing off" : "");
    } else if (pace_slow) {
        float peak = 0;
        for (int i = 0; i < 60; i++) peak = recent[i] > peak ? recent[i] : peak;
        uint64_t sc = pace_scene();
        if (sc != scene) clear = calm = cpu_clear = 0, scene = sc;  // (a new scene, the menu opening or closing: start over)
        // (no GPU timer: -1, CPU only. Held for frames shown late, the GPU must fit with more room: those frames' busy
        // time was short, so what made them late was the GPU's frame and the window's image - and their CPU headroom
        // here says nothing: PACE_GPU_LATE_MS. Once a return to 60 failed, the clear way back wants
        // PACE_GPU_LATE_BACKOFF_MS, or - held for busy frames - PACE_GPU_BACKOFF_UNDER_MS under the GPU time of that
        // return (its time at 30 said nothing about 60; untimed, nothing was learned); the enough way keeps the first
        // try's limit, so the backoff only lengthens the wait.)
        double gnow = pace_gpu_total();  // (real frame + active in-betweens, with frame generation on)
        bool gpu_fits = gnow < (late_hold ? PACE_GPU_LATE_MS : PACE_GPU_MS);
        bool gpu_clear = gpu_fits && (backoff == 1 || (late_hold ? gnow < PACE_GPU_LATE_BACKOFF_MS
                                                                 : gpu_back >= 0 && gnow < gpu_back - PACE_GPU_BACKOFF_UNDER_MS));
        // The ways back want a time of headroom - 2 s (clear) and 5 s (enough), times the backoff - and a floor of
        // frames, so a machine that only just got there doesn't count it: they were frame counts (60, 150), which on a
        // slow machine are 7.4 s and 18 s instead of 2 and 5 (the waits grew with how slow the machine was).
        cpu_clear = sc && avg < 11.0 && peak < 14.5f ? cpu_clear + 1 : 0;
        if (cpu_clear == 1) cpu_clear_at = now;
        if (cpu_clear >= PACE_CLEAR_MIN && now - cpu_clear_at >= wait_ns(PACE_CLEAR_NS, backoff, 4) && !gpu_clear && !gpu_said++) {
            char b[48] = "";
            if (gpu_fits && !late_hold && gpu_back >= 0) snprintf(b, sizeof b, " (%.1f before the failed return)", gpu_back);
            LOG("[pace] %d gameplay frames with clear CPU headroom (%.1f ms a frame at 60 on average), but the GPU takes %.1f ms "
                "a frame%s: %s\n", cpu_clear, avg, gnow, b,
                gpu_fits ? "backing off, waiting for enough headroom" : "staying at 30");
        }
        clear = gpu_clear && cpu_clear ? clear + 1 : 0;
        if (clear == 1) clear_at = now;
        calm = sc && gpu_fits && med < 13.5f && nover <= 4 ? calm + 1 : 0;
        if (calm == 1) calm_at = now;
        bool clear_ok = clear >= PACE_CLEAR_MIN && now - clear_at >= wait_ns(PACE_CLEAR_NS, backoff, 4);
        bool calm_ok = calm >= PACE_ENOUGH_MIN && now - calm_at >= wait_ns(PACE_ENOUGH_NS, backoff, PACE_BACKOFF_MAX);
        if (clear_ok || calm_ok) {
            char g[32];
            if (gnow >= 0) snprintf(g, sizeof g, ", gpu %.1f ms", gnow);
            else snprintf(g, sizeof g, ", gpu not timed");
            LOG("[pace] %d frames, %.1f s with %s headroom on gameplay frames (%.1f ms a frame at 60 on average, median %.1f, at most "
                "%.1f%s): back to the game's own choice\n", clear_ok ? clear : calm, (clear_ok ? now - clear_at : now - calm_at) / 1e9,
                clear_ok ? "clear" : "enough", avg, med, peak, g);
            pace_slow = false, nover = nbusy = ncpu = 0, back_at = now, try_back = false, gpu_back = gnow;
            memset(over, 0, sizeof over);
            memset(recent, 0, sizeof recent);
        }
    }
    hold_cadence(hold_30(pace_slow));
}

// Another game (EoW): its own frame controller switches between 30 and 60 fps by its frame and GPU times (1.0.2:
// main+0x346530) - and once at 30 it often stayed there: it goes back only after 12 frames under 1/60 s, and a GPU
// that clocks down with the load reads slower at 30 (an iPad Pro M4 at 20-23 ms a frame there against 14.8 ms at 60;
// a Mac at 5120x1440, 18.8 ms of GPU a frame at 30 against 13.7 ms at 60). That switch is off: the frame time it
// calls slow (runtime/gen/patches.cpp, its three 1/60 s limits) is 1 s, so it runs at 60 - except when the pacer holds
// it (pace_slow) or the FPS row / Dynamic's target says 30, where every frame is over the limit (0 s): the game's own
// 30 fps mode, two world steps a frame. Holding gave it its own way back to 60 before (the pacer's headroom rules,
// with the pace.c scene), which is what a console that can't reach 60 needs: at 8 fps the 30 mode doubles the world's
// speed (one step a frame at 60 is 1/7 of real time; two at 30 is 1/4).
uint32_t rt_other_fps_limit(void) {
    return pace_target_30() || pace_slow ? 0u /* 0.0 */ : 0x3f800000u /* 1.0 */;  // (Resolution's FPS row, Dynamic's target, the hold)
}

uint64_t pace_end_counter(const uint64_t *start_entry, const uint64_t *entry, uint64_t value) {
    if (start_entry && (const uint8_t *)entry - (const uint8_t *)start_entry == 16 && value >= start_entry[1]) {
        // LARECOMP_SLOW_COUNTER=<from>,<to> (test): the pairs read 25 ms from <from> to <to> s after the first one, a
        // heavy moment (another game: stays at 60 through it, rt_other_fps_limit)
        static double sc_from = -2, sc_to;
        static uint64_t sc_t0;
        if (sc_from == -2) {
            const char *e = getenv("LARECOMP_SLOW_COUNTER");
            if (!e || sscanf(e, "%lf,%lf", &sc_from, &sc_to) != 2) sc_from = -1;
        }
        if (sc_from >= 0) {
            uint64_t now = plat_now_ns();
            if (!sc_t0) sc_t0 = now;
            double s = (now - sc_t0) / 1e9;
            if (s >= sc_from && s < sc_to) return start_entry[1] + (uint64_t)(25e6 * 384 / 625);
        }
    }
    if (!pace_slow || !start_entry || (const uint8_t *)entry - (const uint8_t *)start_entry != 16) return value;
    uint64_t min = start_entry[1] + (uint64_t)((unsigned __int128)PACE_SLOW_NS * 384 / 625);
    return value < min ? min : value;
}

/* wt_ios.m - the iOS host of Witch Time (docs/IOS.md).
 *
 * The runtime runs on iOS as on macOS (__APPLE__): SDL3's window and its events on the program's first thread
 * (display.c display_main_wait), Vulkan on Metal through MoltenVK, which is linked into the app. What is iOS's own
 * is here, and the runtime calls it where WT_IOS is defined:
 *
 *   - FOLDERS: the app's Documents folder is a Witch Time folder as on a PC: config/, build/run (the current folder),
 *     build/userdata (saves), and romfs/, the game's data, which the player puts there with the Files app. The game's
 *     code is in the app (lifted and compiled on the build machine from the player's own dump), and main.elf and
 *     sdk.elf, whose data the runtime maps, are in the app too (WitchTime.app/game/).
 *   - THE ADDRESSES: the game sits at its console addresses (0x7100000000 ..), reserved before anything else runs
 *     (a constructor: plat_guest_space); the app has the extended-virtual-addressing entitlement.
 *   - THE SCREEN: the whole display at its own pixels, landscape, no status bar, the home indicator dimmed. The
 *     picture has the screen's shape (graphics.ini aspect_ratio = auto) at the screen's height (resolution_scale =
 *     screen; WT_SCREEN_W / WT_SCREEN_H tell the runtime). The display is asked for 120 Hz while frame_rate is above
 *     60 (the default 120; ProMotion), for exactly 60 Hz at 60 or less (also inside LiveContainer, whose Info.plist may
 *     allow 120).
 *   - THE BACKGROUND: iOS ends an app that gives the GPU work in the background. When the app stops being active
 *     (control centre, app switcher, home) the game is held: display.c signals no refresh (so it does not catch up
 *     afterwards), the render thread finishes what it was given and waits (nvn_vk_draw.c vk_present2), the sound
 *     stops (plat_audio_sdl.c). UIKit's own notifications, so this works inside LiveContainer too.
 *   - THE TOUCH CONTROLS: Android's (android/app TouchControls.java) on iOS: an SDL gamepad of their own ("Witch Time
 *     touch controls", an SDL virtual joystick) that the runtime reads as any controller, drawn by a UIKit view over
 *     the game inside the safe area. controllers.ini [general] touch_controls = auto (shown while no controller is
 *     connected) | on | off. The menu button (top middle) and a controller's guide button are F1: the PC settings
 *     panel. What iOS does with a short or long press of the guide button is left to iOS (a Backbone: short, its app; long,
 *     the game).
 *   - The heat state and memory warnings go to the log, Documents/log.txt (the run before: log.prev.txt).
 */
#import <UIKit/UIKit.h>
#import <UIKit/UIGestureRecognizerSubclass.h>
#import <QuartzCore/QuartzCore.h>
#import <BackgroundTasks/BackgroundTasks.h>
#include <objc/message.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <mach/mach.h>
#include <os/proc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include <math.h>
#include <pthread.h>
#import <AVFoundation/AVFoundation.h>
#import <GameController/GameController.h>
#include "../gfx_options.h"
#include <malloc/malloc.h>
#include <fts.h>

int wt_host_main(int argc, char **argv);                 /* boot.c */
void plat_guest_space(char **argv);                       /* plat_posix.c */
void plat_audio_hold(int on);                             /* plat_audio_sdl.c */
int nvn_vk_prep_progress(long long *done, long long *total);      /* nvn_vk_draw.c */
void display_ios_key(int scancode, int down);             /* display.c */

static char g_docs[1024], g_exe[1100], g_elf[1100];
static volatile int g_hold, g_parked;
static SDL_Window *g_win;

/* ---------------------------------------------------------------- the game's addresses, before anything else */
__attribute__((constructor)) static void reserve_guest_space(void) { plat_guest_space(NULL); }

/* ---------------------------------------------------------------- the background (display.c, nvn_vk_draw.c ask) */
int ios_hold(void) { return g_hold; }
void ios_render_parked(int on) { g_parked = on; }

static void touch_release_all(void);                      /* below: the touch buttons let go (the touch-up can be lost when iOS takes the app) */
static void app_hold(const char *why) {                   /* main thread */
    if (g_hold) return;
    g_hold = 1;
    touch_release_all();                                  /* a held touch button (the D-pad in a menu) stayed down when the guide took the app's touches */
    printf("ios: the app is %s: the game is held, nothing is drawn, the sound stops\n", why);
    {   long long a, b;                                 /* (as SMO-iOS) the first start's shaders: the game's sound is left
                                                         * alone (held at its first frame, silent), so that iOS's audio session
                                                         * stays on for the silent sound that keeps the app running */
        if (!nvn_vk_prep_progress(&a, &b)) { void nvn_vk_ios_report(void); nvn_vk_ios_report(); }      /* the run's GPU report (iOS ends apps without an exit) */
        if (nvn_vk_prep_progress(&a, &b)) printf("ios: the first start's shaders go on; the sound is left on (silent)\n");
        else plat_audio_hold(1);
    }
    /* the render thread lets go at its next present (at most a frame away while the game runs); wait for it a little,
     * so no GPU work is left when iOS takes the app off the screen */
    for (int i = 0; i < 50 && !g_parked; i++) usleep(2000);
    fflush(stdout);
}
static void app_go_on(void) {                             /* main thread */
    if (!g_hold) return;
    printf("ios: the app is active again: the game goes on\n");
    plat_audio_hold(0);
    g_hold = 0;
    fflush(stdout);
}
static void observe_app(void) {
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    NSOperationQueue *q = NSOperationQueue.mainQueue;
    [nc addObserverForName:UIApplicationWillResignActiveNotification object:nil queue:q usingBlock:^(NSNotification *n) { (void)n; app_hold("inactive"); }];
    [nc addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:q usingBlock:^(NSNotification *n) { (void)n; app_hold("in the background"); }];
    [nc addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:q usingBlock:^(NSNotification *n) { (void)n; app_go_on(); }];
    /* iOS posts the change only after the state has been read once */
    printf("ios: heat state at the start %d (0 nominal .. 3 critical), low power mode %s\n",
           (int)NSProcessInfo.processInfo.thermalState, NSProcessInfo.processInfo.lowPowerModeEnabled ? "on" : "off");
    [nc addObserverForName:NSProcessInfoThermalStateDidChangeNotification object:nil queue:q usingBlock:^(NSNotification *n) {
        (void)n;
        static const char *const k[4] = {"nominal", "fair", "serious", "critical"};
        NSProcessInfoThermalState s = NSProcessInfo.processInfo.thermalState;
        printf("ios: heat state %s\n", (unsigned)s <= 3 ? k[s] : "?");
    }];
    [nc addObserverForName:UIApplicationDidReceiveMemoryWarningNotification object:nil queue:q usingBlock:^(NSNotification *n) {
        (void)n;
        task_vm_info_data_t vi;
        mach_msg_type_number_t c = TASK_VM_INFO_COUNT;
        memset(&vi, 0, sizeof vi);
        task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &c);
        printf("ios: MEMORY WARNING: the app uses %llu MB, %llu MB left before iOS ends it\n", (unsigned long long)(vi.phys_footprint >> 20),
               (unsigned long long)(os_proc_available_memory() >> 20));
        fflush(stdout);
    }];
}

/* ---------------------------------------------------------------- memory, watched */
int ios_mem_left_mb(void) { return (int)(os_proc_available_memory() >> 20); }
int nvn_vk_prep_progress(long long *done, long long *total);
void nvn_vk_prep_suspects(void);
/* (as SMO-iOS d6f3edc, b37dd85) Metal's shader cache, how big: folders named like "*metal*" under the host's container
 * (LiveContainer: Metal writes there) and the app's own Library and tmp; not under Documents */
static long long metal_bytes(const char *root, int *ndirs) {
    char *pv[2] = {(char *)root, NULL}; long long n = 0; int depth_in = -1;
    FTS *ft = fts_open(pv, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    if (!ft) return 0;
    FTSENT *e;
    while ((e = fts_read(ft))) {
        if (e->fts_info == FTS_D) {
            if (e->fts_level == 1 && !strcmp(e->fts_name, "Documents")) { fts_set(ft, e, FTS_SKIP); continue; }
            if (depth_in < 0 && strcasestr(e->fts_name, "metal")) { depth_in = e->fts_level; (*ndirs)++; }
        } else if (e->fts_info == FTS_DP) { if (e->fts_level == depth_in) depth_in = -1; }
        else if (e->fts_info == FTS_F && depth_in >= 0 && e->fts_statp) n += (long long)e->fts_statp->st_blocks * 512;
    }
    fts_close(ft);
    return n;
}
static void metal_cache_log(void) {
    @autoreleasepool {
        NSString *home = NSHomeDirectory(), *host = home;
        NSRange r = [home rangeOfString:@"/Documents/Data/Application/"];
        if (r.location != NSNotFound) host = [home substringToIndex:r.location];
        int nd = 0;
        long long nh = metal_bytes(host.UTF8String, &nd), ng = 0;
        if (![host isEqualToString:home]) ng = metal_bytes([home stringByAppendingPathComponent:@"Library"].UTF8String, &nd) + metal_bytes([home stringByAppendingPathComponent:@"tmp"].UTF8String, &nd);
        long long d = 0, t = 0; nvn_vk_prep_progress(&d, &t);
        printf("ios: Metal's shader cache: %.1f MB in %d folders (the host's %.1f MB, the app's own %.1f MB); shaders %lld of %lld\n", (double)(nh + ng) / 1048576.0, nd, (double)nh / 1048576.0, (double)ng / 1048576.0, d, t);
        fflush(stdout);
    }
}
/* [witchtime] where the footprint is: every region of the app by its VM tag (malloc's kinds, Metal and IOKit, untagged mmap),
 * dirty plus compressed pages (what iOS counts against the app's limit), and the largest untagged ranges by address (the
 * game's memory is mapped at its own addresses). Once a minute of play and when 600 MB are left. */
static const char *vm_tag_name(unsigned t) {
    switch (t) {
    case 0: return "untagged mmap"; case 1: return "malloc"; case 2: return "malloc small"; case 3: return "malloc large"; case 4: return "malloc huge";
    case 7: return "malloc tiny"; case 8: return "malloc large reusable"; case 9: return "malloc large reused"; case 11: return "malloc nano";
    case 12: return "malloc medium"; case 20: return "mach msg"; case 21: return "IOKit"; case 30: return "stack"; case 31: return "guard";
    case 32: return "shared pmap"; case 33: return "dylib"; case 35: return "Foundation"; case 40: return "CoreGraphics"; case 50: return "CoreServices";
    case 60: return "dyld"; case 61: return "dyld malloc"; case 64: return "SQLite"; case 65: return "JavaScriptCore"; case 66: return "WebKit";
    case 72: return "CoreAnimation"; case 73: return "Accelerate"; case 78: return "image IO"; case 80: return "CoreImage"; case 88: return "IOAccelerator (Metal)";
    case 89: return "IOSurface"; case 90: return "libdispatch"; case 98: return "CoreMedia"; case 99: return "AudioToolbox"; default: return NULL;
    }
}
static void vm_breakdown(void) {
    static uint64_t by[256];
    struct { vm_address_t a; uint64_t sz, dirty; } top[8];
    memset(by, 0, sizeof by); memset(top, 0, sizeof top);
    vm_address_t a = 0; vm_size_t sz = 0; natural_t depth = 0;
    uint64_t pg = vm_kernel_page_size, total = 0;
    for (int guard = 0; guard < 200000; guard++) {
        vm_region_submap_info_data_64_t info; mach_msg_type_number_t c = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &a, &sz, &depth, (vm_region_recurse_info_t)&info, &c) != KERN_SUCCESS) break;
        if (info.is_submap) { depth++; continue; }
        uint64_t d = ((uint64_t)info.pages_dirtied + info.pages_swapped_out) * pg;
        if (info.share_mode == SM_SHARED || info.share_mode == SM_TRUESHARED) d = (uint64_t)info.pages_swapped_out * pg;      /* (shared: mostly not the app's own) */
        by[info.user_tag & 255] += d; total += d;
        if ((info.user_tag & 255) == 0 && d > top[7].dirty) {
            int k = 7; top[k].a = a; top[k].sz = sz; top[k].dirty = d;
            for (; k > 0 && top[k].dirty > top[k - 1].dirty; k--) { __typeof__(top[0]) t = top[k]; top[k] = top[k - 1]; top[k - 1] = t; }
        }
        a += sz;
    }
    char b[900]; int o = snprintf(b, sizeof b, "ios: memory by kind (dirty + compressed, %llu MB in all):", (unsigned long long)(total >> 20));
    for (int n = 0; n < 10; n++) {
        int best = -1;
        for (int t = 0; t < 256; t++) if (by[t] >= (16ull << 20) && (best < 0 || by[t] > by[best])) best = t;
        if (best < 0) break;
        const char *nm = vm_tag_name((unsigned)best);
        o += nm ? snprintf(b + o, sizeof b - o, " %s %llu MB,", nm, (unsigned long long)(by[best] >> 20)) : snprintf(b + o, sizeof b - o, " tag %d %llu MB,", best, (unsigned long long)(by[best] >> 20));
        by[best] = 0;
        if (o > (int)sizeof b - 80) break;
    }
    printf("%s\n", b);
    o = snprintf(b, sizeof b, "ios: memory, the largest untagged ranges:");
    for (int k = 0; k < 8 && top[k].dirty; k++) o += snprintf(b + o, sizeof b - o, " %llx+%llu MB (%llu MB dirty),", (unsigned long long)top[k].a, (unsigned long long)(top[k].sz >> 20), (unsigned long long)(top[k].dirty >> 20));
    printf("%s\n", b);
}
/* [witchtime] heat is CPU and GPU together: every 10 s of play, the app's CPU use and its busiest threads (by name), from the
 * kernel's per-thread usage (decayed over the last seconds; 100 % = one core) */
static void cpu_log(void) {
    thread_act_array_t th; mach_msg_type_number_t nt = 0;
    if (task_threads(mach_task_self(), &th, &nt) != KERN_SUCCESS) return;
    struct { int pct; char name[40]; } top[6]; int ntop = 0, total = 0, busy = 0;
    memset(top, 0, sizeof top);
    for (mach_msg_type_number_t i = 0; i < nt; i++) {
        thread_basic_info_data_t bi; mach_msg_type_number_t c = THREAD_BASIC_INFO_COUNT;
        if (thread_info(th[i], THREAD_BASIC_INFO, (thread_info_t)&bi, &c) == KERN_SUCCESS && !(bi.flags & TH_FLAGS_IDLE)) {
            int pct = bi.cpu_usage * 100 / TH_USAGE_SCALE;
            total += pct; if (pct >= 5) busy++;
            int k = ntop < 6 ? ntop++ : 5;
            if (k == 5 && ntop == 6 && pct <= top[5].pct) goto next;
            top[k].pct = pct; top[k].name[0] = 0;
            pthread_t pt = pthread_from_mach_thread_np(th[i]);
            if (pt) pthread_getname_np(pt, top[k].name, sizeof top[k].name);
            if (!top[k].name[0]) snprintf(top[k].name, sizeof top[k].name, "thread %u", (unsigned)i);
            for (int j = k; j > 0 && top[j].pct > top[j - 1].pct; j--) { __typeof__(top[0]) t = top[j]; top[j] = top[j - 1]; top[j - 1] = t; }
        }
    next:
        mach_port_deallocate(mach_task_self(), th[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)th, nt * sizeof(thread_act_t));
    char b[400]; int o = snprintf(b, sizeof b, "ios: cpu: %d %% of a core in all (%u threads, %d of them busy at 5 %% or more); busiest:", total, (unsigned)nt, busy);
    for (int k = 0; k < ntop && o < (int)sizeof b - 50; k++) o += snprintf(b + o, sizeof b - o, " %s %d %%%s", top[k].name, top[k].pct, k + 1 < ntop ? "," : "");
    printf("%s\n", b);
}
static void *mem_watch(void *arg) {                     /* a line when the app's memory moved by 150 MB, or every 30 s */
    (void)arg;
    long long last = -1, n = 0;
    for (;; n++) {
        task_vm_info_data_t vi;
        mach_msg_type_number_t c = TASK_VM_INFO_COUNT;
        malloc_statistics_t ms;
        long long d = 0, t = 0;
        memset(&vi, 0, sizeof vi);
        task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &c);
        memset(&ms, 0, sizeof ms);
        malloc_zone_statistics(NULL, &ms);
        long long fp = (long long)(vi.phys_footprint >> 20);
        int ph = nvn_vk_prep_progress(&d, &t);
        if (ph == 1 && (long long)(ms.size_in_use >> 20) >= 1000) nvn_vk_prep_suspects();
        {   static long long nm; if (ph == 2 && (nm++ % 2400) == 120) metal_cache_log(); }      /* the warm pass: 30 s in, then every 10 minutes */
        if (!ph && !g_hold && n % 40 == 20) cpu_log();      /* every 10 s of play */
        {   static int low_said; int left = ios_mem_left_mb();
            if ((!ph && !g_hold && n % 240 == 60) || (left < 600 && !low_said)) { vm_breakdown(); if (left < 600) low_said = 1; } }
        if (last < 0 || fp - last >= 150 || last - fp >= 150 || n % 120 == 0) {
            printf("ios: memory: %lld MB (malloc %llu MB, the rest the game's memory, Metal and the code), %d MB left before iOS ends the app; shaders: phase %d, %lld of %lld\n",
                   fp, (unsigned long long)(ms.size_in_use >> 20), ios_mem_left_mb(), ph, d, t);
            fflush(stdout);
            last = fp;
        }
        usleep(250000);                                  /* the preparation's runaway stage grew 2.4 GB in a second */
    }
    return NULL;
}
static void mem_watch_start(void) {
    pthread_t th;
    if (pthread_create(&th, NULL, mem_watch, NULL) == 0) pthread_detach(th);
}

/* ---------------------------------------------------------------- the display's rate: 120 Hz above frame_rate 60, else 60 */
static void rate_follow(void);
/* [witchtime] the rate the screen really runs at: frame generation needs 120 Hz (two pictures a game frame), and iOS may keep an
 * app at 60 whatever it asks (Low Power Mode, heat, a host app without CADisableMinimumFrameDurationOnPhone). Smoothed over
 * the display link's last ticks; nvn_vk_fg.c stands aside below 120 instead of showing each picture for a whole 60 Hz refresh */
static volatile double g_rate_now;
static void rate_measure(double dt) {
    if (!(dt > 0.002 && dt < 0.05)) return;
    double hz = 1.0 / dt, o = g_rate_now;
    g_rate_now = o > 0 ? o * 0.9 + hz * 0.1 : hz;
}
double ios_display_hz(void) { double h = g_rate_now; return h > 0 ? (h > 100 ? 120.0 : h > 75 ? 90.0 : 60.0) : 0.0; }
@interface WTRate : NSObject
@end
@implementation WTRate
- (void)tick:(CADisplayLink *)l { rate_measure(l.targetTimestamp - l.timestamp); rate_follow(); }
@end
static CADisplayLink *g_rate_link;
static int g_rate_hz;
/* [witchtime] the screen's refreshes for the game's clock (display.c display_ios_vblank), on a thread of their own so the
 * window's events cannot delay them */
void display_ios_vblank(double age);
@interface WTVblank : NSObject
@end
@implementation WTVblank {
    int _hz;
}
- (void)tick:(CADisplayLink *)l {
    int hz = g_rate_hz;
    if (hz > 0 && hz != _hz) {
        _hz = hz;
        if (@available(iOS 15.0, *)) l.preferredFrameRateRange = CAFrameRateRangeMake(hz, hz, hz);
        else l.preferredFramesPerSecond = hz;
    }
    display_ios_vblank(CACurrentMediaTime() - l.timestamp);
}
@end
static void vblank_start(void) {
    const char *e = getenv("WT_VBLANK");
    if (e && !atoi(e)) return;
    NSThread *t = [[NSThread alloc] initWithBlock:^{
        @autoreleasepool {
            WTVblank *target = [WTVblank new];
            CADisplayLink *l = [CADisplayLink displayLinkWithTarget:target selector:@selector(tick:)];
            [l addToRunLoop:NSRunLoop.currentRunLoop forMode:NSRunLoopCommonModes];
            [NSRunLoop.currentRunLoop run];
        }
    }];
    t.name = @"wt-vblank";
    t.qualityOfService = NSQualityOfServiceUserInteractive;
    [t start];
}
static int frame_rate_setting(void) {                     /* graphics.ini as the runtime read it at the start (frame_rate applies at the next start) */
    char p[1200], line[512];
    int fr = 60, fg = 0;                                   /* iOS's defaults (gfx_options.c): 60 and frame generation (120 on the screen) */
    snprintf(p, sizeof p, "%s/config/graphics.ini", g_docs);
    FILE *f = fopen(p, "r");
    while (f && fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (!strncmp(s, "frame_rate", 10)) { char *eq = strchr(s, '='); if (eq) fr = atoi(eq + 1); }
        if (!strncmp(s, "frame_generation ", 17) || !strncmp(s, "frame_generation=", 17)) { char *eq = strchr(s, '='); if (eq) { eq++; while (*eq == ' ') eq++; fg = strncmp(eq, "off", 3) != 0; } }
    }
    if (f) fclose(f);
    if (fg && fr <= 60) return 120;                        /* the made pictures between the game's: the display at 120 */
    return fr < 30 ? 30 : fr;
}
static void rate_set(int hz) {
    if (!g_rate_link || hz == g_rate_hz) return;
    g_rate_hz = hz;
    if (@available(iOS 15.0, *)) g_rate_link.preferredFrameRateRange = CAFrameRateRangeMake(hz, hz, hz);
    else g_rate_link.preferredFramesPerSecond = hz;
    printf("ios: the display is asked for %d Hz (it can do %ld Hz)\n", hz, (long)UIScreen.mainScreen.maximumFramesPerSecond);
}
/* [witchtime] frame generation turned on or off in the recomp menu (e7218c48: on at 60 Hz, the made pictures and the real ones
 * took a display refresh each: the picture showed twice over): the display follows it, checked twice a second */
static void rate_follow(void) {
    static int n;
    if (++n % 30) return;
    {   static double said; double h = ios_display_hz();
        if (h > 0 && h != said) { said = h; printf("ios: the screen runs at %.0f Hz now (asked %d)\n", h, g_rate_hz); } }
    const GfxOptions *o = gfx_options();
    if (!o) return;
    rate_set(o->frame_gen && o->frame_rate <= 60 ? 120 : o->frame_rate > 60 ? 120 : 60);
}
static void ask_rate(void) {
    static WTRate *target;
    int hz = frame_rate_setting() > 60 ? 120 : 60;
    if (!g_rate_link) {
        target = [WTRate new];
        g_rate_link = [CADisplayLink displayLinkWithTarget:target selector:@selector(tick:)];
        [g_rate_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        rate_set(hz);
        vblank_start();
    }
    rate_set(hz);
}

/* ---------------------------------------------------------------- the touch controls
 * Android's layout (TouchControls.java): sizes and places in points from the safe area's corners; a stick that appears
 * where the left thumb lands, a drag on the right half for the camera, the Switch's buttons where a Switch has them
 * (the right button A, the bottom one B: a positional layout, as nnpad_sdl.c reads a standard controller). */
typedef struct { const char *label; int button, axis; int right, bottom; float x, y, r; SDL_FingerID finger; int down; } TButton;
#define NO_AXIS -1
#define MENU_KEY -2
static TButton g_btn[] = {
    {"A", SDL_GAMEPAD_BUTTON_EAST, NO_AXIS, 1, 1, 58, 110, 28}, {"B", SDL_GAMEPAD_BUTTON_SOUTH, NO_AXIS, 1, 1, 110, 58, 28},
    {"X", SDL_GAMEPAD_BUTTON_NORTH, NO_AXIS, 1, 1, 110, 162, 28}, {"Y", SDL_GAMEPAD_BUTTON_WEST, NO_AXIS, 1, 1, 162, 110, 28},
    {"ZR", -1, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 1, 0, 60, 60, 28}, {"R", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, NO_AXIS, 1, 0, 60, 130, 28},
    {"RS", SDL_GAMEPAD_BUTTON_RIGHT_STICK, NO_AXIS, 1, 1, 230, 50, 22},
    {"ZL", -1, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 0, 0, 60, 60, 28}, {"L", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, NO_AXIS, 0, 0, 60, 130, 28},
    {"\xE2\x97\x80", SDL_GAMEPAD_BUTTON_DPAD_LEFT, NO_AXIS, 0, 0, 150, 100, 22}, {"\xE2\x96\xB2", SDL_GAMEPAD_BUTTON_DPAD_UP, NO_AXIS, 0, 0, 195, 55, 22},
    {"\xE2\x96\xB6", SDL_GAMEPAD_BUTTON_DPAD_RIGHT, NO_AXIS, 0, 0, 240, 100, 22}, {"\xE2\x96\xBC", SDL_GAMEPAD_BUTTON_DPAD_DOWN, NO_AXIS, 0, 0, 195, 145, 22},
    {"\xE2\x88\x92", SDL_GAMEPAD_BUTTON_BACK, NO_AXIS, 0, 0, -1, 30, 22}, {"+", SDL_GAMEPAD_BUTTON_START, NO_AXIS, 1, 0, -1, 30, 22},
    {"\xE2\x89\xA1", MENU_KEY, NO_AXIS, 0, 0, -2, 30, 18},      /* the PC settings panel (F1) */
};
#define NBTN ((int)(sizeof g_btn / sizeof g_btn[0]))
#define STICK_PT 62.0f
#define KNOB_PT 24.0f
typedef struct { SDL_FingerID finger; int on; float x0, y0, x, y; } TStick;
static TStick g_move, g_look;
static SDL_JoystickID g_vid;
static SDL_Joystick *g_vjoy;
static int g_touch_shown, g_touch_mode;                   /* mode: 0 auto, 1 on, 2 off */
static UIView *g_touch_view;

static int touch_mode(void) {                             /* controllers.ini [general] touch_controls */
    char p[1200], line[512], section[64] = "";
    int mode = 0;
    snprintf(p, sizeof p, "%s/config/controllers.ini", g_docs);
    FILE *f = fopen(p, "r");
    while (f && fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '[') { snprintf(section, sizeof section, "%s", s); continue; }
        if (strncasecmp(section, "[general]", 9) || strncasecmp(s, "touch_controls", 14)) continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        for (eq++; *eq == ' '; eq++) {}
        mode = !strncasecmp(eq, "on", 2) ? 1 : !strncasecmp(eq, "off", 3) ? 2 : 0;
    }
    if (f) fclose(f);
    return mode;
}
static int real_pad_count(void) {
    int n = 0, c = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) if (!SDL_IsJoystickVirtual(ids[i])) c++;
    SDL_free(ids);
    return c;
}
static void vpad_attach(void) {
    if (g_vjoy) return;
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    d.name = "Witch Time touch controls";
    g_vid = SDL_AttachVirtualJoystick(&d);
    g_vjoy = g_vid ? SDL_OpenJoystick(g_vid) : NULL;
    printf("ios: touch controls %s\n", g_vjoy ? "connected as a controller" : SDL_GetError());
}
static void vpad_detach(void) {                           /* so that a real controller becomes player 1 */
    if (!g_vjoy) return;
    SDL_CloseJoystick(g_vjoy);
    SDL_DetachVirtualJoystick(g_vid);
    g_vjoy = NULL; g_vid = 0;
}
static void send_button(TButton *b, int down);            /* below */
static void touch_release_all(void) {
    for (int i = 0; i < NBTN; i++) {
        if (g_btn[i].down && g_btn[i].button == MENU_KEY) display_ios_key(SDL_SCANCODE_F1, 0);
        if (g_btn[i].down && g_btn[i].button != MENU_KEY) send_button(&g_btn[i], 0);      /* the virtual pad gets the release too (A stayed held before) */
        g_btn[i].down = 0; g_btn[i].finger = 0;
    }
    g_move.on = g_look.on = 0;
}
static void touch_update_shown(void) {
    g_touch_mode = touch_mode();
    int show = g_touch_mode == 1 || (g_touch_mode == 0 && real_pad_count() == 0);
    long long pa, pb;
    int prep = nvn_vk_prep_progress(&pa, &pb) != 0;   /* the first start's shader screen: nothing to press there */
    if (prep) show = 0;
    if (show == g_touch_shown) return;
    g_touch_shown = show;
    if (!show) { touch_release_all(); vpad_detach(); }
    g_touch_view.hidden = !show;
    [g_touch_view setNeedsDisplay];
    printf("ios: touch controls %s\n", show ? "shown" : prep ? "hidden (the first start's shaders)" : "hidden (a controller is connected)");
}

/* the view: points, the safe area's insets taken off the sides */
static UIEdgeInsets safe(void) { return g_touch_view ? g_touch_view.safeAreaInsets : UIEdgeInsetsZero; }
static float bx(const TButton *b, float W) {
    UIEdgeInsets in = safe();
    if (b->x == -1) return W / 2 + (b->right ? 60 : -60);
    if (b->x == -2) return W / 2;
    return b->right ? W - in.right - b->x : in.left + b->x;
}
static float by(const TButton *b, float H) {
    UIEdgeInsets in = safe();
    return b->bottom ? H - in.bottom - b->y : in.top + b->y;
}
static void deflection(float dx, float dy, float *ox, float *oy) {
    float len = sqrtf(dx * dx + dy * dy), k = len > STICK_PT ? 1.0f / len : 1.0f / STICK_PT;
    *ox = dx * k; *oy = dy * k;
}
@interface WTTouchView : UIView
@end
@implementation WTTouchView
- (void)drawRect:(CGRect)rect {
    (void)rect;
    CGContextRef c = UIGraphicsGetCurrentContext();
    float W = (float)self.bounds.size.width, H = (float)self.bounds.size.height;
    CGContextSetLineWidth(c, 2);
    NSDictionary *font = @{NSFontAttributeName: [UIFont boldSystemFontOfSize:15], NSForegroundColorAttributeName: [UIColor colorWithWhite:1 alpha:0.87]};
    for (int i = 0; i < NBTN; i++) {
        TButton *b = &g_btn[i];
        float x = bx(b, W), y = by(b, H), r = b->r;
        CGRect e = CGRectMake(x - r, y - r, 2 * r, 2 * r);
        CGContextSetFillColorWithColor(c, (b->down ? [UIColor colorWithWhite:1 alpha:0.53] : [UIColor colorWithWhite:0 alpha:0.2]).CGColor);
        CGContextFillEllipseInRect(c, e);
        CGContextSetStrokeColorWithColor(c, [UIColor colorWithWhite:1 alpha:0.6].CGColor);
        CGContextStrokeEllipseInRect(c, e);
        NSString *t = [NSString stringWithUTF8String:b->label];
        CGSize s = [t sizeWithAttributes:font];
        [t drawAtPoint:CGPointMake(x - s.width / 2, y - s.height / 2) withAttributes:font];
    }
    /* the move stick: where the thumb landed, or where it rests (the camera drag is not drawn) */
    UIEdgeInsets in = safe();
    float x0 = g_move.on ? g_move.x0 : in.left + STICK_PT + 40, y0 = g_move.on ? g_move.y0 : H - in.bottom - STICK_PT - 40, vx = 0, vy = 0;
    if (g_move.on) deflection(g_move.x - g_move.x0, g_move.y - g_move.y0, &vx, &vy);
    CGRect e = CGRectMake(x0 - STICK_PT, y0 - STICK_PT, 2 * STICK_PT, 2 * STICK_PT);
    CGContextSetFillColorWithColor(c, [UIColor colorWithWhite:0 alpha:0.2].CGColor);
    CGContextFillEllipseInRect(c, e);
    CGContextStrokeEllipseInRect(c, e);
    CGContextSetFillColorWithColor(c, [UIColor colorWithWhite:1 alpha:g_move.on ? 0.53 : 0.33].CGColor);
    CGContextFillEllipseInRect(c, CGRectMake(x0 + vx * STICK_PT - KNOB_PT, y0 + vy * STICK_PT - KNOB_PT, 2 * KNOB_PT, 2 * KNOB_PT));
}
@end

static void send_button(TButton *b, int down) {
    if (b->button == MENU_KEY) { display_ios_key(SDL_SCANCODE_F1, down); return; }
    if (!g_vjoy) return;
    /* a trigger rests at the bottom of its raw range (-32768, as nnpad's vj_clear): releasing to 0 would read as half pressed */
    if (b->axis != NO_AXIS) SDL_SetJoystickVirtualAxis(g_vjoy, b->axis, down ? SDL_JOYSTICK_AXIS_MAX : -32768);
    else SDL_SetJoystickVirtualButton(g_vjoy, b->button, down);
}
static void send_stick(TStick *s, int axis_x) {
    float vx = 0, vy = 0;
    if (s->on) deflection(s->x - s->x0, s->y - s->y0, &vx, &vy);
    if (!g_vjoy) return;
    SDL_SetJoystickVirtualAxis(g_vjoy, axis_x, (Sint16)(vx * 32767.0f));
    SDL_SetJoystickVirtualAxis(g_vjoy, axis_x + 1, (Sint16)(vy * 32767.0f));
}
static int touch_event(const SDL_TouchFingerEvent *t, Uint32 type) {
    if (!g_touch_shown || !g_touch_view) return 0;
    vpad_attach();
    float W = (float)g_touch_view.bounds.size.width, H = (float)g_touch_view.bounds.size.height, x = t->x * W, y = t->y * H;
    if (type == SDL_EVENT_FINGER_DOWN) {
        for (int i = 0; i < NBTN; i++) if (g_btn[i].down && g_btn[i].finger == t->fingerID) { g_btn[i].down = 0; send_button(&g_btn[i], 0); }      /* [witchtime] its release never came */
        TButton *hit = NULL;
        for (int i = 0; i < NBTN && !hit; i++) {
            float dx = x - bx(&g_btn[i], W), dy = y - by(&g_btn[i], H), r = g_btn[i].r + 8;     /* a little larger than drawn: fingers are wide */
            if (dx * dx + dy * dy <= r * r) hit = &g_btn[i];
        }
        if (hit) { hit->finger = t->fingerID; hit->down = 1; send_button(hit, 1); }
        else {
            TStick *s = x < W / 2 ? &g_move : &g_look;
            if (!s->on) { s->on = 1; s->finger = t->fingerID; s->x0 = s->x = x; s->y0 = s->y = y; }
        }
    } else if (type == SDL_EVENT_FINGER_MOTION) {
        if (g_move.on && g_move.finger == t->fingerID) { g_move.x = x; g_move.y = y; }
        if (g_look.on && g_look.finger == t->fingerID) { g_look.x = x; g_look.y = y; }
    } else {
        for (int i = 0; i < NBTN; i++) if (g_btn[i].down && g_btn[i].finger == t->fingerID) { g_btn[i].down = 0; send_button(&g_btn[i], 0); }
        if (g_move.on && g_move.finger == t->fingerID) g_move.on = 0;
        if (g_look.on && g_look.finger == t->fingerID) g_look.on = 0;
    }
    send_stick(&g_move, SDL_GAMEPAD_AXIS_LEFTX);
    send_stick(&g_look, SDL_GAMEPAD_AXIS_RIGHTX);
    [g_touch_view setNeedsDisplay];
    return 1;
}

/* [witchtime] what UIKit itself says about the fingers: a release can get lost on the way to SDL's events (the D-pad stayed
 * held in the menu after quick taps). Once no finger is on the screen, anything still held shortly after is let go. */
@interface WTAllUp : UIGestureRecognizer
@end
@implementation WTAllUp { unsigned _gen; }
- (BOOL)canPreventGestureRecognizer:(UIGestureRecognizer *)g { (void)g; return NO; }
- (BOOL)canBePreventedByGestureRecognizer:(UIGestureRecognizer *)g { (void)g; return NO; }
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { (void)touches; (void)event; _gen++; }
- (void)check:(UIEvent *)event {
    for (UITouch *t in event.allTouches) if (t.phase != UITouchPhaseEnded && t.phase != UITouchPhaseCancelled) return;
    unsigned gen = ++_gen;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 5), dispatch_get_main_queue(), ^{      /* SDL's own release comes first */
        if (gen != self->_gen) return;
        int held = g_move.on || g_look.on;
        for (int i = 0; i < NBTN; i++) if (g_btn[i].down) { held = 1; printf("ios: touch: %s was still held with no finger on the screen: released\n", g_btn[i].label); }
        if (!held) return;
        touch_release_all();
        send_stick(&g_move, SDL_GAMEPAD_AXIS_LEFTX);
        send_stick(&g_look, SDL_GAMEPAD_AXIS_RIGHTX);
        [g_touch_view setNeedsDisplay];
    });
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { (void)touches; [self check:event]; }
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { (void)touches; [self check:event]; }
@end

/* ---------------------------------------------------------------- the shaders' progress line
 * At its first start the game makes several thousand shaders (ExecStartupShader) behind a black screen, minutes on an
 * iPhone (MoltenVK has every pipeline made by Metal). A line over the game says how many are made; it goes once nothing
 * new has come for 4 s after the first 50, and then stays away for the rest of the run (shaders made during play are
 * not announced). */
void nvn_vk_shader_jobs(long long *queued, long long *done);      /* nvn_vk_draw.c */
static UILabel *g_prep_label;
static void prep_label_make_in(UIView *root);
static void prep_label_make(UIView *root) {
    g_prep_label = [[UILabel alloc] initWithFrame:CGRectZero];
    g_prep_label.textColor = UIColor.whiteColor;
    g_prep_label.backgroundColor = [UIColor colorWithWhite:0 alpha:0.55];
    g_prep_label.textAlignment = NSTextAlignmentCenter;
    g_prep_label.numberOfLines = 2;
    g_prep_label.font = [UIFont systemFontOfSize:15 weight:UIFontWeightSemibold];
    g_prep_label.layer.cornerRadius = 10;
    g_prep_label.clipsToBounds = YES;
    g_prep_label.hidden = YES;
    g_prep_label.translatesAutoresizingMaskIntoConstraints = NO;
    prep_label_make_in(root);
}
static void prep_label_make_in(UIView *root) {
    [root addSubview:g_prep_label];
    [NSLayoutConstraint activateConstraints:@[
        [g_prep_label.centerXAnchor constraintEqualToAnchor:root.centerXAnchor],
        [g_prep_label.bottomAnchor constraintEqualToAnchor:root.safeAreaLayoutGuide.bottomAnchor constant:-24],
        [g_prep_label.widthAnchor constraintEqualToConstant:780], [g_prep_label.heightAnchor constraintEqualToConstant:58]]];
}
static void prep_label_tick(void) {
    static int finished;
    static long long last_done = -1;
    static Uint64 last_change, t0;
    if (finished || !g_prep_label) return;
    if (1) return;      /* [witchtime] no line at the start any more: the pipelines of earlier runs are made ahead while the game
                         * loads (12 s), the first start's own screen says the rest (asked: it showed at every start) */
    {   long long a, b;
        if (nvn_vk_prep_progress(&a, &b)) return;       /* the first start's shaders: bg_task_tick writes the line */
    }
    long long q = 0, d = 0;
    nvn_vk_shader_jobs(&q, &d);
    Uint64 now = SDL_GetTicks();
    if (!t0) t0 = now;
    static Uint64 held_ms, held_at;
    if (g_hold) {                                   /* in the background: neither the clock nor the end of the start-up runs */
        if (!held_at) held_at = now;
        last_change = now;
        return;
    }
    if (held_at) { held_ms += now - held_at; held_at = 0; last_change = now; }
    if (d != last_done) { last_done = d; last_change = now; }
    if (d >= 50 && q <= d && now - last_change > 6000) {
        finished = 1;
        g_prep_label.hidden = YES;
        printf("ios: start-up shaders: %lld made in %llu s; the progress line is gone\n", d, (unsigned long long)(now - t0) / 1000);
        return;
    }
    if (q == 0 && d == 0) return;
    unsigned sec = (unsigned)((now - t0 - held_ms) / 1000);
    /* the game asks for its shaders as it goes: how many it has asked for so far is the only total there is */
    g_prep_label.text = [NSString stringWithFormat:@"셰이더 준비 중… %lld / %lld (요청된 것 중 완료, %u분 %02u초)\n첫 실행만 오래 걸려요. 앱을 나가지 마세요.", d, q, sec / 60, sec % 60];
    g_prep_label.hidden = NO;
}

/* ---------------------------------------------------------------- the first start's work in the background (iOS 26)
 * While the game is held for its shaders (nvn_vk_draw.c: the preparation, then Metal's compile, an hour or more), a
 * continued processing task (BGContinuedProcessingTaskRequest, iOS 26) is asked for, so the work goes on when the app
 * leaves the screen or the phone is locked; iOS shows its progress itself. Looked up by name (the build's SDK may be
 * older); refused (an older iOS, LiveContainer not passing it on), the work goes on only in the foreground as before,
 * and the log says so. The task's identifier: <bundle id>.shaders (Info.plist BGTaskSchedulerPermittedIdentifiers). */
int nvn_vk_prep_progress(long long *done, long long *total);      /* nvn_vk_draw.c */
int nvn_vk_prep_overall(double *frac, int *eta, long long *done, long long *total);      /* nvn_vk_draw.c */
int nvn_vk_warm_over(void);
static id g_bg_task;                                   /* the BGContinuedProcessingTask iOS gave us */
static int g_bg_state;                                 /* 0 not asked, 1 asked, 2 refused or unavailable, 3 finished */
/* The fallback (as SMO-iOS): a silent sound keeps the app running with the screen locked or in the background while the
 * first start's shaders are made (UIBackgroundModes audio; LiveContainer's own Info.plist has it too). */
static AVAudioEngine *g_keep_engine;
static AVAudioPlayerNode *g_keep_node;
static void keepalive(int on) {
    AVAudioSession *as = AVAudioSession.sharedInstance;
    NSError *err = nil;
    if (on && !g_keep_engine) {
        [as setCategory:AVAudioSessionCategoryPlayback withOptions:AVAudioSessionCategoryOptionMixWithOthers error:&err];
        [as setActive:YES error:&err];
        g_keep_engine = [AVAudioEngine new];
        g_keep_node = [AVAudioPlayerNode new];
        AVAudioFormat *fmt = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:44100 channels:2];
        [g_keep_engine attachNode:g_keep_node];
        [g_keep_engine connect:g_keep_node to:g_keep_engine.mainMixerNode format:fmt];
        AVAudioPCMBuffer *buf = [[AVAudioPCMBuffer alloc] initWithPCMFormat:fmt frameCapacity:44100];
        buf.frameLength = 44100;
        [g_keep_node scheduleBuffer:buf atTime:nil options:AVAudioPlayerNodeBufferLoops completionHandler:nil];
        if (![g_keep_engine startAndReturnError:&err]) printf("ios: shaders: the silent sound did not start (%s): the work stops in the background\n", err.localizedDescription.UTF8String);
        else { [g_keep_node play]; printf("ios: shaders: a silent sound keeps the app running in the background\n"); }
    } else if (!on && g_keep_engine) {
        [g_keep_node stop]; [g_keep_engine stop];
        g_keep_engine = nil; g_keep_node = nil;
        printf("ios: shaders: the silent sound stopped\n");
    }
    fflush(stdout);
}
static void bg_task_tick(void) {
    long long d = 0, t = 0;
    int ph = nvn_vk_prep_progress(&d, &t);
    int over = nvn_vk_warm_over();
    {   /* (as SMO-iOS eddd6cb) a first start after an install stayed black there: the app went inactive while the game started
         * and the notice that it was active again never came. Active in iOS's eyes but held here: it goes on. */
        static int n_act;
        if (g_hold && UIApplication.sharedApplication.applicationState == UIApplicationStateActive) { if (++n_act >= 2) { n_act = 0; printf("ios: active, but no notice of it came: the game goes on\n"); fflush(stdout); app_go_on(); } }
        else n_act = 0;
    }
    if (ph && !over && !g_keep_engine && !g_hold) keepalive(1);
    if ((!ph || nvn_vk_warm_over()) && g_keep_engine) keepalive(0);      /* the compile is over: nothing to keep running for */
    if (ph && !over && g_bg_state == 0 && !g_hold) {
        g_bg_state = 2;
        Class req_c = NSClassFromString(@"BGContinuedProcessingTaskRequest");
        if (!req_c) { printf("ios: background task: this iOS has no continued processing tasks (iOS 26): the shaders are made in the foreground only\n"); return; }
        NSString *ident = nil;
        for (NSString *i in NSBundle.mainBundle.infoDictionary[@"BGTaskSchedulerPermittedIdentifiers"]) if ([i isKindOfClass:NSString.class] && [i hasSuffix:@".bgtask.shaderprep"]) ident = i;
        if (!ident) ident = [NSBundle.mainBundle.bundleIdentifier ?: @"io.github.ajellia81cmd.witchtime" stringByAppendingString:@".bgtask.shaderprep"];
        static BOOL registered, ok;
        if (!registered) {
            registered = YES;
            ok = [BGTaskScheduler.sharedScheduler registerForTaskWithIdentifier:ident usingQueue:nil launchHandler:^(BGTask *task) {
                task.expirationHandler = ^{
                    printf("ios: background task: iOS ended it (the work goes on while the app is open; asked for again when it is back)\n"); fflush(stdout);
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (g_bg_task) [(BGTask *)g_bg_task setTaskCompletedWithSuccess:NO];
                        g_bg_task = nil;
                        g_bg_state = 0;                  /* asked for again at the next tick in the foreground */
                    });
                };
                dispatch_async(dispatch_get_main_queue(), ^{ g_bg_task = task; });
                printf("ios: background task: running (the shaders go on in the background, iOS shows the progress)\n");
                fflush(stdout);
            }];
        }
        id req = ((id (*)(id, SEL, NSString *, NSString *, NSString *))objc_msgSend)([req_c alloc], NSSelectorFromString(@"initWithIdentifier:title:subtitle:"),
                                                                                    ident, @"베요네타 3 셰이더 준비", @"처음 한 번만 해요");
        NSError *err = nil;
        if (ok && req && [BGTaskScheduler.sharedScheduler submitTaskRequest:req error:&err]) { g_bg_state = 1; printf("ios: background task: asked for (%s)\n", ident.UTF8String); }
        else printf("ios: background task: refused (%s%s): the shaders are made in the foreground only\n", ok ? "" : "registration refused; ", err ? err.localizedDescription.UTF8String : "no error");
        fflush(stdout);
    }
    double of = 0; int eta = -1; long long od = 0, ot = 0;
    if (ph) nvn_vk_prep_overall(&of, &eta, &od, &ot);
    NSString *left = eta < 0 ? @"남은 시간 계산 중" : eta >= 3600 ? [NSString stringWithFormat:@"약 %d시간 %d분 남음", eta / 3600, eta % 3600 / 60] : eta >= 60 ? [NSString stringWithFormat:@"약 %d분 남음", (eta + 30) / 60] : @"곧 끝나요";
    if (g_win) touch_update_shown();                  /* hidden over the first start's screen, back after it */
    if (0 && ph && g_prep_label) {                      /* (the game's own first-start screen says it all now: no line over it) */
        NSNumberFormatter *nf = [NSNumberFormatter new]; nf.numberStyle = NSNumberFormatterDecimalStyle;
        g_prep_label.numberOfLines = 2;
        g_prep_label.text = [NSString stringWithFormat:@"셰이더 준비 %.1f%% · %@\n%@ %@ / %@ · 잠그거나 다른 앱으로 가도 계속돼요",
                             of * 100.0, left, ph == 1 ? @"1/2단계 셰이더 변환" : @"2/2단계 Metal 컴파일",
                             [nf stringFromNumber:@(od)], [nf stringFromNumber:@(ot)]];
        g_prep_label.hidden = NO;
    }
    {   static int last_ph;
        if (!ph && last_ph && g_prep_label) g_prep_label.hidden = YES;      /* the first start's shaders done */
        last_ph = ph;
    }
    if (g_bg_task) {
        NSProgress *pr = [g_bg_task valueForKey:@"progress"];
        if (ph) {                                      /* one steady number: iOS's own progress (lock screen, Dynamic Island) */
            pr.totalUnitCount = 1000000; pr.completedUnitCount = (int64_t)(of * 1000000.0);      /* fine steps: iOS ends a task whose progress stands still (SMO-iOS) */
            SEL ut = NSSelectorFromString(@"updateTitle:subtitle:");
            static int last_pm = -1;
            int pm = (int)(of * 100.0);                /* the subtitle once a percent (iOS may drop an activity updated too often) */
            if (pm != last_pm && [g_bg_task respondsToSelector:ut]) {
                last_pm = pm;
                ((void (*)(id, SEL, NSString *, NSString *))objc_msgSend)(g_bg_task, ut, @"베요네타 3 셰이더 준비", [NSString stringWithFormat:@"%d%% · %@", pm, left]);
            }
        }
        if ((!ph || nvn_vk_warm_over()) && g_bg_state == 1) {
            g_bg_state = 3;
            NSProgress *pr2 = [g_bg_task valueForKey:@"progress"];
            pr2.totalUnitCount = 1000000; pr2.completedUnitCount = 1000000;      /* full, then done: iOS shows it finished, not failed */
            SEL ut2 = NSSelectorFromString(@"updateTitle:subtitle:");
            if ([g_bg_task respondsToSelector:ut2]) ((void (*)(id, SEL, NSString *, NSString *))objc_msgSend)(g_bg_task, ut2, @"베요네타 3 셰이더 준비", @"완료! 앱으로 돌아가면 게임이 시작돼요");
            [(BGTask *)g_bg_task setTaskCompletedWithSuccess:YES];
            g_bg_task = nil;
            printf("ios: background task: finished\n");
            fflush(stdout);
        }
    }
}
static void bg_task_start(void) {                      /* a timer of its own: the program's first thread may wait in the hold */
    static dispatch_source_t tm;
    if (tm) return;
    tm = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(tm, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC / 2, NSEC_PER_SEC / 8);
    dispatch_source_set_event_handler(tm, ^{ bg_task_tick(); });
    dispatch_resume(tm);
}

/* ---------------------------------------------------------------- the runtime's calls (display.c) */
void ios_window_made(SDL_Window *w) {                    /* the program's first thread, the window made */
    static int done;
    if (done++) return;
    g_win = w;
    UIWindow *uw = (__bridge UIWindow *)SDL_GetPointerProperty(SDL_GetWindowProperties(w), SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL);
    UIView *root = uw.rootViewController.view ?: uw;
    if (root) {
        g_touch_view = [[WTTouchView alloc] initWithFrame:root.bounds];
        g_touch_view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        g_touch_view.userInteractionEnabled = NO;       /* the touches stay SDL's (finger events): drawn only */
        g_touch_view.opaque = NO;
        g_touch_view.backgroundColor = UIColor.clearColor;
        g_touch_view.contentMode = UIViewContentModeRedraw;
        g_touch_view.hidden = YES;
        [root addSubview:g_touch_view];
        WTAllUp *up = [[WTAllUp alloc] initWithTarget:nil action:NULL];      /* watches only: SDL's touches go on as before */
        up.cancelsTouchesInView = NO; up.delaysTouchesBegan = NO; up.delaysTouchesEnded = NO;
        [uw addGestureRecognizer:up];                       /* on the window: the views under it can be changed */
        prep_label_make(root);
    }
    touch_update_shown();
    ask_rate();
    bg_task_start();
}
/* [witchtime] the guide (home) button, read from the GameController framework as well: SDL passed none of a Backbone's presses
 * (84001b23: nothing logged, short or long). iOS keeps its own handling (preferredSystemGestureState untouched: a Backbone's
 * short press opens its app); what reaches the app opens the PC settings panel. One state for both sources. */
static int g_guide_down;
static void guide_set(int down, const char *from) {
    if (down == g_guide_down) return;
    g_guide_down = down;
    static int n; if (n++ < 8) printf("ios: the guide button %s (%s)\n", down ? "down: the PC settings panel" : "up", from);
    display_ios_key(SDL_SCANCODE_F1, down);
}
static void guide_watch(void) {
    if (@available(iOS 14.0, *)) {
        for (GCController *c in GCController.controllers) {
            GCControllerButtonInput *h = c.physicalInputProfile.buttons[GCInputButtonHome];
            if (!h || h.pressedChangedHandler) continue;
            h.pressedChangedHandler = ^(GCControllerButtonInput *b, float v, BOOL pressed) { (void)b; (void)v; guide_set(pressed ? 1 : 0, "GameController"); };
            printf("ios: the guide button of %s read from GameController as well\n", c.vendorName.UTF8String ? c.vendorName.UTF8String : "a controller");
        }
    }
}
int ios_event(const SDL_Event *e) {                      /* every window event first; 1 = taken here */
    switch (e->type) {
    case SDL_EVENT_FINGER_DOWN: case SDL_EVENT_FINGER_MOTION: case SDL_EVENT_FINGER_UP: case SDL_EVENT_FINGER_CANCELED:
        return touch_event(&e->tfinger, e->type);
    case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_REMOVED:
        if (e->type == SDL_EVENT_GAMEPAD_ADDED) guide_watch();
        touch_update_shown();
        return 0;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE && !SDL_IsJoystickVirtual(e->gbutton.which)) {
            guide_set(e->gbutton.down ? 1 : 0, "SDL");
        }
        return 0;
    case SDL_EVENT_DID_ENTER_FOREGROUND:
        touch_update_shown();                             /* controllers.ini may have changed meanwhile */
        return 0;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: case SDL_EVENT_MOUSE_MOTION:
        return e->button.which == SDL_TOUCH_MOUSEID;     /* SDL's mouse made of the touches: not a mouse */
    default:
        return 0;
    }
}
void ios_tick(void) {                                     /* the program's first thread, between events */
    static Uint64 last;
    Uint64 now = SDL_GetTicks();
    if (now - last >= 2000) { last = now; touch_update_shown(); }
    static Uint64 last_prep;
    if (now - last_prep >= 250) {
        last_prep = now;
        /* SDL puts its Metal view (the Vulkan surface) into the window's view after ours were added, over them: the
         * touch controls and the progress line are brought back to the front */
        /* and SDL gives the window another view controller when it shows it full screen: the views follow the window's
         * root view of now */
        UIWindow *uw = g_win ? (__bridge UIWindow *)SDL_GetPointerProperty(SDL_GetWindowProperties(g_win), SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL) : nil;
        UIView *root = uw.rootViewController.view ?: uw;
        if (root && g_touch_view && g_touch_view.superview != root) {
            [g_touch_view removeFromSuperview];
            [g_prep_label removeFromSuperview];
            g_touch_view.frame = root.bounds;
            [root addSubview:g_touch_view];
            prep_label_make_in(root);
            printf("ios: the touch controls and the progress line moved to the window's view of now (%s)\n", NSStringFromClass(root.class).UTF8String);
        }
        if (root && root.subviews.lastObject != g_prep_label) { [root bringSubviewToFront:g_touch_view]; [root bringSubviewToFront:g_prep_label]; }
        prep_label_tick();
    }
}

/* ---------------------------------------------------------------- the game's files */
static int has_romfs(void) {
    char p[1200];
    snprintf(p, sizeof p, "%s/romfs", g_docs);
    DIR *d = opendir(p);
    int n = 0;
    for (struct dirent *e; d && (e = readdir(d));) { size_t l = strlen(e->d_name); if (l > 4 && !strcasecmp(e->d_name + l - 4, ".pkz")) n++; }
    if (d) closedir(d);
    return n > 0;
}
static void wait_for_files(void) {                        /* an alert until romfs/ is there; looked for again every second */
    if (has_romfs()) return;
    printf("ios: no game data in %s/romfs: waiting for it\n", g_docs);
    UIWindow *uw = (__bridge UIWindow *)SDL_GetPointerProperty(SDL_GetWindowProperties(g_win), SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL);
    NSString *name = NSBundle.mainBundle.infoDictionary[@"CFBundleDisplayName"] ?: @"Witch Time";
    UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"게임 데이터가 없어요"
        message:[NSString stringWithFormat:@"파일 앱에서 '나의 iPhone > %@' 폴더에 romfs 폴더를 넣어 주세요 (.pkz 파일과 movie 폴더가 든 폴더). 넣으면 1초 안에 시작해요.\n\n자세한 방법은 docs/IOS.md에 있어요.", name]
        preferredStyle:UIAlertControllerStyleAlert];
    [uw.rootViewController presentViewController:ac animated:YES completion:nil];
    Uint64 last = 0;
    for (;;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {}
        Uint64 now = SDL_GetTicks();
        if (now - last >= 1000) { last = now; if (has_romfs()) break; }
        SDL_Delay(50);
    }
    [ac dismissViewControllerAnimated:NO completion:nil];
    printf("ios: the game data is there now\n");
}

/* ---------------------------------------------------------------- main */
static void mkdirs(const char *rel) {
    char p[1200];
    snprintf(p, sizeof p, "%s/%s", g_docs, rel);
    for (char *s = p + strlen(g_docs) + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
    mkdir(p, 0755);
}
static void read_env_txt(void) {                          /* config/env.txt: KEY=value lines, as a PC's shell sets them */
    char p[1200], line[2048];
    snprintf(p, sizeof p, "%s/config/env.txt", g_docs);
    FILE *f = fopen(p, "r");
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq || eq == line) continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        printf("ios: env.txt: %s=%s\n", line, eq + 1);
    }
    if (f) fclose(f);
}
int main(int argc, char *argv[]) {
    (void)argc; (void)argv;
    @autoreleasepool {
        NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
        snprintf(g_docs, sizeof g_docs, "%s", docs.UTF8String);
        snprintf(g_elf, sizeof g_elf, "%s/game/main.elf", NSBundle.mainBundle.bundlePath.UTF8String);
    }
    mkdirs("config"); mkdirs("build/run"); mkdirs("build/userdata"); mkdirs("romfs");
    {   char log[1200], prev[1200];
        snprintf(log, sizeof log, "%s/log.txt", g_docs);
        snprintf(prev, sizeof prev, "%s/log.prev.txt", g_docs);
        rename(log, prev);                                /* the run before (a crash's log survives a new start) */
        if (freopen(log, "w", stdout)) { setvbuf(stdout, NULL, _IOLBF, 0); dup2(fileno(stdout), 2); }
    }
    printf("ios: Witch Time, data folder %s\n", g_docs);
    {   task_vm_info_data_t vi;
        mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
        memset(&vi, 0, sizeof vi);
        task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &n);
        printf("ios: %llu MB of RAM, %llu MB for this app now; addresses 0x%llx..0x%llx (the game's: 0x7100000000..0x7580000000, reserved)\n",
               (unsigned long long)(NSProcessInfo.processInfo.physicalMemory >> 20), (unsigned long long)(os_proc_available_memory() >> 20),
               (unsigned long long)vi.min_address, (unsigned long long)vi.max_address);
    }
    snprintf(g_exe, sizeof g_exe, "%s/build/witch-time-game", g_docs);
    setenv("WT_EXE", g_exe, 1);                           /* plat_posix.c GetModuleFileNameA: <program>/../config is Documents/config */
    {   char rom[1200];
        snprintf(rom, sizeof rom, "%s/romfs", g_docs);
        setenv("WT_ROMFS", rom, 0);
    }
    setenv("WT_TITLE", "Witch Time", 0);
    setenv("WT_VK_MISSING", "warn", 0);
    /* THE FIRST START: every shader of the game is made before it starts, once (the owner's order): the preparation
     * (nvn_vk_m4.c: every stage translated; two workers: with four it took the app to 4.9 GB, where iOS ends it at
     * about 6) and then Metal's compile of every fragment stage (the "warm" pass, about 18,000, an hour or more on an
     * iPhone 18 Pro Max), the game held behind the PREPARING SHADERS screen meanwhile (nvn_vk_draw.c prep_first_hold).
     * The screen does not lock meanwhile (idleTimerDisabled); in the background iOS stops the app and the work goes on
     * where it was when it is back. The markers in cache/vk say it is done; an iOS update (Metal's cache emptied) or a
     * new driver makes it again. config/env.txt WT_VK_PREP=0 / WT_VK_WARM=0 turn either off */
    mem_watch_start();
    {   /* [witchtime] once: the earlier iOS defaults (frame_rate = 120, frame_generation = off) become 60 + frame generation */
        char ip[1200], mp[1200];
        snprintf(ip, sizeof ip, "%s/config/graphics.ini", g_docs); snprintf(mp, sizeof mp, "%s/config/.fg_default_v1", g_docs);
        FILE *m = fopen(mp, "r");
        if (m) fclose(m);
        else {
            FILE *f = fopen(ip, "rb");
            if (f) {
                fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
                char *b = malloc((size_t)n + 1), *o = malloc((size_t)n + 64);
                size_t got = fread(b, 1, (size_t)n, f); b[got] = 0; fclose(f);
                char *w = o, *l = b;
                while (*l) {
                    char *e = strchr(l, '\n'); size_t len = e ? (size_t)(e - l + 1) : strlen(l);
                    if (!strncmp(l, "frame_rate ", 11) || !strncmp(l, "frame_rate=", 11)) w += sprintf(w, "frame_rate = 60\r\n");
                    else if (!strncmp(l, "frame_generation ", 17) || !strncmp(l, "frame_generation=", 17)) w += sprintf(w, "frame_generation = on\r\n");
                    else { memcpy(w, l, len); w += len; }
                    l += len;
                }
                f = fopen(ip, "wb"); if (f) { fwrite(o, 1, (size_t)(w - o), f); fclose(f); }
                free(b); free(o);
                printf("ios: graphics.ini: frame_rate = 60 and frame_generation = on (the game's 60, 120 on the screen)\n");
            }
            m = fopen(mp, "w"); if (m) fclose(m);
        }
        snprintf(mp, sizeof mp, "%s/config/.fg_default_v4", g_docs);      /* [witchtime] once: FSR off (7 of 20 ms), the scene at the iPhone's own resolution (the default; v2 had set 1.0) */
        m = fopen(mp, "r");
        if (m) fclose(m);
        else {
            FILE *f = fopen(ip, "rb");
            if (f) {
                fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
                char *b = malloc((size_t)n + 1), *o = malloc((size_t)n + 64);
                size_t got = fread(b, 1, (size_t)n, f); b[got] = 0; fclose(f);
                char *w = o, *l = b;
                while (*l) {
                    char *e = strchr(l, '\n'); size_t len = e ? (size_t)(e - l + 1) : strlen(l);
                    if (!strncmp(l, "upscaler ", 9) || !strncmp(l, "upscaler=", 9)) w += sprintf(w, "upscaler = off\r\n");
                    else if (!strncmp(l, "resolution_scale ", 17) || !strncmp(l, "resolution_scale=", 17)) w += sprintf(w, "resolution_scale = screen\r\n");
                    else if (!strncmp(l, "frame_generation ", 17) || !strncmp(l, "frame_generation=", 17)) w += sprintf(w, "frame_generation = off\r\n");
                    else { memcpy(w, l, len); w += len; }
                    l += len;
                }
                f = fopen(ip, "wb"); if (f) { fwrite(o, 1, (size_t)(w - o), f); fclose(f); }
                free(b); free(o);
                printf("ios: graphics.ini: upscaler = off, resolution_scale = screen, frame_generation = off (the iPhone's resolution, the game's own 60)\n");
            }
            m = fopen(mp, "w"); if (m) fclose(m);
        }
        snprintf(mp, sizeof mp, "%s/config/.scale_default_v5", g_docs);      /* [witchtime] once: the scene at 80 % of the iPhone's resolution (scale80), sharpened; the panel has no resolution row any more */
        m = fopen(mp, "r");
        if (m) fclose(m);
        else {
            FILE *f = fopen(ip, "rb");
            if (f) {
                fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
                char *b = malloc((size_t)n + 1), *o = malloc((size_t)n + 64);
                size_t got = fread(b, 1, (size_t)n, f); b[got] = 0; fclose(f);
                char *w = o, *l = b;
                while (*l) {
                    char *e = strchr(l, '\n'); size_t len = e ? (size_t)(e - l + 1) : strlen(l);
                    if (!strncmp(l, "upscaler ", 9) || !strncmp(l, "upscaler=", 9)) w += sprintf(w, "upscaler = scale80\r\n");
                    else if (!strncmp(l, "sharpness ", 10) || !strncmp(l, "sharpness=", 10)) w += sprintf(w, "sharpness = 40\r\n");
                    else if (!strncmp(l, "resolution_scale ", 17) || !strncmp(l, "resolution_scale=", 17)) w += sprintf(w, "resolution_scale = screen\r\n");
                    else { memcpy(w, l, len); w += len; }
                    l += len;
                }
                f = fopen(ip, "wb"); if (f) { fwrite(o, 1, (size_t)(w - o), f); fclose(f); }
                free(b); free(o);
                printf("ios: graphics.ini: upscaler = scale80 (the scene at 80 %% of the iPhone's resolution, a linear step up), sharpness = 40\n");
            }
            m = fopen(mp, "w"); if (m) fclose(m);
        }
    }
    {   /* [witchtime] once: back from the TAA / frame generation builds: the render resolution, dynamic resolution and
         * sharpness as before them (the keys they wrote are dropped, so this build's defaults hold) */
        char ip[1200], mp[1200]; FILE *m;
        snprintf(ip, sizeof ip, "%s/config/graphics.ini", g_docs);
        snprintf(mp, sizeof mp, "%s/config/.pre_taa_v8", g_docs);
        m = fopen(mp, "r");
        if (m) fclose(m);
        else {
            FILE *f = fopen(ip, "rb");
            if (f) {
                fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
                char *b = malloc((size_t)n + 1), *o = malloc((size_t)n + 256);
                size_t got = fread(b, 1, (size_t)n, f); b[got] = 0; fclose(f);
                char *w = o, *l = b;
                static const char *const drop[] = {"upscaler", "dynamic_resolution", "sharpness", "resolution_scale", "frame_generation", "frame_generator", "frame_generation_hud", "frame_generation_shot"};
                while (*l) {
                    char *e = strchr(l, '\n'); size_t len = e ? (size_t)(e - l + 1) : strlen(l);
                    int skip = 0;
                    for (size_t i = 0; i < sizeof drop / sizeof drop[0]; i++) { size_t k = strlen(drop[i]); if (!strncmp(l, drop[i], k) && (l[k] == ' ' || l[k] == '=')) skip = 1; }
                    if (!skip) { memcpy(w, l, len); w += len; }
                    l += len;
                }
                if (w > o && w[-1] != '\n') w += sprintf(w, "\r\n");
                w += sprintf(w, "upscaler = scale80\r\ndynamic_resolution = on\r\nsharpness = 40\r\nresolution_scale = screen\r\nframe_generation = off\r\n");
                f = fopen(ip, "wb"); if (f) { fwrite(o, 1, (size_t)(w - o), f); fclose(f); }
                free(b); free(o);
                printf("ios: graphics.ini: back to upscaler = scale80, dynamic_resolution = on, sharpness = 40 (once)\n");
            }
            m = fopen(mp, "w"); if (m) fclose(m);
        }
    }
    setenv("WT_VK_PREP_WORKERS", "2", 0);
    setenv("WT_VK_WORKERS", "4", 0);
    setenv("WT_VK_CLOUD_SCALE", "1.0", 0);   /* the clouds' volumetric pass (tessellated) at its 520x360 as on the console, not 4 x (2.77 x the scene's 1.47) */
    setenv("WT_VK_PASSWHY", "1", 0);        /* where the passes end (the scene pass is begun 6 times a frame in fights), in the report written when the app leaves the screen */
    setenv("WT_VK_GPUTIME", "1", 0);         /* GPU time per frame and per pass, in the report written when the app leaves the screen */
    setenv("WT_PACESTAT", "1", 0);          /* every 600 frames in the log: how many refreshes each frame was on the screen */
    setenv("WT_VK_PASSTIME", "1", 0);       /* pipelines of a new area: 191 draws left out for half a second with 3 (A20 Pro: 6 cores) */
    {   CGRect nb = UIScreen.mainScreen.nativeBounds;     /* pixels, portrait */
        int w = (int)nb.size.width, h = (int)nb.size.height;
        if (w < h) { int t = w; w = h; h = t; }
        char v[16];
        snprintf(v, sizeof v, "%d", w); setenv("WT_SCREEN_W", v, 0);
        snprintf(v, sizeof v, "%d", h); setenv("WT_SCREEN_H", v, 0);
        printf("ios: screen %dx%d pixels\n", w, h);
    }
    read_env_txt();
    @autoreleasepool {                                  /* the app's data mods (the PC settings rows' text: build_ios.py) to Documents/mods */
        NSFileManager *fm = NSFileManager.defaultManager;
        NSString *from = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"mods"];
        NSString *to = [[NSString stringWithUTF8String:g_docs] stringByAppendingPathComponent:@"mods"];
        [fm createDirectoryAtPath:to withIntermediateDirectories:YES attributes:nil error:nil];
        for (NSString *m in [fm contentsOfDirectoryAtPath:from error:nil] ?: @[]) {
            NSString *dst = [to stringByAppendingPathComponent:m];
            [fm removeItemAtPath:dst error:nil];
            if ([fm copyItemAtPath:[from stringByAppendingPathComponent:m] toPath:dst error:nil]) printf("ios: mods/%s from the app\n", m.UTF8String);
        }
    }
    {   char run[1200];
        snprintf(run, sizeof run, "%s/build/run", g_docs);
        if (chdir(run)) printf("ios: cannot enter %s\n", run);
    }
    UIApplication.sharedApplication.idleTimerDisabled = YES;

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_IOS_HIDE_HOME_INDICATOR, "2");   /* dimmed: a first swipe shows it, a second leaves */
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");        /* the touches are the touch controls, not a mouse */
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "0");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) { printf("ios: SDL cannot start: %s\n", SDL_GetError()); return 1; }
    /* the game's window, made here so the files can be asked for in it; display.c takes it over ("witchtime.window") */
    g_win = SDL_CreateWindow("Witch Time", 0, 0, SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_BORDERLESS | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!g_win) { printf("ios: no window: %s\n", SDL_GetError()); return 1; }
    SDL_SetPointerProperty(SDL_GetGlobalProperties(), "witchtime.window", g_win);
    observe_app();
    wait_for_files();
    printf("ios: the game starts (%s)\n", g_elf);
    fflush(stdout);
    char *args[] = {g_exe, g_elf, NULL};
    return wt_host_main(2, args);
}

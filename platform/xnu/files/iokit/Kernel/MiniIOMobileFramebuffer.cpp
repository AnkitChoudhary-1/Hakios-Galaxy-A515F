/*
 * MiniIOMobileFramebuffer: a stand-in for Apple's display driver family, as seen by
 * IOMobileFramebuffer.framework (and through it by CoreAnimation's window server).
 *
 * The display is the framebuffer the boot loader left us (the one the kernel's text console
 * draws on). There is no hardware behind it that we drive: a "swap" copies the pixels of the
 * surfaces of its layers into that memory, and "vsync" is a timer.
 *
 * The protocol (selectors and the layout of the swap request) was worked out from the
 * user-space side of Darwin userland 16.5. Everything not implemented is logged once.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/thread_call.h>
#include <sys/sysctl.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/processor.h>
/* Internal scheduler primitive is omitted from IOKit export headers. */
extern "C" processor_t thread_bind(processor_t processor);
extern "C" int cpu_number(void);
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/proc.h>

extern "C" {
#include <console/video_console.h>
extern struct vc_info vinfo;            /* the boot framebuffer, as the text console knows it */
}

#include <IOKit/IOBufferMemoryDescriptor.h>

#include "MiniIOSurface.h"

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);

/* IOConnectCallMethod selectors of the framebuffer user client (Darwin userland 16.5) */
enum {
	kFBMethodGetLayerDefaultSurface = 3,
	kFBMethodSwapBegin              = 4,
	kFBMethodSwapEnd                = 5,
	kFBMethodSwapWait               = 6,
	kFBMethodGetID                  = 7,
	kFBMethodGetDisplaySize         = 8,
	kFBMethodRequestPowerChange     = 12,
	kFBMethodSwapSignal             = 20,
	kFBMethodGetDigitalOutState     = 25,
	kFBMethodGetDotPitch            = 28,
	kFBMethodGetDisplayArea         = 29,
	kFBMethodSwapCancel             = 52,
	kFBMethodGetColorRemapMode      = 57,
	kFBMethodNotifications          = 72,
	kFBMethodChangeFrameInfo        = 73,
	kFBMethodSupportedFrameInfo     = 74,
	kFBMethodGetCurrentAbsoluteTime = 77,
	kFBMethodGetBlock               = 79,
	kFBMethodSwapCancelAll          = 81,
	kFBMethodGetProtectionOptions   = 82,
};

/* The swap request (IOMobileFramebufferSwapEnd): 0x46c bytes, of which we read these. */
#define SWAP_SIZE               0x46c
#define SWAP_ID                 0x50
#define SWAP_SURFACE(layer)     (0x54 + 4 * (layer))    /* surface number, 0 = none */
#define SWAP_SOURCE(layer)      (0x64 + 16 * (layer))   /* x, y, width, height in the surface */
#define SWAP_ENABLED(layer)     (0xa4 + 4 * (layer))
#define SWAP_DEST(layer)        (0xc4 + 16 * (layer))   /* x, y, width, height on the display */
#define SWAP_LAYERS_SET         0x104                   /* bit per layer given in this swap */
#define SWAP_LAYERS_CLEARED     0x108
#define SWAP_LAYERS             4

#define kFBNotifyVSync          5
#define kFBNotifyTypes          8
#define kFBRefreshHz            60                      /* unless boot-arg fb_hz says otherwise */

#define FRAME_TIMES             64                      /* milliseconds told apart between two frames */
#define FRAME_PAUSE             90                      /* from so many on, nothing was moving: not a slow frame */
#define SWAP_GPU_MS             500                     /* a frame the GPU has not drawn by then is shown as it is */
#define SWAP_HELD_MS            700                     /* a swap that cannot be taken by then is not shown at all */

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint64_t gFBLogged[2];           /* selectors already reported */
static uint8_t  gFBCalls[128];          /* how many calls of each selector were traced */

/*
 * The display user space is told about. The system carries the identity of the iPhone X
 * (see the loader), and Darwin knows what screen that phone has: with any other size
 * MobileGestalt reports an unknown screen class and the user interface has no layout for it.
 * So the display is always the iPhone's, and a swap scales the picture to the panel that is
 * really there (in QEMU the loader makes the panel exactly this size and nothing is scaled).
 * Boot-args fbwidth= and fbheight= change the size reported.
 */
#define kFBDefaultWidth         1125
#define kFBDefaultHeight        2436
#define kFBDotsPerInch          458

static TUNABLE(uint32_t, gFBWidth, "fbwidth", kFBDefaultWidth);
static TUNABLE(uint32_t, gFBHeight, "fbheight", kFBDefaultHeight);
/*
 * Boot-arg fbscale=2: the same 375 x 812 points drawn at two pixels a point instead of three.
 * Everything that is drawn is drawn by the processor, and this is 2.25 times fewer pixels to
 * draw; the picture is then enlarged to the panel and is that much less sharp.
 */
#define kFBPointsWide           375
#define kFBPointsHigh           812
#define kFBDefaultScale         3
static TUNABLE(uint32_t, gFBScale, "fbscale", 0);
/*
 * Boot-arg fbsubtype=N with fbscale and fbwidth/fbheight: a screen of another iPhone's class -- its pixels (fbwidth x
 * fbheight, as given, not 375 x 812 points at fbscale), its scale and its artwork-device-subtype (the device tree's
 * /product, what MobileGestalt's screen class, corner radius and artwork come from). UIKit picks the status bar's look
 * by width, scale and corner radius together and has none for the iPhone X's 375 points at 2 ("No status bar visual
 * provider ... rdar://45025538", a red bar), and PosterBoard drew no wallpaper there (2 November). fbwidth=828
 * fbheight=1792 fbscale=2 fbsubtype=1792 is the iPhone XR's: 1.85 times fewer pixels than this one's to draw.
 */
static TUNABLE(uint32_t, gFBSubtype, "fbsubtype", 0);
/* Boot-arg fbtrace=N: log the first N calls of every selector (default 3). */
static TUNABLE(uint32_t, gFBTrace, "fbtrace", 3);

/*
 * A recording of the screen, for a machine one cannot look at while it runs (the phone is
 * reached only through the boot loader, before and after the kernel).
 * Boot-args rec_secs=N [rec_start=S] [rec_mb=M]: from S seconds after the first frame, for N
 * seconds, every frame that is shown is also kept -- one pixel of every REC_STEP in each
 * direction, three bytes a pixel -- in a piece of memory of M megabytes (default 480, which
 * is 520 frames) that is left in place when the kernel returns to the loader. The loader
 * hands it to the host ("xl recording"), where tools/recording.py makes a video of it.
 *
 *   struct rec_header, then per frame: struct rec_frame, width * height pixels (R, G, B)
 *
 * Boot-arg rec_ring=1: when the memory is full the recording does not stop but goes on over its
 * oldest frames, so that what it holds at the end is the last of the run: for something that
 * happens once in a long session, the run is ended right after it (five fingers) and the frames
 * before it are there. The header ("RWREC003") says where the oldest frame is (frames are all
 * the same size, one after the other) and when the recording began, in the kernel's time, for the
 * frames to be matched with what the window server's per-frame lines (glframes=1,
 * userland/src/eagl.c) say. rec_step=N (2 to 8, default 3) keeps one pixel of every N instead of 3:
 * N = 4 holds 1.8 times as many frames, 6 four times. The memory is taken from the system's for the
 * whole run: 640 MB of it under a long session of applications had Darwin killing processes for
 * memory, SpringBoard and the window server among them (two respring in one run); 256 did not.
 */
static TUNABLE(uint32_t, gRecSeconds, "rec_secs", 0);
static TUNABLE(uint32_t, gRecStart, "rec_start", 0);
static TUNABLE(uint32_t, gRecMegabytes, "rec_mb", 480);
static TUNABLE(uint32_t, gRecRing, "rec_ring", 0);
static TUNABLE(uint32_t, gRecStep, "rec_step", 3);
static TUNABLE(uint32_t, gDiff, "fb_diff", 0);
/*
 * Boot-arg fb_filter=0: the picture is scaled to the panel nearest neighbour, as it once was. The
 * iPhone's 1125 x 2436 on this panel's 1080 x 2400 is 45 columns and 36 rows fewer: nearest
 * neighbour leaves out every 25th column and every 67th row, and where one of them goes through a
 * letter or a slanting line, that is a step in it or a stroke a pixel thinner -- text and lines a
 * little crooked, here and there and never in the same places twice. By default every pixel of the
 * panel is worked out from the four of the picture around where it falls (bilinear).
 */
static TUNABLE(uint32_t, gFilter, "fb_filter", 2);
/*
 * fb_filter=2 (the default): nearest neighbour while frames come, bilinear once they stop. Bilinear costs: a frame
 * took 3.6 ms to scale onto the panel as a rule and 11 ms for one in ten, at any priority (fb_pri), against 1.7 and
 * 4.3 by nearest neighbour (touch_lat=1, 30 October) -- and at 120 Hz a refresh is 8.3 ms. What nearest neighbour
 * gets wrong (a column in 25 and a row in 67 left out) does not show while the picture moves; so a frame drawn so is
 * drawn again, filtered, when no other has come for SETTLE_MS: what stands still on the screen is the bilinear one.
 *
 * Frames that come slowly are filtered at once. The home screen's clock asks for 10 frames a second, and each was drawn
 * by nearest neighbour and 40 ms later by bilinear: 51 frames and 51 drawn again in 5 seconds, every edge of a still screen
 * moving back and forth (4 November, "the screen jerks all the time"). Nearest neighbour is for FAST_FRAMES in a row and on.
 */
#define SETTLE_MS       40
#define FAST_FRAMES     2
static TUNABLE(uint32_t, gRefreshHz, "fb_hz", kFBRefreshHz);
/*
 * Boot-arg fb_ca_hz=N: the refresh rate told to CoreAnimation (IOMFBDisplayRefresh) when it is not to be fb_hz's. On
 * this system CoreAnimation draws at half the rate it is told unless something asks it for more: told 120 it gave 60
 * (tools/frames.py: frames every 16.7 ms, with or without CADisableMinimumFrameDurationOnPhone, CA_FORCE_120HZ and
 * CA_ENABLE_HIGH_FRAME_RATE_RESTRICTION=0, 30 October). The refreshes themselves still come at fb_hz.
 */
static TUNABLE(uint32_t, gCARefreshHz, "fb_ca_hz", 0);
static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 1);
/*
 * Boot-arg fb_threads=N (1 to 8): so many processors scale a frame onto the panel together (see
 * drawRows()). Three by default: a frame is in the panel's memory 3 ms after its turn instead of 9
 * to 10 (the phone, 15 October; fb_threads=1 is how it was).
 */
static TUNABLE(uint32_t, gThreads, "fb_threads", 3);
/*
 * (On the Galaxy A51, Exynos 9611, one: the boot loader's framebuffer is write-combined memory, and three processors
 * writing it at once got some 100 MB/s between them -- a panel row 44 us -- where one alone gets 1.3 GB/s and more, a row
 * 3.4 us; a frame took 38 ms in three shares and takes 13 in one. Reading the surfaces was never the trouble. Found row by
 * row with the probes of 16 November; devices/a51/configs/a51.config sets CONFIG_FB_THREADS=1.)
 */
/*
 * Boot-arg fb_pri=N: the scheduling priority of the threads that put frames on the panel (the presenter and its
 * helpers); 0 is the kernel's default for its threads. By default 92 (BASEPRI_PREEMPT): at the kernel's they lost the
 * processors to the window server's own real-time threads under load, and a frame took 3.6 ms to put on the panel
 * as a rule but 10.9 for one in ten (touch_lat=1, 30 October), more than the whole of a refresh at 120 Hz.
 */
static TUNABLE(uint32_t, gThreadPriority, "fb_pri", 92);
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void * parameter, integer_t priority,
    thread_t * new_thread);
/* a thread of the panel's, at fb_pri */
static kern_return_t
panel_thread_start(thread_continue_t continuation, void * parameter, thread_t * thread)
{
	if (gThreadPriority >= 1 && gThreadPriority <= 95) {
		return kernel_thread_start_priority(continuation, parameter, (integer_t) gThreadPriority, thread);
	}
	return kernel_thread_start(continuation, parameter, thread);
}
/* kern.hakios.fb_surface: the IOSurface on the panel, for a picture of what is there (SpringBoard's wallpaper_freeze=1) */
SYSCTL_DECL(_kern_hakios);
static uint32_t gShownSurface;
SYSCTL_UINT(_kern_hakios, OID_AUTO, fb_surface, CTLFLAG_RD | CTLFLAG_LOCKED, &gShownSurface, 0, "the IOSurface last put on the panel");

/* Lifetime counters. Reading a report must never stall the presenter or touch MMIO. */
static uint32_t gPresentBuffers, gPresentFrames, gPresentCpuLayers, gPresentTimeouts, gActiveChanges;
static uint64_t gPresentBlitUs, gFrameIntervalUs;
static uint32_t gActiveIntervals, gOver20ms;
static uint32_t gDeconDoubleActive, gDeconTrigActive, gDeconSwaps, gDeconReplaced, gDeconLate, gDeconShown;
static uint32_t gDeconActiveAddr, gDeconRequestedAddr, gDeconPhysAddrs[3];
static uint32_t gFBLogicalW, gFBLogicalH, gFBPanelW, gFBPanelH, gFBScaleReported, gFBRowBytesReported;
static char gDeconSetupNote[200];
static uint32_t gPanelSids[3], gPanelCount, gPanelW, gPanelH, gPanelPhys[3], gPanelZeroCpuSwaps;
static vm_offset_t gPanelIdma;
static uint32_t gPanelReadyOrig, gPanelReadyTarget;
static uint32_t gEnableGpuDirect = 0;
SYSCTL_UINT(_kern_hakios, OID_AUTO, fb_gpu_direct, CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &gEnableGpuDirect, 0, "enable zero-CPU GPU direct panel scanout");
static uint32_t gPanelLastPicked;
static int
fb_present SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[800];
	snprintf(text, sizeof(text),
	    "scanout_buffers=%u submitted_frames=%u sampled_active_changes=%u cpu_layers=%u "
	    "cpu_present_us_total=%llu fence_timeout_drops=%u active_intervals=%u active_interval_us_total=%llu over_20ms=%u "
	    "decon_double=%u decon_trig=%u shown_idx=%u swaps=%u replaced=%u late=%u gpu_direct=%u "
	    "phys=%#x,%#x,%#x active=%#x requested=%#x logical=%ux%u panel=%ux%u scale=%u rowbytes=%u note=\"%s\"",
	    __atomic_load_n(&gPresentBuffers, __ATOMIC_RELAXED), __atomic_load_n(&gPresentFrames, __ATOMIC_RELAXED),
	    __atomic_load_n(&gActiveChanges, __ATOMIC_RELAXED), __atomic_load_n(&gPresentCpuLayers, __ATOMIC_RELAXED),
	    __atomic_load_n(&gPresentBlitUs, __ATOMIC_RELAXED), __atomic_load_n(&gPresentTimeouts, __ATOMIC_RELAXED),
	    __atomic_load_n(&gActiveIntervals, __ATOMIC_RELAXED), __atomic_load_n(&gFrameIntervalUs, __ATOMIC_RELAXED),
	    __atomic_load_n(&gOver20ms, __ATOMIC_RELAXED),
	    __atomic_load_n(&gDeconDoubleActive, __ATOMIC_RELAXED), __atomic_load_n(&gDeconTrigActive, __ATOMIC_RELAXED),
	    __atomic_load_n(&gDeconShown, __ATOMIC_RELAXED), __atomic_load_n(&gDeconSwaps, __ATOMIC_RELAXED),
	    __atomic_load_n(&gDeconReplaced, __ATOMIC_RELAXED), __atomic_load_n(&gDeconLate, __ATOMIC_RELAXED),
	    __atomic_load_n(&gPanelZeroCpuSwaps, __ATOMIC_RELAXED),
	    __atomic_load_n(&gDeconPhysAddrs[0], __ATOMIC_RELAXED), __atomic_load_n(&gDeconPhysAddrs[1], __ATOMIC_RELAXED),
	    __atomic_load_n(&gDeconPhysAddrs[2], __ATOMIC_RELAXED), __atomic_load_n(&gDeconActiveAddr, __ATOMIC_RELAXED),
	    __atomic_load_n(&gDeconRequestedAddr, __ATOMIC_RELAXED),
	    __atomic_load_n(&gFBLogicalW, __ATOMIC_RELAXED), __atomic_load_n(&gFBLogicalH, __ATOMIC_RELAXED),
	    __atomic_load_n(&gFBPanelW, __ATOMIC_RELAXED), __atomic_load_n(&gFBPanelH, __ATOMIC_RELAXED),
	    __atomic_load_n(&gFBScaleReported, __ATOMIC_RELAXED), __atomic_load_n(&gFBRowBytesReported, __ATOMIC_RELAXED),
	    gDeconSetupNote[0] ? gDeconSetupNote : "none");
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_present, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
    0, 0, fb_present, "A", "Framebuffer presentation counters (active intervals up to 100 ms)");

static int
fb_panel_surfs SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[96];
	snprintf(text, sizeof(text), "%u %u %u %u %u %u",
	    __atomic_load_n(&gPanelCount, __ATOMIC_RELAXED),
	    __atomic_load_n(&gPanelW, __ATOMIC_RELAXED),
	    __atomic_load_n(&gPanelH, __ATOMIC_RELAXED),
	    __atomic_load_n(&gPanelSids[0], __ATOMIC_RELAXED),
	    __atomic_load_n(&gPanelSids[1], __ATOMIC_RELAXED),
	    __atomic_load_n(&gPanelSids[2], __ATOMIC_RELAXED));
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_panel_surfs, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, fb_panel_surfs, "A", "DECON physical panel IOSurface IDs");

static int
fb_panel_next SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	static uint32_t gPanelRR;
	uint32_t count = __atomic_load_n(&gPanelCount, __ATOMIC_RELAXED);
	uint32_t idx = count ? (__atomic_fetch_add(&gPanelRR, 1u, __ATOMIC_RELAXED) % count) : 0;
	if (count >= 2 && gPanelIdma != 0) {
		uint32_t active = *(volatile uint32_t *)(gPanelIdma + 0x840);
		uint32_t requested = *(volatile uint32_t *)(gPanelIdma + 0x40);
		uint32_t last = __atomic_load_n(&gPanelLastPicked, __ATOMIC_RELAXED);
		for (uint32_t tries = 0; tries < count &&
		    (gPanelPhys[idx] == active || gPanelPhys[idx] == requested || (count >= 3 && idx == last)); tries++) {
			idx = (idx + 1) % count;
		}
		__atomic_store_n(&gPanelLastPicked, idx, __ATOMIC_RELAXED);
	}
	return sysctl_handle_int(oidp, &idx, 0, req);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_panel_next, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, fb_panel_next, "I", "Free DECON panel buffer index");

static int
fb_panel_ready SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	uint32_t pair[2] = { 0, 0 };
	if (req->newptr == USER_ADDR_NULL || req->newlen != sizeof(pair)) {
		return EINVAL;
	}
	int error = SYSCTL_IN(req, pair, sizeof(pair));
	if (error == 0) {
		__atomic_store_n(&gPanelReadyTarget, pair[1], __ATOMIC_RELAXED);
		__atomic_store_n(&gPanelReadyOrig, pair[0], __ATOMIC_RELEASE);
	}
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_panel_ready, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, fb_panel_ready, "-", "Register GPU-blitted panel IOSurface for next swap");

/* Apply software brightness to the final pixels when the platform has no panel brightness driver. */
static TUNABLE(uint32_t, gFBDim, "fb_dim", 0);
static uint32_t gFBGain = 256;

static int
fb_brightness SYSCTL_HANDLER_ARGS
{
	int gain = (int)__atomic_load_n(&gFBGain, __ATOMIC_RELAXED);
	if (req->newptr != USER_ADDR_NULL) {
		char caller[32] = {};

		proc_name(proc_selfpid(), caller, sizeof(caller));
		if (!gFBDim || strcmp(caller, "SpringBoard") != 0) {
			return EPERM;
		}
	}
	int error = sysctl_handle_int(oidp, &gain, 0, req);
	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		if (gain < 13 || gain > 256) {
			return EINVAL;
		}
		__atomic_store_n(&gFBGain, (uint32_t)gain, __ATOMIC_RELAXED);
	}
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_brightness, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, fb_brightness, "I", "software brightness gain out of 256");

#define SWAP_QUEUE              2                       /* frames that may wait for the panel at most (fb_queue) */
static TUNABLE(uint32_t, gQueue, "fb_queue", 2);
static inline unsigned
swapQueue(void)
{
	return gQueue >= 1 && gQueue <= SWAP_QUEUE ? gQueue : 1;
}
/*
 * Boot-arg touch_lat=1: a line for every swap handed over ("tl: s ID at US") and for every frame
 * put on the panel ("tl: v ID ready US shown US done US": the GPU done with it, its beat come, the
 * pixels in the panel's memory), in microseconds of mach_absolute_time, for measuring how long a
 * touch takes to show (tools/latency.py; the touch's own lines: drivers/input/hakios.input.c).
 */
static TUNABLE(uint32_t, gTouchLat, "touch_lat", 0);

static inline uint64_t
micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

/*
 * Boot-arg fb_measure=1: how often the panel is really refreshed. The boot loader leaves the display controller running
 * and this driver only writes into the memory it scans, so fb_hz says how often frames are made, not how often the
 * panel shows one. The frame counter of the controller's DSI interface (SM7325's DPU: INTF_1 at 0x0ae36000,
 * INTF_FRAME_COUNT at 0xac, as Linux's catalogue for sc7280 has them) is read twice, a second apart, and the
 * difference printed. Reads only, once, a minute after the driver starts (what the kernel says in its first minute
 * does not come back with the phone's log), in a thread of its own; off by default.
 */
static TUNABLE(uint32_t, gMeasure, "fb_measure", 0);
#define DPU_SC7280_INTF1        0x0ae36000UL            /* SM7325 (sc7280): INTF_1, what the panel of redwood is on */
#define INTF_TIMING_ENGINE_EN   0x000
#define INTF_FRAME_COUNT        0x0ac
#define INTF_LINE_COUNT         0x0b0                   /* the line the interface is scanning (Linux's dpu_hw_intf.c) */
/*
 * Boot-arg fb_beam=0: frames written to the panel's memory whenever their beat comes, as before. The panel reads the
 * very memory this driver writes (one buffer, and it takes the scan 8.3 ms to read it, this driver 3 to write it): a
 * frame written across the line being read came out torn, a piece of the last frame and a piece of this one, moving
 * bands with doubled icons and text wherever something moved (3 November, seen on the phone and in screenshots).
 * Now each thread's share of the rows waits for the scan to have passed it and is written behind the line being read,
 * in time for the next scan to read all of the new frame: that scan shows the whole frame, nothing is ever read half
 * written. The line comes from the interface's own counter; reads only. It is looked at a minute after the driver
 * starts, with fb_measure's reads, and if it does not count as a line counter should, frames stay on their beat.
 */
static TUNABLE(uint32_t, gBeam, "fb_beam", 1);
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);

static inline uint32_t refreshHz(void);

/*
 * Boot-arg fb_intf=PHYSICAL: the registers of the display interface the panel is on, for a port. Without it the SoC the kernel
 * was configured for says (hakios_kver, CONFIG_SOC): SM7325's address read on another SoC is somebody else's registers, or an
 * abort a minute after boot, so on a SoC not known here nothing is read and frames stay on their beat.
 */
static TUNABLE(uint64_t, gIntfPhysical, "fb_intf", 0);

static vm_offset_t
panelInterface(void)
{
	char version[128] = "";
	uint64_t physical = gIntfPhysical;

	if (physical == 0 && PE_parse_boot_argn("hakios_kver", version, sizeof(version)) && strnstr(version, "-sc7280-", sizeof(version)) != NULL) {
		physical = DPU_SC7280_INTF1;
	}
	return physical != 0 ? ml_io_map((vm_offset_t) (physical & ~0x3fffULL), 0x4000) + (vm_offset_t) (physical & 0x3fffULL) : 0;
}

static void
measurePanel(__unused void * arg, __unused wait_result_t wr)
{
	vm_offset_t intf;
	uint32_t on, first, second;

	IOSleep(60000);
	intf = panelInterface();
	if (intf == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_measure: no display interface known for this SoC (fb_intf=)\n");
		return;
	}
	on = *(volatile uint32_t *)(intf + INTF_TIMING_ENGINE_EN);
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	IOSleep(1000);
	second = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	IOLog("MiniIOMobileFramebuffer: the panel: DSI interface's timing engine %s, %u refreshes in one second "
	    "(frames are made at %u a second: fb_hz)\n", (on & 1) ? "on" : "OFF", second - first, refreshHz());
}

/*
 * Boot-arg fb_bench=1: how fast the framebuffer's memory is to read and to write, against ordinary memory, once, 100 s
 * after the driver starts (the panel's picture is read out and written back as it was: nothing changes on the screen).
 */
static TUNABLE(uint32_t, gBench, "fb_bench", 0);
/* Boot-args fb_decon=PHYSICAL and fb_decon_trig=1: the Exynos display controller and its trigger (see deconBefore()). */
static TUNABLE(uint64_t, gDeconPhysical, "fb_decon", 0);
static TUNABLE(uint32_t, gDeconProbe, "fb_decon_probe", 0);
static TUNABLE(uint32_t, gDeconTrig, "fb_decon_trig", 0);
/* Boot-arg fb_decon_double=1: two framebuffers, DECON shown one while the other is written (see deconDoubleSetup()). */
static TUNABLE(uint32_t, gDeconDouble, "fb_decon_double", 0);
static TUNABLE(uint64_t, gDeconSecond, "fb_decon_second", 0);   /* the second buffer's physical address, if the firmware keeps one */
static TUNABLE(uint64_t, gDeconThird, "fb_decon_third", 0);     /* ... and a third's (with fb_decon_second) */
static TUNABLE(uint32_t, gDeconSwitchIdle, "fb_decon_switch_idle", 0);  /* a test: hand a frame over only between transfers */
static TUNABLE(uint32_t, gScaler, "fb_scaler", 0);
static TUNABLE(uint32_t, gBL, "fb_bl", 0);
static TUNABLE(uint32_t, gBLCurve, "fb_bl_curve", 1);
#define DSIM0_PHYS              0x148E0000ULL
#define DSIM_PKTHDR             0x0058
#define DSIM_PAYLOAD            0x005C
#define DSIM_FIFOCTRL           0x0068
#define  DSIM_FIFO_PL_FULL      (1u << 9)
#define  DSIM_FIFO_PH_EMPTY     (1u << 10)
#define  DSIM_FIFO_PH_FULL      (1u << 11)
#define DSI_DCS_SHORT_WRITE_1   0x15
#define DSI_DCS_LONG_WRITE      0x39
#define kBacklightMax           65536
#define kPanelMaxNits           420
static vm_offset_t deconRegisters(void);

static uint64_t
benchMicros(uint64_t since)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - since, &ns);
	return ns / 1000;
}

static void benchDrawShown(MiniIOSurface * s);  /* (after the class: drawRows alone) */

static void
benchMemory(__unused void * arg, __unused wait_result_t wr)
{
	size_t bytes;
	uint8_t * a, * b;
	uint64_t t, read_us, write_us, copy_us, set_us;

	IOSleep(100000);                        /* (the phone's log keeps only its last minutes) */
	bytes = (size_t) vinfo.v_height * vinfo.v_rowbytes;
	a = (uint8_t *) IOMallocData(bytes);
	b = (uint8_t *) IOMallocData(bytes);
	if (a == NULL || b == NULL || vinfo.v_baseaddr == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_bench: no memory\n");
		return;
	}
	memset(b, 1, bytes);                    /* (the pages there before the timing) */
	t = mach_absolute_time();
	memcpy(a, (const void *) vinfo.v_baseaddr, bytes);
	read_us = benchMicros(t);
	t = mach_absolute_time();
	memcpy((void *) vinfo.v_baseaddr, a, bytes);
	write_us = benchMicros(t);
	t = mach_absolute_time();
	memcpy(b, a, bytes);
	copy_us = benchMicros(t);
	t = mach_absolute_time();
	for (size_t i = 0; i < bytes; i += 4) {     /* a word at a time, as drawRows writes */
		*(volatile uint32_t *)(vinfo.v_baseaddr + i) = *(const uint32_t *)(a + i);
	}
	set_us = benchMicros(t);
	IOLog("MiniIOMobileFramebuffer: fb_bench: %zu bytes: reading the framebuffer %llu us (%llu MB/s), writing it %llu us "
	    "(%llu MB/s), a word at a time %llu us (%llu MB/s); ordinary memory to memory %llu us (%llu MB/s)\n", bytes, read_us,
	    read_us ? bytes / read_us : 0, write_us, write_us ? bytes / write_us : 0, set_us, set_us ? bytes / set_us : 0, copy_us,
	    copy_us ? bytes / copy_us : 0);
	/* ... and the surface on the screen, which is what each frame is read from */
	MiniIOSurface * shown = gShownSurface != 0 ? MiniIOSurfaceCopy(gShownSurface) : NULL;
	if (shown != NULL) {
		size_t length = shown->info.allocSize < bytes ? shown->info.allocSize : bytes;
		t = mach_absolute_time();
		memcpy(a, shown->pixels(), length);
		read_us = benchMicros(t);
		IOLog("MiniIOMobileFramebuffer: fb_bench: the surface on the screen (%u, %ux%u, %s): %zu bytes read in %llu us (%llu MB/s)\n",
		    gShownSurface, shown->info.width, shown->info.height,
		    shown->client != NULL ? "around a program's own memory" : "the kernel's memory", length, read_us,
		    read_us ? length / read_us : 0);
		benchDrawShown(shown);
		benchDrawShown(shown);                  /* (twice: the second with the caches warm) */
		MiniIOSurfaceDrop(shown);
	}
	IOFreeData(a, bytes);
	IOFreeData(b, bytes);
}

static inline uint32_t
refreshHz(void)
{
	return gRefreshHz >= 1 && gRefreshHz <= 240 ? gRefreshHz : kFBRefreshHz;
}
static inline uint32_t
recStep(void)
{
	return gRecStep >= 2 && gRecStep <= 8 ? gRecStep : 3;
}
#define REC_STEP        recStep()

struct rec_header {
	char     magic[8];              /* "RWREC003" */
	uint32_t width, height;
	uint32_t frames;
	uint32_t oldest;                /* the place of the oldest frame (rec_ring; 0 until the memory has once been full) */
	uint64_t began;                 /* when the first frame was recorded, in nanoseconds of the kernel's time */
};
struct rec_frame {
	uint64_t nanoseconds;           /* since the first frame of the recording */
};

extern "C" uint64_t loader_recording[3];        /* { physical address, bytes, kernel address }: osfmk/arm64/loader_return.c */

static uint32_t
swapWord(const uint8_t * swap, unsigned offset)
{
	uint32_t value;

	memcpy(&value, swap + offset, sizeof(value));
	return value;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct RowJob;

class IOMobileFramebuffer : public IOService
{
	OSDeclareDefaultStructors(IOMobileFramebuffer);

public:
	IOLock *        fLock;
	uint8_t *       fBase;                  /* the boot framebuffer: the panel */
	uint32_t        fPanelWidth, fPanelHeight, fRowBytes;
	uint32_t        fWidth, fHeight;        /* the display as user space sees it */
	MiniIOSurface * fDefaultSurface;
	uint32_t        fSwapID;
	uint32_t        fSwapsShown;
	uint32_t        fLayersShown;           /* which layers the last swap had a surface in */
	bool            fGraphics;              /* the text console has been told to stop */
	/*
	 * A frame goes to the panel when the GPU is done with it: a thread of ours waits for that
	 * and copies it there, and whoever made the frame is back at the next one meanwhile. One
	 * frame waits at a time: the swap after it is held, in SwapEnd, until this one is being
	 * copied to the panel. Whoever draws is so at most two frames ahead of the panel, and
	 * needs a third surface to be that: CoreAnimation makes itself a new one for every frame.
	 * By default two frames may wait (boot-arg fb_queue=1: one, as before): CoreAnimation draws on a
	 * clock of its own, and a SwapEnd held past its next tick makes that tick late, the clock going
	 * on from there (rc.jobs.fps: 28% of the frames over 16.7 ms with two, 33% with one).
	 */
	IOLock *        fSwapLock;              /* around the next five */
	uint8_t         fSwap[SWAP_QUEUE][SWAP_SIZE];   /* the swaps on their way to the panel (fb_queue), from fSwapFirst on */
	MiniIOSurface * fSwapSurfaces[SWAP_QUEUE][SWAP_LAYERS]; /* ... their surfaces, held from SwapEnd on: their maker may let go of them */
	unsigned        fSwapFirst, fSwapsWaiting;
	/*
	 * ... and not whenever the GPU happens to be done, but on a beat of the refresh rate
	 * (boot-arg fb_beat=0: at once): frames then follow each other at an even pace whatever
	 * each took to draw, as long as there is one for every beat. The beat is this driver's own.
	 * (CoreAnimation does not go by the refresh notifications of this driver -- it never asks
	 * for them -- but by a clock of its own at the rate it reads here; and where the panel's
	 * scan is nobody can read: the display block's register clock is off.) It starts with a
	 * frame that comes later than a beat and a half after the one before -- the first after a
	 * pause, or every one of a renderer that does not keep up, the software one: such a frame
	 * is shown at once, a beat would only make it later still -- and gives way by an eighth of
	 * what a frame is early or late, so that frames are ready some six milliseconds before
	 * their beat: neither a slow one nor a quick one then lands on the wrong side of it.
	 */
	uint64_t        fBeat;                  /* the beat the last frame was shown on */
	vm_offset_t     fBeamIntf;              /* fb_beam: the DSI interface's registers, once they were seen to count */
	uint32_t        fBeamLines;             /* ... lines of a scan, blanking included */
	uint64_t        fBeamPeriod;            /* ... how long a scan takes */
	uint64_t        fBeamScan;              /* ... when the scan that shows the frame being written begins */
	uint64_t        fBeamShare;             /* ... how long a thread's share of the rows takes to write */
	uint32_t        fStatScans, fStatScansMissed;   /* ... frames in time for the next scan, and those that were not */
	/* ... for each thread's share of the rows: how many, their time, begun after the scan reached them or not done before it left them, and done after it reached them */
	uint64_t        fStatShareTime[8];
	uint32_t        fStatShares[8], fStatShareTorn[8], fStatShareClose[8];
	uint32_t        fStatShareCpu[8];               /* the processor a share last ran on */
	uint32_t        fStatLayers, fStatScaled, fStatFiltered, fStatUnscaled;
	uint64_t        fStatRecord;                    /* time in record() */
	uint64_t        fStatRowGap;                    /* the longest one row took (absolute time) */
	uint32_t        fStatRowsSlow, fStatRows;       /* rows that took over 1 ms, of all */
	uint32_t        fStatClientLayers;              /* layers whose surface is around a program's own memory */
	uint32_t        fStatPartial, fStatPartialRecent;       /* layers that did not cover the panel: all, lately */
	uint32_t        fStatSettleReused;      /* ... frames not drawn again filtered: the GPU had their surface for the next frame */
	uint64_t        fReady;                 /* when the last frame was ready to be shown */
	uint32_t        fStatOnBeat;            /* frames that waited for a refresh, and for how long together */
	uint32_t        fStatSettled;           /* frames drawn again, filtered, once they stood still (fb_filter=2) */
	uint32_t        fStatSame, fStatSampled;        /* frames whose picture was the one before's (1024 pixels compared), of all */
	uint32_t        fSameRun, fSameRunWorst;        /* ... the most of them in a row */
	uint64_t        fLastPicture;                   /* ... what the last one's pixels added up to */
	uint64_t        fStatBeatWait;
	uint32_t        fStatSurfaces[8];       /* the first different surfaces the bottom layer was given */
	uint32_t        fStatHeld, fStatLost;   /* swaps that waited for the one before; that gave up waiting */
	uint64_t        fSwapTime;              /* when the last swap was handed over */
	uint32_t        fStatSwapsLate;         /* swaps that came more than a refresh and a quarter after the one before (and no pause) */
	uint64_t        fStatWaiting;           /* how long frames waited for the GPU here */
	/* how the display is doing: frames and time spent drawing them here since fStatSince */
	uint32_t        fStatFrames;
	uint64_t        fStatSince, fStatDrawing;
	/* ... and how evenly: the time from each frame to the next, counted by the millisecond (the last count: longer) */
	uint64_t        fLastFrame;
	uint32_t        fFrameTimes[FRAME_TIMES + 1], fFramePauses, fFrameLongest;
	/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
	bool            fDiff;
	uint64_t        fDiffPixels;
	uint32_t        fDiffLeft, fDiffTop, fDiffRight, fDiffBottom;
	/* the screen recording, if one was asked for */
	uint32_t *      fColumn;                /* drawLayer(): source column for every panel column */
	uint16_t *      fColumnWeight;          /* ... with fb_filter: how much of the column after it, of 256 */
	uint32_t *      fBlendRow;              /* ... and a row of the picture blended from two (fBlendRowSize pixels) */
	uint32_t        fBlendRowSize;
	uint8_t *       fRecBase;
	uint64_t        fRecSize, fRecUsed;
	uint64_t        fFirstFrame, fRecFirst; /* when the first frame was shown, and the first recorded */
	bool            fRecDone;
	bool            fRecWrapped;            /* (rec_ring) the memory has been full once: frames go over the oldest */
	uint64_t        fRecCost, fRecCostMax;  /* what copying the recorded frames took (mach_absolute_time), and the worst */
	uint32_t        fRecCosted;             /* ... of how many frames: a line every 120 */

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	void publishModes(void);
	void publishRefresh(void);
	MiniIOSurface * defaultSurface(void);
	void present(const uint8_t * swap);
	bool show(const uint8_t * swap, MiniIOSurface ** surfaces);
	void releaseSwapSlot(void);
	void settle(const uint8_t * swap, MiniIOSurface ** surfaces);
	bool fSettling;                 /* drawing the last frame again, filtered (fb_filter=2) */
	bool fFilterFrame;              /* this frame came slowly: filtered as it is (fb_filter=2) */
	void presenter(void);
	static void presenterMain(void * self, wait_result_t result);
	void reportFrameTimes(void);
	void drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	void drawRows(const struct RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow);
	/* Exynos DECON in command mode (fb_decon): one transfer to the panel after each frame is whole */
	vm_offset_t fDecon;
	bool fDeconTrig, fDeconArmed;
	/* fb_decon_double: the two framebuffers, the input channel DECON reads them through */
	bool fDouble, fDoublePending;
	unsigned fDoubleShown;
	uint8_t * fDoubleBase[3];
	uint32_t fDoublePhys[3];
	MiniIOSurface * fPanelSurf[3];
	unsigned fDoubleCount;                          /* 2, or 3 with fb_decon_third */
	unsigned fDoubleNext;                           /* (three: the buffer this frame is written into) */
	uint32_t fDoubleReplaced;                       /* (three: frames handed over and replaced before DECON took them) */
	vm_offset_t fDoubleIdma;
	IOBufferMemoryDescriptor * fDoubleMemory;
	uint32_t fDoubleSwaps, fDoubleLate;
	/*
	 * ... what the channel itself reads (its active copy of the address, IDMA + 0x840: Samsung's dma_dump_regs): taken at
	 * once when written (no frame's start between: a switch inside a transfer), not yet taken when DECON's update bit had
	 * cleared (the next frame waited for it), and how long that took
	 */
	uint32_t fDoubleAtOnce, fDoubleNotYet, fDoubleNever, fDoubleNeverRun;
	bool fDoubleUnchecked;                          /* the active address never followed: not looked at any more */
	uint64_t fDoubleNotYetTime;
	char fDoubleSaid[200];                          /* what deconDoubleSetup() found, said again by the probe */
	void deconDoubleSetup(void);
	uint32_t fDeconFrames, fDeconLate, fDeconWaitDone, fDeconTorn, fDeconExtra;
	uint64_t fDeconWaitTime;
	void deconBefore(void);
	void deconAfter(void);
	void deconProbe(void);
	static void deconProbeMain(void * self, wait_result_t result);
	/* fb_scaler=1: Exynos 9611 DECON DPP hardware scaler (dpp0) */
	bool fScalerReady, fScalerOn, fScanPending;
	vm_offset_t fDma5, fDpp5, fDppT;
	int fWin;
	uint32_t fScanCh, fScanAsked, fStatScan, fStatScanNotTaken;
	uint64_t fScanStart, fStatScanWait;
	MiniIOSurface * fScanShown;
	MiniIOSurface * fScanNext;
	char fScalerWhy[160];
	char fScalerLog[512];
	bool scalerLatchWait(uint32_t mask);
	void scalerSetup(void);
	bool scalerFits(const uint8_t * swap, MiniIOSurface ** surfaces);
	bool scalerWait(void);
	void scalerShow(MiniIOSurface * s);
	void scalerOff(const char * why, bool forever);
public:
	void benchDraw(MiniIOSurface * s);              /* fb_bench: drawRows alone, outside a frame */
	static IOMobileFramebuffer * gBenchSelf;
private:
	static void helperMain(void * self, wait_result_t result);
	static void beamProbeMain(void * self, wait_result_t result);
	void beamProbe(void);
	uint64_t beamNextScan(uint64_t now);
	void beamWait(const struct RowJob * job, int32_t lastRow);
	void beamShareDone(const struct RowJob * job, unsigned share, int32_t firstRow, int32_t lastRow, uint64_t began);
	/* the scaling shared out (fb_threads): fThreads drawers, the presenter and fThreads - 1 helpers */
	unsigned        fThreads;
	IOLock *        fHelperLock;
	const struct RowJob * fHelperJob;
	uint64_t        fHelperGeneration;
	unsigned        fHelpersBusy, fHelpersStarted;
	uint32_t *      fHelperBlend[7];
	void record(MiniIOSurface * s);
	/* fb_bl=1: Exynos 9611 DSIM0 hardware OLED brightness (DCS 0x51/0x53) + AppleARMBacklight */
	vm_offset_t fDsim;
	IOLock * fDsimLock;
	uint32_t fBLDBVSent;
	bool fBLWrctrldSent;
	bool dsimPacket(uint8_t type, const uint8_t * bytes, uint32_t length);
public:
	void brightnessRequest(uint32_t nits16);
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

static void publishBacklight(IOMobileFramebuffer * fb);
static inline uint32_t deconRead(vm_offset_t d, uint32_t offset);
static inline void deconWrite(vm_offset_t d, uint32_t offset, uint32_t value);
static void setNumber(OSDictionary * dict, const char * key, uint64_t value);

bool
IOMobileFramebuffer::dsimPacket(uint8_t type, const uint8_t * bytes, uint32_t length)
{
	uint64_t began = mach_absolute_time(), limit;
	uint32_t header;
	bool longp = (type == DSI_DCS_LONG_WRITE);

	if (fDsim == 0) {
		return false;
	}
	nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &limit);
	while (deconRead(fDsim, DSIM_FIFOCTRL) & (DSIM_FIFO_PH_FULL | DSIM_FIFO_PL_FULL)) {
		if (mach_absolute_time() - began > limit) {
			return false;
		}
		IODelay(10);
	}
	if (longp) {
		for (uint32_t i = 0; i < length; i += 4) {
			uint32_t word = 0;

			for (uint32_t b = 0; b < 4 && i + b < length; b++) {
				word |= (uint32_t) bytes[i + b] << (8 * b);
			}
			deconWrite(fDsim, DSIM_PAYLOAD, word);
		}
		header = type | ((length & 0xff) << 8) | (((length >> 8) & 0xff) << 16);
	} else {
		header = type | ((uint32_t) (length > 0 ? bytes[0] : 0) << 8) | ((uint32_t) (length > 1 ? bytes[1] : 0) << 16);
	}
	deconWrite(fDsim, DSIM_PKTHDR, header);
	while (!(deconRead(fDsim, DSIM_FIFOCTRL) & DSIM_FIFO_PH_EMPTY)) {
		if (mach_absolute_time() - began > limit) {
			return false;
		}
		IODelay(10);
	}
	return true;
}

void
IOMobileFramebuffer::brightnessRequest(uint32_t nits16)
{
	if (!gBL || fDsim == 0 || fDsimLock == NULL) {
		return;
	}
	uint32_t max16 = (uint32_t) kPanelMaxNits << 16;
	uint32_t clamped = nits16 > max16 ? max16 : nits16;
	uint32_t dbv = clamped == 0 ? 4 : 4 + (uint32_t) (((uint64_t) clamped * 1019) / max16);
	if (dbv > 1023) {
		dbv = 1023;
	}

	IOLockLock(fDsimLock);
	if (dbv != fBLDBVSent) {
		bool ok = true;
		if (!fBLWrctrldSent) {
			const uint8_t wrctrld[2] = { 0x53, 0x28 };
			ok = dsimPacket(DSI_DCS_SHORT_WRITE_1, wrctrld, sizeof(wrctrld));
			if (ok) {
				fBLWrctrldSent = true;
			}
		}
		if (ok) {
			const uint8_t bl[3] = { 0x51, (uint8_t) ((dbv >> 8) & 0x3), (uint8_t) (dbv & 0xff) };
			ok = dsimPacket(DSI_DCS_LONG_WRITE, bl, sizeof(bl));
			if (ok) {
				fBLDBVSent = dbv;
			}
		}
		static uint32_t blPrints;
		if (blPrints++ < 16 || !ok) {
			IOLog("MiniIOMobileFramebuffer: fb_bl: %u.%02u nits -> DBV %u (%s)\n",
			    clamped >> 16, ((clamped & 0xffff) * 100) >> 16, dbv, ok ? "ok" : "timeout");
		}
	}
	IOLockUnlock(fDsimLock);
}

IOReturn
IOMobileFramebuffer::setProperties(OSObject * properties)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, properties);
	OSNumber * level;

	if (dict == NULL) {
		return kIOReturnBadArgument;
	}
	level = OSDynamicCast(OSNumber, dict->getObject("IOMFBBrightnessLevel"));
	if (level != NULL) {
		brightnessRequest(level->unsigned32BitValue());
		return kIOReturnSuccess;
	}
	return IOService::setProperties(properties);
}

class AppleARMBacklight : public IOService
{
	OSDeclareDefaultStructors(AppleARMBacklight);

public:
	IOMobileFramebuffer * fFB;
	uint32_t fValue;

	void publishParameters(void);
	bool takeBrightness(OSObject * value);
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

void
AppleARMBacklight::publishParameters(void)
{
	OSDictionary * parameters = OSDictionary::withCapacity(1);
	OSDictionary * brightness = OSDictionary::withCapacity(3);

	if (parameters != NULL && brightness != NULL) {
		setNumber(brightness, "min", 0);
		setNumber(brightness, "max", kBacklightMax);
		setNumber(brightness, "value", fValue);
		parameters->setObject("brightness", brightness);
		setProperty("IODisplayParameters", parameters);
	}
	OSSafeReleaseNULL(brightness);
	OSSafeReleaseNULL(parameters);
}

static const uint32_t gSliderNits16[33] = {
	131072, 144448, 192532, 281038, 413468, 592454, 820135, 1098329, 1428622, 1812428, 2251025, 2745581, 3297175,
	3906808, 4575419, 5303888, 6093048, 6943688, 7856557, 8832373, 9871819, 10975551, 12144201, 13378376, 14678660,
	16045619, 17479800, 18981731, 20551927, 22190886, 23899093, 25677018, 27525120,
};

static uint32_t
legacyToNits16(uint32_t value)
{
	if (!gBLCurve) {
		return (uint32_t) ((uint64_t) value * kPanelMaxNits);
	}
	if (value == 0) {
		return 0;
	}
	int64_t lo = kBacklightMax / 40, span = (int64_t) kBacklightMax * 95 / 100;
	int64_t s = ((int64_t) value - lo) * kBacklightMax / span;
	s = s < 0 ? 0 : s > kBacklightMax ? kBacklightMax : s;
	uint32_t i = (uint32_t) (s >> 11), frac = (uint32_t) (s & 2047);
	if (i >= 32) {
		return gSliderNits16[32];
	}
	return gSliderNits16[i] + (uint32_t) (((uint64_t) (gSliderNits16[i + 1] - gSliderNits16[i]) * frac) >> 11);
}

static int gBLPct = 500;

static int
fb_bl_pct SYSCTL_HANDLER_ARGS
{
	int pct = __atomic_load_n(&gBLPct, __ATOMIC_RELAXED);
	int error = sysctl_handle_int(oidp, &pct, 0, req);
	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		if (pct < 0) pct = 0;
		if (pct > 1000) pct = 1000;
		__atomic_store_n(&gBLPct, pct, __ATOMIC_RELAXED);
		if (gBL && IOMobileFramebuffer::gBenchSelf != NULL) {
			uint32_t v = (uint32_t) (((uint64_t) pct * kBacklightMax) / 1000);
			IOMobileFramebuffer::gBenchSelf->brightnessRequest(legacyToNits16(v));
		}
	}
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, fb_bl_pct, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
    0, 0, fb_bl_pct, "I", "hardware OLED brightness permille (0..1000)");

bool
AppleARMBacklight::takeBrightness(OSObject * value)
{
	OSNumber * number = OSDynamicCast(OSNumber, value);
	OSDictionary * dict = OSDynamicCast(OSDictionary, value);

	if (number == NULL && dict != NULL) {
		number = OSDynamicCast(OSNumber, dict->getObject("value"));
	}
	if (number == NULL) {
		return false;
	}
	fValue = number->unsigned32BitValue() > kBacklightMax ? kBacklightMax : number->unsigned32BitValue();
	publishParameters();
	if (fFB != NULL) {
		fFB->brightnessRequest(legacyToNits16(fValue));
	}
	return true;
}

IOReturn
AppleARMBacklight::setProperties(OSObject * properties)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, properties);
	OSCollectionIterator * keys;
	OSSymbol * key;
	bool taken = false;

	if (dict == NULL) {
		return kIOReturnBadArgument;
	}
	OSNumber * nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"));
	if (nits != NULL) {
		uint64_t raw = nits->unsigned64BitValue();
		uint32_t native = raw > ((uint64_t) kPanelMaxNits << 16) ? (uint32_t) kPanelMaxNits << 16 : (uint32_t) raw;
		setProperty("brightness-nits", native, 32);
		if (fFB != NULL) {
			fFB->brightnessRequest(native);
		}
		taken = true;
	}
	OSNumber * nitsCap = OSDynamicCast(OSNumber, dict->getObject("brightness-nits-cap"));
	if (nitsCap != NULL) {
		setProperty("brightness-nits-cap", nitsCap);
		taken = true;
	}
	keys = OSCollectionIterator::withCollection(dict);
	while (keys != NULL && (key = OSDynamicCast(OSSymbol, keys->getNextObject())) != NULL) {
		OSObject * value = dict->getObject(key);
		if (key->isEqualTo("brightness")) {
			taken |= takeBrightness(value);
		} else if (key->isEqualTo("IODisplayParameters") && OSDynamicCast(OSDictionary, value) != NULL) {
			OSObject * inner = ((OSDictionary *) value)->getObject("brightness");
			taken |= inner != NULL && takeBrightness(inner);
		}
	}
	OSSafeReleaseNULL(keys);
	return taken ? kIOReturnSuccess : kIOReturnUnsupported;
}

static void
publishBacklight(IOMobileFramebuffer * fb)
{
	AppleARMBacklight * backlight = OSTypeAlloc(AppleARMBacklight);

	if (backlight != NULL && backlight->init() && backlight->attach(fb)) {
		backlight->fFB = fb;
		backlight->fValue = kBacklightMax / 2;
		backlight->setName("backlight");
		backlight->setProperty("backlight-control", kOSBooleanTrue);
		if (gBL >= 2) {
			static const uint32_t nits[] = { 2, 5, 10, 20, 40, 70, 100, 140, 180, 230, 280, 340, 420 };
			const unsigned n = sizeof(nits) / sizeof(nits[0]);
			int32_t table[sizeof(nits) / sizeof(nits[0])];
			OSDictionary * calib = OSDictionary::withCapacity(9);

			for (unsigned i = 0; i < n; i++) {
				table[i] = (int32_t) (nits[i] << 16);
			}
			OSData * marketing = OSData::withBytes(table, sizeof(table));
			if (marketing != NULL) {
				backlight->setProperty("backlight-marketing-table", marketing);
				marketing->release();
			}
			if (calib != NULL) {
				int32_t lmax = table[n - 1], lmin = table[0], lmid = table[(n - 1) / 2];
				int32_t imax = 20 << 16, imid = (int32_t) ((int64_t) imax * lmid / lmax);
				const struct { const char * key; int32_t value; } v[] = {
					{ "current-for-max-backlight", imax }, { "current-for-mid-backlight", imid },
					{ "hardware-max-current-limit", imax }, { "lMaxProduct", lmax }, { "lMidProduct", lmid },
					{ "lMinProduct", lmin }, { "lMaxPanel", lmax }, { "lMidPanel", lmid }, { "lMinPanel", lmin },
				};
				for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
					OSNumber * num = OSNumber::withNumber((uint64_t) (uint32_t) v[i].value, 32);
					if (num != NULL) {
						calib->setObject(v[i].key, num);
						num->release();
					}
				}
				backlight->setProperty("backlight-calibration-parameters", calib);
				calib->release();
			}
		}
		backlight->publishParameters();
		if (gBL >= 2) {
			backlight->setProperty("brightness-nits", (uint64_t)(180u << 16), 32);
		}
		if (gBL) {
			fb->brightnessRequest(180u << 16);
		}
		backlight->registerService();
		IOLog("MiniIOMobileFramebuffer: fb_bl: AppleARMBacklight published%s\n", gBL ? "" : " (fb_bl=0)");
	}
	OSSafeReleaseNULL(backlight);
}

static void
setNumber(OSDictionary * dict, const char * key, uint64_t value)
{
	OSNumber * n = OSNumber::withNumber(value, 32);

	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

/*
 * The modes of the display, the way CoreAnimation reads them (the properties TimingElements
 * and ColorElements; without a mode it draws nothing). One timing, the panel's size at
 * 60 Hz (boot-arg fb_hz=N: at N), with one colour mode, 8-bit RGB. The identifiers are what "the current mode"
 * (block 0x40) answers with.
 */
#define kFBTimingID     1
#define kFBColorID      1

/*
 * The refresh the window server clocks its frames by: the property IOMFBDisplayRefresh, a dictionary of the shortest
 * interval between refreshes, the longest, and the step between them (QuartzCore, windowserver-apple-display.cpp:
 * displayMinRefreshInterval, displayRefreshStepMachTime; CoreMedia's FPSupport: displayMaxRefreshInterval,
 * displayRefreshStep). Without it CoreAnimation takes a built-in panel for a 60 Hz one whatever its timing says: the
 * mode it makes is "internal_panel (fixed)" at 60, UIScreen's maximumFramesPerSecond is 60, and frames came at 60 on
 * the 120 Hz panel (userland/src/fps_info.m, 30 October).
 * The intervals are in units of 2^-32 of a second (32.32 fixed point), not in mach_absolute_time's: given 1/120 s in
 * the phone's ticks (160000 of 19.2 MHz) CoreAnimation answered a refresh rate of 26844 a second, which is
 * 2^32 / 160000. Only the step whose name says MachTime is in ticks. This panel does not vary its rate, so all of
 * them are the one interval, fb_hz's.
 */
void
IOMobileFramebuffer::publishRefresh(void)
{
	OSDictionary * refresh = OSDictionary::withCapacity(4);
	uint32_t told = gCARefreshHz >= 1 && gCARefreshHz <= 480 ? gCARefreshHz : refreshHz();
	uint64_t interval = (1ULL << 32) / told, ticks;

	if (refresh == NULL) {
		return;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / told, &ticks);
	setNumber(refresh, "displayMinRefreshInterval", interval);
	setNumber(refresh, "displayMaxRefreshInterval", interval);
	setNumber(refresh, "displayRefreshStep", interval);
	setNumber(refresh, "displayRefreshStepMachTime", ticks);
	setProperty("IOMFBDisplayRefresh", refresh);
	refresh->release();
	IOLog("MiniIOMobileFramebuffer: IOMFBDisplayRefresh: %u Hz (the panel: %u), an interval of %llu (2^-32 s), %llu ticks\n",
	    told, refreshHz(), interval, ticks);
}

void
IOMobileFramebuffer::publishModes(void)
{
	OSDictionary * timing = OSDictionary::withCapacity(8);
	OSDictionary * horizontal = OSDictionary::withCapacity(4);
	OSDictionary * vertical = OSDictionary::withCapacity(4);
	OSDictionary * color = OSDictionary::withCapacity(8);
	OSArray * timings = OSArray::withCapacity(1);
	OSArray * colors = OSArray::withCapacity(1);
	const uint32_t rate = refreshHz() << 16;                /* 16.16 fixed point */

	if (timing == NULL || horizontal == NULL || vertical == NULL || color == NULL || timings == NULL || colors == NULL) {
		return;
	}
	setNumber(color, "ID", kFBColorID);
	setNumber(color, "PixelEncoding", 0);                   /* RGB 4:4:4 */
	setNumber(color, "Depth", 8);
	setNumber(color, "Colorimetry", 1);
	setNumber(color, "EOTF", 1);
	setNumber(color, "DynamicRange", 0);
	setNumber(color, "Score", 1);
	color->setObject("IsVirtual", kOSBooleanFalse);
	colors->setObject(color);

	setNumber(horizontal, "Active", fWidth);
	setNumber(horizontal, "Total", fWidth);
	setNumber(horizontal, "SyncRate", rate);
	setNumber(horizontal, "PreciseSyncRate", rate);
	setNumber(vertical, "Active", fHeight);
	setNumber(vertical, "Total", fHeight);
	setNumber(vertical, "SyncRate", rate);
	setNumber(vertical, "PreciseSyncRate", rate);
	setNumber(timing, "ID", kFBTimingID);
	setNumber(timing, "Score", 1);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horizontal);
	timing->setObject("VerticalAttributes", vertical);
	timing->setObject("ColorModes", colors);
	timings->setObject(timing);

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	publishRefresh();
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
}

bool
IOMobileFramebuffer::start(IOService * provider)
{
	thread_t thread;

	if (!IOService::start(provider)) {
		return false;
	}
	if (vinfo.v_baseaddr == 0 || vinfo.v_width == 0 || vinfo.v_height == 0 || vinfo.v_depth != 32) {
		IOLog("MiniIOMobileFramebuffer: no usable boot framebuffer (%ux%u, depth %u)\n", vinfo.v_width, vinfo.v_height,
		    vinfo.v_depth);
		return false;
	}
	if (gBeam != 0 && kernel_thread_start(beamProbeMain, this, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "the panel's scan: looked at");
		thread_deallocate(thread);
	}
	fDecon = deconRegisters();
	if (gBL != 0) {
		fDsim = ml_io_map((vm_offset_t) DSIM0_PHYS, 0x1000);
		fDsimLock = IOLockAlloc();
		fBLDBVSent = ~0u;
	}
	if (fDecon != 0) {
		fDeconTrig = gDeconTrig != 0;
		if ((gDeconProbe || gScaler) && kernel_thread_start(deconProbeMain, this, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
	gBenchSelf = this;
	if (gBench && kernel_thread_start(benchMemory, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	if (gMeasure && kernel_thread_start(measurePanel, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	fLock = IOLockAlloc();
	fSwapLock = IOLockAlloc();
	if (panel_thread_start(&IOMobileFramebuffer::presenterMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to put frames on the panel with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames to the panel");
	thread_deallocate(thread);
	fThreads = gThreads >= 1 && gThreads <= 8 ? gThreads : 1;
	fHelperLock = IOLockAlloc();
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		if (panel_thread_start(&IOMobileFramebuffer::helperMain, this, &thread) != KERN_SUCCESS) {
			fThreads = i + 1;
			break;
		}
		thread_set_thread_name(thread, "frames to the panel: a helper");
		thread_deallocate(thread);
	}
	fBase = (uint8_t *) vinfo.v_baseaddr;
	fPanelWidth = vinfo.v_width;
	fPanelHeight = vinfo.v_height;
	fRowBytes = vinfo.v_rowbytes;
	if (fDecon != 0 && gDeconDouble) {
		deconDoubleSetup();
	}
	__atomic_store_n(&gPresentBuffers, fDouble ? fDoubleCount : 1u, __ATOMIC_RELAXED);
	__atomic_store_n(&gDeconDoubleActive, fDouble ? 1u : 0u, __ATOMIC_RELAXED);
	__atomic_store_n(&gDeconTrigActive, fDeconTrig ? 1u : 0u, __ATOMIC_RELAXED);
	for (unsigned p = 0; p < 3; p++) {
		__atomic_store_n(&gDeconPhysAddrs[p], fDoublePhys[p], __ATOMIC_RELAXED);
	}
	if (fDoubleSaid[0]) {
		strlcpy(gDeconSetupNote, fDoubleSaid, sizeof(gDeconSetupNote));
	}
	fWidth = gFBWidth ? gFBWidth : fPanelWidth;
	fHeight = gFBHeight ? gFBHeight : fPanelHeight;
	__atomic_store_n(&gFBPanelW, fPanelWidth, __ATOMIC_RELAXED);
	__atomic_store_n(&gFBPanelH, fPanelHeight, __ATOMIC_RELAXED);
	__atomic_store_n(&gFBRowBytesReported, fRowBytes, __ATOMIC_RELAXED);
	__atomic_store_n(&gFBScaleReported, gFBScale, __ATOMIC_RELAXED);
	if (gFBScale != 0 && gFBScale != kFBDefaultScale) {
		static const char * const places[][2] = { { "/chosen", "display-scale" }, { "/product", "artwork-scale-factor" } };
		uint32_t scale = gFBScale;

		if (gFBSubtype == 0) {
			fWidth = kFBPointsWide * scale;
			fHeight = kFBPointsHigh * scale;
		} else {
			IORegistryEntry * product = IORegistryEntry::fromPath("/product", gIODTPlane);
			uint32_t subtype = gFBSubtype;

			if (product != NULL) {
				product->setProperty("artwork-device-subtype", &subtype, sizeof(subtype));
				product->release();
			}
		}
		/* what the loader's device tree says about the scale is where MobileGestalt has it from */
		for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
			IORegistryEntry * node = IORegistryEntry::fromPath(places[i][0], gIODTPlane);

			if (node != NULL) {
				node->setProperty(places[i][1], &scale, sizeof(scale));
				node->release();
			}
		}
	}
	__atomic_store_n(&gFBLogicalW, fWidth, __ATOMIC_RELAXED);
	__atomic_store_n(&gFBLogicalH, fHeight, __ATOMIC_RELAXED);
	fColumn = IONewZero(uint32_t, fPanelWidth);
	fColumnWeight = IONewZero(uint16_t, fPanelWidth);
	fDiff = gDiff != 0;
	fDiffLeft = fDiffTop = ~0u;
	IOLog("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\n", fWidth, fHeight,
	    fPanelWidth, fPanelHeight, fRowBytes);

	if (gRecSeconds != 0) {
		/* one piece of physical memory: the loader will send it over USB as it lies */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) gRecMegabytes << 20, ~0ULL);

		if (memory != NULL) {
			struct rec_header * header = (struct rec_header *) memory->getBytesNoCopy();

			fRecBase = (uint8_t *) header;
			fRecSize = (uint64_t) gRecMegabytes << 20;
			fRecUsed = sizeof(*header);
			bzero(header, sizeof(*header));
			memcpy(header->magic, "RWREC003", 8);
			header->width = fWidth / REC_STEP;
			header->height = fHeight / REC_STEP;
			loader_recording[0] = memory->getPhysicalSegment(0, NULL);
			loader_recording[1] = fRecUsed;
			loader_recording[2] = (uint64_t) (uintptr_t) fRecBase;
			IOLog("MiniIOMobileFramebuffer: recording %u s of the screen at %ux%u from second %u, into %u MB at %#llx%s\n",
			    gRecSeconds, header->width, header->height, gRecStart, gRecMegabytes, loader_recording[0],
			    gRecRing ? ", the last of it kept (rec_ring)" : "");
		} else {
			IOLog("MiniIOMobileFramebuffer: no memory for a recording of %u MB\n", gRecMegabytes);
		}
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	/* for who draws with the GPU (userland/src/eagl.c): a frame need not be waited for before it is handed over */
	setProperty("HakiosWaitsForGPU", kOSBooleanTrue);
	publishModes();
	setName("disp0");
	registerService();
	publishBacklight(this);
	return true;
}

/*
 * Are the first `rows` rows of a surface, `columns` 32-bit pixels of each, inside the memory it
 * has? Its stride, element height and size come from whoever made it, so they are checked here,
 * before anything reads the rows: in 64 bits, so that nothing wraps.
 */
static bool
surfaceHolds(const MiniIOSurface * s, uint64_t rows, uint64_t columns)
{
	if (rows == 0 || columns == 0) {
		return true;
	}
	return (uint64_t) s->info.offset + (rows - 1) * s->info.bytesPerRow + columns * 4 <= s->info.allocSize;
}

/* Keep a small copy of the frame that is about to be shown (the surface is the whole screen). */
void
IOMobileFramebuffer::record(MiniIOSurface * s)
{
	struct rec_header * header = (struct rec_header *) fRecBase;
	uint64_t now = mach_absolute_time(), since_first, since_start = 0, frame_size;
	struct rec_frame * frame;
	uint8_t * to;

	if (fFirstFrame == 0) {
		fFirstFrame = now;
	}
	if (fRecBase == NULL || fRecDone || s->info.width < fWidth || s->info.height < fHeight) {
		return;
	}
	/* a surface whose rows do not fit in its memory is not read */
	if (!surfaceHolds(s, fHeight, fWidth)) {
		return;
	}
	absolutetime_to_nanoseconds(now - fFirstFrame, &since_first);
	if (since_first < (uint64_t) gRecStart * NSEC_PER_SEC) {
		return;
	}
	if (fRecFirst == 0) {
		uint64_t began;

		fRecFirst = now;
		absolutetime_to_nanoseconds(now, &began);
		header->began = began;
		IOLog("MiniIOMobileFramebuffer: the recording begins at %llu.%03llu s of the kernel's time (mach_absolute_time)\n",
		    began / NSEC_PER_SEC, began / NSEC_PER_MSEC % 1000);
	}
	absolutetime_to_nanoseconds(now - fRecFirst, &since_start);
	frame_size = sizeof(*frame) + (uint64_t) header->width * header->height * 3;
	if (since_start > (uint64_t) gRecSeconds * NSEC_PER_SEC || (fRecUsed + frame_size > fRecSize && !gRecRing)) {
		fRecDone = true;
		IOLog("MiniIOMobileFramebuffer: recording finished: %u frames, %llu MB\n", header->frames, fRecUsed >> 20);
		return;
	}
	if (fRecUsed + frame_size > fRecSize) {
		/* (rec_ring) round again: over the oldest, which is the next one */
		fRecUsed = sizeof(*header);
		fRecWrapped = true;
	}
	frame = (struct rec_frame *) (fRecBase + fRecUsed);
	frame->nanoseconds = since_start;
	to = (uint8_t *) (frame + 1);
	for (uint32_t y = 0; y < header->height; y++) {
		const uint32_t * from = (const uint32_t *) (s->pixels() + (size_t) (y * REC_STEP + 1) * s->info.bytesPerRow);

		for (uint32_t x = 0; x < header->width; x++) {
			uint32_t pixel = from[x * REC_STEP + 1];        /* B G R A in memory */

			*to++ = (uint8_t) (pixel >> 16);
			*to++ = (uint8_t) (pixel >> 8);
			*to++ = (uint8_t) pixel;
		}
	}
	fRecUsed += frame_size;
	/* what the copy cost: it runs in the display's thread, between one frame and the next */
	now = mach_absolute_time() - now;
	fRecCost += now;
	fRecCostMax = now > fRecCostMax ? now : fRecCostMax;
	if (++fRecCosted == 120) {
		IOLog("MiniIOMobileFramebuffer: recording a frame took %llu us on average, %llu at worst (the last 120)\n",
		    micros(fRecCost) / 120, micros(fRecCostMax));
		fRecCost = fRecCostMax = 0;
		fRecCosted = 0;
	}
	if (!fRecWrapped) {
		header->frames++;
		loader_recording[1] = fRecUsed;
	} else {
		/* the memory full of frames: all of them are handed over, from the one after this */
		header->oldest = (uint32_t) ((fRecUsed - sizeof(*header)) / frame_size);
		if (header->oldest >= header->frames) {
			header->oldest = 0;
		}
		loader_recording[1] = sizeof(*header) + (uint64_t) header->frames * frame_size;
	}
}

MiniIOSurface *
IOMobileFramebuffer::defaultSurface(void)
{
	IOLockLock(fLock);
	if (fDefaultSurface == NULL) {
		fDefaultSurface = MiniIOSurfaceCreateSimple(fWidth, fHeight, FOURCC('B', 'G', 'R', 'A'));
	}
	IOLockUnlock(fLock);
	return fDefaultSurface;
}

/*
 * Two pixels mixed: `w` of 256 of the second. Two of the four channels at a time, in one word.
 */
static inline uint32_t
blend(uint32_t a, uint32_t b, uint32_t w)
{
	uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8 & 0xff00ff;
	uint32_t ga = ((a >> 8 & 0xff00ff) * (256 - w) + (b >> 8 & 0xff00ff) * w) & 0xff00ff00;

	return rb | ga;
}

static inline uint32_t
filtered_pixel(const uint32_t *from, uint32_t c, uint32_t w)
{
	uint32_t a = from[c];
	return w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);
}

static inline uint32_t
dim_pixel(uint32_t pixel, uint32_t gain)
{
	uint32_t rb = ((pixel & 0x00ff00ffu) * gain >> 8) & 0x00ff00ffu;
	uint32_t green = ((pixel & 0x0000ff00u) * gain >> 8) & 0x0000ff00u;

	return (pixel & 0xff000000u) | rb | green;
}

/* Paired 64-bit framebuffer stores reduce scalar write instructions.
 * memcpy of eight bytes emits a general-register store; no FP/SIMD registers.
 * Preserve exact scalar interpolation and never read past the final column. */
static void
filtered_row(uint32_t *out, const uint32_t *from, const uint32_t *column,
    const uint16_t *weights, uint32_t n)
{
	uint32_t i = 0;
	if (n && ((uintptr_t)out & 7)) {
		out[0] = filtered_pixel(from, column[0], weights[0]);
		i = 1;
	}
	for (; i + 1 < n; i += 2) {
		uint64_t pair = filtered_pixel(from, column[i], weights[i]);
		pair |= (uint64_t)filtered_pixel(from, column[i + 1], weights[i + 1]) << 32;
		memcpy(out + i, &pair, sizeof(pair));
	}
	if (i < n) out[i] = filtered_pixel(from, column[i], weights[i]);
}

static void
nearest_row(uint32_t *out, const uint32_t *from, const uint32_t *column, uint32_t n)
{
	uint32_t i = 0;
	if (n && ((uintptr_t)out & 7)) {
		out[0] = from[column[0]];
		i = 1;
	}
	for (; i + 1 < n; i += 2) {
		uint64_t pair = from[column[i]];
		pair |= (uint64_t)from[column[i + 1]] << 32;
		memcpy(out + i, &pair, sizeof(pair));
	}
	if (i < n) out[i] = from[column[i]];
}

static void
dimmed_unscaled_row(uint32_t *out, const uint32_t *from, uint32_t n, uint32_t gain)
{
	uint32_t i = 0;
	if (n && ((uintptr_t)out & 7)) {
		out[0] = dim_pixel(from[0], gain);
		i = 1;
	}
	for (; i + 1 < n; i += 2) {
		uint64_t pair = dim_pixel(from[i], gain);
		pair |= (uint64_t)dim_pixel(from[i + 1], gain) << 32;
		memcpy(out + i, &pair, sizeof(pair));
	}
	if (i < n) out[i] = dim_pixel(from[i], gain);
}

/*
 * Where the middle of the `i`th of `out` pixels falls among `in` of them, in 256ths of a pixel,
 * kept within the first and the last.
 */
static inline int64_t
sample_at(int64_t i, int64_t in, int64_t out)
{
	int64_t at = ((2 * i + 1) * in - out) * 128 / out;

	return at < 0 ? 0 : at > (in - 1) * 256 ? (in - 1) * 256 : at;
}

/*
 * The rows of one layer, from `y0` to `y1` (panel rows), as drawLayer() has worked them out:
 * scaling a whole frame takes one processor some 9 ms, so with boot-arg fb_threads=N it is shared
 * out between N of them, each with rows of its own and a row of blending of its own.
 */
/* A layer's rectangle on the panel, in pixels, further out than this is not drawn (the panel is a few thousand wide). */
#define DST_LIMIT       (1 << 24)

struct RowJob {
	const uint8_t * pixels;
	uint32_t        stride;
	int32_t         sx, sy, sw, sh, px0, py0, px1, py1, cx0, cx1;
	int32_t         ry0, ry1;       /* the rows of the rectangle that are on the panel: all that is looked at, whatever its size */
	bool            filter, unscaled;
	uint32_t        gain;
	uint64_t        scan;           /* fb_beam: when the scan that is to show the frame begins (0: write at once) */
};

void
IOMobileFramebuffer::drawRows(const RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow)
{
	const uint8_t * pixels = job->pixels;
	uint32_t stride = job->stride;
	int32_t sx = job->sx, sy = job->sy, sw = job->sw, sh = job->sh;
	int32_t px0 = job->px0, py0 = job->py0, px1 = job->px1, py1 = job->py1, cx0 = job->cx0, cx1 = job->cx1;
	bool filter = job->filter;
	uint64_t row_last = mach_absolute_time(), gap_most = 0, ms1;
	uint32_t rows_slow = 0;

	nanoseconds_to_absolutetime(NSEC_PER_MSEC, &ms1);
	for (int32_t y = y0; y < y1; y++) {
		const uint32_t * from;
		uint32_t * to;

		/* (how long the row before took: a few long ones are the thread taken off its processor, all long the memory) */
		uint64_t row_now = mach_absolute_time();
		if (row_now - row_last > gap_most) {
			gap_most = row_now - row_last;
		}
		rows_slow += row_now - row_last > ms1;
		row_last = row_now;
		if (y < 0 || (uint32_t) y >= fPanelHeight) {
			continue;
		}
		to = (uint32_t *) (fBase + (size_t) y * fRowBytes);
		if (job->unscaled) {
			/* not scaled at all */
			from = (const uint32_t *)(pixels + (size_t)(sy + y - py0) * stride) + sx;
			if (job->gain == 256) {
				memcpy(to + px0, from, (size_t)sw * 4);
			} else {
				dimmed_unscaled_row(to + px0, from, (uint32_t)sw, job->gain);
			}
			continue;
		}
		if (filter) {
			int64_t at = sample_at(y - py0, sh, py1 - py0);
			uint32_t row = (uint32_t) (at >> 8), weight = (uint32_t) (at & 255);
			const uint32_t * upper = (const uint32_t *) (pixels + (size_t) (sy + row) * stride) + sx;

			if (weight == 0 || row + 1 >= (uint32_t) sh) {
				from = upper;
			} else {
				const uint32_t * lower = (const uint32_t *) (pixels + (size_t) (sy + row + 1) * stride) + sx;
				uint32_t first = fColumn[cx0], last = fColumn[cx1 - 1] + 1 < (uint32_t) sw ? fColumn[cx1 - 1] + 1 : fColumn[cx1 - 1];

				uint32_t * __restrict mixed = blendRow;

				for (uint32_t c = first; c <= last; c++) {
					uint32_t a = upper[c], b = lower[c];

					mixed[c] = a == b ? a : blend(a, b, weight);           /* (most of a screen is the same as next to it) */
				}
				from = blendRow;
			}
		} else {
			from = (const uint32_t *) (pixels + (size_t) (sy + (int64_t) (y - py0) * sh / (py1 - py0)) * stride);
		}
		if (fDiff) {
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t value = filter ? blend(from[fColumn[x]], from[fColumn[x] + (fColumnWeight[x] != 0)], fColumnWeight[x]) :
				    from[fColumn[x]];
				value = dim_pixel(value, job->gain);

				if (to[x] != value) {
					fDiffPixels++;
					fDiffLeft = (uint32_t) x < fDiffLeft ? (uint32_t) x : fDiffLeft;
					fDiffRight = (uint32_t) x > fDiffRight ? (uint32_t) x : fDiffRight;
					fDiffTop = (uint32_t) y < fDiffTop ? (uint32_t) y : fDiffTop;
					fDiffBottom = (uint32_t) y > fDiffBottom ? (uint32_t) y : fDiffBottom;
				}
			}
		}
		if (job->gain != 256) {
			int32_t x = cx0;
			if (x < cx1 && ((uintptr_t)(to + x) & 7)) {
				uint32_t c0 = fColumn[x];
				uint32_t v0 = filter ? filtered_pixel(from, c0, fColumnWeight[x]) : from[c0];
				to[x++] = dim_pixel(v0, job->gain);
			}
			for (; x + 1 < cx1; x += 2) {
				uint32_t c0 = fColumn[x], c1 = fColumn[x + 1];
				uint32_t v0 = filter ? filtered_pixel(from, c0, fColumnWeight[x]) : from[c0];
				uint32_t v1 = filter ? filtered_pixel(from, c1, fColumnWeight[x + 1]) : from[c1];
				uint64_t pair = dim_pixel(v0, job->gain);
				pair |= (uint64_t)dim_pixel(v1, job->gain) << 32;
				memcpy(to + x, &pair, sizeof(pair));
			}
			if (x < cx1) {
				uint32_t c0 = fColumn[x];
				uint32_t v0 = filter ? filtered_pixel(from, c0, fColumnWeight[x]) : from[c0];
				to[x] = dim_pixel(v0, job->gain);
			}
		} else if (filter) {
			const uint32_t * __restrict column = fColumn + cx0;
			const uint16_t * __restrict weights = fColumnWeight + cx0;
			uint32_t * __restrict out = to + cx0;

			filtered_row(out, from, column, weights, (uint32_t)(cx1 - cx0));
		} else {
			nearest_row(to + cx0, from, fColumn + cx0, (uint32_t)(cx1 - cx0));
		}
	}
	uint64_t row_end = mach_absolute_time();
	if (row_end - row_last > gap_most) {
		gap_most = row_end - row_last;
	}
	rows_slow += row_end - row_last > ms1;
	if (gap_most > fStatRowGap) {
		fStatRowGap = gap_most;                 /* (racy between the helpers: a statistic) */
	}
	__atomic_fetch_add(&fStatRowsSlow, rows_slow, __ATOMIC_RELAXED);
	__atomic_fetch_add(&fStatRows, (uint32_t) (y1 - y0), __ATOMIC_RELAXED);
}

IOMobileFramebuffer * IOMobileFramebuffer::gBenchSelf;

/*
 * The Exynos display controller (DECON) in MIPI command mode, as the Galaxy A51's boot loader leaves it (dt decon_f:
 * psr_mode 2, trig_mode 0): the panel keeps the picture in its own memory and says when it may be sent a new one (TE);
 * on each TE, while the hardware trigger is enabled and not masked, DECON reads the whole framebuffer and sends it.
 * This driver writing the framebuffer while DECON read it was the tearing. With boot-arg fb_decon_trig=1 the trigger is
 * armed once after each frame is whole and masked again when the transfer has begun, and the next frame waits for that
 * transfer to be done before it is written (as Samsung's dpu20: decon_reg_set_trigger, decon_reg_get_interrupt_and_clear).
 * Registers (cal_9610/regs-decon.h): HW_SW_TRIG_CONTROL 0x70 (HW_TRIG_EN bit 0, HW_TRIG_MASK_DECON bit 4),
 * INTERRUPT_ENABLE 0x40, INTERRUPT_PENDING 0x4c (FRAME_START bit 12, FRAME_DONE bit 13, written 1 to clear), HW_TE_CNT
 * 0x78, FRAME_COUNT 0x2a0. Boot-arg fb_decon=PHYSICAL names the controller; an Exynos 9611 kernel knows its own (0x148b0000).
 */
#define DECON_EXYNOS9611        0x148B0000UL
#define DECON_INT_ENABLE        0x040
#define DECON_INT_PENDING       0x04c
#define DECON_FRAME_START       (1u << 12)
#define DECON_FRAME_DONE        (1u << 13)
#define DECON_TRIG              0x070
#define DECON_HW_TRIG_EN        (1u << 0)
#define DECON_HW_TRIG_MASK      (1u << 4)
#define DECON_TE_CNT            0x078
#define DECON_FRAME_COUNT       0x2a0
#define DECON_WAIT_MS           50
#define DECON_SHADOW            0x060
#define DECON_SHADOW_GLOBAL     (1u << 31)
#define DECON_SHADOW_WINDOWS    0x3fu                   /* each window's own update, SHADOW_REG_UPDATE_REQ_FOR_DECON */
#define IDMA_ENABLE_REG         0x000
#define  IDMA_SFR_UPDATE_FORCE  (1u << 4)
#define IDMA_IRQ_REG            0x004
#define  IDMA_IRQ_ERRORS        ((1u << 24) | (1u << 23) | (1u << 22) | (1u << 21) | (1u << 19) | (1u << 17))
#define  IDMA_IRQ_PENDING       (0x1FBu << 16)
#define IDMA_IN_CON_REG         0x008
#define IDMA_OUT_CON_REG        0x00C
#define IDMA_SRC_SIZE_REG       0x010
#define IDMA_SRC_OFFSET_REG     0x014
#define IDMA_IMG_SIZE_REG       0x018
#define IDMA_BASE_ADDR_Y        0x040
#define IDMA_IN_REQ_DEST_REG    0x068                   /* cal_9610/regs-dpp.h: IDMA_IN_REQ_DEST */
#define IDMA_CFG_ERR_STATE_REG  0x870
#define IDMA_ACTIVE             0x800                   /* the channel's active registers, the ones it reads by (dma_dump_regs) */

#define DECON_GLOBAL_CONTROL    0x000
#define DECON_DATA_PATH_0       0x214
#define DECON_DATA_PATH_1       0x218
#define DECON_SHADOW_REGS       0x7000

#define DPP_ENABLE_REG          0x0000
#define  DPP_SFR_UPDATE_FORCE   (1u << 4)
#define  DPP_ENABLE_COPIED      ((7u << 8) | (1u << 5) | (1u << 3))
#define DPP_IRQ_REG             0x0004
#define  DPP_IRQ_CONFIG_ERROR   (1u << 21)
#define  DPP_IRQ_PENDING        (0x21u << 16)
#define DPP_IN_CON_REG          0x0008
#define DPP_IMG_SIZE_REG        0x0018
#define DPP_SCALED_IMG_SIZE_REG 0x002C
#define DPP_MAIN_H_RATIO_REG    0x0044
#define DPP_MAIN_V_RATIO_REG    0x0048
#define DPP_V_COEF(n, s, x)     (0x200 + (n) * 0x4 + (s) * 0x24 + (x) * 0x200)
#define DPP_H_COEF(n, s, x)     (0x290 + (n) * 0x4 + (s) * 0x24 + (x) * 0x200)
#define DPP_POSITION_REG(i)     (0x05B0 + 4 * (i))
#define DPP_DYNAMIC_GATING_REG  0x0A54
#define DPP_CFG_ERR_STATE_REG   0x0D08

#define SCALER_CH               1u                      /* A51 dpp1 (0x14883000 / 0x14896000, attr=0x500f6): VGRFS scaler */

static const int16_t scalerBicubic[9][4] = {
	{    0,  512,    0,    0 },
	{  -14,  507,   20,   -1 },
	{  -24,  494,   46,   -4 },
	{  -32,  472,   79,   -7 },
	{  -36,  444,  116,  -12 },
	{  -38,  410,  157,  -17 },
	{  -38,  372,  200,  -22 },
	{  -35,  331,  244,  -28 },
	{  -32,  288,  288,  -32 },
};

static vm_offset_t
deconRegisters(void)
{
	char version[128] = "";
	uint64_t physical = gDeconPhysical;

	/* The loader selects the A51 from this firmware framebuffer. A short
	 * hakios_kver is a build label and need not contain the SoC name. */
	if (physical == 0 && vinfo.v_physaddr == 0xca000000ULL &&
	    vinfo.v_width == 1080 && vinfo.v_height == 2400 && vinfo.v_depth == 32) {
		physical = DECON_EXYNOS9611;
	}
	if (physical == 0 && PE_parse_boot_argn("hakios_kver", version, sizeof(version)) &&
	    strnstr(version, "-exynos9611-", sizeof(version)) != NULL) {
		physical = DECON_EXYNOS9611;
	}
	return physical != 0 ? ml_io_map((vm_offset_t) physical, 0x1000) : 0;
}

static inline uint32_t
deconRead(vm_offset_t d, uint32_t offset)
{
	return *(volatile uint32_t *)(d + offset);
}

static inline void
deconWrite(vm_offset_t d, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(d + offset) = value;
	__asm__ volatile ("dsb sy");
}

/* Wait (spinning, in steps of 50 us) for an interrupt-pending bit; false after DECON_WAIT_MS. */
static bool
deconWaitPending(vm_offset_t d, uint32_t bit)
{
	for (uint32_t us = 0; us < DECON_WAIT_MS * 1000; us += 50) {
		if (deconRead(d, DECON_INT_PENDING) & bit) {
			return true;
		}
		IODelay(50);
	}
	return false;
}

/*
 * Before a frame is written: a transfer since the last frame was armed has to be over (on this panel FRAME_START comes
 * with FRAME_DONE, near the transfer's end, so "done" is the one waited for), and then the trigger is masked, so that no
 * TE starts a transfer while the frame is written. (Waiting for the transfer right after arming it, as at first, made
 * each frame wait out a TE and a transfer before the next could be written: 34 ms a frame, 16 November.)
 */
void
IOMobileFramebuffer::deconBefore(void)
{
	if (fDouble && fDoubleCount == 3) {
		/*
		 * Three buffers: the frame goes into the one the channel neither reads (its active address, IDMA + 0x840) nor is
		 * to read next (the address last written, 0x40, until DECON takes it at a frame's start) -- at once. With two the
		 * frame waited first for the last switch to be taken: 7.3 ms of most frames on the A51, while CoreAnimation's
		 * surface stayed held (17 November).
		 */
		uint32_t active = *(volatile uint32_t *)(fDoubleIdma + IDMA_ACTIVE + IDMA_BASE_ADDR_Y);
		uint32_t requested = *(volatile uint32_t *)(fDoubleIdma + IDMA_BASE_ADDR_Y);
		__atomic_store_n(&gDeconActiveAddr, active, __ATOMIC_RELAXED);
		__atomic_store_n(&gDeconRequestedAddr, requested, __ATOMIC_RELAXED);
		static uint32_t previousActive;
		if (active != previousActive && (active == fDoublePhys[0] || active == fDoublePhys[1] || active == fDoublePhys[2])) {
			if (previousActive) __atomic_fetch_add(&gActiveChanges, 1u, __ATOMIC_RELAXED);
			previousActive = active;
		}
		unsigned i = 0;

		while (i < 2 && (fDoublePhys[i] == active || fDoublePhys[i] == requested)) {
			i++;
		}
		fDoubleNext = i;
		fBase = fDoubleBase[i];
		return;
	}
	if (fDouble) {
		/* the last frame's buffer is DECON's once the shadow update has happened (at a frame's start): the other is free */
		if (fDoublePending) {
			bool applied = false;
			for (uint32_t us = 0; us < DECON_WAIT_MS * 1000; us += 50) {
				if (!(deconRead(fDecon, DECON_SHADOW) & (DECON_SHADOW_GLOBAL | DECON_SHADOW_WINDOWS))) {
					applied = true;
					break;
				}
				IODelay(50);
			}
			fDoubleLate += !applied;
			fDoublePending = false;
			/*
			 * ... and the channel's own active address has to be the new buffer's as well, or the one about to be written
			 * is still being read (a tear where the writing overtakes the transfer)
			 */
			volatile uint32_t * active = (volatile uint32_t *)(fDoubleIdma + IDMA_ACTIVE + IDMA_BASE_ADDR_Y);
			/* (only while it reads the other buffer by name: should 0x840 be something else here, nothing waits) */
			if (!fDoubleUnchecked && *active == fDoublePhys[1 - fDoubleShown]) {
				uint64_t began = mach_absolute_time();
				uint32_t us = 0;

				fDoubleNotYet++;
				for (; us < 20000 && *active == fDoublePhys[1 - fDoubleShown]; us += 25) {
					IODelay(25);
				}
				if (*active == fDoublePhys[1 - fDoubleShown]) {
					fDoubleNever++;
					if (++fDoubleNeverRun >= 8) {
						fDoubleUnchecked = true;
						IOLog("MiniIOMobileFramebuffer: fb_decon_double: the channel's active address (%#x) did not follow 8 "
						    "switches in a row: no longer waited for\n", *active);
					}
				} else {
					fDoubleNeverRun = 0;
				}
				fDoubleNotYetTime += mach_absolute_time() - began;
			}
		}
		fBase = fDoubleBase[1 - fDoubleShown];
		return;
	}
	if (!fDeconTrig) {
		return;
	}
	if (fDeconArmed) {
		uint64_t began = mach_absolute_time();
		if (!deconWaitPending(fDecon, DECON_FRAME_DONE)) {
			/* nothing sent 50 ms after it was armed: the trigger is left as the boot loader had it, and this stops */
			fDeconTrig = false;
			fDeconLate++;
			IOLog("MiniIOMobileFramebuffer: fb_decon_trig: no transfer done %u ms after the trigger was armed (trigger control %#x, "
			    "pending %#x): DECON is left sending on every TE, frames are no longer timed by it\n", DECON_WAIT_MS,
			    deconRead(fDecon, DECON_TRIG), deconRead(fDecon, DECON_INT_PENDING));
			return;
		}
		fDeconWaitTime += mach_absolute_time() - began;
		fDeconWaitDone++;
		fDeconFrames++;
	}
	uint32_t te0 = deconRead(fDecon, DECON_TE_CNT) & 0xffff;
	deconWrite(fDecon, DECON_TRIG, (deconRead(fDecon, DECON_TRIG) & ~DECON_HW_TRIG_EN) | DECON_HW_TRIG_MASK);
	deconWrite(fDecon, DECON_INT_PENDING, DECON_FRAME_START | DECON_FRAME_DONE);
	/*
	 * A transfer takes most of a refresh: "done" comes close to the next TE, and a TE that came between it and the mask
	 * above started one more, which then read the framebuffer while the next frame was written (1 frame in 10 seen torn,
	 * 16 November). If the TE count moved since "done", that transfer is waited out before anything is written.
	 */
	if ((deconRead(fDecon, DECON_TE_CNT) & 0xffff) != te0) {
		/* (at most 20 ms, a transfer and some: a TE that came just after the mask started nothing, and nothing ends) */
		fDeconExtra++;
		for (uint32_t us = 0; us < 20000 && !(deconRead(fDecon, DECON_INT_PENDING) & DECON_FRAME_DONE); us += 50) {
			IODelay(50);
		}
		deconWrite(fDecon, DECON_INT_PENDING, DECON_FRAME_START | DECON_FRAME_DONE);
	}
	fDeconArmed = false;
}

/* After: the frame is whole, the trigger armed -- sent at the next TE, and at every TE after until the next frame (the
 * same whole picture again, which is harmless), with no waiting here. */
void
IOMobileFramebuffer::deconAfter(void)
{
	if (fDouble && fDoubleCount == 3) {
		/*
		 * Handed over at once, taken at the next frame's start: one handed over before and not taken yet is replaced (it is
		 * older; its buffer is not read, and is free again)
		 */
		__asm__ volatile ("dsb sy");                    /* (the frame's writes out of the write-combining buffers first) */
		fDoubleReplaced += (deconRead(fDecon, DECON_SHADOW) & DECON_SHADOW_GLOBAL) != 0;
		*(volatile uint32_t *)(fDoubleIdma + IDMA_BASE_ADDR_Y) = fDoublePhys[fDoubleNext];
		deconWrite(fDecon, DECON_SHADOW, deconRead(fDecon, DECON_SHADOW) | DECON_SHADOW_WINDOWS | DECON_SHADOW_GLOBAL);
		fDoubleShown = fDoubleNext;
		fDoubleSwaps++;
		__atomic_store_n(&gDeconShown, fDoubleShown, __ATOMIC_RELAXED);
		__atomic_store_n(&gDeconSwaps, fDoubleSwaps, __ATOMIC_RELAXED);
		__atomic_store_n(&gDeconReplaced, fDoubleReplaced, __ATOMIC_RELAXED);
		return;
	}
	if (fDouble) {
		/* the written buffer to the input channel, taken at the next frame's start (DECON's global shadow update) */
		unsigned next = 1 - fDoubleShown;
		__asm__ volatile ("dsb sy");                    /* (the frame's writes out of the write-combining buffers first) */
		if (gDeconSwitchIdle) {
			/*
			 * (a test, fb_decon_switch_idle=1: the address written only between a transfer's end and the next TE, in case
			 * the DPP channel takes it at once rather than at the next frame's start -- a transfer is 13 ms of a 16.7 ms
			 * refresh, so most writes would land inside one; a fixed tear line was seen at 240 frames a second)
			 */
			deconWrite(fDecon, DECON_INT_PENDING, DECON_FRAME_START | DECON_FRAME_DONE);
			for (uint32_t us = 0; us < 20000 && !(deconRead(fDecon, DECON_INT_PENDING) & DECON_FRAME_DONE); us += 25) {
				IODelay(25);
			}
		}
		*(volatile uint32_t *)(fDoubleIdma + IDMA_BASE_ADDR_Y) = fDoublePhys[next];
		__asm__ volatile ("dsb sy");
		fDoubleAtOnce += *(volatile uint32_t *)(fDoubleIdma + IDMA_ACTIVE + IDMA_BASE_ADDR_Y) == fDoublePhys[next];
		/*
		 * The windows' update bits with the global one, as Samsung's driver commits a frame (decon_reg_all_win_shadow_update_req,
		 * then decon_reg_update_req_global): with the global bit alone the channel's active address (IDMA + 0x840) stayed the
		 * boot framebuffer's -- the second buffer was never shown, and every other frame was written into the one being sent
		 * (17 November)
		 */
		deconWrite(fDecon, DECON_SHADOW, deconRead(fDecon, DECON_SHADOW) | DECON_SHADOW_WINDOWS | DECON_SHADOW_GLOBAL);
		fDoubleShown = next;
		fDoublePending = true;
		fDoubleSwaps++;
		__atomic_store_n(&gDeconShown, fDoubleShown, __ATOMIC_RELAXED);
		__atomic_store_n(&gDeconSwaps, fDoubleSwaps, __ATOMIC_RELAXED);
		__atomic_store_n(&gDeconLate, fDoubleLate, __ATOMIC_RELAXED);
		return;
	}
	if (!fDeconTrig) {
		return;
	}
	/* (a transfer while the frame was written -- masked, it should not be -- is a frame that may have come out torn) */
	if (deconRead(fDecon, DECON_INT_PENDING) & (DECON_FRAME_START | DECON_FRAME_DONE)) {
		fDeconTorn++;
	}
	deconWrite(fDecon, DECON_INT_PENDING, DECON_FRAME_START | DECON_FRAME_DONE);
	deconWrite(fDecon, DECON_TRIG, (deconRead(fDecon, DECON_TRIG) & ~DECON_HW_TRIG_MASK) | DECON_HW_TRIG_EN);
	fDeconArmed = true;
}

/*
 * fb_decon_double: two framebuffers. DECON reads the panel's picture through a DPP input channel (IDMA; the dt's dpp
 * nodes: 0x14884000, 0x14883000, 0x14881000, 0x14882000), whose source address is IDMA_IN_BASE_ADDR_Y (0x40), a shadowed
 * register DECON takes at a frame's start once SHADOW_REG_UPDATE_REQ's global bit (0x60, bit 31) is set, and clears the
 * bit when it has (Samsung's dpu20: dpp_reg_configure_params, decon_reg_update_req_global). The trigger is left as the
 * boot loader had it, sending on every TE; a frame is written into the buffer DECON is not reading and handed to it,
 * and the next waits until DECON has taken it: nothing is ever read while it is written, and nothing waits for a
 * transfer. The second buffer is physically contiguous, below 4 GB (the register is 32 bits), write-combined as the
 * first; the channel used is the one whose address is the boot framebuffer's.
 */
void
IOMobileFramebuffer::deconDoubleSetup(void)
{
	static const uint32_t channels[] = { 0x14884000, 0x14883000, 0x14881000, 0x14882000 };
	uint64_t fb = vinfo.v_physaddr, size = round_page_64((uint64_t) vinfo.v_rowbytes * vinfo.v_height);

	for (size_t i = 0; i < sizeof(channels) / sizeof(channels[0]) && fDoubleIdma == 0; i++) {
		vm_offset_t idma = ml_io_map(channels[i], 0x1000);
		if (idma != 0 && *(volatile uint32_t *)(idma + IDMA_BASE_ADDR_Y) == (uint32_t) fb) {
			fDoubleIdma = idma;
		}
	}
	if (fDoubleIdma == 0 || (fb >> 32) != 0) {
		snprintf(fDoubleSaid, sizeof(fDoubleSaid), "no DPP channel reads the boot framebuffer (%#llx): one buffer, as before", fb);
		IOLog("MiniIOMobileFramebuffer: fb_decon_double: %s\n", fDoubleSaid);
		return;
	}
	/*
	 * Boot-arg fb_decon_second=PHYSICAL: the second buffer is memory the firmware keeps aside (on the Galaxy A51, the
	 * second half of UEFI's "Display Reserved", 0xCAA00000): mapped write-combined, nothing allocated. Only memory the
	 * firmware does reserve may be named: the loader gives XNU the largest free block (above 4 GB there) and the rest is
	 * nobody's -- the loader's own allocations included. Without it, an allocation below 4 GB is tried, which finds
	 * nothing where XNU owns no memory below 4 GB (the A51).
	 */
	uint8_t * second = NULL;
	if (gDeconSecond != 0 && (gDeconSecond >> 32) == 0 && (gDeconSecond & PAGE_MASK) == 0) {
		uint64_t second_phys_given = gDeconSecond;
		/*
		 * mapped through IOKit into the kernel's map: ml_io_map_wcomb() takes its addresses from the small I/O map, which
		 * the boot framebuffer's 10 MB nearly fill, and panics when it has no room ("kmem_alloc ... failed with 3", 16 November)
		 */
		IOMemoryDescriptor * physical = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress) second_phys_given,
		    (IOByteCount) size, kIODirectionInOut);
		IOMemoryMap * map = physical != NULL ? physical->createMappingInTask(kernel_task, 0, kIOMapAnywhere |
		    kIOMapWriteCombineCache) : NULL;
		second = map != NULL ? (uint8_t *) map->getVirtualAddress() : NULL;     /* (both kept for good) */
		if (second == NULL) {
			OSSafeReleaseNULL(physical);
			snprintf(fDoubleSaid, sizeof(fDoubleSaid), "fb_decon_second %#llx could not be mapped: one buffer, as before",
			    second_phys_given);
			IOLog("MiniIOMobileFramebuffer: fb_decon_double: %s\n", fDoubleSaid);
			return;
		}
		if (second != NULL) {
			fDoubleBase[0] = fBase;
			fDoublePhys[0] = (uint32_t) fb;
			fDoubleBase[1] = second;
			fDoublePhys[1] = (uint32_t) second_phys_given;
			memcpy(fDoubleBase[1], fDoubleBase[0], (size_t) ((uint64_t) vinfo.v_rowbytes * vinfo.v_height));
			fDoubleCount = 2;
			/* ... and fb_decon_third, the same way (on the A51 0xCB400000, in the 30 MB UEFI keeps from 0xCA000000) */
			if (gDeconThird != 0 && (gDeconThird >> 32) == 0 && (gDeconThird & PAGE_MASK) == 0 &&
			    (gDeconThird >= second_phys_given + size || gDeconThird + size <= second_phys_given) &&
			    (gDeconThird >= fb + size || gDeconThird + size <= fb)) {
				IOMemoryDescriptor * third_md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress) gDeconThird,
				    (IOByteCount) size, kIODirectionInOut);
				IOMemoryMap * third_map = third_md != NULL ? third_md->createMappingInTask(kernel_task, 0, kIOMapAnywhere |
				    kIOMapWriteCombineCache) : NULL;
				if (third_map != NULL) {
					fDoubleBase[2] = (uint8_t *) third_map->getVirtualAddress();
					fDoublePhys[2] = (uint32_t) gDeconThird;
					memcpy(fDoubleBase[2], fDoubleBase[0], (size_t) ((uint64_t) vinfo.v_rowbytes * vinfo.v_height));
					fDoubleCount = 3;
				} else {
					OSSafeReleaseNULL(third_md);
					IOLog("MiniIOMobileFramebuffer: fb_decon_third %#llx could not be mapped: two buffers\n", gDeconThird);
				}
			}
			fDoubleShown = 0;
			fDouble = true;
			fDeconTrig = false;
			for (unsigned p = 0; p < fDoubleCount; p++) {
				fPanelSurf[p] = MiniIOSurfaceCreateWithPhysical(fPanelWidth, fPanelHeight, fRowBytes,
				    FOURCC('B', 'G', 'R', 'A'), fDoublePhys[p]);
				gPanelSids[p] = fPanelSurf[p] != NULL ? fPanelSurf[p]->sid : 0;
				gPanelPhys[p] = fDoublePhys[p];
			}
			gPanelW = fPanelWidth;
			gPanelH = fPanelHeight;
			gPanelIdma = fDoubleIdma;
			__atomic_store_n(&gPanelCount,
			    (fDoubleCount == 3 && gPanelSids[0] && gPanelSids[1] && gPanelSids[2]) ? 3 : 0, __ATOMIC_RELEASE);
			if (fDoubleCount == 3) {
				snprintf(fDoubleSaid, sizeof(fDoubleSaid), "three framebuffers, %#x, %#x and %#x (the firmware's, fb_decon_second "
				    "and fb_decon_third; %llu bytes)", fDoublePhys[0], fDoublePhys[1], fDoublePhys[2], size);
			} else {
				snprintf(fDoubleSaid, sizeof(fDoubleSaid), "two framebuffers, %#x and %#x (the firmware's, fb_decon_second; %llu bytes)",
				    fDoublePhys[0], fDoublePhys[1], size);
			}
			IOLog("MiniIOMobileFramebuffer: fb_decon_double: %s\n", fDoubleSaid);
			return;
		}
	}
	fDoubleMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut |
	    kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache, size, 0x00000000FFFFF000ULL);
	if (fDoubleMemory != NULL) {
		second = (uint8_t *) fDoubleMemory->getBytesNoCopy();
	} else {
		fDoubleMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut |
		    kIOMemoryPhysicallyContiguous, size, 0x00000000FFFFF000ULL);
		IOMemoryMap * map = fDoubleMemory != NULL ? fDoubleMemory->createMappingInTask(kernel_task, 0, kIOMapAnywhere |
		    kIOMapWriteCombineCache) : NULL;
		second = map != NULL ? (uint8_t *) map->getVirtualAddress() : NULL;     /* (the map is kept: never released) */
	}
	uint64_t second_phys = fDoubleMemory != NULL ? fDoubleMemory->getPhysicalAddress() : 0;
	if (second == NULL || second_phys == 0 || (second_phys >> 32) != 0) {
		snprintf(fDoubleSaid, sizeof(fDoubleSaid), "no %llu bytes in one piece below 4 GB (got %s, at %#llx): one buffer, as "
		    "before", size, fDoubleMemory != NULL ? "memory" : "none", second_phys);
		IOLog("MiniIOMobileFramebuffer: fb_decon_double: %s\n", fDoubleSaid);
		OSSafeReleaseNULL(fDoubleMemory);
		return;
	}
	fDoubleBase[0] = fBase;
	fDoublePhys[0] = (uint32_t) fb;
	fDoubleBase[1] = second;
	fDoublePhys[1] = (uint32_t) second_phys;
	memcpy(fDoubleBase[1], fDoubleBase[0], (size_t) ((uint64_t) vinfo.v_rowbytes * vinfo.v_height));
	fDoubleCount = 2;
	fDoubleShown = 0;
	fDouble = true;
	fDeconTrig = false;                             /* (the trigger stays as it was: sending on every TE) */
	snprintf(fDoubleSaid, sizeof(fDoubleSaid), "two framebuffers, %#x and %#x (%llu bytes), through the DPP channel whose "
	    "address was the first", fDoublePhys[0], fDoublePhys[1], size);
	IOLog("MiniIOMobileFramebuffer: fb_decon_double: %s\n", fDoubleSaid);
}

bool
IOMobileFramebuffer::scalerLatchWait(uint32_t mask)
{
	for (uint32_t us = 0; us < DECON_WAIT_MS * 1000; us += 50) {
		if (!(deconRead(fDecon, DECON_SHADOW) & mask)) {
			return true;
		}
		IODelay(50);
	}
	return !(deconRead(fDecon, DECON_SHADOW) & mask);
}

void
IOMobileFramebuffer::scalerSetup(void)
{
	static const struct {
		uint32_t idma;
		uint32_t dpp;
		uint32_t ch;
	} a51Channels[] = {
		{ 0x14884000, 0x14895000, 0 },
		{ 0x14883000, 0x14896000, 1 },
		{ 0x14881000, 0x14891000, 2 },
		{ 0x14882000, 0x14892000, 3 },
	};
	static const uint32_t idmaCopied[] = {
		IDMA_IN_CON_REG, IDMA_OUT_CON_REG, 0x050 /* DEADLOCK_NUM */, 0x054 /* BUS_CON */,
		0x058 /* DYNAMIC_GATING */, 0x05C /* RECOVERY_CTRL */, IDMA_IN_REQ_DEST_REG,
	};
	uint32_t paths0 = deconRead(fDecon, DECON_DATA_PATH_0), paths1 = deconRead(fDecon, DECON_DATA_PATH_1);
	uint32_t w = fWidth, h = fHeight, pw = fPanelWidth, ph = fPanelHeight, a, b;
	uint32_t scanDppPhys = 0;

	if (fDoubleIdma == 0) {
		strlcpy(fScalerWhy, "no S-Boot IDMA channel found", sizeof(fScalerWhy));
		goto refused;
	}
	for (unsigned i = 0; i < sizeof(a51Channels) / sizeof(a51Channels[0]); i++) {
		vm_offset_t idma = ml_io_map(a51Channels[i].idma, 0x1000);
		if (idma != 0 && *(volatile uint32_t *)(idma + IDMA_BASE_ADDR_Y) == (uint32_t) vinfo.v_physaddr) {
			fScanCh = a51Channels[i].ch;
			scanDppPhys = a51Channels[i].dpp;
			break;
		}
	}
	if (scanDppPhys == 0) {
		strlcpy(fScalerWhy, "no DPP matched S-Boot's channel", sizeof(fScalerWhy));
		goto refused;
	}
	fWin = -1;
	for (int win = 0; win < 4; win++) {
		if (paths0 & (1u << (4 * win))) {
			uint32_t ch = (paths1 >> (4 * win)) & 7;
			if (ch == SCALER_CH) {
				snprintf(fScalerWhy, sizeof(fScalerWhy), "window %d reads channel %u already", win, SCALER_CH);
				goto refused;
			}
			if (ch == fScanCh && fWin < 0) {
				fWin = win;
			}
		}
	}
	if (fWin < 0) {
		snprintf(fScalerWhy, sizeof(fScalerWhy), "no enabled window reads channel %u (paths0=%#x paths1=%#x)", fScanCh, paths0, paths1);
		goto refused;
	}
	{
		vm_offset_t dmaCom = ml_io_map(0x14880000, 0x1000);
		if (dmaCom != 0) {
			uint32_t ver = *(volatile uint32_t *)(dmaCom + 0x000);
			uint32_t qch = *(volatile uint32_t *)(dmaCom + 0x00C);
			uint32_t cgen = *(volatile uint32_t *)(dmaCom + 0x014);
			IOLog("MiniIOMobileFramebuffer: fb_scaler: DPU_DMA ver=%#x qch=%#x cgen=%#x\n", ver, qch, cgen);
			if (cgen != 0) {
				*(volatile uint32_t *)(dmaCom + 0x014) = 0;
				__asm__ volatile ("dsb sy");
			}
		}
	}
	fDma5 = ml_io_map(a51Channels[1].idma, 0x1000);
	fDpp5 = ml_io_map(a51Channels[1].dpp, 0x1000);
	fDppT = ml_io_map(scanDppPhys, 0x1000);
	if (fDma5 == 0 || fDpp5 == 0 || fDppT == 0) {
		strlcpy(fScalerWhy, "channel 0 not mapped", sizeof(fScalerWhy));
		goto refused;
	}
	*(volatile uint32_t *)(fDma5 + IDMA_SRC_OFFSET_REG) = 0x00020004;
	*(volatile uint32_t *)(fDpp5 + DPP_IMG_SIZE_REG) = 0x00100020;
	__asm__ volatile ("dsb sy");
	a = *(volatile uint32_t *)(fDma5 + IDMA_SRC_OFFSET_REG);
	b = *(volatile uint32_t *)(fDpp5 + DPP_IMG_SIZE_REG);
	if (a != 0x00020004 || b != 0x00100020) {
		snprintf(fScalerWhy, sizeof(fScalerWhy), "channel 0 registers do not hold what is written (IDMA %#x, DPP %#x)", a, b);
		goto refused;
	}
	if ((*(volatile uint32_t *)(fDoubleIdma + IDMA_SRC_SIZE_REG) & 0xffff) * 4 != fRowBytes) {
		snprintf(fScalerWhy, sizeof(fScalerWhy), "S-Boot's channel size %#x != %u bytes/row",
		    *(volatile uint32_t *)(fDoubleIdma + IDMA_SRC_SIZE_REG), fRowBytes);
		goto refused;
	}

	*(volatile uint32_t *)(fDma5 + IDMA_ENABLE_REG) = *(volatile uint32_t *)(fDoubleIdma + IDMA_ENABLE_REG) & 0xff000200u;
	*(volatile uint32_t *)(fDma5 + IDMA_IRQ_REG) = IDMA_IRQ_PENDING | (*(volatile uint32_t *)(fDoubleIdma + IDMA_IRQ_REG) & 0xffffu);
	for (unsigned i = 0; i < sizeof(idmaCopied) / sizeof(idmaCopied[0]); i++) {
		*(volatile uint32_t *)(fDma5 + idmaCopied[i]) = *(volatile uint32_t *)(fDoubleIdma + idmaCopied[i]);
	}
	*(volatile uint32_t *)(fDma5 + IDMA_SRC_OFFSET_REG) = 0;
	*(volatile uint32_t *)(fDma5 + IDMA_SRC_SIZE_REG) = (h << 16) | w;
	*(volatile uint32_t *)(fDma5 + IDMA_IMG_SIZE_REG) = (h << 16) | w;
	*(volatile uint32_t *)(fDma5 + IDMA_BASE_ADDR_Y) = (uint32_t) vinfo.v_physaddr;

	*(volatile uint32_t *)(fDpp5 + DPP_ENABLE_REG) = *(volatile uint32_t *)(fDppT + DPP_ENABLE_REG) & DPP_ENABLE_COPIED;
	*(volatile uint32_t *)(fDpp5 + DPP_IRQ_REG) = DPP_IRQ_PENDING | (*(volatile uint32_t *)(fDppT + DPP_IRQ_REG) & 0xffffu);
	*(volatile uint32_t *)(fDpp5 + DPP_IN_CON_REG) = *(volatile uint32_t *)(fDppT + DPP_IN_CON_REG);
	for (uint32_t r = 0x30; r <= 0x40; r += 4) {
		*(volatile uint32_t *)(fDpp5 + r) = *(volatile uint32_t *)(fDppT + r);
	}
	*(volatile uint32_t *)(fDpp5 + DPP_DYNAMIC_GATING_REG) = *(volatile uint32_t *)(fDppT + DPP_DYNAMIC_GATING_REG);
	*(volatile uint32_t *)(fDpp5 + DPP_IMG_SIZE_REG) = (h << 16) | w;
	*(volatile uint32_t *)(fDpp5 + DPP_SCALED_IMG_SIZE_REG) = (ph << 16) | pw;
	*(volatile uint32_t *)(fDpp5 + DPP_MAIN_H_RATIO_REG) = (uint32_t) (((uint64_t) w << 20) / pw);
	*(volatile uint32_t *)(fDpp5 + DPP_MAIN_V_RATIO_REG) = (uint32_t) (((uint64_t) h << 20) / ph);
	for (unsigned n = 0; n < 9; n++) {
		for (unsigned x = 0; x < 2; x++) {
			for (unsigned t = 0; t < 4; t++) {
				*(volatile uint32_t *)(fDpp5 + DPP_V_COEF(n, t, x)) = (uint32_t) scalerBicubic[n][t] & 0x7ff;
			}
			for (unsigned t = 0; t < 8; t++) {
				*(volatile uint32_t *)(fDpp5 + DPP_H_COEF(n, t, x)) =
				    (uint32_t) (t >= 2 && t <= 5 ? scalerBicubic[n][t - 2] : 0) & 0x7ff;
			}
		}
	}
	for (unsigned i = 0; i < 4; i++) {
		*(volatile uint32_t *)(fDpp5 + DPP_POSITION_REG(i)) = 0;
	}
	__asm__ volatile ("dsb sy");
	*(volatile uint32_t *)(fDma5 + IDMA_ENABLE_REG) |= IDMA_SFR_UPDATE_FORCE;
	*(volatile uint32_t *)(fDpp5 + DPP_ENABLE_REG) |= DPP_SFR_UPDATE_FORCE;
	__asm__ volatile ("dsb sy");
	fScalerReady = true;
	snprintf(fScalerLog, sizeof(fScalerLog),
	    "ch%u win%d (S-Boot ch%u) %ux%u->%ux%u ratios=%#x/%#x paths0=%#x paths1=%#x paths2=%#x win0=%#x win1=%#x "
	    "SB_IDMA(en=%#x in=%#x out=%#x req=%#x) SB_DPP(en=%#x in=%#x) "
	    "D0_IDMA(en=%#x in=%#x cfg=%#x) D0_DPP(en=%#x in=%#x cfg=%#x)",
	    SCALER_CH, fWin, fScanCh, w, h, pw, ph,
	    *(volatile uint32_t *)(fDpp5 + DPP_MAIN_H_RATIO_REG), *(volatile uint32_t *)(fDpp5 + DPP_MAIN_V_RATIO_REG),
	    paths0, paths1, deconRead(fDecon, 0x230),
	    deconRead(fDecon, 0x1000 + fWin * 0x30), deconRead(fDecon, 0x1004 + fWin * 0x30),
	    *(volatile uint32_t *)(fDoubleIdma + IDMA_ENABLE_REG), *(volatile uint32_t *)(fDoubleIdma + IDMA_IN_CON_REG),
	    *(volatile uint32_t *)(fDoubleIdma + IDMA_OUT_CON_REG), *(volatile uint32_t *)(fDoubleIdma + IDMA_IN_REQ_DEST_REG),
	    *(volatile uint32_t *)(fDppT + DPP_ENABLE_REG), *(volatile uint32_t *)(fDppT + DPP_IN_CON_REG),
	    *(volatile uint32_t *)(fDma5 + IDMA_ENABLE_REG), *(volatile uint32_t *)(fDma5 + IDMA_IN_CON_REG),
	    *(volatile uint32_t *)(fDma5 + IDMA_CFG_ERR_STATE_REG),
	    *(volatile uint32_t *)(fDpp5 + DPP_ENABLE_REG), *(volatile uint32_t *)(fDpp5 + DPP_IN_CON_REG),
	    *(volatile uint32_t *)(fDpp5 + DPP_CFG_ERR_STATE_REG));
	IOLog("MiniIOMobileFramebuffer: fb_scaler: %s\n", fScalerLog);
	return;
refused:
	IOLog("MiniIOMobileFramebuffer: fb_scaler: not used: %s\n", fScalerWhy);
}

bool
IOMobileFramebuffer::scalerFits(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	MiniIOSurface * s = surfaces[0];
	int32_t src[4], dst[4];

	if (!fScalerReady || s == NULL || swapWord(swap, SWAP_SURFACE(1)) != 0 ||
	    swapWord(swap, SWAP_SURFACE(2)) != 0 || swapWord(swap, SWAP_SURFACE(3)) != 0) {
		return false;
	}
	memcpy(src, swap + SWAP_SOURCE(0), sizeof(src));
	memcpy(dst, swap + SWAP_DEST(0), sizeof(dst));

	const char *why = s->phys == 0 ? "its memory is not in one piece" :
	    s->info.planeCount != 0 || s->info.bytesPerElement != 4 || s->info.pixelFormat != 0x42475241 ? "not BGRA" :
	    s->info.width != fWidth || s->info.height != fHeight ? "not the display's size" :
	    s->info.bytesPerRow % 16 != 0 || s->info.bytesPerRow / 4 < fWidth || s->info.bytesPerRow / 4 > 0x3fff ? "its rows" :
	    s->phys + s->info.offset + (uint64_t) s->info.bytesPerRow * fHeight > (1ULL << 32) ? "above 4 GB" :
	    src[0] != 0 || src[1] != 0 || src[2] != (int32_t) fWidth || src[3] != (int32_t) fHeight ? "a part of it" :
	    dst[0] != 0 || dst[1] != 0 || dst[2] != (int32_t) fWidth || dst[3] != (int32_t) fHeight ? "not the whole screen" : NULL;

	if (why != NULL) {
		static const char *said[8];
		unsigned i = 0;

		while (i < 8 && said[i] != NULL && said[i] != why) {
			i++;
		}
		if (i < 8 && said[i] == NULL) {
			said[i] = why;
			IOLog("MiniIOMobileFramebuffer: fb_scaler: surface %u (%ux%u '%.4s', %u bytes/row, at %#llx) by CPU: %s\n",
			    s->sid, s->info.width, s->info.height, (const char *) &s->info.pixelFormat, s->info.bytesPerRow, s->phys, why);
		}
		return false;
	}
	return true;
}

bool
IOMobileFramebuffer::scalerWait(void)
{
	uint32_t mask = DECON_SHADOW_GLOBAL | (1u << fWin), irq, dppIrq, cfg, idmaCfg, inUse, pathInUse;
	uint64_t began = mach_absolute_time();
	bool taken;

	if (!fScanPending) {
		return true;
	}
	taken = scalerLatchWait(mask);
	fStatScanWait += mach_absolute_time() - began;
	fScanPending = false;
	irq = *(volatile uint32_t *)(fDma5 + IDMA_IRQ_REG);
	dppIrq = *(volatile uint32_t *)(fDpp5 + DPP_IRQ_REG);
	cfg = *(volatile uint32_t *)(fDpp5 + DPP_CFG_ERR_STATE_REG);
	idmaCfg = *(volatile uint32_t *)(fDma5 + IDMA_CFG_ERR_STATE_REG);
	inUse = *(volatile uint32_t *)(fDma5 + IDMA_ACTIVE + IDMA_BASE_ADDR_Y);
	pathInUse = deconRead(fDecon, DECON_SHADOW_REGS + DECON_DATA_PATH_1);
	if (fStatScan <= 3 || !taken || (irq & IDMA_IRQ_ERRORS) || (dppIrq & DPP_IRQ_CONFIG_ERROR) || (cfg & 0x1f) || (idmaCfg & 0x7ff)) {
		uint64_t since;

		absolutetime_to_nanoseconds(mach_absolute_time() - fScanStart, &since);
		IOLog("MiniIOMobileFramebuffer: fb_scaler: frame %u %s after %llu us: IDMA irq %#x cfg %#x, base %#x (asked %#x); "
		    "DPP irq %#x cfg %#x; paths %#x; global %#x\n",
		    fStatScan, taken ? "taken" : "NOT taken", since / 1000, irq, idmaCfg, inUse, fScanAsked, dppIrq, cfg,
		    pathInUse, deconRead(fDecon, DECON_GLOBAL_CONTROL));
	}
	if ((irq & IDMA_IRQ_ERRORS) || (dppIrq & DPP_IRQ_CONFIG_ERROR) || (cfg & 0x1f) || (idmaCfg & 0x7ff)) {
		char why[140];

		snprintf(why, sizeof(why), "ch %u error (IDMA irq %#x cfg %#x, DPP irq %#x cfg %#x)", SCALER_CH, irq, idmaCfg, dppIrq, cfg);
		scalerOff(why, true);
		return false;
	}
	if (!taken) {
		if (++fStatScanNotTaken >= 3) {
			scalerOff("the switch is not taken", true);
			return false;
		}
		return true;
	}
	if (fScanShown != NULL) {
		MiniIOSurfaceUse(fScanShown, -1);
		MiniIOSurfaceDrop(fScanShown);
	}
	fScanShown = fScanNext;
	fScanNext = NULL;
	return true;
}

void
IOMobileFramebuffer::scalerShow(MiniIOSurface * s)
{
	uint32_t base = (uint32_t) (s->phys + s->info.offset);

	if (!scalerWait()) {
		return;
	}
	*(volatile uint32_t *)(fDma5 + IDMA_BASE_ADDR_Y) = base;
	*(volatile uint32_t *)(fDma5 + IDMA_SRC_SIZE_REG) = (fHeight << 16) | (s->info.bytesPerRow / 4);
	if (!fScalerOn) {
		uint32_t paths1 = deconRead(fDecon, DECON_DATA_PATH_1);

		__asm__ volatile ("dsb sy");
		*(volatile uint32_t *)(fDma5 + IDMA_ENABLE_REG) |= IDMA_SFR_UPDATE_FORCE;
		deconWrite(fDecon, DECON_DATA_PATH_1, (paths1 & ~(7u << (4 * fWin))) | (SCALER_CH << (4 * fWin)));
		IOLog("MiniIOMobileFramebuffer: fb_scaler: on: window %d reads channel %u (surface %u at %#x, %u bytes/row)\n",
		    fWin, SCALER_CH, s->sid, base, s->info.bytesPerRow);
	}
	__asm__ volatile ("dsb sy");
	deconWrite(fDecon, DECON_SHADOW, deconRead(fDecon, DECON_SHADOW) | DECON_SHADOW_GLOBAL | (1u << fWin));
	if (fScanNext != NULL) {
		MiniIOSurfaceUse(fScanNext, -1);
		MiniIOSurfaceDrop(fScanNext);
	}
	fScanNext = MiniIOSurfaceCopy(s->sid);
	MiniIOSurfaceUse(fScanNext, 1);
	fScanAsked = base;
	fScanStart = mach_absolute_time();
	fScanPending = true;
	fScalerOn = true;
	fStatScan++;
	(void) scalerWait();
}

void
IOMobileFramebuffer::scalerOff(const char * why, bool forever)
{
	if (forever && fScalerReady) {
		fScalerReady = false;
		strlcpy(fScalerWhy, why, sizeof(fScalerWhy));
		IOLog("MiniIOMobileFramebuffer: fb_scaler: off for the rest of this boot: %s\n", why);
	}
	if (!fScalerOn) {
		return;
	}
	uint32_t paths1 = deconRead(fDecon, DECON_DATA_PATH_1), mask = DECON_SHADOW_GLOBAL | (1u << fWin);

	deconWrite(fDecon, DECON_DATA_PATH_1, (paths1 & ~(7u << (4 * fWin))) | (fScanCh << (4 * fWin)));
	deconWrite(fDecon, DECON_SHADOW, deconRead(fDecon, DECON_SHADOW) | mask);
	scalerLatchWait(mask);
	if (fScanShown != NULL) {
		MiniIOSurfaceUse(fScanShown, -1);
		MiniIOSurfaceDrop(fScanShown);
		fScanShown = NULL;
	}
	if (fScanNext != NULL) {
		MiniIOSurfaceUse(fScanNext, -1);
		MiniIOSurfaceDrop(fScanNext);
		fScanNext = NULL;
	}
	fScanPending = false;
	fScalerOn = false;
	if (forever) {
		IOLog("MiniIOMobileFramebuffer: fb_scaler: window %d back on channel %u (%s)\n", fWin, fScanCh, why);
	}
}

void
IOMobileFramebuffer::deconProbeMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->deconProbe();
}

/* What DECON is doing, looked at 100 s after the start (the phone's log keeps only its last minutes); reads, and the
 * pending bits cleared (written 1) to see how they come back when DECON is not under this driver's trigger. */
void
IOMobileFramebuffer::deconProbe(void)
{
	vm_offset_t d = fDecon;

	IOSleep(5000);
	if (gScaler && !fScalerReady) {
		IOLockLock(fLock);
		scalerSetup();
		IOLockUnlock(fLock);
	}
	IOSleep(95000);
	{
		/* the DPP input channels: which reads what (fb_decon_double) */
		static const uint32_t channels[] = { 0x14884000, 0x14883000, 0x14881000, 0x14882000 };
		char line[300] = "";
		size_t at = 0;
		for (size_t i = 0; i < sizeof(channels) / sizeof(channels[0]); i++) {
			vm_offset_t idma = ml_io_map(channels[i], 0x1000);
			at += (size_t) snprintf(line + at, sizeof(line) - at, " %#x: enable %#x address %#x;", channels[i],
			    idma ? *(volatile uint32_t *)(idma + IDMA_ENABLE_REG) : 0, idma ? *(volatile uint32_t *)(idma + IDMA_BASE_ADDR_Y) : 0);
		}
		IOLog("MiniIOMobileFramebuffer: fb_decon: DPP channels:%s shadow update %#x; boot framebuffer %#llx\n", line,
		    deconRead(d, DECON_SHADOW), (uint64_t) vinfo.v_physaddr);
		if (fDoubleSaid[0]) {
			IOLog("MiniIOMobileFramebuffer: fb_decon_double: at the start: %s\n", fDoubleSaid);
		} else if (gDeconDouble) {
			IOLog("MiniIOMobileFramebuffer: fb_decon_double: asked for, but never set up\n");
		}
	}
	{
		/*
		 * How long a transfer to the panel takes: from a TE (HW_TE_CNT moving) to FRAME_DONE, 20 times. A panel in command mode
		 * shows its own memory from the TE on while the transfer fills it; a transfer about as long as the panel's scan
		 * lets the scan overtake it somewhere -- a fixed tear line that no buffering of ours can prevent (seen at 240
		 * frames a second, 16 November). Reads, and the pending bits cleared (written 1); needs the trigger sending on
		 * every TE (with fb_decon_double it is; with fb_decon_trig it is not, and this says so).
		 */
		uint64_t ns_min = ~0ULL, ns_max = 0, ns_sum = 0, period_sum = 0, last_te_at = 0, limit;
		uint32_t got = 0, periods = 0;
		nanoseconds_to_absolutetime(40 * NSEC_PER_MSEC, &limit);
		for (int i = 0; i < 20; i++) {
			uint32_t te = deconRead(d, DECON_TE_CNT) & 0xffff;
			uint64_t t0 = mach_absolute_time();
			while ((deconRead(d, DECON_TE_CNT) & 0xffff) == te && mach_absolute_time() - t0 < limit) {
			}
			uint64_t te_at = mach_absolute_time();
			deconWrite(d, DECON_INT_PENDING, DECON_FRAME_START | DECON_FRAME_DONE);
			if (last_te_at != 0) {
				period_sum += te_at - last_te_at;
				periods++;
			}
			last_te_at = te_at;
			while (!(deconRead(d, DECON_INT_PENDING) & DECON_FRAME_DONE) && mach_absolute_time() - te_at < limit) {
			}
			uint64_t done_at = mach_absolute_time(), ns;
			if (done_at - te_at >= limit) {
				continue;
			}
			absolutetime_to_nanoseconds(done_at - te_at, &ns);
			ns_min = ns < ns_min ? ns : ns_min;
			ns_max = ns > ns_max ? ns : ns_max;
			ns_sum += ns;
			got++;
		}
		uint64_t period_ns = 0;
		if (periods != 0) {
			absolutetime_to_nanoseconds(period_sum / periods, &period_ns);
		}
		/* the DSI controller as the boot loader set it (dt dsim@0x148E0000; its PLL and lane settings, for the link's speed) */
		vm_offset_t dsim = ml_io_map(0x148E0000, 0x1000);
		if (dsim != 0) {
			char words[64 * 9 + 1] = "";
			size_t at = 0;
			for (uint32_t off = 0; off < 0x100; off += 4) {
				at += (size_t) snprintf(words + at, sizeof(words) - at, " %08x", *(volatile uint32_t *)(dsim + off));
			}
			IOLog("MiniIOMobileFramebuffer: fb_decon: DSIM 0x148e0000 0x00-0xfc:%s\n", words);
		}
		IOLog("MiniIOMobileFramebuffer: fb_decon: a transfer to the panel, TE to FRAME_DONE: %u of 20 seen; %llu us at the least, "
		    "%llu on the average, %llu at the most; TEs %llu us apart (trigger control %#x)\n", got,
		    got ? ns_min / 1000 : 0, got ? ns_sum / got / 1000 : 0, ns_max / 1000, period_ns / 1000, deconRead(d, DECON_TRIG));
	}
	if (fDouble) {
		/*
		 * Every transfer for 30 s from 110 s on, while frames are being drawn: idle, a transfer is 13.0 ms to the
		 * microsecond; one that DECON is slowed in (its reads of memory against the copy's writes and the GPU) would let
		 * the panel's scan overtake it -- the fixed tear line seen at 40-45% of the panel's height (16 November).
		 * Spinning on one processor meanwhile.
		 */
		uint32_t buckets[12] = { 0 }, seen = 0, missed = 0;
		uint64_t worst = 0, limit, window, began_at;
		IOSleep(10000);
		nanoseconds_to_absolutetime(40 * NSEC_PER_MSEC, &limit);
		nanoseconds_to_absolutetime(30 * NSEC_PER_SEC, &window);
		began_at = mach_absolute_time();
		while (mach_absolute_time() - began_at < window) {
			uint32_t te = deconRead(d, DECON_TE_CNT) & 0xffff;
			uint64_t t0 = mach_absolute_time();
			while ((deconRead(d, DECON_TE_CNT) & 0xffff) == te && mach_absolute_time() - t0 < limit) {
			}
			uint64_t te_at = mach_absolute_time(), ns;
			deconWrite(d, DECON_INT_PENDING, DECON_FRAME_START | DECON_FRAME_DONE);
			while (!(deconRead(d, DECON_INT_PENDING) & DECON_FRAME_DONE) && mach_absolute_time() - te_at < limit) {
			}
			uint64_t done_at = mach_absolute_time();
			if (done_at - te_at >= limit) {
				missed++;
				continue;
			}
			absolutetime_to_nanoseconds(done_at - te_at, &ns);
			worst = ns > worst ? ns : worst;
			unsigned ms = (unsigned) (ns / 1000000);
			buckets[ms < 10 ? 0 : ms - 10 < 11 ? ms - 10 : 11]++;
			seen++;
		}
		IOLog("MiniIOMobileFramebuffer: fb_decon: transfers while drawing, 30 s: %u (%u not done in 40 ms); under 11 ms %u, "
		    "11 ms %u, 12 ms %u, 13 ms %u, 14 ms %u, 15 ms %u, 16 ms %u, 17-20 ms %u, longer %u; the longest %llu us\n", seen,
		    missed, buckets[0], buckets[1], buckets[2], buckets[3], buckets[4], buckets[5], buckets[6],
		    buckets[7] + buckets[8] + buckets[9] + buckets[10], buckets[11], worst / 1000);
	}
	while (fDouble) {
		uint32_t waits, timeouts;
		uint64_t waited;

		MiniIOSurfaceShownStats(&waits, &waited, &timeouts);
		uint64_t notYetUs;

		absolutetime_to_nanoseconds(fDoubleNotYetTime, &notYetUs);
		notYetUs /= 1000;
		IOLog("MiniIOMobileFramebuffer: fb_decon_double: the channel's own address, 30 s: taken as soon as written %u times; "
		    "not yet the shown buffer's when DECON's update was done %u times (%llu us each, %u never within 20 ms); active now %#x\n",
		    fDoubleAtOnce, fDoubleNotYet, fDoubleNotYet != 0 ? notYetUs / fDoubleNotYet : 0, fDoubleNever,
		    *(volatile uint32_t *)(fDoubleIdma + IDMA_ACTIVE + IDMA_BASE_ADDR_Y));
		if (fDoubleCount == 3) {
			IOLog("MiniIOMobileFramebuffer: fb_decon_double: three buffers, 30 s: %u frames replaced before DECON took them\n",
			    fDoubleReplaced);
			fDoubleReplaced = 0;
		}
		fDoubleAtOnce = fDoubleNotYet = fDoubleNever = 0;
		fDoubleNotYetTime = 0;
		IOLog("MiniIOMobileFramebuffer: pictures, 30 s: %u of %u frames the same as the one before (%u in a row at the most)\n",
		    fStatSame, fStatSampled, fSameRunWorst);
		fStatSame = fStatSampled = fSameRunWorst = 0;
		IOLog("MiniIOMobileFramebuffer: fb_decon_double: %u frames handed over, %u not taken within %u ms; shown now %#x; "
		    "GPU submissions held for a surface being shown, 30 s: %u (%llu us each, %u in vain)\n",
		    fDoubleSwaps, fDoubleLate, DECON_WAIT_MS, *(volatile uint32_t *)(fDoubleIdma + IDMA_BASE_ADDR_Y),
		    waits, waits != 0 ? waited / waits : 0, timeouts);
		if (fScalerLog[0]) {
			IOLog("MiniIOMobileFramebuffer: fb_scaler_probe: %s\n", fScalerLog);
		} else if (fScalerWhy[0]) {
			IOLog("MiniIOMobileFramebuffer: fb_scaler_probe: why=%s\n", fScalerWhy);
		}
		IOSleep(30000);
	}
	uint32_t trig = deconRead(d, DECON_TRIG), enable = deconRead(d, DECON_INT_ENABLE);
	uint32_t pending = deconRead(d, DECON_INT_PENDING), frames0 = deconRead(d, DECON_FRAME_COUNT), te0 = deconRead(d, DECON_TE_CNT);
	IOSleep(1000);
	uint32_t frames1 = deconRead(d, DECON_FRAME_COUNT), te1 = deconRead(d, DECON_TE_CNT);
	IOLog("MiniIOMobileFramebuffer: fb_decon: trigger control %#x (hardware trigger %s, %s), interrupts enabled %#x, pending %#x; "
	    "in 1 s: frame count %u -> %u, TE count %#x -> %#x\n", trig, (trig & DECON_HW_TRIG_EN) ? "on" : "off",
	    (trig & DECON_HW_TRIG_MASK) ? "masked" : "not masked", enable, pending, frames0, frames1, te0, te1);
	if (fDeconTrig) {
		/* said again every 30 s while it lasts: the frames, and any transfer seen while a frame was being written */
		while (fDeconTrig) {
			IOLog("MiniIOMobileFramebuffer: fb_decon_trig: %u frames sent one by one so far, %u waits for the transfer before "
			    "(%u gave up); %u transfers while a frame was written; %u begun after \"done\", waited out\n", fDeconFrames,
			    fDeconWaitDone, fDeconLate, fDeconTorn, fDeconExtra);
			if (fScalerLog[0]) {
			IOLog("MiniIOMobileFramebuffer: fb_scaler_probe: %s\n", fScalerLog);
		} else if (fScalerWhy[0]) {
			IOLog("MiniIOMobileFramebuffer: fb_scaler_probe: why=%s\n", fScalerWhy);
		}
		IOSleep(30000);
		}
		return;
	}
	/* how the start and the end of transfers come, for 50 ms: the times they were first seen after being cleared */
	deconWrite(d, DECON_INT_PENDING, DECON_FRAME_START | DECON_FRAME_DONE);
	uint64_t t0 = mach_absolute_time(), start = 0, done = 0, ns_start = 0, ns_done = 0, window;
	nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &window);
	while (mach_absolute_time() - t0 < window && (start == 0 || done == 0)) {
		uint32_t p = deconRead(d, DECON_INT_PENDING);
		if (start == 0 && (p & DECON_FRAME_START)) {
			start = mach_absolute_time();
		}
		if (start != 0 && done == 0 && (p & DECON_FRAME_DONE) && mach_absolute_time() > start) {
			done = mach_absolute_time();
		}
	}
	if (start != 0) {
		absolutetime_to_nanoseconds(start - t0, &ns_start);
	}
	if (done != 0) {
		absolutetime_to_nanoseconds(done - start, &ns_done);
	}
	IOLog("MiniIOMobileFramebuffer: fb_decon: after the pending bits were cleared: a frame began %s%llu us later, and was "
	    "done %s%llu us after it began\n", start ? "" : "(never) ", ns_start / 1000, done ? "" : "(never) ", ns_done / 1000);
}

/* fb_bench: the whole surface onto the panel by drawRows on this one thread, nearest neighbour, as a frame's would be */
void
IOMobileFramebuffer::benchDraw(MiniIOSurface * s)
{
	RowJob job;
	uint64_t t, ns_draw, ns_rows;
	int32_t sw = (int32_t) s->info.width, sh = (int32_t) s->info.height;

	bzero(&job, sizeof(job));
	job.pixels = s->pixels();
	job.stride = s->info.bytesPerRow;
	job.sw = sw;
	job.sh = sh;
	job.px1 = job.cx1 = (int32_t) fPanelWidth;
	job.py1 = job.ry1 = (int32_t) fPanelHeight;
	IOLockLock(fLock);                              /* (fColumn is the presenter's: worked out here as drawLayer would) */
	for (int32_t x = 0; x < (int32_t) fPanelWidth; x++) {
		fColumn[x] = (uint32_t) ((int64_t) x * sw / (int32_t) fPanelWidth);
	}
	t = mach_absolute_time();
	drawRows(&job, 0, (int32_t) fPanelHeight, NULL);
	absolutetime_to_nanoseconds(mach_absolute_time() - t, &ns_draw);
	/* the same rows as plain copies (no scaling): what the memory alone costs in rows */
	t = mach_absolute_time();
	for (uint32_t y = 0; y < fPanelHeight && y < (uint32_t) sh; y++) {
		memcpy(fBase + (size_t) y * fRowBytes, job.pixels + (size_t) y * job.stride, (size_t) fPanelWidth * 4);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t, &ns_rows);
	IOLockUnlock(fLock);
	IOLog("MiniIOMobileFramebuffer: fb_bench: drawRows alone, one thread, the whole panel nearest neighbour: %llu us; the rows "
	    "copied as they are: %llu us (cpu %d)\n", ns_draw / NSEC_PER_USEC, ns_rows / NSEC_PER_USEC, cpu_number());
}

static void
benchDrawShown(MiniIOSurface * s)
{
	if (IOMobileFramebuffer::gBenchSelf != NULL) {
		IOMobileFramebuffer::gBenchSelf->benchDraw(s);
	}
}

/* A helper of the scaling (fb_threads): waits for rows to do, does them, says so. */
void
IOMobileFramebuffer::helperMain(void * self, wait_result_t result __unused)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *) self;
	unsigned index;
	uint64_t done = 0;

	IOLockLock(fb->fHelperLock);
	index = fb->fHelpersStarted++;
	IOLockUnlock(fb->fHelperLock);
	for (;;) {
		const RowJob * job;
		int32_t rows, y0, y1;
		uint32_t * blend;

		IOLockLock(fb->fHelperLock);
		while (fb->fHelperGeneration == done) {
			IOLockSleep(fb->fHelperLock, &fb->fHelperGeneration, THREAD_UNINT);
		}
		done = fb->fHelperGeneration;
		job = fb->fHelperJob;
		IOLockUnlock(fb->fHelperLock);
		/* share index + 1 of fThreads (the presenter takes share 0) */
		rows = job->ry1 - job->ry0;
		y0 = job->ry0 + (int32_t) ((int64_t) rows * (index + 1) / fb->fThreads);
		y1 = job->ry0 + (int32_t) ((int64_t) rows * (index + 2) / fb->fThreads);
		blend = fb->fHelperBlend[index];
		fb->beamWait(job, y1);
		{
			uint64_t began = mach_absolute_time();

			fb->drawRows(job, y0, y1, blend);
			fb->beamShareDone(job, index + 1, y0, y1, began);
		}
		IOLockLock(fb->fHelperLock);
		fb->fHelpersBusy--;
		if (fb->fHelpersBusy == 0) {
			IOLockWakeup(fb->fHelperLock, &fb->fHelpersBusy, true);
		}
		IOLockUnlock(fb->fHelperLock);
	}
}

/* fb_beam: whether the interface's counters count as they should, and how many lines and how long a scan is. */
void
IOMobileFramebuffer::beamProbeMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->beamProbe();
}

void
IOMobileFramebuffer::beamProbe(void)
{
	vm_offset_t intf;
	uint32_t first, frames, line, lines = 0, smallest = ~0u;
	uint64_t began, ended, until;

	IOSleep(60000);
	intf = panelInterface();
	if (intf == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: no display interface known for this SoC (fb_intf=): frames stay on their beat\n");
		return;
	}
	if (!(*(volatile uint32_t *)(intf + INTF_TIMING_ENGINE_EN) & 1)) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: the interface's timing engine is off: frames stay on their beat\n");
		return;
	}
	/* a whole number of scans, from one frame's start to another's */
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	while (*(volatile uint32_t *)(intf + INTF_FRAME_COUNT) == first && mach_absolute_time() < until) {
	}
	began = mach_absolute_time();
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &until);
	until += began;
	while (mach_absolute_time() < until) {
		line = *(volatile uint32_t *)(intf + INTF_LINE_COUNT);
		lines = line > lines ? line : lines;
		smallest = line < smallest ? line : smallest;
	}
	IOSleep(450);
	frames = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	while (*(volatile uint32_t *)(intf + INTF_FRAME_COUNT) == frames && mach_absolute_time() < until) {
	}
	ended = mach_absolute_time();
	frames = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT) - first;
	if (frames == 0 || lines < fPanelHeight || lines > fPanelHeight * 2 || smallest > fPanelHeight / 4) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: the interface's counters do not count as they should (%u frames, lines %u to %u): "
		    "frames stay on their beat\n", frames, smallest, lines);
		return;
	}
	fBeamLines = lines + 1;
	fBeamPeriod = (ended - began) / frames;
	absolutetime_to_nanoseconds(fBeamPeriod, &began);
	IOLog("MiniIOMobileFramebuffer: fb_beam: the panel's scan is %u lines, %llu us: frames are written behind it from now on\n",
	    fBeamLines, began / NSEC_PER_USEC);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	fBeamIntf = intf;
}

/* When the next scan the frame can be whole for begins: the first share has to be written before that scan reaches it. */
uint64_t
IOMobileFramebuffer::beamNextScan(uint64_t now)
{
	uint32_t line = *(volatile uint32_t *)(fBeamIntf + INTF_LINE_COUNT);
	uint64_t scan = now - fBeamPeriod * (line < fBeamLines ? line : fBeamLines - 1) / fBeamLines + fBeamPeriod;
	/*
	 * The first share is written from its top down about as fast as the scan reads it, so it may begin just before the
	 * scan does: by what it takes longer than the scan takes over the same rows, and a little. (Its whole time as a
	 * margin lost a frame in eight: each too late for one scan waits for the next, and all behind it with it.)
	 */
	uint64_t over = fThreads != 0 ? fBeamPeriod / fThreads : 0;
	uint64_t margin = (fBeamShare > over ? fBeamShare - over : 0) + fBeamPeriod / 16;
	bool missed = false;

	if (now + margin > scan) {
		scan += fBeamPeriod;
		missed = true;
	}
	/* (one frame a scan: the last frame's scan has its own) */
	while (fBeamScan != 0 && scan < fBeamScan + fBeamPeriod / 2) {
		scan += fBeamPeriod;
	}
	fStatScans++;
	fStatScansMissed += missed;
	return scan;
}

/* fb_beam: a share of the rows that ends at lastRow waits for the scan before the frame's to have passed it. */
void
IOMobileFramebuffer::beamWait(const struct RowJob * job, int32_t lastRow)
{
	if (job->scan != 0) {
		/* (the lines of the blanking are counted before the first row, as far as one can tell: taken as a margin either way) */
		uint64_t lines = (uint64_t) lastRow + (fBeamLines - fPanelHeight);
		uint64_t passed = job->scan - fBeamPeriod + fBeamPeriod * lines / fBeamLines;

		if (mach_absolute_time() < passed) {
			clock_delay_until(passed);
		}
	}
}

/* fb_beam: what a share of the rows did against the scan it is for (a frame torn at the share's edge is seen here, not in a screenshot). */
void
IOMobileFramebuffer::beamShareDone(const struct RowJob * job, unsigned share, int32_t firstRow, int32_t lastRow, uint64_t began)
{
	uint64_t now = mach_absolute_time();

	__atomic_fetch_add(&fStatShareTime[share], now - began, __ATOMIC_RELAXED);
	__atomic_fetch_add(&fStatShares[share], 1, __ATOMIC_RELAXED);
	fStatShareCpu[share] = (uint32_t) cpu_number();
	if (job->scan != 0) {
		uint64_t blank = fBeamLines - fPanelHeight;
		uint64_t top = job->scan + fBeamPeriod * ((uint64_t) firstRow + blank) / fBeamLines;
		uint64_t bottom = job->scan + fBeamPeriod * ((uint64_t) lastRow + blank) / fBeamLines;

		if (began > top || now > bottom) {
			__atomic_fetch_add(&fStatShareTorn[share], 1, __ATOMIC_RELAXED);
		} else if (now > top) {
			__atomic_fetch_add(&fStatShareClose[share], 1, __ATOMIC_RELAXED);
		}
	}
}

/*
 * Put a rectangle of a 32-bit surface on the screen. `dst` is in display coordinates; the
 * panel may be of another size, and the layer itself may be scaled: both are done in one
 * step, bilinear (or nearest neighbour: fb_filter=0).
 */
void
IOMobileFramebuffer::drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1;
	bool filter = gFilter == 1 || (gFilter == 2 && (fSettling || fFilterFrame));
	RowJob job;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > s->info.width || (uint32_t) (sy + sh) > s->info.height) {
		return;
	}
	/* the rows and columns named must be in the surface's memory, whatever stride and size it was made with */
	if (!surfaceHolds(s, (uint32_t) (sy + sh), (uint32_t) (sx + sw))) {
		return;
	}
	/*
	 * the rectangle on the panel, worked out in 64 bits: the request's numbers are the caller's, and a
	 * rectangle of billions of rows is not drawn (nor looked at row by row)
	 */
	int64_t qx0 = (int64_t) dx * fPanelWidth / fWidth;
	int64_t qy0 = (int64_t) dy * fPanelHeight / fHeight;
	int64_t qx1 = ((int64_t) dx + dw) * fPanelWidth / fWidth;
	int64_t qy1 = ((int64_t) dy + dh) * fPanelHeight / fHeight;

	if (qx0 < -DST_LIMIT || qy0 < -DST_LIMIT || qx1 > DST_LIMIT || qy1 > DST_LIMIT) {
		return;
	}
	px0 = (int32_t) qx0;
	py0 = (int32_t) qy0;
	px1 = (int32_t) qx1;
	py1 = (int32_t) qy1;
	if (px1 <= px0 || py1 <= py0) {
		return;
	}
	/* nothing of it on the panel: nothing to draw (and the columns below are only worked out for ones that are) */
	if (px1 <= 0 || px0 >= (int32_t) fPanelWidth || py1 <= 0 || py0 >= (int32_t) fPanelHeight) {
		return;
	}
	/* (blending, a row of the picture mixed from two: room for it, for every one who draws rows) */
	if (filter && fBlendRowSize < (uint32_t) sw) {
		if (fBlendRow != NULL) {
			IODelete(fBlendRow, uint32_t, fBlendRowSize);
		}
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			if (fHelperBlend[i] != NULL) {
				IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
			}
		}
		fBlendRowSize = (uint32_t) sw;
		fBlendRow = IONew(uint32_t, fBlendRowSize);
		bool allocated = fBlendRow != NULL;

		for (unsigned i = 0; i + 1 < fThreads; i++) {
			fHelperBlend[i] = IONew(uint32_t, fBlendRowSize);
			allocated = allocated && fHelperBlend[i] != NULL;
		}
		if (!allocated) {
			/* every array that did get made is given back at the size it was made with, so that no later growth frees one with the wrong size */
			if (fBlendRow != NULL) {
				IODelete(fBlendRow, uint32_t, fBlendRowSize);
				fBlendRow = NULL;
			}
			for (unsigned i = 0; i + 1 < fThreads; i++) {
				if (fHelperBlend[i] != NULL) {
					IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
					fHelperBlend[i] = NULL;
				}
			}
			fBlendRowSize = 0;
		}
	}
	filter = filter && fBlendRow != NULL;
	/* which pixel of a source row each pixel of a panel row takes: worked out once, not 2.6 million times */
	cx0 = px0 < 0 ? 0 : px0;
	cx1 = (uint32_t) px1 > fPanelWidth ? (int32_t) fPanelWidth : px1;
	for (int32_t x = cx0; x < cx1; x++) {
		if (filter) {
			int64_t at = sample_at(x - px0, sw, px1 - px0);

			fColumn[x] = (uint32_t) (at >> 8);              /* (in the blended row: from sx on) */
			fColumnWeight[x] = (uint16_t) (fColumn[x] + 1 < (uint32_t) sw ? at & 255 : 0);
		} else {
			fColumn[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
		}
	}
	job.pixels = s->pixels();
	job.stride = s->info.bytesPerRow;
	job.sx = sx;
	job.sy = sy;
	job.sw = sw;
	job.sh = sh;
	job.px0 = px0;
	job.py0 = py0;
	job.px1 = px1;
	job.py1 = py1;
	job.cx0 = cx0;
	job.cx1 = cx1;
	job.ry0 = py0 < 0 ? 0 : py0;
	job.ry1 = py1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : py1;
	job.filter = filter;
	job.unscaled = px1 - px0 == sw && py1 - py0 == sh && px0 >= 0 && (uint32_t) px1 <= fPanelWidth;
	job.gain = __atomic_load_n(&gFBGain, __ATOMIC_RELAXED);
	job.scan = fSettling ? 0 : fBeamScan;
	fStatLayers++;
	__atomic_fetch_add(&gPresentCpuLayers, 1u, __ATOMIC_RELAXED);
	fStatClientLayers += s->client != NULL;
	/* (a layer that does not cover the panel leaves the rest of the buffer as it was -- with two buffers, two frames old) */
	if (job.ry0 > 0 || job.ry1 < (int32_t) fPanelHeight || cx0 > 0 || cx1 < (int32_t) fPanelWidth) {
		if (fStatPartial++ < 6) {
			IOLog("MiniIOMobileFramebuffer: a layer covers only part of the panel: rows %d to %d, columns %d to %d (of %ux%u)\n",
			    job.ry0, job.ry1, cx0, cx1, fPanelWidth, fPanelHeight);
		}
		fStatPartialRecent++;
	}
	fStatScaled += !job.unscaled;
	fStatFiltered += filter;
	fStatUnscaled += job.unscaled;
	if (fThreads <= 1 || fDiff || fHelpersStarted + 1 < fThreads) {
		uint64_t began = mach_absolute_time();
		drawRows(&job, job.ry0, job.ry1, fBlendRow);
		beamShareDone(&job, 0, job.ry0, job.ry1, began);
		return;
	}
	/* shared out: the helpers take their rows, this thread the first share, then waits for them */
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	{
		int32_t last = job.ry0 + (int32_t) ((int64_t) (job.ry1 - job.ry0) / fThreads);
		uint64_t wrote;

		beamWait(&job, last);
		wrote = mach_absolute_time();
		drawRows(&job, job.ry0, last, fBlendRow);
		beamShareDone(&job, 0, job.ry0, last, wrote);
		wrote = mach_absolute_time() - wrote;
		/* (on the average, lately: one preempted now and then is no reason to give up a scan every time) */
		fBeamShare += (int64_t) (wrote - fBeamShare) / 8;
	}
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}

/*
 * How evenly the frames of the last seconds came: how many followed the one before within the
 * time of one refresh at 120, 60, 40 and 30 a second, and the times half and 95 in 100 of them
 * stayed under. With the lock held.
 */
void
IOMobileFramebuffer::reportFrameTimes(void)
{
	static const uint32_t limits[] = { 10, 18, 26, 35, FRAME_TIMES + 1 };
	uint32_t within[sizeof(limits) / sizeof(limits[0])] = { 0 }, total = 0, sum = 0, half = 0, most = 0;

	for (uint32_t ms = 0; ms <= FRAME_TIMES; ms++) {
		for (uint32_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
			if (ms < limits[i]) {
				within[i] += fFrameTimes[ms];
				break;
			}
		}
		total += fFrameTimes[ms];
	}
	for (uint32_t ms = 0; ms <= FRAME_TIMES && total != 0; ms++) {
		sum += fFrameTimes[ms];
		if (half == 0 && 2 * sum >= total) {
			half = ms + 1;
		}
		if (most == 0 && 100 * sum >= 95 * total) {
			most = ms + 1;
		}
	}
	if (total != 0) {
		IOLog("MiniIOMobileFramebuffer: from one frame to the next: %u times under 10 ms, %u under 18, %u under 26, %u under 35, "
		    "%u longer (the longest %u ms); half under %u ms, 95 in 100 under %u ms; %u pauses\n", within[0], within[1],
		    within[2], within[3], within[4], fFrameLongest, half, most, fFramePauses);
	}
	bzero(fFrameTimes, sizeof(fFrameTimes));
	fFramePauses = fFrameLongest = 0;
}

/* SwapEnd: the swap is handed to the thread that puts frames on the panel, as soon as that has no other waiting. */
void
IOMobileFramebuffer::present(const uint8_t * swap)
{
	AbsoluteTime deadline;

	uint64_t now = mach_absolute_time(), period, pause;

	/* (a frame that is late on the panel was late here already, or it was not: for telling whose it is) */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz() * 5 / 4, &period);
	nanoseconds_to_absolutetime(FRAME_PAUSE * NSEC_PER_MSEC, &pause);
	clock_interval_to_deadline(SWAP_HELD_MS, kMillisecondScale, &deadline);
	if (gTouchLat) {
		hakios_tl("tl: s %u at %llu\n", swapWord(swap, SWAP_ID), micros(now));
	}
	IOLockLock(fSwapLock);
	fStatSwapsLate += fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause;
	fSwapTime = now;
	fStatHeld += fSwapsWaiting >= swapQueue();
	while (fSwapsWaiting >= swapQueue()) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapsWaiting >= swapQueue()) {
			fStatLost++;                    /* (the GPU has stopped answering: the frame before is waiting for it) */
			IOLockUnlock(fSwapLock);
			return;
		}
	}
	unsigned slot = (fSwapFirst + fSwapsWaiting) % SWAP_QUEUE;

	memcpy(fSwap[slot], swap, SWAP_SIZE);
	bool singleLayer = swapWord(swap, SWAP_SURFACE(1)) == 0 && swapWord(swap, SWAP_SURFACE(2)) == 0 &&
	    swapWord(swap, SWAP_SURFACE(3)) == 0;
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

		if (__atomic_load_n(&gEnableGpuDirect, __ATOMIC_RELAXED) && layer == 0 && sid != 0 &&
		    sid == __atomic_load_n(&gPanelReadyOrig, __ATOMIC_ACQUIRE)) {
			uint32_t target = __atomic_load_n(&gPanelReadyTarget, __ATOMIC_RELAXED);
			if (target != 0) {
				sid = target;
			}
			__atomic_store_n(&gPanelReadyOrig, 0, __ATOMIC_RELEASE);
		}
		fSwapSurfaces[slot][layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
		MiniIOSurfaceUse(fSwapSurfaces[slot][layer], +1);       /* in use to CoreAnimation until it is copied out */
	}
	fSwapsWaiting++;
	IOLockWakeup(fSwapLock, fSwap, true);
	IOLockUnlock(fSwapLock);
}

void
IOMobileFramebuffer::presenterMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->presenter();
}

void
IOMobileFramebuffer::presenter(void)
{
	static uint8_t swap[SWAP_SIZE];         /* (one thread) */
	MiniIOSurface * surfaces[SWAP_LAYERS] = { NULL };
	bool unsettled = false;                 /* the frame on the panel was drawn unfiltered, and its surfaces are held */
	uint64_t lastFrame = 0, settleTime;
	unsigned fastFrames = 0;
	uint32_t shownDrawn[SWAP_LAYERS] = { 0 };       /* what the GPU had last been asked to draw into the surfaces on the panel */

	/* Optional A51 experiment: only the always-online boot CPU may be bound.
	 * It is logical CPU 0 (physical A73 4 with bootcpu=4). Other/default
	 * configurations retain normal scheduling. Rendering uses a separate core. */
	int targetCPU = -1;
	if (PE_parse_boot_argn("fb_cpu", &targetCPU, sizeof(targetCPU)) && targetCPU == 0) {
		processor_t target = cpu_to_processor(0);
		if (target != PROCESSOR_NULL) {
			thread_bind(target);
			thread_block(THREAD_CONTINUE_NULL);
			hakios_tl("tl: display presenter bound cpu %d actual %d\n", targetCPU, cpu_number());
		}
	}
	nanoseconds_to_absolutetime(SETTLE_MS * NSEC_PER_MSEC, &settleTime);

	for (;;) {
		IOLockLock(fSwapLock);
		while (fSwapsWaiting == 0) {
			uint64_t deadline;

			if (!unsettled) {
				IOLockSleep(fSwapLock, fSwap, THREAD_UNINT);
				continue;
			}
			clock_interval_to_deadline(SETTLE_MS, NSEC_PER_MSEC, &deadline);
			if (IOLockSleepDeadline(fSwapLock, fSwap, deadline, THREAD_UNINT) == THREAD_TIMED_OUT && fSwapsWaiting == 0) {
				IOLockUnlock(fSwapLock);
				/* the frame's surfaces again, by their IDs: they were let go of as soon as the frame was on the panel */
				for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
					uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

					surfaces[layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
				}
				/*
				 * Not from a surface the GPU has been asked to draw into since: CoreAnimation has it back, and the
				 * next frame in it half drawn, tile by tile, is what the panel would get (bands of the picture with
				 * pieces missing, at the start of a gesture; the next frame comes in a moment anyway).
				 */
				{
					bool reused = false;

					for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
						reused = reused || (surfaces[layer] != NULL && surfaces[layer]->drawn != shownDrawn[layer]);
					}
					if (reused) {
						fStatSettleReused++;
					} else {
						settle(swap, surfaces);
					}
				}
				for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
					if (surfaces[layer] != NULL) {
						MiniIOSurfaceDrop(surfaces[layer]);
						surfaces[layer] = NULL;
					}
				}
				unsettled = false;
				IOLockLock(fSwapLock);
			}
		}
		IOLockUnlock(fSwapLock);
		/* the frame before is done with now, settled or not */
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
				surfaces[layer] = NULL;
			}
		}
		IOLockLock(fSwapLock);
		memcpy(swap, fSwap[fSwapFirst], SWAP_SIZE);
		memcpy(surfaces, fSwapSurfaces[fSwapFirst], sizeof(surfaces));
		IOLockUnlock(fSwapLock);
		bool shown;
		{
			uint64_t now = mach_absolute_time();

			fastFrames = lastFrame != 0 && now - lastFrame <= settleTime ? fastFrames + 1 : 0;
			fFilterFrame = fastFrames < FAST_FRAMES;
			for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
				shownDrawn[layer] = surfaces[layer] != NULL ? surfaces[layer]->drawn : 0;
			}
			shown = show(swap, surfaces);
			unsettled = shown && gFilter == 2 && !fFilterFrame;
			/*
			 * Whether the picture changed at all: a frame the same as the one before was drawn for nothing (the page
			 * under a moving finger stood still for some 50 ms at a time in a video while frames came at 45 a second,
			 * 16 November). 32 x 32 pixels across the first layer, added up.
			 */
			if (shown && gDeconProbe && surfaces[0] != NULL && surfaces[0]->info.bytesPerElement == 4 &&
			    surfaces[0]->info.width != 0 && surfaceHolds(surfaces[0], surfaces[0]->info.height, surfaces[0]->info.width)) {
				MiniIOSurface * s0 = surfaces[0];
				uint64_t sum = 1469598103934665603ULL;

				for (uint32_t gy = 0; gy < 32; gy++) {
					const uint8_t * row = s0->pixels() + (uint64_t) (s0->info.height * (2 * gy + 1) / 64) * s0->info.bytesPerRow;

					for (uint32_t gx = 0; gx < 32; gx++) {
						sum = (sum ^ *(const volatile uint32_t *) (row + 4 * (s0->info.width * (2 * gx + 1) / 64))) * 1099511628211ULL;
					}
				}
				fStatSampled++;
				if (sum == fLastPicture) {
					fStatSame++;
					fSameRun++;
					fSameRunWorst = fSameRun > fSameRunWorst ? fSameRun : fSameRunWorst;
				} else {
					fSameRun = 0;
				}
				fLastPicture = sum;
			}
			lastFrame = mach_absolute_time();
		}
		/*
		 * The surfaces are let go of as soon as their pixels are in the panel's memory, not when the next frame comes:
		 * held, they were in use to CoreAnimation, which had no surface to draw the next frame into while that one
		 * waited for its beat (up to a refresh) -- its swaps came 9.6 ms apart at the median, not 8.3 (3 November,
		 * touch_lat=1). The filtered frame once they stop (fb_filter=2) takes them again by their IDs.
		 */
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			MiniIOSurface * s = surfaces[layer];

			if (s == NULL) {
				continue;
			}
			/*
			 * The first layer -- the window server's picture, which only the GPU draws -- out of the processor's cache
			 * here, now that its rows have been read, rather than by the GPU's driver before the next submission that
			 * draws into it: that took 2 ms of the window server's drawing thread a frame, 10 MB line by line (glprof,
			 * 17 November). Released first (the GPU may draw into it meanwhile: the lines are clean, nothing is written
			 * back), marked clean only once all of it is out.
			 */
			bool own = shown && layer == 0 && s->client == NULL && s->kpixels == s->kbase + PAGE_SIZE;
			if (own) {
				s->shownClean = false;
			}
			MiniIOSurfaceUse(s, -1);                /* (copied out: CoreAnimation may draw into it again) */
			if (own) {
				flush_dcache64((addr64_t)(uintptr_t) s->kpixels, (unsigned) round_page_64(s->info.allocSize), FALSE);
				__asm__ volatile ("dmb ish");
				s->shownClean = true;
			}
			MiniIOSurfaceDrop(s);
			surfaces[layer] = NULL;
		}
		MiniIOSurfaceClearKept();               /* (the next frame is some milliseconds away) */
	}
}

/*
 * The frame on the panel once more, filtered (fb_filter=2): the same layers from the same surfaces where show() put
 * them, nothing else (no turn to wait for, no swap to hand on, nothing counted). Its surfaces were held since.
 */
void
IOMobileFramebuffer::settle(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	int32_t src[4], dst[4];

	if (!fGraphics) {
		return;
	}
	fSettling = true;
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * s = surfaces[layer];

		if (s == NULL || s->info.bytesPerElement != 4 || s->info.planeCount != 0) {
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		drawLayer(s, src, dst);
	}
	fSettling = false;
	fStatSettled++;
}

void
IOMobileFramebuffer::releaseSwapSlot(void)
{
	IOLockLock(fSwapLock);
	fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
	fSwapsWaiting--;
	IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	IOLockUnlock(fSwapLock);
}

/* A swap's surfaces onto the panel, once the GPU is done with them. */
bool
IOMobileFramebuffer::show(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	uint32_t set = swapWord(swap, SWAP_LAYERS_SET);
	uint64_t began = mach_absolute_time(), nanos, ready, shown, drawn;
	uint32_t layers = 0;
	int readyCPU = -1, drawnCPU = -1;
	MiniIOSurface * recorded = NULL;
	bool report;

	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (surfaces[layer] != NULL && !MiniIOSurfaceDrawn(surfaces[layer], SWAP_GPU_MS)) {
			__atomic_fetch_add(&gPresentTimeouts, 1u, __ATOMIC_RELAXED);
			releaseSwapSlot();
			return false;
		}
	}
	fStatWaiting += mach_absolute_time() - began;
	began = ready = mach_absolute_time();
	readyCPU = cpu_number();
	fBeamScan = fBeamIntf != 0 ? beamNextScan(began) : 0;
	if (fBeamIntf != 0) {
		/* (on the panel when that scan reads it: that is the beat now, kept by the panel) */
		fStatOnBeat++;
	} else if (gOnTheBeat && !fDeconTrig && !(fDouble && fDoubleCount == 3)) {
		/* (under DECON's trigger the panel's TE is the beat. With two framebuffers the beat stays: without it the wait
		 * only moved to the next frame, which then waited for DECON to take this one -- 61% of frames over 16.7 ms
		 * against 44% with it, 16 November. With three nothing waits for DECON, and a frame is written as soon as it
		 * comes: the beat held most frames 7.3 ms, CoreAnimation's surface with them, 17 November) */
		uint64_t period, aim, next;

		nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
		aim = period * 3 / 8;
		next = fReady;
		fReady = began;
		if (fBeat == 0 || began - next > period * 3 / 2) {
			fBeat = began;
		} else {
			for (next = fBeat + period; next < began; next += period) {
			}
			if (next - began > aim) {
				next -= (next - began - aim) / 8;
			} else {
				next += (aim - (next - began)) / 8;
			}
			clock_delay_until(next);
			fBeat = next;
			fStatOnBeat++;
			fStatBeatWait += mach_absolute_time() - began;
			began = mach_absolute_time();
		}
	}
	shown = began;
	/* its turn has come: the swap after it may be handed over */
	releaseSwapSlot();
	IOLockLock(fLock);
	if (fLastFrame != 0) {
		absolutetime_to_nanoseconds(began - fLastFrame, &nanos);
		if (nanos <= 100 * NSEC_PER_MSEC) {
			__atomic_fetch_add(&gActiveIntervals, 1u, __ATOMIC_RELAXED);
			__atomic_fetch_add(&gFrameIntervalUs, nanos / NSEC_PER_USEC, __ATOMIC_RELAXED);
			if (nanos > 20 * NSEC_PER_MSEC) __atomic_fetch_add(&gOver20ms, 1u, __ATOMIC_RELAXED);
		}
		nanos /= NSEC_PER_MSEC;
		if (nanos >= FRAME_PAUSE) {
			fFramePauses++;
		} else {
			fFrameTimes[nanos < FRAME_TIMES ? nanos : FRAME_TIMES]++;
			fFrameLongest = nanos > fFrameLongest ? (uint32_t) nanos : fFrameLongest;
		}
	}
	fLastFrame = began;
	report = fSwapsShown < 8;
	if (report) {
		IOLog("MiniIOMobileFramebuffer: swap %u (#%u): surfaces %u %u %u %u, layers set 0x%x cleared 0x%x\n",
		    swapWord(swap, SWAP_ID), fSwapsShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(swap, SWAP_SURFACE(2)), swapWord(swap, SWAP_SURFACE(3)), set, swapWord(swap, SWAP_LAYERS_CLEARED));
	}
	if (scalerFits(swap, surfaces)) {
		if (!fGraphics) {
			fGraphics = true;
			PE_initialize_console(NULL, kPEGraphicsMode);
		}
		scalerShow(surfaces[0]);
		layers = 1;
		gShownSurface = surfaces[0]->sid;
		__atomic_fetch_add(&gPanelZeroCpuSwaps, 1u, __ATOMIC_RELAXED);
		drawn = mach_absolute_time();
		drawnCPU = cpu_number();
	} else {
	if (fScalerOn) {
		scalerOff("multi-layer or unscalable frame", false);
	}
	deconBefore();
	int panelIdx = -1;
	if (fDouble && fDoubleCount == 3 && surfaces[0] != NULL &&
	    swapWord(swap, SWAP_SURFACE(1)) == 0 && swapWord(swap, SWAP_SURFACE(2)) == 0 && swapWord(swap, SWAP_SURFACE(3)) == 0) {
		for (unsigned p = 0; p < fDoubleCount; p++) {
			if (surfaces[0] == fPanelSurf[p]) {
				panelIdx = (int) p;
				break;
			}
		}
	}
	if (panelIdx >= 0) {
		if (!fGraphics) {
			fGraphics = true;
			PE_initialize_console(NULL, kPEGraphicsMode);
		}
		fDoubleNext = (unsigned) panelIdx;
		fBase = fDoubleBase[panelIdx];
		layers = 1;
		gShownSurface = surfaces[0]->sid;
		__atomic_fetch_add(&gPanelZeroCpuSwaps, 1u, __ATOMIC_RELAXED);
		drawn = mach_absolute_time();
		drawnCPU = cpu_number();
		deconAfter();
	} else {
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
		int32_t src[4], dst[4];
		MiniIOSurface * s;

		layers |= sid != 0 ? 1u << layer : 0;
		/* the frames' surfaces: is it a few, in turn? */
		for (unsigned i = 0; layer == 0 && sid != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
		if (sid == 0) {
			/* the bottom layer taken away: nothing is shown, the screen is black */
			if (layer == 0 && (set & 1) && fGraphics) {
				for (uint32_t y = 0; y < fPanelHeight; y++) {
					bzero(fBase + (size_t) y * fRowBytes, (size_t) fPanelWidth * 4);
				}
			}
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		s = surfaces[layer];
		if (report) {
			IOLog("MiniIOMobileFramebuffer: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
			    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x\n", swapWord(swap, SWAP_ID), layer, sid,
			    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
			    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
			    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
		}
		if (s == NULL) {
			continue;
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0) {
			if (!fGraphics) {
				/* the first picture: the kernel's text console must stop drawing over it */
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
			}
			uint64_t copyStart = mach_absolute_time();
			drawLayer(s, src, dst);
			__atomic_fetch_add(&gPresentBlitUs, micros(mach_absolute_time() - copyStart), __ATOMIC_RELAXED);
			if (layer == 0) {
				recorded = s;   /* (recorded once the frame is in the panel's memory: see below) */
				gShownSurface = sid;
			}
		}
	}
	drawn = mach_absolute_time();
	drawnCPU = cpu_number();
	deconAfter();
	}
	}
	if (recorded != NULL) {
		record(recorded);
	}
	fStatRecord += mach_absolute_time() - drawn;
	fSwapsShown++;
	__atomic_fetch_add(&gPresentFrames, 1u, __ATOMIC_RELAXED);
	if (gTouchLat) {
		hakios_tl("tl: v %u ready %llu shown %llu done %llu cpu %d %d\n", swapWord(swap, SWAP_ID), micros(ready), micros(shown),
		    micros(drawn), readyCPU, drawnCPU);
	}
	if (layers != fLayersShown) {
		IOLog("MiniIOMobileFramebuffer: swap #%u: surfaces in layers 0x%x now (0x%x before): %u %u %u %u\n", fSwapsShown, layers,
		    fLayersShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
		    swapWord(swap, SWAP_SURFACE(3)));
		fLayersShown = layers;
	}

	/* every five seconds in which something was drawn: how many frames, and what each cost here */
	fStatFrames++;
	fStatDrawing += mach_absolute_time() - began;
	if (fStatSince == 0) {
		fStatSince = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - fStatSince, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t drawing, waiting, beat;
		unsigned different;

		absolutetime_to_nanoseconds(fStatDrawing, &drawing);
		absolutetime_to_nanoseconds(fStatWaiting, &waiting);
		absolutetime_to_nanoseconds(fStatBeatWait, &beat);
		IOLog("MiniIOMobileFramebuffer: %u frames in %llu ms (%llu a second), %llu us each in the driver, after %llu us "
		    "waiting for the GPU and, %u of them, %llu us for the next refresh; %u swaps waited for the frame before, "
		    "%u gave up; %u swaps came a refresh late themselves; %u frames drawn again filtered; %u of %u too late for the next scan\n", fStatFrames, nanos / NSEC_PER_MSEC,
		    fStatFrames * NSEC_PER_SEC / nanos, drawing / fStatFrames / NSEC_PER_USEC,
		    waiting / fStatFrames / NSEC_PER_USEC, fStatOnBeat, fStatOnBeat ? beat / fStatOnBeat / NSEC_PER_USEC : 0,
		    fStatHeld, fStatLost, fStatSwapsLate, fStatSettled, fStatScansMissed, fStatScans);
		fStatScans = fStatScansMissed = 0;
		if (fBeamIntf == 0) {
			/* where the time goes: the layers, and each processor's share of the rows (us on average, the processor) */
			char shares[8 * 24] = "";
			size_t at = 0;
			uint64_t recording;
			for (unsigned share = 0; share < fThreads && share < 8; share++) {
				uint64_t took;
				absolutetime_to_nanoseconds(fStatShareTime[share], &took);
				at += (size_t) snprintf(shares + at, sizeof(shares) - at, " %llu us on cpu %u",
				    fStatShares[share] != 0 ? took / fStatShares[share] / NSEC_PER_USEC : 0, fStatShareCpu[share]);
				fStatShareTime[share] = 0;
				fStatShares[share] = 0;
			}
			absolutetime_to_nanoseconds(fStatRecord, &recording);
			uint64_t gap;
			absolutetime_to_nanoseconds(fStatRowGap, &gap);
			IOLog("MiniIOMobileFramebuffer: %u layers drawn (%u scaled, %u of them filtered, %u copied as they are); shares:%s; "
			    "recording %llu us a frame; rows: %u, %u of them over 1 ms, the longest %llu us; %u layers around a program's own "
			    "memory; %u covering only part of the panel; surfaces lately: %u %u %u %u %u %u %u %u\n", fStatLayers, fStatScaled,
			    fStatFiltered, fStatUnscaled, shares, recording / fStatFrames / NSEC_PER_USEC, fStatRows, fStatRowsSlow,
			    gap / NSEC_PER_USEC, fStatClientLayers, fStatPartialRecent, fStatSurfaces[0], fStatSurfaces[1], fStatSurfaces[2], fStatSurfaces[3],
			    fStatSurfaces[4], fStatSurfaces[5], fStatSurfaces[6], fStatSurfaces[7]);
			fStatClientLayers = 0;
			fStatPartialRecent = 0;
			fStatLayers = fStatScaled = fStatFiltered = fStatUnscaled = 0;
			fStatRecord = 0;
			fStatRowGap = 0;
			fStatRowsSlow = fStatRows = 0;
		}
		if (fBeamIntf != 0) {
			char shares[8 * 24] = "";
			size_t at = 0;

			for (unsigned share = 0; share < fThreads && share < 8; share++) {
				uint64_t took;

				absolutetime_to_nanoseconds(fStatShareTime[share], &took);
				at += (size_t) snprintf(shares + at, sizeof(shares) - at, " %llu/%u/%u", fStatShares[share] != 0 ? took / fStatShares[share] / NSEC_PER_USEC : 0,
				    fStatShareTorn[share], fStatShareClose[share]);
				fStatShareTime[share] = 0;
				fStatShares[share] = fStatShareTorn[share] = fStatShareClose[share] = 0;
			}
			IOLog("MiniIOMobileFramebuffer: shares of the rows, us each/torn/close:%s; %u not drawn again, their surface taken for the next frame\n", shares, fStatSettleReused);
			fStatSettleReused = 0;
		}
		fStatSwapsLate = 0;
		for (different = 0; different < 8 && fStatSurfaces[different] != 0; different++) {
		}
		if (different == 8 && fStatFrames > 8) {
			uint32_t made, freed, again;
			uint64_t making, freeing;

			/* (CoreAnimation has made itself a new surface for every frame: see "the frames' surfaces" above) */
			MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
			IOLog("MiniIOMobileFramebuffer: the frames came in surfaces %u, %u, %u, %u, %u and on, none twice; in that time "
			    "%u surfaces of all kinds were made, in %llu us each (%u of them of memory kept from one before), and %u "
			    "freed, in %llu us each\n", fStatSurfaces[0], fStatSurfaces[1], fStatSurfaces[2], fStatSurfaces[3],
			    fStatSurfaces[4], made, making, again, freed, freeing);
		}
		bzero(fStatSurfaces, sizeof(fStatSurfaces));
		fStatHeld = fStatLost = fStatOnBeat = fStatSettled = 0;
		fStatWaiting = fStatBeatWait = 0;
		reportFrameTimes();
		if (fDiff) {
			IOLog("MiniIOMobileFramebuffer: %llu pixels of the panel changed a frame, all within %u,%u to %u,%u\n",
			    fDiffPixels / fStatFrames, fDiffLeft, fDiffTop, fDiffRight, fDiffBottom);
			fDiffPixels = 0;
			fDiffLeft = fDiffTop = ~0u;
			fDiffRight = fDiffBottom = 0;
		}
		fStatFrames = 0;
		fStatDrawing = 0;
		fStatSince = 0;
	}
	IOLockUnlock(fLock);
	return true;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOMobileFramebufferUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

	task_t                  fTask;
	IOMobileFramebuffer *   fOwner;
	IOLock *                fLock;
	mach_port_t             fPorts[kFBNotifyTypes];
	mach_vm_address_t       fCallbacks[kFBNotifyTypes];
	io_user_reference_t     fRefcons[kFBNotifyTypes];
	thread_call_t           fVSyncCall;
	uint64_t                fVSyncCount;
	uint64_t                fVSyncTime;             /* when the refresh being waited for is due */
	bool                    fVSyncRunning;
	bool                    fClosed;

	static void vsyncFired(thread_call_param_t self, thread_call_param_t unused);
	void vsync(void);
	void armVSync(void);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService * provider)
{
	fOwner = OSDynamicCast(IOMobileFramebuffer, provider);
	if (fOwner == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	fVSyncCall = thread_call_allocate(&IOMobileFramebufferUserClient::vsyncFired, this);
	return fLock != NULL && fVSyncCall != NULL;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fLock != NULL) {
		IOLockLock(fLock);
		fClosed = true;
		IOLockUnlock(fLock);
	}
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::free(void)
{
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
		thread_call_free(fVSyncCall);
		fVSyncCall = NULL;
	}
	for (unsigned i = 0; i < kFBNotifyTypes; i++) {
		if (fPorts[i] != NULL) {
			releaseNotificationPort(fPorts[i]);
			fPorts[i] = NULL;
		}
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	mach_port_t old;

	IOLog("MiniIOMobileFramebuffer: notification port for type %u\n", (unsigned) type);
	if (type >= kFBNotifyTypes) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	old = fPorts[type];
	fPorts[type] = port;
	IOLockUnlock(fLock);
	if (old != NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::vsyncFired(thread_call_param_t self, thread_call_param_t unused)
{
	((IOMobileFramebufferUserClient *) self)->vsync();
}

/* With the lock held. */
void
IOMobileFramebufferUserClient::armVSync(void)
{
	uint64_t period, now = mach_absolute_time();

	/* one refresh after the last, not after whenever we got round to this: the rate does not drift */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
	fVSyncTime += period;
	if (fVSyncTime <= now || fVSyncTime > now + 2 * period) {
		fVSyncTime = now + period;
	}
	thread_call_enter_delayed(fVSyncCall, fVSyncTime);
}

/*
 * One refresh: tell the client, which gets three 64-bit numbers as six 32-bit halves --
 * the time of this refresh, the same again (the time it was presented), and a counter.
 */
void
IOMobileFramebufferUserClient::vsync(void)
{
	OSAsyncReference64 ref;
	io_user_reference_t args[6];
	uint64_t now;

	IOLockLock(fLock);
	now = fVSyncTime;
	if (fClosed || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL) {
		fVSyncRunning = false;
	} else {
		fVSyncCount++;
		setAsyncReference64(ref, fPorts[kFBNotifyVSync], fCallbacks[kFBNotifyVSync], fRefcons[kFBNotifyVSync], fTask);
		args[0] = (uint32_t) now;
		args[1] = now >> 32;
		args[2] = (uint32_t) now;
		args[3] = now >> 32;
		args[4] = (uint32_t) fVSyncCount;
		args[5] = fVSyncCount >> 32;
		armVSync();
		/*
		 * sent with the lock held: registerNotificationPort() swaps the port under this lock and
		 * only then lets go of the old one, so the port in `ref` cannot be released while it is sent to
		 * (the send does not wait: a full queue drops the message)
		 */
		IOReturn sent = sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, 6, kIOUserNotifyOptionCanDrop);
		if (gTouchLat) {
			/* "tl: y COUNT due US at US SENT": the refresh told to the window server, when it was due, when it went, and
			 * whether it went (0) or was dropped on a full queue -- for the window server's idle gaps (tools/frames.py) */
			hakios_tl("tl: y %llu due %llu at %llu %#x\n", fVSyncCount, micros(now), micros(mach_absolute_time()), sent);
		}
	}
	IOLockUnlock(fLock);
}

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	MiniIOSurface * s;

	if (selector < 128 && gFBCalls[selector] < gFBTrace) {
		char procname[32] = "?";

		gFBCalls[selector]++;
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniIOMobileFramebuffer: %s[%d] selector %u (scalars %u in [0x%llx 0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarInputCount > 0 ? in[0] : 0, args->scalarInputCount > 1 ? in[1] : 0,
		    args->scalarInputCount > 2 ? in[2] : 0, args->scalarInputCount > 3 ? in[3] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}

	switch (selector) {
	case kFBMethodGetDisplaySize:                   /* out: width, height */
		if (args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner->fWidth;
		out[1] = fOwner->fHeight;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;

	case kFBMethodGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetDotPitch:                      /* out: pixels per inch */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = kFBDotsPerInch * fOwner->fWidth / kFBDefaultWidth;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetLayerDefaultSurface:           /* in: size wanted (or 0, 0); out: a send right for the surface */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		s = fOwner->defaultSurface();
		if (s == NULL) {
			return kIOReturnNoMemory;
		}
		out[0] = MiniIOSurfaceMakeSendRight(fTask, s);
		args->scalarOutputCount = 1;
		return out[0] != 0 ? kIOReturnSuccess : kIOReturnNoMemory;

	case kFBMethodSwapBegin:                        /* out: the number of the new swap */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = OSIncrementAtomic(&fOwner->fSwapID) + 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodSwapEnd:
		if (args->structureInput == NULL || args->structureInputSize < SWAP_SIZE) {
			IOLog("MiniIOMobileFramebuffer: swap request of %u bytes, expected %u\n", args->structureInputSize, SWAP_SIZE);
			return kIOReturnBadArgument;
		}
		fOwner->present((const uint8_t *) args->structureInput);
		return kIOReturnSuccess;

	case kFBMethodSwapWait:                         /* a swap is on the screen as soon as it is made */
		if (gTouchLat) {
			hakios_tl("tl: w %llu %#llx %#llx at %llu\n", args->scalarInputCount > 0 ? in[0] : 0,
			    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, micros(mach_absolute_time()));
		}
		return kIOReturnSuccess;
	case kFBMethodSwapSignal:
	case kFBMethodSwapCancel:
	case kFBMethodSwapCancelAll:
	case kFBMethodRequestPowerChange:
	case kFBMethodChangeFrameInfo:
		return kIOReturnSuccess;

	case kFBMethodNotifications:                    /* in: callback (0 = off), its argument, type, 0 */
		if (args->scalarInputCount < 3 || in[2] >= kFBNotifyTypes) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		fCallbacks[in[2]] = in[0];
		fRefcons[in[2]] = in[1];
		if (in[2] == kFBNotifyVSync && in[0] != 0 && !fVSyncRunning && !fClosed) {
			fVSyncRunning = true;
			armVSync();
		}
		IOLockUnlock(fLock);
		return kIOReturnSuccess;

	case kFBMethodSupportedFrameInfo:               /* in: type; out: how many, and their tags: none */
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;

	case kFBMethodGetBlock:                         /* in: which block; out: its bytes */
		if (args->structureOutput == NULL) {
			return kIOReturnBadArgument;
		}
		bzero(args->structureOutput, args->structureOutputSize);
		if (args->scalarInputCount >= 1 && in[0] == 0x40 && args->structureOutputSize >= 12) {
			/* the current mode: its colour and timing identifiers */
			uint32_t ids[2] = { kFBColorID, kFBTimingID };

			memcpy((uint8_t *) args->structureOutput + 4, ids, sizeof(ids));
		}
		return kIOReturnSuccess;

	case kFBMethodGetCurrentAbsoluteTime:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = mach_absolute_time();
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 128 && !(gFBLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gFBLogged[selector / 64] |= 1ULL << (selector % 64);
		IOLog("MiniIOMobileFramebuffer: selector %u not implemented (scalars %u in [0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", selector, args->scalarInputCount, args->scalarInputCount > 0 ? in[0] : 0,
		    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}
	/* a request that only sets something is accepted; one that wants an answer gets zeros */
	if (args->scalarOutputCount != 0) {
		bzero(out, args->scalarOutputCount * sizeof(out[0]));
	}
	if (args->structureOutput != NULL && args->structureOutputSize != 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * IOMobileFramebuffer.framework counts the displays it should wait for by looking for
 * children of /arm-io in the device tree whose device_type is "display-subsystem".
 */
static void
publishDisplayNode(void)
{
	IORegistryEntry * armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IORegistryEntry * node;
	OSDictionary * props;
	OSData * data;

	if (armio == NULL) {
		IOLog("MiniIOMobileFramebuffer: no /arm-io in the device tree\n");
		return;
	}
	node = OSTypeAlloc(IORegistryEntry);
	props = OSDictionary::withCapacity(4);
	if (node != NULL && props != NULL) {
		data = OSData::withBytes("display-subsystem", sizeof("display-subsystem"));
		props->setObject("device_type", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("redwood,framebuffer", sizeof("redwood,framebuffer"));
		props->setObject("compatible", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("disp0", sizeof("disp0"));
		props->setObject("name", data);
		OSSafeReleaseNULL(data);
		if (node->init(props)) {
			node->setName("disp0");
			node->attachToParent(armio, gIODTPlane);
		}
	}
	OSSafeReleaseNULL(props);
	OSSafeReleaseNULL(node);
	armio->release();
}

/*
 * The graphics accelerator. There is none, but CoreAnimation waits half a minute for a
 * service of this class to appear before it looks for a GPU at all (once per process). An
 * accelerator without the properties that name its Metal and OpenGL ES drivers is passed
 * over by both, which leaves CoreAnimation with its software renderer, as before.
 */
class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

static void
publishAccelerator(IOService * provider)
{
	IOAcceleratorES * accelerator = OSTypeAlloc(IOAcceleratorES);

	if (accelerator != NULL && accelerator->init() && accelerator->attach(provider)) {
		uint32_t metal = 0;

		accelerator->setName("sgx");
		/*
		 * Boot-arg metal=1: say where Metal's device is (docs/metal-plan.md, step 1). Metal reads these two
		 * properties, opens /System/Library/Extensions/<name>.bundle and takes the class (userland/src/HakiosMetal.m).
		 * Never by default: with them a program that asks for Metal gets a device, and CoreAnimation would choose
		 * Metal for the screen; until that device can draw, a screen drawn without it is the working one.
		 */
		if (PE_parse_boot_argn("metal", &metal, sizeof(metal)) && metal != 0) {
			accelerator->setProperty("MetalPluginName", "HakiosMetal");
			accelerator->setProperty("MetalPluginClassName", "HakiosMetalDevice");
			IOLog("MiniIOMobileFramebuffer: metal=1: the accelerator names HakiosMetal as its Metal plug-in\n");
		}
		accelerator->registerService();
	}
	OSSafeReleaseNULL(accelerator);
}

/*
 * A picture from inside the kernel (the GPU driver's first ones): rows of 32-bit pixels, put at
 * the top left corner of the panel as they are and cut to its size.
 */
extern "C" void
MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	uint32_t columns = width < vinfo.v_width ? width : (uint32_t) vinfo.v_width;
	uint32_t rows = height < vinfo.v_height ? height : (uint32_t) vinfo.v_height;

	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return;
	}
	for (uint32_t y = 0; y < rows; y++) {
		memcpy((void *) (vinfo.v_baseaddr + (size_t) y * vinfo.v_rowbytes), pixels + (size_t) y * rowBytes,
		    (size_t) columns * 4);
	}
}

void
MiniIOMobileFramebufferStart(IOService * provider)
{
	IOMobileFramebuffer * fb = OSTypeAlloc(IOMobileFramebuffer);

	if (fb == NULL || !fb->init() || !fb->attach(provider)) {
		OSSafeReleaseNULL(fb);
		return;
	}
	if (fb->start(provider)) {
		publishDisplayNode();
		publishAccelerator(provider);
	} else {
		fb->detach(provider);
	}
	fb->release();
}

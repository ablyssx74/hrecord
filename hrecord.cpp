/*
 * Copyright 2026, Kris Beazley (ablyss) hrecord@epluribusunix.net
 * All rights reserved. Distributed under the terms of the MIT license.
 */

#include <InterfaceKit.h> // Pulls in BApplication, BScreen, BBitmap
#include <DirectWindow.h> // BDirectWindow -- see --direct-tiled-capture/SetupDirectCapture()
#include <WindowInfo.h> // Private Window Kit API -- see EnumerateVisibleWindows()
#include <AppServerLink.h> // Private: the screen observer of a composited desktop (RenkuOS) -- see SetupScreenObserver()
#include "window_capture.h" // reading one window (--window, "capwindow")
#include "cursor_overlay.h" // the mouse pointer in the picture (--cursor, "cursor")
#include "eq.h" // the master equalizer ("eq", "eqband")
#include <dlfcn.h> // dlsym() -- is_composited_desktop()
#include <StorageKit.h>
#include <Directory.h> // create_directory() -- StartUpdateHelper
#include <Entry.h>
#include <image.h>
#include <fcntl.h>
#include <Path.h> // BPath -- DetectRealtimeAudioSettings' own settings-dir resolution
#include <FindDirectory.h> // find_directory()/B_USER_SETTINGS_DIRECTORY, same use
#include <SupportKit.h>   // Pulls in system_time()
#include <MediaRoster.h>
#include <MediaAddOn.h>
#include <MediaDefs.h>
#include <MediaNode.h>
#include <BufferConsumer.h>
#include <BufferProducer.h>
#include <BufferGroup.h>
#include <MediaEventLooper.h>
#include <TimeSource.h>
#include <Buffer.h>
#include <SoundPlayer.h>
#include <Notification.h>
#include <curl/curl.h>
#include <algorithm>
#include <iostream>
#include <string>
#include <mutex>
#include <thread>
#include <vector>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <atomic> // g_directCaptureVerified and friends -- see their own comment
#include <csetjmp> // sigsetjmp/siglongjmp -- SetupDirectCapture()'s SIGSEGV/SIGBUS safety net
#include <signal.h>
#include <unistd.h>
#include <string.h>
#include <ctime>
#include <cmath> // floor()/ceil() -- RefreshScreenRegion (see --experimental-screen-capture)
#include <cstdlib> // free() -- EnumerateVisibleWindows' get_window_info()/get_window_order() results
#include <cstdio> // fopen()/fread() -- DetectRealtimeAudioSettings' own settings-file read
#include <dirent.h> // opendir()/readdir() -- DetectRealtimeAudioSettings' /dev/audio/hmulti scan

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include "stream/hrecord_stream.h" // --stream: live streaming over RTMP / RTSP

// g_running: the current recording goes on. In --standby mode it is false between recordings (and the audio session carries on),
// g_quit asks the whole program to end (Ctrl+C, "hrecord stop", "quit" on the control channel).
bool g_running = true;
std::atomic<bool> g_quit(false);

// ============================================================================
// Real-time audio: auto-detected from the user's own driver settings
//
// Previously two separate opt-in flags: --realtime (tighter audio buffers,
// a 128-frame hint to the Mixer) and --experimental (capping
// PaceToRealTime's backpressure hold relative to a buffer's own duration
// instead of a flat 50ms). Both were confirmed working through real-world
// testing -- including the exact use case that motivated them, playing
// guitar live through rakarrack while recording, on a driver hand-tuned
// for real-time monitoring (48kHz, 128-frame buffers). That confirmation
// is what makes requiring the user to remember and pass two separate
// flags on every recording, on a system that's *already* tuned this way,
// an unnecessary step: the driver's own settings file already says
// whether real-time buffers are in play, so hrecord now reads that file
// itself instead of asking the user to declare it twice. This reuses the
// exact same driver catalog and detection technique as this project's own
// companion app, RealTimeGUI (github.com/ablyssx74/RealTimeGUI), which
// reads and writes the very same files -- see DetectRealtimeAudioSettings
// below.
//
// --experimental's own mechanism is now unconditional, confirmed-safe
// default behavior (see PaceToRealTime) rather than a separate toggle --
// it only ever *tightens* the backpressure cap when a buffer's own real,
// live-negotiated duration genuinely warrants it, never loosens beyond
// the existing 50ms ceiling, so there was never a real-time-specific
// reason to gate it behind anything once it was confirmed safe.
// ============================================================================

// True once real-time audio buffers are actually in effect -- either
// auto-detected (see DetectRealtimeAudioSettings) or forced on via
// --realtime as a manual fallback for a driver this app doesn't have
// cataloged. Read by MixBusFormat()/the ring-sizing code in
// SetupDesktopAudioTap and SetupAllAudioTaps.
bool g_realtimeAudio = false;

// The exact play buffer frame count to request from the Mixer/BSoundPlayer
// when g_realtimeAudio is true -- the value actually read from the active
// driver's own settings file (e.g. play_buffer_frames for hda) when
// auto-detected, or 128 as a generic fallback when --realtime is forced
// on manually without a cataloged driver to read from. Matching the scale
// of whatever the driver itself is actually configured for gives this
// hint the best chance of being honored, rather than assuming everyone's
// tuned to the same number the very first real-world test happened to
// use.
int32 g_realtimeBufferFrames = 128;

// ----------------------------------------------------------------------------
// Driver catalog for real-time detection: which drivers expose a *play*
// buffer frame count in their own settings file, and what it's called.
// Deliberately a small subset of RealTimeGUI's own full catalog -- hrecord
// only ever needs the play side (the tapped/mixed audio gets played back
// locally via BSoundPlayer, see SetupDesktopAudioTap's own "hrecord
// Playback" BSoundPlayer -- record_buffer_frames-style keys, where a
// driver has them, are irrelevant here), and only for drivers actually
// confirmed to expose one. Every entry below was confirmed the same way
// RealTimeGUI's catalog was: reading that driver's own settings file and
// publish_devices()/make_device_names() source directly in haiku/haiku's
// src/add-ons/kernel/drivers/audio/ tree, not assumed by pattern-matching
// driver names against their own devfs path (unreliable -- usb_audio's
// own devfs segment is "usb", not "usb_audio", for instance).
// ----------------------------------------------------------------------------
struct RealtimeDriverProfile {
    const char* devfsSegment;     // subdirectory name under /dev/audio/hmulti/
    const char* settingsFileName; // exact filename under ~/config/settings/kernel/drivers/
    const char* framesKey;        // settings-file key controlling play buffer size
};

const RealtimeDriverProfile kRealtimeDriverProfiles[] = {
    { "hda", "hda.settings", "play_buffer_frames" },
    { "auich", "auich.settings", "buffer_frames" },
    { "es1370", "es1370.settings", "buffer_frames" },
    { "echo", "echo.settings", "buffer_frames" },
    { "emuxki", "emuxki.settings", "buffer_frames" },
    { "ice1712", "ice1712.settings", "buffer_size" },
};
const int32 kRealtimeDriverProfileCount =
    sizeof(kRealtimeDriverProfiles) / sizeof(kRealtimeDriverProfiles[0]);

// Reads a driver settings file's full contents, or an empty string if it
// doesn't exist.
static std::string ReadDriverSettingsFile(const std::string& path) {
    std::string result;
    FILE* f = fopen(path.c_str(), "r");
    if (f == nullptr)
        return result;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        result.append(buf, n);
    fclose(f);
    return result;
}

// Finds `key`'s value on the first genuinely ACTIVE (uncommented) line in
// `content`. A commented-out line is inert to the driver either way, and
// -- per RealTimeGUI's own confirmed real-world finding -- may just be a
// worked example embedded inside a header comment, not a real disabled
// setting (hda.settings's own header shows "#     play_buffer_frames
// 1024" purely as documentation), so this never even looks at one.
// Returns true and fills *outValue if an active match was found.
static bool FindActiveSettingValue(const std::string& content, const char* key,
        int32* outValue) {
    std::string keyStr(key);
    size_t lineStart = 0;
    while (lineStart < content.size()) {
        size_t lineEnd = content.find('\n', lineStart);
        if (lineEnd == std::string::npos)
            lineEnd = content.size();

        const std::string& line = content; // search within lineStart..lineEnd
        size_t firstNonSpace = lineStart;
        while (firstNonSpace < lineEnd
                && (line[firstNonSpace] == ' ' || line[firstNonSpace] == '\t'))
            firstNonSpace++;

        if (firstNonSpace < lineEnd && line[firstNonSpace] != '#'
                && lineEnd - firstNonSpace >= keyStr.size()
                && line.compare(firstNonSpace, keyStr.size(), keyStr) == 0) {
            size_t afterKey = firstNonSpace + keyStr.size();
            if (afterKey >= lineEnd || line[afterKey] == ' ' || line[afterKey] == '\t') {
                *outValue = atol(line.c_str() + afterKey);
                return true;
            }
        }

        lineStart = lineEnd + 1;
    }
    return false;
}

// Scans /dev/audio/hmulti/ (the same place every Haiku audio driver
// publishes itself -- confirmed the same way RealTimeGUI's own catalog
// was, by reading each driver's own publish path directly) for the first
// published device this app has a real-time profile for, then checks
// whether *that driver's own* settings file has a genuinely active play
// buffer frame count set. Returns true and fills *outFrames if so -- the
// mere presence of an active line is itself strong evidence real-time
// buffers are actually in play, since every cataloged driver ships that
// key fully commented out by default.
// Set by DetectRealtimeAudioSettings: whether the active driver is one this app has a profile for.
static bool g_knownRealtimeDriver = false;

static bool DetectRealtimeAudioSettings(int32* outFrames) {
    DIR* dir = opendir("/dev/audio/hmulti");
    if (dir == nullptr)
        return false;

    const RealtimeDriverProfile* profile = nullptr;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        for (int32 i = 0; i < kRealtimeDriverProfileCount; i++) {
            if (strcmp(entry->d_name, kRealtimeDriverProfiles[i].devfsSegment) == 0) {
                profile = &kRealtimeDriverProfiles[i];
                break;
            }
        }
        if (profile != nullptr)
            break;
    }
    closedir(dir);

    if (profile == nullptr)
        return false;
    g_knownRealtimeDriver = true;

    BPath settingsDirPath;
    std::string settingsDir;
    if (find_directory(B_USER_SETTINGS_DIRECTORY, &settingsDirPath) == B_OK) {
        settingsDirPath.Append("kernel/drivers");
        settingsDir = settingsDirPath.Path();
    } else {
        // Fallback matching every driver's own settings-file header comment
        // ("This file should be moved to ~/config/settings/kernel/drivers/").
        settingsDir = "/boot/home/config/settings/kernel/drivers";
    }

    std::string targetPath = settingsDir + "/" + profile->settingsFileName;
    std::string content = ReadDriverSettingsFile(targetPath);
    if (content.empty())
        return false;

    return FindActiveSettingValue(content, profile->framesKey, outFrames);
}

// ============================================================================
// Screen recording quality profiles
//
// Capturing and MJPEG-encoding the whole screen at native resolution, every
// frame, at 30fps with no cap on either was consistently pegging a full CPU
// core -- enough to make the mouse visibly lag, since Haiku's own input/
// compositing work was fighting hrecord for that core. Frame rate and
// capture resolution are what actually drive that cost (both the sws_scale
// colorspace conversion and the MJPEG encode itself are roughly linear in
// pixel count and frame count), so those are the two levers each profile
// tunes; JPEG quality is varied alongside them mostly because it's the
// expected shape of a "quality" profile and it does trade off output size.
// ============================================================================
struct VideoProfile {
    const char* name;
    int fps;
    int maxDimension; // longest edge, in pixels; 0 = record at native resolution
    int swsFlags;      // sws_scale algorithm: cheaper flags cost less CPU per frame
    int jpegQScale;    // FFmpeg constant-quantizer scale, 1 (best) .. 31 (worst)
};

const VideoProfile kVideoProfiles[3] = {
    { "low",    15, 1280, SWS_FAST_BILINEAR, 20 },
    { "medium", 24, 1600, SWS_BILINEAR,      10 },
    { "high",   30, 0,    SWS_BICUBIC,        3 },
};

// ============================================================================
// --experimental-screen-capture: window-aware capture
//
// The default path re-reads the whole screen and re-runs sws_scale's
// colorspace conversion over every pixel, every frame, regardless of how
// much of the screen actually changed since the last one -- simple and
// always correct, but wasteful on a desktop where windows only cover part
// of the screen: the bare wallpaper/Deskbar area gets reconverted for no
// reason every single frame.
//
// This mode still encodes the *whole* composited frame every time (MJPEG
// is intra-only -- there's no such thing as "only encode the part that
// changed," unlike H.264/VP9's delta frames). But it does NOT re-read the
// whole screen every frame: BScreen::GetBitmap()'s own bounds parameter is
// a genuine partial-capture primitive (confirmed by reading RemoteControl's
// RCServer, which is built on exactly this), so only the screen regions
// actually covered by a window (plus the mouse cursor -- see below) get
// freshly read from app_server each frame; the rest of the screen (the
// bare wallpaper/Deskbar area) is a cached buffer, only re-read in full
// when the window layout itself changes. That cheap, bounded read is the
// real win here -- confirmed against real hardware to make mouse
// responsiveness noticeably better while recording, roughly the
// difference between hrecord's default capture and how RemoteControl's
// own RCClient feels.
//
// Conversion (the BGRA capture buffer -> the encoder's YUV pixel format)
// is a completely separate concern from capture, and happens exactly
// once per frame, over the whole composited buffer at once -- identical
// in shape to the default path's own conversion step. An earlier version
// of this mode ran its own independent sws_scale per window/cursor
// region instead, which read cheaply but produced a visible seam/halo
// right at each region's own edge (a small region scaled in isolation
// has no visibility into the real pixels just outside it). Pasting each
// region's raw captured pixels directly into the cached buffer with a
// plain memcpy, then running one single full-frame convert, keeps the
// cheap-read win while producing output identical in kind to the trusted
// default path -- no seam, because there's only one scale operation
// covering the whole frame, with full context everywhere.
//
// Two things this deliberately does NOT do, because doing them would be
// wrong, not just less efficient:
//   - It does not skip re-converting a window just because its *frame*
//     (position/size) hasn't moved. A window's own content can change for
//     any reason that has nothing to do with its frame -- a blinking
//     cursor, scrolling text, a VU meter, a video playing -- so every
//     tracked window's pixels are freshly captured and converted every
//     single frame, unconditionally. Only the true background (the area
//     no window covers) is cached, and only until the window layout
//     itself changes.
//   - It does not ignore the mouse cursor just because it isn't a window.
//     BScreen::ReadBitmap() bakes the cursor into the captured pixels, but
//     the cursor's own position isn't reported by anything in the window
//     list, so a small region around wherever it currently is gets
//     refreshed every frame too, exactly like a window's own region --
//     otherwise the cursor would visibly freeze in place except when some
//     window's frame happens to change.
//
// A consequence worth knowing: while a window is actively being dragged
// or resized, its frame changes on every single frame by definition, so
// the background gets rebuilt every frame during that -- no visual
// artifacts, just no speedup for that specific moment. That's the correct
// trade-off (never risk a stale background under a moving window), not a
// bug to fix.
bool g_experimentalScreenCapture = false;

// ============================================================================
// --screen-capture-rcserver-method: blind uniform-tile capture
//
// A second, independent alternative to the default path, built to answer a
// direct question: does --experimental-screen-capture's speedup actually
// depend on knowing which regions are windows, or would any scheme that
// reads the screen in small bounded pieces get a similar win? This mode
// throws away all window-kit knowledge and uses the technique RemoteControl's
// own RCServer is actually built on (read straight from its source): divide
// the screen into a fixed grid of small tiles, and round-robin through them
// continuously -- a handful of tiles get freshly read via
// BScreen::GetBitmap() every frame, cycling through the whole screen over
// several frames, rather than reading it all at once.
//
// Where this differs from --experimental-screen-capture, deliberately:
//   - No window tracking, no private Window Kit API, no concept of "window"
//     at all -- just a uniform grid over the whole screen. Simpler, and
//     doesn't depend on client_window_info's field layout matching between
//     Haiku builds (see the readme's own unconfirmed-assumptions list for
//     --experimental-screen-capture).
//   - Change detection is byte-level, not structural: each freshly read tile
//     is memcmp()'d against whatever's cached there from its last read, and
//     the (comparatively expensive) memcpy paste into the persistent capture
//     buffer only happens when the bytes actually differ. This can, in
//     principle, skip work --experimental-screen-capture can't: a window
//     whose frame hasn't moved but is genuinely fully static (no blinking
//     cursor, no video, nothing) still gets an unconditional fresh capture +
//     paste there every frame; here, a tile over that same static content
//     would come up unchanged in the memcmp and get skipped entirely.
//   - The trade-off: because tiles cycle round-robin rather than all being
//     current every frame, any single tile can be up to a full cycle old
//     (screen area / tiles refreshed per frame) at the moment it's
//     composited -- unlike the window-aware mode, which always refreshes
//     every window's full region every single frame, this mode has no
//     equivalent guarantee for any specific piece of the screen.
//
// The mouse cursor is a special case here for the same reason it is in
// --experimental-screen-capture: it moves every frame, so relying on
// whichever tile it happens to be sitting in to come up in the round-robin
// rotation would make it look laggy/stale. Instead the cursor's own region
// gets an unconditional refresh (reusing RefreshScreenRegion, the same
// helper the window-aware mode uses) every single frame, on top of the
// tile rotation.
bool g_screenCaptureRcserverMethod = false;

// Tile edge length, in native pixels -- matches RCServer's own default
// mSquareSize (sources/RCServer/ScreenServer.cpp).
const int kRcserverTileSize = 100;

// How far the adaptive burst multiplier (see rcserverBurstMultiplier's own
// comment) can ramp the per-frame tile budget above the baseline
// once-per-second cadence, and how much churn (the fraction of this
// frame's sampled tiles that actually changed) is enough to ramp it up
// another notch rather than let it decay back down.
const int kRcserverMaxBurstMultiplier = 8;
const double kRcserverChurnThreshold = 0.12;

// Above this fraction of sampled tiles changing in one pass, tiling has
// stopped paying for itself -- see rcserverFallbackFramesRemaining's own
// comment for why and what happens instead. Deliberately much higher than
// kRcserverChurnThreshold above: that one asks "is anything worth
// chasing harder," this one asks "is almost everything changing anyway,"
// a different, much rarer condition.
const double kRcserverFallbackChurnThreshold = 0.6;

// ============================================================================
// --hybrid-capture: window-aware capture, rcserver-sized reads
//
// Real-world testing of both modes above surfaced a specific hypothesis
// for why --screen-capture-rcserver-method's mouse responsiveness beat
// --experimental-screen-capture's, despite both doing small, bounded
// reads: --experimental-screen-capture's own reads aren't actually
// bounded in size -- RefreshScreenRegion captures a tracked window's
// *entire* rectangle in one BScreen::GetBitmap() call, so a large or
// maximized window means one large read, every single frame, which is
// exactly the kind of app_server contention the whole design was meant
// to avoid. --screen-capture-rcserver-method never issues a call bigger
// than a fixed 100x100 tile, no matter what's on screen, and that small,
// uniform call size is the most likely explanation for it interleaving
// so much better with input handling.
//
// This mode is the direct test of that hypothesis: identical to
// --experimental-screen-capture's own architecture (window tracking,
// per-frame full-window refresh for correctness, one shared background
// buffer, one full-frame sws_scale) -- the only change is that each
// tracked window's own region is captured through a grid of small,
// fixed-size tiles (RefreshScreenRegionTiled, reusing
// kRcserverTileSize) instead of one BScreen::GetBitmap() call sized to
// the whole window. Same total bytes read, same per-frame correctness
// guarantee (no round-robin, no staleness risk, no drag fragmentation,
// no visualizer pathological case -- this never touches the
// screen-wide blind tiling --screen-capture-rcserver-method does), just
// chunked into many small calls instead of one large one. If the
// hypothesis above is right, this should combine
// --screen-capture-rcserver-method's mouse feel with
// --experimental-screen-capture's already-confirmed artifact-free
// correctness. Unconfirmed pending real-world testing.
bool g_hybridCapture = false;

// ============================================================================
// Default capture: the whole screen, every frame, through small,
// rcserver-sized tiles -- no window tracking, no caching
//
// This used to be an opt-in experiment (--tiled-capture, testing the same
// hypothesis --hybrid-capture does -- does read call *size* alone explain
// --screen-capture-rcserver-method's mouse-responsiveness edge? -- with
// window tracking removed from the equation entirely rather than kept).
// Real-world testing confirmed it: every single frame, the whole screen
// gets refreshed through a grid of small, fixed-size tiles (reusing
// RefreshScreenRegionTiled, the same helper --hybrid-capture uses for
// window regions, just applied to the full screen rect instead) -- no
// window API, no background caching, no layout-change detection, no
// persistent state carried between frames at all. Every tile is read
// fresh and pasted every frame, exactly matching the original default's
// own "every pixel current, every frame" guarantee -- so, unlike
// --screen-capture-rcserver-method, there's no round-robin staleness risk
// and no drag-fragmentation trade-off, and unlike --hybrid-capture/
// --experimental-screen-capture, no dependency on Haiku's private Window
// Kit API at all. The cursor needs no special handling either, for the
// same reason: it's wherever it is, and every tile refreshes every frame
// regardless, so there's nothing that could ever leave it stale.
//
// With this confirmed and promoted to the default, the *original*
// default -- one plain BScreen::ReadBitmap() call covering the whole
// screen, every frame, no tiling at all -- moved behind its own explicit
// opt-in flag, --raw-capture (see g_rawCapture below), rather than being
// removed: the simplest possible code path, with the fewest moving parts
// and the least IPC overhead per frame (one call instead of many small
// ones), in case tiling's own overhead ever turns out to matter on some
// specific piece of hardware.
//
// --tiled-capture itself is still accepted as an explicit flag (an
// inert confirmation of the default, for anyone who typed it out of
// habit) -- see main() for how it's now handled.
// ============================================================================

// The original default capture path, now opt-in only: one plain
// BScreen::ReadBitmap() call covering the whole screen, every frame, no
// tiling, no window tracking, no caching -- the simplest possible code
// path this project has ever shipped. Kept available via --raw-capture
// as a fallback now that tiled reads are the default, in case tiling's
// own per-frame IPC-call overhead (many small GetBitmap() calls instead
// of one big ReadBitmap()) ever turns out to matter more than the
// responsiveness win it was confirmed to bring on the hardware this was
// tested against.
bool g_rawCapture = false;

// ============================================================================
// --direct-tiled-capture: the same default tile grid (RefreshScreenRegion/
// RefreshScreenRegionTiled), but each tile read through a BDirectWindow's
// raw framebuffer pointer (a local memcpy) instead of BScreen::GetBitmap()
// (an app_server IPC round trip) -- prior art: jackburton79/bescreencapture
// does something similar for its own capture path.
//
// This looks, at first glance, like exactly what research/README.md already
// ruled out: reading past a window's own bounds. It isn't the same claim.
// That research was about whether BDirectWindow could see an *occluded*
// window's own content while some other window was drawn on top of it (it
// can't -- Haiku keeps no off-screen buffer for content that isn't the
// frontmost thing on screen at those pixels, so there's nothing there to
// read no matter the access method). This is different: reading arbitrary
// *on-screen, unoccluded* pixels through a window that has nothing to do
// with them, which is possible because DirectWindowInfo::SetState() itself
// (app_server, confirmed by reading its actual source) clones the *whole*
// area backing whatever HWInterface::FrontBuffer() the accelerant reports,
// not something scoped to the connecting window -- confirmed independently
// by jackburton79/bescreencapture's own shipped ReadBitmap() doing exactly
// this against an arbitrary capture-area rect from a small, unrelated UI
// window.
//
// Whether that pointer is actually *safe* to read beyond the connecting
// window's own rows varies by accelerant, though: this project's own prior
// research (research/directwindow_probe.cpp's --desktop-read-test) found a
// real, real-hardware crash doing exactly this on one experimental
// accelerant, despite SupportsWindowMode() reporting true -- so that check
// alone is not trusted here. SetupDirectCapture() below only ever leaves
// g_directCaptureVerified true after SupportsWindowMode(), a successful
// connection, a matching pixel format, AND a real out-of-window-bounds
// probe read -- signal-guarded the same way that research already proved
// necessary, and additionally checked byte-for-byte against a real
// BScreen::ReadBitmap() at the same point, which catches a wrong-but-non-
// crashing read too (a bug along these lines -- an offset computed in
// pixels where the buffer layout expects bytes -- is what a read of
// jackburton79/bescreencapture's own ReadBitmap() turned up; RefreshScreen-
// Region's direct-read branch below is careful to multiply by bytesPerPixel
// for exactly that reason). Any failure at any step leaves
// g_directCaptureVerified false and every tile read keeps going through
// BScreen exactly as it does today -- the fallback this flag promises.
//
// Promoted to the default (see main()'s own g_directTiledCapture
// assignment) once real-world testing backed all of the above up: verifies
// safe and connects cleanly on real hardware, and -- once
// FastFramebufferCopy()'s SSE4.1 streaming-load fast path landed (see its
// own comment further down; real GPU-mapped framebuffer memory is
// typically write-combined, which ordinary memcpy handles poorly for
// reads) -- measured roughly 10x faster than plain BScreen tiled reads
// (~43-63ms/frame vs. the ~640-760ms/frame BScreen alone measured earlier)
// with no window-drag smearing left at all, the artifact this whole
// avenue was originally chasing. --direct-tiled-capture itself is still
// accepted as an explicit flag (an inert confirmation, same as
// --tiled-capture before it) for anyone who types it out of habit.
bool g_directTiledCapture = false;

// g_directCaptureHardwareSafe: set exactly once, by SetupDirectCapture(),
// after its full four-step verification passes -- a property of this
// driver/accelerant, confirmed once at startup, never re-verified per
// connection event.
//
// g_directCaptureVerified/g_directDesktopOrigin/g_directBytesPerRow/
// g_directBytesPerPixel: live, updated on *every* DirectConnected()
// callback thereafter (see UpdateDirectCaptureGeometry() below), not just
// the first one. A real crash on real hardware is what taught this
// project that distinction matters: DirectConnected() fires again on a
// workspace switch (this window uses B_FLOATING_ALL_WINDOW_FEEL
// specifically so it stays connected across workspaces, which is *why*
// it keeps firing) -- app_server can tear down and recreate the
// underlying buffer area at a new address when that happens, and the
// original code only ever captured the very first connection's geometry,
// in SetupDirectCapture(), then never updated it again. Reading through
// that stale pointer after a workspace switch reached memory not even
// listed in the crashing process's own area map -- a real, reported
// SIGSEGV inside FastFramebufferCopySSE41.
//
// All four are std::atomic because DirectConnected() runs on app_server's
// own dedicated callback thread (confirmed by Haiku's own documentation
// and this class's other comments), not the main thread the capture loop
// runs on -- plain globals written from one thread and read from another
// with no synchronization at all is a real data race, not just a
// theoretical one, once writes happen after startup instead of only
// before the capture loop begins. g_directCaptureVerified is the
// publish/commit flag: UpdateDirectCaptureGeometry() always stores the
// other three first, then g_directCaptureVerified last with release
// ordering, so a reader that observes it true (loaded with acquire
// ordering, see RefreshScreenRegion's own direct-read branch) is
// guaranteed to see the geometry that goes with it, never a torn mix of
// old and new.
std::atomic<bool> g_directCaptureHardwareSafe(false);
std::atomic<bool> g_directCaptureVerified(false);
std::atomic<const uint8_t*> g_directDesktopOrigin(nullptr);
std::atomic<uint32_t> g_directBytesPerRow(0);
std::atomic<int> g_directBytesPerPixel(0);

// The direct pointer is only read while the geometry it goes with cannot change under the reader: the capture loop counts itself in
// g_directReaders around each read, and DirectConnected() (which app_server calls again whenever the buffer or the screen mode
// changes) first switches the pointer off and waits for the readers to leave before it publishes anything. g_directGeneration is
// raised by every such call; the capture loop notes the one it has checked the screen size against (g_captureGeneration), and a
// read is only made while the two agree, so a buffer that changed in the middle of a frame is never read with the old size.
std::atomic<uint32_t> g_directGeneration(0);
std::atomic<int> g_directReaders(0);
uint32_t g_captureGeneration = 0;     // written and read by the capture loop only

// --direct-raw-capture: --raw-capture's own one-read-per-frame shape (no
// tiling), through the same verified-safe direct pointer
// --direct-tiled-capture uses. Real --logfps numbers on real hardware
// showed --direct-tiled-capture only modestly faster than the plain
// default (~642ms/frame vs. ~730-760ms/frame) -- not enough to meaningfully
// shrink the full-screen sweep time, so a real recording with a window
// being dragged still showed it smeared across two positions in one output
// frame. That pointed at the framebuffer memory itself (real GPU-mapped
// memory is typically write-combined, slow for CPU reads regardless of
// access method) as the actual bottleneck, not the many small IPC calls
// tiling was built to avoid. This mode tests a different angle on the same
// smearing problem: --raw-capture's own single whole-screen read already
// measured meaningfully faster than the tiled default even through plain
// BScreen (~400-425ms vs. ~730-760ms, see "Real hardware vs. virtual
// machines" above) -- purely from having far fewer, larger calls instead
// of many small ones, independent of the memory-bandwidth question. One
// big direct-pointer read combines both: whatever memory-bandwidth
// advantage the direct pointer has, plus one tight, uninterrupted copy
// loop instead of hundreds of small tile calls -- worth trying since it
// targets total sweep *time* more directly than either
// --direct-tiled-capture or --raw-capture alone did on their own.
bool g_directRawCapture = false;

// Recomputes the desktop-space origin pointer/stride/bytes-per-pixel from
// a fresh direct_buffer_info and publishes them -- called from
// DirectConnected() on *every* connection event once the hardware is
// known safe (see g_directCaptureHardwareSafe's own comment above for why
// this exists at all: a workspace switch fires DirectConnected() again
// with a real, different buffer, and this is what keeps the pointer this
// project actually reads through in sync with that instead of frozen at
// whatever it was at startup).
//
// mode == B_DIRECT_STOP means the buffer is going away right now
// (workspace switch, mode change, connection torn down) -- stops trusting
// the pointer immediately rather than risk reading it again before a
// fresh B_DIRECT_START/MODIFY arrives with new, valid geometry. The
// capture loop's own g_directCaptureVerified check (RefreshScreenRegion's
// direct-read branch) means this window is never longer than "one
// BScreen-based tile read instead of one direct-pointer read" -- a
// visible but brief slowdown during the switch, never a crash.
static void UpdateDirectCaptureGeometry(const direct_buffer_info& info, int mode) {
    // Whatever this call brings, the old geometry is no longer to be trusted: switch it off and wait until a read that is in
    // progress has finished (app_server expects the old buffer to be left alone by the time this returns).
    g_directCaptureVerified.store(false);
    for (int waited = 0; g_directReaders.load() > 0 && waited < 20000; waited++)
        snooze(50);
    g_directGeneration.fetch_add(1);

    if (mode == B_DIRECT_STOP) {
        return;
    }

    if (!g_directCaptureHardwareSafe.load(std::memory_order_relaxed)) {
        // SetupDirectCapture()'s own one-time verification hasn't passed
        // (or hasn't run) yet -- never trust geometry before that.
        return;
    }

    if (info.bits == nullptr || info.bytes_per_row == 0
            || (info.pixel_format != B_RGB32 && info.pixel_format != B_RGBA32)) {
        g_directCaptureVerified.store(false, std::memory_order_relaxed);
        return;
    }
    int bytesPerPixel = info.bits_per_pixel / 8;
    if (bytesPerPixel != 4) {
        g_directCaptureVerified.store(false, std::memory_order_relaxed);
        return;
    }

    // bits is the start of the screen's buffer (app_server gives the window's place separately, in window_bounds).
    const uint8_t* desktopOrigin = (const uint8_t*)info.bits;

    g_directDesktopOrigin.store(desktopOrigin, std::memory_order_relaxed);
    g_directBytesPerRow.store(info.bytes_per_row, std::memory_order_relaxed);
    g_directBytesPerPixel.store(bytesPerPixel, std::memory_order_relaxed);
    g_directCaptureVerified.store(true, std::memory_order_release);
}

// Adapted from research/directwindow_probe.cpp's own ProbeWindow, already
// validated on real hardware: B_DIRECT_START/STOP/MODIFY are mutually-
// exclusive *values* packed into buffer_state's low 4 bits
// (B_DIRECT_MODE_MASK), not independent flags, so they must be extracted
// and compared, never tested with a bare "&".
class DirectCaptureWindow : public BDirectWindow {
public:
    DirectCaptureWindow(BRect frame)
        : BDirectWindow(frame, "hrecord direct capture",
              B_NO_BORDER_WINDOW_LOOK, B_FLOATING_ALL_WINDOW_FEEL,
              B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_NOT_MOVABLE
                  | B_NOT_CLOSABLE | B_NOT_MINIMIZABLE | B_AVOID_FOCUS),
          fConnected(false),
          fConnectSem(create_sem(0, "hrecord_direct_connect")) {
        memset(&fInfo, 0, sizeof(fInfo));
    }

    ~DirectCaptureWindow() {
        delete_sem(fConnectSem);
    }

    // Called by app_server on its own dedicated thread, not this window's
    // usual message-handling thread -- including again later, e.g. on a
    // workspace switch (this window is B_FLOATING_ALL_WINDOW_FEEL
    // specifically so it stays connected across those), not just once at
    // startup. See UpdateDirectCaptureGeometry()'s own comment for why
    // every call here, not just the first, has to update the geometry
    // the capture loop actually reads through.
    virtual void DirectConnected(direct_buffer_info* info) {
        fLock.Lock();
        fInfo = *info;
        int mode = info->buffer_state & B_DIRECT_MODE_MASK;
        if (mode == B_DIRECT_START) {
            fConnected = true;
            release_sem(fConnectSem);
        } else if (mode == B_DIRECT_STOP) {
            fConnected = false;
        }
        fLock.Unlock();

        UpdateDirectCaptureGeometry(*info, mode);
    }

    bool WaitForConnect(bigtime_t timeoutUs) {
        status_t err = acquire_sem_etc(fConnectSem, 1, B_RELATIVE_TIMEOUT, timeoutUs);
        return err == B_OK;
    }

    direct_buffer_info Snapshot() {
        fLock.Lock();
        direct_buffer_info copy = fInfo;
        fLock.Unlock();
        return copy;
    }

private:
    BLocker fLock;
    bool fConnected;
    sem_id fConnectSem;
    direct_buffer_info fInfo;
};

// Typed as the derived class, not BDirectWindow* -- SetupDirectCapture()
// below calls WaitForConnect()/Snapshot(), which only exist on
// DirectCaptureWindow itself.
DirectCaptureWindow* g_directCaptureWindow = nullptr;

// The out-of-window-bounds probe read below is wrapped in this the same
// way research/directwindow_probe.cpp's --desktop-read-test already
// validated on real hardware: reading outside a connected window's own
// clip region is outside what the DirectWindow API contract promises is
// safe, so on some driver/hardware combination it can raise SIGSEGV/SIGBUS
// instead of just returning wrong bytes. sigsetjmp/siglongjmp turns that
// into a clean "not safe here" instead of taking hrecord itself down.
// --- The screen observer of a composited desktop (RenkuOS) ---
//
// On a desktop with a compositor, a BDirectWindow no longer gets the screen's own memory: app_server hands it its own window
// buffer (laid out like the screen, but holding only that window's pixels), so SetupDirectCapture()'s probe finds zeros and the
// capture falls back to BScreen reads, which are slow. RenkuOS's app_server has a way of its own to follow the screen: the
// client makes an area (screen size, 32 bits a pixel) and asks, with a message, for the parts of the screen that changed since
// its last read to be copied into it, straight from the compositor's drawing buffer. The first read copies the whole screen.
// The copy holds no cursor (neither does the direct framebuffer read here: this program never recorded one).
//
// The area is published through the same variables a DirectConnected() event publishes (origin, bytes per row, pixel size,
// verified), so RefreshScreenRegion()'s direct branch reads from it, as a local memcpy, with no change to the capture loops.
// The messages are in app_server's private protocol (ServerProtocol.h of RenkuOS); the codes are repeated here because the
// header of the system this is built on may not have them. A desktop without the observer answers the first message with an
// error (or not at all), and nothing here is used then.
static const int32 kScreenObserverStart = 'RSos';
static const int32 kScreenObserverStop = 'RSoe';
static const int32 kScreenObserverRead = 'RSor';
static area_id g_observerArea = -1;
static uint8* g_observerBits = nullptr;
static int32 g_observerBytesPerRow = 0;
std::atomic<bool> g_observerActive(false);

// Copies what changed on the screen into the area. false: it did not work (the screen has another size now, or app_server
// stopped answering): the caller falls back to BScreen reads.
static bool ScreenObserverRead() {
    BPrivate::AppServerLink link;
    link.StartMessage(kScreenObserverRead);
    link.Attach<area_id>(g_observerArea);
    link.Attach<int32>(g_observerBytesPerRow);
    int32 code = B_ERROR;
    if (link.FlushWithReply(code) != B_OK || code != B_OK)
        return false;
    int32 width = 0, height = 0, cursorGeneration = 0, count = 0;
    link.Read<int32>(&width);
    link.Read<int32>(&height);
    link.Read<int32>(&cursorGeneration);
    link.Read<int32>(&count);
    return width * 4 == g_observerBytesPerRow;
}

static void StopScreenObserver() {
    if (g_observerActive.exchange(false)) {
        g_directCaptureVerified.store(false, std::memory_order_release);
        BPrivate::AppServerLink link;
        link.StartMessage(kScreenObserverStop);
        int32 code;
        link.FlushWithReply(code);
    }
    if (g_observerArea >= 0) {
        delete_area(g_observerArea);
        g_observerArea = -1;
        g_observerBits = nullptr;
    }
}

// Starts following the screen when this is a composited desktop that can do it. Needs the connection to app_server (the
// BApplication), and the size of the screen as the capture loop has it.
static bool SetupScreenObserver(int width, int height) {
    typedef bool (*IsCompositedFunction)();
    IsCompositedFunction isComposited = (IsCompositedFunction)dlsym(RTLD_DEFAULT, "is_composited_desktop");
    if (isComposited == nullptr || !isComposited())
        return false;

    g_observerBytesPerRow = width * 4;
    size_t size = (size_t)g_observerBytesPerRow * height;
    size = (size + B_PAGE_SIZE - 1) & ~((size_t)B_PAGE_SIZE - 1);
    void* address = nullptr;
    g_observerArea = create_area("hrecord screen observer", &address, B_ANY_ADDRESS, size, B_NO_LOCK,
        B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
    if (g_observerArea < 0) {
        g_observerArea = -1;
        return false;
    }
    g_observerBits = (uint8*)address;

    {
        BPrivate::AppServerLink link;
        link.StartMessage(kScreenObserverStart);
        int32 code = B_ERROR;
        if (link.FlushWithReply(code) != B_OK || code != B_OK) {
            std::cout << "[i] screen observer: app_server did not start one (" << strerror(code)
                      << "); capturing with BScreen reads." << std::endl;
            delete_area(g_observerArea);
            g_observerArea = -1;
            g_observerBits = nullptr;
            return false;
        }
    }
    g_observerActive.store(true);

    // The first read copies the whole screen: if it does not come back right, the observer is not used.
    if (!ScreenObserverRead()) {
        std::cout << "[i] screen observer: the first read of the screen failed; capturing with BScreen reads." << std::endl;
        StopScreenObserver();
        return false;
    }

    g_directDesktopOrigin.store(g_observerBits, std::memory_order_relaxed);
    g_directBytesPerRow.store((uint32_t)g_observerBytesPerRow, std::memory_order_relaxed);
    g_directBytesPerPixel.store(4, std::memory_order_relaxed);
    g_directCaptureHardwareSafe.store(true);
    g_directCaptureVerified.store(true, std::memory_order_release);
    std::cout << "[i] screen observer: following the composited screen (" << width << "x" << height
              << "), only what changed is copied each frame; no BDirectWindow is used." << std::endl;
    return true;
}

static sigjmp_buf g_directCaptureSegvJmpBuf;
static volatile sig_atomic_t g_inDirectCaptureRiskyRead = 0;

static void DirectCaptureSegvHandler(int sig) {
    if (g_inDirectCaptureRiskyRead) {
        siglongjmp(g_directCaptureSegvJmpBuf, sig);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

// Sets up a small, otherwise-unused BDirectWindow purely to get a raw
// framebuffer pointer, and only trusts it for real capture after every
// check in g_directTiledCapture's own comment above passes. Called once,
// from main(), after haikuApp (the BApplication main() already
// constructs) exists -- BDirectWindow needs a registered app to connect
// through, same as everything else here, but a *second* BApplication in
// the same team isn't legal, so this reuses that one rather than making
// its own. Constructed and Show()n on this same (main()'s) thread, which
// sidesteps a real deadlock research/directwindow_probe.cpp's own
// ProbeWindow hit: a freshly constructed BWindow starts out locked by
// whichever thread constructed it, and Show()'s internal BLooper::Run()
// needs that same thread to be the one holding that lock -- true here by
// construction, since nothing hands this window off to another thread
// first. Leaves every global above untouched (so g_directCaptureVerified
// stays false) on any failure.
static void SetupDirectCapture() {
    // Borderless, tiny (4x4) and far off the screen: it is only there for the buffer pointer, which is the whole screen's
    // wherever the window is. (In the screen's corner it showed as a white dot, in the recording too; just off the screen,
    // as one in the Workspaces replicant, which draws windows shrunk.)
    BRect frame(-4000, -4000, -3997, -3997);
    g_directCaptureWindow = new DirectCaptureWindow(frame);

    if (!g_directCaptureWindow->SupportsWindowMode()) {
        std::cout << "[!] --direct-tiled-capture: this video driver doesn't support "
            "BDirectWindow's windowed mode; using the default (BScreen) tiled capture "
            "instead." << std::endl;
        return;
    }

    g_directCaptureWindow->Show();

    if (!g_directCaptureWindow->WaitForConnect(5000000)) {
        std::cout << "[!] --direct-tiled-capture: never got a DirectWindow connection "
            "within 5s; using the default (BScreen) tiled capture instead." << std::endl;
        return;
    }

    direct_buffer_info info = g_directCaptureWindow->Snapshot();

    // Verbose dump, always printed once connected -- mirrors
    // research/directwindow_probe.cpp's own diagnostic output, so a report
    // back doesn't need a second run with extra flags to be useful.
    std::cout << "[i] --direct-tiled-capture: DirectConnected() info:" << std::endl;
    std::cout << "    bits: " << (void*)info.bits << std::endl;
    std::cout << "    bytes_per_row: " << info.bytes_per_row << std::endl;
    std::cout << "    bits_per_pixel: " << info.bits_per_pixel << std::endl;
    std::cout << "    pixel_format: " << (int)info.pixel_format << std::endl;
    std::cout << "    window_bounds: (" << info.window_bounds.left << ","
        << info.window_bounds.top << ")-(" << info.window_bounds.right << ","
        << info.window_bounds.bottom << ")" << std::endl;
    std::cout << "    clip_bounds: (" << info.clip_bounds.left << ","
        << info.clip_bounds.top << ")-(" << info.clip_bounds.right << ","
        << info.clip_bounds.bottom << ")" << std::endl;
    std::cout << "    clip_list_count: " << info.clip_list_count << std::endl;

    if (info.bits == nullptr || info.bytes_per_row == 0) {
        std::cout << "[!] --direct-tiled-capture: connected, but got no usable buffer "
            "pointer; using the default (BScreen) tiled capture instead." << std::endl;
        return;
    }

    // Only B_RGB32/B_RGBA32 line up byte-for-byte with the BGRA buffers
    // this project already captures into -- anything else would need a
    // real pixel-format conversion per tile read, defeating the point of
    // a raw memcpy.
    if (info.pixel_format != B_RGB32 && info.pixel_format != B_RGBA32) {
        std::cout << "[!] --direct-tiled-capture: screen isn't in a 32-bit-per-pixel "
            "color mode (this project only captures BGRA); using the default "
            "(BScreen) tiled capture instead." << std::endl;
        return;
    }

    int bytesPerPixel = info.bits_per_pixel / 8;
    if (bytesPerPixel != 4) {
        std::cout << "[!] --direct-tiled-capture: unexpected bits_per_pixel ("
            << info.bits_per_pixel << "); using the default (BScreen) tiled capture "
            "instead." << std::endl;
        return;
    }

    // bits is the start of the screen's buffer (app_server gives the window's place separately, in window_bounds).
    const uint8_t* desktopOrigin = (const uint8_t*)info.bits;

    // The actual safety test: read one pixel well outside this window's own
    // tiny (4x4, off the screen) bounds -- the screen's own center, so
    // this stays a meaningful test regardless of screen resolution -- and
    // compare it against a BScreen::ReadBitmap() of that same screen point.
    BScreen screen;
    BRect screenFrame = screen.Frame();
    int probeX = (int)(screenFrame.Width() / 2.0f);
    int probeY = (int)(screenFrame.Height() / 2.0f);
    BRect probeRect(probeX, probeY, probeX, probeY);
    BBitmap refBitmap(probeRect, B_RGB32);
    if (screen.ReadBitmap(&refBitmap, false, &probeRect) != B_OK) {
        std::cout << "[!] --direct-tiled-capture: couldn't get a reference read for "
            "the safety check; using the default (BScreen) tiled capture instead." << std::endl;
        return;
    }

    const uint8_t* probePtr = desktopOrigin
        + (size_t)probeY * info.bytes_per_row + (size_t)probeX * bytesPerPixel;

    struct sigaction sa, oldSegv, oldBus;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = DirectCaptureSegvHandler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &oldSegv);
    sigaction(SIGBUS, &sa, &oldBus);

    bool safe = false;
    uint8_t probeBytes[4] = {0, 0, 0, 0};
    int caughtSignal = sigsetjmp(g_directCaptureSegvJmpBuf, 1);
    if (caughtSignal == 0) {
        g_inDirectCaptureRiskyRead = 1;
        memcpy(probeBytes, probePtr, 4);
        g_inDirectCaptureRiskyRead = 0;
        safe = true;
    } else {
        g_inDirectCaptureRiskyRead = 0;
    }

    sigaction(SIGSEGV, &oldSegv, nullptr);
    sigaction(SIGBUS, &oldBus, nullptr);

    if (!safe) {
        std::cout << "[!] --direct-tiled-capture: reading outside this window's own "
            "region crashed (caught safely) on this video driver -- it doesn't share "
            "one whole-screen buffer with windowed DirectWindow clients here. Using "
            "the default (BScreen) tiled capture instead." << std::endl;
        return;
    }

    uint8_t* refBytes = (uint8_t*)refBitmap.Bits();
    char probeHex[16], refHex[16];
    snprintf(probeHex, sizeof(probeHex), "%02x %02x %02x %02x",
        probeBytes[0], probeBytes[1], probeBytes[2], probeBytes[3]);
    snprintf(refHex, sizeof(refHex), "%02x %02x %02x %02x",
        refBytes[0], refBytes[1], refBytes[2], refBytes[3]);
    std::cout << "[i] --direct-tiled-capture: probe pixel at screen (" << probeX << ","
        << probeY << ") -- direct-pointer bytes: " << probeHex
        << ", BScreen::ReadBitmap() bytes: " << refHex << std::endl;
    if (memcmp(probeBytes, refBytes, 4) != 0) {
        std::cout << "[!] --direct-tiled-capture: the direct-pointer read didn't match "
            "a real screen read at the same point -- using the default (BScreen) "
            "tiled capture instead." << std::endl;
        return;
    }

    // desktopOrigin/bytesPerPixel computed just above are only used for
    // the probe read (a real, verified-correct-once sample); the globals
    // the capture loop actually reads through are populated by the same
    // helper DirectConnected() calls on every later connection event, so
    // they stay in sync with reality instead of frozen at this moment --
    // see g_directCaptureHardwareSafe's own comment for why that matters.
    g_directCaptureHardwareSafe.store(true, std::memory_order_relaxed);
    UpdateDirectCaptureGeometry(info, info.buffer_state & B_DIRECT_MODE_MASK);
    std::cout << "[i] --direct-tiled-capture: verified safe on this video driver -- "
        "using the direct framebuffer pointer instead of BScreen for tile reads." << std::endl;
}

#ifdef __x86_64__
#include <smmintrin.h> // _mm_stream_load_si128 (MOVNTDQA) -- SSE4.1

// The bulk-copy half of FastFramebufferCopy() below, split into its own
// function so only *this* function is compiled for SSE4.1 -- the rest of
// the file stays on whatever baseline -march the Makefile targets, and
// __builtin_cpu_supports() at the one call site below gates whether this
// ever actually runs, so a CPU that predates SSE4.1 (2008+, never assumed)
// simply never reaches it. Guarded to __x86_64__ only, not __i386__ too:
// this project's 32-bit (BePC) build uses a separate, much older gcc2-era
// compiler for BeOS ABI compatibility that doesn't support this attribute
// or __builtin_cpu_supports() at all, and never defines __x86_64__, so
// this whole block naturally compiles out for that toolchain.
__attribute__((target("sse4.1")))
static void FastFramebufferCopySSE41(void* dst, const void* src, size_t bytes) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    size_t chunks = bytes / 16;
    for (size_t i = 0; i < chunks; i++) {
        // Haiku's gcc13 declares _mm_stream_load_si128() as taking a
        // non-const __m128i* (some libc/gcc versions differ on this) --
        // the framebuffer memory itself is never actually written through
        // this pointer, only read, so casting away const here is safe.
        __m128i v = _mm_stream_load_si128((__m128i*)(const_cast<uint8_t*>(s)));
        _mm_storeu_si128((__m128i*)d, v);
        s += 16;
        d += 16;
    }
    size_t remainder = bytes - chunks * 16;
    if (remainder > 0) {
        memcpy(d, s, remainder);
    }
}
#endif

// Copies `bytes` bytes from src (framebuffer memory) to dst. Real
// GPU-mapped framebuffer memory is typically write-combined -- a memory
// type ordinary MOV-based reads (what a plain memcpy uses) are known to
// handle poorly, since write-combining is optimized for writes, not
// reads. SSE4.1's MOVNTDQA streaming-load instruction exists specifically
// for fast reads from that memory type, so this uses it for the bulk of
// the copy whenever the CPU actually supports it (checked once, via
// __builtin_cpu_supports(), never assumed) and src happens to be 16-byte
// aligned -- true by construction for --direct-raw-capture's own
// whole-screen reads (row 0 of a page-aligned buffer, and every
// bytes_per_row afterwards, since bytes_per_row itself is always a
// multiple of 16 for a 32-bit-per-pixel native screen width), but not
// guaranteed for --direct-tiled-capture's own tile-boundary reads (tile
// size, kRcserverTileSize, isn't a multiple of 16) -- so this only takes
// the fast path when alignment actually holds, and falls back to plain
// memcpy otherwise. Always safe to call regardless of caller, hardware,
// or alignment.
static inline void FastFramebufferCopy(void* dst, const void* src, size_t bytes) {
#ifdef __x86_64__
    static int sHasSse41 = -1;
    if (sHasSse41 < 0) {
        sHasSse41 = __builtin_cpu_supports("sse4.1") ? 1 : 0;
    }
    if (sHasSse41 && ((uintptr_t)src & 15) == 0 && bytes >= 16) {
        FastFramebufferCopySSE41(dst, src, bytes);
        return;
    }
#endif
    memcpy(dst, src, bytes);
}

// One tracked window's on-screen rectangle, from Haiku's private Window
// Kit API (client_window_info -- the same struct hDesktop's own window
// tracking uses, via get_window_info()/BPrivate::get_window_order()).
struct TrackedWindowRect {
    int32 token;
    BRect frame; // screen coordinates, native (unscaled) resolution
};

// Enumerates currently-visible, normal application windows on the active
// workspace: BPrivate::get_window_order() returns every window's token
// for that workspace, then get_window_info() resolves each token to its
// frame/state. Minimized windows and non-normal windows (menus, tooltips,
// the Deskbar itself, etc. -- anything not B_NORMAL_WINDOW_FEEL) are
// skipped, matching what a viewer would actually expect "the apps" to
// mean.
//
// Order note: get_window_order() is assumed here to return tokens
// front-to-back (topmost first), so this reverses that order before
// returning -- callers should composite in the returned order (back to
// front) for overlapping windows to layer correctly. Unconfirmed against
// real hardware; if overlapping windows composite with the wrong one on
// top, this assumption is inverted and the fix is to stop reversing here.
static void EnumerateVisibleWindows(std::vector<TrackedWindowRect>* outWindows) {
    outWindows->clear();

    int32 workspace = current_workspace();
    int32* tokens = nullptr;
    int32 tokenCount = 0;
    if (BPrivate::get_window_order(workspace, &tokens, &tokenCount) != B_OK
            || tokens == nullptr) {
        return;
    }

    for (int32 i = 0; i < tokenCount; i++) {
        client_window_info* info = get_window_info(tokens[i]);
        if (info == nullptr)
            continue;

        if (!info->is_mini && info->feel == B_NORMAL_WINDOW_FEEL
                && (info->workspaces & (1 << workspace)) != 0) {
            BRect frame(info->window_left, info->window_top,
                info->window_right, info->window_bottom);
            if (frame.IsValid())
                outWindows->push_back({ tokens[i], frame });
        }
        free(info);
    }
    free(tokens);

    std::reverse(outWindows->begin(), outWindows->end());
}

// True if the tracked window set differs from last time in membership,
// order, or any frame -- the signal to rebuild the cached background.
// Z-order-only differences (same windows, same frames, different front-
// to-back order) also count, conservatively: cheap to check, and the
// alternative (silently keeping a background from before a z-order
// change) risks a stale sliver behind whichever window used to be on top.
static bool WindowLayoutChanged(const std::vector<TrackedWindowRect>& a,
        const std::vector<TrackedWindowRect>& b) {
    if (a.size() != b.size())
        return true;
    for (size_t i = 0; i < a.size(); i++) {
        if (a[i].token != b[i].token || a[i].frame != b[i].frame)
            return true;
    }
    return false;
}

// Refreshes one screen-space rectangle within screenBitmap -- a
// persistent, full native-resolution BGRA buffer -- with freshly
// captured pixels. Used for both window regions and the cursor region,
// every single frame, so screenBitmap always holds genuinely current
// pixels for every window/cursor region even though its background
// portion is only refreshed when the window layout changes (see the
// section comment above). A plain BGRA-to-BGRA byte copy, no color-space
// conversion -- that happens exactly once per frame, for the whole
// composited buffer at once, in the main loop below.
//
// This used to run its own independent sws_scale call per region,
// writing directly into the scaled output frame. That created a real,
// reported artifact: scaling a small region in isolation, with no
// visibility into the real pixels just outside it, produces a visibly
// different result right at its own edge than the same algorithm would
// produce as part of one continuous full-frame scale -- a soft seam/halo
// right around window borders. Switching the per-region filter to
// SWS_FAST_BILINEAR didn't fully fix it. Since a real user's own testing
// (htop) already showed the *read* was the actual bottleneck, not the
// scale, there was never a reason to also split the scale step -- this
// now does the cheap part (small, bounded reads, still the real win) and
// leaves the scale as one single full-frame call, identical in behavior
// to the default (non-experimental) path's own conversion, which is why
// the seam can't happen here: there's only one scale operation covering
// the whole frame, with full context everywhere.
//
// Reads only this rectangle directly from app_server via
// BScreen::GetBitmap()'s own bounds parameter -- not the whole screen --
// into a bitmap sized to exactly match it (via GetBitmap()'s own
// auto-sizing), rather than into screenBitmap directly at some computed
// offset. Deliberately, to sidestep an unconfirmed question about
// whether BScreen positions a partial capture at the destination
// bitmap's own origin or at the requested rectangle's absolute screen
// position. With an exact-sized destination those two possibilities are
// identical, so it doesn't matter which one is actually true.
static void CopyScreenRegion(BRect srcRectNative, BScreen& screen, BBitmap* screenBitmap,
        int nativeWidth, int nativeHeight) {
    int srcX = (int)floor(srcRectNative.left);
    int srcY = (int)floor(srcRectNative.top);
    int srcRight = (int)ceil(srcRectNative.right) + 1;
    int srcBottom = (int)ceil(srcRectNative.bottom) + 1;

    // Clamp to the screen's own bounds -- a window can report a frame
    // that's partially (or, for a window dragged off-screen, entirely)
    // outside them.
    if (srcX < 0) srcX = 0;
    if (srcY < 0) srcY = 0;
    if (srcRight > nativeWidth) srcRight = nativeWidth;
    if (srcBottom > nativeHeight) srcBottom = nativeHeight;
    if (srcRight <= srcX || srcBottom <= srcY)
        return; // degenerate (fully off-screen) -- nothing to do

    int rowBytes = (srcRight - srcX) * 4; // BGRA/RGB32 -- 4 bytes per pixel
    uint8_t* dstRow = (uint8_t*)screenBitmap->Bits()
        + (size_t)srcY * screenBitmap->BytesPerRow() + (size_t)srcX * 4;
    int dstStride = (int)screenBitmap->BytesPerRow();

    // Acquire ordering here pairs with UpdateDirectCaptureGeometry()'s own
    // release store of this same flag -- if this load sees true, the
    // three loads right below it are guaranteed to see the geometry that
    // goes with it, not a stale/torn mix from before the most recent
    // DirectConnected() event (which can land on a different thread at
    // any time, including mid-frame -- see g_directCaptureVerified's own
    // comment for the real crash, after a workspace switch, that not
    // having this cost the project).
    // (the read is announced first and the flags looked at after: DirectConnected() clears the flag and then waits for readers)
    g_directReaders.fetch_add(1);
    if (g_directCaptureVerified.load() && g_directGeneration.load() == g_captureGeneration) {
        // --direct-tiled-capture/--direct-raw-capture, verified safe by
        // SetupDirectCapture(): a raw read straight from the framebuffer
        // pointer, no app_server IPC call at all. srcX/srcY are multiplied
        // by bytesPerPixel here, not left as a bare pixel count -- see
        // g_directTiledCapture's own comment for the real bug this
        // avoids. FastFramebufferCopy() (see its own comment) uses a
        // streaming-load fast path when alignment allows -- guaranteed for
        // --direct-raw-capture's own whole-screen reads, opportunistic for
        // --direct-tiled-capture's tile-boundary ones -- and falls back to
        // plain memcpy otherwise either way, so this is always correct
        // regardless of which mode is active.
        const uint8_t* origin = g_directDesktopOrigin.load(std::memory_order_relaxed);
        uint32_t bytesPerRow = g_directBytesPerRow.load(std::memory_order_relaxed);
        int bytesPerPixel = g_directBytesPerPixel.load(std::memory_order_relaxed);
        if (bytesPerPixel > 0 && (uint64_t)nativeWidth * bytesPerPixel <= bytesPerRow) {
            const uint8_t* srcRow = origin
                + (size_t)srcY * bytesPerRow + (size_t)srcX * bytesPerPixel;
            for (int row = srcY; row < srcBottom; row++) {
                FastFramebufferCopy(dstRow, srcRow, rowBytes);
                srcRow += bytesPerRow;
                dstRow += dstStride;
            }
            g_directReaders.fetch_sub(1);
            return;
        }
    }
    g_directReaders.fetch_sub(1);

    BRect captureRect(srcX, srcY, srcRight - 1, srcBottom - 1);
    BBitmap* regionBitmap = nullptr;
    if (screen.GetBitmap(&regionBitmap, false, &captureRect) != B_OK || regionBitmap == nullptr)
        return;

    uint8_t* srcRow = (uint8_t*)regionBitmap->Bits();
    int srcStride = (int)regionBitmap->BytesPerRow();

    // The part of the rectangle that is on the screen: when the desktop has just got smaller (the resolution was changed while
    // recording) app_server hands back less than was asked for, and copying the whole rectangle would read past the bitmap.
    int gotWidth = (int)regionBitmap->Bounds().IntegerWidth() + 1;
    int gotHeight = (int)regionBitmap->Bounds().IntegerHeight() + 1;
    int copyBytes = std::min(rowBytes, gotWidth * 4);
    int copyBottom = std::min(srcBottom, srcY + gotHeight);

    for (int row = srcY; row < copyBottom; row++) {
        memcpy(dstRow, srcRow, copyBytes);
        srcRow += srcStride;
        dstRow += dstStride;
    }

    delete regionBitmap;
}

// --cursor, "cursor": the mouse pointer in the picture
std::atomic<bool> g_showCursor(false);
PointerEraser g_pointerEraser;

// Every read of the screen into the captured picture goes through here. On some video drivers app_server draws the pointer
// into the screen's own memory, so that every read has it: while it is not wanted it is taken out of what was read.
template<typename Read>
static void ReadScreenPart(BBitmap* screenBitmap, int nativeWidth, int nativeHeight, int left, int top, int right,
        int bottom, const Read& read) {
    if (g_showCursor.load(std::memory_order_relaxed)) {
        g_pointerEraser.Forget();
        read();
        return;
    }
    g_pointerEraser.Around((uint8*)screenBitmap->Bits(), screenBitmap->BytesPerRow(), nativeWidth, nativeHeight, left,
        top, right, bottom, read);
}

static void RefreshScreenRegion(BRect srcRectNative, BScreen& screen, BBitmap* screenBitmap,
        int nativeWidth, int nativeHeight) {
    const int left = std::max(0, (int)floor(srcRectNative.left));
    const int top = std::max(0, (int)floor(srcRectNative.top));
    const int right = std::min(nativeWidth, (int)ceil(srcRectNative.right) + 1);
    const int bottom = std::min(nativeHeight, (int)ceil(srcRectNative.bottom) + 1);
    if (right <= left || bottom <= top)
        return;
    ReadScreenPart(screenBitmap, nativeWidth, nativeHeight, left, top, right, bottom, [&]() {
        CopyScreenRegion(srcRectNative, screen, screenBitmap, nativeWidth, nativeHeight);
    });
}

static status_t ReadWholeScreen(BScreen& screen, BBitmap* screenBitmap, BRect* screenFrame, int nativeWidth,
        int nativeHeight) {
    status_t status = B_ERROR;
    ReadScreenPart(screenBitmap, nativeWidth, nativeHeight, 0, 0, nativeWidth, nativeHeight, [&]() {
        status = screen.ReadBitmap(screenBitmap, false, screenFrame);
    });
    return status;
}

// Remembers where the cursor was last frame, for RefreshCursorRegion below
// -- shared by every capture mode with dedicated cursor handling
// (--experimental-screen-capture, --hybrid-capture,
// --screen-capture-rcserver-method). Only one such mode is ever active in
// a single run, so one global is enough. (-1, -1) is the "no previous
// frame yet" sentinel -- a real cursor position is never negative.
BPoint g_lastCursorPos(-1, -1);

// Refreshes the screen region around the mouse cursor's current position
// -- and, separately, wherever it was last frame, if that's a different
// spot.
//
// A real, confirmed artifact: with only the *current* position's box
// refreshed each frame (this function's own predecessor), a mouse-trail
// ghosting artifact showed up in --experimental-screen-capture,
// --hybrid-capture, and --screen-capture-rcserver-method -- every mode
// with dedicated cursor handling -- but never in --tiled-capture, which
// refreshes the entire screen every frame regardless, leaving nothing for
// a stale cursor image to persist in. The mechanism: when the cursor
// moves far enough between two consecutive frames that the old and new
// boxes don't overlap, the *previous* frame's rendered cursor pixels --
// baked into screenBitmap by BScreen itself, the same way everything else
// this project captures is -- are never revisited by anything else (the
// background there is cached, unlike a tracked window's own region), so
// they persist indefinitely as a visible ghost until the cursor happens
// to pass back through that exact spot.
//
// Fixed by also refreshing the *previous* frame's box, as its own
// separate small, bounded read -- not by unioning the two rectangles
// into one, which could balloon into a large, mostly-empty read if the
// cursor jumped a long distance in one frame (e.g. a multi-monitor
// warp). Two small reads stay small regardless of how far apart the two
// positions are.
static void RefreshCursorRegion(BScreen& screen, BBitmap* screenBitmap,
        int nativeWidth, int nativeHeight) {
    BPoint cursorPos;
    uint32 cursorButtons;
    get_mouse(&cursorPos, &cursorButtons);

    BRect cursorRect(cursorPos.x - 8, cursorPos.y - 8,
        cursorPos.x + 32, cursorPos.y + 32);
    RefreshScreenRegion(cursorRect, screen, screenBitmap, nativeWidth, nativeHeight);

    if (g_lastCursorPos.x >= 0 && g_lastCursorPos != cursorPos) {
        BRect lastRect(g_lastCursorPos.x - 8, g_lastCursorPos.y - 8,
            g_lastCursorPos.x + 32, g_lastCursorPos.y + 32);
        RefreshScreenRegion(lastRect, screen, screenBitmap, nativeWidth, nativeHeight);
    }

    g_lastCursorPos = cursorPos;
}

// The --hybrid-capture counterpart to RefreshScreenRegion above: covers
// the exact same rectangle, with the exact same per-frame correctness
// guarantee (called unconditionally, every frame, for every tracked
// window -- nothing here is skipped or deferred), but through a grid of
// small, fixed-size (kRcserverTileSize) tiles instead of one
// BScreen::GetBitmap() call sized to the whole rectangle. See
// g_hybridCapture's own comment for why this specific change is the one
// being tested.
static void RefreshScreenRegionTiled(BRect srcRectNative, BScreen& screen,
        BBitmap* screenBitmap, int nativeWidth, int nativeHeight) {
    int left = (int)floor(srcRectNative.left);
    int top = (int)floor(srcRectNative.top);
    int right = (int)ceil(srcRectNative.right) + 1;
    int bottom = (int)ceil(srcRectNative.bottom) + 1;

    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (right > nativeWidth) right = nativeWidth;
    if (bottom > nativeHeight) bottom = nativeHeight;
    if (right <= left || bottom <= top)
        return; // degenerate (fully off-screen) -- nothing to do

    for (int tileTop = top; tileTop < bottom; tileTop += kRcserverTileSize) {
        int tileBottom = std::min(tileTop + kRcserverTileSize, bottom);
        for (int tileLeft = left; tileLeft < right; tileLeft += kRcserverTileSize) {
            int tileRight = std::min(tileLeft + kRcserverTileSize, right);
            RefreshScreenRegion(BRect(tileLeft, tileTop, tileRight - 1, tileBottom - 1),
                screen, screenBitmap, nativeWidth, nativeHeight);
        }
    }
}

// The --screen-capture-rcserver-method counterpart to RefreshScreenRegion
// above: captures one grid tile the same way (a small, exactly-sized
// BScreen::GetBitmap() read), but only pastes it into screenBitmap when its
// pixels actually differ from what's cached there -- a byte-level
// memcmp() against the previous capture of that same tile, the technique
// RCServer's own ScreenShot.cpp/ScreenServer.cpp use (CompareBitmaps).
// Note this only ever skips the *paste*, never the *read*: GetBitmap()
// still has to ask app_server for the tile's current pixels before there's
// anything to compare, so an unchanged tile costs one IPC round trip plus
// a memcmp, not zero. Returns true if the tile's pixels differed and
// screenBitmap was updated, false if the tile was degenerate (fully
// off-screen) or genuinely unchanged.
static bool CopyScreenTileIfChanged(BRect tileRectNative, BScreen& screen,
        BBitmap* screenBitmap, int nativeWidth, int nativeHeight) {
    int srcX = (int)tileRectNative.left;
    int srcY = (int)tileRectNative.top;
    int srcRight = (int)tileRectNative.right + 1;
    int srcBottom = (int)tileRectNative.bottom + 1;

    if (srcX < 0) srcX = 0;
    if (srcY < 0) srcY = 0;
    if (srcRight > nativeWidth) srcRight = nativeWidth;
    if (srcBottom > nativeHeight) srcBottom = nativeHeight;
    if (srcRight <= srcX || srcBottom <= srcY)
        return false; // degenerate (fully off-screen) -- nothing to do

    BRect captureRect(srcX, srcY, srcRight - 1, srcBottom - 1);
    BBitmap* tileBitmap = nullptr;
    if (screen.GetBitmap(&tileBitmap, false, &captureRect) != B_OK || tileBitmap == nullptr)
        return false;

    int rowBytes = (srcRight - srcX) * 4; // BGRA/RGB32 -- 4 bytes per pixel
    // (less comes back when the desktop has got smaller since the capture began)
    rowBytes = std::min(rowBytes, ((int)tileBitmap->Bounds().IntegerWidth() + 1) * 4);
    srcBottom = std::min(srcBottom, srcY + (int)tileBitmap->Bounds().IntegerHeight() + 1);
    int newStride = (int)tileBitmap->BytesPerRow();
    int cachedStride = (int)screenBitmap->BytesPerRow();
    uint8_t* cachedBase = (uint8_t*)screenBitmap->Bits()
        + (size_t)srcY * cachedStride + (size_t)srcX * 4;

    bool changed = false;
    uint8_t* newRow = (uint8_t*)tileBitmap->Bits();
    uint8_t* cachedRow = cachedBase;
    for (int row = srcY; row < srcBottom; row++) {
        if (memcmp(cachedRow, newRow, rowBytes) != 0) {
            changed = true;
            break;
        }
        newRow += newStride;
        cachedRow += cachedStride;
    }

    if (changed) {
        newRow = (uint8_t*)tileBitmap->Bits();
        cachedRow = cachedBase;
        for (int row = srcY; row < srcBottom; row++) {
            memcpy(cachedRow, newRow, rowBytes);
            newRow += newStride;
            cachedRow += cachedStride;
        }
    }

    delete tileBitmap;
    return changed;
}

static bool RefreshScreenTileIfChanged(BRect tileRectNative, BScreen& screen,
        BBitmap* screenBitmap, int nativeWidth, int nativeHeight) {
    const int left = std::max(0, (int)tileRectNative.left);
    const int top = std::max(0, (int)tileRectNative.top);
    const int right = std::min(nativeWidth, (int)tileRectNative.right + 1);
    const int bottom = std::min(nativeHeight, (int)tileRectNative.bottom + 1);
    if (right <= left || bottom <= top)
        return false;
    bool changed = false;
    ReadScreenPart(screenBitmap, nativeWidth, nativeHeight, left, top, right, bottom, [&]() {
        changed = CopyScreenTileIfChanged(tileRectNative, screen, screenBitmap, nativeWidth, nativeHeight);
    });
    return changed;
}

// Guards every write to the shared AVFormatContext (avformat_write_header,
// av_interleaved_write_frame, av_write_trailer) since the video frames are
// muxed from main() while audio packets are muxed from the audio tap node's
// own control thread (see AudioTapNode::BufferReceived below).
std::mutex g_muxMutex;

void signalHandler(int signum) {
    g_running = false;
    g_quit = true;
}

// Whether a live stream (--stream) is wanted; the frames the file's encoder gets are also handed to it.
bool g_wantStream = false;

// avcodec_send_frame() for the recording's own video encoder, which also gives the frame to the live stream when there is one.
static int SendVideoFrame(AVCodecContext* codecCtx, AVFrame* frame) {
    if (g_wantStream && StreamActive())
        StreamPushVideo(frame, frame->pts);
    return avcodec_send_frame(codecCtx, frame);
}

// Renders an FFmpeg AVERROR code as text, so failures name what actually
// went wrong instead of just "it failed" -- useful since av_log is kept
// quiet for routine chatter (see AV_LOG_ERROR below) and would otherwise
// swallow the detail.
std::string AvErr(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(errnum, buf, sizeof(buf));
    return std::string(buf);
}

// ============================================================================
// Desktop audio capture: Vorbis encoding pipeline
// ============================================================================

struct AudioEncoder {
    AVCodecContext* codecCtx = nullptr;
    AVStream* stream = nullptr;
    SwrContext* swr = nullptr;
    AVAudioFifo* fifo = nullptr;
    AVFormatContext* fmtCtx = nullptr;
    int channels = 0;
    int64_t samplesEncoded = 0;
};

AudioEncoder g_audioEnc;

// Maps a Haiku raw audio sample encoding onto the closest FFmpeg sample format.
AVSampleFormat HaikuAudioFormatToAV(uint32 format) {
    switch (format) {
        case media_raw_audio_format::B_AUDIO_FLOAT:  return AV_SAMPLE_FMT_FLT;
        case media_raw_audio_format::B_AUDIO_INT:    return AV_SAMPLE_FMT_S32;
        case media_raw_audio_format::B_AUDIO_SHORT:  return AV_SAMPLE_FMT_S16;
        case media_raw_audio_format::B_AUDIO_UCHAR:  return AV_SAMPLE_FMT_U8;
        default:                                     return AV_SAMPLE_FMT_S16;
    }
}

// Diagnostic dump for `hrecord --list-audio-inputs`: shows the System Mixer's
// currently connected inputs -- i.e. which apps are actually playing sound
// right now, which is exactly what --audioonly needs at least one of.
void ListAudioInputs(BMediaRoster* roster) {
    media_node mixerNode;
    if (roster->GetAudioMixer(&mixerNode) != B_OK) {
        std::cerr << "[-] Error: Could not reach the System Mixer." << std::endl;
        return;
    }
    // GetAudioMixer() (like GetNodeFor() and every other roster call that
    // hands back a media_node) hands out a reference hrecord is now
    // responsible for releasing -- see the note on this same pattern in
    // HijackAppIntoTap. Every exit path below releases it.

    const int32 kMax = 32;
    media_input inputs[kMax];
    int32 count = kMax;
    if (roster->GetConnectedInputsFor(mixerNode, inputs, kMax, &count) != B_OK) {
        std::cerr << "[-] Error: Failed to query the Mixer's connected inputs." << std::endl;
        roster->ReleaseNode(mixerNode);
        return;
    }

    if (count == 0) {
        std::cout << "[!] Nothing is currently playing into the System Mixer. Start playback "
            "somewhere before recording desktop audio." << std::endl;
        roster->ReleaseNode(mixerNode);
        return;
    }

    std::cout << "[+] Apps currently feeding the System Mixer (hrecord taps one of these, or "
        "taps all apps with --allaudio):" << std::endl;
    for (int32 i = 0; i < count; i++) {
        media_node_id sourceNodeId = roster->NodeIDFor(inputs[i].source.port);
        live_node_info info;
        media_node sourceNode;
        const char* name = "(unknown)";
        if (sourceNodeId >= 0 && roster->GetNodeFor(sourceNodeId, &sourceNode) == B_OK) {
            if (roster->GetLiveNodeInfo(sourceNode, &info) == B_OK)
                name = info.name;
            roster->ReleaseNode(sourceNode);
        }
        std::cout << "    - \"" << name << "\"" << std::endl;
    }

    roster->ReleaseNode(mixerNode);
}

// Adds a Vorbis audio stream to fmtCtx and wires up the resampler/FIFO used
// to buffer raw audio into fixed-size encoder frames. Vorbis (Ogg's native
// audio codec) is royalty-free and unencumbered, which is why it's used here
// regardless of whether the output container is standalone Ogg (--audioonly)
// or the Matroska file shared with the video.
bool SetupAudioEncoder(AVFormatContext* fmtCtx, const media_raw_audio_format& raw,
        AudioEncoder* enc) {
    // Prefer the real libvorbis encoder when this FFmpeg build has it -- it's
    // far more complete than FFmpeg's own long-experimental native "vorbis"
    // encoder. No extra linking is needed here even when it's available:
    // libavcodec.so already carries its own dependency on libvorbisenc.
    const AVCodec* codec = avcodec_find_encoder_by_name("libvorbis");
    bool usingNativeVorbis = false;
    if (!codec) {
        codec = avcodec_find_encoder(AV_CODEC_ID_VORBIS);
        usingNativeVorbis = true;
    }
    if (!codec) {
        std::cerr << "[-] Error: No Vorbis encoder (libvorbis or built-in) is available in this "
            "FFmpeg build." << std::endl;
        return false;
    }

    AVCodecContext* codecCtx = avcodec_alloc_context3(codec);
    int channels = raw.channel_count > 0 ? (int)raw.channel_count : 2;
    int sourceRate = raw.frame_rate > 0 ? (int)(raw.frame_rate + 0.5f) : 44100;

    // libvorbis's own encoder setup only reliably covers a handful of
    // "standard" rates -- avcodec_open2() for "libvorbis" fails outright
    // ("Invalid Argument") at unusual/high rates like 96000 or 192000,
    // confirmed once real-time audio was actually running the system mixer
    // at those rates. Vorbis output doesn't need to match the source rate
    // 1:1 anyway -- desktop/app audio has no meaningful content above
    // ~24kHz -- so the encoder always targets a fixed, known-good rate, and
    // the resampler set up below converts from whatever the live source
    // rate actually is. Since this only ever downsamples (or leaves the
    // rate unchanged), EncodeAudioSamples' resample buffer -- sized to the
    // *input* sample count -- stays safely sized; swr_convert() can't
    // produce more output samples than input samples when downsampling.
    int sampleRate = sourceRate > 48000 ? 48000 : sourceRate;

    av_channel_layout_default(&codecCtx->ch_layout, channels);
    codecCtx->sample_rate = sampleRate;
    codecCtx->sample_fmt = AV_SAMPLE_FMT_FLTP;
    codecCtx->bit_rate = 160000;
    codecCtx->time_base = {1, sampleRate};
    if (usingNativeVorbis) {
        // FFmpeg's built-in Vorbis encoder is still flagged experimental.
        codecCtx->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
    }

    // Open (and validate) the encoder before touching fmtCtx at all, so a
    // failure here never leaves a half-configured stream behind in the output.
    int openErr = avcodec_open2(codecCtx, codec, nullptr);
    if (openErr < 0) {
        std::cerr << "[-] Error: Cannot open audio encoder \"" << codec->name << "\" ("
            << AvErr(openErr) << ")." << std::endl;
        avcodec_free_context(&codecCtx);
        return false;
    }

    AVStream* stream = avformat_new_stream(fmtCtx, codec);
    if (!stream) {
        std::cerr << "[-] Error: Failed to create output audio stream." << std::endl;
        avcodec_free_context(&codecCtx);
        return false;
    }

    int paramErr = avcodec_parameters_from_context(stream->codecpar, codecCtx);
    if (paramErr < 0) {
        std::cerr << "[-] Error: Failed to transfer audio codec parameters (" << AvErr(paramErr)
            << ")." << std::endl;
        avcodec_free_context(&codecCtx);
        return false;
    }
    stream->time_base = codecCtx->time_base;

    AVChannelLayout inLayout;
    av_channel_layout_default(&inLayout, channels);

    SwrContext* swr = nullptr;
    int swrErr = swr_alloc_set_opts2(&swr, &codecCtx->ch_layout, AV_SAMPLE_FMT_FLTP,
        sampleRate, &inLayout, HaikuAudioFormatToAV(raw.format), sourceRate, 0, nullptr);
    if (swrErr >= 0 && swr)
        swrErr = swr_init(swr);
    av_channel_layout_uninit(&inLayout);
    if (swrErr < 0 || !swr) {
        std::cerr << "[-] Error: Failed to initialize audio resampler (" << AvErr(swrErr)
            << ")." << std::endl;
        avcodec_free_context(&codecCtx);
        if (swr) swr_free(&swr);
        return false;
    }

    AVAudioFifo* fifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, channels, 1);
    if (!fifo) {
        std::cerr << "[-] Error: Failed to allocate audio buffering FIFO." << std::endl;
        avcodec_free_context(&codecCtx);
        swr_free(&swr);
        return false;
    }

    enc->codecCtx = codecCtx;
    enc->stream = stream;
    enc->swr = swr;
    enc->fifo = fifo;
    enc->fmtCtx = fmtCtx;
    enc->channels = channels;
    enc->samplesEncoded = 0;
    return true;
}

// Drains any complete encoder-sized frames currently sitting in the FIFO.
void DrainAudioFifo(AudioEncoder* enc, bool flushShortFrame) {
    int frameSize = enc->codecCtx->frame_size > 0 ? enc->codecCtx->frame_size : 1024;

    while (av_audio_fifo_size(enc->fifo) >= frameSize
            || (flushShortFrame && av_audio_fifo_size(enc->fifo) > 0)) {
        int samples = av_audio_fifo_size(enc->fifo);
        if (samples > frameSize)
            samples = frameSize;

        AVFrame* frame = av_frame_alloc();
        frame->nb_samples = samples;
        frame->format = AV_SAMPLE_FMT_FLTP;
        av_channel_layout_copy(&frame->ch_layout, &enc->codecCtx->ch_layout);
        frame->sample_rate = enc->codecCtx->sample_rate;
        av_frame_get_buffer(frame, 0);

        av_audio_fifo_read(enc->fifo, (void**)frame->data, samples);
        frame->pts = enc->samplesEncoded;
        enc->samplesEncoded += samples;

        {
            std::lock_guard<std::mutex> lock(g_muxMutex);
            if (avcodec_send_frame(enc->codecCtx, frame) == 0) {
                AVPacket* pkt = av_packet_alloc();
                while (avcodec_receive_packet(enc->codecCtx, pkt) == 0) {
                    av_packet_rescale_ts(pkt, enc->codecCtx->time_base, enc->stream->time_base);
                    pkt->stream_index = enc->stream->index;
                    av_interleaved_write_frame(enc->fmtCtx, pkt);
                    av_packet_unref(pkt);
                }
                av_packet_free(&pkt);
            }
        }
        av_frame_free(&frame);

        if (flushShortFrame)
            break; // the leftover partial frame has been written; nothing more to drain
    }
}

// Resamples a chunk of raw PCM into planar float, buffers it, and hands
// complete encoder-sized frames off to the Vorbis encoder as they become
// available. Called from AudioTapNode::BufferReceived, on the tap's own
// control thread.
void EncodeAudioSamples(AudioEncoder* enc, const void* data, size_t size,
        const media_raw_audio_format& format) {
    if (!enc->codecCtx || !g_running)
        return;

    if (g_wantStream && StreamActive())
        StreamPushAudio(data, size, HaikuAudioFormatToAV(format.format), (int)format.channel_count,
            (int)(format.frame_rate + 0.5f));

    int sampleSize = format.format & media_raw_audio_format::B_AUDIO_SIZE_MASK;
    int bytesPerFrame = sampleSize * (int)format.channel_count;
    if (bytesPerFrame <= 0)
        return;
    int nbSamples = (int)(size / bytesPerFrame);
    if (nbSamples <= 0)
        return;

    uint8_t* converted[8] = { nullptr };
    if (av_samples_alloc(converted, nullptr, enc->channels, nbSamples,
            AV_SAMPLE_FMT_FLTP, 0) < 0) {
        return;
    }

    const uint8_t* inData[1] = { (const uint8_t*)data };
    int producedSamples = swr_convert(enc->swr, converted, nbSamples, inData, nbSamples);
    if (producedSamples > 0)
        av_audio_fifo_write(enc->fifo, (void**)converted, producedSamples);

    av_freep(&converted[0]);

    DrainAudioFifo(enc, false);
}

// ============================================================================
// Desktop audio capture: live playback while recording
//
// Two earlier approaches tried to put hrecord's own Media Kit node back into
// the playback graph as a genuine producer -- first spliced between the
// System Mixer's output and the sound card (crashed Haiku's own Mixer
// control thread, reproducibly, three times), then between one app's output
// and a fresh Mixer input (didn't crash, but the forwarded audio never
// became audible despite delivering without any error at the Media Kit
// level -- consistent with something in the Mixer's own internal per-buffer
// routing silently not recognizing hrecord's connection, which isn't
// something fixable from outside Haiku's own Mixer source).
//
// This version doesn't try to be a producer at all. AudioTapNode only
// *captures* -- every buffer it receives from the hijacked app is handed to
// the Vorbis encoder and copied into a small ring buffer. A BSoundPlayer
// drains that ring buffer to actually produce sound, connecting to the
// System Mixer via Haiku's own well-tested playback path -- the same one
// every ordinary sound-playing app already uses successfully -- rather than
// hrecord's own hand-rolled producer connection.
// ============================================================================

// A small lock-protected circular byte buffer bridging the tap's own
// control thread (writer, paced by the hijacked app's buffer cadence) and
// the BSoundPlayer callback thread (reader, paced by the Mixer's own
// cadence). On overflow, the oldest bytes are dropped rather than blocking
// either side or growing unbounded; on underrun, playback is zero-filled
// (silence) rather than reading stale or garbage data.
class AudioRingBuffer {
public:
    void Init(size_t capacityBytes) {
        std::lock_guard<std::mutex> lock(fMutex);
        fBuffer.assign(capacityBytes, 0);
        fWritePos = fReadPos = fAvailable = 0;
        fOverflowBytes = 0;
        fUnderrunBytes = 0;
    }

    void Write(const void* data, size_t size) {
        std::lock_guard<std::mutex> lock(fMutex);
        size_t capacity = fBuffer.size();
        if (capacity == 0)
            return;

        const uint8_t* src = (const uint8_t*)data;
        if (size > capacity) {
            // Only the most recent `capacity` bytes can possibly fit.
            src += (size - capacity);
            fOverflowBytes += (size - capacity);
            size = capacity;
        }

        size_t firstChunk = std::min(size, capacity - fWritePos);
        memcpy(&fBuffer[fWritePos], src, firstChunk);
        if (firstChunk < size)
            memcpy(&fBuffer[0], src + firstChunk, size - firstChunk);
        fWritePos = (fWritePos + size) % capacity;

        if (fAvailable + size > capacity) {
            size_t overflow = fAvailable + size - capacity;
            fReadPos = (fReadPos + overflow) % capacity;
            fAvailable = capacity;
            fOverflowBytes += overflow;
        } else {
            fAvailable += size;
        }
    }

    void Read(void* data, size_t size) {
        std::lock_guard<std::mutex> lock(fMutex);
        uint8_t* dst = (uint8_t*)data;
        size_t capacity = fBuffer.size();
        size_t toCopy = std::min(size, fAvailable);

        if (toCopy > 0 && capacity > 0) {
            size_t firstChunk = std::min(toCopy, capacity - fReadPos);
            memcpy(dst, &fBuffer[fReadPos], firstChunk);
            if (firstChunk < toCopy)
                memcpy(dst + firstChunk, &fBuffer[0], toCopy - firstChunk);
            fReadPos = (fReadPos + toCopy) % capacity;
            fAvailable -= toCopy;
        }
        if (toCopy < size) {
            memset(dst + toCopy, 0, size - toCopy);
            fUnderrunBytes += (size - toCopy);
        }
    }

    // Diagnostic counters: how many bytes have ever been dropped on
    // overflow (this source producing faster than it's being drained) or
    // zero-filled on underrun (producing slower, or with gaps, than it's
    // being drained). Either one climbing during a session points directly
    // at a buffering/timing mismatch as the cause of any audible
    // pops/dropouts for that source, instead of requiring another guess
    // from the recorded waveform alone.
    size_t OverflowBytes() {
        std::lock_guard<std::mutex> lock(fMutex);
        return fOverflowBytes;
    }
    size_t UnderrunBytes() {
        std::lock_guard<std::mutex> lock(fMutex);
        return fUnderrunBytes;
    }

    // How many bytes are currently ready to Read() without zero-filling.
    // Lets a puller drain exactly what's genuinely available on its own
    // schedule (see MixEncodeWorkerLoop) instead of requesting a fixed
    // chunk size and having any shortfall silently counted as underrun.
    size_t Available() {
        std::lock_guard<std::mutex> lock(fMutex);
        return fAvailable;
    }

private:
    std::mutex fMutex;
    std::vector<uint8_t> fBuffer;
    size_t fWritePos = 0, fReadPos = 0, fAvailable = 0;
    size_t fOverflowBytes = 0;
    size_t fUnderrunBytes = 0;
};

AudioRingBuffer g_playbackRing;

// BSoundPlayer::BufferPlayerFunc: called on BSoundPlayer's own thread
// whenever it needs more audio to send to the Mixer.
void PlaybackCallback(void* cookie, void* buffer, size_t size,
        const media_raw_audio_format& format) {
    AudioRingBuffer* ring = (AudioRingBuffer*)cookie;
    if (ring)
        ring->Read(buffer, size);
    else
        memset(buffer, 0, size);
}

// ============================================================================
// --allaudio: mixing multiple simultaneously-tapped sources
//
// The single-tap approach above hijacks exactly one app's own connection to
// the Mixer. --allaudio repeats that same hijack, unmodified, once per app
// currently playing -- but that leaves N independent streams, each in
// whatever raw format its own app happened to negotiate (rate, channel
// count, sample encoding can all differ between apps). Rather than trying
// to splice into the Mixer's own internal mixing (the approach that
// crashed Haiku's Mixer control thread early on, reproducibly, and was
// abandoned), every tapped source is independently resampled to one fixed
// "bus" format here, then summed together entirely in hrecord's own code.
// ============================================================================

const float kMixBusRate = 48000.0f; // fallback only, if no tapped source ever reports a usable rate
const int kMixBusChannels = 2;

// The bus rate actually in use for a session -- set once, in
// SetupAllAudioTaps, from whichever tapped source is the first to
// successfully connect. That rate is, by definition, one the Mixer/driver
// already accepted without any reconfiguration (the source was already
// playing through it before hrecord touched anything); requesting a fixed
// rate of our own choosing instead risked asking the driver to switch
// rates out from under an already-locked hardware clock domain (e.g. a
// system with its native rate set to 192kHz in Media preferences) -- a
// real, plausible cause of a multi-second startup stall before any audio
// becomes audible. Read only after SetupAllAudioTaps has run.
float g_mixBusRate = kMixBusRate;

media_raw_audio_format MixBusFormat() {
    media_raw_audio_format fmt = media_raw_audio_format::wildcard;
    fmt.frame_rate = g_mixBusRate;
    fmt.channel_count = kMixBusChannels;
    fmt.format = media_raw_audio_format::B_AUDIO_FLOAT;
    fmt.byte_order = B_MEDIA_HOST_ENDIAN;
    // Under real-time mode, request g_realtimeBufferFrames -- the exact
    // frame count read from the active driver's own settings file when
    // auto-detected (see DetectRealtimeAudioSettings), or 128 as a
    // generic fallback otherwise. This is only a hint (the Mixer may
    // renegotiate it away entirely), but matching the same scale as an
    // already-tuned driver gives it the best chance of being honored.
    fmt.buffer_size = g_realtimeAudio
        ? (size_t)(kMixBusChannels * sizeof(float) * g_realtimeBufferFrames) : 4096;
    return fmt;
}

// Resamples one buffer of raw PCM, in whatever format its own source tap
// negotiated, into the shared mix bus format (interleaved float, see
// MixBusFormat() above) and appends the result to that tap's own ring
// buffer -- where MixedPlaybackCallback picks it up alongside every other
// tapped source's ring to actually build the mix. Mirrors the allocation
// pattern EncodeAudioSamples uses above (av_samples_alloc/av_freep per
// call) rather than a fixed-size stack buffer, for the same reason: this
// runs on the tap's own real-time control thread, one call per incoming
// buffer, and buffer sizes aren't bounded tightly enough to size a stack
// array with confidence.
// Where a tap's resampled audio goes: a ring of the mix, and which part of the stereo signal it takes. One tap can feed several
// rings: its whole stereo signal, and/or its left channel and its right channel alone, each as a mono source of its own.
struct MixOutput {
    AudioRingBuffer* ring = nullptr;
    int mode = 0;       // 0: the stereo signal, 1: the left channel alone, 2: the right channel alone (as mono, on both sides)
};

// Writes `frames` interleaved stereo float frames to a ring, as its mode says.
static void WriteMixOutput(const MixOutput& out, const float* stereo, int frames) {
    if (out.ring == nullptr || frames <= 0)
        return;
    if (out.mode == 0) {
        out.ring->Write(stereo, (size_t)frames * kMixBusChannels * sizeof(float));
        return;
    }
    static thread_local std::vector<float> mono;
    mono.resize((size_t)frames * kMixBusChannels);
    const int channel = out.mode == 2 ? 1 : 0;
    for (int i = 0; i < frames; i++) {
        const float v = stereo[i * kMixBusChannels + (kMixBusChannels > 1 ? channel : 0)];
        for (int c = 0; c < kMixBusChannels; c++)
            mono[(size_t)i * kMixBusChannels + c] = v;
    }
    out.ring->Write(mono.data(), (size_t)frames * kMixBusChannels * sizeof(float));
}

void MixAndBuffer(SwrContext* swr, const void* data, size_t size,
        const media_raw_audio_format& format, std::mutex& outputsMutex, const std::vector<MixOutput>& outputs) {
    int sampleSize = format.format & media_raw_audio_format::B_AUDIO_SIZE_MASK;
    int bytesPerFrame = sampleSize * (int)format.channel_count;
    if (bytesPerFrame <= 0 || !swr)
        return;
    int nbSamples = (int)(size / bytesPerFrame);
    if (nbSamples <= 0)
        return;

    // Size the output buffer for the *actual* rate ratio, not a flat
    // guess. A source with a native rate well below the 48kHz bus rate
    // (e.g. a synth running its own engine at 8kHz or 11kHz) needs several
    // times as many output samples as input to upsample -- a flat "roughly
    // double" margin (sized for something like 44.1kHz -> 48kHz) silently
    // undersizes that badly. swr_convert doesn't fail loudly when that
    // happens: whatever doesn't fit in the output buffer stays buffered
    // inside swr's own internal state and only comes out on a *later*
    // call. That reads first as growing startup latency (real audio
    // piling up before any of it reaches the ring buffer) and then as
    // chopping once the ring runs dry between those delayed, bursty
    // catch-ups -- exactly what looks like "sample mismatch" but is
    // actually just an undersized buffer here.
    double ratio = (format.frame_rate > 0) ? ((double)g_mixBusRate / format.frame_rate) : 1.0;
    int maxOutSamples = (int)(nbSamples * ratio * 1.2) + 256;

    uint8_t* converted[1] = { nullptr };
    if (av_samples_alloc(converted, nullptr, kMixBusChannels, maxOutSamples,
            AV_SAMPLE_FMT_FLT, 0) < 0)
        return;

    const uint8_t* inData[1] = { (const uint8_t*)data };
    int produced = swr_convert(swr, converted, maxOutSamples, inData, nbSamples);
    if (produced > 0) {
        std::lock_guard<std::mutex> lock(outputsMutex);
        for (size_t i = 0; i < outputs.size(); i++)
            WriteMixOutput(outputs[i], (const float*)converted[0], produced);
    }
    av_freep(&converted[0]);

    // Belt-and-suspenders: drain anything swr still had buffered from a
    // previous call (in case the ratio above ever underestimates in
    // practice) rather than letting a backlog silently compound across
    // calls. Bounded so a persistently wrong ratio can't spin this forever.
    for (int guard = 0; guard < 4; guard++) {
        int pending = swr_get_out_samples(swr, 0);
        if (pending <= 0)
            break;

        uint8_t* flushed[1] = { nullptr };
        if (av_samples_alloc(flushed, nullptr, kMixBusChannels, pending,
                AV_SAMPLE_FMT_FLT, 0) < 0)
            break;
        int flushedCount = swr_convert(swr, flushed, pending, nullptr, 0);
        if (flushedCount > 0) {
            std::lock_guard<std::mutex> lock(outputsMutex);
            for (size_t i = 0; i < outputs.size(); i++)
                WriteMixOutput(outputs[i], (const float*)flushed[0], flushedCount);
        }
        av_freep(&flushed[0]);

        if (flushedCount <= 0)
            break;
    }
}

class AudioTapNode : public BBufferConsumer, public BMediaEventLooper {
public:
    media_input fInput;

    AudioTapNode()
        : BMediaNode("hrecord Audio Tap"),
          BBufferConsumer(B_MEDIA_RAW_AUDIO),
          BMediaEventLooper()
    {
        AddNodeKind(B_BUFFER_CONSUMER);

        fInput.node = Node();
        fInput.destination = media_destination(ControlPort(), 0);
        fInput.source = media_source::null;
        strcpy(fInput.name, "hrecord Tap In");

        // This node never precisely schedules anything -- it just hands off
        // every buffer it receives, synchronously, to the encoder and the
        // playback ring buffer.
        SetRunMode(BMediaNode::B_RECORDING);
        SetTimeSource(nullptr);
    }

    virtual ~AudioTapNode() {
        BMediaEventLooper::Quit();
    }

    void SetEncoder(AudioEncoder* encoder) { fEncoder = encoder; }
    void SetPlaybackRing(AudioRingBuffer* ring) { fRing = ring; }

    // --allaudio mode: instead of encoding/playing this source directly
    // (below), resample it to the shared mix bus format and hand it off
    // via its own ring buffer for MixedPlaybackCallback to combine with
    // every other tapped source. Mutually exclusive with SetEncoder/
    // SetPlaybackRing above -- a tap is wired up one way or the other,
    // never both.
    void SetMixOutput(SwrContext* resampler, AudioRingBuffer* ring) {
        fMixResampler = resampler;
        if (ring != nullptr)
            AddMixOutput(ring, 0);
    }
    void SetMixResampler(SwrContext* resampler) { fMixResampler = resampler; }

    // What the tap passes on, as it comes, to something else (the input hub: see InputHubNode).
    typedef void (*ForwardFn)(void* cookie, const void* data, size_t size, bigtime_t startTime);
    void SetForward(ForwardFn function, void* cookie) {
        fForwardCookie = cookie;
        fForwardFn = function;
    }
    void AddMixOutput(AudioRingBuffer* ring, int mode) {
        std::lock_guard<std::mutex> lock(fOutputsMutex);
        MixOutput out;
        out.ring = ring;
        out.mode = mode;
        fOutputs.push_back(out);
    }
    // After this returns, the tap no longer writes into `ring`.
    void RemoveMixOutput(AudioRingBuffer* ring) {
        std::lock_guard<std::mutex> lock(fOutputsMutex);
        for (size_t i = 0; i < fOutputs.size(); i++) {
            if (fOutputs[i].ring == ring) {
                fOutputs.erase(fOutputs.begin() + i);
                break;
            }
        }
    }

    // --- BMediaNode ---
    virtual BMediaAddOn* AddOn(int32* internalID) const { return nullptr; }

    virtual void NodeRegistered() {
        SetRunMode(BMediaNode::B_RECORDING);
        Run();
        set_thread_priority(ControlThread(), B_REAL_TIME_PRIORITY);
    }

    virtual status_t HandleMessage(int32 code, const void* data, size_t size) {
        if (BBufferConsumer::HandleMessage(code, data, size) == B_OK) return B_OK;
        if (BMediaEventLooper::HandleMessage(code, data, size) == B_OK) return B_OK;
        return BMediaNode::HandleMessage(code, data, size);
    }

    virtual void HandleEvent(const media_timed_event* event, bigtime_t lateness,
            bool realTimeEvent = false) {
        if (event->type == BTimedEventQueue::B_HANDLE_BUFFER)
            BufferReceived((BBuffer*)event->pointer);
    }

    // --- BBufferConsumer: connected from the hijacked app ---
    virtual status_t AcceptFormat(const media_destination& dest, media_format* format) {
        if (dest.port != ControlPort() || dest.id != 0)
            return B_MEDIA_BAD_DESTINATION;
        if (format->type != B_MEDIA_RAW_AUDIO && format->type != B_MEDIA_UNKNOWN_TYPE)
            return B_MEDIA_BAD_FORMAT;
        format->type = B_MEDIA_RAW_AUDIO;
        if (format->u.raw_audio.frame_rate == media_raw_audio_format::wildcard.frame_rate)
            format->u.raw_audio.frame_rate = 44100.0f;
        if (format->u.raw_audio.format == media_raw_audio_format::wildcard.format)
            format->u.raw_audio.format = media_raw_audio_format::B_AUDIO_FLOAT;
        if (format->u.raw_audio.channel_count == media_raw_audio_format::wildcard.channel_count)
            format->u.raw_audio.channel_count = 2;
        return B_OK;
    }

    virtual status_t GetNextInput(int32* cookie, media_input* out_input) {
        if (*cookie != 0)
            return B_BAD_INDEX;
        *out_input = fInput;
        *cookie = 1;
        return B_OK;
    }

    virtual void DisposeInputCookie(int32 cookie) {}

    virtual void BufferReceived(BBuffer* buffer) {
        if (!buffer)
            return;

        void* data = buffer->Data();
        size_t size = buffer->SizeUsed();
        bool feedsLivePlayback = false;

        if (fMixResampler != nullptr) {
            // --allaudio path: this source only ever feeds the shared mix,
            // never the encoder or a playback ring directly.
            MixAndBuffer(fMixResampler, data, size, fInput.format.u.raw_audio, fOutputsMutex, fOutputs);
            ForwardFn forward = fForwardFn.load();
            if (forward != nullptr)
                forward(fForwardCookie.load(), data, size, buffer->Header()->start_time);
            feedsLivePlayback = true;
        } else {
            if (fEncoder != nullptr && g_running)
                EncodeAudioSamples(fEncoder, data, size, fInput.format.u.raw_audio);

            if (fRing != nullptr) {
                fRing->Write(data, size);
                feedsLivePlayback = true;
            }
        }

        if (feedsLivePlayback)
            PaceToRealTime(fInput.format.u.raw_audio, size);

        buffer->Recycle();
    }

    // This node is deliberately untimed (SetTimeSource(nullptr),
    // B_RECORDING run mode -- see the constructor) so it just takes
    // whatever the hijacked app hands it, whenever, with no scheduling of
    // its own. That's harmless when nothing downstream cares about
    // wall-clock pacing -- but both single-tap and --allaudio mode always
    // feed a real-time-paced BSoundPlayer for live monitoring (via fRing
    // or fMixRing respectively), tied to the hardware's own clock. If the
    // hijacked app pushes audio faster than real time -- confirmed
    // happening in practice, tens of *millions* of bytes continuously
    // dropped in one --allaudio session, not a one-time burst -- nothing
    // was pushing back on it, and it just piled up in that ring buffer,
    // either overflowing continuously (heard as popping) or, with a big
    // enough ring to absorb it, settling into a fixed, ever-present
    // backlog instead (heard as a long delay before anything is heard,
    // and staying exactly that far behind afterward). Neither is actually
    // fixed by resizing the ring -- that only changes which of the two
    // symptoms shows up.
    //
    // The actual fix is real backpressure: pace this tap's own
    // consumption to real time so the *producer* is throttled instead,
    // the same way it naturally would be were it still connected straight
    // to the Mixer. Delaying Recycle() (back in BufferReceived, after this
    // returns) is what does that -- it's the signal Media Kit uses to let
    // a producer know it can send more.
    //
    // This deliberately doesn't just give the node a real time source
    // instead (the more "normal" way Media Kit nodes stay paced) --
    // SetTimeSource(nullptr) was chosen earlier in this project
    // specifically to avoid a reproducible BTimeSource::RealTimeFor crash
    // in a different (now-abandoned) approach, and revisiting that
    // tradeoff isn't worth the risk here when a simple snooze() achieves
    // the same effect.
    void PaceToRealTime(const media_raw_audio_format& fmt, size_t size) {
        int sampleSize = fmt.format & media_raw_audio_format::B_AUDIO_SIZE_MASK;
        int bytesPerFrame = sampleSize * (int)fmt.channel_count;
        if (bytesPerFrame <= 0 || fmt.frame_rate <= 0)
            return;

        int nbSamples = (int)(size / bytesPerFrame);
        bigtime_t bufferDurationUs = (bigtime_t)(nbSamples * 1000000.0 / fmt.frame_rate);

        bigtime_t now = system_time();
        if (fPacingStartTime == 0)
            fPacingStartTime = now;
        fPacedDurationUs += bufferDurationUs;

        bigtime_t aheadBy = fPacedDurationUs - (now - fPacingStartTime);
        if (aheadBy > 0) {
            // Cap a single snooze so a one-time anomalous burst (e.g.
            // right at startup) corrects gradually over a few calls
            // instead of blocking this thread -- and anything else it
            // needs to handle, a stop request included -- for one long
            // stretch. This is *not* a latency dial: a flat, *smaller*
            // cap applied to every source alike doesn't scale down well
            // (a real user's testing showed the old --experimental's
            // tighter flat cap turning *zero* drops into millions -- a
            // smaller cap means slower correction per call, which a
            // source that's persistently running even slightly ahead of
            // real time, not just bursting once, never fully recovers
            // from before the next buffer arrives; combined with that
            // mode's smaller ring having far less room to absorb the
            // shortfall, drift compounded across the whole session
            // instead of clearing). A single generous cap lets
            // correction actually keep up during normal operation
            // regardless of mode; ring buffer size (see
            // SetupAllAudioTaps / SetupDesktopAudioTap) is the actual
            // latency dial.
            bigtime_t kMaxSnooze = 50000; // 50ms

            // Also cap the hold at roughly 2x *this buffer's own*
            // duration, when that's tighter than 50ms. Different from
            // the flat-smaller-cap regression above: this only tightens
            // the ceiling for sources whose buffers are themselves small
            // and frequent (e.g. a 128-frame/48kHz buffer, ~2.7ms, gets
            // roughly a 5.3ms cap) -- and for exactly those sources,
            // correction *opportunity* scales right along with the
            // tighter cap, since BufferReceived fires again just as
            // often. A source with large, infrequent buffers keeps the
            // full 50ms, identical to every other case. Was gated behind
            // a separate --experimental flag pending real-world testing;
            // confirmed clean (real-time guitar monitoring through
            // rakarrack), so this is now always-on rather than a
            // separate toggle -- it only ever tightens the cap when the
            // buffer's own live-negotiated duration genuinely warrants
            // it, never loosens beyond the 50ms ceiling above, so there
            // was never a real-time-specific reason to gate it once
            // confirmed safe.
            bigtime_t relativeCap = bufferDurationUs * 2;
            if (relativeCap < kMaxSnooze)
                kMaxSnooze = relativeCap;

            snooze(std::min(aheadBy, kMaxSnooze));
        }
    }

    virtual void ProducerDataStatus(const media_destination& forWhom, int32 status,
            bigtime_t atPerformanceTime) {}

    virtual status_t GetLatencyFor(const media_destination& forWhom, bigtime_t* _latency,
            media_node_id* _timesource) {
        *_latency = 5000;
        *_timesource = TimeSource() ? TimeSource()->ID() : 0;
        return B_OK;
    }

    virtual status_t Connected(const media_source& producer, const media_destination& where,
            const media_format& format, media_input* out_input) {
        fInput.source = producer;
        fInput.format = format;
        *out_input = fInput;
        return B_OK;
    }

    virtual void Disconnected(const media_source& producer, const media_destination& where) {
        fInput.source = media_source::null;
    }

    virtual status_t FormatChanged(const media_source& producer, const media_destination& consumer,
            int32 changeTag, const media_format& format) {
        fInput.format = format;
        return B_OK;
    }

private:
    AudioEncoder* fEncoder = nullptr;
    AudioRingBuffer* fRing = nullptr;
    SwrContext* fMixResampler = nullptr;
    std::atomic<ForwardFn> fForwardFn{nullptr};
    std::atomic<void*> fForwardCookie{nullptr};
    std::mutex fOutputsMutex;            // guards fOutputs: the rings this tap writes into (--allaudio)
    std::vector<MixOutput> fOutputs;

    // --allaudio pacing state (see BufferReceived) -- unused, and so
    // harmless, in single-tap mode.
    bigtime_t fPacingStartTime = 0;
    bigtime_t fPacedDurationUs = 0;
};

// ============================================================================
// The input hub
//
// The sound hardware offers its input as one stereo stream that only one program at a time can connect to (Guitarix and
// rakarrack each want it, and the second one finds "no free pins"). hrecord can take that one connection and hand the input out
// itself: this node is a producer that has an output for every program that connects to it, each with its own choice of what to
// pass on: the stereo signal, or the left or right channel alone (as stereo, so that a program that reads both sides hears it).
// The tap on the hardware (AudioTapNode) feeds it with every buffer it receives.
// ============================================================================

// Copies a buffer of interleaved samples (any sample size), keeping both channels (mode 0) or the left (1) or the right (2) channel
// on both sides.
static void MapChannels(const uint8_t* source, uint8_t* destination, size_t bytes, int sampleSize, int channels, int mode) {
    if (mode == 0 || channels != 2 || sampleSize <= 0) {
        memcpy(destination, source, bytes);
        return;
    }
    const size_t frameBytes = (size_t)sampleSize * 2;
    const size_t frames = bytes / frameBytes;
    for (size_t i = 0; i < frames; i++) {
        const uint8_t* from = source + i * frameBytes + (mode == 2 ? (size_t)sampleSize : 0);
        memcpy(destination + i * frameBytes, from, (size_t)sampleSize);
        memcpy(destination + i * frameBytes + sampleSize, from, (size_t)sampleSize);
    }
    const size_t rest = bytes - frames * frameBytes;
    if (rest > 0)
        memcpy(destination + frames * frameBytes, source + frames * frameBytes, rest);
}

class InputHubNode : public BBufferProducer, public BMediaEventLooper {
public:
    struct Connection {
        media_source source;
        media_destination destination;
        int mode = 0;
        media_node_id consumer = -1;    // the program's node, once the engine has looked it up
    };

    // physical: the hub that stands in for the sound hardware's input (it becomes the system's default input); the mix hub is not one
    explicit InputHubNode(const media_raw_audio_format& format, const char* name = "hrecord Input", bool physical = true)
        : BMediaNode(name),
          BBufferProducer(B_MEDIA_RAW_AUDIO),
          BMediaEventLooper(),
          fFormat(format)
    {
        if (physical)
            AddNodeKind(B_PHYSICAL_INPUT);
        SetRunMode(BMediaNode::B_RECORDING);
        std::lock_guard<std::mutex> lock(fMutex);
        AddFreeOutputLocked();
    }

    virtual ~InputHubNode() {
        BMediaEventLooper::Quit();
        std::lock_guard<std::mutex> lock(fMutex);
        for (size_t i = 0; i < fOutputs.size(); i++) {
            delete fOutputs[i]->group;
            delete fOutputs[i];
        }
        fOutputs.clear();
    }

    // One buffer from the hardware, for every program that is connected.
    void Feed(const void* data, size_t size, bigtime_t startTime) {
        if (size == 0)
            return;
        std::lock_guard<std::mutex> lock(fMutex);
        for (size_t i = 0; i < fOutputs.size(); i++)
            SendOutputLocked(fOutputs[i], data, size, startTime);
    }

    // The mix, for every program that is connected; a program whose team is one of `teams` gets that team's own mix (`mixes`, one
    // buffer for each: the mix without what that program plays itself) instead of the whole one.
    void FeedMix(const void* data, size_t size, const int32* teams, const float* const* mixes, int teamCount) {
        if (size == 0)
            return;
        BTimeSource* timeSource = TimeSource();
        const bigtime_t startTime = timeSource != nullptr ? timeSource->Now() : 0;
        std::lock_guard<std::mutex> lock(fMutex);
        for (size_t i = 0; i < fOutputs.size(); i++) {
            const void* use = data;
            for (int k = 0; k < teamCount; k++) {
                if (teams[k] > 0 && fOutputs[i]->team == teams[k])
                    use = mixes[k];
            }
            SendOutputLocked(fOutputs[i], use, size, startTime);
        }
    }

    // The teams (programs) of the connected outputs, without repeats; how many were found.
    int ConnectedTeams(int32* teams, int max) {
        int count = 0;
        std::lock_guard<std::mutex> lock(fMutex);
        for (size_t i = 0; i < fOutputs.size(); i++) {
            const Output* o = fOutputs[i];
            if (o->out.destination == media_destination::null || o->team <= 0)
                continue;
            bool known = false;
            for (int k = 0; k < count; k++) {
                if (teams[k] == o->team)
                    known = true;
            }
            if (!known && count < max)
                teams[count++] = o->team;
        }
        return count;
    }

    // A buffer that is made here and now (the mix), not one that comes with a time of the hardware's.
    void FeedNow(const void* data, size_t size) {
        BTimeSource* timeSource = TimeSource();
        Feed(data, size, timeSource != nullptr ? timeSource->Now() : 0);
    }

    // The programs that are connected now.
    std::vector<Connection> Snapshot() {
        std::vector<Connection> list;
        std::lock_guard<std::mutex> lock(fMutex);
        for (size_t i = 0; i < fOutputs.size(); i++) {
            if (fOutputs[i]->out.destination == media_destination::null)
                continue;
            Connection c;
            c.source = fOutputs[i]->out.source;
            c.destination = fOutputs[i]->out.destination;
            c.mode = fOutputs[i]->mode;
            c.consumer = fOutputs[i]->consumer;
            list.push_back(c);
        }
        return list;
    }

    void SetModeOfDestination(const media_destination& destination, int mode, media_node_id consumer) {
        std::lock_guard<std::mutex> lock(fMutex);
        for (size_t i = 0; i < fOutputs.size(); i++) {
            if (fOutputs[i]->out.destination == destination) {
                fOutputs[i]->mode = mode;
                fOutputs[i]->consumer = consumer;
            }
        }
    }

    // A program that is gone without having disconnected: its output is freed.
    void DropDestination(const media_destination& destination) {
        std::lock_guard<std::mutex> lock(fMutex);
        for (size_t i = 0; i < fOutputs.size(); i++) {
            if (fOutputs[i]->out.destination == destination) {
                delete fOutputs[i]->group;
                delete fOutputs[i];
                fOutputs.erase(fOutputs.begin() + i);
                break;
            }
        }
        EnsureFreeOutputLocked();
    }

    // --- BMediaNode ---
    virtual BMediaAddOn* AddOn(int32* internalID) const { return nullptr; }

    virtual void NodeRegistered() {
        SetRunMode(BMediaNode::B_RECORDING);
        BTimeSource* timeSource = TimeSource();
        fTimeSourceId = timeSource != nullptr ? timeSource->ID() : 0;
        Run();
        set_thread_priority(ControlThread(), B_REAL_TIME_PRIORITY);
    }

    virtual status_t HandleMessage(int32 code, const void* data, size_t size) {
        if (BBufferProducer::HandleMessage(code, data, size) == B_OK) return B_OK;
        if (BMediaEventLooper::HandleMessage(code, data, size) == B_OK) return B_OK;
        return BMediaNode::HandleMessage(code, data, size);
    }

    virtual void HandleEvent(const media_timed_event* event, bigtime_t lateness, bool realTimeEvent = false) {
        // nothing is scheduled: buffers go out as the hardware's come in
    }

protected:
    // --- BBufferProducer ---
    virtual status_t FormatSuggestionRequested(media_type type, int32 quality, media_format* format) {
        if (type != B_MEDIA_RAW_AUDIO && type != B_MEDIA_UNKNOWN_TYPE)
            return B_MEDIA_BAD_FORMAT;
        format->type = B_MEDIA_RAW_AUDIO;
        static_cast<media_raw_audio_format&>(format->u.raw_audio) = fFormat;
        return B_OK;
    }

    virtual status_t FormatProposal(const media_source& output, media_format* format) {
        std::lock_guard<std::mutex> lock(fMutex);
        if (FindLocked(output) == nullptr)
            return B_MEDIA_BAD_SOURCE;
        return Negotiate(format) ? B_OK : B_MEDIA_BAD_FORMAT;
    }

    virtual status_t FormatChangeRequested(const media_source& source, const media_destination& destination,
            media_format* format, int32* _deprecated_) {
        return B_ERROR;
    }

    virtual status_t GetNextOutput(int32* cookie, media_output* output) {
        std::lock_guard<std::mutex> lock(fMutex);
        if (*cookie < 0 || *cookie >= (int32)fOutputs.size())
            return B_BAD_INDEX;
        *output = fOutputs[*cookie]->out;
        output->node = Node();
        (*cookie)++;
        return B_OK;
    }

    virtual status_t DisposeOutputCookie(int32 cookie) { return B_OK; }

    virtual status_t SetBufferGroup(const media_source& forSource, BBufferGroup* group) {
        return B_ERROR; // each output has a group of its own
    }

    virtual status_t GetLatency(bigtime_t* latency) {
        *latency = fLatency;
        return B_OK;
    }

    virtual status_t PrepareToConnect(const media_source& what, const media_destination& where, media_format* format,
            media_source* source, char* name) {
        std::lock_guard<std::mutex> lock(fMutex);
        Output* o = FindLocked(what);
        if (o == nullptr)
            return B_MEDIA_BAD_SOURCE;
        if (o->out.destination != media_destination::null)
            return B_MEDIA_ALREADY_CONNECTED;
        if (!Negotiate(format))
            return B_MEDIA_BAD_FORMAT;
        *source = what;
        strlcpy(name, o->out.name, B_MEDIA_NAME_LENGTH);
        return B_OK;
    }

    virtual void Connect(status_t error, const media_source& source, const media_destination& destination,
            const media_format& format, char* name) {
        std::lock_guard<std::mutex> lock(fMutex);
        Output* o = FindLocked(source);
        if (o == nullptr || error != B_OK)
            return;
        o->out.destination = destination;
        o->out.format = format;
        strlcpy(name, o->out.name, B_MEDIA_NAME_LENGTH);
        delete o->group;
        o->groupBufferSize = std::max<size_t>(fFormat.buffer_size, 32768);
        o->group = new BBufferGroup(o->groupBufferSize, 8);
        if (o->group->InitCheck() != B_OK) {
            delete o->group;
            o->group = nullptr;
        }
        o->mode = 0;
        port_info destinationPort;
        o->team = get_port_info(destination.port, &destinationPort) == B_OK ? destinationPort.team : 0;
        EnsureFreeOutputLocked();
    }

    virtual void Disconnect(const media_source& what, const media_destination& where) {
        std::lock_guard<std::mutex> lock(fMutex);
        for (size_t i = 0; i < fOutputs.size(); i++) {
            if (fOutputs[i]->out.source == what && fOutputs[i]->out.destination == where) {
                delete fOutputs[i]->group;
                delete fOutputs[i];
                fOutputs.erase(fOutputs.begin() + i);
                break;
            }
        }
        EnsureFreeOutputLocked();
    }

    virtual void LateNoticeReceived(const media_source& what, bigtime_t howMuch, bigtime_t performanceTime) {}

    virtual void EnableOutput(const media_source& what, bool enabled, int32* _deprecated_) {
        std::lock_guard<std::mutex> lock(fMutex);
        Output* o = FindLocked(what);
        if (o != nullptr)
            o->enabled = enabled;
    }

    virtual void AdditionalBufferRequested(const media_source& source, media_buffer_id previousBuffer,
            bigtime_t previousTime, const media_seek_tag* previousTag) {}

    virtual void LatencyChanged(const media_source& source, const media_destination& destination,
            bigtime_t newLatency, uint32 flags) {}

private:
    struct Output {
        media_output out;
        BBufferGroup* group = nullptr;
        size_t groupBufferSize = 0;
        int mode = 0;               // 0: both channels, 1: the left alone, 2: the right alone
        media_node_id consumer = -1;
        int32 team = 0;             // the team (program) the output is connected to; 0 when not known
        bool enabled = true;
        uint64_t sent = 0, dropped = 0;
    };

    // One buffer for one output (fMutex is held); it never waits: a buffer that is not free is skipped.
    void SendOutputLocked(Output* o, const void* data, size_t size, bigtime_t startTime) {
        if (o->out.destination == media_destination::null || !o->enabled || o->group == nullptr)
            return;
        if (size > o->groupBufferSize) {
            o->dropped++;
            return;
        }
        const int sampleSize = (int)(fFormat.format & media_raw_audio_format::B_AUDIO_SIZE_MASK);
        BBuffer* buffer = o->group->RequestBuffer(size, 0); // never waits: this runs on the hardware's own thread
        if (buffer == nullptr) {
            o->dropped++;
            return;
        }
        MapChannels((const uint8_t*)data, (uint8_t*)buffer->Data(), size, sampleSize, (int)fFormat.channel_count, o->mode);
        media_header* header = buffer->Header();
        header->type = B_MEDIA_RAW_AUDIO;
        header->size_used = size;
        header->start_time = startTime;
        header->time_source = fTimeSourceId;
        if (SendBuffer(buffer, o->out.source, o->out.destination) != B_OK) {
            buffer->Recycle();
            o->dropped++;
        } else
            o->sent++;
    }

    Output* FindLocked(const media_source& source) {
        for (size_t i = 0; i < fOutputs.size(); i++) {
            if (fOutputs[i]->out.source.id == source.id && fOutputs[i]->out.source.port == source.port)
                return fOutputs[i];
        }
        return nullptr;
    }

    // There is always one output that nobody is connected to, for the next program.
    void EnsureFreeOutputLocked() {
        for (size_t i = 0; i < fOutputs.size(); i++) {
            if (fOutputs[i]->out.destination == media_destination::null)
                return;
        }
        AddFreeOutputLocked();
    }

    void AddFreeOutputLocked() {
        Output* o = new Output();
        o->out.node = Node();
        o->out.source = media_source(ControlPort(), fNextSourceId);
        o->out.destination = media_destination::null;
        o->out.format.type = B_MEDIA_RAW_AUDIO;
        static_cast<media_raw_audio_format&>(o->out.format.u.raw_audio) = fFormat;
        snprintf(o->out.name, sizeof(o->out.name), "input %d", (int)fNextSourceId);
        fNextSourceId++;
        fOutputs.push_back(o);
    }

    // Fills in what the program left open; false when it asked for something else than the hardware's format.
    bool Negotiate(media_format* format) {
        const media_raw_audio_format wildcard = media_raw_audio_format::wildcard;
        bool good = true;
        if (format->type != B_MEDIA_RAW_AUDIO && format->type != B_MEDIA_UNKNOWN_TYPE)
            good = false;
        else {
            const media_raw_audio_format& r = format->u.raw_audio;
            if (r.frame_rate != wildcard.frame_rate && r.frame_rate != fFormat.frame_rate) good = false;
            if (r.format != wildcard.format && r.format != fFormat.format) good = false;
            if (r.channel_count != wildcard.channel_count && r.channel_count != fFormat.channel_count) good = false;
            if (r.byte_order != wildcard.byte_order && r.byte_order != fFormat.byte_order) good = false;
        }
        format->type = B_MEDIA_RAW_AUDIO;
        static_cast<media_raw_audio_format&>(format->u.raw_audio) = fFormat;
        return good;
    }

    media_raw_audio_format fFormat;
    std::mutex fMutex;
    std::vector<Output*> fOutputs;
    int32 fNextSourceId = 0;
    bigtime_t fLatency = 3000;
    media_node_id fTimeSourceId = 0;
};

// Everything SetupDesktopAudioTap() needs to remember so
// TeardownDesktopAudioTap() can put the hijacked app back exactly as it
// found it.
struct AudioTapHandles {
    AudioTapNode* node = nullptr;
    BSoundPlayer* player = nullptr;
    media_node appNode;
    media_output originalAppOutput; // the app's output as connected before hrecord touched it
    bool active = false;
};

// One hijacked source within an --allaudio session -- the equivalent of
// AudioTapHandles' node/appNode/originalAppOutput trio, plus the per-source
// resampler and ring buffer that feed it into the shared mix (see
// MixAndBuffer/MixedPlaybackCallback above and below).
struct TapSlot {
    int slot = -1;                    // its place in AllAudioHandles::mixSources (its number - 1)
    AudioRingBuffer* ring = nullptr;
    int mode = 0;                     // 0: the stereo signal, 1: the left channel alone, 2: the right channel alone
};

struct AllAudioTapEntry {
    AudioTapNode* node = nullptr;
    SwrContext* resampler = nullptr;
    media_node appNode;               // the app's node (or, for an input device, the device's)
    media_output originalAppOutput;   // an app: its output as it was before hrecord touched it; a device: the output that feeds the tap
    media_input tapInput;             // a device: the tap's input
    std::string appName = "(unknown)"; // for diagnostics only, e.g. overflow/underrun reports
    bool hardware = false;            // an input device (the microphone, the line in) instead of an app
    int outputIndex = 0;              // a device: which of its outputs
    media_raw_audio_format deviceFormat; // a device: what it delivers
    std::vector<TapSlot> slots;       // what the mix takes from this source (see TapSlot)
};

// Everything SetupAllAudioTaps() needs to remember so TeardownAllAudioTaps()
// can put every hijacked app back exactly as it found them. One shared
// BSoundPlayer (not one per tap) drives both playback and encoding off the
// combined mix -- see MixedPlaybackCallback.
struct AllAudioHandles {
    std::vector<AllAudioTapEntry> taps;
    // The rings of the sources, by slot (a source's number - 1); nullptr for a slot that is free. The callback's cookie.
    // Sources that start playing during the session are added to a free slot, and those that stop are removed from
    // theirs: see SourceWatcherLoop. Everything that changes it takes g_mixMutex, which the callback takes too.
    std::vector<AudioRingBuffer*> mixSources;
    BSoundPlayer* player = nullptr;
    bool active = false;
    media_raw_audio_format busFormat;
    bool busRateChosen = false;
    std::thread watcher;
    std::atomic<bool> watcherStop{false};
};

// Printed whenever the System Mixer's own bookkeeping doesn't match reality
// -- e.g. it still reports a "connected" input for an app hrecord can no
// longer find or reach. Haiku's Mixer can be left holding one of these
// stale/ghost entries when a producer app disappears without cleanly
// disconnecting first (killed, crashed, or otherwise torn down mid-stream);
// the entry doesn't clear itself until media_server is restarted. This is
// state living inside media_server itself, not anything hrecord's own
// (short-lived, stateless-between-runs) process could have caused or can
// clean up from the outside -- so the fix is the same one Haiku's own Media
// preferences offers for exactly this situation.
void WarnStaleMediaServerState() {
    std::cerr << "[-] Error: The System Mixer is reporting an audio connection hrecord can't "
        "actually find or reach. This usually means a previous app was closed (or crashed) "
        "without cleanly disconnecting from the Mixer, leaving a stale entry behind -- a Haiku "
        "Media Kit quirk, not something hrecord caused." << std::endl;
    std::cerr << "[!] Fix: open Media preferences and click \"Restart Media Services\", then "
        "try again." << std::endl;
}

// Finds the app currently connected at mixerInput and redirects it to a
// freshly registered AudioTapNode, stopping just short of starting either
// node -- the caller wires up encoding/playback/mixing first, then starts
// both, exactly mirroring how SetupDesktopAudioTap always has. On any
// failure the app is put back exactly as found and nullptr is returned;
// on success, the tap is returned connected-but-stopped and *outNegotiated
// carries whatever raw format the connection actually settled on.
//
// Factored out of SetupDesktopAudioTap so SetupAllAudioTaps can repeat the
// same hijack -- the trickiest part of this whole file, all the Media Kit
// connect/disconnect choreography and its per-step rollback -- once per
// currently-playing app, without a second copy of it.
AudioTapNode* HijackAppIntoTap(BMediaRoster* roster, const media_input& mixerInput,
        media_node* outAppNode, media_output* outOriginalAppOutput,
        media_raw_audio_format* outNegotiated, bool quietStale = false) {
    // The Mixer says something is connected at mixerInput.source -- but if
    // that producer has since disappeared without telling the Mixer, this
    // lookup fails even though GetConnectedInputsFor() just reported it as
    // live. See WarnStaleMediaServerState() above for what this means.
    media_node_id appNodeId = roster->NodeIDFor(mixerInput.source.port);
    media_node appNode;
    if (appNodeId < 0 || roster->GetNodeFor(appNodeId, &appNode) != B_OK) {
        if (!quietStale)
            WarnStaleMediaServerState();
        return nullptr;
    }

    // GetNodeFor() (like GetAudioMixer() and every other roster call that
    // hands back a media_node) hands out a reference hrecord now owns and
    // must eventually release -- confirmed, in practice, as the cause of
    // apps hijacked by hrecord staying listed as connected in Media
    // preferences' Audio mixer even after being fully closed (never
    // reproduces on a clean Haiku session that never ran hrecord). Every
    // failure path below that acquired appNode releases it before
    // returning nullptr; the success path hands ownership of the
    // reference to the caller via *outAppNode, for it to release once the
    // tap is torn down (UndoHijack / RestoreHijackedApp).
    media_output appOutput;
    int32 outCount = 0;
    if (roster->GetConnectedOutputsFor(appNode, &appOutput, 1, &outCount) != B_OK || outCount < 1
            || appOutput.destination != mixerInput.destination) {
        if (!quietStale)
            WarnStaleMediaServerState();
        roster->ReleaseNode(appNode);
        return nullptr;
    }

    AudioTapNode* tap = new AudioTapNode();
    tap->fInput.format = appOutput.format;
    if (roster->RegisterNode(tap) != B_OK) {
        std::cerr << "[-] Error: Failed to register an audio tap node." << std::endl;
        delete tap;
        roster->ReleaseNode(appNode);
        return nullptr;
    }

    // Briefly stop the app before touching its connection, so it can't push
    // a buffer into a destination that's mid-swap.
    roster->StopNode(appNode, 0, true);
    snooze(50000);

    if (roster->Disconnect(appOutput, mixerInput) != B_OK) {
        std::cerr << "[-] Error: Failed to detach a playing app from the Mixer." << std::endl;
        roster->StartNode(appNode, 0);
        roster->ReleaseNode(tap->Node());
        roster->ReleaseNode(appNode);
        return nullptr;
    }
    // Settle delay between Disconnect and Connect -- widened from 20ms to
    // 100ms (see UndoHijack/RestoreHijackedApp, which mirror this) after
    // real-world testing linked the shorter delay to media_server-side
    // connection state that outlived hrecord's own process: a completely
    // separate app (Rakarrack) later hit "SoundPlayNode::FillNextBuffer:
    // RequestBuffer failed" -- a producer failing to push a buffer through
    // a connection the Mixer still considered live -- after an hrecord
    // hijack/restore cycle, clearing only once Media Services were fully
    // restarted. Consistent with the Mixer's own internal connection state
    // not having fully settled before hrecord immediately reused it.
    snooze(100000);

    media_format fmt = appOutput.format;
    media_output newAppOutput;
    media_input newTapInput;
    status_t err = roster->Connect(appOutput.source, tap->fInput.destination, &fmt,
        &newAppOutput, &newTapInput);
    if (err != B_OK) {
        std::cerr << "[-] Error: Failed to connect a playing app to its audio tap (error "
            << err << ")." << std::endl;
        media_format restoreFmt = appOutput.format;
        media_output restoredOutput;
        media_input restoredInput;
        roster->Connect(appOutput.source, mixerInput.destination, &restoreFmt, &restoredOutput,
            &restoredInput);
        roster->StartNode(appNode, 0);
        roster->ReleaseNode(tap->Node());
        roster->ReleaseNode(appNode);
        return nullptr;
    }

    *outAppNode = appNode;
    *outOriginalAppOutput = appOutput;
    *outNegotiated = newTapInput.format.u.raw_audio;
    return tap; // caller wires up encoding/playback/mixing, then starts appNode + tap->Node()
}

// Undoes a successful HijackAppIntoTap() when something *after* it (encoder
// or player setup) fails -- disconnects the tap and reconnects the app
// straight back to the exact Mixer destination it was just freed from,
// since that's still known good this soon after HijackAppIntoTap returned.
// Neither node was ever started, so there's nothing to stop first.
void UndoHijack(BMediaRoster* roster, AudioTapNode* tap, const media_node& appNode,
        const media_output& originalAppOutput) {
    media_input tapInput;
    int32 c2 = 0;
    if (roster->GetConnectedInputsFor(tap->Node(), &tapInput, 1, &c2) == B_OK && c2 >= 1) {
        roster->Disconnect(appNode.node, tapInput.source, tap->Node().node, tapInput.destination);
    }
    // Same settle delay HijackAppIntoTap gives itself between its own
    // Disconnect and Connect (see its comment for why it's 100ms) -- this
    // is the mirror-image operation and was missing it, an asymmetry
    // worth closing regardless of whether it's the whole story behind
    // reconnect failures seen in practice.
    snooze(100000);
    media_format restoreFmt = originalAppOutput.format;
    media_output restoredOutput;
    media_input restoredInput;
    roster->Connect(originalAppOutput.source, originalAppOutput.destination, &restoreFmt,
        &restoredOutput, &restoredInput);
    roster->StartNode(appNode, 0);
    roster->ReleaseNode(tap->Node());
    // Release the reference HijackAppIntoTap's GetNodeFor() acquired and
    // handed us via appNode -- see its own comment on this.
    roster->ReleaseNode(appNode);
}

// A hijacked app's BSoundPlayer remembers the Mixer input it was first
// connected to and, when it quits cleanly, disconnects from THAT input. The
// Mixer never reuses input ids, so after hijack + restore the app's real
// input has a new id, the app's disconnect misses it, and the Mixer keeps
// listing the app in Media preferences' Audio mixer as a zombie.
//
// hrecord can't fix this from inside the app, and it usually exits long
// before the app does. So after restoring an app it starts a tiny detached
// copy of itself ("--reap") that waits for the app's team to end and then
// removes the leftover Mixer input.
void SpawnInputReaper(const media_node& appNode, const media_source& source,
        const media_destination& destination) {
    port_info portInfo;
    if (get_port_info(appNode.port, &portInfo) != B_OK)
        return;
    image_info image;
    int32 cookie = 0;
    char program[B_PATH_NAME_LENGTH] = "";
    while (get_next_image_info(0, &cookie, &image) == B_OK) {
        if (image.type == B_APP_IMAGE) {
            strlcpy(program, image.name, sizeof(program));
            break;
        }
    }
    if (program[0] == '\0')
        return;
    char team[16], srcPort[16], srcId[16], dstPort[16], dstId[16], nodeId[16];
    snprintf(team, sizeof(team), "%d", (int)portInfo.team);
    snprintf(srcPort, sizeof(srcPort), "%d", (int)source.port);
    snprintf(srcId, sizeof(srcId), "%d", (int)source.id);
    snprintf(dstPort, sizeof(dstPort), "%d", (int)destination.port);
    snprintf(dstId, sizeof(dstId), "%d", (int)destination.id);
    snprintf(nodeId, sizeof(nodeId), "%d", (int)appNode.node);
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int devNull = open("/dev/null", O_RDWR);
        if (devNull >= 0) {
            dup2(devNull, 0);
            dup2(devNull, 1);
            dup2(devNull, 2);
        }
        execl(program, program, "--reap", team, srcPort, srcId, dstPort, dstId, nodeId, (char*)NULL);
        _exit(127);
    }
}

// The "--reap" helper described above. Waits for the app's team to end, gives
// the app a moment to run its own (stale) disconnect, then removes the
// Mixer input that's still connected from that app's output.
int RunInputReaper(int argc, char* argv[]) {
    if (argc < 8)
        return 1;
    team_id team = atoi(argv[2]);
    media_source source;
    source.port = atoi(argv[3]);
    source.id = atoi(argv[4]);
    media_destination destination;
    destination.port = atoi(argv[5]);
    destination.id = atoi(argv[6]);
    media_node_id appNodeId = atoi(argv[7]);

    signal(SIGINT, SIG_IGN);
    {
        // Say in ProcessController's thread list what this process is for.
        char appName[B_OS_NAME_LENGTH] = "";
        team_info appInfo;
        if (get_team_info(team, &appInfo) == B_OK) {
            const char* base = strrchr(appInfo.args, '/');
            strlcpy(appName, base != nullptr ? base + 1 : appInfo.args, sizeof(appName));
            char* space = strchr(appName, ' ');
            if (space != nullptr)
                *space = '\0';
        }
        char threadName[B_OS_NAME_LENGTH];
        snprintf(threadName, sizeof(threadName), "hrecord cleanup: waiting for %s to quit",
            appName[0] != '\0' ? appName : "an app");
        rename_thread(find_thread(NULL), threadName);
    }
    BMediaRoster* roster = BMediaRoster::Roster();
    if (roster == nullptr)
        return 1;
    media_node mixerNode;
    if (roster->GetAudioMixer(&mixerNode) != B_OK)
        return 1;

    team_info teamInfo;
    for (;;) {
        snooze(500000);
        // Has the Mixer input already gone (the app disconnected properly, or
        // the media_server was restarted)? Then there's nothing to clean up.
        media_input inputs[64];
        int32 count = 0;
        if (roster->GetConnectedInputsFor(mixerNode, inputs, 64, &count) != B_OK)
            return 0;
        bool present = false;
        for (int32 i = 0; i < count; i++) {
            if (inputs[i].destination == destination && inputs[i].source == source)
                present = true;
        }
        if (!present)
            return 0;
        if (get_team_info(team, &teamInfo) != B_OK)
            break;
    }
    snooze(700000); // let the app's own disconnect finish first
    media_input inputs[64];
    int32 count = 0;
    if (roster->GetConnectedInputsFor(mixerNode, inputs, 64, &count) == B_OK) {
        for (int32 i = 0; i < count; i++) {
            if (inputs[i].destination == destination && inputs[i].source == source)
                roster->Disconnect(appNodeId, source, mixerNode.node, destination);
        }
    }
    return 0;
}

// Disconnects a running tap and reconnects its app directly back to the
// System Mixer, exactly where it was before hrecord touched it -- used at
// the end of a full recording session (see TeardownDesktopAudioTap /
// TeardownAllAudioTaps below). Unlike UndoHijack, this doesn't assume the
// app's original Mixer destination is still free (a lot may have happened
// since), so it asks the Mixer for any free input instead. Caller must
// already have stopped both the app and the tap.
void RestoreHijackedApp(BMediaRoster* roster, AudioTapNode* tap, const media_node& appNode,
        const media_output& originalAppOutput) {
    media_input tapInput;
    int32 c2 = 0;
    if (roster->GetConnectedInputsFor(tap->Node(), &tapInput, 1, &c2) == B_OK && c2 >= 1) {
        roster->Disconnect(appNode.node, tapInput.source, tap->Node().node, tapInput.destination);
    }
    roster->ReleaseNode(tap->Node());
    // Same settle delay HijackAppIntoTap gives itself between its own
    // Disconnect and Connect (see its comment for why it's 100ms) -- this
    // is the mirror-image operation and was missing it, an asymmetry
    // worth closing regardless of whether it's the whole story behind
    // reconnect failures seen in practice ("BMediaRoster::NodeIDFor:
    // failed", "Bad port ID", and a downstream app hitting
    // "SoundPlayNode::FillNextBuffer: RequestBuffer failed" after this
    // exact reconnect -- all consistent with reconnecting before the
    // Mixer's own side of the old connection has fully settled).
    snooze(100000);

    // Reconnect the app straight to the Mixer, letting it hand back a fresh
    // input -- we didn't retain the app's original destination.id, and the
    // Mixer treats any of its free inputs identically.
    status_t err = B_ERROR;
    media_node mixerNode;
    media_input reconnectedInput;
    bool reconnected = false;
    if (roster->GetAudioMixer(&mixerNode) == B_OK) {
        media_input freeInput;
        int32 freeCount = 0;
        if (roster->GetFreeInputsFor(mixerNode, &freeInput, 1, &freeCount, B_MEDIA_RAW_AUDIO) == B_OK
                && freeCount >= 1) {
            media_format restoreFormat = originalAppOutput.format;
            media_output restoredOutput;
            media_input restoredInput;
            err = roster->Connect(originalAppOutput.source, freeInput.destination,
                &restoreFormat, &restoredOutput, &restoredInput);

            // Connect() only takes restoreFormat as a request -- the Mixer's
            // actual reply isn't guaranteed to match it exactly, and the app
            // on the other end of originalAppOutput.source has no way to
            // find out its connection was ever touched (this whole
            // hijack/restore cycle happens entirely from hrecord's process,
            // via the roster, without that app's own knowledge). A drifted
            // frame rate or buffer size here means that app keeps running
            // with internal buffers/timing sized for the OLD connection
            // while actually fed by the NEW one -- exactly the kind of
            // mismatch that produced static/garbage audio in practice
            // (confirmed against Rakarrack). Surfacing the mismatch here is
            // the most hrecord can do about it: there's no notification
            // path to tell the other app to resync, so restarting it is
            // the only real fix once this fires.
            if (err == B_OK) {
                reconnectedInput = restoredInput;
                reconnected = true;
                const media_raw_audio_format& before = originalAppOutput.format.u.raw_audio;
                const media_raw_audio_format& after = restoredOutput.format.u.raw_audio;
                if (before.frame_rate != after.frame_rate || before.buffer_size != after.buffer_size) {
                    std::cerr << "[!] Warning: reconnected app's audio format drifted from what it "
                        "was before hrecord touched it (" << before.frame_rate << " Hz / "
                        << before.buffer_size << "-byte buffers -> " << after.frame_rate
                        << " Hz / " << after.buffer_size << "-byte buffers). The app has no way to "
                        "know its connection changed and may now produce static or garbled audio "
                        "until it's restarted." << std::endl;
                }
            }
        }
        roster->ReleaseNode(mixerNode);
    }
    if (err != B_OK) {
        std::cerr << "[!] Warning: Could not automatically reconnect an app back to the Mixer "
            "(error " << err << "). It may have stopped playing; restart it manually if needed."
            << std::endl;
    }

    roster->StartNode(appNode, 0);
    if (reconnected)
        SpawnInputReaper(appNode, originalAppOutput.source, reconnectedInput.destination);
    // Release the reference HijackAppIntoTap's GetNodeFor() acquired and
    // handed us via appNode -- see its own comment on this. Confirmed, in
    // practice, as the reason hijacked apps stayed listed in Media
    // preferences' Audio mixer even after being fully closed.
    roster->ReleaseNode(appNode);
}

// Finds one currently-playing app and redirects its connection to the
// System Mixer through a new AudioTapNode, then starts a BSoundPlayer to
// keep its audio actually audible (see the block comment above). On
// failure, the app's original connection (if any was touched) is left
// exactly as it was found.
bool SetupDesktopAudioTap(BMediaRoster* roster, AudioTapHandles* handles,
        media_raw_audio_format* outFormat) {
    media_node mixerNode;
    if (roster->GetAudioMixer(&mixerNode) != B_OK) {
        std::cerr << "[-] Error: Could not reach the System Mixer." << std::endl;
        return false;
    }

    media_input mixerInput;
    int32 inCount = 0;
    bool haveInput = roster->GetConnectedInputsFor(mixerNode, &mixerInput, 1, &inCount) == B_OK
        && inCount >= 1;
    roster->ReleaseNode(mixerNode); // not needed past this point
    if (!haveInput) {
        std::cerr << "[-] Error: Nothing is currently playing into the System Mixer to capture. "
            "Start playback somewhere and try again." << std::endl;
        return false;
    }

    media_node appNode;
    media_output originalAppOutput;
    media_raw_audio_format negotiated;
    AudioTapNode* tap = HijackAppIntoTap(roster, mixerInput, &appNode, &originalAppOutput,
        &negotiated);
    if (!tap)
        return false;

    handles->appNode = appNode;
    handles->originalAppOutput = originalAppOutput;

    // Size the ring buffer to hold roughly half a second of audio -- enough
    // to smooth out the difference in cadence between the app's own buffer
    // delivery and the Mixer's, without adding excessive playback latency.
    int bytesPerFrame = (negotiated.format & media_raw_audio_format::B_AUDIO_SIZE_MASK)
        * (int)(negotiated.channel_count > 0 ? negotiated.channel_count : 2);
    float rate = negotiated.frame_rate > 0 ? negotiated.frame_rate : 44100.0f;
    // See PaceToRealTime's comment: with the tap's own consumption now
    // paced to real time, this ring's steady-state fill tracks genuine
    // jitter rather than a growing backlog, so --realtime can trade some
    // of that jitter headroom for a lower latency ceiling -- confirmed
    // clean in testing at these numbers with three simultaneous sources.
    double ringSeconds = g_realtimeAudio ? 0.07 : 0.5;
    size_t ringCapacity = bytesPerFrame > 0
        ? (size_t)(bytesPerFrame * rate * ringSeconds) : 65536;
    g_playbackRing.Init(ringCapacity);
    tap->SetPlaybackRing(&g_playbackRing);

    if (g_realtimeAudio && bytesPerFrame > 0) {
        // Same rationale as MixBusFormat(): request g_realtimeBufferFrames,
        // matching the scale of an already-tuned driver, rather than
        // leaving whatever buffer_size the app itself happened to
        // negotiate with the Mixer originally.
        negotiated.buffer_size = (size_t)bytesPerFrame * g_realtimeBufferFrames;
    }

    BSoundPlayer* player = new BSoundPlayer(&negotiated, "hrecord Playback", PlaybackCallback,
        nullptr, &g_playbackRing);
    if (player->InitCheck() != B_OK) {
        std::cerr << "[-] Error: Could not start local audio playback (error "
            << player->InitCheck() << ")." << std::endl;
        delete player;
        UndoHijack(roster, tap, appNode, originalAppOutput);
        return false;
    }
    player->SetHasData(true);
    player->Start();

    roster->StartNode(tap->Node(), 0);
    roster->StartNode(appNode, 0);

    *outFormat = negotiated;

    handles->node = tap;
    handles->player = player;
    handles->active = true;
    return true;
}

// Stops playback, disconnects the tap, and reconnects the hijacked app
// directly back to the System Mixer, exactly where it was before hrecord
// touched it.
void TeardownDesktopAudioTap(BMediaRoster* roster, AudioTapHandles* handles) {
    if (!handles->active || !handles->node)
        return;

    roster->StopNode(handles->appNode, 0, true);
    roster->StopNode(handles->node->Node(), 0, true);
    snooze(50000);

    if (handles->player) {
        handles->player->Stop();
        delete handles->player;
        handles->player = nullptr;
    }

    RestoreHijackedApp(roster, handles->node, handles->appNode, handles->originalAppOutput);
    handles->node = nullptr;
    handles->active = false;
}

// Holds mixed-but-not-yet-encoded audio between MixedPlaybackCallback
// (producer) and MixEncodeWorkerLoop (consumer) -- see both below.
AudioRingBuffer g_mixEncodeQueue;

// Set at the very start of SetupAllAudioTaps; read back by
// MixedPlaybackCallback's one-time startup diagnostic below, so a report
// of "N seconds before anything is heard" can be pinned down to an actual
// measured elapsed time rather than a stopwatch guess.
bigtime_t g_allAudioSetupStartTime = 0;

// ---------------------------------------------------------------------------
// --allaudio: the mix bus -- source gains, meters and a limiter
// ---------------------------------------------------------------------------
//
// The mix used to be a plain average (each source scaled by 1/N). That can't
// clip, but it gets quieter with every source that joins, and it gave no
// look at the levels. The mix now takes each source at its own gain, scaled by
// 1/sqrt(N) (-3 dB per doubling of the number of sources, the way uncorrelated
// signals add up), and a lookahead brickwall limiter keeps what is left under
// a ceiling (-1 dBFS by default). --meter prints the peaks of every source and
// of the mix once a second, and a summary at the end.

const int kMeterMaxSources = 32;

// These can be changed while recording through --control (see ControlLoop), so they are atomics.
bool g_meter = false;                           // --meter
std::atomic<int> g_meterMs(1000);               // --meter-ms <n>: how often --meter reports
bool g_control = false;                         // --control: commands are read from stdin
std::atomic<bool> g_limiterOn(true);            // --no-limiter turns it off
std::atomic<float> g_ceilingDb(-1.0f);          // --ceiling <dB>
std::atomic<float> g_releaseMs(80.0f);          // the limiter's release
std::atomic<float> g_mixGainDb(0.0f);           // --mix-gain <dB>, on top of the 1/sqrt(N)
std::atomic<float> g_sourceGainDb[kMeterMaxSources]; // --source-gain <n>=<dB>; zero (unity) until set
std::atomic<float> g_sourcePan[kMeterMaxSources];    // -1 (left) .. +1 (right) balance; 0 until set
std::atomic<bool> g_sourceMute[kMeterMaxSources];    // false until set
std::atomic<uint32_t> g_soloMask(0);            // bit n-1 set: source n is soloed (none set: all are heard)

inline float DbToLinear(float db) { return powf(10.0f, db / 20.0f); }
inline float LinearToDb(float lin) { return lin > 0.000001f ? 20.0f * log10f(lin) : -120.0f; }

inline void AtomicMax(std::atomic<float>& a, float v) {
    float cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
}

struct MixMeter {
    // peaks since the last report (the reporter resets them), and since the start
    std::atomic<float> srcPeak[kMeterMaxSources];     // the left side, after the source's gain and balance
    std::atomic<float> srcPeakR[kMeterMaxSources];    // the right side
    std::atomic<float> srcPeakAll[kMeterMaxSources];
    std::atomic<uint64_t> srcNear[kMeterMaxSources]; // samples at or over 0.99
    std::atomic<float> mixPre, mixPreAll, mixPost, mixPostAll;
    std::atomic<float> mixPreR, mixPostR;             // mixPre/mixPost are the left side, these the right
    std::atomic<float> minGain, minGainAll;          // the lowest limiter gain (1 = no reduction)
    std::atomic<uint64_t> overCeiling, overOne;      // before the limiter
    std::atomic<int> count{0};                        // slots in use or once used (the highest slot + 1)
    std::atomic<bool> srcActive[kMeterMaxSources];    // a slot holds a source right now
    std::vector<std::string> names;
    void Reset(int sources) {
        count = sources;
        for (int i = 0; i < kMeterMaxSources; i++) {
            srcPeak[i] = 0; srcPeakR[i] = 0; srcPeakAll[i] = 0; srcNear[i] = 0; srcActive[i] = false;
        }
        mixPre = 0; mixPreAll = 0; mixPost = 0; mixPostAll = 0; mixPreR = 0; mixPostR = 0;
        minGain = 1.0f; minGainAll = 1.0f;
        overCeiling = 0; overOne = 0;
    }
};

MixMeter g_mixMeter;

// Held by MixedPlaybackCallback while it mixes and by whatever adds or removes a source (see SourceWatcherLoop).
std::mutex g_mixMutex;

// The mix hub ("hrecord Mix"): programs that record get what is heard (the mix that hrecord plays) as an input of their own.
// Made and removed by the engine (EngineMixHub); the mixing callback feeds it.
std::atomic<InputHubNode*> g_mixHub(nullptr);

// The team (program) each source of the mix belongs to (0: not known); the mix hub leaves out what a program plays itself when it hands the
// mix to that program, so that a program that records does not record its own playback (Ardour: a second track over the first).
std::atomic<int32_t> g_sourceTeam[kMeterMaxSources];
std::atomic<bool> g_mixHubExclude(true);

// A lookahead peak limiter on interleaved stereo float frames, linked across
// the two channels. The audio is delayed by the lookahead; the gain that keeps
// a peak under the ceiling is worked out from the audio that is still to come
// (a sliding minimum of the wanted gain over the lookahead), smoothed over the
// same length so that it is at full reduction when the peak comes out, and
// released slowly afterwards. Nothing in Process() allocates or blocks.
class MixLimiter {
public:
    static const int kMaxLook = 1024;

    void Init(float rate, float lookaheadMs) {
        fRate = rate;
        fLook = (int)(rate * lookaheadMs / 1000.0f);
        if (fLook < 8) fLook = 8;
        if (fLook > kMaxLook) fLook = kMaxLook;
        for (int i = 0; i < kMaxLook; i++) { fDelay[i][0] = 0; fDelay[i][1] = 0; fSmooth[i] = 1.0f; }
        fDelayPos = 0; fSmoothPos = 0; fEnv = 1.0f;
        fHead = fTail = 0; fPos = 0;
    }

    // Limits `frames` frames in place; `minGain` is the lowest gain used.
    void Process(float* x, int frames, float ceilingLinear, float releaseMs, float& minGain) {
        minGain = 1.0f;
        fCeiling = ceilingLinear;
        fRelease = 1.0f - expf(-1.0f / (fRate * (releaseMs < 1.0f ? 1.0f : releaseMs) / 1000.0f));
        double sum = 0;
        for (int i = 0; i < fLook; i++) sum += fSmooth[i];
        for (int n = 0; n < frames; n++) {
            float l = x[2 * n], r = x[2 * n + 1];
            float peak = std::max(fabsf(l), fabsf(r));
            float target = peak > fCeiling ? fCeiling / peak : 1.0f;

            // the sliding minimum of the target over the last fLook frames
            while (fHead != fTail && fDeque[(fTail + kQ - 1) % kQ].value >= target)
                fTail = (fTail + kQ - 1) % kQ;
            fDeque[fTail].value = target;
            fDeque[fTail].pos = fPos;
            fTail = (fTail + 1) % kQ;
            while (fDeque[fHead].pos + (uint64_t)fLook <= fPos)
                fHead = (fHead + 1) % kQ;
            float windowMin = fDeque[fHead].value;
            fPos++;

            // averaged over the same length: the gain is down by the time the peak is out
            sum += windowMin - fSmooth[fSmoothPos];
            fSmooth[fSmoothPos] = windowMin;
            fSmoothPos = (fSmoothPos + 1) % fLook;
            float wanted = (float)(sum / fLook);

            // down at once (the averaging is the attack), back up slowly
            fEnv = wanted < fEnv ? wanted : fEnv + (wanted - fEnv) * fRelease;
            if (fEnv < minGain) minGain = fEnv;

            float outL = fDelay[fDelayPos][0] * fEnv, outR = fDelay[fDelayPos][1] * fEnv;
            fDelay[fDelayPos][0] = l;
            fDelay[fDelayPos][1] = r;
            fDelayPos = (fDelayPos + 1) % fLook;
            x[2 * n] = std::max(-1.0f, std::min(1.0f, outL));
            x[2 * n + 1] = std::max(-1.0f, std::min(1.0f, outR));
        }
    }

private:
    struct Entry { float value; uint64_t pos; };
    static const int kQ = kMaxLook + 2;
    int fLook = 96;
    float fRate = 48000.0f;
    float fCeiling = 0.89f, fRelease = 0.001f, fEnv = 1.0f;
    float fDelay[kMaxLook][2];
    float fSmooth[kMaxLook];
    Entry fDeque[kQ];
    int fDelayPos = 0, fSmoothPos = 0, fHead = 0, fTail = 0;
    uint64_t fPos = 0;
};

MixLimiter g_mixLimiter;

// The master equalizer, ahead of the limiter. The control channel sets these; the mixing callback makes its filters from them.
std::atomic<bool> g_eqOn(false);
std::atomic<float> g_eqGain[kEqBands];           // dB; zero until set
std::atomic<uint32_t> g_eqGeneration(1);         // raised by every change

// One for the mix that is heard and recorded, and one for each of the mix hub's own mixes (each remembers its own sound).
static void EqualizeMix(float* samples, int frames, int which) {
    static Equalizer equalizers[5];
    static uint32_t made[5] = { 0, 0, 0, 0, 0 };
    static float rate[5] = { 0, 0, 0, 0, 0 };
    if (!g_eqOn.load()) {
        if (made[which] != 0)
            equalizers[which].Reset();
        made[which] = 0;
        return;
    }
    const uint32_t generation = g_eqGeneration.load();
    const float now = (float)g_mixBusRate;
    if (made[which] != generation || rate[which] != now) {
        float gains[kEqBands];
        for (int i = 0; i < kEqBands; i++)
            gains[i] = g_eqGain[i].load();
        equalizers[which].Set(gains, now);
        made[which] = generation;
        rate[which] = now;
    }
    equalizers[which].Process(samples, frames);
}

std::atomic<bool> g_meterStop(false);
std::thread g_meterThread;

// Once a second: the peaks of every source and of the mix since the last line.
void MeterReporterLoop() {
    while (!g_meterStop.load()) {
        for (int waited = 0; waited < g_meterMs.load() && !g_meterStop.load(); waited += 10)
            snooze(10000);
        if (g_meterStop.load())
            break;
        char line[1024];
        int len = snprintf(line, sizeof(line), "[meter]");
        for (int i = 0; i < g_mixMeter.count && len < 700; i++) {
            if (!g_mixMeter.srcActive[i].load())
                continue;
            float left = g_mixMeter.srcPeak[i].exchange(0.0f), right = g_mixMeter.srcPeakR[i].exchange(0.0f);
            len += snprintf(line + len, sizeof(line) - len, " #%d %.1f %.1f", i + 1, LinearToDb(left), LinearToDb(right));
        }
        float preL = g_mixMeter.mixPre.exchange(0.0f), preR = g_mixMeter.mixPreR.exchange(0.0f);
        float postL = g_mixMeter.mixPost.exchange(0.0f), postR = g_mixMeter.mixPostR.exchange(0.0f);
        float gain = g_mixMeter.minGain.exchange(1.0f);
        snprintf(line + len, sizeof(line) - len, " | mix before %.1f %.1f after %.1f %.1f dBFS | limiter %.1f dB",
            LinearToDb(preL), LinearToDb(preR), LinearToDb(postL), LinearToDb(postR), LinearToDb(gain));
        std::cout << line << std::endl;
    }
}

void PrintMeterSummary() {
    if (!g_meter)
        return;
    std::cout << "[meter] Summary of the mix:" << std::endl;
    for (int i = 0; i < g_mixMeter.count; i++) {
        std::cout << "    source #" << (i + 1);
        if (i < (int)g_mixMeter.names.size())
            std::cout << " \"" << g_mixMeter.names[i] << "\"";
        std::cout << ": peak " << LinearToDb(g_mixMeter.srcPeakAll[i].load()) << " dBFS, "
            << g_mixMeter.srcNear[i].load() << " samples at or over 0.99" << std::endl;
    }
    std::cout << "    mix before the limiter: peak " << LinearToDb(g_mixMeter.mixPreAll.load())
        << " dBFS, " << g_mixMeter.overCeiling.load() << " samples over the ceiling, "
        << g_mixMeter.overOne.load() << " over full scale" << std::endl;
    std::cout << "    mix after the limiter: peak " << LinearToDb(g_mixMeter.mixPostAll.load())
        << " dBFS, most gain reduction " << LinearToDb(g_mixMeter.minGainAll.load()) << " dB" << std::endl;
}

// --standby (with --allaudio): hrecord connects to every audio source, mixes and meters them, and plays the mix, without recording
// anything. A recording starts on the control channel's "record" and ends on "stoprecord"; the sources stay connected between
// recordings, and are put back on the Mixer only when hrecord ends. These are what a recording needs to know:
struct RecordingSetup {
    bool audioOnly = false;
    bool allAudio = true;
    const VideoProfile* profile = nullptr;
    bool logFps = false;
    bool wantStream = false;
    StreamSettings stream;
    int32 windowToken = -1;     // the app_server token of the one window to record; -1: the whole desktop
};

bool g_standby = false;          // --standby
bool g_standbySession = false;   // the audio session outlives a recording (true while RunStandby is in charge)
std::mutex g_recordRequestMutex;
RecordingSetup g_baseSetup;      // what the command line said; a "record" command changes only the parts it names
RecordingSetup g_pendingSetup;
bool g_recordRequested = false;
StreamSettings g_pendingStream;
bool g_pendingStreamOn = false;
int32 g_pendingWindowToken = -1; // "capwindow": what the next recording shows

// What the control channel's source commands do (defined with the sources of the mix, below).
void EngineRoute(int nodeId, bool stereo, bool left, bool right);
void EngineHardwareInput(int nodeId, int outputIndex, bool stereo, bool left, bool right);
void EngineAttach(int nodeId);
void EngineHub(bool on);
void EngineHubMode(int consumerNode, int mode);
void EngineMixHub(bool on);
extern std::atomic<bool> g_mixHubExclude;

// --control: a program that runs hrecord (the GUI) writes commands to its stdin, one per line, while it records:
//   gain <n> <dB>     the n-th source's gain          mute <n> <0|1>     mute a source
//   solo <n> <0|1>    solo a source                   mixgain <dB>       the whole mix
//   ceiling <dB>      the limiter's ceiling           release <ms>       the limiter's release
//   eq <0|1>          the master equalizer on or off  eqband <n> <dB>    the n-th of its 15 bands (1 first), -15..15
//   pan <n> <-1..1>   a source's balance, left to right
//   limiter <0|1>     the limiter on or off           quit               stop recording (and, in --standby, end hrecord)
//   route <node> <stereo 0|1> <left 0|1> <right 0|1>   what the mix takes from a source (the program or input device with that Media
//                     Kit node id): its stereo signal, and/or its left and right channel as two mono sources; all 0 takes it off the mix
//   hwin <node> <output> <stereo> <left> <right>   the same for an input device's output (the microphone, the line in): it is
//                     connected when it is first asked for and disconnected when nothing is asked for any more
//   hub <0|1>         share the audio input: programs connect to hrecord's input hub instead of the hardware (one program at a
//                     time can use the hardware's input; the hub gives every program its own), each with a channel of its own
//   hubmap <node> <0|1|2>   what the program with that node id gets from the hub: both channels, the left or the right alone
//   mixhubself <0|1>  1: a program that records through the mix input also gets its own sound in it; 0 (the default) leaves it out
//   mixhub <0|1>      offer the mix (what is heard) to programs that record, as an input of its own, "hrecord Mix": the effects of
//                     a program that plays (rakarrack) are in it, as the speakers get them. Only with --allaudio
//   detach <node>     the program with that node id is put back on the Mixer and left alone (until "attach")
//   attach <node>     it may be tapped again
//   cursor <0|1>      the mouse pointer in the picture (also while a recording runs); 0 (the default) leaves it out
//   capwindow <token>   the next recording shows only the window with that app_server token (-1: the whole desktop)
//   record <screen 0|1> <quality 0|1|2>     --standby only: start a recording (the screen too, and its quality: low, medium, high)
//   stoprecord        --standby only: end the recording; the sources stay connected
//   stream <video kbps> <audio kbps> <preset> <key frame seconds> <address>   the next recording is streamed too (--standby)
//   nostream          the next recording is not streamed
// When stdin closes (the program that started hrecord has gone) it stops as if it had been interrupted.
void ControlLoop() {
    char line[256];
    while (fgets(line, sizeof(line), stdin) != nullptr) {
        int n = 0, v = 0;
        float f = 0.0f;
        if (sscanf(line, "gain %d %f", &n, &f) == 2 && n >= 1 && n <= kMeterMaxSources) {
            g_sourceGainDb[n - 1] = f;
        } else if (sscanf(line, "pan %d %f", &n, &f) == 2 && n >= 1 && n <= kMeterMaxSources) {
            g_sourcePan[n - 1] = f < -1.0f ? -1.0f : (f > 1.0f ? 1.0f : f);
        } else if (sscanf(line, "mute %d %d", &n, &v) == 2 && n >= 1 && n <= kMeterMaxSources) {
            g_sourceMute[n - 1] = (v != 0);
        } else if (sscanf(line, "solo %d %d", &n, &v) == 2 && n >= 1 && n <= kMeterMaxSources) {
            if (v != 0) g_soloMask.fetch_or(1u << (n - 1));
            else g_soloMask.fetch_and(~(1u << (n - 1)));
        } else if (sscanf(line, "eqband %d %f", &n, &f) == 2 && n >= 1 && n <= kEqBands) {
            g_eqGain[n - 1] = std::max(-kEqRange, std::min(kEqRange, f));
            g_eqGeneration++;
        } else if (sscanf(line, "eq %d", &v) == 1) {
            g_eqOn = (v != 0);
            g_eqGeneration++;
        } else if (sscanf(line, "mixgain %f", &f) == 1) {
            g_mixGainDb = f;
        } else if (sscanf(line, "ceiling %f", &f) == 1) {
            g_ceilingDb = f > 0.0f ? 0.0f : f;
        } else if (sscanf(line, "release %f", &f) == 1) {
            g_releaseMs = f < 1.0f ? 1.0f : f;
        } else if (sscanf(line, "limiter %d", &v) == 1) {
            g_limiterOn = (v != 0);
        } else if (sscanf(line, "record %d %d", &n, &v) == 2 && g_standby) {
            std::lock_guard<std::mutex> lock(g_recordRequestMutex);
            g_pendingSetup = g_baseSetup;
            g_pendingSetup.audioOnly = (n == 0);
            g_pendingSetup.profile = &kVideoProfiles[v < 0 ? 0 : (v > 2 ? 2 : v)];
            g_pendingSetup.wantStream = g_pendingStreamOn;
            g_pendingSetup.stream = g_pendingStream;
            g_pendingSetup.windowToken = g_pendingWindowToken;
            g_recordRequested = true;
        } else if (sscanf(line, "cursor %d", &v) == 1) {
            g_showCursor = (v != 0);
        } else if (sscanf(line, "capwindow %d", &n) == 1) {
            g_pendingWindowToken = n;
        } else if (strncmp(line, "stoprecord", 10) == 0 && g_standby) {
            g_running = false;
        } else if (strncmp(line, "nostream", 8) == 0) {
            g_pendingStreamOn = false;
        } else if (strncmp(line, "stream ", 7) == 0) {
            int vk = 0, ak = 0, ki = 0;
            char preset[32] = "", url[1024] = "";
            if (sscanf(line, "stream %d %d %31s %d %1023s", &vk, &ak, preset, &ki, url) == 5) {
                g_pendingStream.videoKbps = vk;
                g_pendingStream.audioKbps = ak;
                g_pendingStream.preset = preset;
                g_pendingStream.keyintSeconds = ki;
                g_pendingStream.url = url;
                g_pendingStreamOn = true;
            }
        } else if (sscanf(line, "route %d %d", &n, &v) == 2) {
            int stereo = 0, left = 0, right = 0;
            if (sscanf(line, "route %d %d %d %d", &n, &stereo, &left, &right) == 4)
                EngineRoute(n, stereo != 0, left != 0, right != 0);
        } else if (strncmp(line, "hwin ", 5) == 0) {
            int node = 0, output = 0, stereo = 0, left = 0, right = 0;
            if (sscanf(line, "hwin %d %d %d %d %d", &node, &output, &stereo, &left, &right) == 5)
                EngineHardwareInput(node, output, stereo != 0, left != 0, right != 0);
        } else if (sscanf(line, "hubmap %d %d", &n, &v) == 2) {
            EngineHubMode(n, v < 0 ? 0 : (v > 2 ? 2 : v));
        } else if (sscanf(line, "mixhubself %d", &v) == 1) {
            g_mixHubExclude = (v == 0);   // 1: the program that records gets its own playback in the mix too
        } else if (sscanf(line, "mixhub %d", &v) == 1) {
            EngineMixHub(v != 0);
        } else if (sscanf(line, "hub %d", &v) == 1) {
            EngineHub(v != 0);
        } else if (sscanf(line, "detach %d", &n) == 1) {
            EngineRoute(n, false, false, false);
        } else if (sscanf(line, "attach %d", &n) == 1) {
            EngineAttach(n);
        } else if (strncmp(line, "quit", 4) == 0) {
            break;
        }
    }
    kill(getpid(), SIGINT); // the same clean stop as Ctrl+C or "hrecord stop"
}

// BSoundPlayer::BufferPlayerFunc used only in --allaudio mode. Unlike
// PlaybackCallback (which just drains one ring for one hijacked app), this
// pulls an equal-size chunk from every tapped source's own ring buffer
// (each already resampled to the shared mix bus format by MixAndBuffer,
// called from that source's own AudioTapNode::BufferReceived) and sums
// them into one combined chunk -- this single callback, on one thread, is
// where "all the currently-playing apps" actually becomes "one mixed
// stream."
//
// The sum is scaled by 1/N (a plain average) rather than added outright:
// since every individual source is itself already within [-1, 1], an
// average of N such sources can never clip, at the cost of the mix getting
// quieter as more sources join in. A fixed, guaranteed-safe tradeoff beats
// a louder mix that occasionally distorts.
//
// This callback runs under a hard deadline set by the sound driver's own
// hardware buffer depth -- as little as ~20ms under a low-latency driver
// configuration (the kind serious audio work, e.g. rakarrack, already
// tunes for). Actually encoding here used to be able to miss that
// deadline under exactly that tuning, which is audible as clicking
// independent of anything upstream. So this only mixes and hands the
// result off to g_mixEncodeQueue -- fast, fixed-cost work with no
// comparable timing risk. The actual Vorbis encode happens on its own
// thread instead; see MixEncodeWorkerLoop.
void MixedPlaybackCallback(void* cookie, void* buffer, size_t size,
        const media_raw_audio_format& format) {
    std::vector<AudioRingBuffer*>* sources = (std::vector<AudioRingBuffer*>*)cookie;

    // One-time startup diagnostic: how long after tap setup began did this
    // callback actually start running, and how much real (non-silence)
    // audio had already piled up in each source's own ring by that point?
    // Distinguishes "BSoundPlayer itself took a long time to start calling
    // back at all" from "it started quickly, but a backlog built up before
    // it did and takes a while to drain at real-time speed" -- both would
    // sound identical to a listener (a long wait, then clean audio), but
    // point at completely different places to fix.
    static bool firstCall = true;
    if (firstCall) {
        firstCall = false;
        bigtime_t elapsedUs = system_time() - g_allAudioSetupStartTime;
        std::cout << "[i] Mixed playback: first callback " << (elapsedUs / 1000)
            << "ms after tap setup began." << std::endl;
        if (sources != nullptr) {
            int idx = 0;
            for (AudioRingBuffer* ring : *sources) {
                idx++;
                if (ring == nullptr)
                    continue;
                size_t avail = ring->Available();
                double seconds = g_mixBusRate > 0
                    ? (double)avail / (kMixBusChannels * sizeof(float) * g_mixBusRate) : 0.0;
                std::cout << "    source #" << idx << " backlog already queued: " << avail
                    << " bytes (~" << seconds << "s)" << std::endl;
            }
        }
    }

    float* out = (float*)buffer;
    size_t sampleCount = size / sizeof(float);
    std::fill(out, out + sampleCount, 0.0f);

    if (sources == nullptr)
        return;
    // (with no source at all the buffer is silence, and still goes to the encoder below, so that the file's time goes on)
    std::lock_guard<std::mutex> mixLock(g_mixMutex);

    static thread_local std::vector<float> scratch;
    if (scratch.size() < sampleCount)
        scratch.resize(sampleCount);

    // each source at its own gain, scaled by 1/sqrt(N); the limiter takes care of what is left
    int activeSources = 0;
    for (AudioRingBuffer* ring : *sources) {
        if (ring != nullptr)
            activeSources++;
    }
    const float base = (activeSources > 0 ? 1.0f / sqrtf((float)activeSources) : 1.0f) * DbToLinear(g_mixGainDb);
    // the mix hub: a program that records gets the mix without what that program plays itself (its own team's sources)
    InputHubNode* mixHub = g_mixHub.load();
    int32 hubTeams[4];
    int hubTeamCount = 0;
    static thread_local std::vector<float> hubMix[4];
    if (mixHub != nullptr && g_mixHubExclude.load())
        hubTeamCount = mixHub->ConnectedTeams(hubTeams, 4);
    for (int k = 0; k < hubTeamCount; k++) {
        if (hubMix[k].size() < sampleCount)
            hubMix[k].resize(sampleCount);
        std::fill(hubMix[k].begin(), hubMix[k].begin() + sampleCount, 0.0f);
    }

    int index = -1;
    for (AudioRingBuffer* ring : *sources) {
        index++;
        if (ring == nullptr)
            continue;
        ring->Read(scratch.data(), size);
        bool hubTake[4] = { true, true, true, true };
        for (int k = 0; k < hubTeamCount; k++)
            hubTake[k] = index >= kMeterMaxSources || g_sourceTeam[index].load() != hubTeams[k];
        float gain = base * DbToLinear(index < kMeterMaxSources ? g_sourceGainDb[index].load() : 0.0f);
        if (index < kMeterMaxSources) {
            // muted, or another source is soloed: still drained and metered, but not in the mix
            const uint32_t solo = g_soloMask.load();
            if (g_sourceMute[index].load() || (solo != 0 && (solo & (1u << index)) == 0))
                gain = 0.0f;
        }
        // balance: the side away from the pan is turned down, the other stays as it is
        float gainL = gain, gainR = gain;
        if (index < kMeterMaxSources && kMixBusChannels == 2) {
            const float pan = g_sourcePan[index].load();
            if (pan > 0.0f) gainL *= 1.0f - pan;
            else if (pan < 0.0f) gainR *= 1.0f + pan;
        }
        // the meter shows each side after the source's own gain and balance (muted or not)
        float meterL = 1.0f, meterR = 1.0f;
        if (index < kMeterMaxSources) {
            const float fader = DbToLinear(g_sourceGainDb[index].load());
            const float pan = kMixBusChannels == 2 ? g_sourcePan[index].load() : 0.0f;
            meterL = fader * (pan > 0.0f ? 1.0f - pan : 1.0f);
            meterR = fader * (pan < 0.0f ? 1.0f + pan : 1.0f);
        }
        float peak = 0.0f, peakL = 0.0f, peakR = 0.0f;
        uint64_t near = 0;
        for (size_t i = 0; i < sampleCount; i++) {
            float v = scratch[i];
            float a = fabsf(v);
            if (a > peak) peak = a;
            if (a >= 0.99f) near++;
            const bool right = kMixBusChannels == 2 && (i & 1);
            float shown = a * (right ? meterR : meterL);
            if (right) { if (shown > peakR) peakR = shown; }
            else if (shown > peakL) peakL = shown;
            const float contribution = v * (right ? gainR : gainL);
            out[i] += contribution;
            for (int k = 0; k < hubTeamCount; k++) {
                if (hubTake[k])
                    hubMix[k][i] += contribution;
            }
        }
        if (index < kMeterMaxSources) {
            AtomicMax(g_mixMeter.srcPeak[index], peakL);
            AtomicMax(g_mixMeter.srcPeakR[index], peakR);
            AtomicMax(g_mixMeter.srcPeakAll[index], peak);
            g_mixMeter.srcNear[index].fetch_add(near, std::memory_order_relaxed);
        }
    }

    // the master equalizer
    if (kMixBusChannels == 2 && g_mixBusRate > 0) {
        EqualizeMix(out, (int)(sampleCount / 2), 0);
        for (int k = 0; k < hubTeamCount; k++)
            EqualizeMix(hubMix[k].data(), (int)(sampleCount / 2), k + 1);
    }

    // the mix before the limiter
    {
        float pre = 0.0f, preL = 0.0f, preR = 0.0f;
        uint64_t overCeiling = 0, overOne = 0;
        const float ceiling = DbToLinear(g_ceilingDb);
        for (size_t i = 0; i < sampleCount; i++) {
            float a = fabsf(out[i]);
            if (a > pre) pre = a;
            if ((i & 1) && kMixBusChannels == 2) { if (a > preR) preR = a; }
            else if (a > preL) preL = a;
            if (a > ceiling) overCeiling++;
            if (a > 1.0f) overOne++;
        }
        AtomicMax(g_mixMeter.mixPre, preL);
        AtomicMax(g_mixMeter.mixPreR, preR);
        AtomicMax(g_mixMeter.mixPreAll, pre);
        g_mixMeter.overCeiling.fetch_add(overCeiling, std::memory_order_relaxed);
        g_mixMeter.overOne.fetch_add(overOne, std::memory_order_relaxed);
    }

    if (g_limiterOn && kMixBusChannels == 2) {
        float minGain = 1.0f;
        g_mixLimiter.Process(out, (int)(sampleCount / 2), DbToLinear(g_ceilingDb), g_releaseMs, minGain);
        // the lowest gain since the last report / since the start
        float m = g_mixMeter.minGain.load(std::memory_order_relaxed);
        if (minGain < m) g_mixMeter.minGain.store(minGain, std::memory_order_relaxed);
        m = g_mixMeter.minGainAll.load(std::memory_order_relaxed);
        if (minGain < m) g_mixMeter.minGainAll.store(minGain, std::memory_order_relaxed);
    }

    {
        float post = 0.0f, postL = 0.0f, postR = 0.0f;
        for (size_t i = 0; i < sampleCount; i++) {
            float a = fabsf(out[i]);
            if (a > post) post = a;
            if ((i & 1) && kMixBusChannels == 2) { if (a > postR) postR = a; }
            else if (a > postL) postL = a;
        }
        AtomicMax(g_mixMeter.mixPost, postL);
        AtomicMax(g_mixMeter.mixPostR, postR);
        AtomicMax(g_mixMeter.mixPostAll, post);
    }

    // what is heard, for the programs that record it through the mix hub (it never waits: a buffer that is not free is skipped)
    if (mixHub != nullptr) {
        if (hubTeamCount > 0) {
            // (no limiter on these mixes: a soft clip keeps them under full scale)
            const float* mixes[4];
            for (int k = 0; k < hubTeamCount; k++) {
                float* m = hubMix[k].data();
                for (size_t i = 0; i < sampleCount; i++) {
                    const float a = fabsf(m[i]);
                    if (a > 0.9f)
                        m[i] = copysignf(0.9f + 0.1f * tanhf((a - 0.9f) / 0.1f), m[i]);
                }
                mixes[k] = m;
            }
            mixHub->FeedMix(buffer, size, hubTeams, mixes, hubTeamCount);
        } else
            mixHub->FeedNow(buffer, size);
    }

    if (g_running)
        g_mixEncodeQueue.Write(buffer, size);
}

// Runs on its own thread for the lifetime of an --allaudio recording,
// draining g_mixEncodeQueue and doing the actual (variable-latency) Vorbis
// encode work here instead of on MixedPlaybackCallback's real-time thread
// -- see the comment there for why that matters. Reads exactly what's
// currently available each pass (via AudioRingBuffer::Available()) rather
// than a fixed chunk size, so catching up faster than audio arrives never
// encodes manufactured silence into the file. Keeps draining after
// g_running goes false for one final pass, so nothing written to the
// queue right before shutdown is lost before main()'s own final
// DrainAudioFifo(..., true) flush.
void MixEncodeWorkerLoop(AudioRingBuffer* queue, AudioEncoder* enc,
        media_raw_audio_format format) {
    std::vector<uint8_t> chunk;
    auto drainOnce = [&]() {
        size_t avail = queue->Available();
        if (avail == 0)
            return;
        chunk.resize(avail);
        queue->Read(chunk.data(), chunk.size());
        EncodeAudioSamples(enc, chunk.data(), chunk.size(), format);
    };

    while (g_running) {
        drainOnce();
        snooze(5000); // 5ms: frequent enough to stay well ahead of the
                       // queue filling, with no real-time deadline to meet
    }
    drainOnce(); // final catch-up pass
}

// Forward-declared: SetupAllAudioTaps' own failure path below reuses this
// rather than duplicating teardown logic.
void TeardownAllAudioTaps(BMediaRoster* roster, AllAudioHandles* handles);

// Hijacks *every* currently-playing app into its own AudioTapNode (see
// HijackAppIntoTap), each resampled to the shared mix bus format, then
// starts one shared BSoundPlayer/MixedPlaybackCallback to combine and
// drive them. Individual sources that fail to tap are skipped with a
// warning rather than aborting the whole thing; failure is only returned
// if *no* source could be tapped at all.
// ---- the sources of the mix: apps that play into the Mixer, and input devices (the microphone, the line in) ----

// Closures that change the sources (route, detach, attach) are run by the watcher thread, which is the only one that
// touches the list of taps while the session runs.
typedef std::function<void(BMediaRoster*, AllAudioHandles*)> EngineTask;
static std::mutex g_engineTaskMutex;
static std::deque<EngineTask> g_engineTasks;
static std::set<int32> g_detachedNodes;                           // apps that were taken off the mix on request: not tapped again
static std::map<std::tuple<int32, int32, int32>, int> g_watcherAttempts; // mixer inputs that could not be tapped: how often it was tried
const int kMaxTapAttempts = 8;     // (an app that is only just connecting may need more than one try)

static void QueueEngineTask(EngineTask task) {
    std::lock_guard<std::mutex> lock(g_engineTaskMutex);
    g_engineTasks.push_back(task);
}

static void RunEngineTasks(BMediaRoster* roster, AllAudioHandles* handles) {
    for (;;) {
        EngineTask task;
        {
            std::lock_guard<std::mutex> lock(g_engineTaskMutex);
            if (g_engineTasks.empty())
                return;
            task = g_engineTasks.front();
            g_engineTasks.pop_front();
        }
        task(roster, handles);
    }
}

// A ring for one source of the mix.
static AudioRingBuffer* NewSourceRing(const media_raw_audio_format& busFormat) {
    AudioRingBuffer* ring = new AudioRingBuffer();
    // Deliberately more generous than the single-tap ring's half
    // second (see SetupDesktopAudioTap): a source whose own producer
    // delivers audio in bursts rather than a steady drip -- a network
    // stream doing its own internal buffering/rebuffering being the
    // clearest example -- can overflow (dropping audio -> a pop at the
    // seam) or underrun (zero-filled gaps -> a blip) a too-small ring
    // well before any rate mismatch is even in play. Two seconds costs
    // only ~1.5MB per tapped source and trades a bit more live-
    // monitoring lag for a lot more headroom against exactly that.
    //
    // Now that AudioTapNode paces its own consumption to real time
    // (see BufferReceived), this ring's steady-state fill level tracks
    // genuine jitter, not a growing backlog -- so under --realtime it
    // trades some of that jitter headroom back for a lower worst-case
    // latency ceiling instead, on the theory that a real-time
    // monitoring use case would rather risk an occasional glitch than
    // accept seconds of guaranteed slack it's very unlikely to ever
    // need. Confirmed clean in testing at this number with three
    // simultaneous sources.
    double ringSeconds = g_realtimeAudio ? 0.07 : 2.0;
    size_t ringCapacity = (size_t)(kMixBusChannels * sizeof(float) * busFormat.frame_rate * ringSeconds);
    ring->Init(ringCapacity);
    return ring;
}

// A free slot in the mix for `ring`, with the controls of the strip that will show it back at their defaults; -1 when all are taken.
static int AllocateMixSlot(AllAudioHandles* handles, AudioRingBuffer* ring, const std::string& name, int32 team = 0) {
    std::lock_guard<std::mutex> lock(g_mixMutex);
    int slot = -1;
    for (size_t i = 0; i < handles->mixSources.size(); i++) {
        if (handles->mixSources[i] == nullptr) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0 && handles->mixSources.size() < (size_t)kMeterMaxSources) {
        slot = (int)handles->mixSources.size();
        handles->mixSources.push_back(nullptr);
    }
    if (slot < 0)
        return -1;
    g_sourceGainDb[slot] = 0.0f;
    g_sourcePan[slot] = 0.0f;
    g_sourceMute[slot] = false;
    g_soloMask.fetch_and(~(1u << slot));
    g_mixMeter.srcPeak[slot] = 0; g_mixMeter.srcPeakR[slot] = 0;
    g_mixMeter.srcPeakAll[slot] = 0; g_mixMeter.srcNear[slot] = 0;
    if ((int)g_mixMeter.names.size() <= slot)
        g_mixMeter.names.resize(slot + 1);
    g_mixMeter.names[slot] = name;
    if (g_mixMeter.count < slot + 1)
        g_mixMeter.count = slot + 1;
    handles->mixSources[slot] = ring;
    g_sourceTeam[slot] = team;
    g_mixMeter.srcActive[slot] = true;
    return slot;
}

// Out of the mix: the callback no longer reads the slot's ring once this returns.
static void FreeMixSlot(AllAudioHandles* handles, int slot) {
    std::lock_guard<std::mutex> lock(g_mixMutex);
    handles->mixSources[slot] = nullptr;
    g_sourceTeam[slot] = 0;
    g_mixMeter.srcActive[slot] = false;
    g_soloMask.fetch_and(~(1u << slot));
}

static std::string SlotName(const AllAudioTapEntry& entry, int mode) {
    return entry.appName + (mode == 1 ? " (L)" : (mode == 2 ? " (R)" : ""));
}

// Makes the slots of one source what is asked for: the whole stereo signal as one source, and/or its left and its right channel
// as two mono sources of their own (two guitars on one stereo input). Slots that are not wanted go, those that are wanted and
// are not there are added; the others stay as they are, with their fader and the rest.
static void ApplySlots(AllAudioHandles* handles, AllAudioTapEntry& entry, bool stereo, bool left, bool right) {
    const bool wanted[3] = { stereo, left, right };
    for (size_t i = 0; i < entry.slots.size();) {
        TapSlot slot = entry.slots[i];
        if (wanted[slot.mode]) {
            i++;
            continue;
        }
        entry.node->RemoveMixOutput(slot.ring);
        FreeMixSlot(handles, slot.slot);
        std::cout << "[-] Removed source #" << (slot.slot + 1) << ": \"" << SlotName(entry, slot.mode) << "\"" << std::endl;
        delete slot.ring;
        entry.slots.erase(entry.slots.begin() + i);
    }
    for (int mode = 0; mode < 3; mode++) {
        if (!wanted[mode])
            continue;
        bool have = false;
        for (size_t i = 0; i < entry.slots.size(); i++) {
            if (entry.slots[i].mode == mode)
                have = true;
        }
        if (have)
            continue;
        AudioRingBuffer* ring = NewSourceRing(handles->busFormat);
        // the program the source belongs to: the owner of its node's port
        port_info nodePort;
        const int32 team = get_port_info(entry.appNode.port, &nodePort) == B_OK ? nodePort.team : 0;
        const int number = AllocateMixSlot(handles, ring, SlotName(entry, mode), team);
        if (number < 0) {
            std::cerr << "[!] Warning: Too many audio sources (" << kMeterMaxSources << "); not adding \""
                << SlotName(entry, mode) << "\"." << std::endl;
            delete ring;
            continue;
        }
        TapSlot slot;
        slot.slot = number;
        slot.ring = ring;
        slot.mode = mode;
        entry.slots.push_back(slot);
        entry.node->AddMixOutput(ring, mode);
        std::cout << "[+] Tapped source #" << (number + 1) << ": \"" << SlotName(entry, mode) << "\"" << std::endl;
    }
}

// The resampler that turns what a source negotiated into the mix bus format; the first source that is tapped sets the bus rate.
static SwrContext* MakeBusResampler(AllAudioHandles* handles, const media_raw_audio_format& negotiated) {
    media_raw_audio_format& busFormat = handles->busFormat;
    if (!handles->busRateChosen) {
        handles->busRateChosen = true;
        // Lock the bus rate to whatever the first successfully tapped source already negotiated
        // (see g_mixBusRate above) before setting up its resampler, so even this first
        // source picks up the real rate rather than the fallback.
        busFormat.frame_rate = negotiated.frame_rate > 0 ? negotiated.frame_rate : kMixBusRate;
        g_mixBusRate = busFormat.frame_rate;
    }
    AVChannelLayout busLayout;
    av_channel_layout_default(&busLayout, kMixBusChannels);
    AVChannelLayout inLayout;
    av_channel_layout_default(&inLayout, negotiated.channel_count > 0 ? negotiated.channel_count : 2);
    SwrContext* resampler = nullptr;
    int swrErr = swr_alloc_set_opts2(&resampler, &busLayout, AV_SAMPLE_FMT_FLT,
        (int)busFormat.frame_rate, &inLayout, HaikuAudioFormatToAV(negotiated.format),
        (int)(negotiated.frame_rate > 0 ? negotiated.frame_rate : 44100), 0, nullptr);
    if (swrErr >= 0 && resampler)
        swrErr = swr_init(resampler);
    av_channel_layout_uninit(&inLayout);
    av_channel_layout_uninit(&busLayout);
    if (swrErr < 0 || !resampler) {
        std::cerr << "[!] Warning: Failed to set up a resampler for one audio source (" << AvErr(swrErr) << "); skipping it."
            << std::endl;
        if (resampler)
            swr_free(&resampler);
        return nullptr;
    }
    return resampler;
}

// Taps one more source into the mix: hijacks the app connected at `input`, sets up its resampler, gives it a slot in the mix
// and starts it. Used for the sources that are playing when recording starts and, by SourceWatcherLoop, for those that start
// during it. Returns false (and leaves the app as it was) when the source could not be tapped.
bool AddTapForInput(BMediaRoster* roster, AllAudioHandles* handles, const media_input& input, bool quietStale) {
    media_node appNode;
    media_output originalAppOutput;
    media_raw_audio_format negotiated;
    AudioTapNode* tap = HijackAppIntoTap(roster, input, &appNode, &originalAppOutput, &negotiated, quietStale);
    if (!tap)
        return false; // that source's own error was already printed; keep tapping the rest

    SwrContext* resampler = MakeBusResampler(handles, negotiated);
    if (!resampler) {
        UndoHijack(roster, tap, appNode, originalAppOutput);
        return false;
    }

    AllAudioTapEntry entry;
    entry.node = tap;
    entry.resampler = resampler;
    entry.appNode = appNode;
    entry.originalAppOutput = originalAppOutput;
    {
        live_node_info info;
        if (roster->GetLiveNodeInfo(appNode, &info) == B_OK)
            entry.appName = info.name;
    }
    tap->SetMixResampler(resampler);
    ApplySlots(handles, entry, true, false, false);
    if (entry.slots.empty()) {
        // no slot left in the mix
        RestoreHijackedApp(roster, tap, appNode, originalAppOutput);
        swr_free(&resampler);
        return false;
    }
    handles->taps.push_back(entry);

    roster->StartNode(tap->Node(), 0);
    roster->StartNode(appNode, 0);
    return true;
}

// An input device (the microphone, the line in): its output `outputIndex` is connected to a tap of its own, and the mix takes what
// is asked for from it (see ApplySlots). The device's own connections are not touched.
bool AddHardwareInput(BMediaRoster* roster, AllAudioHandles* handles, int32 nodeId, int outputIndex,
        bool stereo, bool left, bool right, bool allowNoSlots = false) {
    media_node device;
    if (roster->GetNodeFor(nodeId, &device) != B_OK) {
        std::cerr << "[-] Error: Input device " << nodeId << " not found." << std::endl;
        return false;
    }
    media_output outputs[16];
    int32 count = 0;
    if (roster->GetFreeOutputsFor(device, outputs, 16, &count, B_MEDIA_RAW_AUDIO) != B_OK || outputIndex < 0
            || outputIndex >= count) {
        std::cerr << "[-] Error: Input device " << nodeId << " has no free output " << outputIndex << "." << std::endl;
        roster->ReleaseNode(device);
        return false;
    }
    media_output output = outputs[outputIndex];

    AudioTapNode* tap = new AudioTapNode();
    tap->fInput.format = output.format;
    if (roster->RegisterNode(tap) != B_OK) {
        std::cerr << "[-] Error: Failed to register an audio tap node." << std::endl;
        delete tap;
        roster->ReleaseNode(device);
        return false;
    }
    media_format format = output.format;
    media_output connectedOutput;
    media_input connectedInput;
    status_t err = roster->Connect(output.source, tap->fInput.destination, &format, &connectedOutput, &connectedInput);
    if (err != B_OK) {
        std::cerr << "[-] Error: Could not connect to the input device (error " << err << ")." << std::endl;
        roster->ReleaseNode(tap->Node());
        roster->ReleaseNode(device);
        return false;
    }
    SwrContext* resampler = MakeBusResampler(handles, connectedInput.format.u.raw_audio);
    if (!resampler) {
        roster->Disconnect(connectedOutput, connectedInput);
        roster->ReleaseNode(tap->Node());
        roster->ReleaseNode(device);
        return false;
    }

    AllAudioTapEntry entry;
    entry.node = tap;
    entry.resampler = resampler;
    entry.appNode = device;
    entry.originalAppOutput = connectedOutput;
    entry.tapInput = connectedInput;
    entry.hardware = true;
    entry.outputIndex = outputIndex;
    entry.deviceFormat = connectedInput.format.u.raw_audio;
    {
        live_node_info info;
        if (roster->GetLiveNodeInfo(device, &info) == B_OK)
            entry.appName = info.name;
    }
    tap->SetMixResampler(resampler);
    ApplySlots(handles, entry, stereo, left, right);
    if (entry.slots.empty() && !allowNoSlots) {
        roster->Disconnect(connectedOutput, connectedInput);
        roster->ReleaseNode(tap->Node());
        roster->ReleaseNode(device);
        swr_free(&resampler);
        return false;
    }
    handles->taps.push_back(entry);
    roster->StartNode(tap->Node(), 0);
    roster->StartNode(device, 0);
    return true;
}

static void FinishEntry(AllAudioTapEntry& entry) {
    for (size_t i = 0; i < entry.slots.size(); i++) {
        AudioRingBuffer* ring = entry.slots[i].ring;
        size_t overflow = ring->OverflowBytes();
        size_t underrun = ring->UnderrunBytes();
        if (overflow > 0 || underrun > 0) {
            std::cout << "[i] Audio source \"" << SlotName(entry, entry.slots[i].mode) << "\": " << overflow
                << " bytes dropped, " << underrun << " bytes silence-filled while it was in the mix." << std::endl;
        }
        delete ring;
    }
    entry.slots.clear();
    if (entry.resampler)
        swr_free(&entry.resampler);
}

// Takes a source out of the mix: its slots are freed and its tap released. An app is put back on the Mixer unless it has
// gone (`appGone`); an input device is disconnected from the tap.
void RemoveTapEntry(BMediaRoster* roster, AllAudioHandles* handles, size_t tapIndex, bool appGone) {
    AllAudioTapEntry entry = handles->taps[tapIndex];
    handles->taps.erase(handles->taps.begin() + tapIndex);

    // out of the mix first (the callback no longer reads its rings), then the tap is let go
    for (size_t i = 0; i < entry.slots.size(); i++) {
        FreeMixSlot(handles, entry.slots[i].slot);
        std::cout << "[-] Removed source #" << (entry.slots[i].slot + 1) << ": \"" << SlotName(entry, entry.slots[i].mode)
            << (appGone ? "\" has stopped" : "\" is no longer connected") << std::endl;
    }

    const media_node tapNode = entry.node->Node();
    if (entry.hardware) {
        roster->StopNode(tapNode, 0, true);
        status_t disconnectError = roster->Disconnect(entry.appNode.node, entry.originalAppOutput.source, tapNode.node,
            entry.tapInput.destination);
        if (disconnectError != B_OK)
            std::cerr << "[!] Warning: Could not disconnect the input device (error " << disconnectError << ")." << std::endl;
        roster->ReleaseNode(tapNode);
        roster->ReleaseNode(entry.appNode);
        snooze(150000);
    } else if (appGone) {
        roster->StopNode(tapNode, 0, true);
        // (no Disconnect: the app is gone, and asking the Media Kit to disconnect a dead node only fills the log with errors)
        roster->ReleaseNode(tapNode);
        // the reference that HijackAppIntoTap took on the app's node: without letting it go the dead node would stay listed
        roster->ReleaseNode(entry.appNode);
        snooze(150000); // the tap's thread is gone by then, and with it any write into the rings
    } else {
        roster->StopNode(entry.appNode, 0, true);
        roster->StopNode(tapNode, 0, true);
        snooze(50000);
        RestoreHijackedApp(roster, entry.node, entry.appNode, entry.originalAppOutput); // releases both nodes
    }
    FinishEntry(entry);
}

static int FindEntry(AllAudioHandles* handles, int32 nodeId, int outputIndex, bool hardwareOnly) {
    for (size_t i = 0; i < handles->taps.size(); i++) {
        const AllAudioTapEntry& e = handles->taps[i];
        if (e.appNode.node != nodeId)
            continue;
        if (hardwareOnly && !e.hardware)
            continue;
        if (e.hardware && e.outputIndex != outputIndex)
            continue;
        return (int)i;
    }
    return -1;
}

// ---- the input hub, as the engine runs it ----

struct InputHubState {
    InputHubNode* node = nullptr;
    media_node_id device = -1;          // the hardware node whose input it shares
    int outputIndex = 0;
    media_node previousDefault;         // the system's default audio input before the hub took its place
    bool defaultChanged = false;
    struct Moved {
        media_destination destination;
        media_node_id consumer = -1;
    };
    std::vector<Moved> moved;           // programs that were connected to the hardware when the hub came on
};
static InputHubState g_hub;
static std::map<media_node_id, int> g_hubModes;   // by program: 0 stereo, 1 left, 2 right

static void HubForward(void* cookie, const void* data, size_t size, bigtime_t startTime) {
    static_cast<InputHubNode*>(cookie)->Feed(data, size, startTime);
}

static int FindEntry(AllAudioHandles* handles, int32 nodeId, int outputIndex, bool hardwareOnly);

// If hrecord ended without putting the system's default input back (it was killed), the default is a node that is gone, and no
// program can get an input. Put the hardware back.
static void HubRecoverDefault(BMediaRoster* roster) {
    media_node current;
    if (roster->GetAudioInput(&current) == B_OK) {
        live_node_info info;
        if (roster->GetLiveNodeInfo(current, &info) == B_OK)
            return;
    }
    live_node_info infos[32];
    int32 count = 32;
    if (roster->GetLiveNodes(infos, &count, nullptr, nullptr, nullptr, B_BUFFER_PRODUCER | B_PHYSICAL_INPUT) != B_OK)
        return;
    for (int32 i = 0; i < count; i++) {
        if (strncmp(infos[i].name, "hrecord ", 8) == 0)
            continue;
        if (roster->SetAudioInput(infos[i].node) == B_OK) {
            std::cout << "[i] The system's audio input had been left on a node that is gone; it is set back to \""
                << infos[i].name << "\"." << std::endl;
            return;
        }
    }
}

static void HubEnable(BMediaRoster* roster, AllAudioHandles* handles) {
    if (g_hub.node != nullptr)
        return;
    media_node device;
    if (roster->GetAudioInput(&device) != B_OK) {
        std::cerr << "[-] Error: There is no audio input to share." << std::endl;
        return;
    }
    // the programs that use the input now are moved to the hub, so the hardware's one output is free for hrecord
    std::vector<InputHubState::Moved> moved;
    media_output outputs[16];
    int32 count = 0;
    if (roster->GetConnectedOutputsFor(device, outputs, 16, &count) == B_OK) {
        for (int32 i = 0; i < count; i++) {
            media_node_id consumer = roster->NodeIDFor(outputs[i].destination.port);
            if (consumer < 0)
                continue; // a stale connection of the Media Server's
            roster->Disconnect(device.node, outputs[i].source, consumer, outputs[i].destination);
            InputHubState::Moved m;
            m.destination = outputs[i].destination;
            m.consumer = consumer;
            moved.push_back(m);
        }
    }
    if (!moved.empty())
        snooze(100000);

    if (!AddHardwareInput(roster, handles, device.node, 0, false, false, false, true)) {
        // put the programs back where they were
        for (size_t i = 0; i < moved.size() && i < 1; i++) {
            media_output freeOutput;
            int32 freeCount = 0;
            if (roster->GetFreeOutputsFor(device, &freeOutput, 1, &freeCount, B_MEDIA_RAW_AUDIO) == B_OK && freeCount > 0) {
                media_format format = freeOutput.format;
                media_output newOutput;
                media_input newInput;
                roster->Connect(freeOutput.source, moved[i].destination, &format, &newOutput, &newInput);
            }
        }
        return;
    }
    const int index = FindEntry(handles, device.node, 0, true);
    if (index < 0)
        return;
    AllAudioTapEntry& entry = handles->taps[index];

    InputHubNode* hub = new InputHubNode(entry.deviceFormat);
    if (roster->RegisterNode(hub) != B_OK) {
        std::cerr << "[-] Error: Could not register the input hub." << std::endl;
        delete hub;
        return;
    }
    roster->StartNode(hub->Node(), 0);
    entry.node->SetForward(HubForward, hub);
    g_hub.node = hub;
    g_hub.device = device.node;
    g_hub.outputIndex = 0;
    g_hub.moved = moved;

    for (size_t i = 0; i < moved.size(); i++) {
        media_output hubOutput;
        int32 freeCount = 0;
        if (roster->GetFreeOutputsFor(hub->Node(), &hubOutput, 1, &freeCount, B_MEDIA_RAW_AUDIO) != B_OK || freeCount < 1)
            continue;
        media_format format = hubOutput.format;
        media_output newOutput;
        media_input newInput;
        status_t error = roster->Connect(hubOutput.source, moved[i].destination, &format, &newOutput, &newInput);
        if (error != B_OK)
            std::cerr << "[!] Warning: A program could not be moved to the input hub (error " << error << ")." << std::endl;
    }

    if (roster->GetAudioInput(&g_hub.previousDefault) == B_OK && g_hub.previousDefault.node != hub->Node().node
            && roster->SetAudioInput(hub->Node()) == B_OK)
        g_hub.defaultChanged = true;
    std::cout << "[+] Input hub on: programs that use the audio input connect to hrecord, which shares it ("
        << moved.size() << " moved)." << std::endl;
}

static void HubDisable(BMediaRoster* roster, AllAudioHandles* handles) {
    if (g_hub.node == nullptr)
        return;
    if (g_hub.defaultChanged) {
        roster->SetAudioInput(g_hub.previousDefault);
        g_hub.defaultChanged = false;
    }
    // the programs that were fed by the hub: the first one goes back to the hardware (it has one output only)
    std::vector<InputHubNode::Connection> connected = g_hub.node->Snapshot();
    std::vector<media_destination> destinations;
    for (size_t i = 0; i < connected.size(); i++) {
        media_node_id consumer = roster->NodeIDFor(connected[i].destination.port);
        if (consumer >= 0) {
            roster->Disconnect(g_hub.node->Node().node, connected[i].source, consumer, connected[i].destination);
            destinations.push_back(connected[i].destination);
        }
    }
    const int index = FindEntry(handles, g_hub.device, g_hub.outputIndex, true);
    if (index >= 0) {
        handles->taps[index].node->SetForward(nullptr, nullptr);
        if (handles->taps[index].slots.empty())
            RemoveTapEntry(roster, handles, (size_t)index, false);
    }
    media_node hardware;
    if (!destinations.empty() && roster->GetNodeFor(g_hub.device, &hardware) == B_OK) {
        media_output freeOutput;
        int32 freeCount = 0;
        if (roster->GetFreeOutputsFor(hardware, &freeOutput, 1, &freeCount, B_MEDIA_RAW_AUDIO) == B_OK && freeCount > 0) {
            media_format format = freeOutput.format;
            media_output newOutput;
            media_input newInput;
            roster->Connect(freeOutput.source, destinations[0], &format, &newOutput, &newInput);
        } else
            std::cout << "[i] The audio input is still used by hrecord's mix, so the programs that used it have no input now." << std::endl;
        roster->ReleaseNode(hardware);
    }
    roster->ReleaseNode(g_hub.node->Node());
    g_hub.node = nullptr;
    g_hub.device = -1;
    g_hub.moved.clear();
    std::cout << "[+] Input hub off." << std::endl;
}

// Programs that are gone free their output (`full`), and each program gets the channel it was set to. Runs often, so a program
// that has just connected is switched to its channel within a few milliseconds: only the programs not looked up yet cost a call.
static void HubMaintain(BMediaRoster* roster, bool full) {
    if (g_hub.node == nullptr)
        return;
    std::vector<InputHubNode::Connection> connected = g_hub.node->Snapshot();
    for (size_t i = 0; i < connected.size(); i++) {
        if (full) {
            port_info portInfo;
            if (get_port_info(connected[i].destination.port, &portInfo) != B_OK) {
                g_hub.node->DropDestination(connected[i].destination);
                continue;
            }
        }
        media_node_id consumer = connected[i].consumer;
        if (consumer < 0)
            consumer = roster->NodeIDFor(connected[i].destination.port);
        std::map<media_node_id, int>::iterator found = g_hubModes.find(consumer);
        const int mode = found != g_hubModes.end() ? found->second : 0;
        if (consumer != connected[i].consumer || mode != connected[i].mode)
            g_hub.node->SetModeOfDestination(connected[i].destination, mode, consumer);
    }
}

void EngineHub(bool on) {
    QueueEngineTask([=](BMediaRoster* roster, AllAudioHandles* handles) {
        if (on)
            HubEnable(roster, handles);
        else
            HubDisable(roster, handles);
    });
}

void EngineHubMode(int consumerNode, int mode) {
    QueueEngineTask([=](BMediaRoster* roster, AllAudioHandles*) {
        g_hubModes[consumerNode] = mode;
        HubMaintain(roster, true);
    });
}

// The mix hub's node; made and removed on the engine thread.
static InputHubNode* g_mixHubNode = nullptr;

static void MixHubDisable(BMediaRoster* roster) {
    if (g_mixHubNode == nullptr)
        return;
    g_mixHub.store(nullptr);
    snooze(100000); // a callback that is feeding it
    std::vector<InputHubNode::Connection> connected = g_mixHubNode->Snapshot();
    for (size_t i = 0; i < connected.size(); i++) {
        media_node_id consumer = roster->NodeIDFor(connected[i].destination.port);
        if (consumer >= 0)
            roster->Disconnect(g_mixHubNode->Node().node, connected[i].source, consumer, connected[i].destination);
    }
    roster->ReleaseNode(g_mixHubNode->Node());
    g_mixHubNode = nullptr;
    std::cout << "[+] Mix input off." << std::endl;
}

static void MixHubEnable(BMediaRoster* roster) {
    if (g_mixHubNode != nullptr)
        return;
    InputHubNode* hub = new InputHubNode(MixBusFormat(), "hrecord Mix", false);
    if (roster->RegisterNode(hub) != B_OK) {
        std::cerr << "[-] Error: Could not register the mix input." << std::endl;
        delete hub;
        return;
    }
    roster->StartNode(hub->Node(), 0);
    g_mixHubNode = hub;
    g_mixHub.store(hub);
    std::cout << "[+] Mix input on: programs that record can take what is heard (\"hrecord Mix\")." << std::endl;
}

void EngineMixHub(bool on) {
    QueueEngineTask([=](BMediaRoster* roster, AllAudioHandles*) {
        if (on)
            MixHubEnable(roster);
        else
            MixHubDisable(roster);
    });
}

// What the control channel's "route", "hwin" and "attach" ask for (they run on the watcher thread, see RunEngineTasks).
void EngineRoute(int nodeId, bool stereo, bool left, bool right) {
    QueueEngineTask([=](BMediaRoster* roster, AllAudioHandles* handles) {
        int index = FindEntry(handles, nodeId, 0, false);
        if (index < 0)
            return;
        if (!stereo && !left && !right) {
            if (!handles->taps[index].hardware)
                g_detachedNodes.insert(nodeId);
            RemoveTapEntry(roster, handles, (size_t)index, false);
        } else
            ApplySlots(handles, handles->taps[index], stereo, left, right);
    });
}

void EngineHardwareInput(int nodeId, int outputIndex, bool stereo, bool left, bool right) {
    QueueEngineTask([=](BMediaRoster* roster, AllAudioHandles* handles) {
        int index = FindEntry(handles, nodeId, outputIndex, true);
        if (index >= 0) {
            if (!stereo && !left && !right && g_hub.node != nullptr && g_hub.device == nodeId)
                ApplySlots(handles, handles->taps[index], false, false, false); // the hub still uses the tap
            else if (!stereo && !left && !right)
                RemoveTapEntry(roster, handles, (size_t)index, false);
            else
                ApplySlots(handles, handles->taps[index], stereo, left, right);
        } else if (stereo || left || right)
            AddHardwareInput(roster, handles, nodeId, outputIndex, stereo, left, right);
    });
}

void EngineAttach(int nodeId) {
    QueueEngineTask([=](BMediaRoster*, AllAudioHandles*) {
        g_detachedNodes.erase(nodeId);
        g_watcherAttempts.clear();
    });
}

// Runs for the whole --allaudio session: sources that start playing after the recording began are tapped and join the mix, and
// those whose app has quit are taken out of it. (An app that stays open but has finished playing keeps its strip, silent, until
// it quits: nothing tells hrecord that its sound player has gone while the app lives.)
void SourceWatcherLoop(BMediaRoster* roster, AllAudioHandles* handles) {
    media_node mixerNode;
    if (roster->GetAudioMixer(&mixerNode) != B_OK)
        return;
    const team_id ourTeam = getpid();
    int tick = 0;

    while (!handles->watcherStop.load()) {
        snooze(10000);
        RunEngineTasks(roster, handles);
        HubMaintain(roster, false);
        if (++tick < 40)
            continue;
        tick = 0;

        HubMaintain(roster, true);

        // sources whose app has gone: the port of its node is gone with it
        for (size_t i = 0; i < handles->taps.size();) {
            port_info portInfo;
            if (!handles->taps[i].hardware && get_port_info(handles->taps[i].appNode.port, &portInfo) != B_OK)
                RemoveTapEntry(roster, handles, i, true);
            else
                i++;
        }

        // sources that have started: they show up as connected inputs of the Mixer (ours is hrecord's own playback)
        const int32 kMaxInputs = kMeterMaxSources + 8;
        media_input inputs[kMaxInputs];
        int32 count = 0;
        if (roster->GetConnectedInputsFor(mixerNode, inputs, kMaxInputs, &count) != B_OK)
            continue;
        for (int32 i = 0; i < count && !handles->watcherStop.load(); i++) {
            const std::tuple<int32, int32, int32> key(inputs[i].source.port, inputs[i].source.id, inputs[i].destination.id);
            if (g_watcherAttempts[key] >= kMaxTapAttempts)
                continue;
            port_info portInfo;
            if (get_port_info(inputs[i].source.port, &portInfo) != B_OK) {
                g_watcherAttempts[key] = kMaxTapAttempts; // a stale entry of the Mixer's, left by an app that is gone
                continue;
            }
            if (portInfo.team == ourTeam)
                continue;
            if (g_detachedNodes.count(roster->NodeIDFor(inputs[i].source.port)))
                continue; // taken off the mix on request
            if (!AddTapForInput(roster, handles, inputs[i], true)) {
                if (++g_watcherAttempts[key] >= kMaxTapAttempts)
                    std::cerr << "[!] Warning: giving up on a source that could not be connected to." << std::endl;
            }
        }
    }
    roster->ReleaseNode(mixerNode);
}

bool SetupAllAudioTaps(BMediaRoster* roster, AllAudioHandles* handles,
        media_raw_audio_format* outFormat, bool allowEmpty) {
    g_allAudioSetupStartTime = system_time();
    media_node mixerNode;
    if (roster->GetAudioMixer(&mixerNode) != B_OK) {
        std::cerr << "[-] Error: Could not reach the System Mixer." << std::endl;
        return false;
    }

    const int32 kMaxSources = 32;
    media_input mixerInputs[kMaxSources];
    int32 inCount = 0;
    bool haveInputs = roster->GetConnectedInputsFor(mixerNode, mixerInputs, kMaxSources, &inCount)
        == B_OK && inCount >= 1;
    roster->ReleaseNode(mixerNode); // not needed past this point
    if (!haveInputs) {
        inCount = 0;
        if (!allowEmpty) {
            std::cerr << "[-] Error: Nothing is currently playing into the System Mixer to capture. "
                "Start playback somewhere and try again." << std::endl;
            return false;
        }
    }

    handles->busFormat = MixBusFormat(); // .frame_rate here is just the fallback
    handles->busRateChosen = false;      // chosen by the first source that is tapped
    g_mixMeter.Reset(0);
    g_mixMeter.names.clear();
    handles->mixSources.reserve(kMeterMaxSources);

    for (int32 i = 0; i < inCount; i++)
        AddTapForInput(roster, handles, mixerInputs[i], false);

    if (handles->taps.empty()) {
        if (!allowEmpty) {
            std::cerr << "[-] Error: Could not tap any currently-playing app." << std::endl;
            return false;
        }
        // standby with nothing playing yet: the mix bus keeps its default rate, and sources that start later are resampled to it
        handles->busRateChosen = true;
    }
    media_raw_audio_format busFormat = handles->busFormat;

    // the mix bus: the limiter (lookahead 2 ms, released over 80 ms)
    g_mixLimiter.Init(g_mixBusRate, 2.0f);

    BSoundPlayer* player = new BSoundPlayer(&busFormat, "hrecord Mixed Playback",
        MixedPlaybackCallback, nullptr, &handles->mixSources);
    if (player->InitCheck() != B_OK) {
        std::cerr << "[-] Error: Could not start local mixed audio playback (error "
            << player->InitCheck() << ")." << std::endl;
        delete player;
        // Not active yet, but the taps above are already live -- tear them
        // all back down through the normal path rather than duplicating it.
        handles->active = true;
        TeardownAllAudioTaps(roster, handles);
        return false;
    }
    player->SetHasData(true);
    player->Start();
    if (g_meter) {
        g_meterStop = false;
        g_meterThread = std::thread(MeterReporterLoop);
    }
    std::cout << "[i] BSoundPlayer::Start() returned " << ((system_time() - g_allAudioSetupStartTime) / 1000)
        << "ms after tap setup began." << std::endl;

    handles->player = player;
    handles->active = true;
    *outFormat = busFormat;
    std::cout << "[+] Tapped " << handles->taps.size() << " currently-playing audio source(s)."
        << std::endl;

    // from here on, sources that start or stop are followed
    handles->watcherStop = false;
    handles->watcher = std::thread(SourceWatcherLoop, roster, handles);
    return true;
}

// Stops the shared playback, then disconnects and restores every tapped
// app -- the --allaudio equivalent of TeardownDesktopAudioTap.
void TeardownAllAudioTaps(BMediaRoster* roster, AllAudioHandles* handles) {
    if (!handles->active)
        return;

    // no more sources are added or removed from here on
    if (handles->watcher.joinable()) {
        handles->watcherStop = true;
        handles->watcher.join();
    }
    // the programs that were fed by the input hub get the hardware back, and the system's default input is put back
    HubDisable(roster, handles);
    MixHubDisable(roster);

    for (auto& entry : handles->taps) {
        if (!entry.hardware)
            roster->StopNode(entry.appNode, 0, true);
        if (entry.node)
            roster->StopNode(entry.node->Node(), 0, true);
    }
    snooze(50000);

    if (handles->player) {
        handles->player->Stop();
        delete handles->player;
        handles->player = nullptr;
    }

    if (g_meterThread.joinable()) {
        g_meterStop = true;
        g_meterThread.join();
    }
    PrintMeterSummary();

    for (auto& entry : handles->taps) {
        if (entry.node) {
            if (entry.hardware) {
                roster->Disconnect(entry.appNode.node, entry.originalAppOutput.source, entry.node->Node().node,
                    entry.tapInput.destination);
                roster->ReleaseNode(entry.node->Node());
                roster->ReleaseNode(entry.appNode);
                snooze(100000);
            } else
                RestoreHijackedApp(roster, entry.node, entry.appNode, entry.originalAppOutput);
        }
        FinishEntry(entry);
    }

    handles->taps.clear();
    handles->mixSources.clear();
    handles->active = false;
}

// libcurl write callback -- appends received bytes onto a std::string buffer
// passed in via userp.
static size_t WriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    ((std::string*)userp)->append((char*)contents, size * nmemb);
    return size * nmemb;
}

// A newer version, as the background check found it; written by that thread, read once it has ended.
static char g_newerVersion[32] = "";

// Whether version `other` ("v1.17.5") comes after version `own`; text that is not a version does not.
static bool IsNewerVersion(const char* other, const char* own) {
    int a[3], b[3];
    if (sscanf(other, "v%d.%d.%d", &a[0], &a[1], &a[2]) != 3 || sscanf(own, "v%d.%d.%d", &b[0], &b[1], &b[2]) != 3)
        return false;
    for (int i = 0; i < 3; i++) {
        if (a[i] != b[i])
            return a[i] > b[i];
    }
    return false;
}

// Runs in a background thread: fetches the latest published VERSION file and notes it if it is newer than the one baked
// into this binary. OfferUpdate() tells the user, once the recording is over.
static int32 BackgroundUpdateChecker(void* data) {
    const char* targetUrl = "https://raw.githubusercontent.com/ablyssx74/hrecord/refs/heads/main/VERSION";
    const char* localVersion = HRECORD_VERSION; // from the VERSION file (see the Makefile)

    CURL* curl = curl_easy_init();
    if (!curl)
        return 0;

    std::string response;
    curl_easy_setopt(curl, CURLOPT_URL, targetUrl);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "hrecord-update-checker/1.0");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_perform(curl);
    curl_easy_cleanup(curl);

    BString remoteVersion(response.c_str());
    remoteVersion.Trim();

    if (remoteVersion.Length() < (int32)sizeof(g_newerVersion) && IsNewerVersion(remoteVersion.String(), localVersion))
        strlcpy(g_newerVersion, remoteVersion.String(), sizeof(g_newerVersion));

    return 0;
}

// The download window's program, next to this one (a build that is not installed) or among the installed data; run as a copy
// from the cache folder, as the installed one is replaced along with the rest of the package. false: it could not be started.
static bool StartUpdateHelper(const char* newVersion) {
    BString helper;
    const directory_which places[] = { B_USER_DATA_DIRECTORY, B_SYSTEM_DATA_DIRECTORY };
    image_info image;
    int32 cookie = 0;
    while (get_next_image_info(B_CURRENT_TEAM, &cookie, &image) == B_OK) {
        if (image.type != B_APP_IMAGE)
            continue;
        BPath own(image.name), folder;
        if (own.GetParent(&folder) == B_OK && folder.Append("hrecordUpdateHelper") == B_OK && BEntry(folder.Path()).Exists())
            helper = folder.Path();
        break;
    }
    for (directory_which which : places) {
        BPath path;
        if (helper.Length() == 0 && find_directory(which, &path) == B_OK
            && path.Append("hrecord/hrecordUpdateHelper") == B_OK && BEntry(path.Path()).Exists())
            helper = path.Path();
    }
    BPath cache;
    if (helper.Length() == 0 || find_directory(B_USER_CACHE_DIRECTORY, &cache) != B_OK || cache.Append("hrecord") != B_OK
        || create_directory(cache.Path(), 0755) != B_OK || cache.Append("hrecordUpdateHelper") != B_OK
        || helper.FindFirst('\'') >= 0 || strchr(cache.Path(), '\'') != nullptr)
        return false;
    // (an earlier one may still be open: then the copy fails, and that one is the window the user sees)
    BString copy("cp -a '");
    copy << helper << "' '" << cache.Path() << "' 2>/dev/null";
    system(copy.String());
    if (!BEntry(cache.Path()).Exists())
        return false;
    const pid_t child = fork();
    if (child < 0)
        return false;
    if (child == 0) {
        // on its own: it outlives hrecord, and holds none of the pipes the mixer reads
        setsid();
        const int nothing = open("/dev/null", O_RDWR);
        for (int fd = 0; fd < 3; fd++)
            dup2(nothing, fd);
        for (int fd = 3; fd < 1024; fd++)
            close(fd);
        execl(cache.Path(), cache.Path(), newVersion, HRECORD_VERSION, (char*)NULL);
        _exit(127);
    }
    return true;
}

// After a recording: the download window for a newer version, or where it cannot be started, a notification. Once a run.
static void OfferUpdate(thread_id check) {
    static bool offered = false;
    if (offered)
        return;
    status_t result;
    // (a recording of a few seconds may end before GitHub has answered: it is waited for a moment)
    if (check >= 0 && wait_for_thread_etc(check, B_RELATIVE_TIMEOUT, 3000000, &result) == B_TIMED_OUT)
        return;
    if (g_newerVersion[0] == '\0')
        return;
    offered = true;
    if (StartUpdateHelper(g_newerVersion))
        return;
    BNotification notification(B_INFORMATION_NOTIFICATION);
    notification.SetGroup("hrecord");
    notification.SetTitle("Update Available");
    BString content;
    content << "A newer version of hrecord is available! (" << g_newerVersion << ")";
    notification.SetContent(content);
    notification.Send();
}

// One recording: the screen and/or the sound to a file (and, with --stream, to a server). Without --standby this is the whole
// program; with it, it runs once for each "record" command, on top of the audio session that RunStandby keeps up.
static AllAudioHandles g_allAudioTap;
static media_raw_audio_format g_standbyNegotiated;

// Where the picture of a recording of one window comes from (--window, "capwindow"): the compositor's buffer for the window
// where app_server hands it out, which has the whole window also while others cover it; the part of the screen the window
// covers everywhere else, with whatever is on top of it. While the window is minimized or on another workspace the last
// picture stays; once it is closed the video is black.
class WindowSource {
public:
    bool Open(int32 token, BRect screenFrame) {
        fToken = token;
        client_window_info* info = get_window_info(token);
        if (info == nullptr)
            return false;
        fName = info->name;
        const BRect outer = WindowOuterRect(*info);
        fStartWidth = outer.IntegerWidth() + 1;
        fStartHeight = outer.IntegerHeight() + 1;
        // room for the window to grow while it is recorded (the compositor's buffer is scaled down into it beyond that)
        fMaxWidth = std::min(8192, std::max((int)screenFrame.IntegerWidth() + 1, fStartWidth) + 128);
        fMaxHeight = std::min(8192, std::max((int)screenFrame.IntegerHeight() + 1, fStartHeight) + 128);
        if (!info->is_mini && fPicture.Read(token, fMaxWidth, fMaxHeight) == B_OK) {
            fServerRead = true;
            fStartWidth = fPicture.Width();
            fStartHeight = fPicture.Height();
        } else
            fServerRead = fPicture.Available();
        free(info);
        return true;
    }

    bool ServerRead() const { return fServerRead; }
    const std::string& Name() const { return fName; }
    int StartWidth() const { return fStartWidth; }
    int StartHeight() const { return fStartHeight; }

    // Where the picture of the last Grab() lies on the screen, "scale" of its pixels to one of the screen's. false: the
    // window is out of sight.
    bool Place(float* _originX, float* _originY, float* _scale) const {
        if (!fVisible)
            return false;
        *_originX = fOrigin.x;
        *_originY = fOrigin.y;
        *_scale = fScale;
        return true;
    }

    // The current picture (BGRA), or NULL when there is none.
    const uint8* Grab(BScreen& screen, BBitmap* screenBitmap, int screenWidth, int screenHeight, int* _width,
            int* _height, int* _bytesPerRow) {
        client_window_info* info = fClosed ? nullptr : get_window_info(fToken);
        if (info == nullptr) {
            if (!fClosed)
                std::cout << "[i] The window being recorded was closed; the video is black from here on." << std::endl;
            fClosed = true;
            return nullptr;
        }
        const bool visible = !info->is_mini && info->show_hide_level <= 0
            && (info->workspaces & (1u << current_workspace())) != 0;
        const BRect outer = WindowOuterRect(*info);
        const client_window_info window = *info;
        free(info);
        fVisible = visible;

        if (fServerRead) {
            // (with no picture yet, a window that is out of sight is asked for the small one app_server keeps of it)
            if (visible || fPicture.Bits() == nullptr)
                fPicture.Read(fToken, fMaxWidth, fMaxHeight);
            fServerRead = fPicture.Available();
            if (fServerRead) {
                *_width = fPicture.Width();
                *_height = fPicture.Height();
                *_bytesPerRow = fPicture.BytesPerRow();
                // where that picture lies on the screen, for the mouse pointer (one that was made smaller to fit is taken
                // to be the window with its border and tab)
                fScale = 1;
                if (*_width >= fMaxWidth || *_height >= fMaxHeight) {
                    fOrigin = outer.LeftTop();
                    fScale = std::min(1.0f, (float)*_width / (outer.IntegerWidth() + 1));
                } else if (visible && g_showCursor && fPicture.Bits() != nullptr) {
                    fOrigin = fPictureOrigin.Get(window, fPicture.Bits(), *_bytesPerRow, *_width, *_height);
                }
                return fPicture.Bits();
            }
        }

        if (visible) {
            BRect rect = outer & BRect(0, 0, screenWidth - 1, screenHeight - 1);
            if (rect.IsValid()) {
                RefreshScreenRegionTiled(rect, screen, screenBitmap, screenWidth, screenHeight);
                fRect = rect;
            }
        }
        // (the screen may have got smaller since the rectangle was taken)
        if (!fRect.IsValid() || fRect.right >= screenWidth || fRect.bottom >= screenHeight)
            return nullptr;
        fOrigin = fRect.LeftTop();
        fScale = 1;
        *_width = fRect.IntegerWidth() + 1;
        *_height = fRect.IntegerHeight() + 1;
        *_bytesPerRow = screenBitmap->BytesPerRow();
        return (const uint8*)screenBitmap->Bits() + (size_t)fRect.top * screenBitmap->BytesPerRow()
            + (size_t)fRect.left * 4;
    }

private:
    int32 fToken = -1;
    std::string fName;
    WindowPicture fPicture;
    bool fServerRead = false;
    bool fClosed = false;
    bool fVisible = false;
    BPoint fOrigin;
    float fScale = 1;
    PictureOrigin fPictureOrigin;
    BRect fRect;
    int fStartWidth = 0, fStartHeight = 0;
    int fMaxWidth = 0, fMaxHeight = 0;
};

// sws_scale() of a captured picture, with the mouse pointer in it while that is wanted. The picture shows the screen from
// (originX, originY) on, "scale" of its pixels to one of the screen, and is left as it was.
static void ScaleCapture(SwsContext* context, const uint8* bits, int bytesPerRow, int width, int height, float originX,
        float originY, float scale, uint8_t* const* dstData, const int* dstLinesize) {
    static CursorOverlay cursor; // (only the capture loop comes here)
    static bool told = false;
    // (a screen that has the pointer in its picture, as reading it without the pointer found, gets none drawn on it)
    if (g_showCursor.load(std::memory_order_relaxed) && !g_pointerEraser.Found())
        cursor.Draw(const_cast<uint8*>(bits), bytesPerRow, width, height, originX, originY, scale);
    if (!told && g_pointerEraser.Found()) {
        told = true;
        std::cout << "[i] On this video driver the mouse pointer is part of the screen's picture: while it is not wanted "
            "it is taken out, and what lies under it is filled in." << std::endl;
    }
    const uint8_t* srcData[] = { bits, nullptr, nullptr, nullptr };
    int srcLinesize[] = { bytesPerRow, 0, 0, 0 };
    sws_scale(context, srcData, srcLinesize, 0, height, dstData, dstLinesize);
    cursor.Restore();
}

static int RunRecording(const RecordingSetup& setup) {
    // (its thread ends with the recording, while the application is still there)
    struct EraserEnds { ~EraserEnds() { g_pointerEraser.Stop(); } } eraserEnds;
    bool audioOnly = setup.audioOnly;
    bool allAudio = setup.allAudio;
    const VideoProfile& profile = *setup.profile;
    bool logFps = setup.logFps;
    g_wantStream = setup.wantStream;
    StreamSettings streamSettings = setup.stream;

    // 4. Query Desktop Size (skipped entirely in --audioonly mode)
    BScreen screen(B_MAIN_SCREEN_ID);
    BRect screenFrame;
    int width = 0, height = 0;   // native screen size -- what's actually captured
    int outWidth = 0, outHeight = 0; // encode size -- what the profile scales down to
    const int32 windowToken = audioOnly ? -1 : setup.windowToken; // -1: the whole desktop
    WindowSource windowSource;
    if (!audioOnly) {
        if (!screen.IsValid()) {
            std::cerr << "[-] Error: Failed to initialize Haiku native BScreen handler." << std::endl;
            return -1;
        }
        screenFrame = screen.Frame();
        width = screenFrame.IntegerWidth() + 1;
        height = screenFrame.IntegerHeight() + 1;

        outWidth = width;
        outHeight = height;
        if (windowToken >= 0) {
            if (!windowSource.Open(windowToken, screenFrame)) {
                std::cerr << "[-] Error: The window to record is not open any more." << std::endl;
                return -1;
            }
            outWidth = windowSource.StartWidth();
            outHeight = windowSource.StartHeight();
            std::cout << "[+] Recording the window \"" << windowSource.Name() << "\" (" << outWidth << "x" << outHeight
                << (windowSource.ServerRead() ? ", from the compositor"
                    : ", from the screen: what covers it is recorded too") << ")." << std::endl;
        }
        int longEdge = std::max(outWidth, outHeight);
        if (profile.maxDimension > 0 && longEdge > profile.maxDimension) {
            double scale = (double)profile.maxDimension / longEdge;
            outWidth = (int)(outWidth * scale);
            outHeight = (int)(outHeight * scale);
        }
        // YUV420 needs even dimensions for its chroma subsampling.
        outWidth -= outWidth % 2;
        outHeight -= outHeight % 2;
        if (outWidth < 2) outWidth = 2;
        if (outHeight < 2) outHeight = 2;

        // A composited desktop (RenkuOS) gives a BDirectWindow no view of the screen: its own screen observer is used there.
        bool screenObserver = false;
        // (a window read from the compositor needs no view of the screen at all)
        const bool screenNeeded = windowToken < 0 || !windowSource.ServerRead();
        if (screenNeeded && (g_directTiledCapture || g_directRawCapture))
            screenObserver = SetupScreenObserver(width, height);
        if (screenNeeded && (g_directTiledCapture || g_directRawCapture) && !screenObserver) {
            SetupDirectCapture();
        }
    }

    // 5. Build FFmpeg Container and Muxing Pipeline
    //    --audioonly  -> standalone Ogg/Vorbis file (no legal baggage: open,
    //                    royalty-free codec and container)
    //    default      -> Matroska file carrying MJPEG video plus, when the
    //                    desktop-audio tap could be set up, a Vorbis audio
    //                    track alongside it
    //    Each run's filename carries its own start-time timestamp
    //    (hrecord_capture_YYYYMMDD_HHMMSS.ext) so starting a new recording
    //    never silently overwrites whatever an earlier run left behind.
    time_t nowTime = time(nullptr);
    struct tm nowTm;
    localtime_r(&nowTime, &nowTm);
    char timestamp[32];
    strftime(timestamp, sizeof(timestamp), "%Y%m%d_%H%M%S", &nowTm);
    std::string output_filename_str = std::string("/boot/home/hrecord_capture_") + timestamp
        + (audioOnly ? ".ogg" : ".mkv");
    const char* output_filename = output_filename_str.c_str();

    AVFormatContext* fmtCtx = nullptr;
    const char* muxerName = audioOnly ? "ogg" : nullptr;
    if (avformat_alloc_output_context2(&fmtCtx, nullptr, muxerName, output_filename) < 0) {
        std::cerr << "[-] Error: Failed to allocate FFmpeg output context." << std::endl;
        return -1;
    }

    // The live stream (--stream): needs the screen, since the video is what the services want. It is opened before the audio is
    // set up, so that a failure here (a wrong address, a server that refuses) ends hrecord before anything else is running.
    if (g_wantStream) {
        std::string streamError;
        if (audioOnly) {
            std::cerr << "[-] Error: --stream needs the screen as well; leave out --audioonly." << std::endl;
            return -1;
        }
        if (!StreamStart(streamSettings, outWidth, outHeight, profile.fps, true, &streamError)) {
            std::cerr << "[-] Error: Could not start the stream: " << streamError << std::endl;
            return -1;
        }
        std::cout << "[+] Streaming to " << streamSettings.url.substr(0, streamSettings.url.find('/', 8))
            << "/... (" << streamSettings.videoKbps << " kbps video, " << streamSettings.audioKbps
            << " kbps audio, x264 " << streamSettings.preset << ")" << std::endl;
    }

    // 5a. Hijack one currently-playing app's connection to the System Mixer
    // (or, with --allaudio, every currently-playing app at once -- see
    // SetupAllAudioTaps), then set up the Vorbis encoder using whatever
    // format that negotiated. If any step fails, whatever was tapped is torn
    // back down immediately so no hijacked app is ever left mid-rewire.
    BMediaRoster* mediaRoster = BMediaRoster::Roster();
    AudioTapHandles audioTap;
    AllAudioHandles& allAudioTap = g_allAudioTap;
    std::thread mixEncoderThread;
    bool audioConnected = false;
    // an early return below must not leave the encode thread joinable (that ends the program)
    struct JoinMixEncoder {
        std::thread& thread;
        ~JoinMixEncoder() {
            if (thread.joinable()) {
                g_running = false;
                thread.join();
            }
        }
    } joinMixEncoder{mixEncoderThread};

    if (mediaRoster == nullptr) {
        std::cerr << "[!] Warning: Could not reach the media_server; recording without audio."
            << std::endl;
    } else if (allAudio) {
        // (in --standby the sources are tapped already, and stay tapped)
        media_raw_audio_format negotiated = g_standbyNegotiated;
        if (g_standbySession || SetupAllAudioTaps(mediaRoster, &allAudioTap, &negotiated, false)) {
            if (SetupAudioEncoder(fmtCtx, negotiated, &g_audioEnc)) {
                audioConnected = true;
                // Two seconds, matching the per-tap mix ring sizing
                // rationale (SetupAllAudioTaps) -- slack for the encode
                // worker's own scheduling, not a real-time deadline.
                size_t queueCapacity =
                    (size_t)(kMixBusChannels * sizeof(float) * negotiated.frame_rate * 2.0);
                g_mixEncodeQueue.Init(queueCapacity);
                if (g_standbySession)
                    g_running = true; // from here on the mix callback writes into the queue
                mixEncoderThread = std::thread(MixEncodeWorkerLoop, &g_mixEncodeQueue,
                    &g_audioEnc, negotiated);
            } else {
                std::cerr << "[-] Error: Audio sources tapped, but the Vorbis encoder failed to "
                    "start; recording without audio." << std::endl;
                if (!g_standbySession)
                    TeardownAllAudioTaps(mediaRoster, &allAudioTap);
            }
        } else {
            std::cerr << "[!] Warning: Could not set up desktop-audio capture; recording without "
                "audio." << std::endl;
        }
    } else {
        media_raw_audio_format negotiated;
        if (SetupDesktopAudioTap(mediaRoster, &audioTap, &negotiated)) {
            audioTap.node->SetEncoder(&g_audioEnc);
            if (SetupAudioEncoder(fmtCtx, negotiated, &g_audioEnc)) {
                audioConnected = true;
            } else {
                std::cerr << "[-] Error: Desktop-audio tap connected, but the Vorbis encoder "
                    "failed to start; recording without audio." << std::endl;
                TeardownDesktopAudioTap(mediaRoster, &audioTap);
            }
        } else {
            std::cerr << "[!] Warning: Could not set up desktop-audio capture; recording without "
                "audio." << std::endl;
        }
    }

    if (!audioConnected && audioOnly) {
        std::cerr << "[-] Error: --audioonly requires desktop-audio capture, which could not be "
            "set up right now." << std::endl;
        avformat_free_context(fmtCtx);
        StreamStop();
        return -1;
    }

    // 6. Video encoder setup (skipped in --audioonly mode)
    AVStream* videoStream = nullptr;
    AVCodecContext* videoCodecCtx = nullptr;
    AVFrame* encodingFrame = nullptr;
    BBitmap* screenBitmap = nullptr;
    struct SwsContext* swsCtx = nullptr;

    // --experimental-screen-capture: which windows (by token + frame) were
    // captured last frame, and whether the cached background portion of
    // screenBitmap needs a full-screen re-read this frame (see the main
    // loop below and RefreshScreenRegion's own comment above). No separate
    // SwsContext here -- the experimental path shares the same swsCtx the
    // default path uses, since both now do exactly one full-frame convert
    // per frame.
    std::vector<TrackedWindowRect> lastTrackedWindows;
    bool backgroundNeedsRebuild = true;

    // --screen-capture-rcserver-method: round-robin cursor into the tile
    // grid (see kRcserverTileSize/g_screenCaptureRcserverMethod's own
    // comment above), and whether the very first frame still needs its
    // one-time full-screen seed read before tile-level memcmp diffing
    // against RefreshScreenTileIfChanged has anything valid to compare
    // against.
    int rcserverNextTile = 0;
    bool rcserverNeedsSeed = true;

    // Adaptive burst multiplier for the tile round-robin, addressing a
    // real-world-confirmed gap: a plain fixed-rate round-robin only
    // refreshes each tile once per cycle, so a *moving* window's old and
    // new positions both sit half-stale mid-drag -- visible as the frame
    // breaking into fragments right where a window is actively being
    // dragged around, not just at its final rest position. Ramped up
    // while recent tiles are showing a lot of churn (active
    // dragging/resizing/scrolling), decayed back down once things go
    // quiet again, so the steady-state low CPU cost stays exactly what it
    // was -- see the main loop's own comment for the full mechanism.
    int rcserverBurstMultiplier = 1;

    // High-churn fallback: real-world testing with a full-screen animated
    // visualizer (projectM) showed the round-robin -- even maxed out on
    // its own burst multiplier -- struggling to keep up, because tiling
    // only pays off when *most* tiles are skippable. When almost
    // everything on screen is changing at once, hundreds of small
    // GetBitmap() calls (each with app_server's own fixed per-call
    // overhead) cost more in aggregate than one plain full-screen
    // ReadBitmap() covering the same area, and the capture loop can fall
    // behind its own per-frame budget trying anyway. When a tile-scan
    // pass finds churn this severe, the next several frames use a plain
    // full-screen read instead -- identical in cost to the default
    // path -- for a fixed cooldown window before trying granular tiling
    // again. >0 while that cooldown is in effect.
    int rcserverFallbackFramesRemaining = 0;

    if (!audioOnly) {
        const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
        if (!codec) {
            std::cerr << "[-] Error: MJPEG Encoder subsystem not found." << std::endl;
            StreamStop();
            return -1;
        }

        videoStream = avformat_new_stream(fmtCtx, codec);
        if (!videoStream) {
            std::cerr << "[-] Error: Failed to create output video stream." << std::endl;
            StreamStop();
            return -1;
        }

        videoCodecCtx = avcodec_alloc_context3(codec);
        videoCodecCtx->width = outWidth;
        videoCodecCtx->height = outHeight;

        // Set time_base to microseconds for precision real-world timing matching
        videoCodecCtx->time_base = {1, 1000000};
        videoCodecCtx->framerate = {profile.fps, 1};
        videoCodecCtx->pix_fmt = AV_PIX_FMT_YUVJ420P;

        // Constant-quantizer JPEG quality, tuned per profile (see kVideoProfiles).
        videoCodecCtx->flags |= AV_CODEC_FLAG_QSCALE;
        videoCodecCtx->global_quality = FF_QP2LAMBDA * profile.jpegQScale;

        // MJPEG is intra-only, so slice threading parallelizes cleanly across
        // cores instead of the single-threaded encode this used to be -- a
        // second lever (independent of the profile) against a saturated core
        // making the rest of the system feel sluggish while recording.
        videoCodecCtx->thread_type = FF_THREAD_SLICE;
        videoCodecCtx->thread_count = 0; // let FFmpeg pick based on available cores

        if (avcodec_open2(videoCodecCtx, codec, nullptr) < 0) {
            std::cerr << "[-] Error: Cannot open video encoder." << std::endl;
            StreamStop();
            return -1;
        }

        if (avcodec_parameters_from_context(videoStream->codecpar, videoCodecCtx) < 0) {
            std::cerr << "[-] Error: Failed to transfer codec parameters." << std::endl;
            StreamStop();
            return -1;
        }
    }

    if (!(fmtCtx->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&fmtCtx->pb, output_filename, AVIO_FLAG_WRITE) < 0) {
            std::cerr << "[-] Error: Failed to open output capture file." << std::endl;
            StreamStop();
            return -1;
        }
    }

    if (avformat_write_header(fmtCtx, nullptr) < 0) {
        std::cerr << "[-] Error: Failed writing file container headers." << std::endl;
        StreamStop();
        return -1;
    }


    // 6b. Setup Video Framing Allocations (skipped in --audioonly mode)
    if (!audioOnly) {
        encodingFrame = av_frame_alloc();
        encodingFrame->format = videoCodecCtx->pix_fmt;
        encodingFrame->width = outWidth;
        encodingFrame->height = outHeight;
        if (av_image_alloc(encodingFrame->data, encodingFrame->linesize, outWidth, outHeight,
                videoCodecCtx->pix_fmt, 32) < 0) {
            std::cerr << "[-] Error: Could not allocate raw video image buffers." << std::endl;
            StreamStop();
            return -1;
        }

        // Allocate the capture bitmap once and reuse it every frame via
        // ReadBitmap() below, instead of calling GetBitmap() per frame.
        // GetBitmap() allocates a brand-new BBitmap (and the shared memory
        // area app_server backs it with) on every single call -- that
        // alloc/IPC round trip at full native resolution, every frame
        // regardless of the chosen profile, turned out to be the actual
        // bottleneck causing the sluggishness/mouse lag: the profiles only
        // ever changed downstream scaling/encoding cost, never this. A
        // single long-lived bitmap that app_server just refills in place
        // removes that per-frame allocation entirely.
        screenBitmap = new BBitmap(screenFrame, screen.ColorSpace());
        if (screenBitmap->InitCheck() != B_OK) {
            std::cerr << "[-] Error: Could not allocate the screen capture bitmap." << std::endl;
            StreamStop();
            return -1;
        }
    }

    if (audioOnly) {
        std::cout << "[+] Desktop Audio Recording Started!" << std::endl;
    } else if (audioConnected) {
        std::cout << "[+] Screen + Desktop Audio Recording Started!" << std::endl;
    } else {
        std::cout << "[+] Screen Recording Started!" << std::endl;
    }

    // Track recording epoch base start time in microseconds
    bigtime_t recordingStartTime = system_time();
    AVPacket* pkt = av_packet_alloc();

    static bool updateCheckStarted = false;
    static thread_id updateCheckThread = -1;
    {
        if (!updateCheckStarted) {
            updateCheckStarted = true;
            updateCheckThread = spawn_thread(BackgroundUpdateChecker,
                "hrecord_update_checker", B_LOW_PRIORITY, nullptr);
            if (updateCheckThread >= 0)
                resume_thread(updateCheckThread);
        }
    }


    // 7. Main Core Recording Loop
    if (audioOnly) {
        // Nothing to poll here - the tap node's own control thread drives
        // BufferReceived() as buffers arrive. Just idle until asked to stop.
        while (g_running) {
            snooze(200000);
        }
    } else {
        int frameDelay = 1000000 / profile.fps; // microseconds per frame at this profile's fps

        // The size of the video is fixed when the recording begins. If the desktop changes its resolution meanwhile, the capture
        // bitmap is made again for the new size and the picture is scaled to fit inside the video (with black bars where the
        // proportions differ): dst* is where in the video frame the screen goes (all of it, until the size changes).
        int dstW = outWidth, dstH = outHeight;
        uint8_t* dstData[4] = { encodingFrame->data[0], encodingFrame->data[1], encodingFrame->data[2], encodingFrame->data[3] };
        bigtime_t lastResolutionCheck = system_time();
        int windowFitWidth = 0, windowFitHeight = 0; // the size of the window's picture that its place in the video is for
        int windowDstW = 0, windowDstH = 0;
        uint8_t* windowDstData[4] = { nullptr, nullptr, nullptr, nullptr };

        // --logfps diagnostics: how many frames actually got written each
        // wall-clock second, versus this profile's own target, plus how many
        // of those took longer than frameDelay to produce (i.e. genuinely
        // fell behind pace rather than just being intentionally throttled by
        // the snooze() below). See the section comment above kVideoProfiles
        // for the report this was added to help diagnose: a mismatch here
        // can look like "smooth" or "choppy" without any CPU usage to show
        // for it, e.g. a slow disk write blocks this loop without costing a
        // CPU cycle. logFpsTotalFrames/logFpsRecordingStart also feed the
        // final summary printed at shutdown (section 8).
        bigtime_t logFpsWindowStart = system_time();
        int logFpsWindowFrames = 0;
        int logFpsWindowLateFrames = 0;
        long long logFpsTotalFrames = 0;
        long long logFpsTotalLateFrames = 0;
        bigtime_t logFpsRecordingStart = system_time();

        // Phase split, so a slow iteration can be pinned on capture
        // (BScreen/app_server IPC) vs. everything after it (sws_scale,
        // avcodec_send_frame/receive_packet, av_interleaved_write_frame --
        // the latter is where a slow disk shows up). captureElapsed is set
        // by whichever capture-mode branch runs, right before its own
        // sws_getCachedContext() call; encodeElapsed is just what's left of
        // the iteration after that.
        bigtime_t logFpsWindowCaptureUs = 0;
        bigtime_t logFpsWindowEncodeUs = 0;
        int logFpsWindowIterations = 0;
        long long logFpsTotalCaptureUs = 0;
        long long logFpsTotalEncodeUs = 0;
        long long logFpsTotalIterations = 0;

        while (g_running) {
            bigtime_t loopIterationStart = system_time();
            if (g_observerActive.load(std::memory_order_relaxed) && !ScreenObserverRead()) {
                // (the screen has another size now, or app_server did not answer: BScreen reads from here on)
                std::cout << "[!] screen observer: a read failed; capturing with BScreen reads from now on." << std::endl;
                StopScreenObserver();
            }
            bool frameWritten = false; // --logfps: set true below in whichever
                                        // capture-mode branch actually sends a
                                        // frame to the encoder this iteration
            bigtime_t captureElapsed = 0; // --logfps: see its declaration above the loop

            // Has the desktop changed its resolution? Looked at a few times a second, and at once when app_server has told the
            // direct window that its buffer changed (the direct pointer is not read until this has been settled).
            uint32_t directGeneration = g_directGeneration.load();
            bool directChanged = directGeneration != g_captureGeneration;
            if (directChanged || loopIterationStart - lastResolutionCheck >= 200000) {
                lastResolutionCheck = loopIterationStart;
                BRect nowFrame = screen.Frame();
                if (nowFrame.IsValid() && (nowFrame.IntegerWidth() != screenFrame.IntegerWidth()
                        || nowFrame.IntegerHeight() != screenFrame.IntegerHeight())) {
                    // The size changed without the direct window being told: its pointer is the one of the old mode.
                    if (!directChanged)
                        g_directCaptureVerified.store(false);

                    BBitmap* newBitmap = new BBitmap(nowFrame, screen.ColorSpace());
                    if (newBitmap->InitCheck() != B_OK) {
                        std::cerr << "[-] The screen changed size and the capture bitmap could not be made again; "
                            "stopping the recording." << std::endl;
                        delete newBitmap;
                        g_running = false;
                        break;
                    }
                    delete screenBitmap;
                    screenBitmap = newBitmap;
                    screenFrame = nowFrame;
                    width = screenFrame.IntegerWidth() + 1;
                    height = screenFrame.IntegerHeight() + 1;

                    // everything that remembered the old screen starts over
                    backgroundNeedsRebuild = true;
                    lastTrackedWindows.clear();
                    rcserverNextTile = 0;
                    rcserverNeedsSeed = true;
                    rcserverFallbackFramesRemaining = 0;
                    g_lastCursorPos = BPoint(-1, -1);
                    windowFitWidth = windowFitHeight = 0;

                    // fit the screen into the (unchanged) size of the video, keeping its proportions
                    double scale = std::min((double)outWidth / width, (double)outHeight / height);
                    dstW = std::max(2, (int)(width * scale) & ~1);
                    dstH = std::max(2, (int)(height * scale) & ~1);
                    int dstX = ((outWidth - dstW) / 2) & ~1;
                    int dstY = ((outHeight - dstH) / 2) & ~1;
                    // black bars (full-range YUV: Y 0, U and V 128), then the scaled picture goes on top of them
                    memset(encodingFrame->data[0], 0, (size_t)encodingFrame->linesize[0] * outHeight);
                    memset(encodingFrame->data[1], 128, (size_t)encodingFrame->linesize[1] * (outHeight / 2));
                    memset(encodingFrame->data[2], 128, (size_t)encodingFrame->linesize[2] * (outHeight / 2));
                    dstData[0] = encodingFrame->data[0] + (size_t)dstY * encodingFrame->linesize[0] + dstX;
                    dstData[1] = encodingFrame->data[1] + (size_t)(dstY / 2) * encodingFrame->linesize[1] + dstX / 2;
                    dstData[2] = encodingFrame->data[2] + (size_t)(dstY / 2) * encodingFrame->linesize[2] + dstX / 2;
                    dstData[3] = nullptr;

                    std::cout << "[+] The screen is now " << width << "x" << height
                        << "; recording continues at " << outWidth << "x" << outHeight << "." << std::endl;
                }
                // the direct geometry that goes with this size is the one published by the call that raised the generation
                g_captureGeneration = directGeneration;
            }

            if (windowToken >= 0) {
                int sourceWidth = 0, sourceHeight = 0, sourceBytesPerRow = 0;
                const uint8* source = windowSource.Grab(screen, screenBitmap, width, height, &sourceWidth, &sourceHeight,
                    &sourceBytesPerRow);
                captureElapsed = system_time() - loopIterationStart; // --logfps

                if (source == nullptr || sourceWidth != windowFitWidth || sourceHeight != windowFitHeight) {
                    // black (full-range YUV: Y 0, U and V 128), then the window goes in the middle, keeping its proportions
                    memset(encodingFrame->data[0], 0, (size_t)encodingFrame->linesize[0] * outHeight);
                    memset(encodingFrame->data[1], 128, (size_t)encodingFrame->linesize[1] * (outHeight / 2));
                    memset(encodingFrame->data[2], 128, (size_t)encodingFrame->linesize[2] * (outHeight / 2));
                    windowFitWidth = windowFitHeight = 0;
                    if (source != nullptr) {
                        windowFitWidth = sourceWidth;
                        windowFitHeight = sourceHeight;
                        double scale = std::min((double)outWidth / sourceWidth, (double)outHeight / sourceHeight);
                        windowDstW = std::max(2, (int)(sourceWidth * scale + 0.5) & ~1);
                        windowDstH = std::max(2, (int)(sourceHeight * scale + 0.5) & ~1);
                        windowDstW = std::min(windowDstW, outWidth);
                        windowDstH = std::min(windowDstH, outHeight);
                        int dstX = ((outWidth - windowDstW) / 2) & ~1;
                        int dstY = ((outHeight - windowDstH) / 2) & ~1;
                        windowDstData[0] = encodingFrame->data[0] + (size_t)dstY * encodingFrame->linesize[0] + dstX;
                        windowDstData[1] = encodingFrame->data[1] + (size_t)(dstY / 2) * encodingFrame->linesize[1] + dstX / 2;
                        windowDstData[2] = encodingFrame->data[2] + (size_t)(dstY / 2) * encodingFrame->linesize[2] + dstX / 2;
                    }
                }
                if (source != nullptr) {
                    swsCtx = sws_getCachedContext(swsCtx, sourceWidth, sourceHeight, AV_PIX_FMT_BGRA,
                        windowDstW, windowDstH, videoCodecCtx->pix_fmt,
                        profile.swsFlags, nullptr, nullptr, nullptr);
                    // (while the window is out of sight its last picture stays, without the pointer)
                    float originX = 0, originY = 0, scale = 1;
                    if (windowSource.Place(&originX, &originY, &scale)) {
                        ScaleCapture(swsCtx, source, sourceBytesPerRow, sourceWidth, sourceHeight, originX, originY,
                            scale, windowDstData, encodingFrame->linesize);
                    } else {
                        const uint8_t* srcData[] = { source, nullptr, nullptr, nullptr };
                        int srcLinesize[] = { sourceBytesPerRow, 0, 0, 0 };
                        sws_scale(swsCtx, srcData, srcLinesize, 0, sourceHeight, windowDstData, encodingFrame->linesize);
                    }
                }

                bigtime_t currentPresentationTime = system_time() - recordingStartTime;
                encodingFrame->pts = currentPresentationTime;

                std::lock_guard<std::mutex> lock(g_muxMutex);
                if (SendVideoFrame(videoCodecCtx, encodingFrame) == 0) {
                    frameWritten = true; // --logfps: see its own declaration above the loop
                    while (avcodec_receive_packet(videoCodecCtx, pkt) == 0) {
                        av_packet_rescale_ts(pkt, videoCodecCtx->time_base, videoStream->time_base);
                        pkt->stream_index = videoStream->index;
                        av_interleaved_write_frame(fmtCtx, pkt);
                        av_packet_unref(pkt);
                    }
                }
            } else if (g_experimentalScreenCapture || g_hybridCapture) {
                std::vector<TrackedWindowRect> currentWindows;
                EnumerateVisibleWindows(&currentWindows);

                if (backgroundNeedsRebuild
                        || WindowLayoutChanged(currentWindows, lastTrackedWindows)) {
                    // Layout changed (or this is the first frame): a
                    // full-screen read straight into screenBitmap, the
                    // same cost the default path always pays -- but only
                    // paid here when the window layout actually changes,
                    // not every single frame. No conversion yet; that
                    // happens once below, after the per-region refreshes.
                    ReadWholeScreen(screen, screenBitmap, &screenFrame, width, height);
                    lastTrackedWindows = currentWindows;
                    backgroundNeedsRebuild = false;
                }

                // Every tracked window's own pixels, unconditionally,
                // every frame -- see the section comment above for why
                // this can never be gated on the layout-changed check
                // above (window content changes for reasons that have
                // nothing to do with a window's own frame). Each call
                // reads only that window's own rectangle directly from
                // app_server and pastes it into screenBitmap -- see
                // RefreshScreenRegion's own comment. Under --hybrid-capture,
                // that same rectangle is instead read through a grid of
                // small, fixed-size tiles (RefreshScreenRegionTiled) --
                // see g_hybridCapture's own comment for why.
                for (const auto& win : currentWindows) {
                    if (g_hybridCapture)
                        RefreshScreenRegionTiled(win.frame, screen, screenBitmap, width, height);
                    else
                        RefreshScreenRegion(win.frame, screen, screenBitmap, width, height);
                }

                // Same reasoning for the mouse cursor: BScreen bakes it
                // into the captured pixels, but it isn't a window, so
                // nothing above ever refreshes it otherwise. See
                // RefreshCursorRegion's own comment for why both its
                // current *and* previous position get refreshed.
                RefreshCursorRegion(screen, screenBitmap, width, height);

                // Exactly one full-frame convert per frame, identical to
                // the default path below -- screenBitmap by this point
                // holds the cached background plus every freshly-pasted
                // window/cursor region, so there's only ever one scale
                // operation with full context everywhere, which is what
                // eliminates the per-region seam artifact by construction.
                captureElapsed = system_time() - loopIterationStart; // --logfps
                {
                    void* pixelBuffer = screenBitmap->Bits();
                    swsCtx = sws_getCachedContext(swsCtx, width, height, AV_PIX_FMT_BGRA,
                        dstW, dstH, videoCodecCtx->pix_fmt,
                        profile.swsFlags, nullptr, nullptr, nullptr);
                    ScaleCapture(swsCtx, (const uint8*)pixelBuffer, (int)screenBitmap->BytesPerRow(), width, height, 0, 0, 1,
                        dstData, encodingFrame->linesize);
                }

                bigtime_t currentPresentationTime = system_time() - recordingStartTime;
                encodingFrame->pts = currentPresentationTime;

                std::lock_guard<std::mutex> lock(g_muxMutex);
                if (SendVideoFrame(videoCodecCtx, encodingFrame) == 0) {
                    frameWritten = true; // --logfps: see its own declaration above the loop
                    while (avcodec_receive_packet(videoCodecCtx, pkt) == 0) {
                        av_packet_rescale_ts(pkt, videoCodecCtx->time_base, videoStream->time_base);
                        pkt->stream_index = videoStream->index;
                        av_interleaved_write_frame(fmtCtx, pkt);
                        av_packet_unref(pkt);
                    }
                }
            } else if (g_screenCaptureRcserverMethod) {
                if (rcserverNeedsSeed) {
                    // One-time full-screen read to give every tile a valid
                    // starting state to diff against -- the same one-time
                    // cost the other two paths also pay on their own first
                    // frame (--experimental-screen-capture's own first
                    // background build; the default path's every frame).
                    ReadWholeScreen(screen, screenBitmap, &screenFrame, width, height);
                    rcserverNeedsSeed = false;
                } else if (rcserverFallbackFramesRemaining > 0) {
                    // See rcserverFallbackFramesRemaining's own comment:
                    // near-everything is changing right now, so one big
                    // read costs less overall than the many small reads
                    // tiling would need to cover the same ground.
                    ReadWholeScreen(screen, screenBitmap, &screenFrame, width, height);
                    rcserverFallbackFramesRemaining--;
                } else {
                    int tilesX = (width + kRcserverTileSize - 1) / kRcserverTileSize;
                    int tilesY = (height + kRcserverTileSize - 1) / kRcserverTileSize;
                    int totalTiles = tilesX * tilesY;
                    if (totalTiles > 0) {
                        // A tiny local helper (capture-by-reference lambda,
                        // not a free function -- it's only ever used right
                        // here) that refreshes one grid cell by (col, row)
                        // and reports whether it actually changed. Shared
                        // between the round-robin loop below and the
                        // neighbor-chase it triggers on a hit.
                        auto refreshCell = [&](int col, int row) -> bool {
                            int tLeft = col * kRcserverTileSize;
                            int tTop = row * kRcserverTileSize;
                            int tRight = std::min(tLeft + kRcserverTileSize, width) - 1;
                            int tBottom = std::min(tTop + kRcserverTileSize, height) - 1;
                            return RefreshScreenTileIfChanged(BRect(tLeft, tTop, tRight, tBottom),
                                screen, screenBitmap, width, height);
                        };

                        // Baseline: cycle the whole grid roughly once per
                        // second, regardless of profile fps -- RCServer's
                        // own round-robin has no fixed frame boundary to
                        // work within, this is this mode's own
                        // approximation of "continuously cycling." The
                        // adaptive burst multiplier (see its own comment
                        // above) scales this up while there's real churn.
                        int baseTilesPerFrame = (totalTiles + profile.fps - 1) / profile.fps;
                        if (baseTilesPerFrame < 1) baseTilesPerFrame = 1;
                        int tilesPerFrame = baseTilesPerFrame * rcserverBurstMultiplier;
                        if (tilesPerFrame > totalTiles) tilesPerFrame = totalTiles;

                        int changedCount = 0;
                        for (int t = 0; t < tilesPerFrame; t++) {
                            int tileIndex = rcserverNextTile % totalTiles;
                            int tileCol = tileIndex % tilesX;
                            int tileRow = tileIndex / tilesX;

                            if (refreshCell(tileCol, tileRow)) {
                                changedCount++;
                                // Spatial contagion: a changed tile is
                                // likely sitting right at the leading or
                                // trailing edge of whatever just moved
                                // (dragging/resizing a window, scrolling),
                                // so its immediate neighbors are probably
                                // mid-transition too. Refresh them right
                                // now instead of waiting for their own turn
                                // in the rotation -- this is what actually
                                // closes the fragment gap along a moving
                                // window's edge, frame to frame, rather
                                // than leaving it to catch up over an
                                // entire cycle.
                                static const int kOffsets[4][2] =
                                    { {1, 0}, {-1, 0}, {0, 1}, {0, -1} };
                                for (auto& off : kOffsets) {
                                    int nCol = tileCol + off[0];
                                    int nRow = tileRow + off[1];
                                    if (nCol < 0 || nCol >= tilesX
                                            || nRow < 0 || nRow >= tilesY)
                                        continue;
                                    refreshCell(nCol, nRow);
                                }
                            }
                            rcserverNextTile = (rcserverNextTile + 1) % totalTiles;
                        }

                        double changedFraction = (double)changedCount / tilesPerFrame;
                        if (changedFraction > kRcserverFallbackChurnThreshold) {
                            // Tiling has stopped paying for itself this
                            // frame -- see rcserverFallbackFramesRemaining's
                            // own comment. Drop straight to a plain
                            // full-screen read for a cooldown window
                            // instead of continuing to ramp the burst
                            // multiplier, which would only mean paying for
                            // even more small reads to cover ground a
                            // single big one already would.
                            rcserverFallbackFramesRemaining = profile.fps;
                            rcserverBurstMultiplier = 1;
                        } else if (changedFraction > kRcserverChurnThreshold) {
                            // Ramp the burst multiplier up while a
                            // meaningful (but not overwhelming) fraction of
                            // this frame's sampled tiles actually changed
                            // (real on-screen motion happening right now),
                            // and let it decay back down a step at a time
                            // once things go quiet -- so the confirmed low
                            // steady-state cost only gets spent while
                            // there's something worth chasing.
                            if (rcserverBurstMultiplier < kRcserverMaxBurstMultiplier)
                                rcserverBurstMultiplier++;
                        } else if (rcserverBurstMultiplier > 1) {
                            rcserverBurstMultiplier--;
                        }
                    }
                }

                // Same reasoning as --experimental-screen-capture: the
                // cursor moves every frame and isn't reported by anything
                // the tile grid can key off, so it needs its own
                // unconditional refresh every frame rather than waiting
                // for its tile to come up in rotation. See
                // RefreshCursorRegion's own comment for why both its
                // current *and* previous position get refreshed.
                RefreshCursorRegion(screen, screenBitmap, width, height);

                // Exactly one full-frame convert per frame, identical in
                // shape to both other capture paths.
                captureElapsed = system_time() - loopIterationStart; // --logfps
                {
                    void* pixelBuffer = screenBitmap->Bits();
                    swsCtx = sws_getCachedContext(swsCtx, width, height, AV_PIX_FMT_BGRA,
                        dstW, dstH, videoCodecCtx->pix_fmt,
                        profile.swsFlags, nullptr, nullptr, nullptr);
                    ScaleCapture(swsCtx, (const uint8*)pixelBuffer, (int)screenBitmap->BytesPerRow(), width, height, 0, 0, 1,
                        dstData, encodingFrame->linesize);
                }

                bigtime_t currentPresentationTime = system_time() - recordingStartTime;
                encodingFrame->pts = currentPresentationTime;

                std::lock_guard<std::mutex> lock(g_muxMutex);
                if (SendVideoFrame(videoCodecCtx, encodingFrame) == 0) {
                    frameWritten = true; // --logfps: see its own declaration above the loop
                    while (avcodec_receive_packet(videoCodecCtx, pkt) == 0) {
                        av_packet_rescale_ts(pkt, videoCodecCtx->time_base, videoStream->time_base);
                        pkt->stream_index = videoStream->index;
                        av_interleaved_write_frame(fmtCtx, pkt);
                        av_packet_unref(pkt);
                    }
                }
            } else if (g_directRawCapture) {
                // --raw-capture's own one-read-per-frame shape, through
                // the verified-safe direct pointer when available -- see
                // g_directRawCapture's own comment for why this, not more
                // tiling, is the next thing worth trying against the
                // window-drag smearing --direct-tiled-capture didn't fix.
                // RefreshScreenRegion's direct-pointer branch (the same one
                // --direct-tiled-capture already exercises per tile) does
                // the whole screen in one pass here, instead of many tiles.
                // Falls back to plain screen.ReadBitmap() -- exactly
                // --raw-capture's own behavior -- when the direct pointer
                // was never verified safe.
                bool captured;
                if (g_directCaptureVerified.load(std::memory_order_acquire)) {
                    RefreshScreenRegion(BRect(0, 0, width - 1, height - 1), screen,
                        screenBitmap, width, height);
                    captured = true;
                } else {
                    captured = ReadWholeScreen(screen, screenBitmap, &screenFrame, width, height) == B_OK;
                }

                // A failed capture just skips encoding for this iteration --
                // same as a failed --raw-capture read below -- rather than
                // falling through to code that assumes a fresh frame.
                if (captured) {
                    void* pixelBuffer = screenBitmap->Bits();
                    captureElapsed = system_time() - loopIterationStart; // --logfps

                    swsCtx = sws_getCachedContext(swsCtx, width, height, AV_PIX_FMT_BGRA,
                        dstW, dstH, videoCodecCtx->pix_fmt,
                        profile.swsFlags, nullptr, nullptr, nullptr);
                    ScaleCapture(swsCtx, (const uint8*)pixelBuffer, (int)screenBitmap->BytesPerRow(), width, height, 0, 0, 1,
                        dstData, encodingFrame->linesize);

                    bigtime_t currentPresentationTime = system_time() - recordingStartTime;
                    encodingFrame->pts = currentPresentationTime;

                    std::lock_guard<std::mutex> lock(g_muxMutex);
                    if (SendVideoFrame(videoCodecCtx, encodingFrame) == 0) {
                        frameWritten = true; // --logfps: see its own declaration above the loop
                        while (avcodec_receive_packet(videoCodecCtx, pkt) == 0) {
                            av_packet_rescale_ts(pkt, videoCodecCtx->time_base, videoStream->time_base);
                            pkt->stream_index = videoStream->index;
                            av_interleaved_write_frame(fmtCtx, pkt);
                            av_packet_unref(pkt);
                        }
                    }
                }
            } else if (g_rawCapture && ReadWholeScreen(screen, screenBitmap, &screenFrame, width, height) == B_OK) {
                // The original default: one plain full-screen read, every
                // frame, no tiling -- see g_rawCapture's own comment for
                // why this is still here as an explicit opt-in.
                void* pixelBuffer = screenBitmap->Bits();
                captureElapsed = system_time() - loopIterationStart; // --logfps

                swsCtx = sws_getCachedContext(swsCtx, width, height, AV_PIX_FMT_BGRA,
                                              dstW, dstH, videoCodecCtx->pix_fmt,
                                              profile.swsFlags, nullptr, nullptr, nullptr);

                ScaleCapture(swsCtx, (const uint8*)pixelBuffer, (int)screenBitmap->BytesPerRow(), width, height, 0, 0, 1,
                    dstData, encodingFrame->linesize);

                // PTS is determined by actual elapsed real-world microseconds
                bigtime_t currentPresentationTime = system_time() - recordingStartTime;
                encodingFrame->pts = currentPresentationTime;

                std::lock_guard<std::mutex> lock(g_muxMutex);
                if (SendVideoFrame(videoCodecCtx, encodingFrame) == 0) {
                    frameWritten = true; // --logfps: see its own declaration above the loop
                    while (avcodec_receive_packet(videoCodecCtx, pkt) == 0) {
                        av_packet_rescale_ts(pkt, videoCodecCtx->time_base, videoStream->time_base);
                        pkt->stream_index = videoStream->index;
                        av_interleaved_write_frame(fmtCtx, pkt);
                        av_packet_unref(pkt);
                    }
                }
            } else if (!g_rawCapture) {
                // Default: the whole screen, every frame, through the same
                // small, fixed-size tile grid --hybrid-capture uses for
                // window regions -- see the design comment above
                // g_rawCapture for why no other state (background cache,
                // window list, round-robin cursor) is needed here at all.
                // The `!g_rawCapture` guard just keeps this from also
                // firing on a real ReadBitmap() failure above when
                // --raw-capture is active -- every other mode's own branch
                // already returned before reaching this point.
                RefreshScreenRegionTiled(BRect(0, 0, width - 1, height - 1), screen,
                    screenBitmap, width, height);
                captureElapsed = system_time() - loopIterationStart; // --logfps

                void* pixelBuffer = screenBitmap->Bits();
                swsCtx = sws_getCachedContext(swsCtx, width, height, AV_PIX_FMT_BGRA,
                    dstW, dstH, videoCodecCtx->pix_fmt,
                    profile.swsFlags, nullptr, nullptr, nullptr);
                ScaleCapture(swsCtx, (const uint8*)pixelBuffer, (int)screenBitmap->BytesPerRow(), width, height, 0, 0, 1,
                    dstData, encodingFrame->linesize);

                bigtime_t currentPresentationTime = system_time() - recordingStartTime;
                encodingFrame->pts = currentPresentationTime;

                std::lock_guard<std::mutex> lock(g_muxMutex);
                if (SendVideoFrame(videoCodecCtx, encodingFrame) == 0) {
                    frameWritten = true; // --logfps: see its own declaration above the loop
                    while (avcodec_receive_packet(videoCodecCtx, pkt) == 0) {
                        av_packet_rescale_ts(pkt, videoCodecCtx->time_base, videoStream->time_base);
                        pkt->stream_index = videoStream->index;
                        av_interleaved_write_frame(fmtCtx, pkt);
                        av_packet_unref(pkt);
                    }
                }
            }

            bigtime_t loopIterationElapsed = system_time() - loopIterationStart;

            if (logFps) {
                if (frameWritten) {
                    logFpsWindowFrames++;
                    logFpsTotalFrames++;
                }
                // ">=" rather than ">": exactly using the whole budget still
                // means there was nothing left to snooze away below, i.e.
                // this iteration was not throttled by choice.
                if (loopIterationElapsed >= frameDelay) {
                    logFpsWindowLateFrames++;
                    logFpsTotalLateFrames++;
                }

                bigtime_t encodeElapsed = loopIterationElapsed - captureElapsed;
                logFpsWindowCaptureUs += captureElapsed;
                logFpsWindowEncodeUs += encodeElapsed;
                logFpsWindowIterations++;
                logFpsTotalCaptureUs += captureElapsed;
                logFpsTotalEncodeUs += encodeElapsed;
                logFpsTotalIterations++;

                bigtime_t logFpsWindowElapsed = system_time() - logFpsWindowStart;
                if (logFpsWindowElapsed >= 1000000) {
                    double actualFps =
                        logFpsWindowFrames * 1000000.0 / logFpsWindowElapsed;
                    std::cout << "[fps] " << logFpsWindowFrames << " frame(s) in "
                        << (logFpsWindowElapsed / 1000000.0) << "s -- " << actualFps
                        << " fps actual vs " << profile.fps << " fps target ("
                        << profile.name << ")";
                    if (logFpsWindowLateFrames > 0) {
                        std::cout << ", " << logFpsWindowLateFrames
                            << " frame(s) over budget (>= "
                            << (frameDelay / 1000.0) << "ms)";
                    }
                    if (logFpsWindowIterations > 0) {
                        std::cout << " -- avg "
                            << (logFpsWindowCaptureUs / 1000.0 / logFpsWindowIterations)
                            << "ms capture / "
                            << (logFpsWindowEncodeUs / 1000.0 / logFpsWindowIterations)
                            << "ms encode+write per frame";
                    }
                    std::cout << std::endl;

                    logFpsWindowStart = system_time();
                    logFpsWindowFrames = 0;
                    logFpsWindowLateFrames = 0;
                    logFpsWindowCaptureUs = 0;
                    logFpsWindowEncodeUs = 0;
                    logFpsWindowIterations = 0;
                }
            }

            if (loopIterationElapsed < frameDelay) {
                snooze(frameDelay - loopIterationElapsed);
            } else {
                snooze(1000);
            }
        }

        if (logFps) {
            bigtime_t totalElapsed = system_time() - logFpsRecordingStart;
            double overallFps = totalElapsed > 0
                ? logFpsTotalFrames * 1000000.0 / totalElapsed : 0.0;
            std::cout << "[fps] Summary: " << logFpsTotalFrames << " frame(s) written over "
                << (totalElapsed / 1000000.0) << "s -- " << overallFps
                << " fps average vs " << profile.fps << " fps target (" << profile.name
                << "), " << logFpsTotalLateFrames << " frame(s) over budget ("
                << (logFpsTotalFrames > 0
                    ? (100.0 * logFpsTotalLateFrames / logFpsTotalFrames) : 0.0)
                << "%)";
            if (logFpsTotalIterations > 0) {
                std::cout << " -- avg "
                    << (logFpsTotalCaptureUs / 1000.0 / logFpsTotalIterations)
                    << "ms capture / "
                    << (logFpsTotalEncodeUs / 1000.0 / logFpsTotalIterations)
                    << "ms encode+write per frame";
            }
            std::cout << "." << std::endl;
        }
    }

    // 8. Stream Finalization & Clean Up
    std::cout << "\n[+] Clean shutdown initiated. Finalizing output file container..." << std::endl;

    StopScreenObserver(); // (the capture loop is over: app_server stops copying the screen into the area)

    if (audioConnected) {
        // Stop the tap(s)/playback and restore the app(s)' direct
        // connection to the Mixer *before* flushing the encoder, so no
        // BufferReceived()/MixedPlaybackCallback call can race the final
        // flush below.
        if (allAudio) {
            if (!g_standbySession)
                TeardownAllAudioTaps(mediaRoster, &allAudioTap);
            // (in --standby the sources stay tapped: the recording stopped, g_running is false, so the mix callback no
            // longer writes into the queue)
            // No more writes into g_mixEncodeQueue past this point (the
            // BSoundPlayer that fed it is already stopped) -- join so the
            // worker's final catch-up pass has definitely happened before
            // DrainAudioFifo's own flush below.
            if (mixEncoderThread.joinable())
                mixEncoderThread.join();
            size_t qOverflow = g_mixEncodeQueue.OverflowBytes();
            size_t qUnderrun = g_mixEncodeQueue.UnderrunBytes();
            if (qOverflow > 0 || qUnderrun > 0) {
                std::cout << "[i] Mix-to-encode queue: " << qOverflow << " bytes dropped, "
                    << qUnderrun << " bytes silence-filled -- the encode worker fell behind or "
                    "ran dry at some point." << std::endl;
            }
        } else {
            TeardownDesktopAudioTap(mediaRoster, &audioTap);
        }

        DrainAudioFifo(&g_audioEnc, true);
        {
            std::lock_guard<std::mutex> lock(g_muxMutex);
            avcodec_send_frame(g_audioEnc.codecCtx, nullptr);
            while (avcodec_receive_packet(g_audioEnc.codecCtx, pkt) == 0) {
                av_packet_rescale_ts(pkt, g_audioEnc.codecCtx->time_base, g_audioEnc.stream->time_base);
                pkt->stream_index = g_audioEnc.stream->index;
                av_interleaved_write_frame(fmtCtx, pkt);
                av_packet_unref(pkt);
            }
        }
        avcodec_free_context(&g_audioEnc.codecCtx);
        swr_free(&g_audioEnc.swr);
        av_audio_fifo_free(g_audioEnc.fifo);
    }

    if (!audioOnly) {
        avcodec_send_frame(videoCodecCtx, nullptr);
        while (avcodec_receive_packet(videoCodecCtx, pkt) == 0) {
            av_packet_rescale_ts(pkt, videoCodecCtx->time_base, videoStream->time_base);
            av_interleaved_write_frame(fmtCtx, pkt);
            av_packet_unref(pkt);
        }

        av_freep(&encodingFrame->data);
        av_frame_free(&encodingFrame);
        avcodec_free_context(&videoCodecCtx);
        if (swsCtx) sws_freeContext(swsCtx);
        delete screenBitmap;
        screenBitmap = nullptr;
    }

    StreamStop();
    av_write_trailer(fmtCtx);
    av_packet_free(&pkt);

    if (!(fmtCtx->oformat->flags & AVFMT_NOFILE)) {
        avio_closep(&fmtCtx->pb);
    }
    avformat_free_context(fmtCtx);

    std::cout << "[+] Output written to '" << output_filename << "' successfully!" << std::endl;

    // (now, so that no window of it is in the recording)
    OfferUpdate(updateCheckThread);

    return 0;
}

// --standby: connect to every audio source and keep them connected; record when asked (see ControlLoop's "record").
static int RunStandby() {
    BMediaRoster* mediaRoster = BMediaRoster::Roster();
    if (mediaRoster == nullptr) {
        std::cerr << "[-] Error: Could not reach the media_server." << std::endl;
        return -1;
    }
    g_standbySession = true;
    g_running = false;
    HubRecoverDefault(mediaRoster);
    if (!SetupAllAudioTaps(mediaRoster, &g_allAudioTap, &g_standbyNegotiated, true)) {
        std::cerr << "[-] Error: Could not connect to the audio sources." << std::endl;
        return -1;
    }
    std::cout << "[+] Standby: every audio source is connected; recording starts on request." << std::endl;

    while (!g_quit) {
        RecordingSetup request;
        bool requested = false;
        {
            std::lock_guard<std::mutex> lock(g_recordRequestMutex);
            if (g_recordRequested) {
                request = g_pendingSetup;
                g_recordRequested = false;
                requested = true;
            }
        }
        if (!requested) {
            snooze(50000);
            continue;
        }
        RunRecording(request); // sets g_running itself, once the mix queue is ready
        g_running = false;
        std::cout << "[+] Recording ended; the audio sources are still connected." << std::endl;
    }

    // the end: every source goes back on the Mixer
    TeardownAllAudioTaps(mediaRoster, &g_allAudioTap);
    std::cout << "[+] Standby ended: the audio sources are back on the Mixer." << std::endl;
    return 0;
}

// "hrecord --stop-reapers": ends every leftover cleanup helper (see
// SpawnInputReaper). The Mixer entry of an app that is still running is then
// not removed when that app quits later.
int StopInputReapers() {
    int stopped = 0;
    team_id self = getpid();
    int32 cookie = 0;
    team_info info;
    while (get_next_team_info(&cookie, &info) == B_OK) {
        if (info.team == self)
            continue;
        const char* hit = strstr(info.args, "hrecord --reap ");
        if (hit == nullptr)
            continue;
        if (kill_team(info.team) == B_OK)
            stopped++;
    }
    std::cout << "[+] Stopped " << stopped << " cleanup helper" << (stopped == 1 ? "" : "s") << "." << std::endl;
    return 0;
}

int main(int argc, char* argv[]) {
    if (argc >= 2 && strcmp(argv[1], "--reap") == 0)
        return RunInputReaper(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "--stop-reapers") == 0)
        return StopInputReapers();

    // For the mixer window: one line saying whether real-time audio is set on the active driver.
    //   "realtime on <frames>"   tuned      "realtime off known"   a known driver, not tuned
    //   "realtime off unknown"   no driver this app has a profile for (--realtime can still force it)
    // Is the H.264 add-on for streaming installed? "stream on <version>" or "stream off".
    if (argc >= 2 && strcmp(argv[1], "--detect-stream") == 0) {
        std::string path, version;
        if (StreamAddonAvailable(&path, &version))
            std::cout << "stream on " << (version.empty() ? "?" : version) << std::endl;
        else
            std::cout << "stream off" << std::endl;
        return 0;
    }

    if (argc >= 2 && strcmp(argv[1], "--detect-realtime") == 0) {
        int32 frames = 0;
        if (DetectRealtimeAudioSettings(&frames))
            std::cout << "realtime on " << frames << std::endl;
        else
            std::cout << "realtime off " << (g_knownRealtimeDriver ? "known" : "unknown") << std::endl;
        return 0;
    }

    // libcurl's global init is not thread-safe against other concurrently
    // running threads, so do it explicitly up front (before any background
    // thread might trigger an implicit lazy global init and race it).
    curl_global_init(CURL_GLOBAL_DEFAULT);

    // ========================================================================
    // Argument parsing: "start" (default) / "stop", plus an optional
    // --audioonly flag that restricts recording to desktop audio only.
    // ========================================================================
    bool audioOnly = false;
    bool allAudio = false;
    bool realtimeAudio = false;
    bool experimentalScreenCapture = false;
    bool screenCaptureRcserverMethod = false;
    bool hybridCapture = false;
    bool tiledCapture = false; // now the default; accepted as an inert, explicit confirmation
    bool directTiledCapture = false;
    bool directRawCapture = false;
    bool rawCapture = false;
    bool stopRequested = false;
    bool listAudioInputs = false;
    bool logFps = false;
    StreamSettings streamSettings; // --stream <url> and --stream-* : see hrecord_stream.h
    int profileIndex = 1; // default: medium
    int32 captureWindowToken = -1; // --window

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "stop") == 0) {
            stopRequested = true;
        } else if (strcmp(argv[i], "start") == 0) {
            // default behavior, nothing to flag
        } else if (strcmp(argv[i], "--audioonly") == 0 || strcmp(argv[i], "--audoonly") == 0) {
            audioOnly = true;
        } else if (strcmp(argv[i], "--allaudio") == 0) {
            allAudio = true;
        } else if (strcmp(argv[i], "--realtime") == 0) {
            realtimeAudio = true;
        } else if (strcmp(argv[i], "--experimental-screen-capture") == 0) {
            experimentalScreenCapture = true;
        } else if (strcmp(argv[i], "--screen-capture-rcserver-method") == 0) {
            screenCaptureRcserverMethod = true;
        } else if (strcmp(argv[i], "--hybrid-capture") == 0) {
            hybridCapture = true;
        } else if (strcmp(argv[i], "--tiled-capture") == 0) {
            tiledCapture = true;
        } else if (strcmp(argv[i], "--direct-tiled-capture") == 0) {
            directTiledCapture = true;
        } else if (strcmp(argv[i], "--direct-raw-capture") == 0) {
            directRawCapture = true;
        } else if (strcmp(argv[i], "--raw-capture") == 0) {
            rawCapture = true;
        } else if (strcmp(argv[i], "--list-audio-inputs") == 0) {
            listAudioInputs = true;
        } else if (strcmp(argv[i], "--logfps") == 0) {
            logFps = true;
        } else if (strcmp(argv[i], "--meter") == 0) {
            g_meter = true;
        } else if (strcmp(argv[i], "--meter-ms") == 0 && i + 1 < argc) {
            g_meterMs = std::max(20, atoi(argv[++i]));
        } else if (strcmp(argv[i], "--control") == 0) {
            g_control = true;
        } else if (strcmp(argv[i], "--standby") == 0) {
            g_standby = true;
        } else if (strcmp(argv[i], "--stream") == 0 && i + 1 < argc) {
            streamSettings.url = argv[++i];
            g_wantStream = true;
        } else if (strcmp(argv[i], "--stream-env") == 0) {
            // the address (with the stream key in it) comes from the environment variable HRECORD_STREAM_URL, so that
            // it is not in the command line, where any program can read it
            const char* fromEnv = getenv("HRECORD_STREAM_URL");
            if (fromEnv != nullptr && fromEnv[0] != '\0') {
                streamSettings.url = fromEnv;
                g_wantStream = true;
            } else {
                std::cerr << "[-] Error: --stream-env: HRECORD_STREAM_URL is not set." << std::endl;
                return -1;
            }
        } else if (strcmp(argv[i], "--stream-bitrate") == 0 && i + 1 < argc) {
            streamSettings.videoKbps = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--stream-audio-bitrate") == 0 && i + 1 < argc) {
            streamSettings.audioKbps = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--stream-preset") == 0 && i + 1 < argc) {
            streamSettings.preset = argv[++i];
        } else if (strcmp(argv[i], "--stream-keyint") == 0 && i + 1 < argc) {
            streamSettings.keyintSeconds = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--no-limiter") == 0) {
            g_limiterOn = false;
        } else if (strcmp(argv[i], "--ceiling") == 0 && i + 1 < argc) {
            g_ceilingDb = (float)atof(argv[++i]);
            if (g_ceilingDb > 0.0f) g_ceilingDb = 0.0f;
        } else if (strcmp(argv[i], "--mix-gain") == 0 && i + 1 < argc) {
            g_mixGainDb = (float)atof(argv[++i]);
        } else if (strcmp(argv[i], "--source-gain") == 0 && i + 1 < argc) {
            // "<n>=<dB>": the n-th source (as numbered when it is tapped), 1 first
            int n = 0;
            float db = 0.0f;
            if (sscanf(argv[++i], "%d=%f", &n, &db) == 2 && n >= 1 && n <= kMeterMaxSources)
                g_sourceGainDb[n - 1] = db;
            else {
                std::cout << "--source-gain takes <n>=<dB>, for example 2=-6" << std::endl;
                return 0;
            }
        } else if (strcmp(argv[i], "--cursor") == 0) {
            g_showCursor = true;
        } else if (strcmp(argv[i], "--window") == 0 && i + 1 < argc) {
            captureWindowToken = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--low") == 0) {
            profileIndex = 0;
        } else if (strcmp(argv[i], "--medium") == 0) {
            profileIndex = 1;
        } else if (strcmp(argv[i], "--high") == 0) {
            profileIndex = 2;
        } else {
            std::cout << "Usage: hrecord [start|stop] [--low|--medium|--high] [--audioonly] "
                "[--allaudio] [--realtime] [--experimental-screen-capture] "
                "[--screen-capture-rcserver-method] [--hybrid-capture] [--tiled-capture] "
                "[--direct-tiled-capture] [--direct-raw-capture] [--raw-capture] "
                "[--list-audio-inputs] [--logfps] [--meter] [--no-limiter] [--ceiling <dB>] "
                "[--mix-gain <dB>] [--source-gain <n>=<dB>] [--meter-ms <n>] [--control] "
                "[--standby] [--stream <rtmp[s]://... | rtsp://...> | --stream-env] [--stream-bitrate <kbps>] [--stream-audio-bitrate <kbps>] "
                "[--stream-preset <x264 preset>] [--stream-keyint <seconds>] [--window <app_server window token>] [--cursor] [--detect-realtime] [--detect-stream] [--stop-reapers]" << std::endl;
            std::cout << "  --stop-reapers  ends the small \"hrecord --reap\" helpers that stay after streaming an app's audio\n"
                "                  (each waits for that app to quit, then removes its leftover Mixer entry)." << std::endl;
            return 0;
        }
    }

    if (experimentalScreenCapture && audioOnly) {
        std::cout << "[i] --experimental-screen-capture only affects video capture; ignored "
            "under --audioonly." << std::endl;
        experimentalScreenCapture = false;
    }
    if (screenCaptureRcserverMethod && audioOnly) {
        std::cout << "[i] --screen-capture-rcserver-method only affects video capture; ignored "
            "under --audioonly." << std::endl;
        screenCaptureRcserverMethod = false;
    }
    if (hybridCapture && audioOnly) {
        std::cout << "[i] --hybrid-capture only affects video capture; ignored under "
            "--audioonly." << std::endl;
        hybridCapture = false;
    }
    if (rawCapture && audioOnly) {
        std::cout << "[i] --raw-capture only affects video capture; ignored under "
            "--audioonly." << std::endl;
        rawCapture = false;
    }
    if (directRawCapture && audioOnly) {
        std::cout << "[i] --direct-raw-capture only affects video capture; ignored under "
            "--audioonly." << std::endl;
        directRawCapture = false;
    }
    if (logFps && audioOnly) {
        std::cout << "[i] --logfps only affects video capture; ignored under "
            "--audioonly." << std::endl;
        logFps = false;
    }
    if (tiledCapture) {
        // --tiled-capture is the default now -- accepted so it doesn't
        // hit the "unknown flag" usage error below, but it doesn't drive
        // any behavior of its own anymore. Worth a one-time note so
        // passing it isn't silently confusing.
        std::cout << "[i] --tiled-capture: this is the default now, so this flag doesn't "
            "change anything on its own; pass it if you like for clarity. See readme.md for "
            "what changed and why, and --raw-capture if you want the original "
            "one-read-per-frame behavior back." << std::endl;
        tiledCapture = false;
    }
    if (directTiledCapture) {
        // --direct-tiled-capture *was* its own opt-in flag; real-world
        // testing (readme.md's own "--direct-tiled-capture" section) found
        // it verifies safe and connects cleanly, and -- once the SSE4.1
        // streaming-load fast path landed -- measured roughly 10x faster
        // than plain BScreen tiled reads with no window-drag tearing left
        // at all, on top of already gracefully falling back to the exact
        // same plain BScreen tiled reads whenever any of that isn't true
        // on the machine running it. That combination (safe by
        // construction, faster when it can be, identical to the old
        // default when it can't) is exactly what a default should be, so
        // this is it now -- accepted as an explicit, inert confirmation,
        // same as --tiled-capture above, not a separate opt-in anymore.
        std::cout << "[i] --direct-tiled-capture: this is the default now (see readme.md), "
            "so this flag doesn't change anything on its own; pass it if you like for "
            "clarity. --direct-raw-capture is still its own explicit opt-in, for testing." << std::endl;
        directTiledCapture = false;
    }

    // Four *explicit* alternative video-capture engines, plus --raw-capture
    // as a fifth fallback to the *original* default -- doesn't make sense
    // to run more than one at once. --direct-tiled-capture isn't part of
    // this chain at all anymore: it's the default now (falling through
    // when none of these five are set, exactly like plain tiled reads
    // always have -- see g_directTiledCapture's own comment below and the
    // main loop), not a competing opt-in, so there's nothing left to
    // resolve a conflict against. Newest wins when explicitly combined:
    // --direct-raw-capture over --hybrid-capture over
    // --experimental-screen-capture over --screen-capture-rcserver-method
    // over --raw-capture, on the theory that whichever was added most
    // recently is also whichever the user most likely meant to actually
    // test. Just a sane tie-break for an unlikely combination, not a
    // statement that one is strictly better than the others in general.
    // (--direct-raw-capture has its own dedicated branch in the main loop,
    // mirroring --raw-capture's own single-read shape -- see its own
    // comment above for why.)
    if (hybridCapture && experimentalScreenCapture) {
        std::cout << "[i] --hybrid-capture and --experimental-screen-capture are alternative "
            "capture engines; can't use both at once. Keeping --hybrid-capture." << std::endl;
        experimentalScreenCapture = false;
    }
    if (hybridCapture && screenCaptureRcserverMethod) {
        std::cout << "[i] --hybrid-capture and --screen-capture-rcserver-method are "
            "alternative capture engines; can't use both at once. Keeping "
            "--hybrid-capture." << std::endl;
        screenCaptureRcserverMethod = false;
    }
    if (hybridCapture && rawCapture) {
        std::cout << "[i] --hybrid-capture and --raw-capture are alternative capture "
            "engines; can't use both at once. Keeping --hybrid-capture." << std::endl;
        rawCapture = false;
    }
    if (experimentalScreenCapture && screenCaptureRcserverMethod) {
        std::cout << "[i] --experimental-screen-capture and --screen-capture-rcserver-method "
            "are alternative capture engines; can't use both at once. Keeping "
            "--experimental-screen-capture." << std::endl;
        screenCaptureRcserverMethod = false;
    }
    if (experimentalScreenCapture && rawCapture) {
        std::cout << "[i] --experimental-screen-capture and --raw-capture are alternative "
            "capture engines; can't use both at once. Keeping "
            "--experimental-screen-capture." << std::endl;
        rawCapture = false;
    }
    if (screenCaptureRcserverMethod && rawCapture) {
        std::cout << "[i] --screen-capture-rcserver-method and --raw-capture are alternative "
            "capture engines; can't use both at once. Keeping "
            "--screen-capture-rcserver-method." << std::endl;
        rawCapture = false;
    }
    // --direct-tiled-capture no longer competes here at all -- it's the
    // default now (see its own no-op block above), not a separate opt-in,
    // so there's nothing left to resolve a conflict against.
    // --direct-raw-capture is still a real, explicit opt-in for testing,
    // same tie-break convention as the others above: wins over any of them
    // if combined.
    if (directRawCapture && hybridCapture) {
        std::cout << "[i] --direct-raw-capture and --hybrid-capture are alternative capture "
            "engines; can't use both at once. Keeping --direct-raw-capture." << std::endl;
        hybridCapture = false;
    }
    if (directRawCapture && experimentalScreenCapture) {
        std::cout << "[i] --direct-raw-capture and --experimental-screen-capture are "
            "alternative capture engines; can't use both at once. Keeping "
            "--direct-raw-capture." << std::endl;
        experimentalScreenCapture = false;
    }
    if (directRawCapture && screenCaptureRcserverMethod) {
        std::cout << "[i] --direct-raw-capture and --screen-capture-rcserver-method are "
            "alternative capture engines; can't use both at once. Keeping "
            "--direct-raw-capture." << std::endl;
        screenCaptureRcserverMethod = false;
    }
    if (directRawCapture && rawCapture) {
        std::cout << "[i] --direct-raw-capture and --raw-capture are alternative capture "
            "engines; can't use both at once. Keeping --direct-raw-capture." << std::endl;
        rawCapture = false;
    }

    // Read by the main capture loop (section 7) -- window-aware capture,
    // see the section comment above EnumerateVisibleWindows() for the
    // full design and its known trade-offs.
    g_experimentalScreenCapture = experimentalScreenCapture;
    if (g_experimentalScreenCapture) {
        std::cout << "[i] --experimental-screen-capture: reusing a cached background between "
            "frames and only freshly capturing window (and cursor) regions -- an alternative "
            "to the default tiled capture, unaffected without this flag (see readme.md)." << std::endl;
    }

    // Read by the main capture loop (section 7) -- blind uniform-tile
    // capture, see g_screenCaptureRcserverMethod's own comment above for
    // the full design and how it differs from --experimental-screen-capture.
    g_screenCaptureRcserverMethod = screenCaptureRcserverMethod;
    if (g_screenCaptureRcserverMethod) {
        std::cout << "[i] --screen-capture-rcserver-method: round-robin tile capture with "
            "byte-level change detection (RemoteControl RCServer's own technique) -- an "
            "alternative to the default tiled capture, unaffected without this flag (see "
            "readme.md)." << std::endl;
    }

    // Read by the main capture loop (section 7) -- window-aware capture
    // with rcserver-sized reads, see g_hybridCapture's own comment above
    // for the full design and the hypothesis it's testing.
    g_hybridCapture = hybridCapture;
    if (g_hybridCapture) {
        std::cout << "[i] --hybrid-capture: window-aware capture (like "
            "--experimental-screen-capture) but reading each window through small, "
            "fixed-size tiles (like the default tiled capture) instead of one call per "
            "window -- an unconfirmed experiment, the default is unaffected without this "
            "flag (see readme.md)." << std::endl;
    }

    // Read by the main capture loop (section 7) -- the original
    // one-read-per-frame default, see g_rawCapture's own comment above
    // for the full design and why it's still here.
    g_rawCapture = rawCapture;
    if (g_rawCapture) {
        std::cout << "[i] --raw-capture: one plain full-screen read per frame, no tiling -- "
            "the original default, kept available now that tiled reads are the default "
            "instead (see readme.md)." << std::endl;
    }

    // Read by the main capture loop (section 7) -- --raw-capture's own
    // single whole-screen read per frame, through the same verified-safe
    // BDirectWindow pointer when SetupDirectCapture() (called below) finds
    // one. See g_directRawCapture's own comment above for why this is
    // worth trying separately from --direct-tiled-capture.
    g_directRawCapture = directRawCapture;
    if (g_directRawCapture) {
        std::cout << "[i] --direct-raw-capture: one whole-screen read per frame (like "
            "--raw-capture), through a BDirectWindow's raw framebuffer pointer when "
            "verified safe on this video driver, falling back to plain --raw-capture "
            "behavior otherwise (see readme.md)." << std::endl;
    }

    // Read by the main capture loop (section 7) -- the default tile grid,
    // through a verified-safe BDirectWindow pointer instead of BScreen
    // when SetupDirectCapture() (called below, once haikuApp exists) finds
    // one. This is now what "no capture flag at all" means -- true
    // whenever none of the five explicit alternative engines above were
    // chosen, exactly the same condition that already decides whether the
    // main loop falls through to the tiled default path. Real-world
    // testing (readme.md's own "--direct-tiled-capture" section) found it
    // verifies safe, connects cleanly, and -- with the SSE4.1 streaming-
    // load fast path -- measured roughly 10x faster than plain BScreen
    // tiled reads with no window-drag tearing left, while gracefully
    // falling back to the exact same plain BScreen tiled reads whenever
    // any of that isn't true on the machine running it -- safe by
    // construction, faster when it can be, identical to the old default
    // when it can't.
    g_directTiledCapture = !hybridCapture && !experimentalScreenCapture
        && !screenCaptureRcserverMethod && !rawCapture && !directRawCapture;

    if (logFps) {
        std::cout << "[i] --logfps: printing actual capture rate once per second (frames "
            "written vs. this profile's target fps, plus how many of those frames took "
            "longer than the target frame interval), a per-frame capture-vs-encode+write "
            "time split, and a final summary at shutdown -- useful for telling a genuinely "
            "slow capture/encode/disk-write pace apart from normal playback smoothness." << std::endl;
    }

    // Read by MixBusFormat()/PaceToRealTime()/the ring-sizing code in
    // SetupDesktopAudioTap and SetupAllAudioTaps -- must be set before any
    // of those run, which the audio-tap setup below (section 5a) does.
    //
    // Auto-detected first: if the currently active audio driver has its
    // own settings file with a genuinely active play buffer frame count
    // set (see DetectRealtimeAudioSettings above), that's taken as
    // authoritative evidence real-time buffers are already in play, and
    // hrecord matches that exact frame count -- no flag needed. --realtime
    // remains as a manual fallback for a driver this app doesn't have
    // cataloged yet (see readme.md), forcing the same behavior on with a
    // generic 128-frame guess instead of a confirmed number.
    int32 detectedFrames = 0;
    if (DetectRealtimeAudioSettings(&detectedFrames)) {
        g_realtimeAudio = true;
        g_realtimeBufferFrames = detectedFrames;
        std::cout << "[i] Real-time audio settings detected (" << detectedFrames
            << "-frame play buffers) -- using tighter audio buffers automatically. See "
            "readme.md for how this was detected." << std::endl;
    } else if (realtimeAudio) {
        g_realtimeAudio = true;
        g_realtimeBufferFrames = 128;
        std::cout << "[i] --realtime: forcing tighter audio buffers (128-frame hint) -- no "
            "auto-detected real-time driver setting was found for the active audio driver "
            "(see readme.md)." << std::endl;
    }

    const VideoProfile& profile = kVideoProfiles[profileIndex];

    // ========================================================================
    // FIXED SIGNAL CONTROLLER: Uses absolute kernel execution paths
    // ========================================================================
    if (stopRequested) {
        int32 cookie = 0;
        team_info info;
        pid_t myPid = getpid();
        bool found = false;

        // Determine our own absolute binary path layout dynamically from the OS kernel
        std::string myPath = "";
        team_info myInfo;
        if (get_team_info(myPid, &myInfo) == B_OK) {
            myPath = myInfo.args;
            // Trim trailing parameters if present to isolate the raw path token
            size_t spacePos = myPath.find(' ');
            if (spacePos != std::string::npos) {
                myPath = myPath.substr(0, spacePos);
            }
        }

        while (get_next_team_info(&cookie, &info) == B_OK) {
            if (info.team == myPid) continue;

            std::string targetArgs = info.args;
            size_t spacePos = targetArgs.find(' ');
            std::string targetBinary = (spacePos != std::string::npos) ? targetArgs.substr(0, spacePos) : targetArgs;

            // Absolute verification: Only signal if the binary images match exactly
            // and the target process does NOT contain our transient shutdown command flag.
            if (targetBinary == myPath || (targetBinary.find("hrecord") != std::string::npos && targetBinary != "stop")) {
                if (targetArgs.find("stop") == std::string::npos && targetArgs.find("--reap") == std::string::npos) {
                    kill(info.team, SIGINT); // Fire clean Ctrl+C directly into the recorder
                    found = true;
                }
            }
        }
        if (found) {
            std::cout << "[+] Sent stop signal to recording instance." << std::endl;
            return 0;
        } else {
            std::cerr << "[-] Error: No active hrecord recording session found." << std::endl;
            return -1;
        }
    }
    // ========================================================================

    // 1. Keep FFmpeg's per-frame chatter quiet, but let real errors through --
    // codecs like libvorbis log a specific reason via av_log before handing
    // back a bare AVERROR, and AV_LOG_QUIET was swallowing that detail.
    av_log_set_level(AV_LOG_ERROR);

    // 2. Register terminal Ctrl+C intercept hook
    signal(SIGINT, signalHandler);
    signal(SIGTERM, signalHandler);

    // 3. Initialize Haiku Application Context
    BApplication haikuApp("application/x-vnd.hrecord");

    if (g_control && !stopRequested)
        std::thread(ControlLoop).detach();

    if (listAudioInputs) {
        BMediaRoster* roster = BMediaRoster::Roster();
        if (!roster) {
            std::cerr << "[-] Error: Could not reach the media_server." << std::endl;
            return -1;
        }
        ListAudioInputs(roster);
        return 0;
    }

    RecordingSetup setup;
    setup.audioOnly = audioOnly;
    setup.allAudio = allAudio;
    setup.profile = &profile;
    setup.logFps = logFps;
    setup.wantStream = g_wantStream;
    setup.stream = streamSettings;
    setup.windowToken = captureWindowToken;
    g_pendingWindowToken = captureWindowToken;
    g_baseSetup = setup;

    int result = (g_standby && allAudio) ? RunStandby() : RunRecording(setup);
    curl_global_cleanup();
    return result;
}

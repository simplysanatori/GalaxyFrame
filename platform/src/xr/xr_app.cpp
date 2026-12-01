// OpenXR application: session lifecycle, swapchains, Touch controller
// actions, and the headset frame loop.  What depends on the graphics API (the
// context, the swapchain images, the GPU fences) is behind xr_gfx.h, and the
// drawing is vr_draw.h.
//
// Quest requirements verified against Meta's docs (2026-09-28): Khronos loader
// initialised through xrInitializeLoaderKHR + XrLoaderInitInfoAndroidKHR,
// XR_KHR_android_create_instance, Touch Plus via XR_META_touch_controller_plus.
#ifdef __ANDROID__
#include <android/log.h>
#include <android_native_app_glue.h>
#include <jni.h>
#else
#include <signal.h>
#include <unistd.h>
#include <stdlib.h>
#endif
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef __ANDROID__
#define XR_USE_PLATFORM_ANDROID
#endif
#include <openxr/openxr.h>
#ifdef __ANDROID__
#include <openxr/openxr_platform.h>
#endif

#ifndef XR_VALVE_FRAME_CONTROLLER_INTERACTION_EXTENSION_NAME
// SteamVR's Steam Frame controller profile (not in the Khronos headers yet).
#define XR_VALVE_FRAME_CONTROLLER_INTERACTION_EXTENSION_NAME "XR_VALVE_frame_controller_interaction"
#endif

#include "port/heap_routing.h"
#include "port/input.h"
#include "port/input_script.h"
#include "port/port.h"
#include "../gx/gl_renderer.h"
#include "vr_draw.h"
#include "vr_renderer.h"
#include "vr_shake.h"
#include "xmath.h"
#include "xr_gfx.h"

extern "C" void port_boot(const char* dataRoot, const char* saveRoot);
extern "C" void port_mem_set_reserved_window(uintptr_t base, size_t size);
extern "C" void port_headless_write_png(const char* path, const unsigned char* rgba, int w, int h);
extern "C" int port_vr_diorama(void);  // the diorama is on show (vr_game.cpp)

namespace {

#define XR_CHECK(call)                                                                                                                               \
    do {                                                                                                                                             \
        XrResult _r = (call);                                                                                                                        \
        if (XR_FAILED(_r)) {                                                                                                                         \
            port_fatal("%s failed: %d (%s:%d)", #call, (int)_r, __FILE__, __LINE__);                                                                 \
        }                                                                                                                                            \
    } while (0)

using Swapchain = xrgfx::Chain;

struct App {
#ifdef __ANDROID__
    android_app* android = nullptr;
#endif

    // OpenXR
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    // The app's space: the runtime's LOCAL space turned and moved so the
    // player faces the screen where they stand when a session starts (see
    // updateAppSpace), and pitched by the view tilt (setTiltedAppSpace).
    XrSpace appSpace = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE, viewSpace = XR_NULL_HANDLE;
    bool facePlayerDue = false;  // a session began, or the player recentred the view: the app's space is set to the head's pose
    XrTime facePlayerAfter = 0;  // not before this time (when a recentring takes effect)
    // Where the head was and which way it faced (about the vertical) when
    // the app's space was last set to it; the app's space is that, pitched
    // up by the view tilt (vr::viewTilt, degrees).
    bool levelValid = false;
    float levelYaw = 0.0f;
    XrVector3f levelPos{};
    float tiltApplied = 0.0f;
    // A session's first seconds: the head's pose in LOCAL is watched for a
    // jump (the headset finding its place in the room after waking up).
    bool faceWatchStart = false;
    XrTime faceWatchUntil = 0;
    bool lastHeadValid = false;
    float lastHeadYaw = 0.0f;
    XrVector3f lastHeadPos{};
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool sessionRunning = false;
    bool focused = false;
    bool pausedInGameplay = false;  // focus was lost during ordinary gameplay
    int64_t focusLostAt = 0;        // host time (ns) focus was lost
    uint32_t dpad = 0;              // D-pad direction held by the right stick
    bool stickClickHeld = false;    // the right stick's click, for its edge
    bool dpadTurned = false;        // that flick was a snap turn of the diorama, not the D-pad
    bool aimTracked = true;         // the right controller's aim pose is known
    vr::ShakeDetector shake[2];     // shake to spin, per hand (left, right)
    int lastRumble = 0;
    int64_t nextRumblePulse = 0;    // host time (ns) the held rumble is pulsed again
    bool hapticLogged = false;      // the runtime's answer to the first pulse is in the log
    bool hasRefreshRate = false;
    bool hasTouchPlus = false;
    bool hasPerfSettings = false;
    bool hasSpaceWarp = false;  // XR_FB_space_warp enabled, with its swapchains
    bool hasLayerSettings = false;  // XR_FB_composition_layer_settings (Super Resolution)
    bool hasRecommendedRes = false; // XR_META_recommended_layer_resolution (Meta's dynamic resolution)
    PFN_xrGetRecommendedLayerResolutionMETA xrGetRecommendedLayerResolutionMETA = nullptr;
    // Meta's performance counters (XR_META_performance_metrics): the app's
    // and the compositor's GPU time and the GPU's utilization, for the
    // dynamic resolution and the log.
    bool hasPerfMetrics = false;
    PFN_xrEnumeratePerformanceMetricsCounterPathsMETA xrEnumeratePerformanceMetricsCounterPathsMETA = nullptr;
    PFN_xrSetPerformanceMetricsStateMETA xrSetPerformanceMetricsStateMETA = nullptr;
    PFN_xrQueryPerformanceMetricsCounterMETA xrQueryPerformanceMetricsCounterMETA = nullptr;
    XrPath appGpuPath = XR_NULL_PATH, compositorGpuPath = XR_NULL_PATH, gpuUtilPath = XR_NULL_PATH;
    // The panels with text as quad layers over the eye layer (vr::uiLayer).
    Swapchain ui[vr::kUiLayerCount];
    bool uiHasImage[vr::kUiLayerCount] = {};
    int64_t recLogAt = 0;           // last log of the runtime's recommendation
    int recValid = 0, recSamples = 0;
    int recMinW = 0, recMaxW = 0;
    // SpaceWarp's motion vector and depth images, per eye, at the size the
    // runtime recommends.
    Swapchain motion[2], depth[2];
    uint32_t motionW = 0, motionH = 0;
    float displayHz = 0.0f;  // the display's refresh rate, once known
    // Two sets of eye swapchains, [set][eye]: consecutive game frames are
    // rendered into alternate sets, so one set can be on display while the
    // other is being rendered (see renderFrame).
    // Three sets: a set is on show for two refreshes starting two refreshes
    // after its second eye was rendered (showRendered), so with two sets the
    // next frame would be drawn into a swapchain whose image is on display
    // (and SteamVR on the Frame showed the half-drawn one).
    static const int kEyeSets = 3;
    Swapchain eyes[kEyeSets][2];
    XrViewConfigurationView viewConfig[2]{};

    // Frame pacing (renderFrame).
    int renderSet = 0;       // set the next game frame is rendered into
    int shownSet = -1;       // set submitted
    int renderedSet = -1;    // paired refreshes: set finished, its images still acquired; released and submitted from the next refresh on
    xrgfx::Fence renderedFence = 0;  // signalled when the GPU has finished that set
    int64_t renderedFenceAt = 0;     // host time the fence was placed
    int fenceWaits = 0, fenceChecks = 0;  // times the set was not finished by then (logged), checks
    int64_t fenceWaitNs = 0, fenceWaitMaxNs = 0, fenceGapNs = 0;  // waited, and the time the GPU had
    bool renderDue = false;  // paired refreshes: the right eye of the game frame picked up is due
    int heldSet = -1;        // paired refreshes: set whose left eye image is acquired and rendered, not yet released
    uint32_t heldIdx = 0;
    XrTime setTime = 0;      // display time the game frame picked up is rendered for
    XrPosef setPose[kEyeSets][2];  // [set][eye] pose and field of view each image was rendered with
    XrFovf setFov[kEyeSets][2];
    XrExtent2Di setRect[kEyeSets][2];  // [set][eye] part of each image rendered (vr::renderEye)
    vr::FrameInfo setFrame{};  // the game frame picked up (from its update refresh)
    XrView setViews[2]{};      // the head pose both its eyes are rendered from
    bool paired = false;       // the display refreshes at 120 Hz: game frames take two refreshes each
    int shortPeriods = 0, longPeriods = 0;  // runs of 120 Hz and of longer frame periods seen (not our own doing)
    bool throttled = false;                 // the runtime paces the loop at every other refresh: no paired steps
    XrTime lastDisplayTime = 0;
    int skippedRefreshes = 0;  // refreshes the frame loop missed (logged)
    int lateRefreshes = 0;     // of those, missed while the frame loop's own work ran late
    int64_t skipLogAt = 0;
    int64_t workStartNs = 0, lastWorkNs = 0;
    int64_t beginDoneNs = 0;  // after xrBeginFrame (the late first step's breakdown)
    int64_t workSumNs = 0, workMaxNs = 0;  // the refreshes' work since the last pacing log
    int workCount = 0;
    int waitRefreshes = 0, stallRefreshes = 0;  // ... and its waits for the GPU (at a release, while recording)
    int bfiLit = 0, bfiDark = 0, bfiLateLit = 0;  // black frame insertion's sets shown (5 s): lit, black, lit but late
    int64_t waitNs = 0, stallNs = 0;  // the last refresh's work, from xrWaitFrame to xrEndFrame
    bool warp = false;          // SpaceWarp: each frame goes out with motion vectors
    int warpFrames = 0;         // frames since SpaceWarp started (the first few are logged)
    XrTime warpLastTime = 0;    // display time of the last SpaceWarp frame
    XrTime lastRetraceTime = 0; // SpaceWarp: display time of the frame that started the last game frame
    bool warpSkip = false;      // the frame just rendered is not to be extrapolated
    XrPosef warpDelta{};        // its app-space delta pose

    // The frame loop on Vulkan (renderEyesVk): one set of eye swapchains.
    // At 120 Hz a game frame's eyes are rendered together on one refresh,
    // from one xrLocateViews for the next refresh's display time, and
    // released and submitted with exactly those poses on that next refresh,
    // once the GPU has finished them; the refresh in between shows the last
    // set again.  At other rates each refresh renders, waits and submits.
    bool vk = false;
    bool vkEvery = true;          // 120 Hz: new eyes every refresh (else every second refresh)
    bool vkPaceLogged = false;
    unsigned vkPhase = 0;         // eyes every refresh: the game's retrace on every second
    int vkWinSets = 0, vkWinLate = 0;  // sets shown, and of those not finished a refresh after submission
    int64_t vkModeAt = 0;
    struct VkSet {
        bool valid = false;
        bool submitted = false;
        int set = 0;  // the eye swapchains it is in (a.eyes[set])
        xrgfx::Fence fence = 0;  // signalled when the GPU has finished it
        int64_t submittedAt = 0;
        XrPosef pose[2];
        XrFovf fov[2];
        XrExtent2Di rect[2];
        XrSpace space = XR_NULL_HANDLE;  // the app space the poses are in
        XrTime time = 0;                 // the display time they were located for
        bool dark = false;               // black frame insertion: the black refresh's set
        bool lit = false;                // ... a game frame's one lit set
    };
    VkSet vkPending;              // rendered on the last refresh, released on this one
    VkSet vkNew;                  // rendered on this refresh
    bool uiPending[vr::kUiLayerCount] = {};  // UI layer images drawn with vkPending (or alone), released with it
    bool uiNew[vr::kUiLayerCount] = {};      // ... drawn on this refresh
    XrSpace shownSpace = XR_NULL_HANDLE;     // the space of the set on show
    XrSpace retiredSpaces[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};  // app spaces sets on show or pending may still be in
    // The views each set was rendered from, against a locate at the display
    // time it is shown at first (logged every 5 s).
    int poseSets = 0, poseOnTime = 0;
    double poseDtMax = 0.0, poseDtSum = 0.0;
    double posePosSum[2] = {}, posePosMax[2] = {}, poseAngSum[2] = {}, poseAngMax[2] = {};
    double poseIpdMin = 1e9, poseIpdMax = 0.0;
    int64_t poseLogAt = 0;

    // Input
    XrActionSet actionSet = XR_NULL_HANDLE;
    XrAction moveAction, lookAction, aAction, bAction, xAction, yAction, triggerAction, gripAction, menuAction, stickClickAction,
        aimPoseAction, hapticAction;
    // The Steam Frame controllers' own controls (XR_VALVE_frame_controller_interaction):
    // the left controller's D-pad and the bumpers.
    bool hasFrameController = false;
    XrAction dpadUpAction = XR_NULL_HANDLE, dpadDownAction = XR_NULL_HANDLE, dpadLeftAction = XR_NULL_HANDLE,
             dpadRightAction = XR_NULL_HANDLE, bumperAction = XR_NULL_HANDLE;
    XrAction wiiBAction = XR_NULL_HANDLE;  // the B button as the Wii Remote's B (shoot, back), as the game's prompts say
    uint32_t padDpad = 0;        // D-pad direction held on the left controller's D-pad
    bool padDpadTurned = false;  // that press was a snap turn of the diorama, not the D-pad
    bool padDpadSwallowed = false;  // that press began under the left grip (diorama height and size)
    XrPath handPath[2];
    XrSpace aimSpace[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};

    PFN_xrRequestDisplayRefreshRateFB xrRequestDisplayRefreshRateFB = nullptr;
    PFN_xrEnumerateDisplayRefreshRatesFB xrEnumerateDisplayRefreshRatesFB = nullptr;
    PFN_xrGetDisplayRefreshRateFB xrGetDisplayRefreshRateFB = nullptr;
    PFN_xrPerfSettingsSetPerformanceLevelEXT xrPerfSettingsSetPerformanceLevelEXT = nullptr;
    float requestedHz = 0.0f;  // the refresh rate last asked for (the refresh_rate setting may change in play)

    // The room around the giant screen (the passthrough setting): Meta's
    // passthrough (XR_FB_passthrough) as a layer under the eye layer, made
    // when the setting first asks for it and paused while it does not.
    // Eye tracking (XR_EXT_eye_gaze_interaction), for foveation.
    bool hasGaze = false;
    XrActionSet gazeSet = XR_NULL_HANDLE;
    XrAction gazeAction = XR_NULL_HANDLE;
    XrSpace gazeSpace = XR_NULL_HANDLE;
    int gazeSamples = 0, gazeMisses = 0;
    int64_t gazeLogAt = 0;

    bool hasPassthrough = false;
    XrPassthroughFB passthrough = XR_NULL_HANDLE;
    XrPassthroughLayerFB passthroughLayer = XR_NULL_HANDLE;
    bool passthroughRunning = false;
    PFN_xrCreatePassthroughFB xrCreatePassthroughFB = nullptr;
    PFN_xrPassthroughStartFB xrPassthroughStartFB = nullptr;
    PFN_xrPassthroughPauseFB xrPassthroughPauseFB = nullptr;
    PFN_xrCreatePassthroughLayerFB xrCreatePassthroughLayerFB = nullptr;
    PFN_xrPassthroughLayerResumeFB xrPassthroughLayerResumeFB = nullptr;
    PFN_xrPassthroughLayerPauseFB xrPassthroughLayerPauseFB = nullptr;
};

App gApp;

// Test hooks: petari_debug.env next to the game data ("NAME=value" lines)
// sets the PETARI_* debug variables the headless runner takes, before the
// game boots.  PETARI_INPUT then scripts the controllers, timed from boot,
// so the headset can be tested without wearing it.
PortInputEvent gScript[1024];
int gScriptCount = 0;
int64_t gBootNs = 0;
// The game runs once its files are found (port_boot); until then the setup
// screen is up (vr_setup.cpp) and the frame loop only draws it.
bool gBooted = false;
std::string gSaveRoot;
int64_t gAccessCheckAt = 0;

void loadDebugEnv(const std::string& path) {
    FILE* f = fopen(path.c_str(), "r");
    if (!f) {
        return;
    }
    static char line[16384];
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        char* eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        port_log("%s: %s=%.60s%s", path.c_str(), line, eq + 1, strlen(eq + 1) > 60 ? "..." : "");
    }
    fclose(f);
}

// ---------------------------------------------------------------------------
// OpenXR instance / session
// ---------------------------------------------------------------------------
bool hasExtension(const std::vector<XrExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
        if (strcmp(e.extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

// Whether the runtime lists an instance extension (before the instance).
bool runtimeOffers(const char* name) {
    uint32_t count = 0;
    if (XR_FAILED(xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr))) return false;
    std::vector<XrExtensionProperties> exts(count, {XR_TYPE_EXTENSION_PROPERTIES});
    if (XR_FAILED(xrEnumerateInstanceExtensionProperties(nullptr, count, &count, exts.data()))) return false;
    return hasExtension(exts, name);
}

void initInstance(App& a) {
#ifdef __ANDROID__
    PFN_xrInitializeLoaderKHR initLoader = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction*)&initLoader));
    XrLoaderInitInfoAndroidKHR loaderInfo{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    loaderInfo.applicationVM = a.android->activity->vm;
    loaderInfo.applicationContext = a.android->activity->clazz;
    XR_CHECK(initLoader((const XrLoaderInitInfoBaseHeaderKHR*)&loaderInfo));
#endif

    uint32_t count = 0;
    XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr));
    std::vector<XrExtensionProperties> exts(count, {XR_TYPE_EXTENSION_PROPERTIES});
    XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, count, &count, exts.data()));

    std::vector<const char*> enable;
    xrgfx::gfx().instanceExtensions(exts, &enable);
#ifdef __ANDROID__
    enable.push_back(XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME);
#else
    a.hasFrameController = hasExtension(exts, XR_VALVE_FRAME_CONTROLLER_INTERACTION_EXTENSION_NAME);
    if (a.hasFrameController) {
        enable.push_back(XR_VALVE_FRAME_CONTROLLER_INTERACTION_EXTENSION_NAME);
    }
#endif
    a.hasRefreshRate = hasExtension(exts, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    if (a.hasRefreshRate) {
        enable.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    }
    a.hasTouchPlus = hasExtension(exts, XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME);
    if (a.hasTouchPlus) {
        enable.push_back(XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME);
    }
    a.hasPerfSettings = hasExtension(exts, XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
    if (a.hasPerfSettings) {
        enable.push_back(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
    }
    // Application SpaceWarp: only with the refresh rate extension, which
    // tells when the display runs at 120 Hz.  Enabled whatever the
    // space_warp setting, which the settings panel can change in play.
    a.hasSpaceWarp = a.hasRefreshRate && hasExtension(exts, XR_FB_SPACE_WARP_EXTENSION_NAME);
    if (a.hasSpaceWarp) {
        enable.push_back(XR_FB_SPACE_WARP_EXTENSION_NAME);
    }
    // Meta Quest Super Resolution, through the eye layer's filter settings.
    a.hasLayerSettings = hasExtension(exts, XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME);
    if (a.hasLayerSettings) {
        enable.push_back(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME);
    }
    // Meta's dynamic resolution: the runtime recommends the eye size from the
    // GPU's load (and it is what lets Quest 3 raise the GPU to level 5).
    a.hasRecommendedRes = hasExtension(exts, XR_META_RECOMMENDED_LAYER_RESOLUTION_EXTENSION_NAME);
    if (a.hasRecommendedRes) {
        enable.push_back(XR_META_RECOMMENDED_LAYER_RESOLUTION_EXTENSION_NAME);
    }
    a.hasPerfMetrics = hasExtension(exts, XR_META_PERFORMANCE_METRICS_EXTENSION_NAME);
    if (a.hasPerfMetrics) {
        enable.push_back(XR_META_PERFORMANCE_METRICS_EXTENSION_NAME);
    }
    // Passthrough, for the room around the giant screen (the runtime only
    // lists it with com.oculus.feature.PASSTHROUGH in the manifest).
    a.hasPassthrough = hasExtension(exts, XR_FB_PASSTHROUGH_EXTENSION_NAME);
    if (a.hasPassthrough) {
        enable.push_back(XR_FB_PASSTHROUGH_EXTENSION_NAME);
    }
    // Eye tracking, for the foveation of the eye renders (Vulkan only).
    a.hasGaze = a.vk && hasExtension(exts, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
    if (a.hasGaze) {
        enable.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
    }
    std::string names;
    for (const auto& e : exts) {
        names += ' ';
        names += e.extensionName;
    }
    for (size_t i = 0; i < names.size(); i += 900) {
        port_log("XR runtime extensions:%s", names.substr(i, 900).c_str());
    }

    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
#ifdef __ANDROID__
    XrInstanceCreateInfoAndroidKHR androidInfo{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    androidInfo.applicationVM = a.android->activity->vm;
    androidInfo.applicationActivity = a.android->activity->clazz;
    ci.next = &androidInfo;
#endif
    strcpy(ci.applicationInfo.applicationName, "GalaxyFrame");
    ci.applicationInfo.applicationVersion = 1;
    strcpy(ci.applicationInfo.engineName, "Petari");
    ci.applicationInfo.engineVersion = 1;
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ci.enabledExtensionCount = (uint32_t)enable.size();
    ci.enabledExtensionNames = enable.data();
    XR_CHECK(xrCreateInstance(&ci, &a.instance));

    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XR_CHECK(xrGetSystem(a.instance, &sgi, &a.system));

    XrSystemProperties props{XR_TYPE_SYSTEM_PROPERTIES};
    XrSystemSpaceWarpPropertiesFB warpProps{XR_TYPE_SYSTEM_SPACE_WARP_PROPERTIES_FB};
    if (a.hasSpaceWarp) {
        props.next = &warpProps;
    }
    XrSystemPassthroughProperties2FB passProps{XR_TYPE_SYSTEM_PASSTHROUGH_PROPERTIES2_FB};
    if (a.hasPassthrough) {
        passProps.next = props.next;
        props.next = &passProps;
    }
    XrSystemEyeGazeInteractionPropertiesEXT gazeProps{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
    if (a.hasGaze) {
        gazeProps.next = props.next;
        props.next = &gazeProps;
    }
    XR_CHECK(xrGetSystemProperties(a.instance, a.system, &props));
    if (a.hasGaze) {
        a.hasGaze = gazeProps.supportsEyeGazeInteraction == XR_TRUE;
        port_log("XR eye gaze: %s", a.hasGaze ? "supported" : "extension listed, but the system does not support it");
    }
    if (a.hasPassthrough) {
        a.hasPassthrough = (passProps.capabilities & XR_PASSTHROUGH_CAPABILITY_BIT_FB) != 0;
        port_log("XR passthrough: %s (capabilities 0x%x)", a.hasPassthrough ? "available" : "not on this headset", (unsigned)passProps.capabilities);
    } else {
        port_log("XR passthrough: no extension");
    }
    port_log("XR system: %s (touch plus ext: %d, refresh ext: %d, performance settings ext: %d)", props.systemName, a.hasTouchPlus, a.hasRefreshRate,
             a.hasPerfSettings);
    if (a.hasSpaceWarp) {
        a.motionW = warpProps.recommendedMotionVectorImageRectWidth;
        a.motionH = warpProps.recommendedMotionVectorImageRectHeight;
        a.hasSpaceWarp = a.motionW > 0 && a.motionH > 0;
        port_log("XR SpaceWarp: motion vector images %ux%u (%s)", a.motionW, a.motionH, vr::spaceWarp() ? "on" : "off: space_warp = 0");
    } else {
        port_log("XR SpaceWarp: not available");
    }

    xrgfx::gfx().attach(a.instance, a.system);

    if (a.hasRefreshRate) {
        xrGetInstanceProcAddr(a.instance, "xrRequestDisplayRefreshRateFB", (PFN_xrVoidFunction*)&a.xrRequestDisplayRefreshRateFB);
        xrGetInstanceProcAddr(a.instance, "xrEnumerateDisplayRefreshRatesFB", (PFN_xrVoidFunction*)&a.xrEnumerateDisplayRefreshRatesFB);
        xrGetInstanceProcAddr(a.instance, "xrGetDisplayRefreshRateFB", (PFN_xrVoidFunction*)&a.xrGetDisplayRefreshRateFB);
    }
    if (a.hasPerfSettings) {
        xrGetInstanceProcAddr(a.instance, "xrPerfSettingsSetPerformanceLevelEXT", (PFN_xrVoidFunction*)&a.xrPerfSettingsSetPerformanceLevelEXT);
    }
    if (a.hasRecommendedRes) {
        xrGetInstanceProcAddr(a.instance, "xrGetRecommendedLayerResolutionMETA", (PFN_xrVoidFunction*)&a.xrGetRecommendedLayerResolutionMETA);
    }
    if (a.hasPassthrough) {
        xrGetInstanceProcAddr(a.instance, "xrCreatePassthroughFB", (PFN_xrVoidFunction*)&a.xrCreatePassthroughFB);
        xrGetInstanceProcAddr(a.instance, "xrPassthroughStartFB", (PFN_xrVoidFunction*)&a.xrPassthroughStartFB);
        xrGetInstanceProcAddr(a.instance, "xrPassthroughPauseFB", (PFN_xrVoidFunction*)&a.xrPassthroughPauseFB);
        xrGetInstanceProcAddr(a.instance, "xrCreatePassthroughLayerFB", (PFN_xrVoidFunction*)&a.xrCreatePassthroughLayerFB);
        xrGetInstanceProcAddr(a.instance, "xrPassthroughLayerResumeFB", (PFN_xrVoidFunction*)&a.xrPassthroughLayerResumeFB);
        xrGetInstanceProcAddr(a.instance, "xrPassthroughLayerPauseFB", (PFN_xrVoidFunction*)&a.xrPassthroughLayerPauseFB);
        a.hasPassthrough = a.xrCreatePassthroughFB && a.xrPassthroughStartFB && a.xrPassthroughPauseFB && a.xrCreatePassthroughLayerFB &&
                           a.xrPassthroughLayerResumeFB && a.xrPassthroughLayerPauseFB;
    }
    vr::setPassthroughAvailable(a.hasPassthrough);
    if (a.hasPerfMetrics) {
        xrGetInstanceProcAddr(a.instance, "xrEnumeratePerformanceMetricsCounterPathsMETA",
                              (PFN_xrVoidFunction*)&a.xrEnumeratePerformanceMetricsCounterPathsMETA);
        xrGetInstanceProcAddr(a.instance, "xrSetPerformanceMetricsStateMETA", (PFN_xrVoidFunction*)&a.xrSetPerformanceMetricsStateMETA);
        xrGetInstanceProcAddr(a.instance, "xrQueryPerformanceMetricsCounterMETA", (PFN_xrVoidFunction*)&a.xrQueryPerformanceMetricsCounterMETA);
        a.hasPerfMetrics = a.xrEnumeratePerformanceMetricsCounterPathsMETA && a.xrSetPerformanceMetricsStateMETA && a.xrQueryPerformanceMetricsCounterMETA;
    }
    port_log("XR layer settings (Super Resolution) ext: %d, recommended layer resolution ext: %d", a.hasLayerSettings, a.hasRecommendedRes);
}

// Asks for Meta's SustainedHigh CPU and GPU level range (the high_clocks
// setting; on by default).  Without it the system keeps the CPU as low as
// its utilization allows: level 2 (1.38 GHz on Quest 3) in gameplay, which
// stretched the frame loop's own work until it missed refreshes.
void requestPerformanceLevels(App& a) {
    if (!a.xrPerfSettingsSetPerformanceLevelEXT || !vr::highClocks()) {
        return;
    }
    XrResult cpu = a.xrPerfSettingsSetPerformanceLevelEXT(a.session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
    XrResult gpu = a.xrPerfSettingsSetPerformanceLevelEXT(a.session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
    port_log("performance levels: CPU and GPU sustained high requested (%d, %d)", (int)cpu, (int)gpu);
}

// Asks for the refresh rate in the settings (120 Hz by default: a whole two
// refreshes per 60 Hz game frame), falling back to 72 Hz.
void requestRefreshRate(App& a) {
    if (!a.xrRequestDisplayRefreshRateFB) {
        return;
    }
    std::string list;
    if (a.xrEnumerateDisplayRefreshRatesFB) {
        uint32_t n = 0;
        if (XR_SUCCEEDED(a.xrEnumerateDisplayRefreshRatesFB(a.session, 0, &n, nullptr)) && n > 0) {
            std::vector<float> rates(n);
            a.xrEnumerateDisplayRefreshRatesFB(a.session, n, &n, rates.data());
            vr::setRefreshRates(rates.data(), (int)n);  // for the settings panel
            for (float r : rates) {
                char buf[16];
                snprintf(buf, sizeof(buf), " %.0f", r);
                list += buf;
            }
        }
    }
    float want = vr::refreshRate();
    a.requestedHz = want;
    XrResult r = a.xrRequestDisplayRefreshRateFB(a.session, want);
    port_log("display refresh rates:%s Hz; requested %.0f Hz: %d", list.c_str(), want, (int)r);
    if (XR_FAILED(r)) {
        a.xrRequestDisplayRefreshRateFB(a.session, 72.0f);
    }
    // The rate now (a change arrives as an event).
    if (a.xrGetDisplayRefreshRateFB && XR_SUCCEEDED(a.xrGetDisplayRefreshRateFB(a.session, &a.displayHz))) {
        port_log("display refresh rate now %.0f Hz", a.displayHz);
    }
}

// The headset's passthrough runs while the passthrough setting wants the
// room shown (and until the room has faded out again).  Meta's docs: a
// paused layer is not submitted, and pausing is how to hide one.
void updatePassthrough(App& a) {
    if (!a.hasPassthrough) {
        return;
    }
    bool want = vr::passthroughWanted() || vr::passthroughShown() > 0.0f;
    if (want == a.passthroughRunning) {
        return;
    }
    if (want) {
        if (a.passthrough == XR_NULL_HANDLE) {
            XrPassthroughCreateInfoFB ci{XR_TYPE_PASSTHROUGH_CREATE_INFO_FB};
            XrResult r = a.xrCreatePassthroughFB(a.session, &ci, &a.passthrough);
            XrPassthroughLayerCreateInfoFB li{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
            li.passthrough = a.passthrough;
            li.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
            XrResult rl = XR_SUCCEEDED(r) ? a.xrCreatePassthroughLayerFB(a.session, &li, &a.passthroughLayer) : r;
            port_log("XR passthrough: feature and layer created (%d, %d)", (int)r, (int)rl);
            if (XR_FAILED(r) || XR_FAILED(rl)) {
                a.hasPassthrough = false;
                vr::setPassthroughAvailable(false);
                return;
            }
        }
        XrResult r = a.xrPassthroughStartFB(a.passthrough);
        XrResult rl = a.xrPassthroughLayerResumeFB(a.passthroughLayer);
        port_log("XR passthrough: started (%d, %d)", (int)r, (int)rl);
        if (XR_FAILED(r) || XR_FAILED(rl)) {
            a.hasPassthrough = false;
            vr::setPassthroughAvailable(false);
            return;
        }
    } else {
        XrResult rl = a.xrPassthroughLayerPauseFB(a.passthroughLayer);
        XrResult r = a.xrPassthroughPauseFB(a.passthrough);
        port_log("XR passthrough: paused (%d, %d)", (int)r, (int)rl);
    }
    a.passthroughRunning = want;
}

XrAction makeAction(App& a, const char* name, XrActionType type, bool bothHands) {
    XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
    ci.actionType = type;
    strcpy(ci.actionName, name);
    strcpy(ci.localizedActionName, name);
    if (bothHands) {
        ci.countSubactionPaths = 2;
        ci.subactionPaths = a.handPath;
    }
    XrAction act;
    XR_CHECK(xrCreateAction(a.actionSet, &ci, &act));
    return act;
}

XrPath path(App& a, const char* s) {
    XrPath p;
    XR_CHECK(xrStringToPath(a.instance, s, &p));
    return p;
}

void suggest(App& a, const char* profile, bool touchPlus) {
    std::vector<XrActionSuggestedBinding> b = {
        {a.moveAction, path(a, "/user/hand/left/input/thumbstick")},
        {a.moveAction, path(a, "/user/hand/right/input/thumbstick")},
        {a.lookAction, path(a, "/user/hand/left/input/thumbstick")},
        {a.lookAction, path(a, "/user/hand/right/input/thumbstick")},
        {a.aAction, path(a, "/user/hand/right/input/a/click")},
        {a.bAction, path(a, "/user/hand/right/input/b/click")},
        {a.xAction, path(a, "/user/hand/left/input/x/click")},
        {a.yAction, path(a, "/user/hand/left/input/y/click")},
        {a.triggerAction, path(a, "/user/hand/left/input/trigger/value")},
        {a.triggerAction, path(a, "/user/hand/right/input/trigger/value")},
        {a.gripAction, path(a, "/user/hand/left/input/squeeze/value")},
        {a.gripAction, path(a, "/user/hand/right/input/squeeze/value")},
        {a.menuAction, path(a, "/user/hand/left/input/menu/click")},
        {a.stickClickAction, path(a, "/user/hand/left/input/thumbstick/click")},
        {a.stickClickAction, path(a, "/user/hand/right/input/thumbstick/click")},
        {a.aimPoseAction, path(a, "/user/hand/left/input/aim/pose")},
        {a.aimPoseAction, path(a, "/user/hand/right/input/aim/pose")},
        {a.hapticAction, path(a, "/user/hand/left/output/haptic")},
        {a.hapticAction, path(a, "/user/hand/right/output/haptic")},
    };
    (void)touchPlus;
    XrInteractionProfileSuggestedBinding s{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    s.interactionProfile = path(a, profile);
    s.suggestedBindings = b.data();
    s.countSuggestedBindings = (uint32_t)b.size();
    XrResult r = xrSuggestInteractionProfileBindings(a.instance, &s);
    port_log("bindings for %s: %d", profile, (int)r);
}

// The Steam Frame controllers: a gamepad split in two.  The right one has A,
// B, X, Y and Menu, the left one the D-pad and View; both have a stick, a
// trigger, a grip and a bumper.  A and B are the Wii Remote's A and B, as
// the game's prompts name them (B also shoots and backs out, like the right
// trigger); X, Y, the right bumper or a flick spin; left trigger Z, left
// grip or bumper C, Menu pause (+), View minus (pause too), right stick the
// D-pad, right stick click first person; the D-pad is the Wii Remote's own.
bool suggestFrame(App& a, const char* squeeze) {
    char left[96], right[96];
    snprintf(left, sizeof(left), "/user/hand/left/input/%s", squeeze);
    snprintf(right, sizeof(right), "/user/hand/right/input/%s", squeeze);
    std::vector<XrActionSuggestedBinding> b = {
        {a.moveAction, path(a, "/user/hand/left/input/thumbstick")},
        {a.moveAction, path(a, "/user/hand/right/input/thumbstick")},
        {a.lookAction, path(a, "/user/hand/left/input/thumbstick")},
        {a.lookAction, path(a, "/user/hand/right/input/thumbstick")},
        {a.aAction, path(a, "/user/hand/right/input/a/click")},
        {a.wiiBAction, path(a, "/user/hand/right/input/b/click")},
        {a.yAction, path(a, "/user/hand/right/input/x/click")},
        {a.yAction, path(a, "/user/hand/right/input/y/click")},
        {a.xAction, path(a, "/user/hand/left/input/view/click")},
        {a.menuAction, path(a, "/user/hand/right/input/menu/click")},
        {a.triggerAction, path(a, "/user/hand/left/input/trigger/value")},
        {a.triggerAction, path(a, "/user/hand/right/input/trigger/value")},
        {a.gripAction, path(a, left)},
        {a.gripAction, path(a, right)},
        {a.bumperAction, path(a, "/user/hand/left/input/bumper/click")},
        {a.bumperAction, path(a, "/user/hand/right/input/bumper/click")},
        {a.stickClickAction, path(a, "/user/hand/left/input/thumbstick/click")},
        {a.stickClickAction, path(a, "/user/hand/right/input/thumbstick/click")},
        {a.dpadUpAction, path(a, "/user/hand/left/input/dpad_up/click")},
        {a.dpadDownAction, path(a, "/user/hand/left/input/dpad_down/click")},
        {a.dpadLeftAction, path(a, "/user/hand/left/input/dpad_left/click")},
        {a.dpadRightAction, path(a, "/user/hand/left/input/dpad_right/click")},
        {a.aimPoseAction, path(a, "/user/hand/left/input/aim/pose")},
        {a.aimPoseAction, path(a, "/user/hand/right/input/aim/pose")},
        {a.hapticAction, path(a, "/user/hand/left/output/haptic")},
        {a.hapticAction, path(a, "/user/hand/right/output/haptic")},
    };
    XrInteractionProfileSuggestedBinding s{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    s.interactionProfile = path(a, "/interaction_profiles/valve/frame_controller");
    s.suggestedBindings = b.data();
    s.countSuggestedBindings = (uint32_t)b.size();
    XrResult r = xrSuggestInteractionProfileBindings(a.instance, &s);
    port_log("bindings for the Steam Frame controllers (grip on %s): %d", squeeze, (int)r);
    return XR_SUCCEEDED(r);
}

void initActions(App& a) {
    a.handPath[0] = path(a, "/user/hand/left");
    a.handPath[1] = path(a, "/user/hand/right");
    XrActionSetCreateInfo ci{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(ci.actionSetName, "gameplay");
    strcpy(ci.localizedActionSetName, "Gameplay");
    XR_CHECK(xrCreateActionSet(a.instance, &ci, &a.actionSet));
    // Both sticks serve both roles: which hand moves Mario and which turns the
    // view depends on left_handed.
    a.moveAction = makeAction(a, "move", XR_ACTION_TYPE_VECTOR2F_INPUT, true);
    a.lookAction = makeAction(a, "look", XR_ACTION_TYPE_VECTOR2F_INPUT, true);
    a.aAction = makeAction(a, "button_a", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
    a.bAction = makeAction(a, "button_b", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
    a.xAction = makeAction(a, "button_x", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
    a.yAction = makeAction(a, "button_y", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
    a.triggerAction = makeAction(a, "trigger", XR_ACTION_TYPE_FLOAT_INPUT, true);
    a.gripAction = makeAction(a, "grip", XR_ACTION_TYPE_FLOAT_INPUT, true);
    a.menuAction = makeAction(a, "menu", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
    a.stickClickAction = makeAction(a, "stick_click", XR_ACTION_TYPE_BOOLEAN_INPUT, true);
    a.aimPoseAction = makeAction(a, "aim_pose", XR_ACTION_TYPE_POSE_INPUT, true);
    a.hapticAction = makeAction(a, "haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT, true);

    if (a.hasTouchPlus) {
        suggest(a, "/interaction_profiles/meta/touch_controller_plus", true);
    }
    suggest(a, "/interaction_profiles/oculus/touch_controller", false);
    if (a.hasFrameController) {
        a.dpadUpAction = makeAction(a, "dpad_up", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
        a.dpadDownAction = makeAction(a, "dpad_down", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
        a.dpadLeftAction = makeAction(a, "dpad_left", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
        a.dpadRightAction = makeAction(a, "dpad_right", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
        a.bumperAction = makeAction(a, "bumper", XR_ACTION_TYPE_BOOLEAN_INPUT, true);
        a.wiiBAction = makeAction(a, "wii_b", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
        // SteamVR has taken the grip as squeeze/value and as grip/value.
        if (!suggestFrame(a, "squeeze/value")) {
            suggestFrame(a, "grip/value");
        }
    }
}

// The eye gaze as a pose action of its own set (XR_EXT_eye_gaze_interaction),
// for the foveation of the eye renders.
void initGazeActions(App& a) {
    if (!a.hasGaze) return;
    XrActionSetCreateInfo ci{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(ci.actionSetName, "eye_gaze");
    strcpy(ci.localizedActionSetName, "Eye gaze");
    if (XR_FAILED(xrCreateActionSet(a.instance, &ci, &a.gazeSet))) return;
    XrActionCreateInfo ac{XR_TYPE_ACTION_CREATE_INFO};
    ac.actionType = XR_ACTION_TYPE_POSE_INPUT;
    strcpy(ac.actionName, "gaze");
    strcpy(ac.localizedActionName, "Gaze");
    XrResult r = xrCreateAction(a.gazeSet, &ac, &a.gazeAction);
    XrActionSuggestedBinding b{a.gazeAction, path(a, "/user/eyes_ext/input/gaze_ext/pose")};
    XrInteractionProfileSuggestedBinding s{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    s.interactionProfile = path(a, "/interaction_profiles/ext/eye_gaze_interaction");
    s.suggestedBindings = &b;
    s.countSuggestedBindings = 1;
    if (XR_SUCCEEDED(r)) r = xrSuggestInteractionProfileBindings(a.instance, &s);
    port_log("bindings for the eye gaze: %d", (int)r);
    if (XR_FAILED(r)) {
        xrDestroyActionSet(a.gazeSet);
        a.gazeSet = XR_NULL_HANDLE;
    }
}

void initSession(App& a) {
    xrgfx::Gfx& gfx = xrgfx::gfx();
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = gfx.sessionBinding();
    sci.systemId = a.system;
    XR_CHECK(xrCreateSession(a.instance, &sci, &a.session));

    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1.0f;
    XR_CHECK(xrCreateReferenceSpace(a.session, &rs, &a.appSpace));
    XR_CHECK(xrCreateReferenceSpace(a.session, &rs, &a.localSpace));
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    XR_CHECK(xrCreateReferenceSpace(a.session, &rs, &a.viewSpace));

    XrSessionActionSetsAttachInfo att{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    XrActionSet sets[2] = {a.actionSet, a.gazeSet};
    att.countActionSets = a.gazeSet != XR_NULL_HANDLE ? 2 : 1;
    att.actionSets = sets;
    XR_CHECK(xrAttachSessionActionSets(a.session, &att));
    if (a.gazeSet != XR_NULL_HANDLE) {
        XrActionSpaceCreateInfo gsci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        gsci.action = a.gazeAction;
        gsci.poseInActionSpace.orientation.w = 1.0f;
        if (XR_FAILED(xrCreateActionSpace(a.session, &gsci, &a.gazeSpace))) a.gazeSpace = XR_NULL_HANDLE;
    }
    for (int h = 0; h < 2; h++) {
        XrActionSpaceCreateInfo asci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        asci.action = a.aimPoseAction;
        asci.subactionPath = a.handPath[h];
        asci.poseInActionSpace.orientation.w = 1.0f;
        XR_CHECK(xrCreateActionSpace(a.session, &asci, &a.aimSpace[h]));
    }

    uint32_t viewCount = 0;
    XR_CHECK(xrEnumerateViewConfigurationViews(a.instance, a.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &viewCount, nullptr));
    viewCount = viewCount > 2 ? 2 : viewCount;
    for (auto& v : a.viewConfig) {
        v.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
    }
    XR_CHECK(xrEnumerateViewConfigurationViews(a.instance, a.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, viewCount, &viewCount, a.viewConfig));

    gfx.sessionCreated(a.session);  // the swapchain formats the runtime offers

    // Eye images: the headset's recommended size times the swapchain scale
    // (the game renders at its dynamic resolution and the composite
    // resamples, see vr_game.cpp).
    float scale = vr::swapchainScale();
    vr::setRecommendedEyeWidth((int)a.viewConfig[0].recommendedImageRectWidth);
    for (int e = 0; e < 2; e++) {
        const XrViewConfigurationView& vc = a.viewConfig[e];
        int32_t w = (int32_t)lroundf(vc.recommendedImageRectWidth * scale);
        int32_t h = (int32_t)lroundf(vc.recommendedImageRectHeight * scale);
        w = w < (int32_t)vc.maxImageRectWidth ? w : (int32_t)vc.maxImageRectWidth;
        h = h < (int32_t)vc.maxImageRectHeight ? h : (int32_t)vc.maxImageRectHeight;
        // Vulkan: two sets in turn (renderEyesVk): a set is rendered while
        // the other is still waited for, and OpenXR allows one waited image
        // per swapchain.
        for (int s = 0; s < (a.vk ? 2 : App::kEyeSets); s++) {
            // Color only: the composite into the swapchain (vr::renderEye)
            // draws without depth.
            gfx.createChain(a.session, xrgfx::ImageKind::Eye, w, h, 1, &a.eyes[s][e]);
        }
        port_log("eye %d swapchains %dx%d (recommended %ux%u, max %ux%u), format 0x%llx", e, w, h, vc.recommendedImageRectWidth,
                 vc.recommendedImageRectHeight, vc.maxImageRectWidth, vc.maxImageRectHeight, (long long)a.eyes[0][e].format);
    }

    // SpaceWarp: per eye, motion vectors (16-bit float, as Meta recommends)
    // and depth with stencil, at the recommended size.
    if (a.hasSpaceWarp && a.vk) {
        port_log("XR SpaceWarp: off with the Vulkan renderer (not implemented there)");
        a.hasSpaceWarp = false;
    }
    if (a.hasSpaceWarp) {
        bool haveMotion = gfx.hasFormat(xrgfx::ImageKind::Motion), haveDepth = gfx.hasFormat(xrgfx::ImageKind::Depth);
        if (!haveMotion || !haveDepth) {
            port_log("XR SpaceWarp: swapchain formats missing (RGBA16F %d, DEPTH24_STENCIL8 %d): off", haveMotion, haveDepth);
            a.hasSpaceWarp = false;
        }
    }
    if (a.hasSpaceWarp) {
        for (int e = 0; e < 2; e++) {
            for (int k = 0; k < 2; k++) {
                Swapchain& sc = k == 0 ? a.motion[e] : a.depth[e];
                gfx.createChain(a.session, k == 0 ? xrgfx::ImageKind::Motion : xrgfx::ImageKind::Depth, (int)a.motionW, (int)a.motionH, 1, &sc);
            }
        }
        vr::setMotionSize((int)a.motionW, (int)a.motionH);
        port_log("XR SpaceWarp: motion vector and depth swapchains %ux%u, %zu images each", a.motionW, a.motionH, a.motion[0].images.size());
    }
}

// The panels with text (the HUD panel, the settings panel) as quad layers
// over the eye layer: one swapchain each at the panel's own size (after
// vr::init, which sizes them).
void initUiLayers(App& a) {
    xrgfx::Gfx& gfx = xrgfx::gfx();
    if (!gfx.hasFormat(xrgfx::ImageKind::Ui)) {
        port_log("XR UI layers: no sRGB swapchain format; the panels stay in the eye images");
        return;
    }
    for (int k = 0; k < vr::kUiLayerCount; k++) {
        Swapchain& sc = a.ui[k];
        int w = 0, h = 0;
        vr::uiLayerSize(k, &w, &h);
        // The virtual screen is often seen smaller than its picture (a
        // distant giant screen): with mipmaps the compositor filters it down
        // instead of skipping texels, which shimmered on fine detail.
        uint32_t mips = 1;
        if (k == vr::kScreenLayer || k == vr::kScreenRightLayer) {
            while ((std::max(w, h) >> mips) > 0) mips++;
        }
        gfx.createChain(a.session, xrgfx::ImageKind::Ui, w, h, mips, &sc);
        port_log("XR UI layer %d: swapchain %dx%d, %u mip levels, %u images", k, sc.width, sc.height, sc.mips, (unsigned)sc.images.size());
    }
    vr::setUiLayers(true);
}

// Turns the runtime's performance counters on and finds the ones used.
void initPerfMetrics(App& a) {
    if (!a.hasPerfMetrics) {
        port_log("XR performance metrics: not available");
        return;
    }
    XrPerformanceMetricsStateMETA state{XR_TYPE_PERFORMANCE_METRICS_STATE_META};
    state.enabled = XR_TRUE;
    if (XR_FAILED(a.xrSetPerformanceMetricsStateMETA(a.session, &state))) {
        port_log("XR performance metrics: could not be turned on");
        a.hasPerfMetrics = false;
        return;
    }
    uint32_t n = 0;
    a.xrEnumeratePerformanceMetricsCounterPathsMETA(a.instance, 0, &n, nullptr);
    std::vector<XrPath> paths(n);
    if (n) a.xrEnumeratePerformanceMetricsCounterPathsMETA(a.instance, n, &n, paths.data());
    std::string names;
    for (XrPath p : paths) {
        char name[XR_MAX_PATH_LENGTH];
        uint32_t len = 0;
        if (XR_FAILED(xrPathToString(a.instance, p, sizeof(name), &len, name))) continue;
        names += ' ';
        names += name;
        if (!strcmp(name, "/perfmetrics_meta/app/gpu_frametime")) a.appGpuPath = p;
        if (!strcmp(name, "/perfmetrics_meta/compositor/gpu_frametime")) a.compositorGpuPath = p;
        if (!strcmp(name, "/perfmetrics_meta/device/gpu_utilization")) a.gpuUtilPath = p;
    }
    port_log("XR performance metrics: %u counters:%s", n, names.c_str());
}

// A counter's value (-1 when unknown).
float queryCounter(App& a, XrPath path, XrPerformanceMetricsCounterUnitMETA* unit = nullptr) {
    if (path == XR_NULL_PATH) return -1.0f;
    XrPerformanceMetricsCounterMETA c{XR_TYPE_PERFORMANCE_METRICS_COUNTER_META};
    if (XR_FAILED(a.xrQueryPerformanceMetricsCounterMETA(a.session, path, &c))) return -1.0f;
    if (unit) *unit = c.counterUnit;
    if (c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_FLOAT_VALUE_VALID_BIT_META) return c.floatValue;
    if (c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_UINT_VALUE_VALID_BIT_META) return (float)c.uintValue;
    return -1.0f;
}

// ---------------------------------------------------------------------------
// Input -> emulated Wii remote + Nunchuk
// ---------------------------------------------------------------------------
bool getBool(App& a, XrAction act, XrPath sub = XR_NULL_PATH) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = act;
    gi.subactionPath = sub;
    XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN};
    xrGetActionStateBoolean(a.session, &gi, &s);
    return s.isActive && s.currentState;
}

float getFloat(App& a, XrAction act, XrPath sub) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = act;
    gi.subactionPath = sub;
    XrActionStateFloat s{XR_TYPE_ACTION_STATE_FLOAT};
    xrGetActionStateFloat(a.session, &gi, &s);
    return s.isActive ? s.currentState : 0.0f;
}

XrVector2f getVec2(App& a, XrAction act, XrPath sub) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = act;
    gi.subactionPath = sub;
    XrActionStateVector2f s{XR_TYPE_ACTION_STATE_VECTOR2F};
    xrGetActionStateVector2f(a.session, &gi, &s);
    return s.isActive ? s.currentState : XrVector2f{0, 0};
}

// One haptic pulse on a hand; the first one's result goes in the log.
void applyHaptic(App& a, XrPath hand, float amplitude, int64_t durationNs) {
    XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
    hi.action = a.hapticAction;
    hi.subactionPath = hand;
    XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
    v.amplitude = amplitude;
    v.duration = durationNs;
    v.frequency = XR_FREQUENCY_UNSPECIFIED;
    XrResult r = xrApplyHapticFeedback(a.session, &hi, (XrHapticBaseHeader*)&v);
    if (!a.hapticLogged) {
        a.hapticLogged = true;
        port_log("haptics: first pulse result %d", (int)r);
    }
}

void updateInput(App& a, XrTime time) {
    XrActiveActionSet active[2] = {{a.actionSet, XR_NULL_PATH}, {a.gazeSet, XR_NULL_PATH}};  // and the eye gaze (foveation)
    XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
    sync.countActiveActionSets = a.gazeSet != XR_NULL_HANDLE ? 2 : 1;
    sync.activeActionSets = active;
    if (XR_FAILED(xrSyncActions(a.session, &sync))) {
        return;
    }

    enum : uint32_t { W_LEFT = 0x0001, W_RIGHT = 0x0002, W_DOWN = 0x0004, W_UP = 0x0008, W_PLUS = 0x0010, W_2 = 0x0100, W_1 = 0x0200,
                      W_B = 0x0400, W_A = 0x0800, W_MINUS = 0x1000, W_Z = 0x2000, W_C = 0x4000, W_HOME = 0x8000 };

    PortPadState pad{};
    pad.connected = 1;
    // The pointing hand (the right one; the left with left_handed) has the
    // Remote: pointer, shoot trigger, view stick, first-person click, spin
    // bumper.  The other has the Nunchuk: Mario's stick, crouch trigger, C.
    const int hm = vr::leftHanded() ? 0 : 1, ho = 1 - hm;
    XrVector2f move = getVec2(a, a.moveAction, a.handPath[ho]);
    pad.stickX = move.x;
    pad.stickY = move.y;
    // Button layout (see docs/CONTROLS.md):
    //   A = jump, right trigger = shoot star bits (B), B, Y or controller shake = spin,
    //   left trigger = crouch (Z), left grip = camera centre (C; the diorama's modifier on the Frame), menu = pause (+),
    //   X = minus, right stick = D-pad (smooth turning: turns and tilts the diorama), stick click = level the diorama's tilt.
    if (getBool(a, a.aAction)) pad.buttons |= W_A;
    if (getFloat(a, a.triggerAction, a.handPath[hm]) > 0.5f) pad.buttons |= W_B;
    if (a.wiiBAction != XR_NULL_HANDLE && getBool(a, a.wiiBAction)) pad.buttons |= W_B;
    if (getFloat(a, a.triggerAction, a.handPath[ho]) > 0.5f) pad.buttons |= W_Z;
    // The left grip is a modifier in the diorama where there is a D-pad (the
    // Frame's, on the left controller): with it the D-pad sets the diorama's
    // height and size and reaches no further, and the grip is not C (the
    // left bumper still is).  Left-handed, C is the right grip and the left
    // grip is free for it.
    const bool gripMod = a.dpadUpAction != XR_NULL_HANDLE && vr::dioramaShown() && getFloat(a, a.gripAction, a.handPath[0]) > 0.6f;
    if (getFloat(a, a.gripAction, a.handPath[ho]) > 0.6f && !(gripMod && ho == 0)) pad.buttons |= W_C;
    // Menu and X are + and -; a press of either also asks for the pause
    // menu (port_input_set), which the game opens at once or as soon as it
    // allows it: on the Wii + or - had to be held for 12 frames, with no A,
    // B or shake.
    if (getBool(a, a.menuAction)) pad.buttons |= W_PLUS;
    if (getBool(a, a.xAction)) pad.buttons |= W_MINUS;
    // The stick's click levels the diorama's tilt (once per click); first
    // person is the D-pad's up.
    {
        bool click = getBool(a, a.stickClickAction, a.handPath[hm]);
        if (click && !a.stickClickHeld) vr::resetTilt();
        a.stickClickHeld = click;
    }
    // Right stick: the D-pad.  In the diorama left/right turn it in steps
    // round Mario (a snap turn behind a blink; its yaw no longer follows the
    // game camera); elsewhere they turn the game camera.  With the
    // invert_camera setting both turn the other way (the game swaps the
    // D-pad's sides for its camera, CameraLocalUtil.cpp): pushing the stick
    // right turns the view to the right.  Up is the first-person view.  A
    // direction engages past 0.7 and releases below 0.4, one press per flick.
    // With smooth turning (smooth_turn) the stick turns and tilts the diorama
    // in proportion to its deflection instead (vr::smoothTurn), and is no
    // D-pad there (up and down stay the D-pad on a menu's list); first person
    // is then the Frame's D-pad up.  Off the diorama it turns the game
    // camera smoothly (vr::cameraTurn).
    XrVector2f look = getVec2(a, a.lookAction, a.handPath[hm]);
    // PETARI_VRSTICK="t0-t1:x,y;...": the view stick held at x, y from t0 to t1
    // s after boot (a test of the real frame loop against the mock runtime).
    if (const char* spec = getenv("PETARI_VRSTICK")) {
        double now = (gBootNs ? (port_host_time_ns() - gBootNs) : 0) / 1e9;
        for (const char* p = spec; p && *p; p = strchr(p, ';') ? strchr(p, ';') + 1 : nullptr) {
            float t0, t1, x, y = 0.0f;
            if (sscanf(p, "%f-%f:%f,%f", &t0, &t1, &x, &y) >= 3 && now >= t0 && now < t1) look = {x, y};
        }
    }
    float lx = fabsf(look.x), ly = fabsf(look.y);
    const bool smooth = vr::smoothTurning();
    const bool tilt = vr::smoothTilting();
    float turnX = 0.0f, tiltY = 0.0f;
    if (a.dpad == 0) {
        if (lx > 0.7f && lx >= ly) {
            if (!smooth) {
                a.dpad = look.x < 0.0f ? W_LEFT : W_RIGHT;
                a.dpadTurned = vr::snapTurn((look.x < 0.0f ? -1 : 1) * (vr::invertCamera() ? -1 : 1));
            }
        } else if (ly > 0.7f && !tilt) {
            a.dpad = look.y > 0.0f ? W_UP : W_DOWN;
        }
    } else if (fmaxf(lx, ly) < 0.4f) {
        a.dpad = 0;
        a.dpadTurned = false;
    }
    if (!a.dpadTurned) pad.buttons |= a.dpad;
    if (smooth && a.dpad != W_UP && a.dpad != W_DOWN) turnX = look.x;
    if (tilt) tiltY = look.y;
    float adjX = 0.0f, adjY = 0.0f;
    float padTurnX = 0.0f;  // the Frame's D-pad left or right held (not with the grip): the game camera's smooth turn
    // The Steam Frame's D-pad: the Wii Remote's, left and right turning the
    // diorama like the right stick.  Bumpers: left centres the camera (C),
    // right spins (below).
    if (a.dpadUpAction != XR_NULL_HANDLE) {
        uint32_t held = getBool(a, a.dpadUpAction) ? W_UP : getBool(a, a.dpadDownAction) ? W_DOWN
                        : getBool(a, a.dpadLeftAction) ? W_LEFT : getBool(a, a.dpadRightAction) ? W_RIGHT : 0;
        if (gripMod) {
            // Height (up, down) and size (right, left); nothing goes on to
            // the game, and what is still held when the grip lets go stays
            // swallowed until it is let go too.
            adjX = held == W_RIGHT ? 1.0f : held == W_LEFT ? -1.0f : 0.0f;
            adjY = held == W_UP ? 1.0f : held == W_DOWN ? -1.0f : 0.0f;
            a.padDpad = held;
            a.padDpadTurned = true;
            a.padDpadSwallowed = held != 0;
        } else {
            if (held == 0) a.padDpadSwallowed = false;
            if (held != a.padDpad) {
                a.padDpadSwallowed = false;
                a.padDpadTurned = (held == W_LEFT || held == W_RIGHT) &&
                                  (smooth || vr::snapTurn((held == W_LEFT ? -1 : 1) * (vr::invertCamera() ? -1 : 1)));
                a.padDpad = held;
            }
            if (!a.padDpadTurned) pad.buttons |= held;
        }
        // Held, left and right turn at a steady 0.7 of the stick's deflection (about 60 degrees a second).
        if (smooth && a.padDpadTurned && !a.padDpadSwallowed && !gripMod && turnX == 0.0f) turnX = held == W_LEFT ? -0.7f : held == W_RIGHT ? 0.7f : 0.0f;
        if (!gripMod) padTurnX = held == W_LEFT ? -0.7f : held == W_RIGHT ? 0.7f : 0.0f;
        if (getBool(a, a.bumperAction, a.handPath[ho])) pad.buttons |= W_C;
    }
    if (smooth) vr::smoothTurn(turnX, tiltY);
    // Elsewhere smooth_turn turns the game camera with the stick (the giant
    // screen, a screen the diorama gives way to, turn_with_camera).  The
    // stick's flicks still reach the game as the D-pad, for pages and menus,
    // but its camera no longer takes them then (CameraLocalUtil.cpp), so the
    // Frame's D-pad left and right, held, turn it too, at 0.7 of the stick's
    // deflection, as they turn the diorama.
    float camX = !smooth && a.dpad != W_UP && a.dpad != W_DOWN ? look.x : 0.0f, camY = look.y;
    if (fabsf(camX) < 0.15f && padTurnX != 0.0f) camX = padTurnX, camY = 0.0f;
    vr::cameraTurn(camX, camY);
    vr::dioramaAdjust(adjX, adjY);

    // Spin: B or Y (X, Y or the bumper on the Steam Frame's controllers), or
    // flicking the pointing controller like a Wii Remote, produces the
    // acceleration spike the game reads as a remote shake (some objects only
    // answer that one); flicking the other controller shakes the Nunchuk,
    // which also spins.
    static int spinFrames = 0, nunSpinFrames = 0;
    if (getBool(a, a.bAction) || getBool(a, a.yAction) ||
        (a.bumperAction != XR_NULL_HANDLE && getBool(a, a.bumperAction, a.handPath[hm]))) {
        spinFrames = 6;
    }
    // A flick (vr_shake.h): faster than spinShakeSpeed at the aim pose, 0.3 s
    // between spins.  None while the pointer works a menu (the pause menu and
    // the settings panel beside it, the game's other pointer menus, the setup
    // screen) or with shake_spin off, nor for 0.3 s after.  The poses are
    // located for the display time the eyes are rendered for, like the
    // pointer's.
    const float shakeSpeed = vr::spinShakeSpeed();
    const bool onMenus = vr::setupActive() || vr::settingsShown() || (gpu::renderer().camera().flags & PORT_GX_CAMERA_POINTER_UI);
    for (int h = 0; h < 2; h++) {
        XrSpaceVelocity vel{XR_TYPE_SPACE_VELOCITY};
        XrSpaceLocation vloc{XR_TYPE_SPACE_LOCATION};
        vloc.next = &vel;
        vr::ShakeSample sample;
        sample.timeNs = time;
        if (XR_SUCCEEDED(xrLocateSpace(a.aimSpace[h], a.appSpace, time, &vloc)) && (vloc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
            sample.valid = true;
            sample.tracked = (vloc.locationFlags & XR_SPACE_LOCATION_POSITION_TRACKED_BIT) != 0;
            sample.pos[0] = vloc.pose.position.x;
            sample.pos[1] = vloc.pose.position.y;
            sample.pos[2] = vloc.pose.position.z;
            sample.velocityValid = (vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) != 0;
            sample.vel[0] = vel.linearVelocity.x;
            sample.vel[1] = vel.linearVelocity.y;
            sample.vel[2] = vel.linearVelocity.z;
        }
        vr::ShakeDetector& d = a.shake[h];
        if (d.update(sample, shakeSpeed, onMenus || shakeSpeed <= 0.0f)) {
            (h == hm ? spinFrames : nunSpinFrames) = 6;
        }
        if (d.takeFirstSeen()) {
            char state[32];
            snprintf(state, sizeof(state), shakeSpeed > 0.0f ? "on at %.2f m/s" : "off", shakeSpeed);
            port_log("vr: shake to spin, %s controller: %s at the aim pose; %s", h ? "right" : "left",
                     d.firstVelocityValid() ? "the runtime's velocity (valid)" : "no valid velocity from the runtime, position differences", state);
        }
        if (d.takeSwitched()) {
            port_log("vr: shake to spin, %s controller: the runtime's velocity stays far below the positions' (%.2f m/s fastest); position differences from now on",
                     h ? "right" : "left", d.peakPositions);
        }
    }
    if (spinFrames > 0) {
        float s = (spinFrames & 1) ? 2.5f : -2.5f;
        pad.accX = s;
        pad.accY = s;
        spinFrames--;
    }
    if (nunSpinFrames > 0) {
        float s = (nunSpinFrames & 1) ? 2.5f : -2.5f;
        pad.nunAccX = s;
        pad.nunAccY = s;
        nunSpinFrames--;
    }

    // Pointer: where the pointing controller's aim ray meets the HUD panel (in
    // the diorama) or the virtual screen (menus).  While it is on the VR
    // settings panel beside the pause menu, the game gets no pointer, and an
    // A press made there goes to the panel.  Which way is down from the
    // controller tilts the Wii remote where the game steers by tilt.
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    xm::Vec3 aimFrom{0, 0, 0}, aimDir{0, 0, 0};
    bool aimOriented = XR_SUCCEEDED(xrLocateSpace(a.aimSpace[hm], a.appSpace, time, &loc)) &&
                       (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
    // Without input focus (SteamVR's menu is open) the runtime still tracks
    // the controller, but the ray is the menu's: ours goes, or it was drawn
    // through the game picture over SteamVR's own.
    bool aimTracked = a.focused && aimOriented && (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT);
    xm::Quat aimQ{loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z, loc.pose.orientation.w};
    if (aimOriented) {
        const xm::Vec3 down{0.0f, -1.0f, 0.0f};  // the app space's: gravity, or the view's down when it is tilted
        pad.tilted = 1;
        pad.downX = xm::dot(down, xm::rotate(aimQ, {1, 0, 0}));
        pad.downY = xm::dot(down, xm::rotate(aimQ, {0, 1, 0}));
        pad.downZ = xm::dot(down, xm::rotate(aimQ, {0, 0, -1}));
    }
    if (aimTracked) {
        aimFrom = {loc.pose.position.x, loc.pose.position.y, loc.pose.position.z};
        aimDir = xm::rotate(aimQ, {0, 0, -1});
        pad.pointerValid = vr::pointerFromRay(aimFrom, aimDir, &pad.pointerX, &pad.pointerY);
    }
    if (aimTracked != a.aimTracked) {
        // A controller that is asleep, set down or out of the cameras' view:
        // the laser goes (rather than freezing where it was) and the game's
        // pointer leaves the screen until it is back.
        a.aimTracked = aimTracked;
        port_log("vr: %s controller aim %s", hm ? "right" : "left", aimTracked ? "tracked again" : a.focused ? "lost" : "handed to the system menu");
        if (!aimTracked) {
            vr::pointerLost();
        }
    }
    if (gScriptCount > 0) {
        portApplyInputScript(gScript, gScriptCount, (int)((port_host_time_ns() - gBootNs) / 1000000), &pad);
    }
    // PETARI_VRAIM="t0-t1:x,y,z[:A];...": from t0 to t1 s after boot the aim
    // comes from a controller held low and to the right, towards stage
    // point x,y,z, with A held for :A (tests of the settings panel).
    if (const char* spec = getenv("PETARI_VRAIM")) {
        double s = (port_host_time_ns() - gBootNs) / 1e9;
        for (const char* p = spec; p && *p; p = strchr(p, ';') ? strchr(p, ';') + 1 : nullptr) {
            float t0, t1, x, y, z;
            char btn = 0;
            int n = sscanf(p, "%f-%f:%f,%f,%f:%c", &t0, &t1, &x, &y, &z, &btn);
            if (n >= 5 && s >= t0 && s < t1) {
                aimFrom = {0.22f, -0.35f, -0.25f};
                aimDir = xm::normalize(xm::Vec3{x, y, z} - aimFrom);
                pad.pointerValid = vr::pointerFromRay(aimFrom, aimDir, &pad.pointerX, &pad.pointerY);
                if (n == 6 && btn == 'A') pad.buttons |= W_A;
            }
        }
    }
    // The setup screen (no game yet) takes the pointer and every click.
    if (vr::setupActive()) {
        float onSetup = vr::setupPointer(aimFrom, aimDir, (pad.buttons & (W_A | W_B)) != 0);
        if (onSetup > 0.0f) {
            vr::setAimLength(onSetup);
        }
        pad.pointerValid = 0;
        pad.buttons = 0;
    }
    // The settings panel takes clicks made with A or the trigger (B).
    float onPanel = vr::settingsPointer(aimFrom, aimDir, (pad.buttons & (W_A | W_B)) != 0);
    if (onPanel > 0.0f) {
        pad.pointerValid = 0;
        vr::setAimLength(onPanel);
    }
    if (vr::settingsOwnsClick()) {
        pad.buttons &= ~(W_A | W_B);
    }
    port_input_set(0, &pad);

    // Rumble -> haptics.  The game switches the Wii Remote's motor on and off
    // (WPADControlMotor); both controllers buzz: short pulses renewed while
    // the motor is on, stopped at once when it goes off, so that a runtime
    // that ignores a pulse's duration can never leave a controller running.
    // haptics = 0 in petari_vr.ini turns this and the pointer ticks off.
    int rumble = vr::haptics() ? port_input_rumble(0) : 0;
    int64_t now = (int64_t)port_host_time_ns();
    if (rumble) {
        if (now >= a.nextRumblePulse) {
            for (int h = 0; h < 2; h++) applyHaptic(a, a.handPath[h], 0.5f, 120000000);  // 120 ms
            a.nextRumblePulse = now + 80000000;
        }
    } else if (a.lastRumble) {
        for (int h = 0; h < 2; h++) {
            XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
            hi.action = a.hapticAction;
            hi.subactionPath = a.handPath[h];
            xrStopHapticFeedback(a.session, &hi);
        }
        a.nextRumblePulse = 0;
    }
    a.lastRumble = rumble;
    // A light tick when the pointer touches a new target or a control of the
    // settings panel (while no rumble).
    bool tick = vr::takePointerTouch();
    tick = vr::settingsTakeTick() || tick;
    tick = vr::setupTakeTick() || tick;
    if (tick && rumble == 0 && vr::haptics()) {
        applyHaptic(a, a.handPath[hm], 0.25f, 15000000);  // 15 ms
    }
}

// The game only runs while the session has input focus.  Coming back to
// gameplay opens the game's pause menu, as the Wii's HOME menu did, but only
// after a real absence: SteamVR sometimes takes focus for a few milliseconds
// (FOCUSED -> VISIBLE -> SYNCHRONIZED and straight back), and opening the
// menu then looked like the settings panel opening by itself.
void updateFocus(App& a) {
    bool focused = a.state == XR_SESSION_STATE_FOCUSED;
    if (focused == a.focused) {
        return;
    }
    a.focused = focused;
    if (!focused) {
        uint32_t flags = gpu::renderer().camera().flags;
        a.pausedInGameplay = (flags & PORT_GX_CAMERA_DIORAMA) && !(flags & PORT_GX_CAMERA_POINTER_UI);
        a.focusLostAt = port_host_time_ns();
        if (a.sessionRunning) {
            for (int h = 0; h < 2; h++) {
                XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
                hi.action = a.hapticAction;
                hi.subactionPath = a.handPath[h];
                xrStopHapticFeedback(a.session, &hi);
            }
        }
        a.lastRumble = 0;
    } else if (a.pausedInGameplay) {
        int64_t away = port_host_time_ns() - a.focusLostAt;
        if (away > 1000000000ll) {
            port_input_request_pause();  // back from the system menu: the game's pause menu
        } else {
            port_log("vr: focus back after %.0f ms: no pause menu", away / 1e6);
        }
        a.pausedInGameplay = false;
    }
    port_set_paused(!focused);
}

// ---------------------------------------------------------------------------
// Frame loop
// ---------------------------------------------------------------------------
// Before the session ends and before it is destroyed: the GPU finishes the
// work submitted so far (the last eye sets, drawn into swapchain images the
// runtime frees with the session), waiting at most 1 s.  Quitting used to
// end the session and the process with that work still running: the kernel
// logged GPU faults (source=CP and CCU) in the same second as the exit, and
// once the GPU hung and the SteamVR compositor lost its device with it.
// One fence after everything on the one queue (Vulkan: the timeline value
// of a last submission, which the runtime's own submissions to that queue
// precede; GLES: a fence sync) covers all of it.
void drainGpu(App& a, const char* before) {
    if (a.session == XR_NULL_HANDLE) return;
    xrgfx::Gfx& gfx = xrgfx::gfx();
    int64_t t0 = port_host_time_ns();
    xrgfx::Fence fence = gfx.submit();
    bool done = gfx.waitFence(fence, 1000000000ll);
    gfx.destroyFence(fence);
    port_log("vr: GPU %s before %s (%.1f ms)", done ? "idle" : "still busy after 1 s", before, (port_host_time_ns() - t0) / 1e6);
}

void handleEvents(App& a, bool& quit) {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(a.instance, &ev) == XR_SUCCESS) {
        switch (ev.type) {
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
            auto* sc = (XrEventDataSessionStateChanged*)&ev;
            a.state = sc->state;
            port_log("XR session state -> %d", (int)a.state);
            updateFocus(a);
            if (a.state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                XR_CHECK(xrBeginSession(a.session, &bi));
                a.sessionRunning = true;
                a.facePlayerDue = true;
                a.faceWatchStart = true;
                requestRefreshRate(a);
                requestPerformanceLevels(a);
            } else if (a.state == XR_SESSION_STATE_STOPPING) {
                drainGpu(a, "xrEndSession");
                xrEndSession(a.session);
                a.sessionRunning = false;
            } else if (a.state == XR_SESSION_STATE_EXITING || a.state == XR_SESSION_STATE_LOSS_PENDING) {
                quit = true;
            }
            break;
        }
        case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
            quit = true;
            break;
        case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING: {
            // The player recentred the view (the Meta button): the screen
            // goes where they face now, once LOCAL has moved.
            auto* rc = (XrEventDataReferenceSpaceChangePending*)&ev;
            port_log("vr: reference space %d changes", (int)rc->referenceSpaceType);
            if (rc->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL) {
                a.facePlayerDue = true;
                a.facePlayerAfter = rc->changeTime;
            }
            break;
        }
        case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB: {
            auto* rc = (XrEventDataDisplayRefreshRateChangedFB*)&ev;
            port_log("display refresh rate %.0f -> %.0f Hz", rc->fromDisplayRefreshRate, rc->toDisplayRefreshRate);
            a.displayHz = rc->toDisplayRefreshRate;
            break;
        }
        case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED: {
            // Controllers put down (hands take over) or picked up again.
            for (int h = 0; h < 2; h++) {
                XrInteractionProfileState ps{XR_TYPE_INTERACTION_PROFILE_STATE};
                char path[XR_MAX_PATH_LENGTH] = "none";
                uint32_t n = 0;
                if (XR_SUCCEEDED(xrGetCurrentInteractionProfile(a.session, a.handPath[h], &ps)) && ps.interactionProfile != XR_NULL_PATH) {
                    xrPathToString(a.instance, ps.interactionProfile, sizeof(path), &n, path);
                }
                port_log("vr: %s hand input profile: %s", h ? "right" : "left", path);
            }
            break;
        }
        default:
            break;
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

// The app's space puts the screen (and the diorama) straight ahead of where
// the player is when a session starts: at launch, and when the headset is
// put back on.  The runtime's LOCAL space alone starts at the pose of the
// player's last recentring, which may point anywhere by the time the game
// starts: the screen came up behind the player.  So on a session's first
// frame with a tracked head pose, the app's space becomes LOCAL moved to the
// head and turned to where it faces (about the vertical only: the floor stays
// level).  The same when the player recentres with the Meta button, once
// LOCAL has moved, and when the head's pose jumps in a session's first
// seconds: a headset just woken up may still be finding its place in the
// room, and takes LOCAL's contents with it when it does.
void setAppSpace(App& a, const XrPosef& poseInLocal) {
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace = poseInLocal;
    XrSpace space = XR_NULL_HANDLE;
    if (XR_FAILED(xrCreateReferenceSpace(a.session, &rs, &space))) {
        return;
    }
    if (a.vk) {
        // Sets rendered in the old space may still go out (renderEyesVk).
        if (a.retiredSpaces[1] != XR_NULL_HANDLE) xrDestroySpace(a.retiredSpaces[1]);
        a.retiredSpaces[1] = a.retiredSpaces[0];
        a.retiredSpaces[0] = a.appSpace;
    } else {
        xrDestroySpace(a.appSpace);
    }
    a.appSpace = space;
}

// The view tilt (screen_tilt, diorama_tilt): the app's space is pitched up
// about the head's position at its origin, so the whole scene (the diorama
// or the screen, the panels, the pointer) is lifted together and the
// controllers stay lined up with it.  Looking straight ahead (or lying
// back) then shows what was below the eyes.
void setTiltedAppSpace(App& a) {
    float tilt = vr::viewTilt();
    float sy = sinf(a.levelYaw * 0.5f), cy = cosf(a.levelYaw * 0.5f);
    float sp = sinf(tilt * 0.5f * 0.017453293f), cp = cosf(tilt * 0.5f * 0.017453293f);
    XrPosef pose{};
    pose.orientation = {cy * sp, sy * cp, -sy * sp, cy * cp};  // the turn about the vertical, then the pitch about the right axis
    pose.position = a.levelPos;
    setAppSpace(a, pose);
    if (tilt != a.tiltApplied) {
        port_log("vr: view tilt %.0f deg", tilt);
    }
    a.tiltApplied = tilt;
}

void dropHeldEye(App& a);

void updateAppSpace(App& a, XrTime time) {
    if (a.levelValid && vr::viewTilt() != a.tiltApplied) {
        setTiltedAppSpace(a);  // changed on the settings panel, or the giant screen switched on or off
        dropHeldEye(a);
    }
    if (a.faceWatchStart) {
        a.faceWatchStart = false;
        a.faceWatchUntil = time + 5000000000ll;
        a.lastHeadValid = false;
    }
    if (!a.facePlayerDue && time >= a.faceWatchUntil) {
        return;
    }
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT |
                                      XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    if (XR_FAILED(xrLocateSpace(a.viewSpace, a.localSpace, time, &loc)) || (loc.locationFlags & need) != need) {
        a.lastHeadValid = false;
        return;  // not tracking yet: the next frame
    }
    // The turn about the vertical, from the head's right axis (level however
    // far the player looks up or down).
    xm::Quat q{loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z, loc.pose.orientation.w};
    xm::Vec3 right = xm::rotate(q, {1.0f, 0.0f, 0.0f});
    float yaw = atan2f(-right.z, right.x);
    // No head turns 30 degrees or moves half a metre from one frame to the
    // next: the tracking jumped.
    if (!a.facePlayerDue && a.lastHeadValid) {
        const XrVector3f& p = loc.pose.position;
        float turned = fabsf(remainderf(yaw - a.lastHeadYaw, 6.2831853f));
        float moved = sqrtf((p.x - a.lastHeadPos.x) * (p.x - a.lastHeadPos.x) + (p.y - a.lastHeadPos.y) * (p.y - a.lastHeadPos.y) +
                            (p.z - a.lastHeadPos.z) * (p.z - a.lastHeadPos.z));
        if (turned > 0.52f || moved > 0.5f) {
            port_log("vr: the head's pose jumped %.0f deg and %.2f m in a frame: tracking settled", turned * 57.29578f, moved);
            a.facePlayerDue = true;
        }
    }
    a.lastHeadValid = true;
    a.lastHeadYaw = yaw;
    a.lastHeadPos = loc.pose.position;
    if (!a.facePlayerDue || time < a.facePlayerAfter) {
        return;
    }
    a.facePlayerDue = false;
    a.levelValid = true;
    a.levelYaw = yaw;
    a.levelPos = loc.pose.position;
    setTiltedAppSpace(a);
    dropHeldEye(a);
    // The head in the new space, for the log: straight ahead at its origin.
    float now = 0.0f;
    XrSpaceLocation check{XR_TYPE_SPACE_LOCATION};
    if (XR_SUCCEEDED(xrLocateSpace(a.viewSpace, a.appSpace, time, &check)) && (check.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
        xm::Quat c{check.pose.orientation.x, check.pose.orientation.y, check.pose.orientation.z, check.pose.orientation.w};
        xm::Vec3 r = xm::rotate(c, {1.0f, 0.0f, 0.0f});
        now = atan2f(-r.z, r.x) * 57.29578f;
    }
    port_log("vr: the view starts where the player faces: %.0f deg round from the runtime's own, head at %.2f %.2f %.2f m there (now %.1f deg off "
             "straight ahead)",
             yaw * 57.29578f, a.levelPos.x, a.levelPos.y, a.levelPos.z, now);
}

// Eye poses and fields of view at `time`.
void locateViews(App& a, XrTime time, XrView views[2]) {
    views[0] = {XR_TYPE_VIEW};
    views[1] = {XR_TYPE_VIEW};
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = time;
    li.space = a.appSpace;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    uint32_t n = 0;
    XR_CHECK(xrLocateViews(a.session, &li, &vs, 2, &n, views));
    // The view margin: wider fields of view, from which the projection, the
    // game's culling and the field of view given to the compositor follow.
    float margin = vr::viewMargin();
    if (margin > 0.0f) {
        for (int e = 0; e < 2; e++) {
            XrFovf& f = views[e].fov;
            for (float* angle : {&f.angleLeft, &f.angleRight, &f.angleUp, &f.angleDown}) {
                *angle = atanf(tanf(*angle) * (1.0f + margin));
            }
        }
    }
}

vr::EyeInfo eyeInfo(const App& a, const XrView& v, int e) {
    vr::EyeInfo eye;
    eye.proj = xm::projectionFov(v.fov.angleLeft, v.fov.angleRight, v.fov.angleUp, v.fov.angleDown, vr::kNearZ, vr::kFarZ);
    xm::Quat q{v.pose.orientation.x, v.pose.orientation.y, v.pose.orientation.z, v.pose.orientation.w};
    xm::Vec3 p{v.pose.position.x, v.pose.position.y, v.pose.position.z};
    eye.view = xm::inversePose(q, p);
    eye.position = p;
    eye.orientation = q;
    eye.width = a.eyes[0][e].width;
    eye.height = a.eyes[0][e].height;
    return eye;
}

vr::FrameInfo frameInfo(const App& a, const XrView views[2], XrTime time) {
    vr::FrameInfo frame{};
    frame.time = (double)time * 1e-9;
    for (int e = 0; e < 2; e++) {
        const XrFovf& f = views[e].fov;
        float tx = fmaxf(fabsf(tanf(f.angleLeft)), fabsf(tanf(f.angleRight)));
        float ty = fmaxf(fabsf(tanf(f.angleUp)), fabsf(tanf(f.angleDown)));
        frame.cullTanX = fmaxf(frame.cullTanX, tx);
        frame.cullTanY = fmaxf(frame.cullTanY, ty);
        frame.eyes[e] = eyeInfo(a, views[e], e);
    }
    return frame;
}

// PETARI_VRSHOT_MS=<ms> (petari_debug.env): every that many ms, both eyes
// of a rendered set are saved side by side, at half size, to
// <files>/vrshots/shot_NNN_fFRAME.png, to see the headset's picture from a
// PC; with SpaceWarp, the left eye's motion vectors go to
// shot_NNN_fFRAME_mv.png (see vr::motionDebugImage), and the virtual
// screen's layers, which are not in the eye images, to
// shot_NNN_fFRAME_screen.png (the next picture drawn for them; a stereo
// pair as _screenL.png and _screenR.png).  The read-back stalls the frame
// loop a little each time.
std::string gShotDir;
int64_t gShotIntervalNs = 0, gShotNextAt = 0;
int gShotIndex = 0;
std::string gShotScreenBase;  // the last shot's file name without ".png"
bool gShotScreenDue[2] = {false, false};  // the screen's layers still to save for it: left / both eyes, right

// Saves the screen layer picture just drawn into `image`, if one is due.
void maybeSaveScreenShot(int k, const vr::UiLayer& l, const gpu::EfbTarget& image, int w, int h) {
    int side = k == vr::kScreenRightLayer ? 1 : 0;
    if (!gShotScreenDue[side]) {
        return;
    }
    gShotScreenDue[side] = false;
    if (l.eye == vr::kBothEyes) gShotScreenDue[1] = false;
    std::shared_ptr<std::vector<unsigned char>> px(new std::vector<unsigned char>((size_t)w * h * 4));
    vrdraw::draw().readPixels(image, w, h, px->data());
    std::string file = gShotScreenBase + (l.eye == vr::kBothEyes ? "_screen.png" : side ? "_screenR.png" : "_screenL.png");
    PortHostAllocScope hostAlloc;
    std::thread([px, w, h, file] {
        PortHostAllocScope scope;
        for (size_t i = 3; i < px->size(); i += 4) (*px)[i] = 255;
        port_headless_write_png(file.c_str(), px->data(), w, h);
    }).detach();
}

void maybeSaveShot(App& a, const Swapchain* eyes, const XrExtent2Di* rect, const uint32_t idx[2], gpu::TexHandle motionTex = 0) {
    if (gShotIntervalNs <= 0 || port_host_time_ns() < gShotNextAt) {
        return;
    }
    gShotNextAt = port_host_time_ns() + gShotIntervalNs;
    int w = rect[0].width, h = rect[0].height;  // the part rendered
    std::shared_ptr<std::vector<unsigned char>> px(new std::vector<unsigned char>((size_t)w * h * 8));
    for (int e = 0; e < 2; e++) {
        vrdraw::draw().readPixels(eyes[e].images[idx[e]], w, h, px->data() + (size_t)e * w * h * 4);
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/shot_%03d_f%llu.png", gShotDir.c_str(), gShotIndex++, (unsigned long long)gpu::renderer().frameNumber());
    std::string file = path;
    gShotScreenBase = file.substr(0, file.size() - 4);
    gShotScreenDue[0] = gShotScreenDue[1] = true;
    PortHostAllocScope hostAlloc;
    if (motionTex) {
        std::shared_ptr<std::vector<unsigned char>> mv(new std::vector<unsigned char>());
        std::string summary;
        vr::motionDebugImage(motionTex, mv.get(), &summary);
        std::string mvFile = file.substr(0, file.size() - 4) + "_mv.png";
        port_log("vr: %s: %s", mvFile.c_str(), summary.c_str());
        int mw = (int)a.motionW, mh = (int)a.motionH;
        std::thread([mv, mw, mh, mvFile] {
            PortHostAllocScope scope;
            port_headless_write_png(mvFile.c_str(), mv->data(), mw, mh);
        }).detach();
    }
    std::thread([px, w, h, file] {
        PortHostAllocScope scope;
        // Half size, left eye then right eye, rows bottom up as the PNG
        // writer takes them.
        int hw = w / 2, hh = h / 2;
        std::vector<unsigned char> out((size_t)hw * 2 * hh * 4);
        for (int e = 0; e < 2; e++) {
            const unsigned char* src = px->data() + (size_t)e * w * h * 4;
            for (int y = 0; y < hh; y++) {
                const unsigned char* r0 = src + (size_t)(2 * y) * w * 4;
                const unsigned char* r1 = src + (size_t)(2 * y + 1) * w * 4;
                unsigned char* d = out.data() + ((size_t)y * hw * 2 + (size_t)e * hw) * 4;
                for (int x = 0; x < hw; x++) {
                    for (int c = 0; c < 3; c++) {
                        d[x * 4 + c] = (unsigned char)((r0[x * 8 + c] + r0[x * 8 + 4 + c] + r1[x * 8 + c] + r1[x * 8 + 4 + c] + 2) / 4);
                    }
                    d[x * 4 + 3] = 255;
                }
            }
        }
        port_headless_write_png(file.c_str(), out.data(), hw * 2, hh);
    }).detach();
}

uint32_t acquireImage(Swapchain& sc) {
    xrgfx::Gfx& gfx = xrgfx::gfx();
    uint32_t idx = gfx.acquire(sc);
    gfx.wait(sc);
    return idx;
}

// SteamVR on the Steam Frame reads a GLES swapchain image as soon as it is
// released, finished or not (Quest's runtime waits for the GPU by itself).
// In the paired refreshes the right eye, released right after its draws
// were queued, showed half-drawn and jittered, while the left eye, held
// for a refresh, was fine; so both eyes are now released on the refresh
// after they were rendered (showRendered), by which time the GPU has long
// finished them, and a fence confirms it.  Where a set goes out in the
// refresh it was rendered in (the unpaired path), the CPU waits for the
// GPU instead; PETARI_NO_GPU_WAIT=1 turns that off, to compare.
void finishGpu() {
#ifndef __ANDROID__
    static const bool off = getenv("PETARI_NO_GPU_WAIT") != nullptr;
    if (!off) xrgfx::gfx().finish();
#endif
}

void releaseImage(Swapchain& sc) { xrgfx::gfx().release(sc); }

// Gives up a half-rendered game frame (the display left 120 Hz, or the
// session stopped rendering): its set is never submitted.
void dropHeldEye(App& a) {
    if (a.heldSet >= 0) {
        releaseImage(a.eyes[a.heldSet][0]);
        a.heldSet = -1;
    }
    a.renderDue = false;
}

// The game's retrace in the first step, as upstream has it (16 ms for a game
// frame).  PETARI_RETRACE_STEP=2 raises it in the second step instead: the
// frame picked up is 8 ms fresher (a refresh less latency), but the game has
// 8 ms for a frame and its occasional 10-19 ms frames are then shown twice,
// which on the Frame read as jitter.
bool retraceInFirstStep() {
    static const bool second = getenv("PETARI_RETRACE_STEP") && atoi(getenv("PETARI_RETRACE_STEP")) == 2;
    return !second;
}

// The set finished on the last refresh (both eyes rendered, images still
// acquired): released, once the GPU is done with it, and put on show.
void showRendered(App& a) {
    if (a.renderedSet < 0) return;
    if (a.renderedFence) {
        // Normally long signalled; a wait here is a GPU running a refresh behind.
        int64_t t0 = port_host_time_ns();
        a.fenceGapNs += t0 - a.renderedFenceAt;
        if (!xrgfx::gfx().waitFence(a.renderedFence, 0)) {
            a.fenceWaits++;
            xrgfx::gfx().waitFence(a.renderedFence, 50000000);
            int64_t waited = port_host_time_ns() - t0;
            a.fenceWaitNs += waited;
            if (waited > a.fenceWaitMaxNs) a.fenceWaitMaxNs = waited;
        }
        a.fenceChecks++;
        xrgfx::gfx().destroyFence(a.renderedFence);
        a.renderedFence = 0;
    }
    releaseImage(a.eyes[a.renderedSet][0]);
    releaseImage(a.eyes[a.renderedSet][1]);
    a.shownSet = a.renderedSet;
    a.renderedSet = -1;
}

// The same set given up unshown (the display left 120 Hz, or the session
// stopped rendering).
void discardRendered(App& a) {
    if (a.renderedSet < 0) return;
    if (a.renderedFence) {
        xrgfx::gfx().destroyFence(a.renderedFence);
        a.renderedFence = 0;
    }
    releaseImage(a.eyes[a.renderedSet][0]);
    releaseImage(a.eyes[a.renderedSet][1]);
    a.renderedSet = -1;
}

// Renders both eyes of the current game frame into swapchain set `s`.  The
// two images are released together, so whenever the compositor looks at
// the set, both eyes show the same game frame.
void renderPair(App& a, int s, const vr::FrameInfo& frame, const XrView views[2]) {
    uint32_t idx[2] = {0, 0};
    for (int e = 0; e < 2; e++) {
        idx[e] = acquireImage(a.eyes[s][e]);
    }
    for (int e = 0; e < 2; e++) {
        Swapchain& sc = a.eyes[s][e];
        vr::Extent used = vr::renderEye(e, frame, sc.images[idx[e]], sc.width, sc.height);
        a.setRect[s][e] = {used.width, used.height};
        a.setPose[s][e] = views[e].pose;
        a.setFov[s][e] = views[e].fov;
    }
    maybeSaveShot(a, a.eyes[s], a.setRect[s], idx);
    finishGpu();
    for (int e = 0; e < 2; e++) {
        releaseImage(a.eyes[s][e]);
    }
}

// ---------------------------------------------------------------------------
// The frame loop on Vulkan.  SteamVR on the Frame shows a released image at
// once, finished or not, so an image is released only after the GPU
// has finished it.  SteamVR's xrWaitFrame returns about one refresh before
// the display time (measured: one vsync from poses to photons for a fast app), too
// little to render both eyes and wait for them within the refresh they are
// shown in.  So every set is rendered on one refresh for the next one's
// display time and released on that next refresh:
//   on a refresh: the set rendered on the last refresh is waited for (the GPU
//     had the refresh in between), released and submitted with exactly the
//     poses and fields of view it was rendered with; then one xrLocateViews
//     for the next refresh's display time, the newest game frame, both eyes
//     recorded into one command buffer from those views and submitted.
// No image is held longer than that one refresh and the right eye is never
// rendered apart from the left (an earlier paired scheme did both, and the
// right eye landed at a random offset).
// At 120 Hz the game runs at 60 frames a second (its retrace every second
// refresh) and the eyes are rendered on every refresh, from that refresh's
// head pose and the newest game frame ("every refresh"), while the GPU keeps
// up: a pair costs 4.5 to 8 ms on the headset beside the compositor's
// 1 ms, against 8.3 ms.  When more than 5 % of the sets of the last 2 s
// missed their display (went out with a later display time than they were
// rendered for) while the GPU was busy (over 75 % of a refresh: late sets
// beside a GPU with room are the game thread's), or both eyes took over 85 % of
// a refresh on the GPU with the dynamic resolution at its lowest, only
// the refresh that picks up a game frame renders, and the one in between
// shows its set again for the compositor to reproject ("every second
// refresh"); back to every refresh after 10 s with at most 1 % of the sets
// missed and the eyes under 75 % of a refresh.
// PETARI_VKPACE=every|second fixes either.  At other refresh rates every
// refresh renders, and the game keeps its own clock.
// ---------------------------------------------------------------------------

// Pose check of a set going on show: its views against a locate at the
// display time it is first shown at (a recurrence of an eye landing apart
// from the other shows here without a headset).
void notePoses(App& a, const App::VkSet& set, XrTime displayTime) {
    XrView now[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = displayTime;
    li.space = set.space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    uint32_t n = 0;
    if (XR_FAILED(xrLocateViews(a.session, &li, &vs, 2, &n, now)) || n < 2) return;
    a.poseSets++;
    double dt = fabs((double)(set.time - displayTime)) / 1e6;
    a.poseOnTime += dt < 0.5;
    a.poseDtSum += dt;
    a.poseDtMax = fmax(a.poseDtMax, dt);
    for (int e = 0; e < 2; e++) {
        const XrVector3f& p = set.pose[e].position;
        const XrVector3f& q = now[e].pose.position;
        double d = sqrt((p.x - q.x) * (p.x - q.x) + (p.y - q.y) * (p.y - q.y) + (p.z - q.z) * (p.z - q.z)) * 1000.0;
        const XrQuaternionf& r = set.pose[e].orientation;
        const XrQuaternionf& s = now[e].pose.orientation;
        // The angle between them from the chord (|r - s| = 2 sin(angle / 4)),
        // exact for small angles where acos of the dot product is not.
        double sg = r.x * s.x + r.y * s.y + r.z * s.z + r.w * s.w < 0.0 ? -1.0 : 1.0;
        double cx = r.x - sg * s.x, cy = r.y - sg * s.y, cz = r.z - sg * s.z, cw = r.w - sg * s.w;
        double ang = 4.0 * asin(fmin(1.0, 0.5 * sqrt(cx * cx + cy * cy + cz * cz + cw * cw))) * 57.29578;
        a.posePosSum[e] += d;
        a.posePosMax[e] = fmax(a.posePosMax[e], d);
        a.poseAngSum[e] += ang;
        a.poseAngMax[e] = fmax(a.poseAngMax[e], ang);
    }
    const XrVector3f& l = set.pose[0].position;
    const XrVector3f& r = set.pose[1].position;
    double ipd = sqrt((l.x - r.x) * (l.x - r.x) + (l.y - r.y) * (l.y - r.y) + (l.z - r.z) * (l.z - r.z)) * 1000.0;
    a.poseIpdMin = fmin(a.poseIpdMin, ipd);
    a.poseIpdMax = fmax(a.poseIpdMax, ipd);
    int64_t t = port_host_time_ns();
    if (t - a.poseLogAt >= 5000000000ll) {
        if (a.poseLogAt) {
            int k = a.poseSets;
            port_log("vr: views of %d sets: %d for the display time they went out at (off %.2f ms avg, %.2f max); against a locate then: left eye "
                     "%.2f mm %.3f deg avg, %.2f mm %.3f deg max; right eye %.2f mm %.3f deg avg, %.2f mm %.3f deg max; eye distance %.2f-%.2f mm",
                     k, a.poseOnTime, a.poseDtSum / k, a.poseDtMax, a.posePosSum[0] / k, a.poseAngSum[0] / k, a.posePosMax[0], a.poseAngMax[0],
                     a.posePosSum[1] / k, a.poseAngSum[1] / k, a.posePosMax[1], a.poseAngMax[1], a.poseIpdMin, a.poseIpdMax);
            port_log("vr: Vulkan pacing now: new eyes %s; %d sets in the last 5 s; a refresh's work %.2f ms avg %.2f max; waits for the GPU over "
                     "1 ms: %d at a release (%.1f ms), %d while recording (%.1f ms)",
                     a.vkEvery || !a.paired ? "every refresh" : "every second refresh", k, a.workCount ? a.workSumNs / 1e6 / a.workCount : 0.0,
                     a.workMaxNs / 1e6, a.waitRefreshes, a.waitNs / 1e6, a.stallRefreshes, a.stallNs / 1e6);
            if (a.bfiLit + a.bfiDark > 0) {
                port_log("vr: black frame insertion: %d sets lit, %d black, %d lit but late (a black refresh shown again in their place)", a.bfiLit,
                         a.bfiDark, a.bfiLateLit);
            }
            a.bfiLit = a.bfiDark = a.bfiLateLit = 0;
            a.workSumNs = a.workMaxNs = 0;
            a.workCount = 0;
            a.waitRefreshes = a.stallRefreshes = 0;
            a.waitNs = a.stallNs = 0;
        }
        a.poseLogAt = t;
        a.poseSets = a.poseOnTime = 0;
        a.poseDtSum = a.poseDtMax = 0.0;
        for (int e = 0; e < 2; e++) a.posePosSum[e] = a.posePosMax[e] = a.poseAngSum[e] = a.poseAngMax[e] = 0.0;
        a.poseIpdMin = 1e9;
        a.poseIpdMax = 0.0;
    }
}

// UI layer images whose work has finished go back to the runtime.
void releaseUiVk(App& a, bool* list) {
    for (int k = 0; k < vr::kUiLayerCount; k++) {
        if (!list[k]) continue;
        releaseImage(a.ui[k]);
        list[k] = false;
        a.uiHasImage[k] = true;
    }
}


// The pending set (and the UI layer images recorded with it) released once
// the GPU has finished it, and on show from this refresh.  Returns whether
// the set missed its display: it goes out with a later display time than the
// one it was rendered for (the frame loop lost a refresh on the way).  A wait
// for the GPU here or while recording is no miss as long as the refresh
// still makes its display (T5: sets waited 1.5 ms and more in a quarter of
// the refreshes while the compositor reused 0.8 % of the frames).
// `due`: its display time has come (the second refresh of a game frame), so a GPU not
// done by now counts as a set not finished when due.
// The pending set (and the UI layer images recorded with it) released once
// the GPU has finished it, and on show from this refresh.  `due`: its
// display time has come, so a GPU not done by now counts as a set not
// finished when due.  Returns whether it was late (kLateWaitNs).
bool showPendingVk(App& a, XrTime displayTime, bool due) {
    App::VkSet& p = a.vkPending;
    if (!p.valid) return false;
    xrgfx::Gfx& gfx = xrgfx::gfx();
    if (!p.submitted) {
        p.fence = gfx.submit();
        p.submittedAt = port_host_time_ns();
        p.submitted = true;
    }
    int64_t t0 = port_host_time_ns();
    if (due) {
        a.fenceGapNs += t0 - p.submittedAt;
        a.fenceChecks++;
    }
    // PETARI_NO_GPU_WAIT=1: no wait here (a test of the check in xrgfx release).
    static const bool noWait = getenv("PETARI_NO_GPU_WAIT") != nullptr;
    int64_t waited = 0;
    if (!gfx.waitFence(p.fence, 0) && !noWait) {
        gfx.waitFence(p.fence, 1000000000);
        waited = port_host_time_ns() - t0;
        if (due) {
            a.fenceWaits++;
            a.fenceWaitNs += waited;
            if (waited > a.fenceWaitMaxNs) a.fenceWaitMaxNs = waited;
        }
    }
    for (int e = 0; e < 2; e++) {
        releaseImage(a.eyes[p.set][e]);
        a.setPose[p.set][e] = p.pose[e];
        a.setFov[p.set][e] = p.fov[e];
        a.setRect[p.set][e] = p.rect[e];
    }
    releaseUiVk(a, a.uiPending);
    a.shownSet = p.set;
    a.shownSpace = p.space;
    if (due) notePoses(a, p, displayTime);
    p.valid = false;
    // Waits for the GPU while this refresh's work was recorded count too
    // (a command buffer still in use).
    int64_t stall = gfx.takeRecordingStallNs();
    if (stall > 1000000) {
        a.stallRefreshes++;
        a.stallNs += stall;
    }
    if (waited > 1000000) {
        a.waitRefreshes++;
        a.waitNs += waited;
    }
    float refreshMs = a.displayHz > 0.0f ? 1000.0f / a.displayHz : 8.33f;
    return due && (double)(displayTime - p.time) > refreshMs * 0.5e6;
}

// Every refresh or every second refresh at 120 Hz (see above), from the sets
// not finished a refresh after their submission.
void updatePaceVk(App& a, bool late) {
    static const char* fixed = getenv("PETARI_VKPACE");
    if (fixed && (!strcmp(fixed, "every") || !strcmp(fixed, "second"))) {
        bool every = !strcmp(fixed, "every");
        if (every != a.vkEvery || !a.vkPaceLogged) {
            port_log("vr: Vulkan pacing: new eyes %s (PETARI_VKPACE=%s)", every ? "every refresh" : "every second refresh", fixed);
        }
        a.vkEvery = every;
        a.vkPaceLogged = true;
        return;
    }
    if (!a.vkPaceLogged) {
        port_log("vr: Vulkan pacing: new eyes every refresh while the GPU keeps up, else every second refresh");
        a.vkPaceLogged = true;
    }
    // PETARI_VKTEST_LATE=<s>: for that many seconds after boot every set
    // counts as late (a test of the switch to every second refresh and back).
    static const double testLate = getenv("PETARI_VKTEST_LATE") ? atof(getenv("PETARI_VKTEST_LATE")) : 0.0;
    if (testLate > 0.0 && port_host_time_ns() - gBootNs < (int64_t)(testLate * 1e9)) late = true;
    a.vkWinSets++;
    a.vkWinLate += late;
    int64_t now = port_host_time_ns();
    // The GPU's measure too: both eyes against the refresh, beside the
    // compositor (about 1 ms of each 8.3 ms refresh on the Frame).
    float refreshMs = a.displayHz > 0.0f ? 1000.0f / a.displayHz : 8.33f;
    if (a.vkEvery && a.vkWinSets >= 240) {
        int eyes = 0;
        float pair = 2.0f * vr::recentEyeGpuMs(&eyes);
        // A full GPU gives up a refresh only once the resolution is as low as
        // it goes (until then the dynamic resolution lowers it).  Late sets
        // with the GPU under what lets the pacing return (75 % of a refresh)
        // are the game thread's or a load's, which rendering half as often
        // does not help, and it would come straight back: they do not count.
        bool gpuFull = eyes >= 60 && pair > 0.85f * refreshMs && vr::renderScaleAtMin();
        bool gpuLate = eyes < 60 || pair > 0.75f * refreshMs;
        if ((a.vkWinLate > 12 && gpuLate) || gpuFull) {
            port_log("vr: Vulkan pacing: new eyes every second refresh (60 Hz): %d of the last %d sets missed their display, both eyes %.1f ms of GPU a refresh "
                     "(%.1f ms the limit)",
                     a.vkWinLate, a.vkWinSets, pair, 0.85f * refreshMs);
            a.vkEvery = false;
            a.vkModeAt = now;
        }
        a.vkWinSets = a.vkWinLate = 0;
    } else if (!a.vkEvery && a.vkWinSets >= 600) {
        int eyes = 0;
        float pair = 2.0f * vr::recentEyeGpuMs(&eyes);
        if (a.vkWinLate <= 6 && (eyes < 60 || pair < 0.75f * refreshMs) && now - a.vkModeAt >= 10000000000ll) {
            port_log("vr: Vulkan pacing: new eyes every refresh again: %d of the last %d sets missed their display, both eyes %.1f ms of GPU", a.vkWinLate, a.vkWinSets,
                     pair);
            a.vkEvery = true;
            a.vkModeAt = now;
        }
        a.vkWinSets = a.vkWinLate = 0;
    }
}

// At the end of a session: how shake to spin went, per controller (the
// fastest flick outside menus, by the runtime's velocity and by the
// positions; 0 for none).
void logShakeSummary(App& a) {
    char hands[2][160];
    for (int h = 0; h < 2; h++) {
        const vr::ShakeDetector& d = a.shake[h];
        snprintf(hands[h], sizeof(hands[h]), "%s %d spins, %d ignored on menus, fastest %.2f m/s by the runtime and %.2f by the positions%s",
                 h ? "right" : "left", d.spins, d.ignored, d.peakRuntime, d.peakPositions, d.usingPositions() ? " (positions used)" : "");
    }
    char state[32];
    float speed = vr::spinShakeSpeed();
    snprintf(state, sizeof(state), speed > 0.0f ? "on at %.2f m/s" : "off", speed);
    port_log("vr: shake to spin (%s at the end): %s; %s", state, hands[1], hands[0]);
}

// The laser between the game's input updates: the controller's aim pose at
// the display time the eyes are rendered for (as updateInput locates it), from
// the pointing hand.
void updateAimVk(App& a, XrTime time) {
    static const bool scripted = getenv("PETARI_VRAIM") != nullptr;
    if (scripted) return;
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    if (XR_FAILED(xrLocateSpace(a.aimSpace[vr::leftHanded() ? 0 : 1], a.appSpace, time, &loc)) || (loc.locationFlags & need) != need) return;
    xm::Quat q{loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z, loc.pose.orientation.w};
    vr::updateAimPose({loc.pose.position.x, loc.pose.position.y, loc.pose.position.z}, xm::rotate(q, {0, 0, -1}));
}

// Where the eyes look at `time`, per eye in its normalized device
// coordinates (frame.gaze), when the eye tracker has a gaze then.  Logs every
// 10 s how many refreshes had one.
void locateGaze(App& a, XrTime time, vr::FrameInfo& frame) {
    frame.gazeValid = false;
    if (a.gazeSpace == XR_NULL_HANDLE) return;
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    bool ok = XR_SUCCEEDED(xrLocateSpace(a.gazeSpace, a.appSpace, time, &loc)) && (loc.locationFlags & need) == need;
    if (ok) {
        xm::Quat q{loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z, loc.pose.orientation.w};
        xm::Vec3 d = xm::rotate(q, {0.0f, 0.0f, -1.0f});
        for (int e = 0; e < 2 && ok; e++) {
            // The gaze direction through the eye's projection (a direction:
            // the eye's position does not matter).
            const xm::Quat& o = frame.eyes[e].orientation;
            xm::Vec3 v = xm::rotate(xm::Quat{-o.x, -o.y, -o.z, o.w}, d);
            const float* m = frame.eyes[e].proj.m;
            float cx = m[0] * v.x + m[4] * v.y + m[8] * v.z, cy = m[1] * v.x + m[5] * v.y + m[9] * v.z, cw = m[3] * v.x + m[7] * v.y + m[11] * v.z;
            if (cw <= 1e-4f) {
                ok = false;
                break;
            }
            frame.gaze[e][0] = fminf(2.0f, fmaxf(-2.0f, cx / cw));
            frame.gaze[e][1] = fminf(2.0f, fmaxf(-2.0f, cy / cw));
        }
    }
    frame.gazeValid = ok;
    a.gazeSamples += ok;
    a.gazeMisses += !ok;
    int64_t t = port_host_time_ns();
    if (t - a.gazeLogAt > 10000000000ll) {
        if (a.gazeLogAt || ok) {
            port_log("vr: eye gaze in %d of %d refreshes (left eye at %.2f %.2f)", a.gazeSamples, a.gazeSamples + a.gazeMisses, frame.gaze[0][0],
                     frame.gaze[0][1]);
        }
        a.gazeLogAt = t;
        a.gazeSamples = a.gazeMisses = 0;
    }
}

// The eyes of a refresh on Vulkan (see above): a new set into vkNew, for the
// next refresh's display time; the set of the last refresh goes out in
// finishFrameVk, after this one's work is submitted (the GPU finishes it
// meanwhile).
void renderEyesVk(App& a, const XrFrameState& fs, XrDuration refresh, XrDuration period, bool paired) {
    if (!fs.shouldRender) {
        updateInput(a, fs.predictedDisplayTime);
        return;
    }
    bool every = !paired || a.vkEvery;
    vr::setHalfRate(!every);
    if (!every && a.vkPending.valid) {
        // Every second refresh: this one puts out the set of the last.  The
        // game starts its next frame here with PETARI_RETRACE_STEP=2.
        if (gBooted && !retraceInFirstStep()) port_vi_retrace();
        return;
    }
    // The refresh that starts a game frame (all of them but every second one
    // at 120 Hz with eyes every refresh): input, the game's retrace.
    bool gameRefresh = !paired || !a.vkEvery || (a.vkPhase++ & 1) == 0;
    // Black frame insertion (black_frames): with eyes every refresh at
    // 120 Hz in the diorama, the refresh that picks up a game frame renders
    // it and the one between goes out black, so each game frame is lit on
    // one refresh only and nothing the eye follows shows twice.  The black
    // refresh costs the GPU a clear.  Not at every second refresh (the
    // compositor shows each set twice then) nor on the giant screen (its
    // picture is a layer of its own).
    bool black = paired && a.vkEvery && vr::blackFramesWanted() && vr::dioramaShown();
    vr::setBlackFrames(black);
    bool dark = black && !gameRefresh;
    int64_t tIn0 = port_host_time_ns();
    // For the next refresh's display time (the runtime's frame period away
    // when it is not pacing at 120 Hz).
    XrTime time = fs.predictedDisplayTime + (paired ? refresh : period);
    if (gameRefresh) {
        updateInput(a, time);
    } else {
        updateAimVk(a, time);
    }
    int64_t tIn1 = port_host_time_ns();
    XrView views[2];
    locateViews(a, time, views);
    vr::FrameInfo frame = frameInfo(a, views, time);
    frame.newFrameDue = gameRefresh;
    int64_t tViews = port_host_time_ns();
    locateGaze(a, time, frame);
    // One eye's share of the GPU: both eyes on every refresh beside the
    // compositor.  At 120 Hz that holds while the pacing renders every second
    // refresh too, so the resolution comes down to what lets it return.
    frame.eyeBudgetMs = every || paired ? (paired ? refresh : period) * 0.4f / 1e6f : refresh * 0.65f / 1e6f;
    int64_t t0 = port_host_time_ns();
    vr::beginFrame(frame);
    int64_t t1 = port_host_time_ns();
    if (paired && gameRefresh && gBooted && (a.vkEvery || retraceInFirstStep())) port_vi_retrace();
    // The set the last refresh's is not in (it is still waited for).
    App::VkSet& p = a.vkNew;
    p.set = a.vkPending.valid ? 1 - a.vkPending.set : 1 - (a.shownSet >= 0 ? a.shownSet : 1);
    uint32_t idx[2];
    for (int e = 0; e < 2; e++) {
        idx[e] = acquireImage(a.eyes[p.set][e]);
    }
    int64_t t2 = port_host_time_ns();
    for (int e = 0; e < 2; e++) {
        Swapchain& sc = a.eyes[p.set][e];
        vr::Extent used = dark ? vr::darkEye(sc.images[idx[e]], sc.width, sc.height) : vr::renderEye(e, frame, sc.images[idx[e]], sc.width, sc.height);
        p.rect[e] = {used.width, used.height};
        p.pose[e] = views[e].pose;
        p.fov[e] = views[e].fov;
        if (e == 0) {
            xrgfx::gfx().submit();  // the GPU starts on the left eye while the right one is recorded
        }
    }
    int64_t t3 = port_host_time_ns();
    p.valid = true;
    p.submitted = false;
    p.space = a.appSpace;
    p.time = time;
    p.dark = dark;
    p.lit = black && !dark;
    // A late first step, broken down as on GLES (a few per 10 s).
    static int lateLogged = 0;
    static int64_t lateLogWindow = 0;
    if (paired && t3 - a.workStartNs > refresh * 3 / 4) {
        if (t3 - lateLogWindow > 10000000000ll) {
            lateLogWindow = t3;
            lateLogged = 0;
        }
        if (lateLogged++ < 3) {
            // Before pickup: xrBeginFrame, the frame's setup (space,
            // passthrough), input (xrSyncActions and its locates), the views,
            // the gaze.
            port_log("vr: late first step: %.1f ms (before pickup %.1f: begin %.1f, setup %.1f, input %.1f, views %.1f, gaze %.1f; pickup %.1f, acquire %.1f, "
                     "both eyes %.1f)",
                     (t3 - a.workStartNs) / 1e6, (t0 - a.workStartNs) / 1e6, (a.beginDoneNs - a.workStartNs) / 1e6, (tIn0 - a.beginDoneNs) / 1e6,
                     (tIn1 - tIn0) / 1e6, (tViews - tIn1) / 1e6, (t0 - tViews) / 1e6, (t1 - t0) / 1e6, (t2 - t1) / 1e6, (t3 - t2) / 1e6);
        }
    }
    maybeSaveShot(a, a.eyes[p.set], p.rect, idx);
}

// After the eyes of a refresh on Vulkan, before its UI layers: this
// refresh's set is submitted, then the last refresh's set (with its UI
// images) goes out once finished.  Its UI swapchain images are released
// before this refresh's are acquired: OpenXR allows one waited image per
// swapchain.
void settleVk(App& a, const XrFrameState& fs) {
    if (a.vkNew.valid) {
        a.vkNew.fence = xrgfx::gfx().submit();
        a.vkNew.submittedAt = port_host_time_ns();
        a.vkNew.submitted = true;
    }
    if (a.vkPending.valid) {
        bool late = showPendingVk(a, fs.predictedDisplayTime, fs.shouldRender);
        // A lit set late misses its refresh: the compositor shows the black
        // one again in its place (a flicker), so these are counted.
        a.bfiDark += a.vkPending.dark;
        a.bfiLit += a.vkPending.lit;
        a.bfiLateLit += a.vkPending.lit && late;
        if (a.paired && fs.shouldRender) updatePaceVk(a, late);
    }
}

// The end of a refresh's work on Vulkan, after the UI layers were drawn: the
// UI work submitted; with a new set it all goes out on the next refresh,
// else the UI images go out now, once finished.
void finishFrameVk(App& a) {
    xrgfx::Gfx& gfx = xrgfx::gfx();
    bool ui = false;
    for (bool b : a.uiNew) ui |= b;
    xrgfx::Fence f = ui ? gfx.submit() : 0;
    if (a.vkNew.valid) {
        if (f) a.vkNew.fence = f;  // covers the eyes too (submitted earlier on the queue)
        a.vkPending = a.vkNew;
        a.vkNew.valid = false;
        for (int k = 0; k < vr::kUiLayerCount; k++) {
            a.uiPending[k] = a.uiNew[k];
            a.uiNew[k] = false;
        }
    } else if (ui) {
        gfx.waitFence(f, 1000000000);
        releaseUiVk(a, a.uiNew);
    }
}

// Frame pacing.  The game runs at 60 Hz.  At the default 120 Hz display
// refresh ("paired" refreshes), every game frame stays on screen for exactly
// two refreshes.  Refreshes alternate between two steps: the first picks up
// the newest game frame, moves the rig, signals the game's next retrace and
// renders the left eye into the free set of swapchains, keeping that image
// acquired; the second renders the right eye from the same head pose,
// keeping both acquired.  Two refreshes after that (the second step of the
// next game frame) both images are released and the set is submitted, for
// two refreshes, while the other set is rendered: SteamVR on the Frame
// reads a released image at once, so it has to be finished by then, and a
// refresh later the GPU (shared with the compositor) often was not.  So each refresh carries one
// eye of GPU work (the runtime holds the frame loop back when a refresh's
// work takes longer than the refresh), and the compositor only ever gets a
// set whose two eyes are finished and show the same game frame (submitting
// eyes as they were rendered, a late eye made it show the two eyes of
// different game frames).  The compositor's timewarp keeps head rotation
// current in between.
//
// With SpaceWarp (the space_warp setting, at 120 Hz) the runtime runs the
// frame loop at half the refresh rate instead: each frame picks up the
// newest game frame, signals the game's next retrace, renders both eyes and
// their motion vectors and depth, and goes out at once; the compositor
// synthesizes the refresh in between from the motion vectors (see
// vr::renderMotion), so things moving across the view no longer show twice
// in the same place.  Should the loop run at the full rate (as it may
// before the runtime settles), a game frame starts only every second
// refresh.
//
// At other refresh rates (72 Hz after thermal throttling, or a different
// refresh_rate setting) both eyes are rendered every refresh from the
// newest game frame, and the game keeps its own 59.94 Hz clock: frames then
// alternate between one and two refreshes, which makes moving things judder.
void renderFrame(App& a) {
    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    XR_CHECK(xrWaitFrame(a.session, &wi, &fs));
    a.workStartNs = port_host_time_ns();
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    XR_CHECK(xrBeginFrame(a.session, &bi));
    a.beginDoneNs = port_host_time_ns();
    updateAppSpace(a, fs.predictedDisplayTime);
    updatePassthrough(a);
    // The refresh_rate setting changed on the settings panel.
    if (a.requestedHz != 0.0f && vr::refreshRate() != a.requestedHz) {
        requestRefreshRate(a);
    }

    XrDuration period = fs.predictedDisplayPeriod;
    bool warp = a.hasSpaceWarp && vr::spaceWarp() && fabsf(a.displayHz - 120.0f) < 5.0f;
    if (warp != a.warp) {
        port_log("vr: SpaceWarp %s", warp ? "on: 60 frames a second with motion vectors, the compositor synthesizes the refreshes in between"
                                          : "off");
        a.warp = warp;
        a.warpFrames = 0;
        a.warpLastTime = 0;
        a.lastRetraceTime = 0;
    }
    // The display's refresh (the runtime's frame period may be the frame
    // loop's instead while SpaceWarp halves it).
    XrDuration refresh = (warp || a.displayHz > 0.0f) ? (XrDuration)(1e9 / a.displayHz) : period;
    // 120 Hz.  Decided from the display's rate when the runtime tells it
    // (SteamVR's predicted period is 16.7 or 25 ms for the frame after a
    // late one, and taking that for a rate change dropped a game frame and
    // held the last one for three refreshes, a hitch every few seconds).
    // ... and from the frame loop's own period as the runtime paces it:
    // SteamVR throttles an app that missed frames to every other refresh
    // (its "frames to throttle" setting), and paired steps on such a loop
    // would take two of its frames per game frame, halving the game's
    // speed.  A single long period follows any late frame, so the loop
    // leaves paired steps only after 8 long periods in a row, and comes
    // back after 8 short ones.
    // Only long periods that are not this loop's own doing count (a late
    // frame of ours is followed by a long period too; the unpaired path
    // cannot keep up at 120 Hz, so waiting for 8 short periods there before
    // pairing never ended).
    bool shortPeriod = period > 7900000 && period < 8800000;
    bool ownLate = a.lastWorkNs > (a.displayHz > 0.0f ? (int64_t)(1e9 / a.displayHz) : period) * 3 / 4;
    if (shortPeriod) {
        a.shortPeriods = a.shortPeriods < 8 ? a.shortPeriods + 1 : 8;
        a.longPeriods = 0;
    } else if (!ownLate) {
        a.longPeriods = a.longPeriods < 8 ? a.longPeriods + 1 : 8;
        a.shortPeriods = 0;
    }
    if (a.longPeriods >= 8 && !a.throttled) {
        a.throttled = true;
        port_log("vr: the runtime paces the loop at every other refresh (throttled)");
    } else if (a.shortPeriods >= 8 && a.throttled) {
        a.throttled = false;
        port_log("vr: the runtime paces the loop at every refresh again");
    }
    bool rate120 = a.displayHz > 0.0f ? fabsf(a.displayHz - 120.0f) < 5.0f : shortPeriod;
    bool paired = !warp && rate120 && !a.throttled;
    if (paired != a.paired) {
        port_log("vr: display period %.2f ms: %s", period / 1e6,
                 paired ? "each game frame spans two refreshes" : warp ? "SpaceWarp" : "game frames follow the display loosely");
        a.paired = paired;
    }
    if (a.lastDisplayTime != 0 && refresh > 0) {
        int64_t steps = (int64_t)llround((double)(fs.predictedDisplayTime - a.lastDisplayTime) / (double)refresh);
        // SpaceWarp frames normally come every two refreshes.
        int64_t missed = steps - (warp ? 2 : 1);
        if (missed > 0) {
            a.skippedRefreshes += (int)missed;
            // The runtime skips a refresh when a frame is handed in late
            // (the loop's own CPU work ran long: a texture upload, the
            // driver, the thread waiting for a core) or when a refresh's GPU
            // work overran it.  Only the second is a reason to render at a
            // lower resolution: GPU time per eye is often a third of the
            // refresh when the CPU is the one that is late.  Nor do refreshes
            // missed while the session lacks focus count (paused game,
            // system menu).
            if (a.lastWorkNs > (warp ? refresh * 2 : refresh) * 3 / 4) {
                a.lateRefreshes += (int)missed;
            } else if (a.focused) {
                vr::noteMissedRefreshes((int)missed);
            }
        }
    }
    a.lastDisplayTime = fs.predictedDisplayTime;
    int64_t now = port_host_time_ns();
    if (a.skippedRefreshes > 0 && now - a.skipLogAt > 10000000000ll) {
        port_log("vr: the frame loop missed %d refreshes in the last 10 s (%d with its own work late); %d of %d sets not finished when due "
                 "(GPU had %.1f ms; waited %.2f ms avg %.2f max)",
                 a.skippedRefreshes, a.lateRefreshes, a.fenceWaits, a.fenceChecks, a.fenceChecks ? a.fenceGapNs / 1e6 / a.fenceChecks : 0.0,
                 a.fenceWaits ? a.fenceWaitNs / 1e6 / a.fenceWaits : 0.0, a.fenceWaitMaxNs / 1e6);
        a.skippedRefreshes = 0;
        a.lateRefreshes = 0;
        a.fenceWaits = a.fenceChecks = 0;
        a.fenceWaitNs = a.fenceWaitMaxNs = a.fenceGapNs = 0;
        a.skipLogAt = now;
    }

    bool warpFrame = false;  // this frame goes out with motion vectors
    if (a.vk) {
        renderEyesVk(a, fs, refresh, period, paired);
    } else if (!fs.shouldRender) {
        dropHeldEye(a);
        discardRendered(a);
        updateInput(a, fs.predictedDisplayTime);
    } else if (warp) {
        dropHeldEye(a);
        discardRendered(a);
        XrDuration interval = a.warpLastTime ? fs.predictedDisplayTime - a.warpLastTime : 2 * refresh;
        if (a.warpFrames < 12) {
            port_log("vr: SpaceWarp frame %d: display time +%.2f ms, predicted period %.2f ms", a.warpFrames, interval / 1e6, period / 1e6);
        }
        a.warpFrames++;
        a.warpLastTime = fs.predictedDisplayTime;
        updateInput(a, fs.predictedDisplayTime);
        XrView views[2];
        locateViews(a, fs.predictedDisplayTime, views);
        vr::FrameInfo frame = frameInfo(a, views, fs.predictedDisplayTime);
        // Both eyes share the frame's time: two refreshes, normally.
        interval = interval < refresh ? refresh : interval > 2 * refresh ? 2 * refresh : interval;
        frame.eyeBudgetMs = interval / 2e6f;
        frame.motion = true;
        vr::beginFrame(frame);
        if (a.lastRetraceTime == 0 || fs.predictedDisplayTime - a.lastRetraceTime >= refresh * 3 / 2) {
            if (gBooted) port_vi_retrace();  // the game starts its next frame now
            a.lastRetraceTime = fs.predictedDisplayTime;
        }
        // Always the same set: the compositor keeps SpaceWarp's state per
        // eye swapchain, and alternating sets made it start over every
        // frame, so it never synthesized one (VrApi "ASW=0").  Each frame is
        // rendered and submitted at once, so one set is enough.
        const int s = 0;
        uint32_t idx[2];
        for (int e = 0; e < 2; e++) {
            idx[e] = acquireImage(a.eyes[s][e]);
        }
        for (int e = 0; e < 2; e++) {
            Swapchain& sc = a.eyes[s][e];
            vr::Extent used = vr::renderEye(e, frame, sc.images[idx[e]], sc.width, sc.height);
            a.setRect[s][e] = {used.width, used.height};
            a.setPose[s][e] = views[e].pose;
            a.setFov[s][e] = views[e].fov;
        }
        uint32_t motionIdx[2];
        for (int e = 0; e < 2; e++) {
            motionIdx[e] = acquireImage(a.motion[e]);
            uint32_t depthIdx = acquireImage(a.depth[e]);
            vr::renderMotion(e, frame, a.motion[e].images[motionIdx[e]].color, a.depth[e].images[depthIdx].depth);
        }
        xm::Quat dq;
        xm::Vec3 dp;
        a.warpSkip = vr::finishMotion(&dq, &dp);
        a.warpDelta.orientation = {dq.x, dq.y, dq.z, dq.w};
        a.warpDelta.position = {dp.x, dp.y, dp.z};
        maybeSaveShot(a, a.eyes[s], a.setRect[s], idx, a.motion[0].images[motionIdx[0]].color);
        for (int e = 0; e < 2; e++) {
            releaseImage(a.eyes[s][e]);
            releaseImage(a.motion[e]);
            releaseImage(a.depth[e]);
        }
        a.shownSet = s;
        a.renderSet = (s + 1) % App::kEyeSets;  // for the paired refreshes, should SpaceWarp stop
        warpFrame = true;
    } else if (paired && !a.renderDue) {
        // First step.  The newest game frame is finished on the next refresh,
        // handed over on the one after (showRendered, in the second step,
        // when the GPU has had a whole refresh more to finish it) and shown
        // on the two after that: rendered for the time between those.
        a.setTime = fs.predictedDisplayTime + refresh * 7 / 2;
        updateInput(a, a.setTime);
        XrView* views = a.setViews;
        locateViews(a, a.setTime, views);
        a.setFrame = frameInfo(a, views, a.setTime);
        // One eye per refresh, but the GPU is shared with SteamVR's
        // compositor (whose time the runtime does not report): at the full
        // refresh as a budget the eyes filled the GPU in heavy scenes and the
        // compositor missed its own refreshes, which shows as ghosting.
        a.setFrame.eyeBudgetMs = refresh * 0.65f / 1e6f;
        int64_t t0 = port_host_time_ns();
        vr::beginFrame(a.setFrame);
        int64_t t1 = port_host_time_ns();
        if (gBooted && retraceInFirstStep()) port_vi_retrace();
        Swapchain& sc = a.eyes[a.renderSet][0];
        a.heldIdx = acquireImage(sc);
        int64_t t2 = port_host_time_ns();
        vr::Extent used = vr::renderEye(0, a.setFrame, sc.images[a.heldIdx], sc.width, sc.height);
        int64_t t3 = port_host_time_ns();
        // A late first step, broken down (a few per 10 s): picking up the
        // game frame (texture uploads, new shaders), acquiring the image,
        // rendering the eye.
        static int lateLogged = 0;
        static int64_t lateLogWindow = 0;
        if (t3 - a.workStartNs > refresh * 3 / 4) {
            if (t3 - lateLogWindow > 10000000000ll) {
                lateLogWindow = t3;
                lateLogged = 0;
            }
            if (lateLogged++ < 3) {
                port_log("vr: late first step: %.1f ms (before pickup %.1f, pickup %.1f, acquire %.1f, left eye %.1f)", (t3 - a.workStartNs) / 1e6,
                         (t0 - a.workStartNs) / 1e6, (t1 - t0) / 1e6, (t2 - t1) / 1e6, (t3 - t2) / 1e6);
            }
        }
        a.setRect[a.renderSet][0] = {used.width, used.height};
        a.setPose[a.renderSet][0] = views[0].pose;
        a.setFov[a.renderSet][0] = views[0].fov;
        a.heldSet = a.renderSet;
        a.renderDue = true;
    } else if (paired && a.heldSet >= 0) {
        // Second step.  The set finished on the last refresh goes up now,
        // then the right eye of this one, from the same head pose as its
        // left eye (a fresher prediction for one eye only had the two eyes
        // disagree, see the eyes jitter against each other).
        showRendered(a);
        // The game starts its next frame now, a refresh later than in the
        // first step as upstream has it: it takes 3-4 ms (7-17 at worst) and
        // is picked up on the next first step, so the frame shown is 8 ms
        // fresher, which makes up for the later hand-over here.  A frame
        // the game has not finished by then is shown once more instead.
        if (gBooted && !retraceInFirstStep()) port_vi_retrace();
        XrView* views = a.setViews;
        vr::FrameInfo frame = a.setFrame;
        frame.eyes[1] = eyeInfo(a, views[1], 1);
        int s = a.heldSet;
        Swapchain& sc = a.eyes[s][1];
        uint32_t idx[2] = {a.heldIdx, acquireImage(sc)};
        vr::Extent used = vr::renderEye(1, frame, sc.images[idx[1]], sc.width, sc.height);
        a.setRect[s][1] = {used.width, used.height};
        a.setPose[s][1] = views[1].pose;
        a.setFov[s][1] = views[1].fov;
        maybeSaveShot(a, a.eyes[s], a.setRect[s], idx);
        // Both images stay acquired until the next refresh (showRendered):
        // the compositor would read them before the GPU is done.
        a.renderedFence = xrgfx::gfx().submit();
        a.renderedFenceAt = port_host_time_ns();
        a.heldSet = -1;
        a.renderedSet = s;
        a.renderSet = (s + 1) % App::kEyeSets;
        a.renderDue = false;
    } else {
        dropHeldEye(a);
        showRendered(a);
        updateInput(a, fs.predictedDisplayTime);
        XrView views[2];
        locateViews(a, fs.predictedDisplayTime, views);
        vr::FrameInfo frame = frameInfo(a, views, fs.predictedDisplayTime);
        frame.eyeBudgetMs = period / 2e6f;  // both eyes in one refresh
        vr::beginFrame(frame);
        renderPair(a, a.renderSet, frame, views);
        a.shownSet = a.renderSet;
        a.renderSet = (a.renderSet + 1) % App::kEyeSets;
    }

    // The panels with text, over the eye layer: their images are drawn when
    // they changed (a layer shows the image last released).  On Vulkan an
    // image is released once the work it was recorded with has finished
    // (finishFrameVk, showPendingVk).
    if (a.vk) {
        settleVk(a, fs);
    }
    vr::UiLayer uiState[vr::kUiLayerCount];
    bool uiVisible[vr::kUiLayerCount] = {};
    if (fs.shouldRender && (a.shownSet >= 0 || a.vkPending.valid || a.vkNew.valid) && vr::uiLayers()) {
        for (int k : vr::kUiLayerOrder) {
            vr::UiLayer l = vr::uiLayer(k);
            uiState[k] = l;
            if (!l.visible) continue;
            uiVisible[k] = true;
            Swapchain& sc = a.ui[k];
            if ((l.changed || !a.uiHasImage[k]) && !a.uiNew[k]) {
                uint32_t idx = acquireImage(sc);
                vr::drawUiLayer(k, sc.images[idx]);
                if (k == vr::kScreenLayer || k == vr::kScreenRightLayer) {
                    maybeSaveScreenShot(k, l, sc.images[idx], l.imageWidth ? l.imageWidth : sc.width, l.imageHeight ? l.imageHeight : sc.height);
                }
                if (sc.mips > 1) {
                    vrdraw::draw().generateMips(sc.images[idx].color);
                }
                if (a.vk) {
                    a.uiNew[k] = true;
                } else {
                    releaseImage(sc);
                    a.uiHasImage[k] = true;
                }
            }
        }
    }
    if (a.vk) {
        finishFrameVk(a);
    }

    XrCompositionLayerProjectionView projViews[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerSpaceWarpInfoFB warpInfo[2] = {{XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB}, {XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB}};
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    // The room first (while its passthrough runs), under everything; then
    // the eye layer, see-through around the giant screen where the room is
    // to show; then the panels.
    XrCompositionLayerPassthroughFB room{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};
    const XrCompositionLayerBaseHeader* layers[2 + vr::kUiLayerCount];
    uint32_t baseCount = 0;
    if (fs.shouldRender && a.passthroughRunning) {
        room.flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        room.space = XR_NULL_HANDLE;
        room.layerHandle = a.passthroughLayer;
        layers[baseCount++] = (const XrCompositionLayerBaseHeader*)&room;
        layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;  // premultiplied
    }
    layers[baseCount] = (const XrCompositionLayerBaseHeader*)&layer;
    uint32_t layerCount = 0;
    if (fs.shouldRender && a.shownSet >= 0) {
        // The set on show, with the poses its eyes were rendered for (the
        // compositor reprojects them to the display pose).
        for (int e = 0; e < 2; e++) {
            const Swapchain& sc = a.eyes[a.shownSet][e];
            projViews[e].pose = a.setPose[a.shownSet][e];
            projViews[e].fov = a.setFov[a.shownSet][e];
            projViews[e].subImage.swapchain = sc.handle;
            projViews[e].subImage.imageRect.offset = {0, 0};
            projViews[e].subImage.imageRect.extent = a.setRect[a.shownSet][e];  // the part rendered
            if (warpFrame) {
                XrCompositionLayerSpaceWarpInfoFB& w = warpInfo[e];
                w.layerFlags = a.warpSkip ? XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB : 0;
                w.motionVectorSubImage.swapchain = a.motion[e].handle;
                w.motionVectorSubImage.imageRect = {{0, 0}, {a.motion[e].width, a.motion[e].height}};
                w.appSpaceDeltaPose = a.warpDelta;
                w.depthSubImage.swapchain = a.depth[e].handle;
                w.depthSubImage.imageRect = {{0, 0}, {a.depth[e].width, a.depth[e].height}};
                w.minDepth = 0.0f;
                w.maxDepth = 1.0f;
                w.nearZ = vr::kNearZ;
                w.farZ = vr::kFarZ;
                projViews[e].next = &w;
            }
        }
        layer.space = a.vk ? a.shownSpace : a.appSpace;  // Vulkan: the space the set's poses were located in
        layer.viewCount = 2;
        layer.views = projViews;
        layerCount = 1;
    }
    // The panels' quad layers.
    XrCompositionLayerQuad quads[vr::kUiLayerCount];
    XrCompositionLayerSettingsFB quadSettings[vr::kUiLayerCount];
    uint32_t quadCount = 0;
    if (layerCount && vr::uiLayers()) {
        for (int k : vr::kUiLayerOrder) {
            if (!uiVisible[k] || !a.uiHasImage[k]) continue;
            const vr::UiLayer& l = uiState[k];
            Swapchain& sc = a.ui[k];
            XrCompositionLayerQuad& q = quads[quadCount++];
            q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;  // premultiplied
            q.space = a.appSpace;
            q.eyeVisibility = l.eye == vr::kLeftEye ? XR_EYE_VISIBILITY_LEFT : l.eye == vr::kRightEye ? XR_EYE_VISIBILITY_RIGHT : XR_EYE_VISIBILITY_BOTH;
            q.subImage.swapchain = sc.handle;
            q.subImage.imageRect = {{0, 0}, {l.imageWidth ? l.imageWidth : sc.width, l.imageHeight ? l.imageHeight : sc.height}};
            q.pose.orientation = {l.orientation.x, l.orientation.y, l.orientation.z, l.orientation.w};
            q.pose.position = {l.position.x, l.position.y, l.position.z};
            q.size = {l.width, l.height};
            if (a.hasLayerSettings && (k == vr::kScreenLayer || k == vr::kScreenRightLayer)) {
                // Meta's supersampling filter against the flicker of a layer
                // with more texels than the display has pixels for it.
                quadSettings[k] = {XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
                quadSettings[k].layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SUPER_SAMPLING_BIT_FB;
                q.next = &quadSettings[k];
            }
            layers[baseCount + layerCount + quadCount - 1] = (const XrCompositionLayerBaseHeader*)&q;
        }
    }
    // Meta Quest Super Resolution (the compositor's upscaling and
    // sharpening filter) on the eye layer.
    // Only while it holds the diorama: around the screen it is dark or
    // see-through, and the filter would cost the compositor its time for
    // nothing.
    XrCompositionLayerSettingsFB layerSettings{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
    if (layerCount && a.hasLayerSettings && vr::superResolution() && port_vr_diorama()) {
        layerSettings.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
        layer.next = &layerSettings;
    }
    // Meta's dynamic resolution: what the runtime recommends for this layer
    // (logged every 10 s; asking also tells the runtime the app scales its
    // resolution, which is what opens GPU level 5 on Quest 3).
    if (layerCount && a.xrGetRecommendedLayerResolutionMETA) {
        XrRecommendedLayerResolutionGetInfoMETA ri{XR_TYPE_RECOMMENDED_LAYER_RESOLUTION_GET_INFO_META};
        ri.layer = (const XrCompositionLayerBaseHeader*)&layer;
        ri.predictedDisplayTime = fs.predictedDisplayTime;
        XrRecommendedLayerResolutionMETA rr{XR_TYPE_RECOMMENDED_LAYER_RESOLUTION_META};
        if (XR_SUCCEEDED(a.xrGetRecommendedLayerResolutionMETA(a.session, &ri, &rr)) && rr.isValid) {
            int w = rr.recommendedImageDimensions.width;
            a.recMinW = a.recValid ? (w < a.recMinW ? w : a.recMinW) : w;
            a.recMaxW = a.recValid ? (w > a.recMaxW ? w : a.recMaxW) : w;
            a.recValid++;
        }
        a.recSamples++;
        int64_t t = port_host_time_ns();
        if (t - a.recLogAt > 10000000000ll) {
            if (a.recLogAt) {
                float base = (float)a.viewConfig[0].recommendedImageRectWidth;
                port_log("vr: runtime recommends eye widths %d-%d (scale %.2f-%.2f; %d of %d frames valid)", a.recMinW, a.recMaxW, a.recMinW / base,
                         a.recMaxW / base, a.recValid, a.recSamples);
            }
            a.recLogAt = t;
            a.recValid = a.recSamples = 0;
        }
    }

    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    // Without the eye layer (nothing rendered yet) nothing goes out, the room
    // included.
    ei.layerCount = layerCount ? baseCount + layerCount + quadCount : 0;
    ei.layers = layers;
    XrResult end = xrEndFrame(a.session, &ei);
    if (XR_FAILED(end) && warpFrame) {
        // The runtime refused the motion vectors: go on without SpaceWarp.
        port_log("vr: xrEndFrame with SpaceWarp failed (%d): SpaceWarp off", (int)end);
        a.hasSpaceWarp = false;
    } else {
        XR_CHECK(end);
    }
    a.lastWorkNs = port_host_time_ns() - a.workStartNs;
    a.workSumNs += a.lastWorkNs;
    a.workMaxNs = a.lastWorkNs > a.workMaxNs ? a.lastWorkNs : a.workMaxNs;
    a.workCount++;
    // The runtime's measure of the GPU (for the dynamic resolution): an app
    // frame spans two eyes and two refreshes with SpaceWarp, one eye and one
    // refresh when the eyes take alternate refreshes (GLES), both eyes and
    // one refresh otherwise.  The Vulkan pacing renders both eyes in a frame
    // and is judged against one refresh even at every second refresh, the
    // rate it returns to.
    if (a.hasPerfMetrics && fs.shouldRender) {
        static bool sUnitsLogged = false;
        XrPerformanceMetricsCounterUnitMETA units[3] = {};
        float app = queryCounter(a, a.appGpuPath, &units[0]);
        float compositor = queryCounter(a, a.compositorGpuPath, &units[1]);
        float util = queryCounter(a, a.gpuUtilPath, &units[2]);
        if (!sUnitsLogged && app > 0.0f) {
            sUnitsLogged = true;
            port_log("XR performance metrics: app GPU %.2f (unit %d), compositor GPU %.2f (unit %d), GPU utilization %.1f (unit %d)", app, (int)units[0],
                     compositor, (int)units[1], util, (int)units[2]);
        }
        int eyes = warpFrame || a.vk ? 2 : a.paired ? 1 : 2;
        int refreshes = warpFrame ? 2 : 1;
        vr::notePerformance(app, compositor, util, eyes, refreshes, refresh / 1e6f);
    }
}

#ifdef __ANDROID__
// Android's all files access (MANAGE_EXTERNAL_STORAGE), through JNI (the app
// has no Java code): whether the app has it, and opening the settings page
// where the player grants it.
JNIEnv* jniEnv(App& a) {
    JNIEnv* env = nullptr;
    if (a.android->activity->vm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK) {
        a.android->activity->vm->AttachCurrentThread(&env, nullptr);
    }
    return env;
}

bool hasAllFilesAccess(App& a) {
    JNIEnv* env = jniEnv(a);
    if (!env) return false;
    jclass cls = env->FindClass("android/os/Environment");
    jmethodID m = cls ? env->GetStaticMethodID(cls, "isExternalStorageManager", "()Z") : nullptr;
    bool granted = m && env->CallStaticBooleanMethod(cls, m);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        granted = false;
    }
    if (cls) env->DeleteLocalRef(cls);
    return granted;
}

void requestAllFilesAccess(App& a) {
    JNIEnv* env = jniEnv(a);
    if (!env) return;
    jobject activity = a.android->activity->clazz;
    jclass actCls = env->GetObjectClass(activity);
    jmethodID getPackageName = env->GetMethodID(actCls, "getPackageName", "()Ljava/lang/String;");
    jstring pkg = (jstring)env->CallObjectMethod(activity, getPackageName);
    const char* pkgName = pkg ? env->GetStringUTFChars(pkg, nullptr) : nullptr;
    std::string uriText = std::string("package:") + (pkgName ? pkgName : "com.galaxy.quest");
    if (pkgName) env->ReleaseStringUTFChars(pkg, pkgName);
    jclass uriCls = env->FindClass("android/net/Uri");
    jmethodID parse = env->GetStaticMethodID(uriCls, "parse", "(Ljava/lang/String;)Landroid/net/Uri;");
    jstring uriStr = env->NewStringUTF(uriText.c_str());
    jobject uri = env->CallStaticObjectMethod(uriCls, parse, uriStr);
    jclass intentCls = env->FindClass("android/content/Intent");
    jmethodID withUri = env->GetMethodID(intentCls, "<init>", "(Ljava/lang/String;Landroid/net/Uri;)V");
    jmethodID plain = env->GetMethodID(intentCls, "<init>", "(Ljava/lang/String;)V");
    jmethodID start = env->GetMethodID(actCls, "startActivity", "(Landroid/content/Intent;)V");
    // This app's own page first, then the list of all apps with the setting.
    jstring action = env->NewStringUTF("android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION");
    jobject intent = env->NewObject(intentCls, withUri, action, uri);
    env->CallVoidMethod(activity, start, intent);
    bool ok = !env->ExceptionCheck();
    if (!ok) {
        env->ExceptionClear();
        jstring listAction = env->NewStringUTF("android.settings.MANAGE_ALL_FILES_ACCESS_PERMISSION");
        jobject listIntent = env->NewObject(intentCls, plain, listAction);
        env->CallVoidMethod(activity, start, listIntent);
        ok = !env->ExceptionCheck();
        if (!ok) env->ExceptionClear();
    }
    port_log("setup: all files access settings %s", ok ? "opened" : "could not be opened");
}
#else
// Linux: the files are the player's own; nothing to grant.
bool hasAllFilesAccess(App&) { return true; }
void requestAllFilesAccess(App&) {}

// SIGTERM (Steam stopping the game) or SIGINT: end the session cleanly.
volatile sig_atomic_t gQuitSignal = 0;
void onQuitSignal(int) { gQuitSignal = 1; }
#endif

void bootGame(const std::string& dataRoot) {
    port_log("game files: %s", dataRoot.c_str());
    gBooted = true;
    port_boot(dataRoot.c_str(), gSaveRoot.c_str());
}

#ifdef __ANDROID__
void onAppCmd(android_app* app, int32_t cmd) {
    (void)app;
    switch (cmd) {
    case APP_CMD_RESUME:
        port_log("APP_CMD_RESUME");
        break;
    case APP_CMD_PAUSE:
        port_log("APP_CMD_PAUSE");
        break;
    case APP_CMD_DESTROY:
        port_log("APP_CMD_DESTROY");
        break;
    default:
        break;
    }
}
#endif

}  // namespace

#ifdef __ANDROID__
extern "C" __attribute__((visibility("default"))) void port_android_main(android_app* app, uintptr_t windowBase, size_t windowSize) {
    PortHostAllocScope scope;
    App& a = gApp;
    a.android = app;
    app->onAppCmd = onAppCmd;
    port_mem_set_reserved_window(windowBase, windowSize);

    // Cooked game data is pushed to the app's external files dir; saves go to
    // internal storage.
    std::string ext = app->activity->externalDataPath ? app->activity->externalDataPath : "/sdcard/Android/data/com.galaxy.quest/files";
    std::string internal = app->activity->internalDataPath;
    const char* gameDir = nullptr;
#else
// Linux (platform/linux/launcher.c): `home` holds everything the app keeps,
// as the Android app's two storage folders do (the game files in game/, the
// saves in nand/, the settings, the log and the shader cache); `gameDir`, if
// given, is the game files' folder.
extern "C" __attribute__((visibility("default"))) void port_linux_main(const char* home, const char* gameDir, uintptr_t windowBase,
                                                                     size_t windowSize) {
    PortHostAllocScope scope;
    App& a = gApp;
    port_mem_set_reserved_window(windowBase, windowSize);
    port_boost_thread_realtime();  // the frame loop runs on this thread (real-time with PETARI_THREADPRIO=rt)
    signal(SIGTERM, onQuitSignal);
    signal(SIGINT, onQuitSignal);
    std::string ext = home;
    std::string internal = home;
    mkdir(ext.c_str(), 0770);
#endif
    std::string saveRoot = internal + "/nand";
    mkdir(saveRoot.c_str(), 0770);

    port_log_file((ext + "/petari_log.txt").c_str());
    loadDebugEnv(ext + "/petari_debug.env");
    if (const char* script = getenv("PETARI_INPUT")) {
        gScriptCount = portParseInputScript(script, gScript, 1024);
    }
    if (const char* saves = getenv("PETARI_SAVE_DIR")) {
        saveRoot = saves;  // tests keep away from the player's saves
    }
    gSaveRoot = saveRoot;
    if (const char* shots = getenv("PETARI_VRSHOT_MS")) {
        gShotIntervalNs = (int64_t)atoi(shots) * 1000000;
        gShotDir = ext + "/vrshots";
        mkdir(gShotDir.c_str(), 0770);
    }
    // The graphics API (PETARI_GFX, else renderer = ... in the settings file);
    // the OpenXR session is bound to the same one.
    gpu::selectRenderer((ext + "/petari_vr.ini").c_str());
    vr::loadSettings((ext + "/petari_vr.ini").c_str());  // before the swapchains are sized
#ifndef __ANDROID__
    // A Vulkan renderer needs the runtime's Vulkan binding: without it the
    // renderer is GLES from the start (the presentation and the renderer
    // always use the same API).
    if (gpu::requestedApi() == gpu::Api::Vulkan && !runtimeOffers("XR_KHR_vulkan_enable2")) {
        gpu::forceGles("the OpenXR runtime has no XR_KHR_vulkan_enable2");
    }
#endif
#ifndef __ANDROID__
    // Turnip renders the eyes 7-8 % faster without its tiled (GMEM) mode
    // (xr_sim: both eyes 6.6 -> 6.1 ms at resolution 0.8, 8.0 -> 7.4 ms at
    // 1.0).  Read by the driver when the instance is made.
    // PETARI_VKSYSMEM=0 keeps the driver's own choice.
    if (gpu::requestedApi() == gpu::Api::Vulkan && !(getenv("PETARI_VKSYSMEM") && !strcmp(getenv("PETARI_VKSYSMEM"), "0"))) {
        std::string tu = getenv("TU_DEBUG") ? std::string(getenv("TU_DEBUG")) + ",sysmem" : "sysmem";
        setenv("TU_DEBUG", tu.c_str(), 1);
        port_log("vk: TU_DEBUG=%s (direct rendering, no tiles: faster for these eyes)", tu.c_str());
    }
#endif
    xrgfx::select(xrgfx::wantedApi());
    a.vk = xrgfx::gfx().api() == xrgfx::Api::Vulkan;
    xrgfx::gfx().createContext();
    initInstance(a);
    initActions(a);
    initGazeActions(a);
    initSession(a);
    gpu::setShaderCachePath((internal + "/shaders.bin").c_str());
    vr::init();
    initUiLayers(a);
    initPerfMetrics(a);

    // The boot time, for debug hooks timed from it (PETARI_INPUT, PETARI_WARP).
    gBootNs = port_host_time_ns();
    char bootMs[32];
    snprintf(bootMs, sizeof(bootMs), "%lld", (long long)(gBootNs / 1000000));
    setenv("PETARI_T0_MS", bootMs, 1);
    // The game's files: the folder chosen on the setup screen before, else
    // the app's own files/game.  Without them the setup screen opens (the
    // game would stop at its first file).
    std::string dataRoot;
    bool ready = false;
    if (gameDir && vr::isGameFolder(gameDir, &ready) && ready) {
        dataRoot = gameDir;
    } else if (const char* only = getenv("PETARI_GAME_ROOT")) {
        // Debug (petari_debug.env): look only there, e.g. a missing folder
        // to see the setup screen without moving the player's files.
        if (vr::isGameFolder(only, &ready) && ready) dataRoot = only;
    } else if (!vr::gamePath().empty() && vr::isGameFolder(vr::gamePath(), &ready) && ready) {
        dataRoot = vr::gamePath();
    } else if (vr::isGameFolder(ext + "/game", &ready) && ready) {
        dataRoot = ext + "/game";
    }
    if (!dataRoot.empty()) {
        bootGame(dataRoot);
    } else {
        vr::setupSetStorageAccess(hasAllFilesAccess(a));
        vr::setupStart(ext, vr::gamePath().empty() ? ext + "/game" : vr::gamePath());
    }

    bool quit = false;
#ifdef __ANDROID__
    while (!quit && !app->destroyRequested) {
        int events;
        android_poll_source* source;
        int timeout = a.sessionRunning ? 0 : 50;
        while (ALooper_pollOnce(timeout, nullptr, &events, (void**)&source) >= 0) {
            if (source) {
                source->process(app, source);
            }
            if (app->destroyRequested) {
                break;
            }
            timeout = 0;
        }
#else
    bool exitRequested = false;
    int64_t exitRequestedAt = 0;
    while (!quit) {
        if (gQuitSignal && !exitRequested) {
            // The runtime takes the session down (STOPPING, EXITING), then
            // handleEvents ends the loop; without a running session at once.
            port_log("quit signal: ending the session");
            exitRequested = true;
            exitRequestedAt = port_host_time_ns();
            if (!a.sessionRunning || XR_FAILED(xrRequestExitSession(a.session))) {
                break;
            }
        }
        if (exitRequested && port_host_time_ns() - exitRequestedAt > 3000000000ll) {
            break;  // the runtime never got there
        }
        if (!a.sessionRunning) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
#endif
        handleEvents(a, quit);
        if (!gBooted) {
            std::string chosen;
            if (vr::setupTakeChoice(&chosen)) {
                vr::saveGamePath(chosen);
                bootGame(chosen);
            }
            if (vr::setupTakeAccessRequest()) {
                requestAllFilesAccess(a);
            }
            // The player may grant access in Android's settings and come back.
            int64_t now = port_host_time_ns();
            if (now - gAccessCheckAt > 1000000000) {
                gAccessCheckAt = now;
                vr::setupSetStorageAccess(hasAllFilesAccess(a));
            }
        }
        if (a.sessionRunning) {
            renderFrame(a);
        }
        port_thread_prio_tick();
    }
    logShakeSummary(a);
    port_log("exiting");
#ifdef __ANDROID__
    exit(0);
#else
    // exit() would run the static destructors with the game's threads still
    // running and hang on a lock one of them holds: tell the runtime the app
    // is gone, then leave at once (saves are written when made, the log line
    // by line).
    if (a.session != XR_NULL_HANDLE) {
        drainGpu(a, "xrDestroySession");
        xrDestroySession(a.session);
    }
    if (a.instance != XR_NULL_HANDLE) xrDestroyInstance(a.instance);
    _exit(0);
#endif
}

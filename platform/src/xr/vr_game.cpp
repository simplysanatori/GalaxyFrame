// Presents the game in the headset.
//
// Frames with a 3D camera (gameplay) are rendered per eye through the VR rig
// (vr_rig.h): the world becomes a diorama in front of the player, and the
// HUD (the draws between the HUD markers) is rendered once into its own
// target and shown on a panel in front of the player.  Frames without a
// camera (logos, menus, movies) are shown on a virtual screen.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <atomic>
#include <mutex>
#include <string>

#include "../gx/gl_renderer.h"
#include "../gx/gpu.h"
#include "port/port.h"
#include "vr_draw.h"
#include "vr_renderer.h"
#include "vr_rig.h"

std::atomic<uint64_t> gPresentedFrames{0};

namespace {

// Pointer ray from the last input update (stage space).
std::atomic<int> sPointerInWorld{0};
bool sAimValid = false;
bool sAimOnPanel = false;  // the ray is on one of the VR layer's own panels (settings, setup)
xm::Vec3 sAimOrigin{0, 0, 0}, sAimDir{0, 0, -1};
// Screen wipe reported by the game (see port_vr_wipe).
std::mutex sWipeLock;
int sWipeKind = 0;
float sWipeClosed = 0.0f;
unsigned int sWipeRgb = 0;
uint64_t sWipeFrame = 0;  // game frame that drew the wipe
int64_t sWipeAt = 0;      // host time of that draw
std::atomic<int> sDioramaShown{0};
float sWipeDim = 0.0f;  // how far the current eye's wipe has closed (panel, laser)
// The last game frame recorded with a save, error or HOME window up (see
// port_vr_system_window), and whether the frame on show has one.
std::atomic<uint64_t> sSystemWindowFrame{0};
std::atomic<bool> sSaveWindowNow{false};  // the frame the game is drawing has a save window (game thread)
bool sSystemWindow = false;
bool sMenuPointer = false;  // the frame on show has the pointer on menus

// The wipe on the frame being shown: it holds while no newer frame arrives
// (the game draws nothing while it loads behind a closed wipe).
void currentWipe(int* kind, float* closed, unsigned int* rgb) {
    uint64_t shown = gpu::renderer().frameNumber();
    std::lock_guard<std::mutex> lock(sWipeLock);
    bool fresh = shown <= sWipeFrame;
    // A wipe that closed all the way stays closed through the frames the
    // game draws blank without it (a scene loading behind the wipe: the
    // picture is black there, and the view around it must stay black too),
    // until the game draws a wipe again, or for at most four seconds.
    bool held = !fresh && sWipeClosed >= 0.99f && port_host_time_ns() - sWipeAt < 4000000000ll;
    *kind = sWipeKind;
    *closed = fresh ? sWipeClosed : held ? 1.0f : 0.0f;
    *rgb = sWipeRgb;
}

// Pointer touches reported by the game (see port_vr_pointer_touched).
std::atomic<int64_t> sTouchPulseAt{0};  // start of the latest pulse
std::atomic<int64_t> sTouchTaken{0};    // pulse last handed to takePointerTouch
std::atomic<uint64_t> sLastTouchId{0};
std::atomic<int64_t> sLastTouchSeen{0};
float sAimLength = 1.0f;
// How far the pointer reaches into the world (game units), reported by the
// game each frame (see port_vr_pointer_reach).
std::atomic<float> sReachWorld{0.0f};
std::atomic<int64_t> sReachAt{0};

// Fade through black when the presentation changes (virtual screen <->
// diorama) or the rig jumps, so the world never switches under the player.
const float kFadeHalf = 0.2f;  // seconds out, then the same back in
float sFade = 0.0f;            // 0 = fully visible, 1 = black
float sVignette = 0.0f;        // current comfort vignette strength
bool sFadingOut = false;
bool sShownVrMode = false;     // presentation currently on screen

// Hold-A-to-skip indicator (cutscene_skip.cpp): a ring at the lower right of
// the view that fills while A is held, spins while a cutscene is
// fast-forwarded (the view dimmed to black meanwhile), and pops once the
// skip is done.
float sSkipFill = 0.0f;   // shown fill: drains back when A is let go early
float sSkipAlpha = 0.0f;
float sSkipPop = -1.0f;   // 0..1 while popping after a skip, < 0 otherwise
float sSkipSpin = 0.0f;   // spinner head, turns
float sSkipDim = 0.0f;    // view darkened while fast-forwarding
bool sSkipForwarding = false;
unsigned sSkipsSeen = 0;

// Brightness of what is drawn over the view (panels, laser).
float overlayBrightness() { return (1.0f - sFade) * (1.0f - sWipeDim) * (1.0f - sSkipDim); }
// The game draws its save, error and HOME windows over its own wipe, as on a
// TV: after a Power Star the save window comes up on a closed wipe.  In the
// diorama they are on the HUD panel, and dimmed with the wipe they were
// invisible, the laser too, so the player could not answer them.  The panel
// keeps its light while one is up, and the laser while one is up or the
// pointer is on menus.
float hudBrightness() { return (1.0f - sFade) * (sSystemWindow ? 1.0f : 1.0f - sWipeDim) * (1.0f - sSkipDim); }
float laserBrightness() { return (1.0f - sFade) * (sSystemWindow || sMenuPointer ? 1.0f : 1.0f - sWipeDim) * (1.0f - sSkipDim); }

gpu::EfbTarget sEye[2], sHud, sFlat;
bool sVrMode = false;
vr::RigState sRig;
vr::RigParams sRigParams;
// PETARI_CUTTEST: a much wider cutaway, to see it in captures.
bool sCutawayTest = false;
// Comfort settings (see vr::loadSettings).
bool sCutawayOn = true;
// How strong the vignette is (0..1, see vr_draw.h: from 0.3 a tighter tunnel
// as it grows): at the slowest smooth movement and at full speed (1 rad/s),
// with the comfort vignette on; with it off, `fast` is the strength of the
// old speed curve.
float sVignetteSlow = 0.3f, sVignetteFast = 0.5f;
#ifdef __ANDROID__
float sResolution = 1.6f;     // largest eye size, relative to the headset's recommended one
#else
// Steam Frame: 0.9 of SteamVR's recommended size renders both eyes every
// refresh at 120 Hz with some headroom.  A scene that needs more GPU lowers
// the size (down to min_resolution) before the pacing gives up a refresh:
// a step in sharpness shows less than every image doubling at 60 Hz.
float sResolution = 0.9f;
#endif
float sRefreshRate = 120.0f;  // requested display refresh rate, Hz
bool sHighClocks = true;      // ask for Meta's SustainedHigh CPU/GPU levels
bool sHaptics = true;         // controller haptics: rumble and pointer ticks (haptics)
bool sSpaceWarp = true;       // Application SpaceWarp at 120 Hz
bool sSuperRes = true;        // Meta Quest Super Resolution (eye at render size)
bool sSharpen = false;        // AMD FidelityFX CAS in the composite
float sSharpness = 0.5f;      // its strength, 0..1
// Black frame insertion (black_frames, Vulkan at 120 Hz in the diorama): each
// game frame lit on one refresh, black on the next (xr_app.cpp), and the
// picture boosted by black_frame_boost to make up for the light.
bool sBlackFrames = false;
// In-between frames (in_between_frames): the eyes are drawn on every 120 Hz
// refresh but the game makes 60 frames a second.  The world already moves
// on every refresh (the rig runs per refresh and the game's draws go back to
// world space through their own frame's camera), but Mario was drawn where
// his game frame put him, so the eye following him saw him twice.  His
// draws (the player markers) are moved along his last step, as far as the
// time since his frame came says (extrapolated: no added delay).
bool sInBetween = true;
struct InBetween {
    bool have = false;        // the last two game frames had Mario
    uint64_t frame = 0;       // the newest game frame's number
    double shownAt = 0.0;     // display time of its first refresh, seconds
    double period = 1.0 / 60.0;
    xm::Vec3 pos{0, 0, 0}, step{0, 0, 0};  // Mario's centre (world) and his last step
    bool ok = false;          // the step may be extrapolated
    int moved = 0, refreshes = 0, refused = 0;  // for the log
    double loggedAt = 0.0;
} sIb;
float sBlackBoost = 1.5f;
bool sBlackFramesOn = false;  // in effect for this refresh (vr::setBlackFrames)
#ifdef __ANDROID__
float sMinScale = 0.8f;       // lowest render scale (min_resolution)
#else
float sMinScale = 0.8f;       // lowest render scale (min_resolution)
#endif
float sViewMargin = 0.0f;     // extra field of view drawn round each eye's in the diorama, as a share of it (view_margin)
bool sGiantScreen = true;     // gameplay on the giant virtual screen (giant_screen; the default at first start)
bool sStereoScreen = false;   // the giant screen's picture as a stereo pair (stereo_screen)
float sStereoDepth = 1.75f;   // how far before the farthest things Mario is drawn, in eye distances (stereo_depth)
float sStereoFar = 0.95f;     // the farthest things' distance apart on the screen, in eye distances (stereo_far)
float sStereoSize = 0.8f;     // each picture's size relative to the screen's single one (stereo_resolution)
float sSkipHold = 1.0f;       // seconds A is held to skip a cutscene (skip_hold)
bool sInvertCamera = true;    // the right stick's turns swapped (invert_camera)
bool sShakeSpin = true;       // a flick of a controller spins (shake_spin)
float sSpinShakeStrength = 1.0f;  // the flick's speed that spins, relative to 1.5 m/s (spin_shake_strength)
bool sComfortVignette = true;  // a gentle vignette for every smooth movement of the view (comfort_vignette)
// Which kinds of cutscene stay in the diorama (cutscene_*): in the order of
// the kinds in GameScene.cpp (stars, bosses, observatory, storybook, friends,
// mario, other, event camera).
bool sCutsceneDiorama[8] = {true, true, true, true, false, true, true, true};  // Lumas and friends off by default
bool sDioramaCounters = true;      // the coin, Star Bit, lives and star counters and the health meter show in the diorama (diorama_counters)
bool sDioramaTransitions = true;  // launch stars, pipes and arrivals stay in the diorama (diorama_transitions)
float sStarBitSpeed = 3.0f;   // how fast shot Star Bits fly, 1 = as in the game (star_bit_speed)
bool sSmoothTurn = true;      // the right stick turns the diorama smoothly, not in steps (smooth_turn)
// The stick's smooth turn (rad/s) and when it was set (host ns): input comes
// from the frame loop's thread, the rig is updated on the game's.
std::atomic<float> sStickTurn{0.0f}, sStickTilt{0.0f};
std::atomic<bool> sTiltReset{false};                    // the stick's click, for the rig
std::atomic<float> sAdjustAmount{0.0f};                 // the height / size adjust's deflection (0..1) and when
std::atomic<int64_t> sAdjustAt{0};
std::atomic<int64_t> sStickTurnAt{0};
float sTurnSpeed = 120.0f;    // top speed of the stick's turn, degrees a second (turn_speed)
float sTiltSpeed = 60.0f;     // top speed of the stick's tilt, degrees a second (tilt_speed)
float sSnapTurnAngle = 45.0f; // a snap turn's step, degrees, while smooth_turn is off (snap_turn_angle)
bool sLeftHanded = false;     // the left controller points and the right hand's controls swap (left_handed)
// How far the view is pitched up, degrees, on the giant screen and in the
// diorama (screen_tilt, diorama_tilt; xr_app.cpp tilts the app's space).
float sScreenTilt = 0.0f, sDioramaTilt = 0.0f;
// The room around the giant screen instead of the dark (passthrough): the
// eye images are see-through where nothing is drawn, over the headset's
// passthrough layer (xr_app.cpp).
bool sPassthrough = false;       // the setting
bool sPassAvailable = false;     // the headset can show its passthrough
float sPassAmount = 0.0f;        // how far the room is faded in, 0..1
float sSwapchainScale = 0.0f;    // the eye swapchains' size, fixed when they are made
float sRefreshRates[8];          // the display's refresh rates (xr_app.cpp)
int sRefreshRateCount = 0;
bool sFlatFresh = false;      // the virtual screen's picture was drawn since its layer last took it
bool sUiLayers = false;       // the panels with text go out as compositor layers (vr::setUiLayers)
bool sHudFresh = false;       // eye 0 drew the HUD since the HUD layer last took it
int sHudDraws = 0;            // draws in that HUD
float sHudLayerBrightness = -1.0f;  // hudBrightness() the HUD layer image was last drawn with
float sCutAmount = 0.0f;  // cutaway grown in (1) while the player is hidden
xm::Mat4 sStageFromView = xm::Mat4::identity();
uint64_t sLastFrame = 0;
std::string sSettingsPath;  // petari_vr.ini

// Panels in stage space (the app's space: its origin is the head's position
// when the session started, facing where it faced; see xr_app.cpp).
// The virtual screen (menus, cutscenes): 3.2 m wide 2.6 m away.  The giant
// screen (gameplay from the game's camera): 5.33 m wide (3 m tall),
// screen_distance away; at the default 4.5 m it spans 61 deg, a big TV seen
// from the couch (at 66 deg and 4.6 m the picture filled the view, and
// every swing of the game camera moved most of what the player saw).
float sScreenDistance = 4.5f;
std::string sGamePath;  // game_path
xm::Vec3 screenCenter() { return sGiantScreen ? xm::Vec3{0.0f, 0.0f, -sScreenDistance} : xm::Vec3{0.0f, 0.0f, -2.6f}; }
float screenWidth() { return sGiantScreen ? 5.33f : 3.2f; }
const xm::Vec3 kHudCenter{0.0f, -0.08f, -1.0f};
const float kHudWidth = 1.45f;

// ---------------------------------------------------------------------------
// The giant screen in stereoscopic 3D (stereo_screen).  The game frame is
// replayed twice from the game's own camera, once for each eye, with the 3D
// draws shifted sideways by their depth (gpu::EyeView::flatStereo): as from
// two cameras a little apart whose frustums meet at the "convergence" depth.
// What is that far from the camera looks to be on the screen itself, what is
// farther lies behind it as through a window, and what is nearer comes out
// in front.  Each eye is shown its own picture (two layers, or the eye
// images' own panels).
//
// Depth: how far apart the two pictures draw a point, in distances between
// the player's eyes (taken from the two eye poses), is
//     stereo_far - stereo_depth * (Mario's depth / the point's depth)
// positive: behind the screen, negative: before it.  The farthest things
// (the sky) get stereo_far, 0.95: the lines of sight to them are almost
// parallel, as to things at infinity, and more would make the eyes turn
// outwards.  That is as far behind the screen as anything can look, and it
// is little: under a degree between the screen 4.5 m away and infinity.
// With the whole scene behind the screen (stereo_depth about 0.5) the 3D was
// barely there.  So the scene comes out of the screen instead: stereo_depth
// (1.75, the settings panel's "3D depth") is how far before the farthest
// things Mario is drawn.  At 1.75 he stands two metres before the screen and
// the ground before him nearer still: a model of the world reaching out of
// the screen, several times the depth.  The convergence that gives is stereo_depth / stereo_far times
// Mario's depth (or that of what the camera looks at, if nearer); it follows
// the camera smoothly, and jumps when the camera does.  Nothing is drawn more
// than kStereoNear eye distances apart before the screen (2.5: 1.3 m from the
// player with the screen 4.5 m away), whatever comes right up to the camera.
// The HUD (the draws between the HUD markers: counters, text, menus, the
// pointer's cursor) would look wrong on the screen itself, behind the scene
// it covers.  It floats before the screen as a whole, where the ground
// half as far as Mario is drawn (stereo_far - 2 * stereo_depth, when that is
// before the screen).  Everything else drawn flat stays on the screen.
// The pointer's cursor is part of the HUD, but floating there it stopped
// short of the scene it points into (the eyes on what it pointed at saw it
// double).  While it points into the scene it is drawn as far apart as the
// point under it (port_vr_pointer_depth: the game's own ray through the
// cursor against the map), so it lies on what it points at; on menus it
// stays with the HUD.
// Cost: the GPU's time for a frame goes mostly with the pixels drawn, so the
// two pictures are smaller than the single one (stereo_resolution, 0.8:
// 1638x922 for 2048x1152, still about a texel for each display pixel with
// the screen 4.5 m away).  They go into the lower left part of the layers'
// images as they are, and the compositor does the one scaling to the display.
// ---------------------------------------------------------------------------
const float kStereoNear = 2.5f;  // the nearest things' distance apart before the screen, in eye distances
gpu::EfbTarget sFlatPair[2];    // the left and the right eye's picture
bool sFlatRightFresh = false;   // the right one was drawn since its layer last took it
bool sStereoFrame = false;      // the game frame on show is rendered as a stereo pair
bool sStereoShown = false;      // the picture last finished for the screen is a stereo pair
// The screen's 3D pictures (the giant screen's gameplay, a flight on the
// virtual screen) follow the GPU's load as the diorama's eyes do: they are
// drawn smaller while it cannot keep up (the screen's render scale, see
// updateScale).  A smaller single picture goes into sFlatPair[0] and is
// shown through the layer's image rectangle, as a pair's pictures are; menus
// and movies keep the full size (sFlat).
bool sScaledFrame = false;      // the game frame on show is drawn as one smaller picture
bool sScaledShown = false;      // the picture last finished for the screen is one
int sPictureW = 0, sPictureH = 0;  // the size of the pictures last finished in sFlatPair
float sConvergence = 0.0f;      // game units, following the camera
float sStereoShift = 0.0f;      // the farthest things' shift for one eye, in half screen widths
float sStereoHudShift = 0.0f;   // the HUD's, the other way
float sPointerParallax = -1.0f; // the pointer cursor's shift on the scene, in shifts of the farthest things
bool sPointerOnHud = false;     // the pointer is on menus: its cursor goes with the HUD
// The depth of the point under the game's pointer cursor (see
// port_vr_pointer_depth).
std::atomic<float> sPointerDepth{0.0f};
std::atomic<int64_t> sPointerDepthAt{0};

// Once per frame of a stereo pair: the convergence for the frame's camera,
// and the shifts for the distance between the player's eyes.
void updateStereo(const vr::FrameInfo& frame, const gpu::CameraInfo& cam, float dt) {
    auto depth = [&cam](const float* p) { return -(cam.view[8] * p[0] + cam.view[9] * p[1] + cam.view[10] * p[2] + cam.view[11]); };
    float d = depth(cam.watch);
    if (cam.flags & PORT_GX_CAMERA_PLAYER) {
        float player = depth(cam.player);
        if (player > 50.0f) d = d > 50.0f ? fminf(d, player) : player;
    }
    if (!(d > 50.0f)) d = 1500.0f;  // nothing in front of the camera to go by
    float target = fminf(6000.0f, fmaxf(150.0f, d * sStereoDepth / sStereoFar));
    if (!sStereoShown || sConvergence <= 0.0f || target > 2.0f * sConvergence || target < 0.5f * sConvergence) {
        sConvergence = target;  // the first frame, or a cut
    } else {
        sConvergence += (target - sConvergence) * (1.0f - powf(0.5f, dt / 0.4f));
    }
    float ipd = xm::length(frame.eyes[1].position - frame.eyes[0].position);
    ipd = ipd > 0.045f && ipd < 0.08f ? ipd : 0.063f;
    sStereoShift = sStereoFar * ipd / screenWidth();
    sStereoHudShift = fminf(kStereoNear, fmaxf(0.0f, 2.0f * sStereoDepth - sStereoFar)) * ipd / screenWidth();
    // The cursor follows the depth under it quickly, but not in jumps as it
    // crosses an edge.
    float under = port_host_time_ns() - sPointerDepthAt.load() < 250000000 ? sPointerDepth.load() : 0.0f;
    float parallax = under > 1.0f ? fminf(kStereoNear / sStereoFar, fmaxf(-1.0f, sConvergence / under - 1.0f)) : -1.0f;
    sPointerParallax += (parallax - sPointerParallax) * (1.0f - powf(0.5f, dt / 0.05f));
    sPointerOnHud = (cam.flags & PORT_GX_CAMERA_POINTER_UI) != 0;
}

// Targets of sizes no longer in use are kept for a while rather than
// destroyed: the dynamic resolution steps between a handful of sizes, and
// making a target anew stalled the render thread for 10 ms and more each
// time (a missed refresh, with the held frame ghosting).  About 24 MB each
// at the eyes' size; at most a dozen are kept.
std::vector<gpu::EfbTarget> sSpareTargets;

void ensureTarget(gpu::EfbTarget& t, int w, int h) {
    if (t.width == w && t.height == h) return;
    if (t.fbo) {
        if (sSpareTargets.size() >= 12) {
            gpu::renderer().destroyTarget(sSpareTargets.front());
            sSpareTargets.erase(sSpareTargets.begin());
        }
        sSpareTargets.push_back(t);
    }
    for (size_t i = 0; i < sSpareTargets.size(); i++) {
        if (sSpareTargets[i].width == w && sSpareTargets[i].height == h) {
            t = sSpareTargets[i];
            sSpareTargets.erase(sSpareTargets.begin() + (long)i);
            return;
        }
    }
    t = gpu::renderer().createTarget(w, h);
}

// A panel of the given width (height from the texture aspect) at `center`,
// facing +Z.
xm::Mat4 panelModel(xm::Vec3 center, float width, float aspect) {
    xm::Mat4 m = xm::translation(center);
    xm::Mat4 s = xm::Mat4::identity();
    s.at(0, 0) = width;
    s.at(1, 1) = width / aspect;
    return m * s;
}

void drawQuad(gpu::TexHandle texture, const xm::Mat4& mvp, bool opaque, float alpha, float brightness) {
    vrdraw::draw().quad(texture, mvp.m, opaque, alpha, brightness);
}

void drawQuad(gpu::TexHandle texture, const xm::Mat4& mvp, bool opaque, float alpha) { drawQuad(texture, mvp, opaque, alpha, overlayBrightness()); }

void drawPanel(const gpu::EfbTarget& tex, const xm::Mat4& mvp, bool opaque) { drawQuad(tex.color, mvp, opaque, 1.0f); }

// Distance along the ray to the plane of a panel facing +Z (1 m if parallel
// or behind).
float panelDistance(xm::Vec3 o, xm::Vec3 d, xm::Vec3 center) {
    if (fabsf(d.z) < 1e-4f) return 1.0f;
    float t = (center.z - o.z) / d.z;
    return t > 0.0f ? t : 1.0f;
}

// The frame the eyes were last rendered for (the overlay layers face its head).
vr::FrameInfo sOverlayFrame{};

bool laserShown() {
    if (!sAimValid || laserBrightness() <= 0.0f) return false;
    // On the giant screen the game's own cursor shows where the controller
    // points (see drawLaser).
    return !(sGiantScreen && !sVrMode && !sAimOnPanel && !vr::setupActive());
}

// A layer's orientation from its axes (the image faces +Z).
xm::Quat basisQuat(xm::Vec3 x, xm::Vec3 y, xm::Vec3 z) {
    xm::Mat4 b = xm::Mat4::identity();
    xm::Vec3 axes[3] = {x, y, z};
    for (int c = 0; c < 3; c++) {
        b.at(0, c) = axes[c].x;
        b.at(1, c) = axes[c].y;
        b.at(2, c) = axes[c].z;
    }
    return xm::quatFromMatrix(b);
}

// Beam from the right controller to where it points, plus a reticle there.
void drawLaser(const vr::EyeInfo& eye, const xm::Mat4& viewProj) {
    if (!sAimValid || laserBrightness() <= 0.0f) return;
    // On the giant screen the game's own cursor shows where the controller
    // points, as on a TV: no beam from the controller to it.  The VR layer's
    // own panels have no cursor, so the beam stays for those.  Nor on any
    // screen in 3D, where the cursor lies in the scene's depth and a beam
    // would end on the screen's plane.
    if ((sGiantScreen || sStereoShown) && !sVrMode && !sAimOnPanel && !vr::setupActive()) return;
    xm::Vec3 p0 = sAimOrigin, p1 = sAimOrigin + sAimDir * sAimLength;
    xm::Vec3 toEye = xm::normalize(eye.position - (p0 + p1) * 0.5f);
    xm::Vec3 across = xm::normalize(xm::cross(sAimDir, toEye));
    // A little wider at the far end, so a beam reaching metres into the
    // world stays visible there.
    xm::Vec3 side = across * 0.0012f, side1 = across * (0.0012f + 0.0008f * sAimLength);
    vrdraw::Draw& draw = vrdraw::draw();
    draw.overlayBegin(viewProj.m);
    // Beam: corners ordered for a strip (x across, y along).
    float beam[12] = {p0.x - side.x, p0.y - side.y, p0.z - side.z, p0.x + side.x, p0.y + side.y, p0.z + side.z,
                      p1.x - side1.x, p1.y - side1.y, p1.z - side1.z, p1.x + side1.x, p1.y + side1.y, p1.z + side1.z};
    const float beamColor[4] = {0.75f, 0.9f, 1.0f, 0.8f * laserBrightness()};
    draw.overlayQuad(beam, beamColor, vrdraw::kShapeBeam, nullptr);
    // Reticle facing the eye, sized to stay readable with distance; it swells
    // and brightens for a moment when the pointer touches a new target.
    float pulse = 1.0f - (float)(port_host_time_ns() - sTouchPulseAt.load()) / 250000000.0f;
    pulse = pulse > 0.0f ? pulse : 0.0f;
    float r = (0.008f + 0.01f * sAimLength) * (1.0f + 0.6f * pulse);
    xm::Vec3 n = xm::normalize(eye.position - p1);
    xm::Vec3 u = xm::normalize(xm::cross(fabsf(n.y) < 0.9f ? xm::Vec3{0, 1, 0} : xm::Vec3{1, 0, 0}, n));
    xm::Vec3 v = xm::cross(n, u);
    u = u * r;
    v = v * r;
    float ret[12] = {p1.x - u.x - v.x, p1.y - u.y - v.y, p1.z - u.z - v.z, p1.x + u.x - v.x, p1.y + u.y - v.y, p1.z + u.z - v.z,
                     p1.x - u.x + v.x, p1.y - u.y + v.y, p1.z - u.z + v.z, p1.x + u.x + v.x, p1.y + u.y + v.y, p1.z + u.z + v.z};
    const float retColor[4] = {1.0f, 0.95f + 0.05f * pulse, 0.55f + 0.45f * pulse, 0.95f * laserBrightness()};
    draw.overlayQuad(ret, retColor, vrdraw::kShapeReticle, nullptr);
    draw.overlayEnd();
}

void updateSkipIndicator(float dt) {
    float progress;
    int forwarding;
    unsigned skips;
    port_skip_indicator(&progress, &forwarding, &skips);
    bool skipped = skips != sSkipsSeen;
    sSkipsSeen = skips;
    if (forwarding) {
        sSkipFill = 1.0f;
        sSkipAlpha = 1.0f;
        sSkipPop = -1.0f;
        sSkipSpin = fmodf(sSkipSpin + dt * 1.2f, 1.0f);
    } else if (sSkipForwarding || skipped) {
        sSkipPop = 0.0f;  // done: the full ring pops away
        sSkipFill = 0.0f;
        sSkipAlpha = 0.0f;
    } else {
        // Shown from a fifth of the hold on, so a tap (advancing a text box)
        // does not flash it; full when the skip happens.
        float fill = fminf(1.0f, fmaxf(0.0f, (progress - 0.2f) / 0.8f));
        sSkipFill = fill >= sSkipFill ? fill : fmaxf(fill, sSkipFill - dt * 2.5f);
        float alpha = progress > 0.2f ? 1.0f : 0.0f;
        sSkipAlpha = alpha > sSkipAlpha ? fminf(alpha, sSkipAlpha + dt / 0.12f) : fmaxf(alpha, sSkipAlpha - dt / 0.25f);
    }
    sSkipForwarding = forwarding;
    if (sSkipPop >= 0.0f) {
        sSkipPop += dt / 0.35f;
        if (sSkipPop >= 1.0f) sSkipPop = -1.0f;
    }
    sSkipDim = forwarding ? fminf(1.0f, sSkipDim + dt / 0.25f) : fmaxf(0.0f, sSkipDim - dt / 0.4f);
}

// Head-locked: 0.9 m ahead, a little right of and below the centre of view.
void drawSkipIndicator(const vr::FrameInfo& frame, const xm::Mat4& viewProj) {
    bool popping = sSkipPop >= 0.0f;
    float alpha = popping ? 1.0f - sSkipPop : sSkipAlpha;
    if (alpha <= 0.0f) return;
    xm::Quat q = frame.eyes[0].orientation;
    xm::Vec3 head = (frame.eyes[0].position + frame.eyes[1].position) * 0.5f;
    xm::Vec3 c = head + xm::rotate(q, xm::Vec3{0.22f, -0.18f, -0.9f});
    float half = 0.5f * 0.085f * (popping ? 1.0f + 0.4f * sSkipPop : 0.8f + 0.2f * sSkipAlpha);
    xm::Vec3 u = xm::rotate(q, xm::Vec3{half, 0.0f, 0.0f});
    xm::Vec3 v = xm::rotate(q, xm::Vec3{0.0f, half, 0.0f});
    float quad[12] = {c.x - u.x - v.x, c.y - u.y - v.y, c.z - u.z - v.z, c.x + u.x - v.x, c.y + u.y - v.y, c.z + u.z - v.z,
                      c.x - u.x + v.x, c.y - u.y + v.y, c.z - u.z + v.z, c.x + u.x + v.x, c.y + u.y + v.y, c.z + u.z + v.z};
    const float color[4] = {1.0f, 1.0f, 1.0f, alpha};
    const float ring[3] = {popping ? 1.0f : sSkipFill, sSkipForwarding ? sSkipSpin : -1.0f, popping ? 1.0f - sSkipPop : 0.0f};
    vrdraw::Draw& draw = vrdraw::draw();
    draw.overlayBegin(viewProj.m);
    draw.overlayQuad(quad, color, vrdraw::kShapeSkipRing, ring);
    draw.overlayEnd();
}

// Ray (stage space) against a panel; returns the Wii pointer position
// (-1..1, x right, y down) if it hits.
bool rayPanel(xm::Vec3 o, xm::Vec3 d, xm::Vec3 center, float width, float aspect, float* px, float* py) {
    if (fabsf(d.z) < 1e-4f) return false;
    float t = (center.z - o.z) / d.z;
    if (t <= 0.0f) return false;
    xm::Vec3 hit = o + d * t;
    float height = width / aspect;
    *px = (hit.x - center.x) / (width * 0.5f);
    *py = -(hit.y - center.y) / (height * 0.5f);
    return *px > -1.3f && *px < 1.3f && *py > -1.3f && *py < 1.3f;
}


// Headset view for the game's object culling (see port_vr_cull_view) and the
// diorama's axes for Mario's movement (port_vr_move_axes), in world space.
std::mutex sCullLock;
bool sCullValid = false;
float sCullMtx[12], sCullTanX = 1.0f, sCullTanY = 1.0f;
float sMainView[12];          // the game's main camera this frame (port_vr_main_view)
bool sMainViewValid = false;
xm::Vec3 sMoveRight{1, 0, 0}, sMoveUp{0, 1, 0}, sMoveForward{0, 0, -1};

void publishCullView(const vr::FrameInfo& frame) {
    // Centre eye in stage space.
    const vr::EyeInfo& e0 = frame.eyes[0];
    const vr::EyeInfo& e1 = frame.eyes[1];
    xm::Vec3 pos = (e0.position + e1.position) * 0.5f;
    xm::Quat q = e0.orientation;
    xm::Vec3 left = vr::stageDirToWorld(sRig, xm::rotate(q, {-1, 0, 0}));
    xm::Vec3 up = vr::stageDirToWorld(sRig, xm::rotate(q, {0, 1, 0}));
    xm::Vec3 fwd = vr::stageDirToWorld(sRig, xm::rotate(q, {0, 0, -1}));
    xm::Vec3 p = vr::stageToWorld(sRig, sRigParams, pos);
    std::lock_guard<std::mutex> lock(sCullLock);
    float m[12] = {left.x, up.x, fwd.x, p.x, left.y, up.y, fwd.y, p.y, left.z, up.z, fwd.z, p.z};
    memcpy(sCullMtx, m, sizeof(m));
    sMoveRight = vr::stageDirToWorldLevel(sRig, {1, 0, 0});
    sMoveUp = vr::stageDirToWorldLevel(sRig, {0, 1, 0});
    sMoveForward = vr::stageDirToWorldLevel(sRig, {0, 0, -1});
    // Both eyes' field of view plus a margin for head motion before the next
    // game frame is shown.
    sCullTanX = frame.cullTanX * 1.35f;
    sCullTanY = frame.cullTanY * 1.35f;
    sCullValid = true;
}

extern "C" uint64_t port_gx_recording_frame(void);

// Aim ray in game world space (see port_vr_pointer_ray).
std::mutex sRayLock;
bool sRayValid = false;
float sRayWorld[6];

}  // namespace

extern "C" int port_vr_pointer_in_world(void) { return sPointerInWorld.load(); }

extern "C" void port_vr_wipe(int kind, float closed, unsigned int rgb) {
    std::lock_guard<std::mutex> lock(sWipeLock);
    closed = closed < 0.0f ? 0.0f : closed > 1.0f ? 1.0f : closed;
    uint64_t frame = port_gx_recording_frame();
    // Two in one frame (a fade over the cinema frame's black): the more
    // closed one shows.
    if (frame == sWipeFrame && closed < sWipeClosed) {
        return;
    }
    sWipeKind = kind;
    sWipeClosed = closed;
    sWipeRgb = rgb;
    sWipeFrame = frame;
    sWipeAt = port_host_time_ns();
}

extern "C" int port_vr_diorama(void) { return sDioramaShown.load(); }

// Called by GameSystem::draw on every frame it records: whether a save, error
// or HOME window is drawn over the scene in it.
extern "C" void port_vr_system_window(int which) {
    if (which) sSystemWindowFrame.store(port_gx_recording_frame());
    sSaveWindowNow.store((which & 1) != 0);
}

namespace {
std::atomic<const void*> sTransitHost{nullptr};
// The transit in progress is shown on the screen whatever
// diorama_transitions says: a cannon while it is aimed (MarioLauncher.cpp),
// through the cannon's own view, by pointing at the screen.
std::atomic<bool> sTransitOnScreen{false};
}  // namespace

extern "C" void port_vr_transit_begin(const void* host) {
    sTransitHost.store(host);
    sTransitOnScreen.store(false);
}

extern "C" void port_vr_transit_end(const void* host) {
    const void* expected = host;
    if (sTransitHost.compare_exchange_strong(expected, nullptr)) sTransitOnScreen.store(false);
}

extern "C" void port_vr_transit_on_screen(int on) { sTransitOnScreen.store(on != 0); }
extern "C" int port_vr_transit_shown_on_screen(void) { return sTransitHost.load() && sTransitOnScreen.load() ? 1 : 0; }

extern "C" const void* port_vr_transit_host(void) { return sTransitHost.load(); }

// 1 while the counters and the health meter are left out (CoinCounter.cpp and
// the others): the diorama is on show and its Counters switch is off, or the
// save window is up there.  Over the closed wipe after a Power Star the save
// window is lit on the HUD panel, and the counters ringed it on the black.
// Menus keep them as the game has them.
extern "C" int port_vr_hide_counters(void) {
    return sDioramaShown.load() && (!sDioramaCounters || sSaveWindowNow.load()) ? 1 : 0;
}
extern "C" int port_vr_diorama_transitions(void) { return sDioramaTransitions ? 1 : 0; }
// Speed factor of a Star Bit the player shoots (StarPieceDirector.cpp).
extern "C" float port_vr_star_bit_speed(void) { return sStarBitSpeed; }
// 1 when that kind of cutscene (GameScene.cpp's list) stays in the diorama.
extern "C" int port_vr_cutscene_diorama(int type) { return type >= 0 && type < 8 ? (sCutsceneDiorama[type] ? 1 : 0) : 1; }

extern "C" void port_vr_pointer_touched(unsigned long long id) {
    int64_t now = port_host_time_ns();
    if (id != sLastTouchId.load() || now - sLastTouchSeen.load() > 200000000) {
        sTouchPulseAt.store(now);  // a new target, or back after a gap
    }
    sLastTouchId.store(id);
    sLastTouchSeen.store(now);
}

extern "C" void port_vr_pointer_depth(float depth) {
    sPointerDepth.store(depth);
    sPointerDepthAt.store(port_host_time_ns());
}

extern "C" void port_vr_pointer_reach(float distance) {
    sReachWorld.store(distance);
    sReachAt.store(port_host_time_ns());
}

extern "C" int port_vr_pointer_ray(float* origin, float* dir) {
    std::lock_guard<std::mutex> lock(sRayLock);
    if (!sRayValid || !sPointerInWorld.load()) return 0;
    memcpy(origin, sRayWorld, 3 * sizeof(float));
    memcpy(dir, sRayWorld + 3, 3 * sizeof(float));
    return 1;
}

extern "C" int port_vr_cull_view(float* cameraMtx, float* tanHalfX, float* tanHalfY) {
    std::lock_guard<std::mutex> lock(sCullLock);
    if (!sCullValid) return 0;
    memcpy(cameraMtx, sCullMtx, sizeof(sCullMtx));
    *tanHalfX = sCullTanX;
    *tanHalfY = sCullTanY;
    return 1;
}

extern "C" void port_vr_main_view(const float* viewMtx) {
    std::lock_guard<std::mutex> lock(sCullLock);
    memcpy(sMainView, viewMtx, sizeof(sMainView));
    sMainViewValid = true;
}

extern "C" int port_vr_billboard_rot(const float* viewMtx, const float* mtx, float* rot) {
    float h[12];
    {
        std::lock_guard<std::mutex> lock(sCullLock);
        if (!sCullValid || !sMainViewValid) return 0;
        // Only what the main camera draws stands in the diorama: the HUD's
        // particles (an identity view), its 3D models and the mirror's
        // camera keep facing their own camera.
        for (int i = 0; i < 12; i++) {
            if (fabsf(viewMtx[i] - sMainView[i]) > ((i & 3) == 3 ? 0.5f : 1e-4f)) return 0;
        }
        memcpy(h, sCullMtx, sizeof(h));
    }
    // The eye and the headset's right axis in the game camera's view space
    // (the rows of its rotation, without any scale, and its translation).
    xm::Vec3 rows[3];
    for (int r = 0; r < 3; r++) rows[r] = xm::normalize({viewMtx[r * 4], viewMtx[r * 4 + 1], viewMtx[r * 4 + 2]});
    xm::Vec3 eyeW{h[3], h[7], h[11]}, rightW{-h[0], -h[4], -h[8]};
    xm::Vec3 eye{xm::dot(rows[0], eyeW) + viewMtx[3], xm::dot(rows[1], eyeW) + viewMtx[7], xm::dot(rows[2], eyeW) + viewMtx[11]};
    xm::Vec3 headRight{xm::dot(rows[0], rightW), xm::dot(rows[1], rightW), xm::dot(rows[2], rightW)};
    // Facing the eye from where the billboard stands (so turning the head
    // alone moves nothing), upright as it was to the game camera (its view
    // space's up), so the head's tilt does not roll it either.
    xm::Vec3 back = xm::Vec3{eye.x - mtx[3], eye.y - mtx[7], eye.z - mtx[11]};
    if (xm::length(back) < 1e-3f) return 0;
    back = xm::normalize(back);
    xm::Vec3 right = xm::cross(xm::Vec3{0.0f, 1.0f, 0.0f}, back);
    if (xm::length(right) < 1e-3f) right = headRight - back * xm::dot(headRight, back);  // seen from straight above or below
    if (xm::length(right) < 1e-3f) return 0;
    right = xm::normalize(right);
    xm::Vec3 up = xm::cross(back, right);
    const xm::Vec3 cols[3] = {right, up, back};
    for (int c = 0; c < 3; c++) {
        rot[0 * 3 + c] = cols[c].x;
        rot[1 * 3 + c] = cols[c].y;
        rot[2 * 3 + c] = cols[c].z;
    }
    return 1;
}

extern "C" int port_vr_move_axes(float* right, float* up, float* forward) {
    std::lock_guard<std::mutex> lock(sCullLock);
    if (!sCullValid) return 0;
    const xm::Vec3* v[3] = {&sMoveRight, &sMoveUp, &sMoveForward};
    float* out[3] = {right, up, forward};
    for (int i = 0; i < 3; i++) {
        out[i][0] = v[i]->x;
        out[i][1] = v[i]->y;
        out[i][2] = v[i]->z;
    }
    return 1;
}


namespace {

// Every numeric setting of petari_vr.ini (vr::Setting): the file's loader
// and the settings panel both go through this table.  The defaults are the
// values the variables start with (taken before the file is read).
#define FLAG(v) [] { return v ? 1.0f : 0.0f; }, [](float x) { v = x != 0.0f; }
#define NUMBER(v) [] { return v; }, [](float x) { v = x; }
vr::Setting sSettings[] = {
    {"diorama_scale", 0.05f, 20.0f, 0.0f, [] { return sRigParams.scale * 500.0f; }, [](float x) { sRigParams.scale = x / 500.0f; }},
    {"diorama_height", -3.0f, 3.0f, 0.0f, [] { return -sRigParams.anchor.y; }, [](float x) { sRigParams.anchor.y = -x; }},
    {"diorama_distance", 0.2f, 20.0f, 0.0f, [] { return -sRigParams.anchor.z; }, [](float x) { sRigParams.anchor.z = -x; }},
    {"follow_smoothing", 0.0f, 10.0f, 0.0f, NUMBER(sRigParams.posHalfLife)},
    {"turn_smoothing", 0.0f, 10.0f, 0.0f, NUMBER(sRigParams.rotHalfLife)},
    {"vignette_slow", 0.0f, 1.0f, 0.0f, NUMBER(sVignetteSlow)},
    {"vignette_fast", 0.0f, 1.0f, 0.0f, NUMBER(sVignetteFast)},
    {"comfort_vignette", 0.0f, 1.0f, 0.0f, FLAG(sComfortVignette)},
    {"cutaway", 0.0f, 1.0f, 0.0f, FLAG(sCutawayOn)},
    {"turn_with_camera", 0.0f, 1.0f, 0.0f, FLAG(sRigParams.turnWithCamera)},
    // 0 smooth, 1 steps, 2 off; the file also takes the words.
    {"gravity_turns", 0.0f, 2.0f, 0.0f, [] { return (float)sRigParams.gravityTurns; }, [](float x) { sRigParams.gravityTurns = (int)lroundf(x); }},
    {"diorama_tilt", -45.0f, 90.0f, 0.0f, NUMBER(sDioramaTilt)},
    {"skip_hold", 0.0f, 10.0f, 0.0f, [] { return sSkipHold; },
     [](float x) {
         sSkipHold = x;
         port_skip_set_hold_seconds(x);
     }},
    {"diorama_counters", 0.0f, 1.0f, 0.0f, FLAG(sDioramaCounters)},
    {"diorama_transitions", 0.0f, 1.0f, 0.0f, FLAG(sDioramaTransitions)},
    {"cutscene_stars", 0.0f, 1.0f, 0.0f, FLAG(sCutsceneDiorama[0])},
    {"cutscene_bosses", 0.0f, 1.0f, 0.0f, FLAG(sCutsceneDiorama[1])},
    {"cutscene_observatory", 0.0f, 1.0f, 0.0f, FLAG(sCutsceneDiorama[2])},
    {"cutscene_storybook", 0.0f, 1.0f, 0.0f, FLAG(sCutsceneDiorama[3])},
    {"cutscene_friends", 0.0f, 1.0f, 0.0f, FLAG(sCutsceneDiorama[4])},
    {"cutscene_mario", 0.0f, 1.0f, 0.0f, FLAG(sCutsceneDiorama[5])},
    {"cutscene_other", 0.0f, 1.0f, 0.0f, FLAG(sCutsceneDiorama[6])},
    {"cutscene_camera", 0.0f, 1.0f, 0.0f, FLAG(sCutsceneDiorama[7])},
    {"star_bit_speed", 1.0f, 5.0f, 0.0f, NUMBER(sStarBitSpeed)},
    {"smooth_turn", 0.0f, 1.0f, 0.0f, FLAG(sSmoothTurn)},
    {"turn_speed", 20.0f, 360.0f, 0.0f, NUMBER(sTurnSpeed)},
    {"snap_turn_angle", 10.0f, 90.0f, 0.0f, NUMBER(sSnapTurnAngle)},
    {"tilt_speed", 10.0f, 180.0f, 0.0f, NUMBER(sTiltSpeed)},
    {"left_handed", 0.0f, 1.0f, 0.0f, FLAG(sLeftHanded)},
    {"invert_camera", 0.0f, 1.0f, 0.0f, [] { return sInvertCamera ? 1.0f : 0.0f; },
     [](float x) {
         sInvertCamera = x != 0.0f;
         port_input_set_camera_inverted(sInvertCamera);
     }},
    {"shake_spin", 0.0f, 1.0f, 0.0f, FLAG(sShakeSpin)},
    {"spin_shake_strength", 0.2f, 1.6f, 0.0f, NUMBER(sSpinShakeStrength)},
    {"resolution", 0.5f, 2.0f, 0.0f, NUMBER(sResolution)},
    {"min_resolution", 0.5f, 2.0f, 0.0f, NUMBER(sMinScale)},
    {"view_margin", 0.0f, 0.3f, 0.0f, NUMBER(sViewMargin)},
    {"refresh_rate", 60.0f, 144.0f, 0.0f, NUMBER(sRefreshRate)},
    {"high_clocks", 0.0f, 1.0f, 0.0f, FLAG(sHighClocks)},
    {"haptics", 0.0f, 1.0f, 0.0f, FLAG(sHaptics)},
    {"space_warp", 0.0f, 1.0f, 0.0f, FLAG(sSpaceWarp)},
    {"super_resolution", 0.0f, 1.0f, 0.0f, FLAG(sSuperRes)},
    {"sharpening", 0.0f, 1.0f, 0.0f, FLAG(sSharpen)},
    {"sharpening_strength", 0.0f, 1.0f, 0.0f, NUMBER(sSharpness)},
    {"in_between_frames", 0.0f, 1.0f, 0.0f, FLAG(sInBetween)},
    {"black_frames", 0.0f, 1.0f, 0.0f, FLAG(sBlackFrames)},
    {"black_frame_boost", 1.0f, 2.0f, 0.0f, NUMBER(sBlackBoost)},
    {"giant_screen", 0.0f, 1.0f, 0.0f, FLAG(sGiantScreen)},
    {"screen_distance", 1.0f, 20.0f, 0.0f, NUMBER(sScreenDistance)},
    {"screen_tilt", -45.0f, 90.0f, 0.0f, NUMBER(sScreenTilt)},
    {"passthrough", 0.0f, 1.0f, 0.0f, FLAG(sPassthrough)},
    {"stereo_screen", 0.0f, 1.0f, 0.0f, FLAG(sStereoScreen)},
    {"stereo_depth", 0.25f, 3.0f, 0.0f, NUMBER(sStereoDepth)},
    {"stereo_far", 0.5f, 1.0f, 0.0f, NUMBER(sStereoFar)},
    {"stereo_resolution", 0.5f, 1.0f, 0.0f, NUMBER(sStereoSize)},
};
#undef FLAG
#undef NUMBER

void takeDefaults() {
    static bool sTaken = false;
    if (sTaken) return;
    sTaken = true;
    for (vr::Setting& setting : sSettings) {
        setting.def = setting.get();
    }
}

}  // namespace

namespace vr {

const Setting* findSetting(const char* key) {
    takeDefaults();
    for (const Setting& setting : sSettings) {
        if (!strcmp(setting.key, key)) return &setting;
    }
    return nullptr;
}

void loadSettings(const char* path) {
    takeDefaults();
    sSettingsPath = path;
    FILE* f = fopen(path, "r");
    if (!f) {
        return;
    }
    char line[1280];
    bool fastInFile = false;
    // The vignette's scale changed (a file without `vignette_scale = 2` has
    // the old one: its values are multiplied by 0.3, where 1.0 was what 0.3
    // is now); the panel writes the marker with the values.
    bool newVignetteScale = false;
    // Before 1.2.0 the Frame's panel had one Resolution row that wrote it as
    // both min_resolution and resolution; a file without
    // `resolution_range = 1` and the two equal gets the lowest a step pair
    // below (0.1), so the dynamic resolution has room.
    bool resolutionRange = false;
    while (fgets(line, sizeof(line), f)) {
        float scale;
        if (sscanf(line, " vignette_scale = %f", &scale) == 1 && scale >= 2.0f) newVignetteScale = true;
        if (sscanf(line, " resolution_range = %f", &scale) == 1 && scale >= 1.0f) resolutionRange = true;
    }
    rewind(f);
    while (fgets(line, sizeof(line), f)) {
        char key[64];
        float value;
        char text[1024];
        if (sscanf(line, " game_path = %1023[^\r\n]", text) == 1) {
            sGamePath = text;
            while (!sGamePath.empty() && sGamePath.back() == ' ') sGamePath.pop_back();
            port_log("%s: game_path = %s", path, sGamePath.c_str());
            continue;
        }
        if (sscanf(line, " renderer = %31[A-Za-z0-9_]", text) == 1) {
            continue;  // the graphics API, read by gpu::selectRenderer
        }
        // gravity_turns = smooth | steps | off (or 0 to 2).
        if (sscanf(line, " gravity_turns = %31[a-z]", text) == 1) {
            static const char* const kNames[] = {"smooth", "steps", "off"};
            for (int i = 0; i < 3; i++) {
                if (!strcmp(text, kNames[i])) sRigParams.gravityTurns = i;
            }
            port_log("%s: gravity_turns = %s", path, text);
            continue;
        }
        if (sscanf(line, " language = %31[A-Za-z]", text) == 1) {
            port_language_set(text);
            port_log("%s: language = %s", path, text);
            continue;
        }
        if (line[0] == '#' || sscanf(line, " %63[a-z_] = %f", key, &value) != 2) {
            continue;
        }
        if (!strcmp(key, "vignette_scale") || !strcmp(key, "resolution_range")) continue;
        if (!newVignetteScale && (!strcmp(key, "vignette") || !strcmp(key, "vignette_slow") || !strcmp(key, "vignette_fast"))) value *= 0.3f;
        // `vignette` is the old name of vignette_fast; the new key wins when both are there.
        if (!strcmp(key, "vignette_fast")) fastInFile = true;
        if (!strcmp(key, "vignette")) {
            if (fastInFile) continue;
            strcpy(key, "vignette_fast");
        }
        const Setting* setting = findSetting(key);
        if (!setting) {
            port_log("%s: unknown setting %s", path, key);
            continue;
        }
        float taken = fminf(setting->max, fmaxf(setting->min, value));
        setting->set(taken);
        if (taken != value) {
            port_log("%s: %s = %g (%g is outside %g to %g)", path, key, taken, value, setting->min, setting->max);
        } else {
            port_log("%s: %s = %g", path, key, value);
        }
    }
    fclose(f);
#ifndef __ANDROID__
    if (!resolutionRange && fabsf(sMinScale - sResolution) < 0.001f) {
        sMinScale = fmaxf(0.5f, sResolution - 0.1f);
        port_log("%s: min_resolution %g (one resolution from the old panel: room for the dynamic resolution)", path, sMinScale);
    }
#endif
    if (sVignetteFast < sVignetteSlow) {
        port_log("%s: vignette_fast raised to the slow value %g (it is never below it)", path, sVignetteSlow);
        sVignetteFast = sVignetteSlow;
    }
}

const std::string& gamePath() { return sGamePath; }
void setAimLength(float metres) {
    sAimLength = metres;
    sAimOnPanel = true;
}
void drawOverlayQuad(gpu::TexHandle texture, const xm::Mat4& mvp, float alpha) { drawQuad(texture, mvp, false, alpha); }
// Fixed once the swapchains are made from it (the resolution setting may
// change in play; the dynamic resolution's range follows it at once).
float swapchainScale() {
    if (sSwapchainScale <= 0.0f) sSwapchainScale = fminf(sResolution, 1.25f);
    return sSwapchainScale;
}
float refreshRate() { return sRefreshRate; }
void setRefreshRates(const float* rates, int count) {
    sRefreshRateCount = count < 8 ? count : 8;
    for (int i = 0; i < sRefreshRateCount; i++) sRefreshRates[i] = rates[i];
}
int refreshRates(float* rates, int max) {
    int n = sRefreshRateCount < max ? sRefreshRateCount : max;
    for (int i = 0; i < n; i++) rates[i] = sRefreshRates[i];
    return n;
}
bool invertCamera() { return sInvertCamera; }
// The flick's speed at 100 % strength, at the controller's front: a quick
// flick of the wrist, not a swing of the arm (2.5 m/s was too hard to reach).
constexpr float kShakeSpeed = 1.5f;
float spinShakeSpeed() { return sShakeSpin ? kShakeSpeed * sSpinShakeStrength : 0.0f; }
float viewTilt() { return sGiantScreen ? sScreenTilt : sDioramaTilt; }
bool passthroughWanted() { return sPassthrough && !sShownVrMode; }
float passthroughShown() { return sPassAmount; }
bool passthroughAvailable() { return sPassAvailable; }
void setPassthroughAvailable(bool available) { sPassAvailable = available; }
bool highClocks() { return sHighClocks; }
bool spaceWarp() { return sSpaceWarp; }
bool haptics() { return sHaptics; }
// Only the diorama fills the eyes' images: a screen is a layer of its own,
// which the headset places afresh on every refresh.
float viewMargin() { return sShownVrMode ? sViewMargin : 0.0f; }
bool superResolution() { return sSuperRes; }
bool snapTurn(int dir) {
    if (!sVrMode || !sRig.valid || sRigParams.turnWithCamera || dir == 0) return false;
    sRig.pendingTurn += (dir > 0 ? 1.0f : -1.0f) * sSnapTurnAngle * 0.017453293f;
    port_log("vr: snap turn %s", dir > 0 ? "right" : "left");
    return true;
}

bool smoothTurning() { return sSmoothTurn && sVrMode && sRig.valid && !sRigParams.turnWithCamera; }
bool dioramaShown() { return sVrMode && sRig.valid; }
bool smoothTilting() { return smoothTurning() && !(gpu::renderer().camera().flags & PORT_GX_CAMERA_POINTER_UI); }
bool leftHanded() { return sLeftHanded; }
namespace {
// Dead zone 0.15, then a gentle curve (the deflection to the power 1.5).
float stickCurve(float x) {
    float m = fminf(1.0f, fmaxf(0.0f, (fabsf(x) - 0.15f) / 0.85f));
    return (x < 0.0f ? -1.0f : 1.0f) * powf(m, 1.5f);
}
}  // namespace
void smoothTurn(float x, float y) {
    const float kRad = 0.017453293f;
    sStickTurn.store(stickCurve(x) * sTurnSpeed * kRad * (sInvertCamera ? -1.0f : 1.0f));
    sStickTilt.store(stickCurve(y) * sTiltSpeed * kRad);
    sStickTurnAt.store(port_host_time_ns());
}
void cameraTurn(float x, float y) {
    // Off the diorama's own turning (the giant screen, a screen the diorama
    // gives way to, turn_with_camera), smooth_turn turns the game camera
    // round Mario (CameraFollow, CameraParallel, CameraTower; the game's
    // side applies invert_camera), on the same curve and top speed as the
    // diorama's turn.  Not while the stick is pushed mostly up or down.
    bool on = sSmoothTurn && !smoothTurning();
    float push = on && fabsf(x) >= fabsf(y) * 0.75f ? stickCurve(x) : 0.0f;
    port_input_set_camera_turn(push, on ? sTurnSpeed * 0.017453293f : 0.0f);
}
void resetTilt() {
    if (dioramaShown() && !(gpu::renderer().camera().flags & PORT_GX_CAMERA_POINTER_UI)) sTiltReset.store(true);
}
void dioramaAdjust(float x, float y) {
    // The left D-pad with the left grip held: up raises the diorama (Mario
    // nearer your eyes), right makes the world bigger.  Saved to the file a
    // moment after the last change, as the panel does.
    static int64_t sLastNs = 0, sChangedNs = 0;
    static bool sUnsaved = false;
    int64_t now = port_host_time_ns();
    float dt = sLastNs ? fminf(0.1f, (now - sLastNs) / 1e9f) : 0.0f;
    sLastNs = now;
    const Setting* height = findSetting("diorama_height");
    const Setting* scale = findSetting("diorama_scale");
    float cy = stickCurve(y), cx = stickCurve(x);
    if (dioramaShown() && (cx != 0.0f || cy != 0.0f)) {
        sAdjustAmount.store(fmaxf(fabsf(cx), fabsf(cy)));
        sAdjustAt.store(now);
    }
    if (dioramaShown() && cy != 0.0f && height) {
        height->set(fminf(1.6f, fmaxf(0.0f, height->get() - cy * 0.4f * dt)));  // m/s at the stop
        sChangedNs = now;
        sUnsaved = true;
    }
    if (dioramaShown() && cx != 0.0f && scale) {
        scale->set(fminf(3.0f, fmaxf(0.5f, scale->get() * expf(cx * 0.6f * dt))));  // up to 1.8x a second
        sChangedNs = now;
        sUnsaved = true;
    }
    if (sUnsaved && now - sChangedNs > 600000000) {
        sUnsaved = false;
        saveSetting("diorama_height");
        saveSetting("diorama_scale");
    }
}

// ---------------------------------------------------------------------------
// Dynamic resolution.  The game renders each eye into a target of the
// current scale (reallocated when the scale changes, which is rare), and the
// composite scales it to the swapchain, which has a fixed size (the
// resolution setting, at most 1.25: about the display's own resolution in
// the middle of the view).  A target exactly the size rendered matters on
// this tiled GPU: every render pass loads and stores its whole target.
// The scale goes down as soon as the frame loop misses refreshes in the
// diorama (the ground truth: the runtime holds the loop back when a
// refresh's GPU work, the compositor's included, overruns the refresh), or
// when an eye's GPU time, measured with timer queries, comes close to the
// refresh.  It goes back up a step at a time once the eyes have had
// headroom for a while, but not for 20 s to a scale that missed refreshes.
// The timer misses part of a frame's work (the last resolve), so its limits
// are fractions of the refresh.
// ---------------------------------------------------------------------------
namespace {

const float kScaleStep = 0.05f;
float sScale = 1.0f;  // current scale, relative to the recommended eye size
// The same for the screen's 3D picture, relative to its full size
// (2048x1152; each picture of a stereo pair is stereo_resolution times that).
float sScreenScale = 1.0f;
// Which of the two the frame on show is drawn at, and so which one the
// GPU's load moves: the diorama's eyes, the screen's 3D picture, or neither
// (menus, movies).
enum { kNoScale, kEyeScale, kScreenScale };
int sScaled = kNoScale;
float& activeScale() { return sScaled == kScreenScale ? sScreenScale : sScale; }
// Their limits.  The eyes: min_resolution to resolution.  The screen's
// picture: 1 is all there is to show, and its lowest is three quarters of
// min_resolution (0.6 at the default 0.8: 1229 pixels across, where the
// display has about 1500 for the giant screen 4.5 m away).
float scaleMin() { return sScaled == kScreenScale ? fminf(1.0f, fmaxf(0.5f, 0.75f * sMinScale)) : fminf(sMinScale, sResolution); }
float scaleMax() { return sScaled == kScreenScale ? 1.0f : sResolution; }

struct EyeTimer {
    bool pending = false;
    bool diorama = false;  // timed an eye of the diorama (the scale applies there)
    float scale = 0.0f;
};
EyeTimer sTimers[vrdraw::Draw::kTimerSlots];
int sTimerNext = 0;
int sTimerActive = -1;
bool sTimersOk = false;

// Results at the current scale since it was last changed (or last judged
// too slow): how many, and how many went over the limit.
int sTimedEyes = 0, sSlowEyes = 0;
float sWorstMs = 0.0f, sSecondMs = 0.0f;  // the two slowest
double sChangedAt = 0.0, sLastBusyAt = 0.0, sNow = 0.0;
// The Vulkan pacing renders every second refresh (vr::setHalfRate): the
// scale does not go up then, or the eyes would not fit one refresh again.
bool sHalfRate = false;
// Frames that missed refreshes in the diorama (noteMissedRefreshes), counted
// while they come less than a second apart: one hitch (a shader compile) may
// miss two refreshes at once, an overloaded GPU keeps missing them.
int sMissed = 0;
double sLastMissAt = -1e9;
float sCeiling = 9.0f;  // lowest scale that recently missed refreshes, minus a step
double sCeilingUntil = 0.0;
// For the log.
float sLogWorstMs = 0.0f, sLogSumMs = 0.0f;
int sLogCount = 0, sLogChanges = 0, sLogMissed = 0;
float sLogMinScale = 9.0f, sLogMaxScale = 0.0f;
float sLogScreenMin = 9.0f, sLogScreenMax = 0.0f;
double sLogAt = 0.0;
float sBudgetMs = 0.0f;

void initTimers() {
    sTimersOk = vrdraw::draw().timersInit();
    port_log("vr: dynamic resolution %.2f-%.2f%s", sMinScale, sResolution, sTimersOk ? "" : " unavailable (no GPU timer queries): fixed 1.0");
}

// Moves to scale `s` (within the limits).  The results so far are judged
// either way, so the minimum scale does not keep deciding to go lower.
void setScale(float s) {
    s = fminf(scaleMax(), fmaxf(scaleMin(), s));
    sTimedEyes = 0;
    sSlowEyes = 0;
    sWorstMs = sSecondMs = 0.0f;
    sMissed = 0;
    sChangedAt = sNow;
    float& scale = activeScale();
    if (fabsf(s - scale) < 0.001f) return;
    scale = s;
    sLogChanges++;
}

// Limits, as fractions of an eye's budget: going over `kSlow` (on two eyes
// since the last judgement: a single hitch such as a texture upload does not
// count) lowers the scale towards `kTarget`; staying under `kBusy` for 1.5 s
// raises it a step.  The timer queries miss part of an eye's work, hence
// the low fractions; the runtime's counters (kSlowM...) measure all of it.
const float kSlow = 0.8f, kTarget = 0.68f, kBusy = 0.58f;
const float kSlowM = 0.92f, kTargetM = 0.82f, kBusyM = 0.72f;

// The runtime's counters (vr::notePerformance): when the last new sample
// came, the last app GPU time (a repeat is no new sample) and an eye's
// budget with the compositor's share of each refresh taken off.
double sMetricsAt = -1.0;
float sLastAppGpuMs = -1.0f, sMetricBudgetMs = 0.0f;
float sLogAppGpuSum = 0.0f, sLogAppGpuMax = 0.0f, sLogCompGpuSum = 0.0f, sLogUtilSum = 0.0f, sLogUtilMax = 0.0f;
int sLogAppGpuCount = 0, sLogCompGpuCount = 0, sLogUtilCount = 0;

// The runtime refreshes its counters about once a second.
bool metricsActive() { return sMetricsAt >= 0.0 && sNow - sMetricsAt < 2.5; }

void takeEyeTime(float ms, const EyeTimer& t) {
    if (!t.diorama || fabsf(t.scale - sScale) > 0.001f) return;  // other presentation, or rendered before the last change
    if (metricsActive()) {
        // Judged by the runtime's counters instead; the timer only logs.
        sLogWorstMs = fmaxf(sLogWorstMs, ms);
        sLogSumMs += ms;
        sLogCount++;
        return;
    }
    sTimedEyes++;
    if (ms > sWorstMs) {
        sSecondMs = sWorstMs;
        sWorstMs = ms;
    } else if (ms > sSecondMs) {
        sSecondMs = ms;
    }
    if (ms > kSlow * sBudgetMs) sSlowEyes++;
    if (ms >= kBusy * sBudgetMs) sLastBusyAt = sNow;
    sLogWorstMs = fmaxf(sLogWorstMs, ms);
    sLogSumMs += ms;
    sLogCount++;
}

// Every eye timed since the last recentEyeGpuMs (the Vulkan pacing).
double sRecentEyeMs = 0.0;
int sRecentEyes = 0;

void pollTimers() {
    uint32_t pending = 0;
    for (int i = 0; i < vrdraw::Draw::kTimerSlots; i++) {
        if (sTimers[i].pending) pending |= 1u << i;
    }
    float ms[vrdraw::Draw::kTimerSlots];
    uint32_t done = 0;
    uint32_t valid = vrdraw::draw().timerPoll(pending, ms, &done);
    for (int i = 0; i < vrdraw::Draw::kTimerSlots; i++) {
        if (!(done & (1u << i))) continue;
        sTimers[i].pending = false;
        if (valid & (1u << i)) {
            sRecentEyeMs += ms[i];
            sRecentEyes++;
            takeEyeTime(ms[i], sTimers[i]);
        }
    }
}

void beginEyeTimer(bool diorama) {
    if (!sTimersOk) return;
    EyeTimer& t = sTimers[sTimerNext];
    if (t.pending) {
        t.pending = false;  // never read: 8 eyes old, the GPU is far behind or the result was lost
    }
    vrdraw::draw().timerBegin(sTimerNext);
    t.diorama = diorama;
    t.scale = sScale;
    sTimerActive = sTimerNext;
    sTimerNext = (sTimerNext + 1) % vrdraw::Draw::kTimerSlots;
}

void endEyeTimer() {
    if (sTimerActive < 0) return;
    vrdraw::draw().timerEnd();
    sTimers[sTimerActive].pending = true;
    sTimerActive = -1;
}

// Debug: PETARI_FIXED_SCALE="<t>:<scale>;..." holds the render scale from t
// seconds after boot (PETARI_T0_MS) on, to time the eyes at each scale; 0
// when not set or not yet due.
float fixedScale() {
    static const char* spec = gpu::debugEnv("PETARI_FIXED_SCALE");
    static const char* t0 = gpu::debugEnv("PETARI_T0_MS");
    if (!spec) return 0.0f;
    double now = (port_host_time_ns() / 1000000 - (t0 ? atoll(t0) : 0)) / 1000.0;
    float scale = 0.0f;
    for (const char* p = spec; p && *p; p = strchr(p, ';') ? strchr(p, ';') + 1 : nullptr) {
        float t, v;
        if (sscanf(p, "%f:%f", &t, &v) == 2 && now >= t) scale = fminf(2.0f, fmaxf(0.5f, v));
    }
    return scale;
}

// Once per game frame, before it is rendered; `scaled` is what the frame is
// drawn at (kEyeScale, kScreenScale or kNoScale).
void updateScale(const vr::FrameInfo& frame, int scaled) {
    sNow = frame.time;
    sBudgetMs = frame.eyeBudgetMs;
    if (scaled != sScaled) {
        // Another presentation: it has its own scale, judged afresh.
        sScaled = scaled;
        sTimedEyes = sSlowEyes = sMissed = 0;
        sWorstMs = sSecondMs = 0.0f;
        sChangedAt = sNow;
        sCeiling = 9.0f;
    }
    float& scale = activeScale();
    scale = fminf(scale, scaleMax());
    float fixed = fminf(fixedScale(), scaleMax());
    if (sScaled == kNoScale) {
        if (sTimersOk) pollTimers();
    } else if (fixed > 0.0f) {
        if (fabsf(fixed - scale) > 0.001f) {
            scale = fixed;
            sChangedAt = sNow;
            sLogChanges++;
            port_log("vr: %s held at %.2f (PETARI_FIXED_SCALE)", sScaled == kScreenScale ? "screen picture scale" : "render scale", scale);
        }
        if (sTimersOk) pollTimers();
    } else if (!metricsActive() && (sScaled == kScreenScale || !sTimersOk || sBudgetMs <= 0.0f)) {
        // Nothing to go by (the screen's picture is judged by the runtime's
        // counters only: the timers time an eye, and one eye draws it all).
        scale = fminf(fmaxf(1.0f, scaleMin()), scaleMax());
    } else {
        if (sTimersOk) pollTimers();
        float target = metricsActive() ? kTargetM * sMetricBudgetMs : kTarget * sBudgetMs;
        if (scale < scaleMin() - 0.001f) {
            setScale(scaleMin());  // the minimum was raised
        } else if (sMissed >= 2) {
            // The loop fell behind at this scale: down two steps, and leave
            // this scale alone for a while.
            sCeiling = scale - kScaleStep;
            sCeilingUntil = sNow + 20.0;
            setScale(scale - 2.0f * kScaleStep);
        } else if (sSlowEyes >= 2) {
            // Down at once, by about the pixel share the eyes are over (the
            // second slowest: the slowest may be a one-off), and this scale
            // left alone for a while as after a miss: back up 1.5 s later it
            // went up and down every few seconds, each step a visible change
            // in sharpness.
            float s = floorf(scale * sqrtf(target / sSecondMs) / kScaleStep + 0.001f) * kScaleStep;
            sCeiling = scale - kScaleStep;
            sCeilingUntil = sNow + 20.0;
            setScale(fminf(s, scale - kScaleStep));
        } else if (!sHalfRate && sTimedEyes >= 24 && sNow - fmax(sChangedAt, fmax(sLastBusyAt, sLastMissAt)) > 1.5 &&
                   (scale + kScaleStep <= sCeiling + 0.001f || sNow > sCeilingUntil)) {
            setScale(scale + kScaleStep);  // headroom for a while: up a step
        }
    }
    sLogMinScale = fminf(sLogMinScale, sScale);
    sLogMaxScale = fmaxf(sLogMaxScale, sScale);
    if (sScaled == kScreenScale) {
        sLogScreenMin = fminf(sLogScreenMin, sScreenScale);
        sLogScreenMax = fmaxf(sLogScreenMax, sScreenScale);
    }
    if (sNow - sLogAt >= 10.0) {
        if (sLogAt > 0.0 && sLogCount > 0) {
            port_log("vr: render scale %.2f-%.2f (now %.2f, %d changes); eye GPU %.1f ms avg %.1f max of %.1f; %d refreshes missed", sLogMinScale,
                     sLogMaxScale, sScale, sLogChanges, sLogSumMs / sLogCount, sLogWorstMs, sBudgetMs, sLogMissed);
        }
        if (sLogAt > 0.0 && sLogScreenMax > 0.0f) {
            port_log("vr: screen picture scale %.2f-%.2f (now %.2f, %d changes; lowest %.2f); %d refreshes missed", sLogScreenMin, sLogScreenMax,
                     sScreenScale, sLogChanges, fminf(1.0f, fmaxf(0.5f, 0.75f * sMinScale)), sLogMissed);
        }
        sLogScreenMin = 9.0f;
        sLogScreenMax = 0.0f;
        if (sLogAt > 0.0 && (sLogAppGpuCount > 0 || sLogUtilCount > 0)) {
            port_log("vr: runtime counters: app GPU %.1f ms a frame avg %.1f max (%d samples; %.1f ms an eye allowed), compositor GPU %.1f ms a refresh, "
                     "GPU %.0f%% busy avg %.0f%% max",
                     sLogAppGpuCount ? sLogAppGpuSum / sLogAppGpuCount : -1.0f, sLogAppGpuMax, sLogAppGpuCount, sMetricBudgetMs,
                     sLogCompGpuCount ? sLogCompGpuSum / sLogCompGpuCount : -1.0f, sLogUtilCount ? sLogUtilSum / sLogUtilCount : -1.0f, sLogUtilMax);
        }
        sLogAppGpuSum = sLogAppGpuMax = sLogCompGpuSum = sLogUtilSum = sLogUtilMax = 0.0f;
        sLogAppGpuCount = sLogCompGpuCount = sLogUtilCount = 0;
        sLogAt = sNow;
        sLogWorstMs = sLogSumMs = 0.0f;
        sLogCount = sLogChanges = sLogMissed = 0;
        sLogMinScale = 9.0f;
        sLogMaxScale = 0.0f;
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// SpaceWarp (Meta's Application SpaceWarp).  At 120 Hz the game's 60 frames
// a second go to the compositor with motion vectors and depth, and it
// synthesizes the refresh in between from them, instead of showing each
// frame twice: that doubled the image of everything moving across the view,
// in the diorama the whole world while it follows Mario.  A motion vector
// is how far the point seen at a pixel moved in normalized device
// coordinates since the last frame, the head's motion included.  They are
// worked out from the scene's depth, kept at the scene depth marker at the
// motion vector size: each point is taken to stay where it is in the world
// while the rig and the head move, except where the player's draws tagged
// the stencil buffer, which moves with Mario's centre.  The HUD panel and
// the virtual screen stay where they are in the room.  Objects moving on
// their own (enemies, platforms) still move at 60 frames a second.
// ---------------------------------------------------------------------------
namespace {

struct MotionFrame {
    bool valid = false;
    double time = 0.0;     // display time, seconds
    bool vr = false;       // the diorama (otherwise the virtual screen)
    bool snapped = false;  // the rig jumped
    xm::Mat4 eyeView[2];   // eye-from-stage
    xm::Mat4 stageFromWorld = xm::Mat4::identity();  // the rig
    bool player = false;
    xm::Vec3 playerStage{0, 0, 0};  // Mario's centre in the room
};
MotionFrame sMotionPrev, sMotionCur;
bool sMotionOn = false;  // this frame's motion vectors are rendered
int sMotionW = 0, sMotionH = 0;
gpu::EfbTarget sSnap[2];  // the scene's depth and player tags, per eye
bool sSnapTaken[2] = {false, false};
bool sPlayerJumped = false;  // Mario moved too far since the last frame for motion vectors
// Depth written for the far background (the sky, the virtual screen's
// surroundings): just short of the far plane, so the compositor takes the
// motion vectors given there rather than making up its own for empty pixels.
const float kFarDepth = 0.9999f;
// For the log.
int sLogMotionFrames = 0, sLogMotionCuts = 0, sLogNoSnapshot = 0, sLogJumps = 0;
double sLogMotionAt = 0.0;

// Stage points of the world seen this frame -> where they were in the last
// frame's stage (the rig's motion), and the same for points on Mario.
void motionDeltas(xm::Mat4* world, xm::Mat4* player) {
    *world = xm::Mat4::identity();
    *player = xm::Mat4::identity();
    sPlayerJumped = false;
    const MotionFrame& p = sMotionPrev;
    const MotionFrame& c = sMotionCur;
    if (!p.valid || !p.vr || !c.vr) return;
    *world = p.stageFromWorld * xm::inverse(c.stageFromWorld);
    *player = *world;
    if (p.player && c.player) {
        xm::Mat4 turn = *world;
        turn.at(0, 3) = turn.at(1, 3) = turn.at(2, 3) = 0.0f;
        // How far Mario moved in the world, in the room's metres: a warp
        // or a respawn is no motion to extrapolate.
        float moved = xm::length(p.playerStage - xm::transformPoint(*world, c.playerStage));
        if (moved < 0.3f) {
            *player = xm::translation(p.playerStage) * turn * xm::translation(c.playerStage * -1.0f);
        } else {
            sPlayerJumped = true;
        }
    }
}

}  // namespace

void notePerformance(float appGpuMs, float compositorGpuMs, float gpuUtilization, int eyesPerFrame, int refreshesPerFrame, float refreshMs) {
    // Values no frame can have are not samples (the headset's first app GPU
    // time read 1497960 ms).
    float frameMs = refreshMs * (refreshesPerFrame > 0 ? refreshesPerFrame : 1);
    if (appGpuMs > 4.0f * frameMs) appGpuMs = -1.0f;
    if (compositorGpuMs > 2.0f * refreshMs) compositorGpuMs = -1.0f;
    if (gpuUtilization > 100.0f) gpuUtilization = -1.0f;
    if (compositorGpuMs >= 0.0f) {
        sLogCompGpuSum += compositorGpuMs;
        sLogCompGpuCount++;
    }
    if (gpuUtilization >= 0.0f) {
        sLogUtilSum += gpuUtilization;
        sLogUtilMax = fmaxf(sLogUtilMax, gpuUtilization);
        sLogUtilCount++;
        if (gpuUtilization > 95.0f && sScaled != kNoScale) sLastBusyAt = sNow;  // a full GPU (whoever fills it): no step up
    }
    if (appGpuMs <= 0.0f || appGpuMs == sLastAppGpuMs || eyesPerFrame <= 0 || refreshesPerFrame <= 0) return;  // no new sample
    sLastAppGpuMs = appGpuMs;
    sLogAppGpuSum += appGpuMs;
    sLogAppGpuMax = fmaxf(sLogAppGpuMax, appGpuMs);
    sLogAppGpuCount++;
    // Without the compositor's counter (SteamVR has none), its usual share
    // on the Frame: about 1 ms of each refresh.
    float compositor = compositorGpuMs > 0.0f ? compositorGpuMs : 1.0f;
    sMetricBudgetMs = (refreshMs - compositor) * refreshesPerFrame / eyesPerFrame;
    sMetricsAt = sNow;
    // Frames drawn at a scale that follows the load only (the diorama, the
    // screen's 3D pictures), at the current scale, and not just after a
    // change (the counter trails a frame or two).
    if (sScaled == kNoScale || sNow - sChangedAt < 0.3) return;
    float ms = appGpuMs / eyesPerFrame;
    sTimedEyes++;
    if (ms > sWorstMs) {
        sSecondMs = sWorstMs;
        sWorstMs = ms;
    } else if (ms > sSecondMs) {
        sSecondMs = ms;
    }
    if (ms > kSlowM * sMetricBudgetMs) sSlowEyes++;
    if (ms >= kBusyM * sMetricBudgetMs) sLastBusyAt = sNow;
}

float renderScale() { return sScale; }
bool blackFramesWanted() { return sBlackFrames; }
void setBlackFrames(bool on) {
    if (on != sBlackFramesOn) port_log("vr: black frame insertion %s (boost %.1f)", on ? "on" : "off", sBlackBoost);
    sBlackFramesOn = on;
}
Extent darkEye(const gpu::EfbTarget& dst, int width, int height) {
    vrdraw::Draw& draw = vrdraw::draw();
    draw.beginTarget(dst, width, height, true);
    draw.clear(0.0f, 0.0f, 0.0f, 1.0f);
    draw.endTarget();
    return Extent{width, height};
}
void setHalfRate(bool half) { sHalfRate = half; }
bool renderScaleAtMin() { return sScaled == kNoScale || activeScale() <= scaleMin() + 0.001f; }
int sRecommendedEyeWidth = 0;
void setRecommendedEyeWidth(int pixels) { sRecommendedEyeWidth = pixels; }
int recommendedEyeWidth() { return sRecommendedEyeWidth; }
float screenPictureScale() { return sScreenScale; }

void noteMissedRefreshes(int count) {
    // Not while the screen shows menus or a loading screen, nor right after
    // a scale change (reallocating the targets).
    if (count <= 0 || sScaled == kNoScale || sNow - sChangedAt < 0.3) return;
    if (sNow - sLastMissAt > 1.0) sMissed = 0;
    sMissed++;
    sLogMissed += count;
    sLastMissAt = sNow;
}

void init() {
    sCutawayTest = gpu::debugEnv("PETARI_CUTTEST") != nullptr;
    vrdraw::draw().init();
    gpu::renderer().init();
    // The game draws a 16:9 picture (its camera's aspect: the console is set
    // to widescreen) squeezed into its 640x456 frame, and the TV stretched it
    // back out.  These targets are 16:9, so the panels showing them keep the
    // picture's proportions (at 640:456 everything was 27% too narrow).
    ensureTarget(sHud, 1600, 900);
    ensureTarget(sFlat, 2048, 1152);
    initTimers();
    takeDefaults();
    port_input_set_camera_inverted(sInvertCamera);
    settingsInit(sSettingsPath.c_str());
}

// Render-thread time spent on the game frame being presented, summed over
// beginFrame and both eyes (which may be rendered on separate display
// refreshes), for port_perf_render.
static int64_t sRenderNs = 0, sUploadNs = 0;

// The eye targets of the sizes the dynamic resolution may step to (the
// highest resolution and up to four steps under it, down to the lowest),
// made ahead while nothing on show can stall: before the first game frame
// and behind a closed wipe (a loading screen), one a refresh.  Made when
// first stepped to, each stalled the render thread 10 ms and more in play.
static void prewarmEyeTargets(const FrameInfo& frame) {
    static bool sDoneLogged = false;
    if (sSpareTargets.size() >= 10) return;
    float lo = fminf(sMinScale, sResolution), hi = sResolution;
    int n = 0;
    for (float sc = hi; sc >= lo - 0.001f && n < 5; sc -= kScaleStep, n++) {
        float f = sc / swapchainScale();
        int w[2], h[2];
        for (int e = 0; e < 2; e++) {
            w[e] = (int)lroundf(frame.eyes[e].width * f);
            h[e] = (int)lroundf(frame.eyes[e].height * f);
        }
        for (int e = 0; e < 2; e++) {
            if (w[e] <= 0 || h[e] <= 0) return;
            // Targets of this size the eyes would need, and spares there are.
            int needed = 0, have = 0;
            for (int k = 0; k < 2; k++) needed += w[k] == w[e] && h[k] == h[e] && !(sEye[k].width == w[e] && sEye[k].height == h[e]);
            for (const gpu::EfbTarget& t : sSpareTargets) have += t.width == w[e] && t.height == h[e];
            if (have < needed) {
                sSpareTargets.push_back(gpu::renderer().createTarget(w[e], h[e]));
                port_log("vr: eye target %dx%d made ahead (scale %.2f; %zu spare)", w[e], h[e], sc, sSpareTargets.size());
                sDoneLogged = false;
                return;
            }
        }
    }
    if (!sDoneLogged) {
        port_log("vr: eye targets made ahead for scales %.2f-%.2f", fmaxf(lo, hi - 4.0f * kScaleStep), hi);
        sDoneLogged = true;
    }
}

void beginFrame(const FrameInfo& frame) {
    int64_t frameStartNs = port_host_time_ns();
    sOverlayFrame = frame;
    static double lastTime = 0;
    double now = frame.time;
    float dt = lastTime > 0 ? (float)(now - lastTime) : 0.0f;
    lastTime = now;
    if (dt > 0.1f) dt = 0.1f;

    gpu::Renderer& r = gpu::renderer();
    // Frames are prepared on the renderer's worker thread; this picks up the
    // newest finished one.
    // A game frame not finished in time is shown again (counted, logged
    // every 10 s: with the game's retrace in the second step it has 8 ms).
    static int sRepeats = 0, sPickups = 0;
    static double sRepeatLogAt = 0.0;
    static bool sNewSinceDue = false;  // a new frame was picked up since the last refresh one was due
    if (r.update()) {
        sLastFrame = r.frameNumber();
        sNewSinceDue = true;
        // In-between frames: Mario's step from the last game frame.  Not
        // after a gap, nor a step too long (a warp, a respawn) or too
        // different from the one before (a launch, a landing, a wall).
        const gpu::CameraInfo& cam = r.camera();
        bool player = cam.valid && (cam.flags & PORT_GX_CAMERA_PLAYER);
        xm::Vec3 pos{cam.player[0], cam.player[1], cam.player[2]};
        double since = frame.time - sIb.shownAt;
        if (player && sIb.have && r.frameNumber() == sIb.frame + 1 && since < 0.05) {
            xm::Vec3 step = pos - sIb.pos;
            float len = xm::length(step), prevLen = xm::length(sIb.step);
            sIb.ok = len < 400.0f && xm::length(step - sIb.step) <= fmaxf(40.0f, 0.75f * prevLen);
            sIb.step = step;
            sIb.period = fmin(0.05, fmax(1.0 / 90.0, since));
        } else {
            sIb.ok = false;
            sIb.step = {0, 0, 0};
        }
        sIb.have = player;
        sIb.pos = pos;
        sIb.frame = r.frameNumber();
        sIb.shownAt = frame.time;
    }
    if (frame.newFrameDue) {
        if (!sNewSinceDue && r.hasFrame()) sRepeats++;
        sPickups++;
        sNewSinceDue = false;
    }
    if (frame.time - sRepeatLogAt >= 10.0) {
        if (sRepeatLogAt > 0.0 && sRepeats > 0) port_log("vr: %d of %d game frames shown twice (not finished in time)", sRepeats, sPickups);
        sRepeatLogAt = frame.time;
        sRepeats = sPickups = 0;
    }
    sUploadNs = port_host_time_ns() - frameStartNs;
    bool wantVr = r.hasFrame() && r.camera().valid && (r.camera().flags & PORT_GX_CAMERA_DIORAMA) && !sGiantScreen;
    // Presentation changes happen at the darkest point of a fade.
    if (wantVr != sShownVrMode && !sFadingOut && sFade <= 0.0f) {
        sFadingOut = true;
    }
    if (sFadingOut) {
        sFade += dt / kFadeHalf;
        if (sFade >= 1.0f) {
            sFade = 1.0f;
            sFadingOut = false;
            sShownVrMode = wantVr;
            sRig.valid = false;  // start the diorama framed on the player
        }
    } else if (sFade > 0.0f) {
        sFade -= dt / kFadeHalf;
        if (sFade < 0.0f) sFade = 0.0f;
    }
    updateSkipIndicator(dt);
    sVrMode = sShownVrMode && r.hasFrame() && r.camera().valid;
    sDioramaShown.store(sVrMode ? 1 : 0);
    {
        uint64_t f = sSystemWindowFrame.load();
        bool up = f != 0 && r.hasFrame() && r.frameNumber() <= f;
        if (up != sSystemWindow) port_log("vr: a save, error or HOME window %s", up ? "is up: the HUD panel and the laser stay lit over the wipe" : "is gone");
        sSystemWindow = up;
        sMenuPointer = r.hasFrame() && r.camera().valid && (r.camera().flags & PORT_GX_CAMERA_POINTER_UI);
    }
    // The room around the screen (passthrough) fades in and out with the
    // setting: round the giant screen, and round the screen the diorama
    // gives way to (flights, cutscenes, menus).  The diorama fills the view
    // itself.
    float room = sPassthrough && sPassAvailable && !sShownVrMode ? 1.0f : 0.0f;
    sPassAmount = room > sPassAmount ? fminf(room, sPassAmount + dt / 0.3f) : fmaxf(room, sPassAmount - dt / 0.3f);
    if (sVrMode) {
        bool wasValid = sRig.valid;
        xm::Vec3 prevPivot = sRig.pivot;
        bool stickFresh = port_host_time_ns() - sStickTurnAt.load() < 250000000;  // input stopped: no turn
        sRig.stickTurn = stickFresh && smoothTurning() ? sStickTurn.load() : 0.0f;
        sRig.tiltOn = smoothTurning();
        sRig.stickTilt = stickFresh && smoothTilting() ? sStickTilt.load() : 0.0f;
        if (sTiltReset.exchange(false)) sRig.resetTilt = sRig.relevel = true;
        sStageFromView = updateRig(sRig, sRigParams, r.camera(), dt);
        static const bool sRigLog = getenv("PETARI_RIGLOG") != nullptr;
        if (sRigLog && (sRig.inTransit || sRig.settle) && wasValid) {
            // A transit kept in the diorama: where the rig is against the game camera, about 4 times a second.
            static int sTransitLogged = 0;
            if (sTransitLogged++ % 15 == 0 || sRig.snapped) {
                const float* w = r.camera().watch;
                port_log("vr: rig %s: watch %.0f from the pivot, turn %.2f rad/s, up %.2f %.2f %.2f, tilt %.1f deg, vignette %.2f", sRig.inTransit ? "follows the camera" : "settling",
                         xm::length(xm::Vec3{w[0], w[1], w[2]} - prevPivot), sRig.turnRate, sRig.up.x, sRig.up.y, sRig.up.z,
                         (sRig.pitch + sRig.transitPitch) * 57.29578f, sVignette);
            }
        } else if (sRigLog && wasValid && (sRig.snapped || sRig.turnRate > 1.0f)) {
            const float* w = r.camera().watch;
            port_log("vr: rig %s: watch moved %.0f from the pivot, turn %.2f rad/s, up %.2f %.2f %.2f, tilt %.1f deg", sRig.snapped ? "snapped" : "turning",
                     xm::length(xm::Vec3{w[0], w[1], w[2]} - prevPivot), sRig.turnRate, sRig.up.x, sRig.up.y, sRig.up.z, (sRig.pitch + sRig.transitPitch) * 57.29578f);
        }
        // Comfort vignette while the view moves.  The rate is how fast it
        // turns (rad/s): the rig's, or what the stick asks for (so that it
        // shows whatever the rig measured), or the equivalent of the height /
        // size adjust's deflection (a transit or cutscene camera is the
        // rig's own motion; a still shot has no vignette).  comfort_vignette:
        // vignette_slow at the slowest turn, growing to vignette_fast at
        // 1 rad/s; off: only from 0.35 rad/s on, full (vignette_fast) at 1.5.
        float rate = sRig.turnRate;
        if (stickFresh) rate = fmaxf(rate, fmaxf(fabsf(sRig.stickTurn), fabsf(sRig.stickTilt)));
        if (port_host_time_ns() - sAdjustAt.load() < 250000000) rate = fmaxf(rate, 1.5f * sAdjustAmount.load());
        float t = fminf(1.0f, rate / 1.0f);
        // The fast level is never below the slow one: the vignette only grows with speed.
        float fast = fmaxf(sVignetteFast, sVignetteSlow);
        float amount = sComfortVignette ? (rate > 0.02f ? sVignetteSlow + (fast - sVignetteSlow) * t : 0.0f)
                                        : fast * fminf(1.0f, fmaxf(0.0f, (rate - 0.35f) / 1.15f));
        float target = amount;  // of the full vignette (vr_draw.h)
        sVignette += (target - sVignette) * fminf(1.0f, dt * (target > sVignette ? 12.0f : 4.0f));
        static const bool sVigLog = getenv("PETARI_RIGLOG") != nullptr;
        static int sVigLogged = 0;
        if (sVigLog && (sVignette > 0.01f || target > 0.0f) && sVigLogged++ % 30 == 0) {
            port_log("vr: vignette %.2f (target %.2f) for a rate of %.2f rad/s (rig %.2f), dt %.4f", sVignette, target, rate, sRig.turnRate, dt);
        }
        // Grow the cutaway in over ~0.15 s while level geometry hides the
        // player, and out over ~0.3 s once it no longer does.
        bool hidden = sCutawayOn && (sCutawayTest || (r.camera().flags & PORT_GX_CAMERA_OCCLUDED));
        sCutAmount = hidden ? fminf(1.0f, sCutAmount + dt / 0.15f) : fmaxf(0.0f, sCutAmount - dt / 0.3f);
        if (sRig.snapped && sFade <= 0.0f) {
            sFade = 1.0f;  // cut to black and fade back in
        }
        publishCullView(frame);
    } else {
        std::lock_guard<std::mutex> lock(sCullLock);
        sCullValid = false;
    }
    // The render scale of what the frame is: the diorama's eyes, or a 3D
    // picture on the screen.
    bool screen3d = !sVrMode && r.hasFrame() && r.camera().valid;
    updateScale(frame, sVrMode ? kEyeScale : screen3d ? kScreenScale : kNoScale);
    // The screen's gameplay (any frame of it with a 3D camera) as a stereo
    // pair, on the giant screen and on the screen the diorama gives way to
    // (a launch star's flight, a cutscene); the screen's 3D pictures at the
    // screen's render scale.
    sStereoFrame = sStereoScreen && screen3d;
    float picture = (sStereoFrame ? sStereoSize : 1.0f) * (screen3d ? sScreenScale : 1.0f);
    int pictureW = (int)lroundf(sFlat.width * picture), pictureH = (int)lroundf(sFlat.height * picture);
    sScaledFrame = screen3d && !sStereoFrame && pictureW < sFlat.width;
    if (sStereoFrame) {
        for (gpu::EfbTarget& t : sFlatPair) {
            ensureTarget(t, pictureW, pictureH);
        }
        updateStereo(frame, r.camera(), dt);
    } else if (sScaledFrame) {
        ensureTarget(sFlatPair[0], pictureW, pictureH);
    }
    // The eye targets at the current render scale (the swapchain images are
    // at swapchainScale()).
    for (int e = 0; e < 2; e++) {
        float f = sScale / swapchainScale();
        ensureTarget(sEye[e], (int)lroundf(frame.eyes[e].width * f), (int)lroundf(frame.eyes[e].height * f));
    }
    if (!r.hasFrame() || sWipeDim > 0.95f) prewarmEyeTargets(frame);
    // SpaceWarp: this frame's view of the world, for its motion vectors.
    sMotionOn = frame.motion && sMotionW > 0;
    if (sMotionOn) {
        // After a gap (frames without motion vectors, a pause) the last
        // frame with them is no base for motion.
        if (sMotionPrev.valid && frame.time - sMotionPrev.time > 0.05) {
            sMotionPrev.valid = false;
        }
        MotionFrame m;
        m.valid = true;
        m.time = frame.time;
        m.vr = sVrMode;
        for (int e = 0; e < 2; e++) {
            m.eyeView[e] = frame.eyes[e].view;
        }
        if (sVrMode) {
            const gpu::CameraInfo& cam = r.camera();
            m.snapped = sRig.snapped;
            m.stageFromWorld = sStageFromView * xm::fromRows3x4(cam.view);
            if (cam.flags & PORT_GX_CAMERA_PLAYER) {
                m.player = true;
                m.playerStage = xm::transformPoint(m.stageFromWorld, {cam.player[0], cam.player[1], cam.player[2]});
            }
        }
        sMotionCur = m;
        for (int e = 0; e < 2; e++) {
            if (sSnap[e].width != sMotionW || sSnap[e].height != sMotionH) {
                if (sSnap[e].fbo) r.destroyTarget(sSnap[e]);
                sSnap[e] = r.createDepthTarget(sMotionW, sMotionH);
            }
            sSnapTaken[e] = false;
        }
    }
    sRenderNs = port_host_time_ns() - frameStartNs;
}

float recentEyeGpuMs(int* count) {
    float avg = sRecentEyes ? (float)(sRecentEyeMs / sRecentEyes) : 0.0f;
    *count = sRecentEyes;
    sRecentEyeMs = 0.0;
    sRecentEyes = 0;
    return avg;
}

Extent renderEye(int eye, const FrameInfo& frame, const gpu::EfbTarget& dst, int width, int height) {
    int64_t eyeStartNs = port_host_time_ns();
    sWipeDim = 0.0f;
    gpu::Renderer& r = gpu::renderer();
    vrdraw::Draw& draw = vrdraw::draw();
    beginEyeTimer(r.hasFrame() && sVrMode);
    const EyeInfo& ei = frame.eyes[eye];
    xm::Mat4 viewProj = ei.proj * ei.view;
    Extent used{width, height};

    if (r.hasFrame() && sVrMode) {
        // With Super Resolution the diorama goes out at its render size (the
        // lower left part of the image) and the compositor does the one
        // scaling to the display; bilinear here first only blurred it.  Not
        // while the settings panel is up: it and the pause menu are drawn
        // into the same image, and their text lost a third of its pixels.
        if (sSuperRes && (sUiLayers || !settingsShown()) && sEye[eye].width <= width && sEye[eye].height <= height) {
            used = {sEye[eye].width, sEye[eye].height};
        }
        gpu::EyeView ev;
        ev.index = eye;
        xm::Mat4 eyeFromView = ei.view * sStageFromView;
        toRowMajor(eyeFromView, ev.view);
        toRowMajor(ei.proj, ev.proj);
        setCutaway(ev, eyeFromView, r.camera(), sCutAmount, sCutawayTest ? 3.0f : 1.0f);
        // The eye in game view space (game units): lights on the game's
        // camera are lit from it.
        xm::Mat4 viewFromEye = xm::inverse(eyeFromView);
        ev.eyePos[0] = viewFromEye.at(0, 3);
        ev.eyePos[1] = viewFromEye.at(1, 3);
        ev.eyePos[2] = viewFromEye.at(2, 3);
        ev.depthSnapshot = sMotionOn ? &sSnap[eye] : nullptr;
        // In-between frames: Mario along his last step, as far as the time
        // since his game frame came (up to one step; none once the game has
        // stopped making frames, or on the rig's cuts).
        {
            const gpu::CameraInfo& cam = r.camera();
            double phase = (frame.time - sIb.shownAt) / sIb.period;
            bool shift = sInBetween && sIb.ok && cam.valid && !sRig.snapped && phase > 0.01 && phase < 1.5;
            if (shift) {
                xm::Mat4 viewFromWorld = xm::fromRows3x4(cam.view);
                xm::Mat4 move = xm::translation(sIb.step * (float)fmin(1.0, phase));
                xm::Mat4 playerFromView = sStageFromView * viewFromWorld * move * xm::inverse(viewFromWorld);
                toRowMajor(ei.view * playerFromView, ev.playerView);
                ev.playerShift = true;
            }
            if (eye == 0) {
                sIb.refreshes++;
                if (shift) sIb.moved++;
                if (sInBetween && !sIb.ok && sIb.have) sIb.refused++;
                if (frame.time - sIb.loggedAt >= 10.0) {
                    if (sIb.loggedAt > 0.0 && sInBetween) {
                        port_log("vr: in-between frames: Mario moved on %d of %d refreshes (%d with no step to use)", sIb.moved, sIb.refreshes, sIb.refused);
                    }
                    sIb.loggedAt = frame.time;
                    sIb.moved = sIb.refreshes = sIb.refused = 0;
                }
            }
        }
        r.render(sEye[eye], &ev, &sHud, eye == 0 ? gpu::HudMode::Target : gpu::HudMode::Skip);
        if (eye == 0) {
            // A HUD target left as it was (the frame's HUD already in it)
            // needs no new layer image.
            if (!r.hudReused()) sHudFresh = true;
            sHudDraws = r.hudDrawCount();
        }
        sSnapTaken[eye] = sMotionOn && r.snapshotTaken();

        draw.profileMark("composite");
        // The composite covers the whole image: no need to load its old
        // contents into the tiles.
        draw.beginTarget(dst, used.width, used.height, true);
        // FidelityFX CAS sharpens the diorama as it goes in (and scales it
        // when the sizes differ).
        bool sameSize = used.width == sEye[eye].width && used.height == sEye[eye].height;
        vrdraw::Composite comp;
        comp.kind = !sSharpen ? vrdraw::CompositeKind::Plain : sameSize ? vrdraw::CompositeKind::Cas1 : vrdraw::CompositeKind::CasScaled;
        comp.src = sEye[eye].color;
        comp.srcW = sEye[eye].width;
        comp.srcH = sEye[eye].height;
        comp.usedW = used.width;
        comp.usedH = used.height;
        comp.brightness = (1.0f - sFade) * (1.0f - sSkipDim);
        comp.boost = sBlackFramesOn ? sBlackBoost : 1.0f;
        comp.vignette = sVignette;
        {
            // Image position -> tangent of the angle from the view's axis (see vr_draw.h).
            const xm::Mat4& pr = ei.proj;
            comp.vigMap[0] = 1.0f / pr.m[0];
            comp.vigMap[1] = pr.m[8] / pr.m[0];
            comp.vigMap[2] = 1.0f / pr.m[5];
            comp.vigMap[3] = pr.m[9] / pr.m[5];
        }
        static const bool sCompLog = getenv("PETARI_RIGLOG") != nullptr;
        static int sCompLogged = 0;
        if (sCompLog && sVignette > 0.01f && sCompLogged++ % 240 == 0) {
            port_log("vr: eye %d composite with vignette %.2f (rig turn %.2f rad/s)", eye, sVignette, sRig.turnRate);
        }
        if (sSharpen) {
            comp.casPeak = -1.0f / (8.0f + (5.0f - 8.0f) * sSharpness);
        }
        // The game's screen wipe, across the whole view.
        int wipeKind;
        float wipeClosed;
        unsigned int wipeRgb;
        currentWipe(&wipeKind, &wipeClosed, &wipeRgb);
        sWipeDim = wipeClosed;
        float cx = 0.5f, cy = 0.5f;
        if (wipeKind == 1 && (r.camera().flags & PORT_GX_CAMERA_PLAYER)) {
            const float* v = r.camera().view;
            const float* p = r.camera().player;
            xm::Vec3 inView = {v[0] * p[0] + v[1] * p[1] + v[2] * p[2] + v[3], v[4] * p[0] + v[5] * p[1] + v[6] * p[2] + v[7],
                               v[8] * p[0] + v[9] * p[1] + v[10] * p[2] + v[11]};
            xm::Vec3 e = xm::transformPoint(eyeFromView, inView);
            const xm::Mat4& pr = ei.proj;
            float clipX = pr.m[0] * e.x + pr.m[4] * e.y + pr.m[8] * e.z + pr.m[12];
            float clipY = pr.m[1] * e.x + pr.m[5] * e.y + pr.m[9] * e.z + pr.m[13];
            float clipW = pr.m[3] * e.x + pr.m[7] * e.y + pr.m[11] * e.z + pr.m[15];
            if (clipW > 1e-4f) {
                cx = clipX / clipW * 0.5f + 0.5f;
                cy = clipY / clipW * 0.5f + 0.5f;
            }
        }
        auto lin = [](unsigned int c) { float f = c / 255.0f; return f * f; };  // near enough for black / white
        // The ring opens to 1.6 eye heights round its centre, which clears
        // the view only while the centre (Mario) is on it.  Turning the head
        // away from Mario puts him far off the view's side, and a ring left
        // open on the screen (as in the Comet Observatory) blacked out all
        // but a curved patch of the view.  Fully open, a wipe draws nothing;
        // part closed, the ring's full size reaches the view's farthest
        // corner from its centre.  Both renderers' composites take this.
        float wipeShader = wipeClosed;
        if (wipeClosed <= 0.0f) {
            wipeKind = 0;
        } else if (wipeKind != 0) {
            float aspect = (float)used.width / (float)used.height, reach = 1.6f;
            for (float x : {0.0f, 1.0f}) {
                for (float y : {0.0f, 1.0f}) {
                    reach = fmaxf(reach, hypotf((x - cx) * aspect, y - cy) + 0.02f);
                }
            }
            wipeShader = 1.0f - (1.0f - wipeClosed) * reach / 1.6f;  // the shader's radius: (1 - closed) * 1.6
        }
        comp.wipe[0] = wipeShader;
        comp.wipe[1] = wipeKind == 0 ? 0.0f : 1.0f;
        comp.wipe[2] = cx;
        comp.wipe[3] = cy;
        comp.wipeColor[0] = lin((wipeRgb >> 16) & 255);
        comp.wipeColor[1] = lin((wipeRgb >> 8) & 255);
        comp.wipeColor[2] = lin(wipeRgb & 255);
        comp.wipeColor[3] = (float)used.width / (float)used.height;
        draw.composite(comp);
        draw.profileMark("panels");
        if (!sUiLayers) {
            drawQuad(sHud.color, viewProj * panelModel(kHudCenter, kHudWidth, (float)sHud.width / sHud.height), false, 1.0f, hudBrightness());
        }
    } else {
        if (r.hasFrame() && sStereoFrame) {
            // The eye's picture of the stereo pair.  The pair goes to the
            // screen's layers once both are drawn (the two eyes may be
            // rendered a display refresh apart), so they never show
            // different game frames.
            gpu::EyeView ev;
            ev.index = eye;
            ev.flatStereo = true;
            ev.stereo[0] = eye == 0 ? sStereoShift : -sStereoShift;
            ev.stereo[1] = sConvergence;
            ev.stereo[2] = kStereoNear / sStereoFar;
            ev.stereo[3] = eye == 0 ? sStereoHudShift : -sStereoHudShift;
            ev.pointer[0] = ev.stereo[0] * sPointerParallax;
            ev.pointer[1] = sPointerOnHud ? 1.0f : 0.0f;
            r.render(sFlatPair[eye], &ev, nullptr, gpu::HudMode::Inline);
            if (eye == 1) {
                sFlatFresh = sFlatRightFresh = true;
                sStereoShown = true;
                sScaledShown = false;
                sPictureW = sFlatPair[0].width;
                sPictureH = sFlatPair[0].height;
            }
        } else if (eye == 0 && r.hasFrame()) {
            r.render(sScaledFrame ? sFlatPair[0] : sFlat, nullptr, nullptr, gpu::HudMode::Inline);
            sFlatFresh = true;
            sStereoShown = false;
            sScaledShown = sScaledFrame;
            sPictureW = sFlatPair[0].width;
            sPictureH = sFlatPair[0].height;
        }
        draw.beginTarget(dst, width, height, false);
        // The dark around the screen; with the passthrough setting the image
        // is see-through there instead (premultiplied alpha), and the
        // compositor shows the room behind it.
        // The game's screen wipe is drawn into the picture, which is only
        // the screen's square: the view around it follows the wipe too
        // (towards its colour, and opaque over the see-through room), and
        // what is drawn over the view dims with it.
        int wipeKind;
        float wipeClosed;
        unsigned int wipeRgb;
        currentWipe(&wipeKind, &wipeClosed, &wipeRgb);
        float dark = 1.0f - sPassAmount;
        auto lin = [](unsigned int c) { float f = c / 255.0f; return f * f; };
        float wr = wipeKind == 0 ? lin((wipeRgb >> 16) & 255) : 0.0f;
        float wg = wipeKind == 0 ? lin((wipeRgb >> 8) & 255) : 0.0f;
        float wb = wipeKind == 0 ? lin(wipeRgb & 255) : 0.0f;
        float keep = 1.0f - wipeClosed;
        draw.clear(0.004f * dark * keep + wr * wipeClosed, 0.004f * dark * keep + wg * wipeClosed, 0.012f * dark * keep + wb * wipeClosed,
                   dark * keep + wipeClosed);
        if (r.hasFrame() && !sUiLayers) {
            drawPanel(sStereoFrame ? sFlatPair[eye] : sScaledShown ? sFlatPair[0] : sFlat,
                      viewProj * panelModel(screenCenter(), screenWidth(), (float)sFlat.width / sFlat.height),
                      true);
        }
        sWipeDim = wipeClosed;  // after the screen: its picture has the wipe in it already
    }
    if (!sUiLayers) {
        settingsDraw(viewProj);
        setupDraw(viewProj);
    }
    if (!sUiLayers) {
        // Else layers of their own (kBeamLayer, kReticleLayer, kSkipLayer).
        drawLaser(ei, viewProj);
        drawSkipIndicator(frame, viewProj);
    }
    draw.endTarget();
    draw.profileMark("eye.end");
    endEyeTimer();
    sRenderNs += port_host_time_ns() - eyeStartNs;
    if (eye == 1) {
        port_perf_render(sRenderNs, sUploadNs);
    }
    return used;
}

void setMotionSize(int width, int height) {
    sMotionW = width;
    sMotionH = height;
}

void renderMotion(int eye, const FrameInfo& frame, gpu::TexHandle motionTex, gpu::TexHandle depthTex) {
    gpu::Renderer& r = gpu::renderer();
    vrdraw::Draw& draw = vrdraw::draw();
    const EyeInfo& ei = frame.eyes[eye];
    draw.motionBegin(motionTex, depthTex, sMotionW, sMotionH, kFarDepth);

    // This frame's normalized device coordinates -> the room, and the room
    // -> the last frame's clip space (the head moved in between).
    xm::Mat4 viewProj = ei.proj * ei.view;
    xm::Mat4 ndcToStage = xm::inverse(viewProj);
    const MotionFrame& prev = sMotionOn && sMotionPrev.valid ? sMotionPrev : sMotionCur;
    xm::Mat4 prevViewProj = ei.proj * (sMotionOn ? prev.eyeView[eye] : ei.view);
    xm::Mat4 still = prevViewProj * ndcToStage;  // points fixed in the room
    xm::Mat4 worldDelta, playerDelta;
    motionDeltas(&worldDelta, &playerDelta);
    const float invSize[2] = {1.0f / sMotionW, 1.0f / sMotionH};

    if (sMotionOn && sMotionCur.vr && sSnapTaken[eye]) {
        // The scene's depth and player tags.
        draw.motionScene(sSnap[eye], sMotionW, sMotionH, (prevViewProj * worldDelta * ndcToStage).m, (prevViewProj * playerDelta * ndcToStage).m);
        // The HUD panel, where it covers the view, stays in the room (unless
        // it is a compositor layer of its own).
        if (!sUiLayers) {
            draw.motionQuad(sHud.color, (viewProj * panelModel(kHudCenter, kHudWidth, (float)sHud.width / sHud.height)).m, 0.3f, still.m, invSize, 0.5f);
        }
    } else {
        // No scene depth: the virtual screen in the room, or (a frame the
        // game drew no scene into) the far background.
        bool vr = sMotionOn && sMotionCur.vr;
        draw.motionFill((prevViewProj * (vr ? worldDelta : xm::Mat4::identity()) * ndcToStage).m, kFarDepth, vr ? 0.0f : 0.5f);
        if (!vr && r.hasFrame() && !sUiLayers) {
            draw.motionQuad(sFlat.color, (viewProj * panelModel(screenCenter(), screenWidth(), (float)sFlat.width / sFlat.height)).m, -1.0f, still.m,
                            invSize, 0.5f);
        }
    }
    draw.motionEnd();
}

bool finishMotion(xm::Quat* deltaOrientation, xm::Vec3* deltaPosition) {
    *deltaOrientation = {0.0f, 0.0f, 0.0f, 1.0f};
    *deltaPosition = {0.0f, 0.0f, 0.0f};
    if (!sMotionOn) {
        return true;
    }
    bool noSnapshot = sMotionCur.vr && !(sSnapTaken[0] && sSnapTaken[1]);
    bool cut = !sMotionPrev.valid || sMotionPrev.vr != sMotionCur.vr || sMotionCur.snapped || noSnapshot || sPlayerJumped;
    if (sMotionPrev.valid && sMotionPrev.vr && sMotionCur.vr) {
        // The room's pose in the world relative to the last frame's: the
        // last frame's stage from this one's (a rigid motion: the diorama's
        // scale cancels out).
        xm::Mat4 d = sMotionPrev.stageFromWorld * xm::inverse(sMotionCur.stageFromWorld);
        *deltaOrientation = xm::quatFromMatrix(d);
        *deltaPosition = {d.at(0, 3), d.at(1, 3), d.at(2, 3)};
    }
    sMotionPrev = sMotionCur;
    sLogMotionFrames++;
    sLogMotionCuts += cut;
    sLogNoSnapshot += noSnapshot;
    sLogJumps += sPlayerJumped;
    if (sNow - sLogMotionAt >= 10.0) {
        if (sLogMotionAt > 0.0) {
            port_log("vr: SpaceWarp: %d frames with motion vectors in the last 10 s, %d not to extrapolate (%d without the scene's depth, %d Mario jumps)",
                     sLogMotionFrames, sLogMotionCuts, sLogNoSnapshot, sLogJumps);
        }
        sLogMotionAt = sNow;
        sLogMotionFrames = sLogMotionCuts = sLogNoSnapshot = sLogJumps = 0;
    }
    return cut;
}

void motionDebugImage(gpu::TexHandle motionTex, std::vector<unsigned char>* rgba, std::string* summary) {
    int w = sMotionW, h = sMotionH;
    std::vector<float> mv((size_t)w * h * 4);
    vrdraw::draw().readMotion(motionTex, w, h, mv.data());
    rgba->assign((size_t)w * h * 4, 0);
    double sum[3] = {0, 0, 0};
    int count[3] = {0, 0, 0};
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const float* m = &mv[((size_t)y * w + x) * 4];
            unsigned char* o = &(*rgba)[((size_t)y * w + x) * 4];
            for (int c = 0; c < 2; c++) {
                float v = 0.5f + m[c] * 20.0f;
                o[c] = (unsigned char)(v < 0.0f ? 0 : v > 1.0f ? 255 : v * 255.0f + 0.5f);
            }
            o[2] = (unsigned char)(fminf(1.0f, fmaxf(0.0f, m[3])) * 255.0f + 0.5f);
            o[3] = 255;
            int kind = m[3] > 0.75f ? 2 : m[3] > 0.25f ? 1 : 0;
            sum[kind] += sqrt((double)m[0] * m[0] + (double)m[1] * m[1]);
            count[kind]++;
        }
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "world %d px avg %.5f, room %d px avg %.5f, player %d px avg %.5f (NDC per frame)", count[0],
             count[0] ? sum[0] / count[0] : 0.0, count[1], count[1] ? sum[1] / count[1] : 0.0, count[2], count[2] ? sum[2] / count[2] : 0.0);
    *summary = buf;
}

bool pointerFromRayImpl(xm::Vec3 origin, xm::Vec3 dir, float* x, float* y);

bool takePointerTouch() {
    int64_t at = sTouchPulseAt.load();
    if (at == 0 || at == sTouchTaken.load()) {
        return false;
    }
    sTouchTaken.store(at);
    return true;
}

void pointerLost() {
    sAimValid = false;
    std::lock_guard<std::mutex> lock(sRayLock);
    sRayValid = false;
}

bool pointerFromRay(xm::Vec3 origin, xm::Vec3 dir, float* x, float* y) {
    bool hit = pointerFromRayImpl(origin, dir, x, y);
    sAimValid = true;
    sAimOnPanel = false;  // until setAimLength says so
    sAimOrigin = origin;
    sAimDir = xm::normalize(dir);
    {
        std::lock_guard<std::mutex> lock(sRayLock);
        sRayValid = sVrMode && sRig.valid;
        if (sRayValid) {
            xm::Vec3 o = stageToWorld(sRig, sRigParams, origin);
            xm::Vec3 d = xm::normalize(stageDirToWorld(sRig, sAimDir));
            float w[6] = {o.x, o.y, o.z, d.x, d.y, d.z};
            memcpy(sRayWorld, w, sizeof(w));
        }
    }
    (void)hit;
    return hit;
}

bool pointerFromRayImpl(xm::Vec3 origin, xm::Vec3 dir, float* x, float* y) {
    const gpu::CameraInfo& cam = gpu::renderer().camera();
    sPointerInWorld = sVrMode && !(cam.flags & PORT_GX_CAMERA_POINTER_UI);
    if (sVrMode && !(cam.flags & PORT_GX_CAMERA_POINTER_UI)) {
        // Aiming into the diorama: take the point of the ray nearest the
        // watched point (Mario) and project it with the game camera, so the
        // game's pointer ray passes through what the player aims at.
        xm::Vec3 d = xm::normalize(dir);
        float t = xm::dot(sRigParams.anchor - origin, d);
        if (t < 0.05f) t = 0.05f;
        // The laser runs on to where the game found the first surface in its
        // way, or to where star bits aim in open space.
        bool reachKnown = port_host_time_ns() - sReachAt.load() < 250000000;
        sAimLength = reachKnown ? fmaxf(0.05f, sReachWorld.load() * sRigParams.scale) : t;
        xm::Vec3 w = stageToWorld(sRig, sRigParams, origin + d * t);
        const float* v = cam.view;
        float vx = v[0] * w.x + v[1] * w.y + v[2] * w.z + v[3];
        float vy = v[4] * w.x + v[5] * w.y + v[6] * w.z + v[7];
        float vz = v[8] * w.x + v[9] * w.y + v[10] * w.z + v[11];
        if (vz > -1.0f) return false;  // behind the game camera
        float ty = tanf(cam.fovy * 0.5f * 3.14159265f / 180.0f);
        float aspect = cam.aspect > 0.1f ? cam.aspect : 16.0f / 9.0f;
        // Kept on screen: the game only tests its pointer targets while the
        // cursor is on screen, and those tests use the 3D aim ray here (see
        // port_vr_pointer_ray), so aiming far to the side still works.
        *x = fminf(0.98f, fmaxf(-0.98f, (vx / -vz) / (ty * aspect)));
        *y = fminf(0.98f, fmaxf(-0.98f, -(vy / -vz) / ty));
        return true;
    }
    if (sVrMode) {
        sAimLength = panelDistance(origin, dir, kHudCenter);
        return rayPanel(origin, dir, kHudCenter, kHudWidth, (float)sHud.width / sHud.height, x, y);
    }
    sAimLength = panelDistance(origin, dir, screenCenter());
    return rayPanel(origin, dir, screenCenter(), screenWidth(), (float)sFlat.width / sFlat.height, x, y);
}

// ---------------------------------------------------------------------------
// UI layers (see vr_renderer.h)
// ---------------------------------------------------------------------------
void setUiLayers(bool on) {
    sUiLayers = on;
    port_log("vr: the HUD, settings panel and virtual screen %s", on ? "go out as compositor layers" : "are drawn into the eye images");
}

bool uiLayers() { return sUiLayers; }

void uiLayerSize(int which, int* width, int* height) {
    if (which == kBeamLayer) {
        *width = 32;
        *height = 512;
    } else if (which == kReticleLayer) {
        *width = *height = 64;
    } else if (which == kSkipLayer) {
        *width = *height = 128;
    } else if (which == kHudLayer) {
        *width = sHud.width;
        *height = sHud.height;
    } else if (which == kScreenLayer || which == kScreenRightLayer) {
        *width = sFlat.width;
        *height = sFlat.height;
    } else if (which == kSetupLayer) {
        setupLayerSize(width, height);
    } else {
        settingsLayerSize(width, height);
    }
}

// The laser beam, its reticle or the skip ring filling a layer's image, as
// drawLaser and drawSkipIndicator draw them into the eyes.
void drawOverlayLayer(int which) {
    xm::Mat4 id = xm::Mat4::identity();
    vrdraw::Draw& draw = vrdraw::draw();
    draw.overlayBegin(id.m);
    if (which == kBeamLayer) {
        // Narrower at the controller: the layer is as wide as the far end.
        float near = 0.0012f / (0.0012f + 0.0008f * sAimLength);
        float beam[12] = {-near, -1.0f, 0.0f, near, -1.0f, 0.0f, -1.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f};
        const float beamColor[4] = {0.75f, 0.9f, 1.0f, 0.8f * laserBrightness()};
        draw.overlayQuad(beam, beamColor, vrdraw::kShapeBeam, nullptr);
    } else {
        const float full[12] = {-1.0f, -1.0f, 0.0f, 1.0f, -1.0f, 0.0f, -1.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f};
        if (which == kReticleLayer) {
            float pulse = 1.0f - (float)(port_host_time_ns() - sTouchPulseAt.load()) / 250000000.0f;
            pulse = pulse > 0.0f ? pulse : 0.0f;
            const float retColor[4] = {1.0f, 0.95f + 0.05f * pulse, 0.55f + 0.45f * pulse, 0.95f * laserBrightness()};
            draw.overlayQuad(full, retColor, vrdraw::kShapeReticle, nullptr);
        } else {
            bool popping = sSkipPop >= 0.0f;
            const float color[4] = {1.0f, 1.0f, 1.0f, popping ? 1.0f - sSkipPop : sSkipAlpha};
            const float ring[3] = {popping ? 1.0f : sSkipFill, sSkipForwarding ? sSkipSpin : -1.0f, popping ? 1.0f - sSkipPop : 0.0f};
            draw.overlayQuad(full, color, vrdraw::kShapeSkipRing, ring);
        }
    }
    draw.overlayEnd();
}

void updateAimPose(xm::Vec3 origin, xm::Vec3 dir) {
    if (!sAimValid) return;
    sAimOrigin = origin;
    sAimDir = xm::normalize(dir);
    // On the virtual screen the beam ends on it; elsewhere it keeps its length.
    if (!sVrMode && !sAimOnPanel) sAimLength = panelDistance(origin, sAimDir, screenCenter());
}

UiLayer uiLayer(int which) {
    UiLayer l;
    if (which == kBeamLayer || which == kReticleLayer) {
        // Drawn as in drawLaser, facing the middle of the head.
        l.visible = sUiLayers && laserShown();
        if (!l.visible) return l;
        l.changed = true;
        xm::Vec3 head = (sOverlayFrame.eyes[0].position + sOverlayFrame.eyes[1].position) * 0.5f;
        xm::Vec3 p0 = sAimOrigin, p1 = sAimOrigin + sAimDir * sAimLength;
        if (which == kBeamLayer) {
            xm::Vec3 y = sAimDir;
            xm::Vec3 x = xm::normalize(xm::cross(y, xm::normalize(head - (p0 + p1) * 0.5f)));
            l.orientation = basisQuat(x, y, xm::cross(x, y));
            l.position = (p0 + p1) * 0.5f;
            l.width = 2.0f * (0.0012f + 0.0008f * sAimLength);
            l.height = sAimLength;
        } else {
            float pulse = 1.0f - (float)(port_host_time_ns() - sTouchPulseAt.load()) / 250000000.0f;
            pulse = pulse > 0.0f ? pulse : 0.0f;
            float r = (0.008f + 0.01f * sAimLength) * (1.0f + 0.6f * pulse);
            xm::Vec3 n = xm::normalize(head - p1);
            xm::Vec3 u = xm::normalize(xm::cross(fabsf(n.y) < 0.9f ? xm::Vec3{0, 1, 0} : xm::Vec3{1, 0, 0}, n));
            l.orientation = basisQuat(u, xm::cross(n, u), n);
            l.position = p1;
            l.width = l.height = 2.0f * r;
        }
        return l;
    }
    if (which == kSkipLayer) {
        bool popping = sSkipPop >= 0.0f;
        float alpha = popping ? 1.0f - sSkipPop : sSkipAlpha;
        l.visible = sUiLayers && alpha > 0.0f;
        if (!l.visible) return l;
        l.changed = true;
        const FrameInfo& f = sOverlayFrame;
        xm::Quat q = f.eyes[0].orientation;
        xm::Vec3 head = (f.eyes[0].position + f.eyes[1].position) * 0.5f;
        l.position = head + xm::rotate(q, xm::Vec3{0.22f, -0.18f, -0.9f});
        l.orientation = q;
        l.width = l.height = 0.085f * (popping ? 1.0f + 0.4f * sSkipPop : 0.8f + 0.2f * sSkipAlpha);
        return l;
    }
    if (which == kHudLayer) {
        // Only while it holds something: a layer costs the compositor its
        // area on every refresh, drawn or not.
        l.visible = sUiLayers && sVrMode && sHudDraws > 0 && hudBrightness() > 0.001f;
        // Its image is the HUD at hudBrightness(): new when either is.
        l.changed = sHudFresh || hudBrightness() != sHudLayerBrightness;
        l.position = kHudCenter;
        l.width = kHudWidth;
        l.height = kHudWidth * (float)sHud.height / (float)sHud.width;
        return l;
    }
    if (which == kScreenLayer || which == kScreenRightLayer) {
        // The virtual screen (menus, cutscenes, the giant screen's gameplay):
        // sampled once by the compositor, and steady at the display's rate.
        // A stereo pair goes out as a layer for each eye.
        bool right = which == kScreenRightLayer;
        l.visible = sUiLayers && !sVrMode && gpu::renderer().hasFrame() && (!right || sStereoShown);
        l.changed = right ? sFlatRightFresh : sFlatFresh;
        l.eye = !sStereoShown ? kBothEyes : right ? kRightEye : kLeftEye;
        if (sStereoShown || sScaledShown) {
            l.imageWidth = sPictureW;
            l.imageHeight = sPictureH;
        }
        l.position = screenCenter();
        l.width = screenWidth();
        l.height = screenWidth() * (float)sFlat.height / (float)sFlat.width;
        return l;
    }
    l = which == kSetupLayer ? setupLayer() : settingsLayer();
    l.visible = l.visible && sUiLayers;
    return l;
}

void drawUiLayer(int which, const gpu::EfbTarget& dst) {
    int w, h;
    uiLayerSize(which, &w, &h);
    vrdraw::Draw& draw = vrdraw::draw();
    // The picture fills the part of the image the layer shows.
    UiLayer part = uiLayer(which);
    draw.beginTarget(dst, part.imageWidth ? part.imageWidth : w, part.imageHeight ? part.imageHeight : h, false);
    draw.clear(0.0f, 0.0f, 0.0f, 0.0f);
    if (which == kHudLayer) {
        drawQuad(sHud.color, xm::scale(2.0f), false, 1.0f, hudBrightness());  // the unit quad over the whole image
        sHudFresh = false;
        sHudLayerBrightness = hudBrightness();
    } else if (which == kScreenLayer || which == kScreenRightLayer) {
        float wipe = sWipeDim;
        sWipeDim = 0.0f;  // the picture has the game's wipe in it already
        if (which == kScreenLayer) {
            drawQuad(sStereoShown || sScaledShown ? sFlatPair[0].color : sFlat.color, xm::scale(2.0f), true, 1.0f);
            sFlatFresh = false;
        } else {
            drawQuad(sFlatPair[1].color, xm::scale(2.0f), true, 1.0f);
            sFlatRightFresh = false;
        }
        sWipeDim = wipe;
    } else if (which == kSetupLayer) {
        setupDrawLayer();
    } else if (which == kBeamLayer || which == kReticleLayer || which == kSkipLayer) {
        drawOverlayLayer(which);
    } else {
        settingsDrawLayer();
    }
    draw.endTarget();
}

void compositeUiLayer(int which, gpu::TexHandle texture, const xm::Mat4& viewProj, const gpu::EfbTarget& dst, int viewportWidth, int viewportHeight) {
    UiLayer l = uiLayer(which);
    xm::Mat4 size = xm::Mat4::identity();
    size.at(0, 0) = l.width;
    size.at(1, 1) = l.height;
    xm::Mat4 mvp = viewProj * xm::poseMatrix(l.orientation, l.position) * size;
    int w, h;
    uiLayerSize(which, &w, &h);
    vrdraw::Draw& draw = vrdraw::draw();
    draw.beginTarget(dst, viewportWidth, viewportHeight, false);
    draw.layerQuad(texture, mvp.m, l.imageWidth ? (float)l.imageWidth / w : 1.0f, l.imageHeight ? (float)l.imageHeight / h : 1.0f);
    draw.endTarget();
}

void drawReticle2d(float x, float y, float rx, float ry) {
    xm::Mat4 id = xm::Mat4::identity();
    float corners[12] = {x - rx, y - ry, 0.0f, x + rx, y - ry, 0.0f, x - rx, y + ry, 0.0f, x + rx, y + ry, 0.0f};
    const float color[4] = {1.0f, 0.95f, 0.55f, 0.95f * overlayBrightness()};
    vrdraw::Draw& draw = vrdraw::draw();
    draw.overlayBegin(id.m);
    draw.overlayQuad(corners, color, vrdraw::kShapeReticle, nullptr);
    draw.overlayEnd();
}

}  // namespace vr

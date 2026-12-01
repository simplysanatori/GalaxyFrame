// Interface between the OpenXR frame loop and the game presentation
// (vr_game.cpp).
#pragma once

#include <string>
#include <vector>

#include "../gx/gl_renderer.h"
#include "xmath.h"

namespace vr {

struct EyeInfo {
    xm::Mat4 proj;       // eye projection (GL clip space)
    xm::Mat4 view;       // eye-from-stage
    xm::Vec3 position;   // eye position in stage space (metres)
    xm::Quat orientation;
    int width, height;   // swapchain image size (swapchainScale())
};

struct FrameInfo {
    EyeInfo eyes[2];
    double time;  // predicted display time, seconds
    float cullTanX, cullTanY;  // widest half-FOV tangents over both eyes
    // GPU time one eye may take, ms: the display refresh when a game frame
    // has two refreshes for its two eyes, half of it when both eyes share
    // one.  0 keeps the render scale fixed.
    float eyeBudgetMs;
    // SpaceWarp: the frame's motion vectors will be rendered (renderMotion),
    // so the eyes keep the scene's depth.
    bool motion;
    // A new game frame is due by now (false on the refreshes between, when
    // the eyes are rendered on every refresh of a 60 Hz game): one that has
    // not come counts as shown twice.
    bool newFrameDue = true;
    // Where the eyes look, per eye in its normalized device coordinates
    // (eye tracking; gazeValid false without): the eye renders are
    // foveated around it (Vulkan), and only then.
    bool gazeValid = false;
    float gaze[2][2] = {};
};

// Near and far planes of the eye projections, metres (the depth images
// given to the compositor for SpaceWarp use them too).
const float kNearZ = 0.05f, kFarZ = 1000.0f;

void init();

// Optional comfort settings (petari_vr.ini: "key = value" lines, # comments):
//   diorama_scale     size of the world, 1 = default (1/500 of the game's)
//   diorama_height    Mario's height below the eyes, metres (default 0.8)
//   diorama_distance  Mario's distance in front, metres (default 1.5)
//   follow_smoothing  half-life of the world following Mario, s (0.12)
//   turn_smoothing    half-life of the world turning with the camera, s (0.35)
//   vignette_slow     how strong the vignette is (0..1; 0.3 a clear circle of
//                     34 degrees, 1 a tunnel of 13) at the slowest smooth
//                     movement (0.3) and vignette_fast at full speed, 1
//                     rad/s (0.5; with comfort_vignette 0, the strength of
//                     the old curve); vignette_scale = 2 marks them as being
//                     on this scale (else they are multiplied by 0.3); an old
//                     `vignette` line is read as the fast one
//   comfort_vignette  1 (default) darkens the sides slightly at once whenever
//                     the view moves smoothly (the stick's turn and tilt, the
//                     height and size adjust, a transit's camera) and more
//                     the faster it moves; 0 only for turns faster than
//                     about 20 deg/s, full at 85 deg/s, as before
//   cutaway           1 to see Mario through walls, 0 to turn it off (1)
//   skip_hold         seconds A is held to skip a cutscene, 0 = never (1)
//   resolution        largest eye size relative to the headset's recommended
//                     size (1.6); the render scale moves between
//                     min_resolution and this with the GPU load (dynamic
//                     resolution)
//   min_resolution    the lowest render scale (0.8; up to 1.25): higher
//                     stays sharper, but frames come late when the GPU
//                     cannot keep up
//   refresh_rate      display refresh rate, Hz (120: each game frame stays
//                     up for exactly two refreshes; 90 is possible on the
//                     Steam Frame but not recommended: the game's 60 frames
//                     then stay up for one or two refreshes in turn)
//   high_clocks       1 to ask for Meta's SustainedHigh CPU/GPU levels (1),
//                     0 to leave the clocks to the system (saves battery)
//   space_warp        1 to show the game's 60 frames a second at 120 Hz with
//                     Meta's Application SpaceWarp (1): the compositor
//                     synthesizes every other frame from motion vectors
//                     instead of showing each frame twice; 0 turns it off
//   super_resolution  1 (default) to hand the diorama to the compositor at
//                     its render size and have Meta Quest Super Resolution
//                     scale and sharpen it; 0 scales it in the app (bilinear)
//   giant_screen      1 (default) to play on a giant virtual screen, from
//                     the game's own camera; 0 for the diorama
//   screen_distance   how far away the giant screen is, metres (4.5; it is
//                     5.33 m wide, so 61 deg across at 4.5 m, 30 at 10 m)
//   screen_tilt, diorama_tilt  how far the view is pitched up on the giant
//                     screen and in the diorama, degrees, -45 .. 90 (0):
//                     the whole scene is lifted round the head, to play
//                     looking straight ahead instead of down, or lying back
//   stereo_screen     1 to show the giant screen's picture in stereoscopic
//                     3D, a picture for each eye from the game's camera
//                     moved a little to either side (0, the default: the
//                     same picture for both eyes)
//   stereo_depth      how deep that 3D is, 0.25 .. 3 (1.75; "3D depth" on
//                     the settings panel): how far before the farthest
//                     things Mario is drawn, in distances between your eyes.
//                     About 0.5 keeps the whole scene behind the screen
//                     (little depth); more brings Mario and the ground
//                     before him out of the screen
//   stereo_far        how far apart the farthest things are drawn, in
//                     distances between your eyes, 0.5 .. 1 (0.95; 1 puts
//                     them at infinity)
//   stereo_resolution size of each of the two pictures relative to the
//                     screen's single one (2048x1152), 0.5 .. 1 (0.8): two
//                     pictures cost the GPU twice one, and at 0.8 they
//                     still have about a texel for each display pixel with
//                     the screen 4.5 m away
//   game_path         the folder of the game's files chosen on the setup
//                     screen (empty: the app's own folder, files/game)
//   turn_speed        the stick's top turn speed, degrees a second (120),
//                     for the diorama and, off it, the game camera
//   snap_turn_angle   a snap turn's step while smooth_turn is off, degrees,
//                     10 .. 90 (45)
//   tilt_speed        the stick's top tilt speed, degrees a second (60)
//   star_bit_speed    how fast a shot Star Bit flies, 1 to 3 (2; 1 is the
//                     game's speed)
//   left_handed       1 to point with the left controller and swap the
//                     sticks, triggers, grips and bumpers (0, default)
//   diorama_transitions  1 keeps the diorama through launch stars, pipes
//                     and a galaxy's arrival, following the game camera as
//                     the screen shows it (the world swings with it,
//                     smoothed, with the turn vignette); 0 (default) shows
//                     them on the flat screen.  Not on the panel for now:
//                     some of their camera angles are wrong in the diorama
//   gravity_turns     smooth (default): the world turns with Mario's up round a
//                     round planet; steps: it holds still and re-levels in one
//                     step behind a blink once his up is 35 degrees away; off:
//                     only on the right stick's click and after a transit
//                     that landed on another planet
//   cutscene_stars, cutscene_bosses, cutscene_observatory,
//   cutscene_storybook, cutscene_friends, cutscene_mario, cutscene_other,
//   cutscene_camera   1 (default) keeps that kind of cutscene in the diorama,
//                     following the cutscene's camera; 0 shows it on the flat
//                     screen (kinds: GameScene.cpp)
//   turn_with_camera  1 to have the diorama turn with the game camera as it
//                     swings round Mario (0: the world keeps its facing; the
//                     right stick turns it, see smooth_turn)
//   smooth_turn       1 (default) turns the diorama smoothly round Mario
//                     with the right stick (up to 120 deg/s, no blink), and
//                     elsewhere (the giant screen, turn_with_camera) the game
//                     camera where the level lets it turn; 0 turns the
//                     diorama in snap_turn_angle steps behind a blink and the
//                     game camera with the stick's flicks
//   sharpening        1 to sharpen (and scale) the diorama with AMD
//                     FidelityFX CAS as it is composited; 0 (default) off
//   sharpening_strength  CAS strength, 0 .. 1 (default 0.5)
//   invert_camera     1 (default) swaps the right stick's left and right
//                     where they turn the camera: pushing it right turns the
//                     view to the right (the camera goes round Mario to the
//                     left); 0 moves the camera the way the stick is pushed,
//                     as the Wii's D-pad did
//   shake_spin        1 (default): a flick of either controller spins, as a
//                     shake of the Wii Remote or the Nunchuk did; 0: only
//                     the buttons spin
//   spin_shake_strength  how fast the flick must be, relative to 1.5 m/s
//                     at the controller's front, 0.2 .. 1.6 (1); lower is
//                     gentler
//   haptics           1 (default) buzzes the right controller when the game
//                     rumbles the Wii Remote and ticks it over panel
//                     controls; 0 for none
//   passthrough       1 to see the room around the giant screen (the
//                     headset's passthrough) instead of the dark; 0 (default)
//   language          the game's language by name (english, french, german,
//                     spanish, italian; japanese, korean), among those the
//                     disc has: read when the game starts
// Call before init() and before creating the swapchains; a missing file
// keeps the defaults.
void loadSettings(const char* path);
// A numeric setting of that file: its key, the values it may take, its
// default and how to read and change it.  Changes apply at once, except
// high_clocks (asked for when the headset session begins).  The settings
// panel works through these.
struct Setting {
    const char* key;
    float min, max, def;
    float (*get)();
    void (*set)(float);
};
const Setting* findSetting(const char* key);
// Swapchain image size relative to the recommended eye size: the
// resolution setting when they are made, at most 1.25 (the game renders at
// the dynamic scale and the composite resamples).
float swapchainScale();
// The refresh rate asked for (refresh_rate; the frame loop follows changes),
// and the rates the display has (from the frame loop, for the panel).
float refreshRate();
void setRefreshRates(const float* rates, int count);
int refreshRates(float* rates, int max);
bool highClocks();
// Controller haptics (haptics).
bool haptics();
// The right stick's camera turns swapped (invert_camera).
bool invertCamera();
// The controller speed that spins, m/s (shake_spin, spin_shake_strength);
// 0 with shaking turned off.
float spinShakeSpeed();
// How much wider than the display's the eyes' fields of view are drawn, as
// a share of their tangents (view_margin; 0 while a screen is shown).  The
// headset turns each picture to where the head is by the time it is shown,
// and at the game's 60 frames a second a quick turn of the head brings the
// picture's edge into view (a black band on the side turned to): the margin
// gives it picture there, at the cost of that much resolution.
float viewMargin();
// The view tilt for the way the game is shown now, degrees up
// (screen_tilt on the giant screen, diorama_tilt otherwise).
float viewTilt();
// The room around the giant screen (the passthrough setting).  Wanted: the
// setting is on and the giant screen with it, so the headset's passthrough
// should run.  Shown: how far the eye images are see-through around the
// screen just now, 0 .. 1 (it fades): while above 0, the frame loop puts the
// passthrough layer under the eye layer and blends that one by its alpha.
// Available: the headset has passthrough and it started (the frame loop
// says); without it the dark stays.
bool passthroughWanted();
float passthroughShown();
bool passthroughAvailable();
void setPassthroughAvailable(bool available);
// SpaceWarp on (the setting, or the settings panel's switch since).
bool spaceWarp();
// Meta Quest Super Resolution on the eye images (super_resolution setting).
bool superResolution();
// A snap turn of the diorama: its view goes a step (snap_turn_angle, 45
// deg by default) round Mario to
// the right (dir > 0) or the left, behind a blink.  Returns false (the
// press is the game's D-pad then) unless the diorama is shown with its own
// yaw (not turn_with_camera).
bool snapTurn(int dir);
// Smooth turning (smooth_turn): true when the stick should turn the diorama
// continuously, under the same conditions as snapTurn.  smoothTurn(x) is
// called every input update with the stick's X (-1..1, right positive; 0
// when not turning) and sets the turn rate for the rig, honouring
// invert_camera; it lapses a quarter second after the last call.
bool smoothTurning();
// Likewise for the tilt: not on a menu's list (pointer UI), where the stick's
// up and down are still the D-pad's.
bool smoothTilting();
// The right stick's click in the diorama (not on a menu): eases the stick's
// tilt back to level and, with gravity_turns steps or off, re-levels the
// world to Mario's up.  Not the first-person look: that is the D-pad's up.
void resetTilt();
// The diorama is shown (any smooth_turn).
bool dioramaShown();
// x turns the diorama (invert_camera honoured, turn_speed at the stop), y
// tilts it (positive: seen from higher, tilt_speed at the stop).
void smoothTurn(float x, float y);
// Every input update: the right stick (-1..1 each, right and up positive).
// With smooth_turn on and the diorama not turning itself (smoothTurning
// false) x turns the game camera smoothly (port_input_set_camera_turn);
// otherwise the game camera takes no smooth turn.
void cameraTurn(float x, float y);
// The left D-pad with the left grip held (in the diorama, smooth_turn or not):
// y raises or lowers the diorama (diorama_height), x makes it smaller or bigger
// (diorama_scale); saved to the file a moment after the last change.  Call
// every update (0, 0 when not held).
void dioramaAdjust(float x, float y);
// left_handed: the left controller points (the laser, the pointer, the settings
// panel and the haptic ticks) and the hands' sticks, triggers, grips and
// bumpers swap roles.
bool leftHanded();
// Writes one setting's current value to the ini file, as the panel does.
void saveSetting(const char* key);
// The render scale now (the dynamic resolution moves it between the
// min_resolution and resolution settings), and the scale of the screen's 3D
// pictures (the giant screen's gameplay): 1 is the full picture, and the
// GPU's load moves it down to three quarters of min_resolution.
float renderScale();
// The render scale cannot go lower (at min_resolution, or not scaled by the
// load now): the Vulkan pacing gives up a refresh only then for a full GPU.
bool renderScaleAtMin();
// The Vulkan pacing renders every second refresh (true) or every refresh.
void setHalfRate(bool half);
// The runtime's recommended eye width in pixels (SteamVR's resolution
// setting for the app): what render scale 1.00 means.  0 until known.
void setRecommendedEyeWidth(int pixels);
int recommendedEyeWidth();
float screenPictureScale();

// Compositor layers for the panels that carry text (xr_app.cpp submits them
// over the eye layer, as Meta recommends for text and UI): the compositor
// samples them once, at full sharpness whatever size the eye images are
// rendered at, Super Resolution or not.  While they are on, the eye images
// leave those panels out.
enum { kBothEyes, kLeftEye, kRightEye };
struct UiLayer {
    bool visible = false;               // goes out this frame
    bool changed = false;               // its image needs drawing (drawUiLayer)
    xm::Vec3 position{0, 0, 0};         // centre, stage space
    xm::Quat orientation{0, 0, 0, 1};   // the image faces +Z of this
    float width = 0.0f, height = 0.0f;  // metres
    int eye = kBothEyes;                // which eyes see it
    // The part of the layer's image that holds the picture, from its lower
    // left corner (0: all of it).
    int imageWidth = 0, imageHeight = 0;
};
// kScreenRightLayer: the right eye's picture of the virtual screen while it
// shows a stereo pair (kScreenLayer is the left eye's then, and both eyes'
// otherwise).
// kBeamLayer, kReticleLayer, kSkipLayer: the controller's laser beam, its
// reticle and the skip ring, over every other layer (the compositor draws
// quad layers over the eye layer, so in the eye images they were under the
// virtual screen and the panels).
enum { kHudLayer, kSettingsLayer, kScreenLayer, kSetupLayer, kScreenRightLayer, kBeamLayer, kReticleLayer, kSkipLayer, kUiLayerCount };
// The UI layers from the bottom one to the top one.
const int kUiLayerOrder[kUiLayerCount] = {kScreenLayer, kScreenRightLayer, kHudLayer, kSettingsLayer, kSetupLayer, kBeamLayer, kReticleLayer, kSkipLayer};
void setUiLayers(bool on);
// The average GPU time of an eye (render, composite, overlays) over the eyes
// timed since the last call, and how many (`count`).
float recentEyeGpuMs(int* count);
// The laser's origin and direction (stage space) from the controller's pose
// at this refresh's display time, between the game's input updates (the
// pointer and its length stay from the last pointerFromRay).
void updateAimPose(xm::Vec3 origin, xm::Vec3 dir);
bool uiLayers();
// Image size of a UI layer (its swapchain).
void uiLayerSize(int which, int* width, int* height);
// A UI layer's state after the eyes of a frame or refresh were rendered.
UiLayer uiLayer(int which);
// Draws UI layer `which` into `dst` (a swapchain image of uiLayerSize;
// premultiplied alpha, sRGB).
void drawUiLayer(int which, const gpu::EfbTarget& dst);
// Composites a UI layer's image (`texture`, as drawUiLayer left it) into
// the lower left `viewportWidth` x `viewportHeight` of the eye image `dst`,
// as the compositor would (the headless simulator).
void compositeUiLayer(int which, gpu::TexHandle texture, const xm::Mat4& viewProj, const gpu::EfbTarget& dst, int viewportWidth, int viewportHeight);

// The runtime's performance counters (XR_META_performance_metrics), after
// each frame: the GPU time of the app's last frame and of the compositor's
// last refresh (ms, < 0 when unknown), the GPU's utilization (%, < 0 when
// unknown), and how many eyes and display refreshes an app frame spans.
// With them the dynamic resolution judges the eyes by the runtime's measure
// (the timer queries miss the tiler's resolves) and takes the compositor's
// share of each refresh into account.
void notePerformance(float appGpuMs, float compositorGpuMs, float gpuUtilization, int eyesPerFrame, int refreshesPerFrame, float refreshMs);
void beginFrame(const FrameInfo& frame);
// Display refreshes the frame loop just missed (the dynamic resolution
// steps down when they add up).
void noteMissedRefreshes(int count);
// Renders eye `eye` into `dst` (a swapchain image, sRGB, width x height).
// Returns the part of the image used, from its lower left corner: with
// Super Resolution, the diorama at its render size when that fits (the
// compositor scales it to the display in one step, with Meta Quest Super
// Resolution); otherwise the whole image.
struct Extent {
    int width, height;
};
Extent renderEye(int eye, const FrameInfo& frame, const gpu::EfbTarget& dst, int width, int height);
// Black frame insertion: the black_frames setting; whether it is in effect
// for this refresh's eyes (their brightness boost); an eye image cleared to
// black, for the refresh between two game frames.
bool blackFramesWanted();
void setBlackFrames(bool on);
Extent darkEye(const gpu::EfbTarget& dst, int width, int height);

// SpaceWarp (Meta's XR_FB_space_warp).  setMotionSize: the size of the
// motion vector and depth images, before the first frame with
// FrameInfo::motion.  renderMotion: after renderEye for both eyes of such a
// frame, eye `eye`'s motion vectors (into `motionTex`, RGBA16F) and depth
// (`depthTex`, depth with 8 bit stencil).  finishMotion: once both eyes are
// done, the frame's app-space delta pose (the room's pose in the game world
// relative to the last frame's, as XrCompositionLayerSpaceWarpInfoFB wants
// it); returns true when the compositor should not extrapolate from the
// frame (the view changed as a whole: a cut, a fade between the diorama and
// the virtual screen).
void setMotionSize(int width, int height);
void renderMotion(int eye, const FrameInfo& frame, gpu::TexHandle motionTex, gpu::TexHandle depthTex);
bool finishMotion(xm::Quat* deltaOrientation, xm::Vec3* deltaPosition);
// Debug view of a motion vector image (motion size, RGBA8, rows bottom up
// as port_headless_write_png takes them):
// red / green = horizontal / vertical motion around grey (1/40 of the view
// per frame saturates), blue = 0 world, 128 fixed in the room, 255 player;
// `summary` gets the average motion of each kind of pixel.
void motionDebugImage(gpu::TexHandle motionTex, std::vector<unsigned char>* rgba, std::string* summary);
// Maps a controller aim ray (stage space) to the Wii pointer (-1..1).
bool pointerFromRay(xm::Vec3 origin, xm::Vec3 dir, float* x, float* y);
// The controller's aim is not tracked: no laser until pointerFromRay again.
void pointerLost();

// True once for each new target the game's pointer touched since the last
// call (for a haptic tick).
bool takePointerTouch();
// The ray is on one of the VR layer's own panels (after pointerFromRay for
// the frame): the length of the laser drawn from the controller, metres.
void setAimLength(float metres);

// Draws a premultiplied overlay texture with the model-view-projection
// `mvp` (a unit quad around the origin), faded by `alpha`.
void drawOverlayQuad(gpu::TexHandle texture, const xm::Mat4& mvp, float alpha);

// The settings panel beside the game's pause menu (vr_settings.cpp).
// settingsInit: after the GL context exists; changes are saved to `iniPath`.
void settingsInit(const char* iniPath);
// Each input update, with the pointer's aim ray (stage space) and whether a
// click button (A or the trigger) is held: returns the distance along the
// ray to the panel while the ray is on it (the game then gets no pointer),
// 0 otherwise.
float settingsPointer(xm::Vec3 origin, xm::Vec3 dir, bool clickDown);
// True while the panel keeps the click buttons from the game (a click made
// on it).
bool settingsOwnsClick();
// True once each time the pointer moves onto one of the panel's controls.
bool settingsTakeTick();
// True while the panel is on screen (fading in or out included).
bool settingsShown();
// The panel as a UI layer (vr_game.cpp): its size in pixels, its state, and
// its picture (with the pointer's reticle) drawn to fill the viewport.
void settingsLayerSize(int* width, int* height);
UiLayer settingsLayer();
void settingsDrawLayer();
// Draws a round reticle centred at (x, y) with radii rx, ry in the bound
// viewport's clip space (the settings panel's layer image).
void drawReticle2d(float x, float y, float rx, float ry);
void settingsDraw(const xm::Mat4& viewProj);

// The game's files: the folder chosen on the setup screen (game_path in
// petari_vr.ini; empty until one is), and saving a new choice.
const std::string& gamePath();
void saveGamePath(const std::string& path);
// Whether `dir` holds the game's files (sys/fst.bin and files/), and if so
// whether they are converted for the port (tools/cook/cook.py); *outdated:
// converted by an older converter, without the data it now also takes from
// main.dol (sys/ErrorMessageArchive.arc and two tables); *unknown: converted,
// but the files of no disc the port knows (port_dvd_identify).
bool isGameFolder(const std::string& dir, bool* ready, bool* outdated = nullptr, bool* unknown = nullptr);

// The setup screen (vr_setup.cpp), shown instead of the game while its files
// are missing.  setupStart opens it (after vr::init) and searches the app's
// own folder `appDir` (and, with all files access, the headset's storage);
// `tried` is the folder the app looked in.
void setupStart(const std::string& appDir, const std::string& tried);
bool setupActive();
// Whether the app may read all files (Android's all files access); a change
// starts a new search.
void setupSetStorageAccess(bool granted);
// Pointer input, as settingsPointer: the distance to the panel along the
// ray while it is on it, 0 otherwise.
float setupPointer(xm::Vec3 origin, xm::Vec3 dir, bool clickDown);
bool setupTakeTick();
// The folder the player chose (once): the screen closes, the caller boots
// the game from it.
bool setupTakeChoice(std::string* folder);
// True once after the player asked for all files access on the screen: the
// caller opens Android's settings page for it.
bool setupTakeAccessRequest();
// The screen as a UI layer, and drawn into the eye images without them.
void setupLayerSize(int* width, int* height);
UiLayer setupLayer();
void setupDrawLayer();
void setupDraw(const xm::Mat4& viewProj);

}  // namespace vr

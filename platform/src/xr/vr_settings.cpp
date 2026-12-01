// The VR settings panel: a small panel beside the game's pause menu, drawn by
// the VR layer and worked with the pointer (aim the right controller, press
// A or the trigger).  It holds the settings of petari_vr.ini, on four tabs:
// the giant screen (its distance and tilt, the room around it, its
// stereoscopic 3D), the diorama (where Mario stands, the view's tilt, how
// the world follows him), the picture
// (SpaceWarp, Super Resolution, sharpening, the render resolution, the
// display's refresh rate) and the game (its language, the camera's turns,
// skipping cutscenes).  A change applies at once (the paused scene behind
// the menu moves), except the two that are read at the start (the language,
// the clock levels), and the settings file is updated when the menu closes:
// only the lines of the settings changed here, so the others keep following
// the defaults.  In the headset the panel goes out as a compositor layer of
// its own (vr::uiLayer), sharp whatever the eye images' size.
//
// The panel is drawn on the CPU into a texture whenever something on it
// changes: rounded shapes with anti-aliased edges and text from the baked
// glyph atlas (ui_canvas.h).
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "port/heap_routing.h"
#include "port/port.h"
#include "ui_canvas.h"
#include "vr_draw.h"
#include "vr_renderer.h"

namespace {

using ui::Canvas;
using ui::Color;
using ui::kFontLarge;
using ui::kFontSmall;
using ui::rgb;

// ---------------------------------------------------------------------------
// The settings on the panel
// ---------------------------------------------------------------------------
enum Kind {
    kSwitch,   // on / off
    kStepper,  // - value +
    kSlider,   // - track +, the value above (two rows high)
};

struct Item {
    const char* key;    // the setting (vr::findSetting), and its line in the file
    const char* label;
    const char* hint;
    Kind kind;
    float min, max, step;  // what the panel offers (within the setting's own range)
    const char* format;    // of the value
    // Optional.  enabled: the setting has an effect as things are (dimmed
    // otherwise; it still works).  hintNow: a hint that depends on the state.
    // options: the values to step through, instead of min, max and step.
    // valueText: the value's text, instead of the format.  get, set and
    // fileText: a setting that is no number in the file (the language).
    bool (*enabled)();
    void (*hintNow)(char* out, size_t size);
    int (*options)(float* out, int max);
    void (*valueText)(float value, char* out, size_t size);
    float (*get)();
    void (*set)(float value);
    void (*fileText)(char* out, size_t size);
    // A second setting that takes this row's value (and its line in the
    // file): "Other scenes" also sets the camera shots, "Resolution" the lowest.
    const char* alsoKey;
};

bool setting(const char* key) {
    const vr::Setting* s = vr::findSetting(key);
    return s && s->get() != 0.0f;
}
bool giantOn() { return setting("giant_screen"); }
bool giantOff() { return !giantOn(); }
bool stereoOn() { return setting("stereo_screen"); }
bool passthroughUsable() { return vr::passthroughAvailable(); }
bool sharpenOn() { return setting("sharpening"); }
bool smoothOn() { return setting("smooth_turn"); }
bool snapOn() { return !setting("smooth_turn"); }
bool severalLanguages() { return port_language_count() > 1; }

void hintScreenOnly(char* out, size_t size, const char* hint) { snprintf(out, size, "%s", giantOn() ? hint : "Only on the giant screen"); }
void hintPassthrough(char* out, size_t size) {
    if (!vr::passthroughAvailable()) {
        snprintf(out, size, "Not available on this headset");
    } else {
        snprintf(out, size, "%s", giantOn() ? "Your room around the screen" : "Round cutscenes shown on the screen");
    }
}
// Off the giant screen, the screen is the one the diorama gives way to:
// cutscenes set to the screen (Cutscenes tab), a cannon's aim, flights with
// Diorama in flights off.
void hintStereo(char* out, size_t size) {
    snprintf(out, size, "%s", giantOn() ? "A picture for each eye" : "Cutscenes shown on the screen, in 3D");
}
void hintDiorama(char* out, size_t size) { snprintf(out, size, "%s", giantOn() ? "Used while the giant screen is off" : "How far away Mario stands"); }
void hintScreenTilt(char* out, size_t size) { hintScreenOnly(out, size, "Lift it all to look up or lie back"); }
void hintDioramaTilt(char* out, size_t size) {
    snprintf(out, size, "%s", giantOn() ? "Used while the giant screen is off" : "Lift it all to look ahead, not down");
}
void hintScale(char* out, size_t size) {
    if (giantOn()) {
        snprintf(out, size, "The screen's picture is at %.2f now", roundf(vr::screenPictureScale() * 100.0f) / 100.0f);
    } else {
        float now = roundf(vr::renderScale() * 100.0f) / 100.0f;
        int base = vr::recommendedEyeWidth();
        if (base > 0) {
            snprintf(out, size, "Now %.2f = %d px; 1.00 is SteamVR's setting (%d px)", now, (int)lroundf(base * now), base);
        } else {
            snprintf(out, size, "Now %.2f; 1.00 is SteamVR's resolution setting", now);
        }
    }
}
void hintInvert(char* out, size_t size) {
    snprintf(out, size, "%s", setting("invert_camera") ? "Stick right turns the view right" : "Stick right moves the camera right");
}
void hintLanguage(char* out, size_t size) {
    int running = port_language_running();
    if (!severalLanguages()) {
        snprintf(out, size, "The only one on this disc");
    } else if (running >= 0 && running != port_language_wanted()) {
        snprintf(out, size, "Restart the game to change it");
    } else {
        snprintf(out, size, "The game's texts");
    }
}

int refreshOptions(float* out, int max) {
    int n = vr::refreshRates(out, max);
    if (n == 0) {
        const float usual[] = {72.0f, 90.0f, 120.0f};
        for (float r : usual) {
            if (n < max) out[n++] = r;
        }
    }
    return n;
}

int languageOptions(float* out, int max) {
    int n = port_language_count();
    n = n < max ? n : max;
    for (int i = 0; i < n; i++) out[i] = (float)i;
    return n;
}
void languageText(float value, char* out, size_t size) {
    snprintf(out, size, "%s", port_language_name((int)lroundf(value)));
    out[0] = (char)toupper((unsigned char)out[0]);
}
float languageGet() { return (float)port_language_wanted(); }
void languageSet(float value) { port_language_set(port_language_name((int)lroundf(value))); }
void languageFile(char* out, size_t size) { snprintf(out, size, "%s", port_language_name(port_language_wanted())); }

void skipText(float value, char* out, size_t size) {
    if (value <= 0.0f) {
        snprintf(out, size, "Off");
    } else {
        snprintf(out, size, "%.2f s", value);
    }
}

void percentText(float value, char* out, size_t size) { snprintf(out, size, "%.0f %%", value * 100.0f); }

void marginText(float value, char* out, size_t size) {
    if (value < 0.005f) {
        snprintf(out, size, "Off");
    } else {
        snprintf(out, size, "+%.0f%%", value * 100.0f);
    }
}

void tiltText(float value, char* out, size_t size) {
    if (fabsf(value) < 0.5f) {
        snprintf(out, size, "Off");
    } else {
        snprintf(out, size, "%.0f deg", value);
    }
}
bool smoothGravityOn() {
    const vr::Setting* s = vr::findSetting("gravity_turns");
    return !s || s->get() < 0.5f;
}
const char* const kGravityNames[] = {"Smooth", "Steps", "Off"};
int gravityOptions(float* out, int max) {
    int n = max < 3 ? max : 3;
    for (int i = 0; i < n; i++) out[i] = (float)i;
    return n;
}
void gravityText(float value, char* out, size_t size) { snprintf(out, size, "%s", kGravityNames[(int)lroundf(fminf(2.0f, fmaxf(0.0f, value)))]); }
void gravityFile(char* out, size_t size) {
    const vr::Setting* s = vr::findSetting("gravity_turns");
    snprintf(out, size, "%s", kGravityNames[s ? (int)lroundf(s->get()) : 0]);
    for (char* c = out; *c; c++) *c = (char)tolower((unsigned char)*c);
}
void hintGravity(char* out, size_t size) {
    const vr::Setting* s = vr::findSetting("gravity_turns");
    int mode = s ? (int)lroundf(s->get()) : 0;
    snprintf(out, size, "%s", mode == 0 ? "The world turns with Mario's up"
                              : mode == 1 ? "Holds still, re-levels in one step"
                                          : "Never turns; click the right stick");
}

bool comfortOn() { return setting("comfort_vignette"); }
bool shakeOn() { return setting("shake_spin"); }
void hintShake(char* out, size_t size) {
    snprintf(out, size, "%s", shakeOn() ? "Flick a controller like a Wii Remote" : "Only the buttons spin");
}

// What applies on the Steam Frame only (the Linux build) is left out there:
// the headset's own passthrough, SpaceWarp, Super Resolution and clock
// levels, and the refresh rate (fixed at 120 Hz; their ini keys still work).
// The Quest build lists them.
constexpr Item kDioramaItems[] = {
    {"diorama_distance", "Distance", nullptr, kSlider, 0.6f, 4.0f, 0.1f, "%.1f m", nullptr, hintDiorama},
    {"diorama_height", "Height", "How far below your eyes Mario stands", kStepper, 0.0f, 1.6f, 0.05f, "%.2f m"},
    {"diorama_tilt", "View tilt", nullptr, kStepper, -20.0f, 90.0f, 5.0f, nullptr, nullptr, hintDioramaTilt, nullptr, tiltText},
    {"diorama_scale", "World size", "1.0 is the usual size", kStepper, 0.5f, 3.0f, 0.1f, "%.1f"},
    {"follow_smoothing", "Follow smoothing", "How gently the world follows Mario", kStepper, 0.0f, 0.5f, 0.02f, "%.2f s"},
    {"cutaway", "See through scenery", "Fade what hides Mario from you", kSwitch},
    {"turn_with_camera", "Turn with the camera", "The world swings with the game camera", kSwitch},
    {"diorama_counters", "Counters", "When Mario stands still, as on a TV", kSwitch, 0, 0, 0, nullptr, giantOff},
};
constexpr Item kScreenItems[] = {
    {"giant_screen", "Giant screen", "Play on a big screen, no diorama", kSwitch},
    {"screen_distance", "Screen distance", "How far away the giant screen is", kSlider, 2.5f, 10.0f, 0.5f, "%.1f m", giantOn},
    {"screen_tilt", "View tilt", nullptr, kStepper, -20.0f, 90.0f, 5.0f, nullptr, giantOn, hintScreenTilt, nullptr, tiltText},
#ifdef __ANDROID__
    {"passthrough", "Passthrough", nullptr, kSwitch, 0, 0, 0, nullptr, passthroughUsable, hintPassthrough},
#endif
    {"stereo_screen", "Stereoscopic 3D", nullptr, kSwitch, 0, 0, 0, nullptr, nullptr, hintStereo},
    {"stereo_depth", "3D depth", "More brings the world out of the screen", kStepper, 0.25f, 3.0f, 0.25f, "%.2f", stereoOn},
    {"stereo_far", "3D far depth", "How far behind the screen the sky is", kStepper, 0.5f, 1.0f, 0.05f, "%.2f", stereoOn},
    {"stereo_resolution", "3D resolution", "Size of each eye's picture", kStepper, 0.5f, 1.0f, 0.05f, "%.2f", stereoOn},
};
// Dimmed with the giant screen: a cutscene there is on the flat screen anyway.
constexpr Item kCutsceneItems[] = {
    {"diorama_transitions", "Diorama in flights", "Launch stars, pipes and arrivals", kSwitch, 0, 0, 0, nullptr, giantOff},
    {"cutscene_stars", "Power Stars", "Stars appearing and returning", kSwitch, 0, 0, 0, nullptr, giantOff},
    {"cutscene_bosses", "Bosses and enemies", "Introductions, hits and defeats", kSwitch, 0, 0, 0, nullptr, giantOff},
    {"cutscene_observatory", "Comet Observatory", "Rosalina, Toad Brigade, the domes", kSwitch, 0, 0, 0, nullptr, giantOff},
    {"cutscene_storybook", "Storybook", "Rosalina's pictures and her reading", kSwitch, 0, 0, 0, nullptr, giantOff},
    {"cutscene_friends", "Lumas and friends", "Meetings, chases and talks", kSwitch, 0, 0, 0, nullptr, giantOff},
    {"cutscene_mario", "Mario's changes", "Transformations and power-ups", kSwitch, 0, 0, 0, nullptr, giantOff},
    {"cutscene_other", "Other scenes", "Doors, cages, a camera far off", kSwitch, 0, 0, 0, nullptr, giantOff, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
     "cutscene_camera"},
    {"skip_hold", "Hold A to skip", "Cutscenes and dialogues", kStepper, 0.0f, 3.0f, 0.25f, nullptr, nullptr, nullptr, nullptr, skipText},
};
constexpr Item kControlItems[] = {
    {"smooth_turn", "Smooth turning", "The right stick turns the view steadily", kSwitch},
    {"turn_speed", "Turn speed", "Top speed of the stick's turn", kSlider, 30.0f, 240.0f, 10.0f, "%.0f deg/s", smoothOn},
    {"tilt_speed", "Tilt speed", "Top speed of the stick's tilt", kSlider, 15.0f, 120.0f, 5.0f, "%.0f deg/s", smoothOn},
    {"snap_turn_angle", "Snap turn angle", "Diorama: a flick with Smooth turning off", kStepper, 15.0f, 90.0f, 15.0f, "%.0f deg", snapOn},
    {"invert_camera", "Invert camera", nullptr, kSwitch, 0, 0, 0, nullptr, nullptr, hintInvert},
    {"star_bit_speed", "Star Bit speed", "How fast shot Star Bits fly", kStepper, 1.0f, 5.0f, 0.25f, "%.2f x"},
    {"left_handed", "Left-handed", "The left controller points; sticks swap", kSwitch},
    {"shake_spin", "Shake to spin", nullptr, kSwitch, 0, 0, 0, nullptr, nullptr, hintShake},
    {"spin_shake_strength", "Shake strength", "Lower needs a gentler flick", kSlider, 0.2f, 1.6f, 0.1f, nullptr, shakeOn, nullptr, nullptr,
     percentText},
};
constexpr Item kComfortItems[] = {
    {"gravity_turns", "Planet turns", nullptr, kStepper, 0, 0, 0, nullptr, nullptr, hintGravity, gravityOptions, gravityText, nullptr, nullptr, gravityFile},
    {"turn_smoothing", "Turn smoothing", "How gently the world turns with Mario", kStepper, 0.0f, 1.5f, 0.05f, "%.2f s", smoothGravityOn},
    {"comfort_vignette", "Comfort vignette", "Darker edges whenever the view moves", kSwitch},
    {"vignette_slow", "Vignette at slow movement", "How dark the edges get at the slowest turn", kSlider, 0.0f, 1.0f, 0.05f, nullptr, comfortOn, nullptr, nullptr,
     percentText},
    {"vignette_fast", "Vignette at fast movement", "At full speed; never below the slow value", kSlider, 0.0f, 1.0f, 0.05f, nullptr, nullptr, nullptr, nullptr,
     percentText},
};
constexpr Item kDisplayItems[] = {
    {"min_resolution", "Lowest resolution", nullptr, kStepper, 0.5f, 1.25f, 0.05f, "%.2f", nullptr, hintScale},
    {"resolution", "Highest resolution", "Used while the GPU has time to spare", kStepper, 0.5f, 2.0f, 0.05f, "%.2f"},
#ifndef __ANDROID__
    {"view_margin", "Wider view", "Diorama: no black edge on head turns", kStepper, 0.0f, 0.2f, 0.05f, nullptr, nullptr, nullptr, nullptr, marginText},
#endif
#ifdef __ANDROID__
    {"space_warp", "Smooth motion", "SpaceWarp: 120 frames a second", kSwitch},
    {"super_resolution", "Super resolution", "Sharper upscaling by the headset", kSwitch},
#endif
    {"sharpening", "Sharpening", "A sharper picture (FidelityFX CAS)", kSwitch},
    {"sharpening_strength", "Sharpening strength", "From 0 (least) to 1 (most)", kStepper, 0.0f, 1.0f, 0.1f, "%.1f", sharpenOn},
#ifndef __ANDROID__
    {"in_between_frames", "In-between frames", "Mario drawn moving between game frames", kSwitch, 0, 0, 0, nullptr, giantOff},
    {"black_frames", "Black frame insertion", "Less doubling on everything; may flicker", kSwitch, 0, 0, 0, nullptr, giantOff},
#endif
#ifdef __ANDROID__
    {"refresh_rate", "Refresh rate", "120 fits the game's 60 frames a second", kStepper, 0, 0, 0, "%.0f Hz", nullptr, nullptr, refreshOptions},
    {"high_clocks", "High clocks", "Faster CPU and GPU; from the next start", kSwitch},
#endif
    {"language", "Language", nullptr, kStepper, 0, 0, 0, nullptr, severalLanguages, hintLanguage, languageOptions, languageText, languageGet, languageSet,
     languageFile},
};

struct Tab {
    const char* name;
    const Item* items;
    int count;
};
const int kMaxItems = 9;  // on a tab
const int kMaxRows = 12;  // on a tab, a slider counting as two (the panel's height is made for them)
constexpr int rowCount(const Item* items, int count) { return count == 0 ? 0 : (items[0].kind == kSlider ? 2 : 1) + rowCount(items + 1, count - 1); }
#define TAB(name, items) {name, items, (int)(sizeof(items) / sizeof(items[0]))}
#define FITS(items)                                                                              \
    static_assert(sizeof(items) / sizeof(items[0]) <= kMaxItems, "too many settings on a tab"); \
    static_assert(rowCount(items, (int)(sizeof(items) / sizeof(items[0]))) <= kMaxRows, "a tab's rows do not fit the panel")
// Two rows of three.
const Tab kTabs[] = {TAB("Diorama", kDioramaItems),   TAB("Screen", kScreenItems),   TAB("Cutscenes", kCutsceneItems),
                     TAB("Controls", kControlItems), TAB("Comfort", kComfortItems), TAB("Display", kDisplayItems)};
FITS(kDioramaItems);
FITS(kScreenItems);
FITS(kCutsceneItems);
FITS(kControlItems);
FITS(kComfortItems);
FITS(kDisplayItems);
#undef TAB
#undef FITS
const int kTabCount = (int)(sizeof(kTabs) / sizeof(kTabs[0]));
const int kTabDiorama = 0, kTabScreen = 1;  // their places in kTabs

float itemValue(const Item& item) {
    if (item.get) return item.get();
    const vr::Setting* s = vr::findSetting(item.key);
    return s ? s->get() : 0.0f;
}

bool itemEnabled(const Item& item) { return !item.enabled || item.enabled(); }

void itemText(const Item& item, float value, char* out, size_t size) {
    if (item.valueText) {
        item.valueText(value, out, size);
    } else if (item.kind == kSwitch) {
        snprintf(out, size, "%s", value != 0.0f ? "On" : "Off");
    } else {
        snprintf(out, size, item.format ? item.format : "%g", value);
    }
}

void itemHint(const Item& item, char* out, size_t size) {
    if (item.hintNow) {
        item.hintNow(out, size);
    } else {
        snprintf(out, size, "%s", item.hint ? item.hint : "");
    }
}

// ---------------------------------------------------------------------------
// The panel
// ---------------------------------------------------------------------------
// 880 pixels wide so the longest hint (the Resolution row's "Now 1.00 = 1234
// px; 1.00 is SteamVR's setting (1234 px)", about 775 px) fits under the
// 32 px margin; the right-hand controls sit kExtraW further right than they
// did at 640.  The size in metres keeps the pixel density (1524 px/m).  The
// height holds kMaxRows rows under the tabs (1300 px held 9; the shake rows
// on the Controls tab made it 12).
const int kExtraW = 240;
const int kTexW = 640 + kExtraW, kTexH = 1654;
const float kWidthM = 0.5775f;  // metres; height from the texture's aspect
// Right of the HUD panel (see kHudCenter in vr_game.cpp: 1.45 m wide, 1 m
// away, the pause menu on it) and in front of it.  The panel is turned
// towards the player, so its left edge is the far one; with its centre at
// x 0.78 and z -0.72 that edge is still 0.12 m before the HUD plane, and the
// two never intersect.  Widened by 0.1575 m from the first 0.42 m, so the
// centre is half of that further right and the left edge has not moved.
// Made 0.232 m taller (from 0.853 m) for the Controls tab's 12 rows, and its
// centre 0.116 m lower (from -0.12), so the top edge, the tabs and the rows
// stay where they were.
const xm::Vec3 kCenter{0.8588f, -0.2362f, -0.72f};

// Layout, in texture pixels (top-down rows).  Under the title, the tabs;
// under them the tab's settings, one row each (a slider takes two).
const float kDefaultsX0 = 448.0f + kExtraW, kDefaultsX1 = 608.0f + kExtraW, kDefaultsY0 = 24.0f, kDefaultsY1 = 70.0f;
// The tabs: three to a row, in as many rows as that takes.
const int kTabsPerRow = 3;
const int kTabRows = (kTabCount + kTabsPerRow - 1) / kTabsPerRow;
constexpr float kTabsY0 = 92.0f, kTabH = 48.0f, kTabRowStep = 54.0f, kTabsX0 = 24.0f, kTabW = (kTexW - 48.0f) / kTabsPerRow;
constexpr float kTabsY1 = kTabsY0 + kTabH + kTabRowStep * (kTabRows - 1);  // the bottom of the last row
constexpr float kRowsTop = kTabsY1 + 20.0f, kRowH = 118.0f;
static_assert(kRowsTop + kMaxRows * kRowH + 24.0f <= kTexH, "the rows do not fit the panel's height");
float tabX0(int t) { return kTabsX0 + kTabW * (t % kTabsPerRow); }
float tabY0(int t) { return kTabsY0 + kTabRowStep * (t / kTabsPerRow); }
const float kControlY = 42.0f;  // a row's control, below the row's top
const float kButtonR = 30.0f;
const float kStepMinusX = 388.0f + kExtraW, kStepPlusX = 580.0f + kExtraW;
const float kSwitchX0 = 520.0f + kExtraW, kSwitchX1 = 608.0f + kExtraW, kSwitchR = 22.0f;
const float kSliderY = 166.0f, kSliderMinusX = 60.0f, kSliderPlusX = 580.0f + kExtraW, kTrackX0 = 116.0f, kTrackX1 = 524.0f + kExtraW;

// What the pointer is on.
enum Part { kNone, kDefaults, kTabButton, kToggle, kMinus, kPlus, kTrack };
struct Hit {
    Part part = kNone;
    int index = 0;  // the tab, or the item on the current tab
    bool operator==(const Hit& o) const { return part == o.part && index == o.index; }
    bool operator!=(const Hit& o) const { return !(*this == o); }
};

std::atomic<int> sMenuSelecting{0};
std::atomic<int64_t> sMenuReportedAt{0};

std::string sIniPath;
bool sReady = false;
gpu::TexHandle sTex = 0;
Canvas sStatic, sCanvas;
xm::Vec3 sRight, sUp, sNormal;
xm::Mat4 sModel;

int sTab = 0;
float sAlpha = 0.0f;
bool sShown = false;
int64_t sLastUpdateNs = 0;
Hit sHover, sPressed;
bool sClickDown = false, sOwnsClick = false, sTick = false;
int64_t sPressNs = 0, sRepeatNs = 0;
bool sDirty = true, sUnsaved = false;
int64_t sChangedNs = 0;
bool sPointerOnPanel = false;
float sPointerPx = 0.0f, sPointerPy = 0.0f;  // where it is, texture pixels
std::string sShownState;                     // the values and hints on the panel's picture
bool sChanged[kTabCount][kMaxItems];         // settings changed here since they were last saved

float heightM() { return kWidthM * kTexH / kTexW; }

void setupPose() {
    sNormal = xm::normalize(kCenter * -1.0f);  // facing the player's starting head position
    sRight = xm::normalize(xm::cross(xm::Vec3{0.0f, 1.0f, 0.0f}, sNormal));
    sUp = xm::cross(sNormal, sRight);
    xm::Mat4 m = xm::Mat4::identity();
    xm::Vec3 axes[3] = {sRight * kWidthM, sUp * heightM(), sNormal};
    for (int c = 0; c < 3; c++) {
        m.at(0, c) = axes[c].x;
        m.at(1, c) = axes[c].y;
        m.at(2, c) = axes[c].z;
    }
    m.at(0, 3) = kCenter.x;
    m.at(1, 3) = kCenter.y;
    m.at(2, 3) = kCenter.z;
    sModel = m;
}

// The top of item `index`'s row on the current tab.
float rowTop(int index) {
    float y = kRowsTop;
    for (int i = 0; i < index; i++) {
        y += kTabs[sTab].items[i].kind == kSlider ? 2.0f * kRowH : kRowH;
    }
    return y;
}

// The parts that never change: background and title.
void drawStatic() {
    Canvas& c = sStatic;
    c.init(kTexW, kTexH);
    c.roundRect(0, 0, kTexW, kTexH, 30.0f, rgb(78, 86, 106, 0.95f));
    c.roundRect(2, 2, kTexW - 2, kTexH - 2, 28.0f, rgb(22, 25, 33));
    c.text(32, 62, kFontLarge, "VR settings", rgb(255, 255, 255));
}

float sliderX(const Item& item, float value) { return kTrackX0 + (kTrackX1 - kTrackX0) * (value - item.min) / (item.max - item.min); }

// The values and hints the picture shows: it is drawn again when they differ.
std::string shownState() {
    std::string state;
    char text[96];
    const Tab& tab = kTabs[sTab];
    for (int i = 0; i < tab.count; i++) {
        const Item& item = tab.items[i];
        itemText(item, itemValue(item), text, sizeof(text));
        state += text;
        itemHint(item, text, sizeof(text));
        state += '|';
        state += text;
        state += itemEnabled(item) ? '+' : '-';
    }
    return state;
}

void drawPanel() {
    sCanvas.px = sStatic.px;
    Canvas& c = sCanvas;
    const Color accent = rgb(86, 160, 255);
    const Color bright = rgb(196, 202, 216), dim = rgb(140, 147, 163), white = rgb(255, 255, 255), line = rgb(58, 63, 78);
    const Tab& tab = kTabs[sTab];
    auto fill = [&](const Hit& h) { return sPressed == h ? accent : sHover == h ? rgb(84, 93, 116) : rgb(44, 49, 62); };

    // Defaults: the tab's settings back to their defaults.
    c.roundRect(kDefaultsX0, kDefaultsY0, kDefaultsX1, kDefaultsY1, 23.0f, fill({kDefaults, 0}));
    c.text((kDefaultsX0 + kDefaultsX1) * 0.5f, 56, kFontSmall, "Defaults", rgb(230, 234, 242), 1);

    // Tabs.
    for (int t = 0; t < kTabCount; t++) {
        float x0 = tabX0(t) + 3.0f, x1 = tabX0(t) + kTabW - 3.0f, y0 = tabY0(t);
        Hit h{kTabButton, t};
        Color back = t == sTab ? accent : sPressed == h || sHover == h ? rgb(84, 93, 116) : rgb(44, 49, 62);
        c.roundRect(x0, y0, x1, y0 + kTabH, 20.0f, back);
        c.text((x0 + x1) * 0.5f, y0 + 34.0f, kFontSmall, kTabs[t].name, t == sTab ? white : bright, 1);
    }

    // A round - or + button.
    auto drawButton = [&](const Hit& h, float x, float y, bool plus, bool live) {
        const float bar = 22.0f, thick = 5.0f;
        Color sign = live ? rgb(240, 243, 248) : dim;
        c.circle(x, y, kButtonR, fill(h));
        c.roundRect(x - bar * 0.5f, y - thick * 0.5f, x + bar * 0.5f, y + thick * 0.5f, thick * 0.5f, sign);
        if (plus) {
            c.roundRect(x - thick * 0.5f, y - bar * 0.5f, x + thick * 0.5f, y + bar * 0.5f, thick * 0.5f, sign);
        }
    };

    char text[96];
    for (int i = 0; i < tab.count; i++) {
        const Item& item = tab.items[i];
        float top = rowTop(i);
        float value = itemValue(item);
        bool live = itemEnabled(item);
        if (i > 0) {
            c.roundRect(32, top - 1.0f, kTexW - 32, top + 1.0f, 1.0f, line);
        }
        c.text(32, top + kControlY + 10.0f, kFontSmall, item.label, live ? bright : dim);
        itemHint(item, text, sizeof(text));
        c.text(32, top + 96.0f, kFontSmall, text, dim);
        itemText(item, value, text, sizeof(text));
        float y = top + kControlY;
        if (item.kind == kSwitch) {
            Hit h{kToggle, i};
            bool on = value != 0.0f;
            bool active = sHover == h || sPressed == h;
            Color pill = on ? (live ? accent : rgb(52, 84, 128)) : active ? rgb(84, 93, 116) : line;
            c.roundRect(kSwitchX0, y - kSwitchR, kSwitchX1, y + kSwitchR, kSwitchR, pill);
            c.circle(on ? kSwitchX1 - kSwitchR : kSwitchX0 + kSwitchR, y, active ? 19.0f : 17.0f, live ? white : rgb(150, 156, 170));
            c.text(kSwitchX0 - 16, y + 10, kFontSmall, text, live ? rgb(230, 234, 242) : dim, 2);
        } else if (item.kind == kStepper) {
            drawButton({kMinus, i}, kStepMinusX, y, false, live);
            drawButton({kPlus, i}, kStepPlusX, y, true, live);
            c.text((kStepMinusX + kStepPlusX) * 0.5f, y + 10, kFontSmall, text, live ? white : dim, 1);
        } else {
            c.text(608.0f + kExtraW, top + kControlY + 14.0f, kFontLarge, text, live ? white : dim, 2);
            float sy = top + kSliderY;
            drawButton({kMinus, i}, kSliderMinusX, sy, false, live);
            drawButton({kPlus, i}, kSliderPlusX, sy, true, live);
            // The track, the part up to the knob, and the knob; the default
            // as a tick under the track.
            float kx = sliderX(item, fminf(item.max, fmaxf(item.min, value)));
            c.roundRect(kTrackX0, sy - 6, kTrackX1, sy + 6, 6.0f, line);
            c.roundRect(kTrackX0, sy - 6, kx, sy + 6, 6.0f, live ? accent : rgb(52, 84, 128));
            if (const vr::Setting* s = vr::findSetting(item.key)) {
                float dx = sliderX(item, fminf(item.max, fmaxf(item.min, s->def)));
                c.roundRect(dx - 1.5f, sy + 14, dx + 1.5f, sy + 24, 1.5f, dim);
            }
            Hit h{kTrack, i};
            bool active = sHover == h || sPressed == h;
            if (active) {
                c.circle(kx, sy, 32.0f, rgb(86, 160, 255, 0.3f));
            }
            c.circle(kx, sy, active ? 22.0f : 19.0f, live ? white : rgb(150, 156, 170));
        }
    }
    sShownState = shownState();
}

void upload() { vrdraw::draw().uploadCanvas(sTex, sCanvas, true); }

// Writes `key = value` lines into the settings file, each replacing the
// key's line or appended; the other lines (comments included) stay as they
// are.
typedef std::vector<std::pair<std::string, std::string>> Lines;

void writeSettings(const std::string& path, const Lines& lines) {
    static std::mutex sWriteLock;
    std::lock_guard<std::mutex> lock(sWriteLock);
    std::string out;
    std::vector<bool> replaced(lines.size(), false);
    if (FILE* f = fopen(path.c_str(), "r")) {
        char line[1280];
        while (fgets(line, sizeof(line), f)) {
            const char* p = line;
            while (*p == ' ' || *p == '\t') p++;
            bool taken = false;
            for (size_t i = 0; i < lines.size() && !taken; i++) {
                size_t n = lines[i].first.size();
                const char* after = p + n;
                if (strncmp(p, lines[i].first.c_str(), n) != 0) continue;
                while (*after == ' ' || *after == '\t') after++;
                if (!replaced[i] && *after == '=') {
                    out += lines[i].first + " = " + lines[i].second + "\n";
                    replaced[i] = true;
                    taken = true;
                }
            }
            if (!taken) {
                out += line;
                if (!out.empty() && out.back() != '\n') out += '\n';
            }
        }
        fclose(f);
    } else {
        out = "# GalaxyFrame VR settings (see docs/CONTROLS.md)\n";
    }
    for (size_t i = 0; i < lines.size(); i++) {
        if (!replaced[i]) {
            out += lines[i].first + " = " + lines[i].second + "\n";
        }
    }
    std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "w");
    if (!f) {
        port_log("vr: cannot write %s", tmp.c_str());
        return;
    }
    bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
        port_log("vr: cannot write %s", path.c_str());
        return;
    }
    for (const auto& l : lines) {
        port_log("vr: %s: %s = %s", path.c_str(), l.first.c_str(), l.second.c_str());
    }
}

void writeSettingsLater(const Lines& lines) {
    if (sIniPath.empty() || lines.empty()) return;
    std::string path = sIniPath;
    PortHostAllocScope hostAlloc;
    std::thread([path, lines] {
        PortHostAllocScope scope;
        writeSettings(path, lines);
    }).detach();
}

// The settings changed on the panel go to the file.
void save() {
    sUnsaved = false;
    Lines lines;
    char text[64];
    for (int t = 0; t < kTabCount; t++) {
        for (int i = 0; i < kTabs[t].count; i++) {
            if (!sChanged[t][i]) continue;
            sChanged[t][i] = false;
            const Item& item = kTabs[t].items[i];
            if (item.fileText) {
                item.fileText(text, sizeof(text));
            } else {
                snprintf(text, sizeof(text), "%g", itemValue(item));
            }
            lines.emplace_back(item.key, text);
            if (const vr::Setting* also = item.alsoKey ? vr::findSetting(item.alsoKey) : nullptr) {
                snprintf(text, sizeof(text), "%g", also->get());
                lines.emplace_back(item.alsoKey, text);
            }
        }
    }
    // The two resolutions go together, with the marker that they are two
    // (see vr::loadSettings).
    bool resolution = false;
    for (const auto& l : lines) resolution |= l.first == "resolution" || l.first == "min_resolution";
    if (resolution) {
        for (const char* key : {"min_resolution", "resolution"}) {
            bool have = false;
            for (const auto& l : lines) have |= l.first == key;
            if (!have) {
                snprintf(text, sizeof(text), "%g", vr::findSetting(key)->get());
                lines.emplace_back(key, text);
            }
        }
        lines.emplace_back("resolution_range", "1");
    }
    // The vignette's two values go together, with the marker of their scale
    // (see vr::loadSettings).
    bool vignette = false;
    for (const auto& l : lines) vignette |= l.first == "vignette_slow" || l.first == "vignette_fast";
    if (vignette) {
        for (const char* key : {"vignette_slow", "vignette_fast"}) {
            bool have = false;
            for (const auto& l : lines) have |= l.first == key;
            if (!have) {
                snprintf(text, sizeof(text), "%g", vr::findSetting(key)->get());
                lines.emplace_back(key, text);
            }
        }
        lines.emplace_back("vignette_scale", "2");
    }
    writeSettingsLater(lines);
}

// Gives item `index` of the current tab the value `value` (within what the
// panel offers).
void setItem(int index, float value) {
    const Item& item = kTabs[sTab].items[index];
    if (item.kind != kSwitch && !item.options) {
        value = fminf(item.max, fmaxf(item.min, roundf(value / item.step) * item.step));
    }
    if (fabsf(value - itemValue(item)) < 1e-4f) return;
    if (item.set) {
        item.set(value);
    } else if (const vr::Setting* s = vr::findSetting(item.key)) {
        s->set(fminf(s->max, fmaxf(s->min, value)));
    }
    if (const vr::Setting* also = item.alsoKey ? vr::findSetting(item.alsoKey) : nullptr) {
        also->set(fminf(also->max, fmaxf(also->min, value)));
    }
    char text[64];
    itemText(item, itemValue(item), text, sizeof(text));
    port_log("vr settings: %s = %s", item.key, text);
    sChanged[sTab][index] = true;
    sDirty = true;
    sUnsaved = true;
    sChangedNs = port_host_time_ns();
}

// A step down (-1) or up (1): along the item's options, or by its step.
void stepItem(int index, int dir) {
    const Item& item = kTabs[sTab].items[index];
    float value = itemValue(item);
    if (!item.options) {
        setItem(index, value + dir * item.step);
        return;
    }
    float options[16];
    int n = item.options(options, 16);
    if (n == 0) return;
    // The option nearest the value, then its neighbour.
    int at = 0;
    for (int i = 1; i < n; i++) {
        if (fabsf(options[i] - value) < fabsf(options[at] - value)) at = i;
    }
    at += dir;
    setItem(index, options[at < 0 ? 0 : at >= n ? n - 1 : at]);
}

void resetTab() {
    const Tab& tab = kTabs[sTab];
    for (int i = 0; i < tab.count; i++) {
        const Item& item = tab.items[i];
        if (item.get) {
            setItem(i, 0.0f);  // the language: the disc's own
        } else if (const vr::Setting* s = vr::findSetting(item.key)) {
            setItem(i, s->def);
        }
    }
}

void describe(const Hit& h, char* out, size_t size) {
    const Tab& tab = kTabs[sTab];
    switch (h.part) {
    case kDefaults:
        snprintf(out, size, "Defaults (%s)", tab.name);
        break;
    case kTabButton:
        snprintf(out, size, "the %s tab", kTabs[h.index].name);
        break;
    case kToggle:
        snprintf(out, size, "the %s switch", tab.items[h.index].label);
        break;
    case kMinus:
    case kPlus:
        snprintf(out, size, "%s %s", tab.items[h.index].label, h.part == kMinus ? "-" : "+");
        break;
    case kTrack:
        snprintf(out, size, "the %s slider", tab.items[h.index].label);
        break;
    default:
        snprintf(out, size, "nothing");
        break;
    }
}

Hit hitAt(float x, float y) {
    auto near = [](float x, float y, float cx, float cy, float r) { return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r; };
    if (x >= kDefaultsX0 - 8 && x <= kDefaultsX1 + 8 && y >= kDefaultsY0 - 8 && y <= kDefaultsY1 + 8) return {kDefaults, 0};
    if (y >= kTabsY0 - 6 && y <= kTabsY1 + 6 && x >= kTabsX0 && x < kTabsX0 + kTabW * kTabsPerRow) {
        int row = (int)((y - (kTabsY0 - 3.0f)) / kTabRowStep), t = row * kTabsPerRow + (int)((x - kTabsX0) / kTabW);
        if (row >= 0 && row < kTabRows && t < kTabCount && y <= tabY0(t) + kTabH + 3.0f) return {kTabButton, t};
    }
    const Tab& tab = kTabs[sTab];
    for (int i = 0; i < tab.count; i++) {
        const Item& item = tab.items[i];
        float top = rowTop(i);
        float cy = top + kControlY;
        if (item.kind == kSwitch) {
            if (x >= 24.0f && x <= kTexW - 16.0f && y >= top + 4.0f && y <= top + kRowH - 4.0f) return {kToggle, i};  // the whole row
        } else if (item.kind == kStepper) {
            if (near(x, y, kStepMinusX, cy, kButtonR + 10.0f)) return {kMinus, i};
            if (near(x, y, kStepPlusX, cy, kButtonR + 10.0f)) return {kPlus, i};
        } else {
            float sy = top + kSliderY;
            if (near(x, y, kSliderMinusX, sy, kButtonR + 10.0f)) return {kMinus, i};
            if (near(x, y, kSliderPlusX, sy, kButtonR + 10.0f)) return {kPlus, i};
            if (x >= kTrackX0 - 16.0f && x <= kTrackX1 + 16.0f && y >= sy - 34.0f && y <= sy + 34.0f) return {kTrack, i};
        }
    }
    return {};
}

// The stage point of a point of the panel's picture.
xm::Vec3 stagePoint(float px, float py) {
    return kCenter + sRight * ((px / kTexW - 0.5f) * kWidthM) + sUp * ((0.5f - py / kTexH) * heightM());
}

// PETARI_PANELLOG: where each control is in the room, for scripted aims
// (PETARI_XRSIM_AIM, PETARI_VRAIM).
void logControls() {
    auto log = [](const char* tab, const char* what, float px, float py) {
        xm::Vec3 p = stagePoint(px, py);
        port_log("vr settings: aim %s / %s: %.4f,%.4f,%.4f", tab, what, p.x, p.y, p.z);
    };
    log("any", "Defaults", (kDefaultsX0 + kDefaultsX1) * 0.5f, (kDefaultsY0 + kDefaultsY1) * 0.5f);
    int tabWas = sTab;
    for (int t = 0; t < kTabCount; t++) {
        log("any", kTabs[t].name, tabX0(t) + kTabW * 0.5f, tabY0(t) + kTabH * 0.5f);
        sTab = t;
        for (int i = 0; i < kTabs[t].count; i++) {
            const Item& item = kTabs[t].items[i];
            float top = rowTop(i);
            char what[64];
            if (item.kind == kSwitch) {
                log(kTabs[t].name, item.key, (kSwitchX0 + kSwitchX1) * 0.5f, top + kControlY);
                continue;
            }
            float y = item.kind == kSlider ? top + kSliderY : top + kControlY;
            snprintf(what, sizeof(what), "%s -", item.key);
            log(kTabs[t].name, what, item.kind == kSlider ? kSliderMinusX : kStepMinusX, y);
            snprintf(what, sizeof(what), "%s +", item.key);
            log(kTabs[t].name, what, item.kind == kSlider ? kSliderPlusX : kStepPlusX, y);
        }
    }
    sTab = tabWas;
}

}  // namespace

extern "C" void port_vr_pause_menu(int selecting) {
    sMenuSelecting.store(selecting);
    sMenuReportedAt.store(port_host_time_ns());
}

namespace vr {

void saveGamePath(const std::string& folder) { writeSettingsLater({{"game_path", folder}}); }

void saveSetting(const char* key) {
    const Setting* s = findSetting(key);
    if (!s) return;
    char text[32];
    snprintf(text, sizeof(text), "%g", s->get());
    writeSettingsLater({{key, text}});
}

void settingsInit(const char* iniPath) {
    sIniPath = iniPath ? iniPath : "";
    ui::initFonts();
    setupPose();
    drawStatic();
    sCanvas.init(kTexW, kTexH);
    // The texture is made with its first upload (vrdraw::Draw::uploadCanvas).
    // The panel opens on the tab of the way the game is shown.
    sTab = giantOn() ? kTabScreen : kTabDiorama;
    if (getenv("PETARI_PANELTAB")) sTab = atoi(getenv("PETARI_PANELTAB"));  // captures
    if (getenv("PETARI_PANELLOG")) {
        logControls();
    }
    sReady = true;
}

float settingsPointer(xm::Vec3 origin, xm::Vec3 dir, bool clickDown) {
    int64_t now = port_host_time_ns();
    float dt = sLastUpdateNs ? fminf(0.1f, (now - sLastUpdateNs) / 1e9f) : 0.0f;
    sLastUpdateNs = now;
    // Shown while the pause menu takes input (reported each game frame).
    bool wanted = sReady && sMenuSelecting.load() && now - sMenuReportedAt.load() < 250000000;
    sAlpha = wanted ? fminf(1.0f, sAlpha + dt / 0.15f) : fmaxf(0.0f, sAlpha - dt / 0.12f);
    if (sShown && !wanted && sUnsaved) {
        save();  // the menu closed
    } else if (sUnsaved && now - sChangedNs > 3000000000ll) {
        save();  // or three seconds after the last change, in case it never does
    }
    if (wanted != sShown) {
        port_log("vr settings: panel %s", wanted ? "shown" : "hidden");
    }
    sShown = wanted;

    float hitT = 0.0f;
    float px = 0.0f, py = 0.0f;
    if (wanted) {
        float dn = xm::dot(dir, sNormal);
        if (dn < -1e-4f) {
            float t = xm::dot(kCenter - origin, sNormal) / dn;
            xm::Vec3 p = origin + dir * t - kCenter;
            float u = xm::dot(p, sRight) / kWidthM + 0.5f, v = xm::dot(p, sUp) / heightM() + 0.5f;
            if (t > 0.0f && u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
                hitT = t;
                px = u * kTexW;
                py = (1.0f - v) * kTexH;
            }
        }
    }
    Hit over = hitT > 0.0f ? hitAt(px, py) : Hit{};
    sPointerPx = px;
    sPointerPy = py;
    // What the panel shows follows the settings and what its hints tell (the
    // render scale, the display's refresh rates...).
    if (wanted && !sDirty && shownState() != sShownState) {
        sDirty = true;
    }
    if (over != sHover) {
        sHover = over;
        sDirty = true;
        if (over.part != kNone) sTick = true;
    }
    bool onPanel = hitT > 0.0f;
    if (onPanel != sPointerOnPanel) {
        sPointerOnPanel = onPanel;
        port_log("vr settings: pointer %s the panel", onPanel ? "on" : "off");
    }
    // A click (A or the trigger) made on the panel belongs to it until
    // released; one that started elsewhere stays the game's.
    if (clickDown && !sClickDown && hitT > 0.0f) {
        char what[96];
        describe(over, what, sizeof(what));
        port_log("vr settings: click on %s", what);
        sOwnsClick = true;
        sPressed = over;
        sPressNs = sRepeatNs = now;
        if (over.part == kTabButton) sTab = over.index;
        if (over.part == kDefaults) resetTab();
        if (over.part == kToggle) setItem(over.index, itemValue(kTabs[sTab].items[over.index]) != 0.0f ? 0.0f : 1.0f);
        if (over.part == kMinus) stepItem(over.index, -1);
        if (over.part == kPlus) stepItem(over.index, 1);
        sDirty = true;
    }
    if (sOwnsClick && clickDown) {
        if (sPressed.part == kTrack && hitT > 0.0f) {
            const Item& item = kTabs[sTab].items[sPressed.index];
            setItem(sPressed.index, item.min + (item.max - item.min) * (px - kTrackX0) / (kTrackX1 - kTrackX0));
        }
        // Held on - or +: repeats after a moment.
        if ((sPressed.part == kMinus || sPressed.part == kPlus) && over == sPressed && now - sPressNs > 450000000 && now - sRepeatNs > 130000000) {
            sRepeatNs = now;
            stepItem(sPressed.index, sPressed.part == kPlus ? 1 : -1);
        }
    }
    if (!clickDown) {
        if (sPressed.part != kNone) sDirty = true;
        sOwnsClick = false;
        sPressed = {};
    }
    sClickDown = clickDown;
    return hitT;
}

bool settingsOwnsClick() { return sOwnsClick; }

bool settingsShown() { return sReady && sAlpha > 0.0f; }

void settingsLayerSize(int* width, int* height) {
    *width = kTexW;
    *height = kTexH;
}

UiLayer settingsLayer() {
    UiLayer l;
    l.visible = settingsShown();
    l.changed = l.visible;  // a small image: redrawn each frame it is up (fade, reticle)
    xm::Mat4 basis = xm::Mat4::identity();
    xm::Vec3 axes[3] = {sRight, sUp, sNormal};
    for (int c = 0; c < 3; c++) {
        basis.at(0, c) = axes[c].x;
        basis.at(1, c) = axes[c].y;
        basis.at(2, c) = axes[c].z;
    }
    l.orientation = xm::quatFromMatrix(basis);
    l.position = kCenter;
    l.width = kWidthM;
    l.height = heightM();
    return l;
}

void settingsDrawLayer() {
    if (!sReady) return;
    if (sDirty) {
        drawPanel();
        upload();
        sDirty = false;
    }
    drawOverlayQuad(sTex, xm::scale(2.0f), sAlpha);
    // The laser's reticle is in the eye images, under this layer: the
    // panel shows where it points itself.
    if (sPointerOnPanel) {
        const float r = 13.0f;
        drawReticle2d(sPointerPx / kTexW * 2.0f - 1.0f, 1.0f - sPointerPy / kTexH * 2.0f, r / kTexW * 2.0f, r / kTexH * 2.0f);
    }
}

bool settingsTakeTick() {
    bool t = sTick;
    sTick = false;
    return t;
}

void settingsDraw(const xm::Mat4& viewProj) {
    if (!sReady || sAlpha <= 0.0f) return;
    if (sDirty) {
        drawPanel();
        upload();
        sDirty = false;
    }
    drawOverlayQuad(sTex, viewProj * sModel, sAlpha);
}

}  // namespace vr

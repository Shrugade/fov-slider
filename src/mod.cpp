// FOV Slider: a Dusklight mod that adds field of view settings.
//
// Field of View, 45-120, default 60. It is a MULTIPLIER on the game's own vertical FOV: 60 means
// "exactly what the game does", 90 means 1.5x wider, 45 means 0.75x (zoomed in). Related settings:
// separate optional Wolf Link, per-area, lock-on, aiming, and speed-responsive FOVs; Wide-angle
// softening; True field of view; and for story cutscenes Cutscene field of view (100-125%, 100 = the
// game's own framing) and Cutscene widening limit.
//
// How it works: dCamera_c::Run() does `mFovy = mViewCache.mFovy;` right before it calls
// bumpCheck(). mViewCache.mFovy is the game's own FOV state (the camera engines ease it toward
// their target every frame); mFovy is the copy that gets stored on the camera and rendered. We
// post-hook bumpCheck and scale ONLY mFovy, after collision and event-recovery logic has finished.
// mViewCache.mFovy is never touched, so the game's own easing keeps running exactly as in vanilla.
// A pre-hook on Run() hands the game its own mFovy back at the start of every camera update, so the
// camera engines and the event save/restore code never see a scaled value.
//
// Smooth transitions: the multiplier itself is eased toward its target a little every frame,
// instead of being switched. Excluded contexts target 1 (the game's own FOV); scripted
// event cameras use the configured share of the widening. Shop rooms, scene changes and, by
// default, the start and end of a conversation snap: the game cuts the camera at both ends of a
// conversation, so a slide afterwards shows up as a zoom settling after the cut. The "Ease in and
// out of conversations" option restores the slide.
//
// Menu: the mod has its own tab in the top bar of the Dusklight menu (register_menu_tab). Selecting
// it opens a settings window (window_push) with separate Gameplay, Events, Cutscenes, and Areas tabs.
//
// Build: this file needs the `game` feature. In CMakeLists.txt:
//
//     add_mod(fov_slider
//             FEATURES game
//             SOURCES  src/mod.cpp
//             MOD_JSON mod.json
//     )
//
// The `game` feature supplies the game ABI headers, the force-included global.h (which defines
// DUSK_GAME_DATA), and on Windows the import library the hooks link against. Without it this file
// links on Linux only, and only because Linux tolerates undefined symbols in a shared object.
//
// Where the multiplier goes to 1 (the game's own FOV is used):
//   - SHOP ROOMS, for as long as you are inside them (see below); shops look wrong at higher FOVs,
//   - CONVERSATIONS (and a shop's counter flow, dShopSystem_c::shop_process, 20 frame hold): the
//     talk camera (dCamera_c::talktoCamera) places the camera for its own FOV, so changing the FOV
//     afterwards breaks its framing,
//   - JStudio cutscenes (dDemo_c::getMode() != 0), unless Cutscene field of view is above 100,
//   - events involving Auru, the Golden Wolf, or Hero's Shade,
//   - the title screen.
//
// Where only PART of the widening is kept (the "Widening kept in events" setting, 0-100%,
// default 50; 0 = the game's own FOV, 100 = the full slider value):
//   - scripted event cameras while their camera script runs. Every scene change starts with one for
//     about a second; holding the game's FOV there and then sliding wider was a visible zoom.
//
// The counter flow (shop_process) only counts while the camera is on a conversation (talk or
// one-sided camera). The hook also fires outdoors when pressing A or chasing goats, which used to
// switch the slider off for a moment.
//
// Shop rooms: every shop NPC derives from dShopSystem_c and runs initShopSystem() when it starts.
// We hook that and remember the stage name and room number it lives in. Only interior stages
// (names starting with 'R', e.g. R_SP01, R_SP109, R_SP160) are remembered, so an outdoor stall does
// not switch the slider off for a whole village. While the current stage and room match, the game's
// own camera is left completely alone, from the first frame of entering to the last frame of
// leaving. shop_process also marks the room, in case initShopSystem ran before we looked.

#include "mods/service.hpp"
#include "mods/svc/config.h"
#include "mods/svc/hook.h"
#include "mods/svc/hook.hpp"
#include "mods/svc/log.h"
#include "mods/svc/ui.h"

#include "d/d_camera.h"  // dCamera_c
#include "d/d_com_inf_game.h"  // dComIfGp_event_*, dComIfGp_getStartStageName, room control
#include "d/d_demo.h"  // dDemo_c::getMode
#include "d/d_cam_param.h"  // dCamParam_c: Algorythmn
#include "d/d_shop_system.h"  // dShopSystem_c
#include "d/actor/d_a_horse.h"  // daHorse_c
#include "d/actor/d_a_player.h"  // daPy_getPlayerActorClass, getSpeedF, checkHorseRide
#include "f_op/f_op_actor_mng.h"  // fopAcM_GetProfName, fopAcM_GetRoomNo
#include "m_Do/m_Do_graphic.h"  // mDoGph_gInf_c::getAspect
#include "f_pc/f_pc_name.h"  // fpcNm_NPC_RAFREL_e

#include <cmath>  // std::atan, std::tan, std::tanh
#include <cstdint>
#include <cstdio>  // snprintf
#include <cstring>  // strncmp

DEFINE_MOD();  // once, in exactly one translation unit
IMPORT_SERVICE(LogService, svc_log);
IMPORT_SERVICE(ConfigService, svc_config);
IMPORT_SERVICE(HookService, svc_hook);
IMPORT_SERVICE(UiService, svc_ui);

DEFINE_HOOK(&dCamera_c::bumpCheck, CameraBumpCheck);
DEFINE_HOOK(&dShopSystem_c::shop_process, ShopProcess);
DEFINE_HOOK(&dShopSystem_c::initShopSystem, ShopInit);
DEFINE_HOOK(&dCamera_c::Run, CameraRun);

namespace {

constexpr int64_t kFovMin = 45;
// The top of the slider is 120, not 90: on a 16:9 screen the field of view the game renders is
// vertical, so the horizontal extent shrinks as the aspect narrows. A 2.5:1 window at 90 already
// shows about 137 degrees across; to get that same width on a 16:9 screen needs a vertical FOV of
// about 110. Raising the slider only ever shows more, it never crops the top and bottom.
constexpr int64_t kFovMax = 120;
constexpr int64_t kFovDefault = 60;  // the value that means "the game's own FOV"

// Final safety clamp so a bad value can never produce a degenerate projection.
constexpr float kHardMinFov = 10.0f;
constexpr float kHardMaxFov = 150.0f;

float abs_f(float v) { return v < 0.0f ? -v : v; }

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;

// Edge stretching: the game uses a rectilinear (flat-plane) projection, where a point at angle
// theta off-axis is magnified by roughly 1 / cos^2(theta). That grows very fast past ~80 degrees
// of vertical FOV and is the "stretchy edges" look; it cannot be removed without changing the
// projection itself, but it can be kept from running away:
//   1. The multiplier scales the TANGENT of the half-angle (the size of the image plane), not the
//      angle in degrees. Linear degrees overshoot: 60 x 2.0 = 120 deg, while doubling the plane
//      gives about 98 deg. The slider still feels like "x times wider", with far less stretch.
//   2. Above g_soft_knee the result is compressed smoothly (tanh) toward g_soft_ceil, so the top
//      of the slider flattens out instead of hitting a hard clamp. The player tunes both through
//      the "Wide-angle softening" setting: more softening lowers them, less raises them.
//
// Both numbers now come from the "Wide-angle softening" setting (0-100, default 50), refreshed once
// per camera update by apply_softening(). 0 is nearly off (knee 90, ceiling 120), 50 is the
// original tuning (knee 75, ceiling 100), 100 is strongest (knee 60, ceiling 80).
constexpr int64_t kSoftMin = 0;
constexpr int64_t kSoftMax = 100;
constexpr int64_t kSoftDefault = 50;
float g_soft_knee = 75.0f;   // below this the scaled FOV is used as is
float g_soft_ceil = 100.0f;  // the scaled FOV approaches this and never passes it

void apply_softening(int64_t percent) {
    if (percent < kSoftMin) percent = kSoftMin;
    if (percent > kSoftMax) percent = kSoftMax;
    const float s = static_cast<float>(percent) / 100.0f;
    g_soft_knee = 90.0f - 30.0f * s;
    g_soft_ceil = 120.0f - 40.0f * s;
}

// "True FOV" option: when on, the slider is plain degrees again (60 x 2.0 = 120) with none of the
// tangent scaling or soft cap above, at the cost of heavy stretching at the screen edges. Refreshed
// from the config once per camera update in on_bump_check_pre.
bool g_true_fov = false;

float scale_fovy_tangent(float base_fovy_deg, float scale, bool horizontal = false,
                         float aspect = 1.0f) {
    if (base_fovy_deg <= 1.0f || base_fovy_deg >= 175.0f) {
        return base_fovy_deg;
    }
    if (g_true_fov && !horizontal) {
        float linear = base_fovy_deg * scale;
        if (linear < kHardMinFov) linear = kHardMinFov;
        if (linear > kHardMaxFov) linear = kHardMaxFov;
        return linear;
    }
    if (aspect <= 0.1f || aspect >= 10.0f) {
        aspect = 1.0f;
    }
    const float half_rad = (base_fovy_deg * 0.5f) * kDegToRad;
    float result = std::atan(std::tan(half_rad) * scale) * 2.0f * kRadToDeg;
    // Only compress when widening; zooming in is never stretched.
    if (!g_true_fov && scale > 1.0f) {
        float soft_fov = result;
        if (horizontal) {
            soft_fov =
                std::atan(std::tan((result * 0.5f) * kDegToRad) * aspect) * 2.0f * kRadToDeg;
        }
        if (soft_fov > g_soft_knee) {
            const float range = g_soft_ceil - g_soft_knee;
            soft_fov = g_soft_knee + range * std::tanh((soft_fov - g_soft_knee) / range);
            if (horizontal) {
                result = std::atan(std::tan((soft_fov * 0.5f) * kDegToRad) / aspect) * 2.0f *
                         kRadToDeg;
            } else {
                result = soft_fov;
            }
        }
    }
    if (result < kHardMinFov) result = kHardMinFov;
    if (result > kHardMaxFov) result = kHardMaxFov;
    return result;
}

float fov_scale_for_setting(int64_t setting, float base_fovy, float aspect, bool horizontal) {
    if (!horizontal || base_fovy <= 1.0f || base_fovy >= 175.0f ||
        aspect <= 0.1f || aspect >= 10.0f) {
        return static_cast<float>(setting) / static_cast<float>(kFovDefault);
    }
    const float base_horizontal_tangent =
        std::tan((base_fovy * 0.5f) * kDegToRad) * aspect;
    const float target_horizontal_tangent =
        std::tan((static_cast<float>(setting) * 0.5f) * kDegToRad);
    return target_horizontal_tangent / base_horizontal_tangent;
}

// Cutscene widening limit. Opening a shot sideways can reveal actors the cutscene script parked just
// outside the original frame (a character who is meant to have already walked away is suddenly
// standing there). Wide shots are where that happens, because the game already shows nearly the
// whole set. So a cutscene shot whose own vertical FOV is at or above this limit is left exactly as
// the game framed it. Below the limit the widening fades in over kCutBlendDeg degrees, so a shot
// that zooms across the limit never pops. 100 switches the limit off.
constexpr int64_t kCutLimitMin = 20;
constexpr int64_t kCutLimitMax = 100;
constexpr int64_t kCutLimitDefault = 40;
constexpr float kCutBlendDeg = 5.0f;

// How much of the slider's widening is kept under scripted event cameras, as a whole percent.
// 0 = the game's own FOV there (the old behaviour), 100 = the full slider value. Shops never use it.
constexpr int64_t kKeepMin = 0;
constexpr int64_t kKeepMax = 100;
constexpr int64_t kKeepDefault = 50;

constexpr int64_t kSpeedFovBoostMin = 0;
constexpr int64_t kSpeedFovBoostMax = 30;
constexpr int64_t kSpeedFovBoostDefault = 0;
constexpr float kLinkSpeedForMaxFovBoost = 20.0f;
constexpr float kHorseSpeedForMaxFovBoost = 45.0f;
constexpr int64_t kTransitionSmoothnessMin = 0;
constexpr int64_t kTransitionSmoothnessMax = 95;
constexpr int64_t kTransitionSmoothnessDefault = 70;

// Below this distance from 1.0 the multiplier counts as "off" and nothing is written.
constexpr float kScaleEpsilon = 0.002f;

// Algorythmn() values that must keep the game's own FOV. dCamera_c::Run() calls
// engine_tbl[mCamParam.Algorythmn(style)], so the number IS the index into engine_tbl:
//   0 letCamera, 1 chaseCamera, 2 lockonCamera, 3 talktoCamera, 4 subjectCamera, 5 fixedPosition,
//   6 fixedFrame, 7 towerCamera, 8 rideCamera, 9 manualCamera, 10 eventCamera, 11 hookshotCamera,
//   12 colosseumCamera, 13 observeCamera, 14 magneCamera, 15 railCamera, 16 paraRailCamera,
//   17 oneSideCamera, ...
//
// 17 (oneSideCamera) is what the shop counter and other one-sided conversations actually report -
// the mod's own log shows "camera algorithm 17" at the counter, never 3 - and it writes
// mViewCache.mFovy directly with no easing, so multiplying it flips the FOV every update.
constexpr int kAlgorythmTalk = 3;
constexpr int kAlgorythmOneSide = 17;
constexpr int kAlgorythmLockOn = 2;
constexpr int kAlgorythmSubject = 4;
constexpr uint32_t kPlayerStatusBowAim = 0x200000;
constexpr uint32_t kPlayerStatusHookshotAim = 0x4000;

// True while the camera is on a conversation (talk or one-sided camera, e.g. a shop counter).
bool is_conversation_camera(int algorithm) {
    return algorithm == kAlgorythmTalk || algorithm == kAlgorythmOneSide;
}

// Set once the cutscene scaling (or the decision to leave a shot alone) has been logged for the
// current cutscene, so the log lines do not repeat every update.
bool g_demo_view_logged = false;
bool g_demo_skip_logged = false;

// Cutscene multiplier, set directly by the "Cutscene field of view" setting: 100 = the game's own
// framing (off), 125 = the shot opened by 25%. Stored as a whole percent.
constexpr int64_t kCutScaleMin = 100;
constexpr int64_t kCutScaleMax = 125;
constexpr int64_t kCutScaleDefault = 100;

// Cutscenes: camera_execute() takes the rendered FOV from dDemo_camera_c::mProjFovy when the shot
// enables ENABLE_PROJ_FOVY_e, not from dCamera_c::mFovy, so writing mFovy there does nothing. Scale
// the demo camera's own field instead. Vertical FOV is scaled, which keeps the vertical framing
// (heads stay where they were) and opens the view horizontally; the letterbox is a scissor rectangle
// that widezoom_correction() only rewrites when isWideZoom() is on, so the bars are untouched.
//
// Call only while a cutscene is running (dDemo_c::getMode() != 0). Computes the scaled FOV into
// o_scaled and returns the demo camera to write it to, or nullptr when there is none.
dDemo_camera_c* scale_demo_fovy(float i_scale, float i_base_fovy, float* o_scaled) {
    dDemo_camera_c* demo = dDemo_c::getCamera();
    if (demo == nullptr) {
        return nullptr;
    }
    // No checkEnable(ENABLE_PROJ_FOVY_e) test here on purpose. The game only reads this camera's
    // FOV when the shot sets that flag; when it does not, the cutscene renders fopCamM's leftover
    // instead - and that is exactly the shot that needs fixing.
    //
    // The base is ALWAYS the game's own FOV for this scene - mViewCache.mFovy, which the game
    // maintains and we never write. The demo camera's field is deliberately not read back: we
    // write into it, so using it as the next base turns our own output into the next input, which
    // is how the FOV climbed 26.3 -> 39.4 -> 59.1 -> 88.6 -> 133 -> clamped 150 across successive
    // cutscenes. Nothing we write can become a base this way, whatever the demo camera keeps.
    *o_scaled = scale_fovy_tangent(i_base_fovy, i_scale);
    return demo;
}

// The shop hold is counted in frames, not milliseconds, so this file does not include <chrono>.
// MSVC 14.52 fails to compile <chrono> at all (its tzdb_list instantiates
// forward_list<tzdb>, whose clear() calls std::exchange(head, nullptr) with nullptr
// decaying to int). Counting frames avoids that header entirely, and the hold only has to
// bridge the frame or two where shop_process stops before the shop camera comes down.
constexpr uint32_t kShopHoldFrames = 20;

ConfigVarHandle g_fov = 0;  // int, 45..120, 60 = game default
ConfigVarHandle g_wolf_fov = 0;  // int, 45..120, only used when separate Wolf FOV is enabled
ConfigVarHandle g_separate_wolf_fov = 0;  // bool
ConfigVarHandle g_lockon_fov = 0;  // int, 45..120, only used when enabled
ConfigVarHandle g_lockon_fov_enabled = 0;  // bool
ConfigVarHandle g_aim_fov = 0;  // int, 45..120, only used when enabled
ConfigVarHandle g_aim_fov_enabled = 0;  // bool
ConfigVarHandle g_speed_fov_boost = 0;  // int, 0..30 percent extra at maximum speed
ConfigVarHandle g_horizontal_fov = 0;  // bool, slider values represent horizontal degrees
ConfigVarHandle g_transition_smoothness = 0;  // int, 0..95; 0 = snap, higher = slower
ConfigVarHandle g_cutscene_scale = 0;  // int, 100..125 percent, 100 = game's own cutscene FOV
ConfigVarHandle g_cutscene_limit = 0;  // int, 20..100, shots at or above this FOV are not widened
ConfigVarHandle g_true_fov_var = 0;  // bool, true = slider is literal degrees, no softening
ConfigVarHandle g_softening = 0;  // int, 0..100, 50 = default wide-angle softening
ConfigVarHandle g_ease_talk = 0;  // bool, true = slide the FOV in and out of conversations
ConfigVarHandle g_event_keep = 0;  // int, 0..100 percent of the widening kept under event cameras
bool g_use_wolf_fov = false;
bool g_use_lockon_fov = false;
bool g_use_aim_fov = false;
bool g_use_horizontal_fov = false;
bool g_transition_smoothness_read_failed = false;

struct GameplayFovPreset {
    const char* slug;
    const char* label;
    int64_t default_human_fov;
    int64_t default_wolf_fov;
    int64_t default_lockon_fov;
    int64_t default_aim_fov;
    bool default_separate_wolf;
    bool default_lockon_enabled;
    bool default_aim_enabled;
    ConfigVarHandle human_fov;
    ConfigVarHandle wolf_fov;
    ConfigVarHandle separate_wolf;
    ConfigVarHandle lockon_fov;
    ConfigVarHandle lockon_enabled;
    ConfigVarHandle aim_fov;
    ConfigVarHandle aim_enabled;
};

GameplayFovPreset g_gameplay_fov_presets[] = {
    {"exploration", "Exploration", 80, 80, 80, 80, false, false, false, 0, 0, 0, 0, 0, 0, 0},
    {"combat", "Combat", 65, 65, 75, 65, false, true, false, 0, 0, 0, 0, 0, 0, 0},
    {"aiming", "Aiming", 60, 60, 60, 90, false, false, true, 0, 0, 0, 0, 0, 0, 0},
};
int g_selected_gameplay_preset = 0;

enum class AreaCategory {
    Province,
    Field,
    Dungeon,
    Grotto,
    Cave,
    Other,
};

struct AreaFormFovProfile {
    ConfigVarHandle enabled;
    ConfigVarHandle fov;
    char enabled_label[64];
    char fov_label[64];
};

struct AreaFovProfile {
    const char* id;
    const char* label;
    AreaCategory category;
    AreaFormFovProfile human;
    AreaFormFovProfile wolf;
};

AreaFovProfile g_area_profiles[] = {
    {"ordon", "Ordon Province", AreaCategory::Province},
    {"faron", "Faron Province", AreaCategory::Province},
    {"eldin", "Eldin Province", AreaCategory::Province},
    {"lanayru", "Lanayru Province", AreaCategory::Province},
    {"gerudo", "Gerudo Desert", AreaCategory::Province},
    {"hyrule_field", "Hyrule Field", AreaCategory::Field},
    {"forest_temple", "Forest Temple", AreaCategory::Dungeon},
    {"goron_mines", "Goron Mines", AreaCategory::Dungeon},
    {"lakebed_temple", "Lakebed Temple", AreaCategory::Dungeon},
    {"arbiters_grounds", "Arbiter's Grounds", AreaCategory::Dungeon},
    {"snowpeak_ruins", "Snowpeak Ruins", AreaCategory::Dungeon},
    {"temple_of_time", "Temple of Time", AreaCategory::Dungeon},
    {"city_in_the_sky", "City in the Sky", AreaCategory::Dungeon},
    {"palace_of_twilight", "Palace of Twilight", AreaCategory::Dungeon},
    {"hyrule_castle", "Hyrule Castle", AreaCategory::Dungeon},
    {"grottos", "Grottos", AreaCategory::Grotto},
    {"ice_block_puzzle", "Ice Block Puzzle", AreaCategory::Cave},
    {"cave_of_ordeals", "Cave of Ordeals", AreaCategory::Cave},
    {"kakariko_cave", "Kakariko Gorge Lantern Cave", AreaCategory::Cave},
    {"lake_hylia_cave", "Lake Hylia Lantern Cave", AreaCategory::Cave},
    {"eldin_cave", "Bridge of Eldin Magnet Cave", AreaCategory::Cave},
    {"faron_cave", "Faron Woods Cave", AreaCategory::Cave},
    {"shades_realm", "Shades' Realm", AreaCategory::Other},
    {"other", "Other areas", AreaCategory::Other},
};

AreaFovProfile* g_active_area = nullptr;
int64_t g_active_form_fov = kFovDefault;

// True while the title menu actor is in the stage: the title screen keeps the game's own FOV.
bool g_title_present = false;

// The multiplier currently applied to the game's FOV (1.0 = the game's own).
float g_scale = 1.0f;

// Whether the previous camera update was on a conversation camera, to detect the camera cut.
bool g_was_conversation = false;

// Shop flow (counter / browsing) timing, in camera frames (dCamera_c::mFrameCounter
// advances once per Run(), i.e. once per frame).
uint32_t g_shop_last_seen = 0;
bool g_shop_ever_seen = false;
bool g_shop_view_logged = false;
bool g_talk_view_logged = false;

// Set by the shop_process hook (non-null = it ran since the last camera update) and consumed by the
// next bumpCheck, so the frame stamp comes from dCamera_c::mFrameCounter rather than a wall clock.
// g_last_ignored_shop_npc is the last NPC whose call was ignored (so the log line is not repeated).
// g_camera_algorithm is the camera algorithm seen by the latest bumpCheck.
fopAc_ac_c* g_shop_seen_npc = nullptr;
fopAc_ac_c* g_last_ignored_shop_npc = nullptr;
int g_shop_seen_profile = -1;
int g_camera_algorithm = -1;

// The interior room that a shop NPC lives in.
struct ShopRoom {
    char stage[16];
    int room;
    bool valid;
};
ShopRoom g_shop_room = {{0}, -1, false};

// For the scene-change log line.
char g_last_stage[16] = {0};
int g_last_room = -2;

// Camera state trace: logged whenever it changes, whatever the slider is set to.
int g_trace_algorithm = -99;
int g_trace_mode = -99;
int g_trace_staff = -99;
int g_trace_demo = -99;
bool g_trace_evcam = false;

// Undo-scaling state. After we scale mFovy for rendering, mFovy would otherwise stay scaled until
// the next frame, and the camera engines (which read mFovy while planning a shot, and which save it
// when an event starts) would see our value instead of the game's. We remember what mFovy was before
// scaling and what we wrote, and put the game's value back at the start of the next camera update.
float g_pre_scale_fovy = 0.0f;
float g_scaled_fovy = 0.0f;
dCamera_c* g_scaled_camera = nullptr;
bool g_scale_pending = false;

// True while a shop's flow ran within the last few frames.
bool shop_running(uint32_t now) {
    return g_shop_ever_seen && now - g_shop_last_seen < kShopHoldFrames;
}

// Remember the room a shop NPC is in. Only interior stages are remembered.
void mark_shop_room(ModContext* ctx, fopAc_ac_c* npc) {
    const char* stage = dComIfGp_getStartStageName();
    if (stage == nullptr || stage[0] != 'R') {
        return;
    }
    const int room = npc != nullptr ? static_cast<int>(fopAcM_GetRoomNo(npc))
                                    : static_cast<int>(dComIfGp_roomControl_getStayNo());
    if (g_shop_room.valid && g_shop_room.room == room &&
        strncmp(g_shop_room.stage, stage, sizeof(g_shop_room.stage)) == 0) {
        return;  // already remembered
    }
    snprintf(g_shop_room.stage, sizeof(g_shop_room.stage), "%s", stage);
    g_shop_room.room = room;
    g_shop_room.valid = true;

    char msg[96];
    snprintf(msg, sizeof(msg), "FOV Slider: shop room remembered: %s room %d", stage, room);
    svc_log->info(ctx, msg);
}

// True while the player is in the remembered shop room.
bool in_shop_room() {
    if (!g_shop_room.valid) {
        return false;
    }
    const char* stage = dComIfGp_getStartStageName();
    return stage != nullptr && strncmp(stage, g_shop_room.stage, sizeof(g_shop_room.stage)) == 0 &&
           static_cast<int>(dComIfGp_roomControl_getStayNo()) == g_shop_room.room;
}

// True if the actor is Auru (internal name "Rafrel").
bool is_auru(fopAc_ac_c* actor) {
    return actor != nullptr && fopAcM_GetProfName(actor) == fpcNm_NPC_RAFREL_e;
}

// The Golden Wolf and Hero's Shade are the actors in Wolf Link's howling sessions.
bool is_howling_session_actor(fopAc_ac_c* actor) {
    if (actor == nullptr) {
        return false;
    }
    const int profile = fopAcM_GetProfName(actor);
    return profile == fpcNm_NPC_GWOLF_e || profile == fpcNm_NPC_SHAD_e;
}

// True while an event owns the camera (the same test the game uses to switch to its "Event" type).
bool is_scripted_camera(dCamera_c* cam) {
    return dComIfGp_evmng_cameraPlay() != 0 || cam->chkFlag(0x20000000);
}

// The camera style algorithm, or -1 when no style has been selected yet. mCurrentStyle is null
// until dCamera_c::Run() sets it, and Algorythmn() dereferences it, so it must be checked first.
int camera_algorithm(dCamera_c* cam) {
    if (cam->mCamParam.mCurrentStyle == nullptr) {
        return -1;
    }
    return cam->mCamParam.Algorythmn();
}

AreaFovProfile* find_area_profile(const char* id) {
    if (id == nullptr) {
        return nullptr;
    }
    for (auto& profile : g_area_profiles) {
        if (strcmp(profile.id, id) == 0) {
            return &profile;
        }
    }
    return nullptr;
}

AreaFovProfile* area_for_stage(const char* stage) {
    if (stage == nullptr || stage[0] == '\0') {
        return nullptr;
    }

    struct StageArea {
        const char* stage;
        const char* area;
    };
    static constexpr StageArea kStageAreas[] = {
        {"F_SP00", "ordon"},       {"F_SP103", "ordon"}, {"F_SP104", "ordon"},
        {"R_SP01", "ordon"},
        {"F_SP105", "faron"},      {"F_SP108", "faron"}, {"F_SP117", "faron"},
        {"R_SP108", "faron"},
        {"F_SP102", "eldin"},      {"F_SP109", "eldin"}, {"F_SP110", "eldin"},
        {"F_SP111", "eldin"},      {"F_SP128", "eldin"}, {"R_SP109", "eldin"},
        {"R_SP110", "eldin"},      {"R_SP128", "eldin"}, {"R_SP209", "eldin"},
        {"F_SP112", "lanayru"},    {"F_SP113", "lanayru"}, {"F_SP114", "lanayru"},
        {"F_SP115", "lanayru"},    {"F_SP116", "lanayru"}, {"F_SP122", "lanayru"},
        {"F_SP126", "lanayru"},    {"F_SP127", "lanayru"}, {"R_SP116", "lanayru"},
        {"R_SP127", "lanayru"},    {"R_SP160", "lanayru"}, {"R_SP161", "lanayru"},
        {"F_SP118", "gerudo"},     {"F_SP124", "gerudo"}, {"F_SP125", "gerudo"},
        {"F_SP121", "hyrule_field"}, {"F_SP123", "hyrule_field"},
        {"F_SP200", "shades_realm"},
        {"R_SP107", "hyrule_castle"}, {"R_SP301", "hyrule_castle"},
        {"D_SB00", "ice_block_puzzle"}, {"D_SB01", "cave_of_ordeals"},
        {"D_SB02", "kakariko_cave"}, {"D_SB03", "lake_hylia_cave"},
        {"D_SB04", "eldin_cave"},    {"D_SB05", "grottos"},
        {"D_SB06", "grottos"},       {"D_SB07", "grottos"},
        {"D_SB08", "grottos"},       {"D_SB09", "grottos"},
        {"D_SB10", "faron_cave"},
    };
    for (const auto& entry : kStageAreas) {
        if (strcmp(stage, entry.stage) == 0) {
            return find_area_profile(entry.area);
        }
    }

    if (strncmp(stage, "D_SB05", 6) == 0 || strncmp(stage, "D_SB06", 6) == 0 ||
        strncmp(stage, "D_SB07", 6) == 0 || strncmp(stage, "D_SB08", 6) == 0 ||
        strncmp(stage, "D_SB09", 6) == 0) {
        return find_area_profile("grottos");
    }
    if (strncmp(stage, "D_MN00", 6) == 0 || strncmp(stage, "D_MN05", 6) == 0) {
        return find_area_profile("forest_temple");
    }
    if (strncmp(stage, "D_MN01", 6) == 0) return find_area_profile("lakebed_temple");
    if (strncmp(stage, "D_MN03", 6) == 0 || strncmp(stage, "D_MN11", 6) == 0) {
        return find_area_profile("snowpeak_ruins");
    }
    if (strncmp(stage, "D_MN04", 6) == 0) return find_area_profile("goron_mines");
    if (strncmp(stage, "D_MN10", 6) == 0) return find_area_profile("arbiters_grounds");
    if (strncmp(stage, "D_MN06", 6) == 0) return find_area_profile("temple_of_time");
    if (strncmp(stage, "D_MN07", 6) == 0) return find_area_profile("city_in_the_sky");
    if (strncmp(stage, "D_MN08", 6) == 0) return find_area_profile("palace_of_twilight");
    if (strncmp(stage, "D_MN09", 6) == 0) return find_area_profile("hyrule_castle");
    return find_area_profile("other");
}

void get_area_enabled(ModContext* ctx, void* user_data, UiControlValue* out_value) {
    auto* profile = static_cast<AreaFormFovProfile*>(user_data);
    bool enabled = false;
    if (profile == nullptr || svc_config->get_bool(ctx, profile->enabled, &enabled) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not read area/form FOV toggle");
        return;
    }
    out_value->bool_value = enabled;
}

void set_area_enabled(ModContext* ctx, void* user_data, const UiControlValue* value) {
    auto* profile = static_cast<AreaFormFovProfile*>(user_data);
    if (profile == nullptr) {
        svc_log->warn(ctx, "FOV Slider: could not update area/form FOV toggle");
        return;
    }
    if (svc_config->set_bool(ctx, profile->enabled, value->bool_value) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not update area/form FOV toggle");
    }
}

bool area_fov_disabled(ModContext* ctx, void* user_data) {
    auto* profile = static_cast<AreaFormFovProfile*>(user_data);
    bool enabled = false;
    return profile == nullptr ||
           svc_config->get_bool(ctx, profile->enabled, &enabled) != MOD_OK || !enabled;
}

void get_area_fov(ModContext* ctx, void* user_data, UiControlValue* out_value) {
    auto* profile = static_cast<AreaFormFovProfile*>(user_data);
    int64_t fov = kFovDefault;
    if (profile == nullptr || svc_config->get_int(ctx, profile->fov, &fov) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not read area/form FOV");
        return;
    }
    out_value->int_value = fov;
}

void set_area_fov(ModContext* ctx, void* user_data, const UiControlValue* value) {
    auto* profile = static_cast<AreaFormFovProfile*>(user_data);
    if (profile == nullptr) {
        svc_log->warn(ctx, "FOV Slider: could not save area/form FOV");
        return;
    }
    int64_t fov = value->int_value;
    if (fov < kFovMin) fov = kFovMin;
    if (fov > kFovMax) fov = kFovMax;
    if (svc_config->set_int(ctx, profile->fov, fov) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not save area/form FOV");
    }
}

void get_lockon_fov_enabled(ModContext* ctx, void*, UiControlValue* out_value) {
    bool enabled = false;
    if (svc_config->get_bool(ctx, g_lockon_fov_enabled, &enabled) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not read lock-on FOV setting");
        return;
    }
    g_use_lockon_fov = enabled;
    out_value->bool_value = enabled;
}

void get_aim_fov_enabled(ModContext* ctx, void*, UiControlValue* out_value) {
    bool enabled = false;
    if (svc_config->get_bool(ctx, g_aim_fov_enabled, &enabled) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not read aiming FOV setting");
        return;
    }
    g_use_aim_fov = enabled;
    out_value->bool_value = enabled;
}

void set_aim_fov_enabled(ModContext* ctx, void*, const UiControlValue* value) {
    if (value->bool_value &&
        svc_config->set_int(ctx, g_aim_fov, g_active_form_fov) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not initialize aiming FOV");
        return;
    }
    if (svc_config->set_bool(ctx, g_aim_fov_enabled, value->bool_value) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not update aiming FOV setting");
        return;
    }
    g_use_aim_fov = value->bool_value;
}

bool aim_fov_disabled(ModContext*, void*) {
    return !g_use_aim_fov;
}

constexpr const char* kGameplayPresetOptions[] = {"Custom", "Exploration", "Combat", "Aiming"};

void get_selected_gameplay_preset(ModContext*, void*, UiControlValue* out_value) {
    out_value->int_value = g_selected_gameplay_preset;
}

void set_selected_gameplay_preset(ModContext* ctx, void*, const UiControlValue* value) {
    const int64_t selected = value->int_value;
    if (selected < 0 ||
        selected > static_cast<int64_t>(sizeof(g_gameplay_fov_presets) /
                                        sizeof(g_gameplay_fov_presets[0]))) {
        svc_log->warn(ctx, "FOV Slider: ignored invalid gameplay preset selection");
        return;
    }
    g_selected_gameplay_preset = static_cast<int>(selected);
}

void apply_selected_gameplay_preset(ModContext* ctx, void*) {
    if (g_selected_gameplay_preset < 1 ||
        g_selected_gameplay_preset >
            static_cast<int>(sizeof(g_gameplay_fov_presets) / sizeof(g_gameplay_fov_presets[0]))) {
        return;
    }

    GameplayFovPreset& preset = g_gameplay_fov_presets[g_selected_gameplay_preset - 1];
    int64_t human_fov = kFovDefault;
    int64_t wolf_fov = kFovDefault;
    int64_t lockon_fov = kFovDefault;
    int64_t aim_fov = kFovDefault;
    bool separate_wolf = false;
    bool lockon_enabled = false;
    bool aim_enabled = false;
    if (svc_config->get_int(ctx, preset.human_fov, &human_fov) != MOD_OK ||
        svc_config->get_int(ctx, preset.wolf_fov, &wolf_fov) != MOD_OK ||
        svc_config->get_bool(ctx, preset.separate_wolf, &separate_wolf) != MOD_OK ||
        svc_config->get_int(ctx, preset.lockon_fov, &lockon_fov) != MOD_OK ||
        svc_config->get_bool(ctx, preset.lockon_enabled, &lockon_enabled) != MOD_OK ||
        svc_config->get_int(ctx, preset.aim_fov, &aim_fov) != MOD_OK ||
        svc_config->get_bool(ctx, preset.aim_enabled, &aim_enabled) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not read gameplay preset");
        return;
    }
    if (svc_config->set_int(ctx, g_fov, human_fov) != MOD_OK ||
        svc_config->set_int(ctx, g_wolf_fov, wolf_fov) != MOD_OK ||
        svc_config->set_bool(ctx, g_separate_wolf_fov, separate_wolf) != MOD_OK ||
        svc_config->set_int(ctx, g_lockon_fov, lockon_fov) != MOD_OK ||
        svc_config->set_bool(ctx, g_lockon_fov_enabled, lockon_enabled) != MOD_OK ||
        svc_config->set_int(ctx, g_aim_fov, aim_fov) != MOD_OK ||
        svc_config->set_bool(ctx, g_aim_fov_enabled, aim_enabled) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not apply all gameplay preset settings");
        return;
    }
    g_use_wolf_fov = separate_wolf;
    g_use_lockon_fov = lockon_enabled;
    g_use_aim_fov = aim_enabled;
}

bool gameplay_preset_save_disabled(ModContext*, void*) {
    return g_selected_gameplay_preset == 0;
}

void save_current_gameplay_preset(ModContext* ctx, void*) {
    if (g_selected_gameplay_preset < 1 ||
        g_selected_gameplay_preset >
            static_cast<int>(sizeof(g_gameplay_fov_presets) / sizeof(g_gameplay_fov_presets[0]))) {
        return;
    }

    int64_t human_fov = kFovDefault;
    int64_t wolf_fov = kFovDefault;
    int64_t lockon_fov = kFovDefault;
    int64_t aim_fov = kFovDefault;
    bool separate_wolf = false;
    bool lockon_enabled = false;
    bool aim_enabled = false;
    if (svc_config->get_int(ctx, g_fov, &human_fov) != MOD_OK ||
        svc_config->get_int(ctx, g_wolf_fov, &wolf_fov) != MOD_OK ||
        svc_config->get_bool(ctx, g_separate_wolf_fov, &separate_wolf) != MOD_OK ||
        svc_config->get_int(ctx, g_lockon_fov, &lockon_fov) != MOD_OK ||
        svc_config->get_bool(ctx, g_lockon_fov_enabled, &lockon_enabled) != MOD_OK ||
        svc_config->get_int(ctx, g_aim_fov, &aim_fov) != MOD_OK ||
        svc_config->get_bool(ctx, g_aim_fov_enabled, &aim_enabled) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not read gameplay settings to save preset");
        return;
    }

    GameplayFovPreset& preset = g_gameplay_fov_presets[g_selected_gameplay_preset - 1];
    if (svc_config->set_int(ctx, preset.human_fov, human_fov) != MOD_OK ||
        svc_config->set_int(ctx, preset.wolf_fov, wolf_fov) != MOD_OK ||
        svc_config->set_bool(ctx, preset.separate_wolf, separate_wolf) != MOD_OK ||
        svc_config->set_int(ctx, preset.lockon_fov, lockon_fov) != MOD_OK ||
        svc_config->set_bool(ctx, preset.lockon_enabled, lockon_enabled) != MOD_OK ||
        svc_config->set_int(ctx, preset.aim_fov, aim_fov) != MOD_OK ||
        svc_config->set_bool(ctx, preset.aim_enabled, aim_enabled) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not save all gameplay preset settings");
    }
}

ModResult register_gameplay_preset_setting(ModContext* ctx, GameplayFovPreset& preset,
                                           const char* suffix, ConfigVarType type,
                                           int64_t default_int, bool default_bool,
                                           ConfigVarHandle* handle, ModError* error) {
    char name[64];
    snprintf(name, sizeof(name), "fov_preset_%s_%s", preset.slug, suffix);
    ConfigVarDesc desc = CONFIG_VAR_DESC_INIT;
    desc.name = name;
    desc.type = type;
    desc.default_int = default_int;
    desc.default_bool = default_bool;
    if (svc_config->register_var(ctx, &desc, handle) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register gameplay FOV preset setting");
    }
    return MOD_OK;
}

ModResult register_gameplay_fov_presets(ModContext* ctx, ModError* error) {
    for (GameplayFovPreset& preset : g_gameplay_fov_presets) {
        ModResult result =
            register_gameplay_preset_setting(ctx, preset, "human_fov", CONFIG_VAR_INT,
                                             preset.default_human_fov, false, &preset.human_fov,
                                             error);
        if (result != MOD_OK) return result;
        result = register_gameplay_preset_setting(ctx, preset, "wolf_fov", CONFIG_VAR_INT,
                                                 preset.default_wolf_fov, false, &preset.wolf_fov,
                                                 error);
        if (result != MOD_OK) return result;
        result = register_gameplay_preset_setting(ctx, preset, "separate_wolf", CONFIG_VAR_BOOL, 0,
                                                 preset.default_separate_wolf, &preset.separate_wolf,
                                                 error);
        if (result != MOD_OK) return result;
        result = register_gameplay_preset_setting(ctx, preset, "lockon_fov", CONFIG_VAR_INT,
                                                 preset.default_lockon_fov, false,
                                                 &preset.lockon_fov, error);
        if (result != MOD_OK) return result;
        result = register_gameplay_preset_setting(ctx, preset, "lockon_enabled", CONFIG_VAR_BOOL, 0,
                                                 preset.default_lockon_enabled,
                                                 &preset.lockon_enabled, error);
        if (result != MOD_OK) return result;
        result = register_gameplay_preset_setting(ctx, preset, "aim_fov", CONFIG_VAR_INT,
                                                 preset.default_aim_fov, false, &preset.aim_fov,
                                                 error);
        if (result != MOD_OK) return result;
        result = register_gameplay_preset_setting(ctx, preset, "aim_enabled", CONFIG_VAR_BOOL, 0,
                                                 preset.default_aim_enabled, &preset.aim_enabled,
                                                 error);
        if (result != MOD_OK) return result;
    }
    return MOD_OK;
}

void set_lockon_fov_enabled(ModContext* ctx, void*, const UiControlValue* value) {
    if (value->bool_value) {
        if (svc_config->set_int(ctx, g_lockon_fov, g_active_form_fov) != MOD_OK) {
            svc_log->warn(ctx, "FOV Slider: could not initialize lock-on FOV");
            return;
        }
    }
    if (svc_config->set_bool(ctx, g_lockon_fov_enabled, value->bool_value) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not update lock-on FOV setting");
        return;
    }
    g_use_lockon_fov = value->bool_value;
}

bool lockon_fov_disabled(ModContext*, void*) {
    return !g_use_lockon_fov;
}

void get_separate_wolf_fov(ModContext* ctx, void*, UiControlValue* out_value) {
    bool enabled = false;
    if (svc_config->get_bool(ctx, g_separate_wolf_fov, &enabled) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not read separate Wolf Link FOV setting");
        return;
    }
    g_use_wolf_fov = enabled;
    out_value->bool_value = enabled;
}

void set_separate_wolf_fov(
    ModContext* ctx, void*, const UiControlValue* value) {
    if (value->bool_value) {
        int64_t current_fov = kFovDefault;
        if (svc_config->get_int(ctx, g_fov, &current_fov) != MOD_OK) {
            svc_log->warn(ctx, "FOV Slider: could not read Human Link FOV");
            return;
        }
        if (current_fov < kFovMin) current_fov = kFovMin;
        if (current_fov > kFovMax) current_fov = kFovMax;
        if (svc_config->set_int(ctx, g_wolf_fov, current_fov) != MOD_OK) {
            svc_log->warn(ctx, "FOV Slider: could not initialize separate Wolf Link FOV");
            return;
        }
    }
    if (svc_config->set_bool(ctx, g_separate_wolf_fov, value->bool_value) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not update separate Wolf Link FOV setting");
        return;
    }
    g_use_wolf_fov = value->bool_value;
}

bool wolf_fov_disabled(ModContext*, void*) {
    return !g_use_wolf_fov;
}


// Runs when a shop NPC starts up.
HookAction on_shop_init_pre(ModContext* ctx, void* args, void*, void*) {
    auto* npc = mods::arg<dShopSystem_c*>(args, 0);
    mark_shop_room(ctx, static_cast<fopAc_ac_c*>(npc));
    return HOOK_CONTINUE;
}

// Runs whenever shop_process executes. That is NOT proof of a shop visit: the log shows it firing
// outdoors in Ordon while pressing A or chasing goats. So the call is only noted here; bumpCheck
// decides whether it counts, by checking that the game camera is really on a conversation (talk or
// one-sided camera, which is what a counter reports). Nothing a goat does puts the camera there.
HookAction on_shop_process_pre(ModContext* ctx, void* args, void*, void*) {
    auto* npc = mods::arg<dShopSystem_c*>(args, 0);
    auto* actor = static_cast<fopAc_ac_c*>(npc);
    g_shop_seen_npc = actor;
    g_shop_seen_profile = actor != nullptr ? fopAcM_GetProfName(actor) : -1;
    if (is_conversation_camera(g_camera_algorithm)) {
        mark_shop_room(ctx, actor);  // interior stages only
    }
    return HOOK_CONTINUE;
}

// Runs at the start of every dCamera_c::Run(): hand the game its own FOV back, so nothing in the
// camera engines or the event save/restore code ever sees a value scaled by this mod.
HookAction on_camera_run_pre(ModContext*, void* args, void*, void*) {
    auto* cam = mods::arg<dCamera_c*>(args, 0);
    if (cam != nullptr && g_scale_pending && cam == g_scaled_camera) {
        g_scale_pending = false;
        g_scaled_camera = nullptr;
        // Only undo our write if the value still matches exactly. A tolerance can mistake a
        // legitimate FOV during an event-camera transition for our output.
        if (static_cast<float>(cam->mFovy) == g_scaled_fovy) {
            cam->mFovy = static_cast<f32>(g_pre_scale_fovy);
        }
    }
    return HOOK_CONTINUE;
}

// Runs before dCamera_c::bumpCheck() to determine the multiplier for this frame.
HookAction on_bump_check_pre(ModContext* ctx, void* args, void* /*retval*/, void* /*userdata*/) {
    auto* cam = mods::arg<dCamera_c*>(args, 0);  // arg 0 is `this`
    if (cam == nullptr) {
        return HOOK_CONTINUE;
    }

    // One log line per scene change, so a shop that is not detected can be identified from the log.
    bool scene_changed = false;
    {
        const char* stage = dComIfGp_getStartStageName();
        const int room = static_cast<int>(dComIfGp_roomControl_getStayNo());
        if (stage != nullptr &&
            (room != g_last_room || strncmp(stage, g_last_stage, sizeof(g_last_stage)) != 0)) {
            snprintf(g_last_stage, sizeof(g_last_stage), "%s", stage);
            g_last_room = room;
            scene_changed = true;
            // A shop flow never survives a scene or room change; forget any stamp so it cannot
            // hold the slider off in the next place.
            g_shop_ever_seen = false;
            g_shop_seen_npc = nullptr;
            g_shop_seen_profile = -1;
            g_last_ignored_shop_npc = nullptr;
            char msg[112];
            snprintf(msg, sizeof(msg), "FOV Slider: scene %s room %d (shop room: %s)", stage, room,
                     in_shop_room() ? "yes" : "no");
            svc_log->info(ctx, msg);
        }
    }

    const int algorithm = camera_algorithm(cam);
    const bool scripted = is_scripted_camera(cam);
    const int staff = static_cast<int>(cam->mEventData.mStaffIdx);
    const int demo = static_cast<int>(dDemo_c::getMode());
    g_title_present = (fopAcM_SearchByName(fpcNm_TITLE_e) != nullptr);
    const float game_fovy = static_cast<float>(cam->mViewCache.mFovy);
    const float viewport_aspect = mDoGph_gInf_c::getAspect();

    int64_t setting = kFovDefault;
    svc_config->get_int(ctx, g_fov, &setting);
    if (cam->mIsWolf != 0 && g_use_wolf_fov) {
        int64_t wolf_setting = setting;
        if (svc_config->get_int(ctx, g_wolf_fov, &wolf_setting) == MOD_OK) {
            setting = wolf_setting;
        } else {
            svc_log->warn(ctx, "FOV Slider: could not read Wolf Link FOV; using shared FOV");
        }
    }
    if (setting < kFovMin) setting = kFovMin;
    if (setting > kFovMax) setting = kFovMax;
    g_active_area = area_for_stage(dComIfGp_getStartStageName());
    if (g_active_area != nullptr) {
        AreaFormFovProfile& form = cam->mIsWolf != 0 ? g_active_area->wolf : g_active_area->human;
        bool enabled = false;
        if (svc_config->get_bool(ctx, form.enabled, &enabled) == MOD_OK && enabled) {
            int64_t area_setting = setting;
            if (svc_config->get_int(ctx, form.fov, &area_setting) == MOD_OK) {
                setting = area_setting;
            } else {
                svc_log->warn(ctx, "FOV Slider: could not read area FOV; using form FOV");
            }
        }
    }
    if (setting < kFovMin) setting = kFovMin;
    if (setting > kFovMax) setting = kFovMax;
    g_active_form_fov = setting;

    // Trace: one log line whenever the camera in charge changes, even with the slider at 60.
    {
        const int mode = static_cast<int>(cam->Mode());
        if (algorithm != g_trace_algorithm || mode != g_trace_mode || staff != g_trace_staff ||
            demo != g_trace_demo || scripted != g_trace_evcam) {
            g_trace_algorithm = algorithm;
            g_trace_mode = mode;
            g_trace_staff = staff;
            g_trace_demo = demo;
            g_trace_evcam = scripted;
            char msg[176];
            snprintf(msg, sizeof(msg),
                     "FOV Slider: camera algorithm %d, mode %d, event camera %d (staff %d), "
                     "demo %d, game FOV %.1f, slider %d",
                     algorithm, mode, scripted ? 1 : 0, staff, demo,
                     static_cast<double>(cam->mViewCache.mFovy), static_cast<int>(setting));
            svc_log->info(ctx, msg);
        }
    }

    // What the slider is asking for, before any exclusion releases it.
    if (svc_config->get_bool(ctx, g_horizontal_fov, &g_use_horizontal_fov) != MOD_OK) {
        svc_log->warn(ctx, "FOV Slider: could not read horizontal FOV setting; using current mode");
    }
    const float want =
        fov_scale_for_setting(setting, game_fovy, viewport_aspect, g_use_horizontal_fov);
    float target = want;

    // The cutscene multiplier (100 = off). Read once, used by the cutscene exclusion below and by
    // the cutscene scaling further down.
    int64_t cutscene_pct = kCutScaleDefault;
    svc_config->get_int(ctx, g_cutscene_scale, &cutscene_pct);
    if (cutscene_pct < kCutScaleMin) cutscene_pct = kCutScaleMin;
    if (cutscene_pct > kCutScaleMax) cutscene_pct = kCutScaleMax;
    const bool cutscene_on = cutscene_pct > kCutScaleMin;
    const float cutscene_mult = static_cast<float>(cutscene_pct) / 100.0f;
    svc_config->get_bool(ctx, g_true_fov_var, &g_true_fov);

    // The multiplier used under scripted event cameras: part of the way from the game's own FOV
    // (1.0) to what the slider asks for.
    int64_t keep_pct = kKeepDefault;
    svc_config->get_int(ctx, g_event_keep, &keep_pct);
    if (keep_pct < kKeepMin) keep_pct = kKeepMin;
    if (keep_pct > kKeepMax) keep_pct = kKeepMax;
    const float kept_target = 1.0f + (want - 1.0f) * (static_cast<float>(keep_pct) / 100.0f);
    {
        int64_t softening = kSoftDefault;
        svc_config->get_int(ctx, g_softening, &softening);
        apply_softening(softening);
    }
    bool snap = false;  // true: jump to the target instead of easing
    bool speed_fov_allowed = false;

    // The game cuts the camera when a conversation starts and again when it ends. Snapping the FOV
    // on that same frame hides it under the cut; easing would show as a zoom after the cut.
    bool ease_talk = false;
    svc_config->get_bool(ctx, g_ease_talk, &ease_talk);
    const bool conversation = is_conversation_camera(algorithm);
    const bool conversation_changed = conversation != g_was_conversation;
    g_was_conversation = conversation;

    // The flow's frame stamp is refreshed here, where the camera's frame counter is available.
    const uint32_t frame = cam->mFrameCounter;
    g_camera_algorithm = algorithm;
    if (g_shop_seen_npc != nullptr) {
        fopAc_ac_c* seen_npc = g_shop_seen_npc;
        g_shop_seen_npc = nullptr;
        if (is_conversation_camera(algorithm)) {
            // The camera is on a conversation: this is a real shop counter flow.
            g_shop_ever_seen = true;
            g_shop_last_seen = frame;
            g_last_ignored_shop_npc = nullptr;
        } else if (seen_npc != g_last_ignored_shop_npc) {
            g_last_ignored_shop_npc = seen_npc;
            const char* st = dComIfGp_getStartStageName();
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "FOV Slider: ignored shop_process from actor profile %d in %s (camera %d)",
                     g_shop_seen_profile, st != nullptr ? st : "?", algorithm);
            svc_log->info(ctx, msg);
        }
        g_shop_seen_profile = -1;
    }

    if (in_shop_room() || shop_running(frame)) {
        // Shops always keep the game's own FOV, immediately and for as long as you are in them:
        // they look wrong at higher FOVs. Never part of the "kept widening" below.
        target = 1.0f;
        snap = true;
        if (!g_shop_view_logged) {
            g_shop_view_logged = true;
            char msg[128];
            snprintf(msg, sizeof(msg), "FOV Slider: shop (%s), game FOV %.1f - slider off",
                     in_shop_room() ? "shop room" : "shop flow",
                     static_cast<double>(cam->mViewCache.mFovy));
            svc_log->info(ctx, msg);
        }
    } else {
        if (g_shop_view_logged) {
            g_shop_view_logged = false;
            svc_log->info(ctx, "FOV Slider: left the shop");
        }

        // The title screen is a normal stage behind a 2D menu, with its own camera and demo camera,
        // so the slider would otherwise widen it and the cutscene step would scale its background.
        // The menu is an actor; while it exists the game's own framing is left alone.
        if (g_title_present) {
            target = 1.0f;
            snap = true;
        } else if (is_conversation_camera(algorithm)) {
            // Conversations: the talk camera frames the speakers for its own FOV.
            target = 1.0f;
            if (!g_talk_view_logged) {
                g_talk_view_logged = true;
                char msg[112];
                snprintf(msg, sizeof(msg),
                         "FOV Slider: talk camera (algorithm %d), game FOV %.1f - easing to game FOV",
                         algorithm, static_cast<double>(cam->mViewCache.mFovy));
                svc_log->info(ctx, msg);
            }
        } else {
            g_talk_view_logged = false;

            if (demo != 0) {
                // Scripted story cutscenes (JStudio demos): 0 when none is active.
                // The main slider never applies to cutscenes; they have their own setting. When
                // that is 100 (off) the game's own framing is left alone, released at once so a
                // cutscene never inherits a widened value from the frame before it.
                if (!cutscene_on) {
                    target = 1.0f;
                    snap = true;
                }
            } else if (dComIfGp_event_runCheck() &&
                       (is_auru(dComIfGp_event_getPt1()) ||
                        is_auru(dComIfGp_event_getPt2()) ||
                        is_auru(dComIfGp_event_getTalkPartner()) ||
                        is_auru(dComIfGp_event_getItemPartner()) ||
                        is_howling_session_actor(dComIfGp_event_getPt1()) ||
                        is_howling_session_actor(dComIfGp_event_getPt2()) ||
                        is_howling_session_actor(dComIfGp_event_getTalkPartner()) ||
                        is_howling_session_actor(dComIfGp_event_getItemPartner()))) {
                // Auru's events and the Golden Wolf/Hero's Shade howling sessions.
                target = 1.0f;
            } else if (scripted && staff >= 0) {
                // Scripted event cameras, only while their camera script is running (this includes
                // the entry camera at the start of every scene). Only part of the widening is
                // kept, so the FOV does not sit at the game's value and then slide wider.
                target = kept_target;
            } else {
                const bool aiming_camera =
                    algorithm == kAlgorythmSubject &&
                    (dComIfGp_checkPlayerStatus0(0, kPlayerStatusBowAim) != 0 ||
                     dComIfGp_checkPlayerStatus0(0, kPlayerStatusHookshotAim) != 0);
                if (aiming_camera && g_use_aim_fov) {
                    int64_t aim_setting = kFovDefault;
                    if (svc_config->get_int(ctx, g_aim_fov, &aim_setting) == MOD_OK) {
                        if (aim_setting < kFovMin) aim_setting = kFovMin;
                        if (aim_setting > kFovMax) aim_setting = kFovMax;
                        target = fov_scale_for_setting(aim_setting, game_fovy, viewport_aspect,
                                                       g_use_horizontal_fov);
                    } else {
                        svc_log->warn(ctx, "FOV Slider: could not read aiming FOV; using form FOV");
                    }
                } else {
                    speed_fov_allowed = true;
                }
                if (!aiming_camera && algorithm == kAlgorythmLockOn && g_use_lockon_fov) {
                    int64_t lockon_setting = kFovDefault;
                    if (svc_config->get_int(ctx, g_lockon_fov, &lockon_setting) == MOD_OK) {
                        if (lockon_setting < kFovMin) lockon_setting = kFovMin;
                        if (lockon_setting > kFovMax) lockon_setting = kFovMax;
                        target = fov_scale_for_setting(lockon_setting, game_fovy, viewport_aspect,
                                                       g_use_horizontal_fov);
                    } else {
                        svc_log->warn(ctx, "FOV Slider: could not read lock-on FOV; using form FOV");
                    }
                }
            }
        }
    }

    if (speed_fov_allowed) {
        int64_t boost_pct = kSpeedFovBoostDefault;
        if (svc_config->get_int(ctx, g_speed_fov_boost, &boost_pct) == MOD_OK) {
            if (boost_pct < kSpeedFovBoostMin) boost_pct = kSpeedFovBoostMin;
            if (boost_pct > kSpeedFovBoostMax) boost_pct = kSpeedFovBoostMax;
            if (boost_pct > 0) {
                float speed = 0.0f;
                float max_speed = kLinkSpeedForMaxFovBoost;
                daPy_py_c* player = daPy_getPlayerActorClass();
                if (player != nullptr) {
                    speed = abs_f(player->getSpeedF());
                    if (player->checkHorseRide()) {
                        daHorse_c* horse = dComIfGp_getHorseActor();
                        if (horse != nullptr) {
                            speed = abs_f(fopAcM_GetSpeedF(horse));
                            max_speed = kHorseSpeedForMaxFovBoost;
                        }
                    }
                }
                const float speed_ratio =
                    speed >= max_speed ? 1.0f : speed / max_speed;
                target *= 1.0f + static_cast<float>(boost_pct) / 100.0f * speed_ratio;
            }
        } else {
            svc_log->warn(ctx, "FOV Slider: could not read speed-based FOV boost; leaving it off");
        }
    }

    // A new scene starts from where the game wants it, with no visible slide.
    if (scene_changed || (conversation_changed && !ease_talk)) {
        snap = true;
    }

    if (snap) {
        g_scale = target;
    } else {
        int64_t smoothness = kTransitionSmoothnessDefault;
        if (svc_config->get_int(ctx, g_transition_smoothness, &smoothness) != MOD_OK) {
            if (!g_transition_smoothness_read_failed) {
                svc_log->warn(
                    ctx, "FOV Slider: could not read transition smoothness; using default");
                g_transition_smoothness_read_failed = true;
            }
            smoothness = kTransitionSmoothnessDefault;
        } else {
            g_transition_smoothness_read_failed = false;
        }
        if (smoothness < kTransitionSmoothnessMin) smoothness = kTransitionSmoothnessMin;
        if (smoothness > kTransitionSmoothnessMax) smoothness = kTransitionSmoothnessMax;
        const float ease = 1.0f - static_cast<float>(smoothness) / 100.0f;
        g_scale += (target - g_scale) * ease;
        if (abs_f(target - g_scale) < kScaleEpsilon) {
            g_scale = target;
        }
    }

    // Cutscenes render from the demo camera's own FOV, not from mFovy, so scale that here - before
    // the early return below, and whether or not the slider is otherwise excluded. Only when
    // Cutscene field of view is above 100; 100 is the game's own framing, untouched.
    //
    // The multiplier is `cutscene_mult`, not `g_scale`: the demo branch above may have snapped
    // g_scale to 1.0 to keep the widened value out of fopCamM, so it would scale nothing here.
    if (demo != 0 && cutscene_on && !g_title_present) {
        // Cutscenes render from the demo camera's own FOV: camera_execute() takes fovy from
        // demoCamera->getFovy() and never looks at mFovy while a demo exists. So the scaled value
        // has to be written into the demo camera - writing mFovy here changes nothing on screen.
        //
        // The base is still mViewCache.mFovy, the game's own value for this frame. It is never read
        // back out of the demo camera, so the value written cannot become the next base (that is
        // what climbed 26.3 -> 39.4 -> 59.1 -> 88.6 -> 133 -> clamped 150 across cutscenes).
        const float base_fovy = static_cast<float>(cam->mViewCache.mFovy);
        // The cutscene setting's multiplier, faded out as the shot's own FOV approaches the
        // cutscene widening limit (see kCutLimitDefault).
        int64_t limit = kCutLimitDefault;
        svc_config->get_int(ctx, g_cutscene_limit, &limit);
        if (limit < kCutLimitMin) limit = kCutLimitMin;
        if (limit > kCutLimitMax) limit = kCutLimitMax;
        float fade = 1.0f;
        if (limit < kCutLimitMax) {
            fade = (static_cast<float>(limit) - base_fovy) / kCutBlendDeg;
            if (fade < 0.0f) fade = 0.0f;
            if (fade > 1.0f) fade = 1.0f;
        }
        const float step = 1.0f + (cutscene_mult - 1.0f) * fade;
        g_scale = step;
        float cutscene_fovy = 0.0f;
        if (abs_f(step - 1.0f) < kScaleEpsilon) {
            // This shot is too wide to open further: leave it exactly as the game framed it.
            g_scale = 1.0f;
            if (!g_demo_skip_logged) {
                g_demo_skip_logged = true;
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "FOV Slider: cutscene shot at FOV %.1f is at/above the limit %d - left alone",
                         static_cast<double>(base_fovy), static_cast<int>(limit));
                svc_log->info(ctx, msg);
            }
        } else if (dDemo_camera_c* demo_cam = scale_demo_fovy(step, base_fovy, &cutscene_fovy)) {
            g_demo_skip_logged = false;
            demo_cam->JSGSetProjectionFovy(cutscene_fovy);
            if (!g_demo_view_logged) {
                g_demo_view_logged = true;
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "FOV Slider: cutscene FOV %.1f, x%.3f (setting x%.2f) -> %.1f",
                         static_cast<double>(base_fovy), static_cast<double>(step),
                         static_cast<double>(cutscene_mult), static_cast<double>(cutscene_fovy));
                svc_log->info(ctx, msg);
            }
        }
    } else {
        // Off, or no cutscene. Nothing is written to the demo camera, so the script's framing
        // stands; the flags only re-arm the log lines for the next cutscene.
        g_demo_view_logged = false;
        g_demo_skip_logged = false;
    }

    return HOOK_CONTINUE;
}

// Runs after bumpCheck() has finished event recovery and camera collision adjustments.
void on_bump_check_post(ModContext*, void* args, void*, void*) {
    auto* cam = mods::arg<dCamera_c*>(args, 0);
    if (cam == nullptr || abs_f(g_scale - 1.0f) < kScaleEpsilon) {
        return;
    }

    // Scale the camera's final FOV, after bumpCheck may have restored or interpolated it.
    const float base_fovy = static_cast<float>(cam->mFovy);
    const float scaled =
        scale_fovy_tangent(base_fovy, g_scale, g_use_horizontal_fov, mDoGph_gInf_c::getAspect());
    g_pre_scale_fovy = base_fovy;
    g_scaled_fovy = scaled;
    g_scaled_camera = cam;
    g_scale_pending = true;
    cam->mFovy = static_cast<f32>(scaled);
}

enum class SettingsTab {
    Gameplay,
    Events,
    Cutscenes,
    Areas,
};

SettingsTab g_settings_tab_ids[] = {
    SettingsTab::Gameplay,
    SettingsTab::Events,
    SettingsTab::Cutscenes,
    SettingsTab::Areas,
};

void on_menu_tab_selected(ModContext* ctx, void* user_data);

ModResult build_panel(ModContext*, UiElementHandle panel, void* user_data, ModError*) {
    const auto tab = user_data != nullptr ? *static_cast<SettingsTab*>(user_data)
                                          : SettingsTab::Gameplay;
    ModResult result = MOD_OK;
    if (tab == SettingsTab::Gameplay) {
        result = svc_ui->pane_add_section(mod_ctx, panel, "Field of View");
        if (result != MOD_OK) {
            return result;
        }

        result = svc_ui->pane_add_section(mod_ctx, panel, "Quick gameplay presets");
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc gameplay_preset = UI_CONTROL_DESC_INIT;
        gameplay_preset.kind = UI_CONTROL_SELECT;
        gameplay_preset.label = "Select gameplay preset";
        gameplay_preset.help_rml =
            "Choose a saved preset, then apply it or save current gameplay settings to it. Presets "
            "cover Human/Wolf, lock-on, and aiming FOV. Area, event, and cutscene settings are "
            "left unchanged.";
        gameplay_preset.binding = UI_BINDING_CALLBACKS;
        gameplay_preset.get = get_selected_gameplay_preset;
        gameplay_preset.set = set_selected_gameplay_preset;
        gameplay_preset.options = kGameplayPresetOptions;
        gameplay_preset.option_count =
            sizeof(kGameplayPresetOptions) / sizeof(kGameplayPresetOptions[0]);
        result = svc_ui->pane_add_control(mod_ctx, panel, &gameplay_preset, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc apply_preset = UI_CONTROL_DESC_INIT;
        apply_preset.kind = UI_CONTROL_BUTTON;
        apply_preset.label = "Apply selected gameplay preset";
        apply_preset.help_rml = "Applies the selected preset's saved gameplay settings.";
        apply_preset.on_pressed = apply_selected_gameplay_preset;
        apply_preset.is_disabled = gameplay_preset_save_disabled;
        result = svc_ui->pane_add_control(mod_ctx, panel, &apply_preset, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc save_preset = UI_CONTROL_DESC_INIT;
        save_preset.kind = UI_CONTROL_BUTTON;
        save_preset.label = "Save current gameplay settings to preset";
        save_preset.help_rml =
            "Overwrites the selected preset with current Human/Wolf, lock-on, and aiming settings.";
        save_preset.on_pressed = save_current_gameplay_preset;
        save_preset.is_disabled = gameplay_preset_save_disabled;
        result = svc_ui->pane_add_control(mod_ctx, panel, &save_preset, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc horizontal_fov = UI_CONTROL_DESC_INIT;
        horizontal_fov.kind = UI_CONTROL_TOGGLE;
        horizontal_fov.label = "Interpret FOV values horizontally";
        horizontal_fov.help_rml =
            "Off by default. When on, FOV values are horizontal degrees and are converted for the "
            "current aspect ratio. Applies to gameplay, lock-on, aiming, and area profiles; not "
            "cutscene settings. True field of view disables wide-angle softening.";
        horizontal_fov.binding = UI_BINDING_CONFIG_VAR;
        horizontal_fov.config_var = g_horizontal_fov;
        result = svc_ui->pane_add_control(mod_ctx, panel, &horizontal_fov, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc transition_smoothness = UI_CONTROL_DESC_INIT;
        transition_smoothness.kind = UI_CONTROL_NUMBER;
        transition_smoothness.label = "FOV transition smoothness";
        transition_smoothness.help_rml =
            "0 to 95, default 70. Zero changes FOV instantly; higher values make transitions "
            "slower and smoother.";
        transition_smoothness.binding = UI_BINDING_CONFIG_VAR;
        transition_smoothness.config_var = g_transition_smoothness;
        transition_smoothness.min = kTransitionSmoothnessMin;
        transition_smoothness.max = kTransitionSmoothnessMax;
        transition_smoothness.step = 5;
        transition_smoothness.suffix = "%";
        result = svc_ui->pane_add_control(mod_ctx, panel, &transition_smoothness, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc fov = UI_CONTROL_DESC_INIT;
        fov.kind = UI_CONTROL_NUMBER;
        fov.label = "Human Link field of view";
        fov.help_rml =
            "45 to 120. This is the Human Link field of view and the default for Wolf Link. When "
            "horizontal FOV is off, 60 means the game's own field of view; when on, values are "
            "horizontal degrees. Lower zooms in, higher zooms out, "
            "scaled from whatever the game uses in each room. The widest settings are softened "
            "to limit stretching at the screen edges. Shops and conversations use the game's view.";
        fov.binding = UI_BINDING_CONFIG_VAR;
        fov.config_var = g_fov;
        fov.min = kFovMin;
        fov.max = kFovMax;
        fov.step = 1;
        fov.suffix = "\xC2\xB0";  // degree sign (UTF-8)
        result = svc_ui->pane_add_control(mod_ctx, panel, &fov, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc separate_wolf_fov = UI_CONTROL_DESC_INIT;
        separate_wolf_fov.kind = UI_CONTROL_TOGGLE;
        separate_wolf_fov.label = "Use separate Wolf Link field of view";
        separate_wolf_fov.help_rml =
            "Off by default. Wolf Link uses the Human Link setting until enabled. Enabling this "
            "copies the current Human Link setting, which you can then adjust independently.";
        separate_wolf_fov.binding = UI_BINDING_CALLBACKS;
        separate_wolf_fov.get = get_separate_wolf_fov;
        separate_wolf_fov.set = set_separate_wolf_fov;
        result = svc_ui->pane_add_control(mod_ctx, panel, &separate_wolf_fov, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc wolf_fov = UI_CONTROL_DESC_INIT;
        wolf_fov.kind = UI_CONTROL_NUMBER;
        wolf_fov.label = "Wolf Link field of view";
        wolf_fov.help_rml =
            "45 to 120. Used while playing as Wolf Link when the separate setting is enabled.";
        wolf_fov.binding = UI_BINDING_CONFIG_VAR;
        wolf_fov.config_var = g_wolf_fov;
        wolf_fov.is_disabled = wolf_fov_disabled;
        wolf_fov.min = kFovMin;
        wolf_fov.max = kFovMax;
        wolf_fov.step = 1;
        wolf_fov.suffix = "\xC2\xB0";
        result = svc_ui->pane_add_control(mod_ctx, panel, &wolf_fov, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc lockon_enabled = UI_CONTROL_DESC_INIT;
        lockon_enabled.kind = UI_CONTROL_TOGGLE;
        lockon_enabled.label = "Use separate lock-on field of view";
        lockon_enabled.help_rml =
            "Off by default. Lock-on uses the current form and area's FOV unless this is enabled. "
            "Enabling copies the current gameplay FOV so you can tune combat framing independently.";
        lockon_enabled.binding = UI_BINDING_CALLBACKS;
        lockon_enabled.get = get_lockon_fov_enabled;
        lockon_enabled.set = set_lockon_fov_enabled;
        result = svc_ui->pane_add_control(mod_ctx, panel, &lockon_enabled, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc lockon_fov = UI_CONTROL_DESC_INIT;
        lockon_fov.kind = UI_CONTROL_NUMBER;
        lockon_fov.label = "Lock-on field of view";
        lockon_fov.help_rml =
            "45 to 120. Used while the game's lock-on camera is active when the separate lock-on "
            "setting is enabled.";
        lockon_fov.binding = UI_BINDING_CONFIG_VAR;
        lockon_fov.config_var = g_lockon_fov;
        lockon_fov.is_disabled = lockon_fov_disabled;
        lockon_fov.min = kFovMin;
        lockon_fov.max = kFovMax;
        lockon_fov.step = 1;
        lockon_fov.suffix = "\xC2\xB0";
        result = svc_ui->pane_add_control(mod_ctx, panel, &lockon_fov, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc aim_fov_enabled = UI_CONTROL_DESC_INIT;
        aim_fov_enabled.kind = UI_CONTROL_TOGGLE;
        aim_fov_enabled.label = "Use separate aiming field of view";
        aim_fov_enabled.help_rml =
            "Off by default. Bow and hookshot aiming use the current form and area's FOV unless "
            "enabled. Enabling copies the current gameplay FOV so you can tune aiming separately.";
        aim_fov_enabled.binding = UI_BINDING_CALLBACKS;
        aim_fov_enabled.get = get_aim_fov_enabled;
        aim_fov_enabled.set = set_aim_fov_enabled;
        result = svc_ui->pane_add_control(mod_ctx, panel, &aim_fov_enabled, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc aim_fov = UI_CONTROL_DESC_INIT;
        aim_fov.kind = UI_CONTROL_NUMBER;
        aim_fov.label = "Aiming field of view";
        aim_fov.help_rml =
            "45 to 120. Used while the bow or hookshot aiming camera is active when the separate "
            "aiming setting is enabled.";
        aim_fov.binding = UI_BINDING_CONFIG_VAR;
        aim_fov.config_var = g_aim_fov;
        aim_fov.is_disabled = aim_fov_disabled;
        aim_fov.min = kFovMin;
        aim_fov.max = kFovMax;
        aim_fov.step = 1;
        aim_fov.suffix = "\xC2\xB0";
        result = svc_ui->pane_add_control(mod_ctx, panel, &aim_fov, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc speed_fov_boost = UI_CONTROL_DESC_INIT;
        speed_fov_boost.kind = UI_CONTROL_NUMBER;
        speed_fov_boost.label = "Maximum speed-based FOV boost";
        speed_fov_boost.help_rml =
            "0 to 30%, default 0 (off). Smoothly widens the gameplay and lock-on view as Link moves "
            "faster, reaching the selected boost at full speed. Does not affect shops, conversations, "
            "howling sessions, or scripted cutscenes.";
        speed_fov_boost.binding = UI_BINDING_CONFIG_VAR;
        speed_fov_boost.config_var = g_speed_fov_boost;
        speed_fov_boost.min = kSpeedFovBoostMin;
        speed_fov_boost.max = kSpeedFovBoostMax;
        speed_fov_boost.step = 1;
        speed_fov_boost.suffix = "%";
        result = svc_ui->pane_add_control(mod_ctx, panel, &speed_fov_boost, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc soft = UI_CONTROL_DESC_INIT;
        soft.kind = UI_CONTROL_NUMBER;
        soft.label = "Wide-angle softening";
        soft.help_rml =
            "0 to 100, default 50. How much the widest views are held back to limit stretching at "
            "the screen edges. Higher keeps the edges calmer but caps how wide the view can get; "
            "0 is almost no softening. Has no effect while True field of view is on.";
        soft.binding = UI_BINDING_CONFIG_VAR;
        soft.config_var = g_softening;
        soft.min = kSoftMin;
        soft.max = kSoftMax;
        soft.step = 5;
        result = svc_ui->pane_add_control(mod_ctx, panel, &soft, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc true_fov = UI_CONTROL_DESC_INIT;
        true_fov.kind = UI_CONTROL_TOGGLE;
        true_fov.label = "True field of view";
        true_fov.help_rml =
            "Off by default. When on, the slider is literal degrees: 120 gives a 120 degree "
            "vertical view when the game's own is 60. Nothing is softened, so the edges of the "
            "screen stretch heavily at high values. Off keeps the wide end gentler.";
        true_fov.binding = UI_BINDING_CONFIG_VAR;
        true_fov.config_var = g_true_fov_var;
        result = svc_ui->pane_add_control(mod_ctx, panel, &true_fov, nullptr);
        if (result != MOD_OK) {
            return result;
        }
    }

    if (tab == SettingsTab::Events) {
        result = svc_ui->pane_add_section(mod_ctx, panel, "Events and conversations");
        if (result != MOD_OK) {
            return result;
        }
        UiControlDesc keep = UI_CONTROL_DESC_INIT;
        keep.kind = UI_CONTROL_NUMBER;
        keep.label = "Widening kept in events";
        keep.help_rml =
            "0 to 100 percent, default 50. Scripted event cameras (including the short one at the "
            "start of every area) keep this share of your field of view widening. 0 uses the game's "
            "own field of view there and slides wider afterwards; 100 keeps the full setting, which "
            "is smoothest but can show more than a scripted shot intended. Shops and conversations "
            "always use the game's own view. Auru's events and Golden Wolf/Hero's Shade howling sessions "
            "also use the game's view.";
        keep.binding = UI_BINDING_CONFIG_VAR;
        keep.config_var = g_event_keep;
        keep.min = kKeepMin;
        keep.max = kKeepMax;
        keep.step = 5;
        keep.suffix = "%";
        result = svc_ui->pane_add_control(mod_ctx, panel, &keep, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc ease_talk = UI_CONTROL_DESC_INIT;
        ease_talk.kind = UI_CONTROL_TOGGLE;
        ease_talk.label = "Ease in and out of conversations";
        ease_talk.help_rml =
            "Off by default. The game cuts the camera when a conversation starts and ends, and the "
            "field of view snaps to the game's own at the same moment so the cut stays clean. When on, "
            "the field of view slides instead, which can look like a zoom settling after the cut.";
        ease_talk.binding = UI_BINDING_CONFIG_VAR;
        ease_talk.config_var = g_ease_talk;
        result = svc_ui->pane_add_control(mod_ctx, panel, &ease_talk, nullptr);
        if (result != MOD_OK) {
            return result;
        }
    }

    if (tab == SettingsTab::Cutscenes) {
        result = svc_ui->pane_add_section(mod_ctx, panel, "Cutscenes");
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc cutscene = UI_CONTROL_DESC_INIT;
        cutscene.kind = UI_CONTROL_NUMBER;
        cutscene.label = "Cutscene field of view";
        cutscene.help_rml =
            "100 to 125 percent, default 100. How much wider story cutscenes are shown: 100 leaves "
            "every cutscene exactly as the game framed it, 105 opens each shot by 5 percent, 125 by "
            "25 percent. Cutscenes render from their own camera, so this scales that camera's "
            "vertical field of view: the vertical framing is kept and the extra view opens sideways "
            "inside the same letterbox. Independent of the Field of View setting above.";
        cutscene.binding = UI_BINDING_CONFIG_VAR;
        cutscene.config_var = g_cutscene_scale;
        cutscene.min = kCutScaleMin;
        cutscene.max = kCutScaleMax;
        cutscene.step = 1;
        cutscene.suffix = "%";
        result = svc_ui->pane_add_control(mod_ctx, panel, &cutscene, nullptr);
        if (result != MOD_OK) {
            return result;
        }

        UiControlDesc cut_limit = UI_CONTROL_DESC_INIT;
        cut_limit.kind = UI_CONTROL_NUMBER;
        cut_limit.label = "Cutscene widening limit";
        cut_limit.help_rml =
            "20 to 100, default 40. Cutscene shots whose own field of view is at or above this are "
            "left exactly as the game framed them, because widening a wide shot can reveal characters "
            "the cutscene placed just off screen. Lower it if you still see things that should not be "
            "there; 100 turns the limit off. Only used when Cutscene field of view is above 100.";
        cut_limit.binding = UI_BINDING_CONFIG_VAR;
        cut_limit.config_var = g_cutscene_limit;
        cut_limit.min = kCutLimitMin;
        cut_limit.max = kCutLimitMax;
        cut_limit.step = 1;
        cut_limit.suffix = "\xC2\xB0";  // degree sign (UTF-8)
        result = svc_ui->pane_add_control(mod_ctx, panel, &cut_limit, nullptr);
        if (result != MOD_OK) {
            return result;
        }
    }

    if (tab == SettingsTab::Areas) {
        result = svc_ui->pane_add_section(
            mod_ctx, panel, "Area-specific field of view");
        if (result != MOD_OK) {
            return result;
        }
        static constexpr AreaCategory kCategories[] = {
            AreaCategory::Province,
            AreaCategory::Field,
            AreaCategory::Dungeon,
            AreaCategory::Grotto,
            AreaCategory::Cave,
            AreaCategory::Other,
        };
        static constexpr const char* kCategoryLabels[] = {
            "Provinces",
            "Hyrule Field",
            "Dungeons",
            "Grottos",
            "Caves",
            "Other areas",
        };
        for (size_t category_index = 0;
             category_index < sizeof(kCategories) / sizeof(kCategories[0]); ++category_index) {
            bool has_areas = false;
            for (const auto& profile : g_area_profiles) {
                if (profile.category == kCategories[category_index]) {
                    has_areas = true;
                    break;
                }
            }
            if (!has_areas) {
                continue;
            }
            result = svc_ui->pane_add_section(
                mod_ctx, panel, kCategoryLabels[category_index]);
            if (result != MOD_OK) {
                return result;
            }
            for (auto& profile : g_area_profiles) {
                if (profile.category != kCategories[category_index]) {
                    continue;
                }
                AreaFormFovProfile* forms[] = {&profile.human, &profile.wolf};
                for (AreaFormFovProfile* form : forms) {
                    UiControlDesc enabled = UI_CONTROL_DESC_INIT;
                    enabled.kind = UI_CONTROL_TOGGLE;
                    enabled.label = form->enabled_label;
                    enabled.help_rml =
                        "Off by default. When enabled, this area's FOV overrides the matching "
                        "global Human Link or Wolf Link setting.";
                    enabled.binding = UI_BINDING_CALLBACKS;
                    enabled.get = get_area_enabled;
                    enabled.set = set_area_enabled;
                    enabled.user_data = form;
                    result = svc_ui->pane_add_control(mod_ctx, panel, &enabled, nullptr);
                    if (result != MOD_OK) {
                        return result;
                    }

                    UiControlDesc fov = UI_CONTROL_DESC_INIT;
                    fov.kind = UI_CONTROL_NUMBER;
                    fov.label = form->fov_label;
                    fov.help_rml =
                        "45 to 120. Applies only to this Link form when this area's toggle is "
                        "enabled. Grottos share one profile per form.";
                    fov.binding = UI_BINDING_CALLBACKS;
                    fov.get = get_area_fov;
                    fov.set = set_area_fov;
                    fov.is_disabled = area_fov_disabled;
                    fov.user_data = form;
                    fov.min = kFovMin;
                    fov.max = kFovMax;
                    fov.step = 1;
                    fov.suffix = "\xC2\xB0";
                    result = svc_ui->pane_add_control(mod_ctx, panel, &fov, nullptr);
                    if (result != MOD_OK) {
                        return result;
                    }
                }
            }
        }
    }

    return MOD_OK;
}

// ---- Tabbed settings window ----------------------------------------------------------------------

UiMenuTabHandle g_menu_tab = 0;
UiWindowHandle g_window = 0;
bool g_window_open = false;

void on_window_closed(ModContext*, UiWindowHandle, void*) {
    g_window_open = false;
    g_window = 0;
}

// UiTabBuildFn: the first UiElementHandle is the pane to add controls to.
ModResult build_window_tab(ModContext* ctx, UiWindowHandle, UiElementHandle pane, UiElementHandle,
                           void* user_data, ModError* error) {
    return build_panel(ctx, pane, user_data, error);
}

ModResult build_mods_panel(ModContext*, UiElementHandle panel, void*, ModError*) {
    ModResult result = svc_ui->pane_add_section(mod_ctx, panel, "Field of View");
    if (result != MOD_OK) {
        return result;
    }
    UiControlDesc open = UI_CONTROL_DESC_INIT;
    open.kind = UI_CONTROL_BUTTON;
    open.label = "Open FOV settings";
    open.on_pressed = on_menu_tab_selected;
    return svc_ui->pane_add_control(mod_ctx, panel, &open, nullptr);
}

// UiPressedFn: runs when the menu-bar tab is selected.
void on_menu_tab_selected(ModContext* ctx, void*) {
    if (g_window_open) {
        return;  // already showing
    }
    static UiTabDesc tabs[4];
    static constexpr const char* kTabTitles[] = {
        "Gameplay",
        "Events",
        "Cutscenes",
        "Areas",
    };
    for (size_t i = 0; i < sizeof(tabs) / sizeof(tabs[0]); ++i) {
        tabs[i] = UiTabDesc{};
        tabs[i].struct_size = sizeof(UiTabDesc);
        tabs[i].title = kTabTitles[i];
        tabs[i].build = build_window_tab;
        tabs[i].user_data = &g_settings_tab_ids[i];
    }

    static UiWindowDesc win;
    win = UiWindowDesc{};
    win.struct_size = sizeof(UiWindowDesc);
    win.tabs = tabs;
    win.tab_count = sizeof(tabs) / sizeof(tabs[0]);
    win.on_closed = on_window_closed;

    UiWindowHandle handle = 0;
    if (svc_ui->window_push(ctx, &win, &handle) == MOD_OK) {
        g_window = handle;
        g_window_open = true;
    } else {
        svc_log->warn(ctx, "FOV Slider: could not open the settings window");
    }
}

}  // namespace

extern "C" {

MOD_EXPORT ModResult mod_initialize(ModError* error) {
    ConfigVarDesc desc = CONFIG_VAR_DESC_INIT;
    desc.name = "fov";
    desc.type = CONFIG_VAR_INT;
    desc.default_int = kFovDefault;
    if (svc_config->register_var(mod_ctx, &desc, &g_fov) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register fov setting");
    }

    ConfigVarDesc wolf_fov_desc = CONFIG_VAR_DESC_INIT;
    wolf_fov_desc.name = "wolf_fov";
    wolf_fov_desc.type = CONFIG_VAR_INT;
    wolf_fov_desc.default_int = kFovDefault;
    if (svc_config->register_var(mod_ctx, &wolf_fov_desc, &g_wolf_fov) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register wolf_fov setting");
    }

    ConfigVarDesc separate_wolf_fov_desc = CONFIG_VAR_DESC_INIT;
    separate_wolf_fov_desc.name = "separate_wolf_fov";
    separate_wolf_fov_desc.type = CONFIG_VAR_BOOL;
    separate_wolf_fov_desc.default_bool = false;
    if (svc_config->register_var(mod_ctx, &separate_wolf_fov_desc, &g_separate_wolf_fov) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register separate_wolf_fov setting");
    }
    if (svc_config->get_bool(mod_ctx, g_separate_wolf_fov, &g_use_wolf_fov) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to read separate_wolf_fov setting");
    }

    int64_t area_default_fov = kFovDefault;
    if (svc_config->get_int(mod_ctx, g_fov, &area_default_fov) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to read default FOV for area profiles");
    }
    if (area_default_fov < kFovMin) area_default_fov = kFovMin;
    if (area_default_fov > kFovMax) area_default_fov = kFovMax;

    for (auto& profile : g_area_profiles) {
        AreaFormFovProfile* forms[] = {&profile.human, &profile.wolf};
        const char* form_ids[] = {"human", "wolf"};
        const char* form_labels[] = {"Human", "Wolf"};
        for (size_t i = 0; i < 2; ++i) {
            AreaFormFovProfile& form = *forms[i];
            int64_t default_fov = area_default_fov;
            if (i == 1 && g_use_wolf_fov &&
                svc_config->get_int(mod_ctx, g_wolf_fov, &default_fov) != MOD_OK) {
                return mods::set_error(error, MOD_ERROR, "failed to read Wolf Link FOV");
            }
            if (default_fov < kFovMin) default_fov = kFovMin;
            if (default_fov > kFovMax) default_fov = kFovMax;
            snprintf(form.enabled_label, sizeof(form.enabled_label), "Enable %s FOV: %s",
                     form_labels[i], profile.label);
            snprintf(form.fov_label, sizeof(form.fov_label), "%s FOV: %s", form_labels[i],
                     profile.label);

            char name[64];
            ConfigVarDesc area_enabled_desc = CONFIG_VAR_DESC_INIT;
            snprintf(name, sizeof(name), "area_fov_%s_%s_enabled", profile.id, form_ids[i]);
            area_enabled_desc.name = name;
            area_enabled_desc.type = CONFIG_VAR_BOOL;
            area_enabled_desc.default_bool = false;
            if (svc_config->register_var(mod_ctx, &area_enabled_desc, &form.enabled) != MOD_OK) {
                return mods::set_error(error, MOD_ERROR, "failed to register area FOV toggle");
            }

            ConfigVarDesc area_fov_desc = CONFIG_VAR_DESC_INIT;
            snprintf(name, sizeof(name), "area_fov_%s_%s", profile.id, form_ids[i]);
            area_fov_desc.name = name;
            area_fov_desc.type = CONFIG_VAR_INT;
            area_fov_desc.default_int = default_fov;
            if (svc_config->register_var(mod_ctx, &area_fov_desc, &form.fov) != MOD_OK) {
                return mods::set_error(error, MOD_ERROR, "failed to register area FOV setting");
            }
        }
    }

    ConfigVarDesc lockon_fov_desc = CONFIG_VAR_DESC_INIT;
    lockon_fov_desc.name = "lockon_fov";
    lockon_fov_desc.type = CONFIG_VAR_INT;
    lockon_fov_desc.default_int = kFovDefault;
    if (svc_config->register_var(mod_ctx, &lockon_fov_desc, &g_lockon_fov) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register lockon_fov setting");
    }

    ConfigVarDesc lockon_fov_enabled_desc = CONFIG_VAR_DESC_INIT;
    lockon_fov_enabled_desc.name = "lockon_fov_enabled";
    lockon_fov_enabled_desc.type = CONFIG_VAR_BOOL;
    lockon_fov_enabled_desc.default_bool = false;
    if (svc_config->register_var(mod_ctx, &lockon_fov_enabled_desc, &g_lockon_fov_enabled) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register lockon_fov_enabled setting");
    }
    if (svc_config->get_bool(mod_ctx, g_lockon_fov_enabled, &g_use_lockon_fov) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to read lockon_fov_enabled setting");
    }

    ConfigVarDesc aim_fov_desc = CONFIG_VAR_DESC_INIT;
    aim_fov_desc.name = "aim_fov";
    aim_fov_desc.type = CONFIG_VAR_INT;
    aim_fov_desc.default_int = kFovDefault;
    if (svc_config->register_var(mod_ctx, &aim_fov_desc, &g_aim_fov) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register aim_fov setting");
    }

    ConfigVarDesc aim_fov_enabled_desc = CONFIG_VAR_DESC_INIT;
    aim_fov_enabled_desc.name = "aim_fov_enabled";
    aim_fov_enabled_desc.type = CONFIG_VAR_BOOL;
    aim_fov_enabled_desc.default_bool = false;
    if (svc_config->register_var(mod_ctx, &aim_fov_enabled_desc, &g_aim_fov_enabled) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register aim_fov_enabled setting");
    }
    if (svc_config->get_bool(mod_ctx, g_aim_fov_enabled, &g_use_aim_fov) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to read aim_fov_enabled setting");
    }
    const ModResult preset_result = register_gameplay_fov_presets(mod_ctx, error);
    if (preset_result != MOD_OK) {
        return preset_result;
    }

    ConfigVarDesc speed_fov_boost_desc = CONFIG_VAR_DESC_INIT;
    speed_fov_boost_desc.name = "speed_fov_boost";
    speed_fov_boost_desc.type = CONFIG_VAR_INT;
    speed_fov_boost_desc.default_int = kSpeedFovBoostDefault;
    if (svc_config->register_var(mod_ctx, &speed_fov_boost_desc, &g_speed_fov_boost) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register speed_fov_boost setting");
    }

    ConfigVarDesc horizontal_fov_desc = CONFIG_VAR_DESC_INIT;
    horizontal_fov_desc.name = "horizontal_fov";
    horizontal_fov_desc.type = CONFIG_VAR_BOOL;
    horizontal_fov_desc.default_bool = false;
    if (svc_config->register_var(mod_ctx, &horizontal_fov_desc, &g_horizontal_fov) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register horizontal_fov setting");
    }
    if (svc_config->get_bool(mod_ctx, g_horizontal_fov, &g_use_horizontal_fov) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to read horizontal_fov setting");
    }

    ConfigVarDesc transition_smoothness_desc = CONFIG_VAR_DESC_INIT;
    transition_smoothness_desc.name = "transition_smoothness";
    transition_smoothness_desc.type = CONFIG_VAR_INT;
    transition_smoothness_desc.default_int = kTransitionSmoothnessDefault;
    if (svc_config->register_var(mod_ctx, &transition_smoothness_desc, &g_transition_smoothness) !=
        MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register transition_smoothness setting");
    }

    ConfigVarDesc cutscene = CONFIG_VAR_DESC_INIT;
    cutscene.name = "cutscene_scale";
    cutscene.type = CONFIG_VAR_INT;
    cutscene.default_int = kCutScaleDefault;
    if (svc_config->register_var(mod_ctx, &cutscene, &g_cutscene_scale) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register cutscene_scale setting");
    }

    ConfigVarDesc cut_limit_desc = CONFIG_VAR_DESC_INIT;
    cut_limit_desc.name = "cutscene_fov_limit";
    cut_limit_desc.type = CONFIG_VAR_INT;
    cut_limit_desc.default_int = kCutLimitDefault;
    if (svc_config->register_var(mod_ctx, &cut_limit_desc, &g_cutscene_limit) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register cutscene_fov_limit setting");
    }

    ConfigVarDesc soft_desc = CONFIG_VAR_DESC_INIT;
    soft_desc.name = "softening";
    soft_desc.type = CONFIG_VAR_INT;
    soft_desc.default_int = kSoftDefault;
    if (svc_config->register_var(mod_ctx, &soft_desc, &g_softening) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register softening setting");
    }

    ConfigVarDesc keep_desc = CONFIG_VAR_DESC_INIT;
    keep_desc.name = "event_keep";
    keep_desc.type = CONFIG_VAR_INT;
    keep_desc.default_int = kKeepDefault;
    if (svc_config->register_var(mod_ctx, &keep_desc, &g_event_keep) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register event_keep setting");
    }

    ConfigVarDesc ease_talk_desc = CONFIG_VAR_DESC_INIT;
    ease_talk_desc.name = "ease_conversations";
    ease_talk_desc.type = CONFIG_VAR_BOOL;
    ease_talk_desc.default_bool = false;
    if (svc_config->register_var(mod_ctx, &ease_talk_desc, &g_ease_talk) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register ease_conversations setting");
    }

    ConfigVarDesc true_fov = CONFIG_VAR_DESC_INIT;
    true_fov.name = "true_fov";
    true_fov.type = CONFIG_VAR_BOOL;
    true_fov.default_bool = false;
    if (svc_config->register_var(mod_ctx, &true_fov, &g_true_fov_var) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register true_fov setting");
    }

    UiModsPanelDesc panel = UI_MODS_PANEL_DESC_INIT;
    panel.build = build_mods_panel;
    if (svc_ui->register_mods_panel(mod_ctx, &panel) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register settings panel");
    }

    // Top-bar tab. Optional: if it fails the MODS panel above still works.
    UiMenuTabDesc menu_tab{};
    menu_tab.struct_size = sizeof(UiMenuTabDesc);
    menu_tab.label = "FOV";
    menu_tab.on_selected = on_menu_tab_selected;
    if (svc_ui->register_menu_tab(mod_ctx, &menu_tab, &g_menu_tab) != MOD_OK) {
        g_menu_tab = 0;
        svc_log->warn(mod_ctx,
                      "FOV Slider: could not add the menu-bar tab; settings are still under MODS");
    }

    ModResult result = mods::hook::add_pre<CameraBumpCheck>(on_bump_check_pre);
    if (result != MOD_OK) {
        return mods::set_error(
            error, result, "failed to hook dCamera_c::bumpCheck (Dusklight version mismatch?)");
    }
    result = mods::hook::add_post<CameraBumpCheck>(on_bump_check_post);
    if (result != MOD_OK) {
        return mods::set_error(
            error, result, "failed to post-hook dCamera_c::bumpCheck (Dusklight version mismatch?)");
    }

    // The other hooks are optional: each one that fails is reported and the rest still work.
    g_scale = 1.0f;
    g_scale_pending = false;
    g_shop_ever_seen = false;
    g_shop_seen_npc = nullptr;
    g_shop_seen_profile = -1;
    g_shop_room.valid = false;
    result = mods::hook::add_pre<CameraRun>(on_camera_run_pre);
    if (result != MOD_OK) {
        return mods::set_error(
            error, result, "failed to hook dCamera_c::Run (Dusklight version mismatch?)");
    }
    if (mods::hook::add_pre<ShopProcess>(on_shop_process_pre) != MOD_OK) {
        svc_log->warn(mod_ctx,
                      "FOV Slider: could not hook dShopSystem_c::shop_process; "
                      "shop rooms are still detected, the counter flow is not");
    }
    if (mods::hook::add_pre<ShopInit>(on_shop_init_pre) != MOD_OK) {
        svc_log->warn(mod_ctx,
                      "FOV Slider: could not hook dShopSystem_c::initShopSystem; "
                      "shop rooms are only detected once a shop flow starts");
    }

    svc_log->info(mod_ctx, "FOV Slider loaded");
    return MOD_OK;
}

MOD_EXPORT ModResult mod_update(ModError*) { return MOD_OK; }

MOD_EXPORT ModResult mod_shutdown(ModError*) {
    // Hooks and config registrations are removed by the loader.
    if (g_scale_pending && g_scaled_camera != nullptr &&
        static_cast<float>(g_scaled_camera->mFovy) == g_scaled_fovy) {
        g_scaled_camera->mFovy = static_cast<f32>(g_pre_scale_fovy);
    }
    g_scale_pending = false;
    g_scaled_camera = nullptr;
    if (g_window_open) {
        svc_ui->window_close(mod_ctx, g_window);
        g_window_open = false;
    }
    if (g_menu_tab != 0) {
        svc_ui->unregister_menu_tab(mod_ctx, g_menu_tab);
        g_menu_tab = 0;
    }
    return MOD_OK;
}

}  // extern "C"

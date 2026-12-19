// FOV Slider: a Dusklight mod that adds a field of view setting.
//
// One setting, 45-90, default 60. It is a MULTIPLIER on the game's own vertical FOV: 60 means
// "exactly what the game does", 90 means 1.5x wider, 45 means 0.75x (zoomed in).
//
// How it works: dCamera_c::Run() does `mFovy = mViewCache.mFovy;` right before it calls
// bumpCheck(). mViewCache.mFovy is the game's own FOV state (the camera engines ease it toward
// their target every frame); mFovy is the copy that gets stored on the camera and rendered. We
// pre-hook bumpCheck and write ONLY mFovy (scaled). mViewCache.mFovy is never touched, so the
// game's own easing keeps running exactly as in vanilla. A pre-hook on Run() hands the game its own
// mFovy back at the start of every camera update, so the camera engines and the event save/restore
// code never see a scaled value.
//
// Smooth transitions: the multiplier itself is eased toward its target a little every frame
// (kEase), instead of being switched. Entering a conversation, event or cutscene eases the
// multiplier to 1 (the game's own FOV); leaving eases it back to the slider value. Shop rooms and
// scene changes snap, so a shop is never zoomed out even for a moment.
//
// Menu: the mod has its own tab in the top bar of the Dusklight menu (register_menu_tab). Selecting
// it opens a settings window (window_push) holding the same controls that the MODS panel shows.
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
//   - SHOP ROOMS, for as long as you are inside them (see below),
//   - a shop's counter/browsing flow (dShopSystem_c::shop_process, 20 frame hold),
//   - CONVERSATIONS: the talk camera (dCamera_c::talktoCamera) places the camera for its own FOV,
//     so changing the FOV afterwards breaks its framing,
//   - JStudio cutscenes (dDemo_c::getMode() != 0),
//   - events involving Auru,
//   - scripted event cameras while their camera script runs.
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
#include "f_op/f_op_actor_mng.h"  // fopAcM_GetProfName, fopAcM_GetRoomNo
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

float scale_fovy_tangent(float base_fovy_deg, float scale) {
    if (base_fovy_deg <= 1.0f || base_fovy_deg >= 175.0f) {
        return base_fovy_deg;
    }
    if (g_true_fov) {
        float linear = base_fovy_deg * scale;
        if (linear < kHardMinFov) linear = kHardMinFov;
        if (linear > kHardMaxFov) linear = kHardMaxFov;
        return linear;
    }
    const float half_rad = (base_fovy_deg * 0.5f) * kDegToRad;
    float result = std::atan(std::tan(half_rad) * scale) * 2.0f * kRadToDeg;
    // Only compress when widening; zooming in is never stretched.
    if (scale > 1.0f && result > g_soft_knee) {
        const float range = g_soft_ceil - g_soft_knee;
        result = g_soft_knee + range * std::tanh((result - g_soft_knee) / range);
    }
    if (result < kHardMinFov) result = kHardMinFov;
    if (result > kHardMaxFov) result = kHardMaxFov;
    return result;
}

// How much of the remaining distance to the target multiplier is covered per camera update.
// 0.3 per update is roughly a quarter of a second to settle at the game's 30 updates per second.
constexpr float kEase = 0.3f;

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

// Below this distance from 1.0 the multiplier counts as "off" and nothing is written.
constexpr float kScaleEpsilon = 0.002f;

// Algorythmn() value of dCamera_c::talktoCamera. dCamera_c::Run() calls
// engine_tbl[mCamParam.Algorythmn(style)] directly, so the number IS the index into engine_tbl:
//   0 letCamera, 1 chaseCamera, 2 lockonCamera, 3 talktoCamera, 4 subjectCamera, ...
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

// Set once the cutscene scaling has been logged for the current cutscene, so the log line does not
// repeat every update.
bool g_demo_view_logged = false;

// Cutscenes: camera_execute() takes the rendered FOV from dDemo_camera_c::mProjFovy when the shot
// enables ENABLE_PROJ_FOVY_e, not from dCamera_c::mFovy, so writing mFovy there does nothing. Scale
// the demo camera's own field instead. Vertical FOV is scaled, which keeps the vertical framing
// (heads stay where they were) and opens the view horizontally; the letterbox is a scissor rectangle
// that widezoom_correction() only rewrites when isWideZoom() is on, so the bars are untouched.
// Returns true when a demo camera was found and scaled.
// Cutscene FOV steps, snapped to a short ladder so a shot never gets an odd factor.
// The slider's own multiplier, snapped to a short ladder so a shot never gets an odd factor.
float cutscene_step(float i_scale) {
    // 1.05 is the top rung: in cutscenes even slider 90 only opens the shot by 5%.
    static constexpr float kUp[] = {1.0f, 1.05f};
    constexpr int kCount = 2;

    if (i_scale >= 1.0f) {
        float best = kUp[0];
        float best_dist = i_scale - kUp[0];
        for (int i = 1; i < kCount; ++i) {
            const float d = i_scale - kUp[i];
            const float dist = d < 0.0f ? -d : d;
            if (dist < best_dist) {
                best = kUp[i];
                best_dist = dist;
            }
        }
        return best;
    }
    float best = 1.0f;
    float best_dist = 1.0f - i_scale;
    for (int i = 1; i < kCount; ++i) {
        const float step = 1.0f / kUp[i];
        const float d = i_scale - step;
        const float dist = d < 0.0f ? -d : d;
        if (dist < best_dist) {
            best = step;
            best_dist = dist;
        }
    }
    return best;
}

bool scale_demo_fovy(float i_scale, float i_base_fovy, float* o_scaled) {
    if (dDemo_c::getMode() == 0) {
        return false;
    }
    dDemo_camera_c* demo = dDemo_c::getCamera();
    if (demo == nullptr) {
        return false;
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
    return true;
}

// The shop hold is counted in frames, not milliseconds, so this file does not include <chrono>.
// MSVC 14.52 fails to compile <chrono> at all (its tzdb_list instantiates
// forward_list<tzdb>, whose clear() calls std::exchange(head, nullptr) with nullptr
// decaying to int). Counting frames avoids that header entirely, and the hold only has to
// bridge the frame or two where shop_process stops before the shop camera comes down.
constexpr uint32_t kShopHoldFrames = 20;

ConfigVarHandle g_fov = 0;  // int, 45..90, 60 = game default
ConfigVarHandle g_cutscene = 0;  // bool, false = cutscenes keep the game's own FOV
ConfigVarHandle g_cutscene_limit = 0;  // int, 20..100, shots at or above this FOV are not widened
bool g_demo_skip_logged = false;
ConfigVarHandle g_true_fov_var = 0;  // bool, true = slider is literal degrees, no softening
ConfigVarHandle g_softening = 0;  // int, 0..100, 50 = default wide-angle softening

// True while the title menu actor is in the stage: the title screen keeps the game's own FOV.
bool g_title_view_logged = false;

// The multiplier currently applied to the game's FOV (1.0 = the game's own).
float g_scale = 1.0f;

// Shop flow (counter / browsing) timing, in camera frames (dCamera_c::mFrameCounter
// advances once per Run(), i.e. once per frame).
uint32_t g_shop_last_seen = 0;
bool g_shop_ever_seen = false;
bool g_shop_hook_ok = false;
bool g_shop_view_logged = false;
bool g_talk_view_logged = false;

// Set by the shop_process hook, consumed by the next bumpCheck so the frame stamp comes from
// dCamera_c::mFrameCounter rather than a wall clock.
bool g_shop_seen_this_frame = false;

// The NPC of the latest shop_process call, and the last one that was ignored (so the log line is
// not repeated). g_camera_algorithm is the camera algorithm seen by the latest bumpCheck.
fopAc_ac_c* g_shop_seen_npc = nullptr;
fopAc_ac_c* g_last_ignored_shop_npc = nullptr;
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
    g_shop_seen_this_frame = true;
    g_shop_seen_npc = actor;
    if (g_camera_algorithm == kAlgorythmTalk || g_camera_algorithm == kAlgorythmOneSide) {
        mark_shop_room(ctx, actor);  // interior stages only
    }
    return HOOK_CONTINUE;
}

// Runs at the start of every dCamera_c::Run(): hand the game its own FOV back, so nothing in the
// camera engines or the event save/restore code ever sees a value scaled by this mod.
HookAction on_camera_run_pre(ModContext*, void* args, void*, void*) {
    auto* cam = mods::arg<dCamera_c*>(args, 0);
    if (cam != nullptr && g_scale_pending) {
        g_scale_pending = false;
        // Only if mFovy still holds what we wrote (something else may have set it since).
        if (abs_f(static_cast<float>(cam->mFovy) - g_scaled_fovy) < 1.0f) {
            cam->mFovy = static_cast<f32>(g_pre_scale_fovy);
        }
    }
    return HOOK_CONTINUE;
}

// Runs right before dCamera_c::bumpCheck(), i.e. right after `mFovy = mViewCache.mFovy`.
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
            g_shop_seen_this_frame = false;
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
            int64_t shown = 0;
            svc_config->get_int(ctx, g_fov, &shown);
            char msg[176];
            snprintf(msg, sizeof(msg),
                     "FOV Slider: camera algorithm %d, mode %d, event camera %d (staff %d), "
                     "demo %d, game FOV %.1f, slider %d",
                     algorithm, mode, scripted ? 1 : 0, staff, demo,
                     static_cast<double>(cam->mViewCache.mFovy), static_cast<int>(shown));
            svc_log->info(ctx, msg);
        }
    }

    int64_t setting = kFovDefault;
    svc_config->get_int(ctx, g_fov, &setting);
    if (setting < kFovMin) setting = kFovMin;
    if (setting > kFovMax) setting = kFovMax;

    // The multiplier the slider asks for when nothing excludes it.
    // What the slider is asking for, before any exclusion releases it. The cutscene path needs
    // this even when `target` has been forced back to 1.0.
    const float want = static_cast<float>(setting) / static_cast<float>(kFovDefault);
    float target = want;

    // Whether the slider also applies to story cutscenes. Read once, used by the exclusion below
    // and by the cutscene scaling further down.
    bool cutscene_on = false;
    svc_config->get_bool(ctx, g_cutscene, &cutscene_on);
    svc_config->get_bool(ctx, g_true_fov_var, &g_true_fov);
    {
        int64_t softening = kSoftDefault;
        svc_config->get_int(ctx, g_softening, &softening);
        apply_softening(softening);
    }
    bool snap = false;  // true: jump to the target instead of easing

    // The flow's frame stamp is refreshed here, where the camera's frame counter is available.
    const uint32_t frame = cam->mFrameCounter;
    g_camera_algorithm = algorithm;
    if (g_shop_seen_this_frame) {
        g_shop_seen_this_frame = false;
        if (algorithm == kAlgorythmTalk || algorithm == kAlgorythmOneSide) {
            // The camera is on a conversation: this is a real shop counter flow.
            g_shop_ever_seen = true;
            g_shop_last_seen = frame;
            g_last_ignored_shop_npc = nullptr;
        } else if (g_shop_seen_npc != g_last_ignored_shop_npc) {
            g_last_ignored_shop_npc = g_shop_seen_npc;
            const char* st = dComIfGp_getStartStageName();
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "FOV Slider: ignored shop_process from actor profile %d in %s (camera %d)",
                     static_cast<int>(fopAcM_GetProfName(g_shop_seen_npc)), st != nullptr ? st : "?",
                     algorithm);
            svc_log->info(ctx, msg);
        }
    }

    if (in_shop_room() || shop_running(frame)) {
        // Shops keep the game's own FOV, immediately and for as long as you are in them.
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
            svc_log->info(ctx, "FOV Slider: left the shop, slider on");
        }

        // The title screen runs in a normal stage behind a 2D menu, with its own camera, so the
        // slider would otherwise widen it and the cutscene step would scale it. The menu is an
        // actor; while it exists the game's own framing is left alone.
        // The title screen is a normal stage behind the 2D menu, with its own demo camera, so the
        // cutscene step would scale its background. While the title menu actor is in the stage,
        // the game's own framing is left alone.
        g_title_view_logged = (fopAcM_SearchByName(fpcNm_TITLE_e) != nullptr);
        if (g_title_view_logged) {
            target = 1.0f;
            snap = true;
        } else if (algorithm == kAlgorythmTalk || algorithm == kAlgorythmOneSide) {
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
                // The slider applies to cutscenes only when the cutscene option is on; otherwise
                // the game's own framing is left alone, released at once so a cutscene never
                // inherits a widened value from the frame before it.
                if (!cutscene_on) {
                    target = 1.0f;
                    snap = true;
                }
            } else if (dComIfGp_event_runCheck() &&
                       (is_auru(dComIfGp_event_getPt1()) || is_auru(dComIfGp_event_getPt2()) ||
                        is_auru(dComIfGp_event_getTalkPartner()) ||
                        is_auru(dComIfGp_event_getItemPartner()))) {
                // Events involving Auru.
                target = 1.0f;
            } else if (scripted && staff >= 0) {
                // Scripted event cameras, only while their camera script is running.
                target = 1.0f;
            }
        }
    }

    // A new scene starts from where the game wants it, with no visible slide.
    if (scene_changed) {
        snap = true;
    }

    if (snap) {
        g_scale = target;
    } else {
        g_scale += (target - g_scale) * kEase;
        if (abs_f(target - g_scale) < kScaleEpsilon) {
            g_scale = target;
        }
    }

    // Cutscenes render from the demo camera's own FOV, not from mFovy, so scale that here - before
    // the early return below, and whether or not the slider is otherwise excluded. Only when the
    // cutscene option is switched on; off is the game's own framing, untouched.
    //
    // The multiplier is `want`, not `g_scale`: the demo branch above snapped g_scale to 1.0 to keep
    // the widened value out of fopCamM, so g_scale is 1 here by design and would scale nothing.
    if (demo != 0 && cutscene_on && !g_title_view_logged) {
        // Cutscenes render from the demo camera's own FOV: camera_execute() takes fovy from
        // demoCamera->getFovy() and never looks at mFovy while a demo exists. So the scaled value
        // has to be written into the demo camera - writing mFovy here changes nothing on screen.
        //
        // The base is still mViewCache.mFovy, the game's own value for this frame. It is never read
        // back out of the demo camera, so the value written cannot become the next base (that is
        // what climbed 26.3 -> 39.4 -> 59.1 -> 88.6 -> 133 -> clamped 150 across cutscenes).
        const float base_fovy = static_cast<float>(cam->mViewCache.mFovy);
        // The slider's multiplier is snapped to the ladder above, then faded out as the shot's own
        // FOV approaches the cutscene widening limit (see kCutLimitDefault).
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
        const float step = 1.0f + (cutscene_step(want) - 1.0f) * fade;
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
        } else if (scale_demo_fovy(step, base_fovy, &cutscene_fovy)) {
            g_demo_skip_logged = false;
            dDemo_camera_c* demo_cam = dDemo_c::getCamera();
            if (demo_cam != nullptr) {
                demo_cam->JSGSetProjectionFovy(cutscene_fovy);
            }
            if (!g_demo_view_logged) {
                g_demo_view_logged = true;
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "FOV Slider: cutscene FOV %.1f, step x%.3f (slider %d -> x%.2f, rounded) -> %.1f",
                         static_cast<double>(base_fovy), static_cast<double>(step),
                         static_cast<int>(setting), static_cast<double>(want),
                         static_cast<double>(cutscene_fovy));
                svc_log->info(ctx, msg);
            }
        }
    } else {
        // Off, or no cutscene. Nothing is written to the demo camera, so the script's framing
        // stands; the flags only re-arm the log lines for the next cutscene.
        g_demo_view_logged = false;
        g_demo_skip_logged = false;
    }

    // Multiplier is 1: the game's FOV is used untouched, nothing to write.
    if (abs_f(g_scale - 1.0f) < kScaleEpsilon) {
        return HOOK_CONTINUE;
    }

    // Scale the game's own FOV. Write ONLY mFovy: mViewCache.mFovy is the game's easing state and
    // must stay the game's.
    const float scaled = scale_fovy_tangent(static_cast<float>(cam->mViewCache.mFovy), g_scale);
    g_pre_scale_fovy = static_cast<float>(cam->mFovy);
    g_scaled_fovy = scaled;
    g_scale_pending = true;
    cam->mFovy = static_cast<f32>(scaled);

    return HOOK_CONTINUE;
}

ModResult build_panel(ModContext*, UiElementHandle panel, void*, ModError*) {
    svc_ui->pane_add_section(mod_ctx, panel, "Field of View");

    UiControlDesc fov = UI_CONTROL_DESC_INIT;
    fov.kind = UI_CONTROL_NUMBER;
    fov.label = "Field of View";
    fov.help_rml =
        "45 to 120. 60 is the game's own field of view. Lower zooms in, higher zooms out, "
        "scaled from whatever the game uses in each room. The widest settings are softened "
        "to limit stretching at the screen edges. Shops and conversations use the game's view.";
    fov.binding = UI_BINDING_CONFIG_VAR;
    fov.config_var = g_fov;
    fov.min = kFovMin;
    fov.max = kFovMax;
    fov.step = 1;
    fov.suffix = "\xC2\xB0";  // degree sign (UTF-8)
    svc_ui->pane_add_control(mod_ctx, panel, &fov, nullptr);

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
    svc_ui->pane_add_control(mod_ctx, panel, &soft, nullptr);

    UiControlDesc true_fov = UI_CONTROL_DESC_INIT;
    true_fov.kind = UI_CONTROL_TOGGLE;
    true_fov.label = "True field of view";
    true_fov.help_rml =
        "Off by default. When on, the slider is literal degrees: 120 gives a 120 degree "
        "vertical view when the game's own is 60. Nothing is softened, so the edges of the "
        "screen stretch heavily at high values. Off keeps the wide end gentler.";
    true_fov.binding = UI_BINDING_CONFIG_VAR;
    true_fov.config_var = g_true_fov_var;
    svc_ui->pane_add_control(mod_ctx, panel, &true_fov, nullptr);

    svc_ui->pane_add_section(mod_ctx, panel, "Cutscenes");

    UiControlDesc cutscene = UI_CONTROL_DESC_INIT;
    cutscene.kind = UI_CONTROL_TOGGLE;
    cutscene.label = "Apply to cutscenes";
    cutscene.help_rml =
        "Off by default. When on, the field of view above also applies to story cutscenes. "
        "Cutscenes render from their own camera, so this scales that camera's vertical field "
        "of view: the vertical framing is kept and the extra view opens sideways inside the "
        "same letterbox. Off leaves every cutscene exactly as the game framed it.";
    cutscene.binding = UI_BINDING_CONFIG_VAR;
    cutscene.config_var = g_cutscene;
    svc_ui->pane_add_control(mod_ctx, panel, &cutscene, nullptr);

    UiControlDesc cut_limit = UI_CONTROL_DESC_INIT;
    cut_limit.kind = UI_CONTROL_NUMBER;
    cut_limit.label = "Cutscene widening limit";
    cut_limit.help_rml =
        "20 to 100, default 40. Cutscene shots whose own field of view is at or above this are "
        "left exactly as the game framed them, because widening a wide shot can reveal characters "
        "the cutscene placed just off screen. Lower it if you still see things that should not be "
        "there; 100 turns the limit off. Only used when Apply to cutscenes is on.";
    cut_limit.binding = UI_BINDING_CONFIG_VAR;
    cut_limit.config_var = g_cutscene_limit;
    cut_limit.min = kCutLimitMin;
    cut_limit.max = kCutLimitMax;
    cut_limit.step = 1;
    cut_limit.suffix = "\xC2\xB0";  // degree sign (UTF-8)
    svc_ui->pane_add_control(mod_ctx, panel, &cut_limit, nullptr);

    return MOD_OK;
}

// ---- Top-bar menu tab ----------------------------------------------------------------------------
// The tab in the menu bar only has a label and a callback. Selecting it opens a window whose single
// tab is filled by the same build_panel() used for the MODS panel, so both places stay identical.

UiMenuTabHandle g_menu_tab = 0;
UiWindowHandle g_window = 0;
bool g_window_open = false;

void on_window_closed(ModContext*, UiWindowHandle, void*) {
    g_window_open = false;
    g_window = 0;
}

// UiTabBuildFn: the first UiElementHandle is the pane to add controls to.
ModResult build_window_tab(ModContext* ctx, UiWindowHandle, UiElementHandle pane, UiElementHandle,
                           void*, ModError* error) {
    return build_panel(ctx, pane, nullptr, error);
}

// UiPressedFn: runs when the menu-bar tab is selected.
void on_menu_tab_selected(ModContext* ctx, void*) {
    if (g_window_open) {
        return;  // already showing
    }
    // Static so the descriptors outlive this call in case the UI service keeps pointers to them.
    static UiTabDesc tab;
    tab = UiTabDesc{};
    tab.struct_size = sizeof(UiTabDesc);
    tab.title = "Field of View";
    tab.build = build_window_tab;

    static UiWindowDesc win;
    win = UiWindowDesc{};
    win.struct_size = sizeof(UiWindowDesc);
    win.tabs = &tab;
    win.tab_count = 1;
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

    ConfigVarDesc cutscene = CONFIG_VAR_DESC_INIT;
    cutscene.name = "cutscene_fov";
    cutscene.type = CONFIG_VAR_BOOL;
    cutscene.default_bool = false;
    if (svc_config->register_var(mod_ctx, &cutscene, &g_cutscene) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register cutscene_fov setting");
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

    ConfigVarDesc true_fov = CONFIG_VAR_DESC_INIT;
    true_fov.name = "true_fov";
    true_fov.type = CONFIG_VAR_BOOL;
    true_fov.default_bool = false;
    if (svc_config->register_var(mod_ctx, &true_fov, &g_true_fov_var) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register true_fov setting");
    }

    UiModsPanelDesc panel = UI_MODS_PANEL_DESC_INIT;
    panel.build = build_panel;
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

    // The other hooks are optional: each one that fails is reported and the rest still work.
    g_scale = 1.0f;
    g_scale_pending = false;
    g_shop_ever_seen = false;
    g_shop_room.valid = false;
    if (mods::hook::add_pre<CameraRun>(on_camera_run_pre) != MOD_OK) {
        svc_log->warn(mod_ctx,
                      "FOV Slider: could not hook dCamera_c::Run; the FOV may jump briefly after "
                      "an event");
    }
    g_shop_hook_ok = mods::hook::add_pre<ShopProcess>(on_shop_process_pre) == MOD_OK;
    if (!g_shop_hook_ok) {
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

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
// Smooth transitions: the multiplier is eased over a fixed number of camera updates
// (kTransitionUpdates) with a smoothstep curve, instead of being switched. Smoothstep has zero
// velocity at both ends, so the zoom starts and finishes gently rather than with the kick an
// exponential ease gives. Entering a conversation, event or cutscene eases the multiplier to 1
// (the game's own FOV); leaving eases it back to the slider value. A new stage snaps, so a load
// never shows a slide.
//
// Brief exclusions are ignored: events, cutscene flags and similar states flicker on for a few
// frames in dungeons, boss fights and the desert. Dropping to the game's FOV for a handful of
// frames and coming back looks like a snap-back and a second zoom-out, so those reasons only count
// once they have held for kExcludeDebounceFrames, and then stay counted until they have been gone
// for kExcludeReleaseUpdates. Shops and the talk camera count at once.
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
constexpr int64_t kFovMax = 90;
constexpr int64_t kFovDefault = 60;  // the value that means "the game's own FOV"

// Final safety clamp so a bad value can never produce a degenerate projection.
constexpr float kHardMinFov = 10.0f;
constexpr float kHardMaxFov = 150.0f;

// Transitions are eased over a fixed number of camera updates with a smoothstep curve, not by
// covering a fraction of the remaining distance each update. An exponential ease starts and stops
// with a velocity jump, which is what reads as a "snap then settle"; smoothstep has zero velocity at
// both ends, so the zoom starts and finishes gently.
//
// dCamera_c::Run() is one camera update, and the game ticks it at a fixed 30 Hz, so counting updates
// is a stable time base (frame_interp interpolates between ticks for rendering).
// 12 updates is 0.4 s, long enough to read as a deliberate zoom rather than a jump.
constexpr uint32_t kTransitionUpdates = 12;

// Below this distance from 1.0 the multiplier counts as "off" and nothing is written.
constexpr float kScaleEpsilon = 0.002f;

// How far the game's own FOV must move in one camera update to count as a jump rather than its
// normal easing, and how much of the remaining distance we cover per update when sliding to it.
// 0.25 per update settles in about a tenth of a second and is gentle enough to read as a settle
// rather than a cut.
constexpr float kGameFovJump = 3.0f;
constexpr float kGameFovEase = 0.25f;

// An exclusion must hold this many camera updates before it takes effect, and then be gone for
// kExcludeReleaseUpdates before it stops. Entering late and leaving later is what kills a dip:
// without the release side, a blip that outlives the debounce by one update still drops the FOV all
// the way to the game's own and eases it back out, which is the flicker that was still visible.
// 6 updates is about a fifth of a second at 30 updates per second.
constexpr uint32_t kExcludeDebounceFrames = 6;
constexpr uint32_t kExcludeReleaseUpdates = 12;

// Algorythmn() value of dCamera_c::talktoCamera. dCamera_c::Run() calls
// engine_tbl[mCamParam.Algorythmn(style)] directly, so the number IS the index into engine_tbl:
//   0 letCamera, 1 chaseCamera, 2 lockonCamera, 3 talktoCamera, 4 subjectCamera, ...
constexpr int kAlgorythmTalk = 3;

// The shop hold is counted in frames, not milliseconds, so this file does not include <chrono>.
// MSVC 14.52 fails to compile <chrono> at all (its tzdb_list instantiates
// forward_list<tzdb>, whose clear() calls std::exchange(head, nullptr) with nullptr
// decaying to int). Counting frames avoids that header entirely, and the hold only has to
// bridge the frame or two where shop_process stops before the shop camera comes down.
constexpr uint32_t kShopHoldFrames = 20;

// Why the game's own FOV is wanted on a given frame.
enum class Excl { None, Shop, Talk, Demo, Auru, Scripted };

const char* excl_name(Excl e) {
    switch (e) {
    case Excl::Shop: return "shop";
    case Excl::Talk: return "talk camera";
    case Excl::Demo: return "cutscene (demo)";
    case Excl::Auru: return "Auru event";
    case Excl::Scripted: return "scripted event camera";
    default: return "none";
    }
}

ConfigVarHandle g_fov = 0;  // int, 45..90, 60 = game default

// The multiplier currently applied to the game's FOV (1.0 = the game's own).
float g_scale = 1.0f;

// Eased transition state: where the multiplier is heading, where it started from, and how many
// updates into the transition we are. When the target changes mid-transition the current value
// becomes the new start, so a reversal (entering and leaving an exclusion back to back) stays
// continuous instead of jumping.
float g_scale_from = 1.0f;
float g_scale_to = 1.0f;
uint32_t g_transition_elapsed = 0;
bool g_transition_active = false;

// Exclusion tracking: the reason seen on the last frame, how many frames in a row it has held, and
// whether it is currently in effect.
Excl g_excl_reason = Excl::None;
uint32_t g_excl_frames = 0;
bool g_excl_active = false;
Excl g_excl_active_reason = Excl::None;
uint32_t g_excl_active_frames = 0;
// Updates since nothing wanted the game's FOV while an exclusion was still in effect.
uint32_t g_excl_quiet = 0;

// Shop flow (counter / browsing) timing, in camera frames (dCamera_c::mFrameCounter
// advances once per Run(), i.e. once per frame).
uint32_t g_shop_last_seen = 0;
bool g_shop_ever_seen = false;
bool g_shop_hook_ok = false;

// Set by the shop_process hook, consumed by the next bumpCheck so the frame stamp comes from
// dCamera_c::mFrameCounter rather than a wall clock.
bool g_shop_seen_this_frame = false;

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

// The game's own FOV as seen on the last camera update, and the smoothed value actually used.
// The game sets mViewCache.mFovy abruptly in several places (Reset(), popInfo(), room loads,
// event recovery), and multiplying an abrupt value by our multiplier makes the rendered FOV jump
// by that same abrupt step. We ease toward the game's value instead, so a room change or the end
// of a cutscene never produces a visible snap - the FOV just settles.
float g_game_fovy = 0.0f;
bool g_game_fovy_valid = false;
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

float abs_f(float v) { return v < 0.0f ? -v : v; }

// Runs when a shop NPC starts up.
HookAction on_shop_init_pre(ModContext* ctx, void* args, void*, void*) {
    auto* npc = mods::arg<dShopSystem_c*>(args, 0);
    mark_shop_room(ctx, static_cast<fopAc_ac_c*>(npc));
    return HOOK_CONTINUE;
}

// Runs every frame while a shop's message flow is executing.
HookAction on_shop_process_pre(ModContext* ctx, void* args, void*, void*) {
    // The frame stamp is taken from the camera in bumpCheck; here we only note that the flow ran.
    g_shop_ever_seen = true;
    g_shop_seen_this_frame = true;
    auto* npc = mods::arg<dShopSystem_c*>(args, 0);
    mark_shop_room(ctx, static_cast<fopAc_ac_c*>(npc));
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
    // stage_changed is only true for a different STAGE: rooms change constantly inside dungeons and
    // the desert, and those must not snap the multiplier.
    bool stage_changed = false;
    {
        const char* stage = dComIfGp_getStartStageName();
        const int room = static_cast<int>(dComIfGp_roomControl_getStayNo());
        if (stage != nullptr) {
            const bool stage_differs = strncmp(stage, g_last_stage, sizeof(g_last_stage)) != 0;
            if (room != g_last_room || stage_differs) {
                snprintf(g_last_stage, sizeof(g_last_stage), "%s", stage);
                g_last_room = room;
                stage_changed = stage_differs;
                char msg[112];
                snprintf(msg, sizeof(msg), "FOV Slider: scene %s room %d (shop room: %s)", stage,
                         room, in_shop_room() ? "yes" : "no");
                svc_log->info(ctx, msg);
            }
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
    const float want = static_cast<float>(setting) / static_cast<float>(kFovDefault);

    // The flow's frame stamp is refreshed here, where the camera's frame counter is available.
    const uint32_t frame = cam->mFrameCounter;
    if (g_shop_seen_this_frame) {
        g_shop_seen_this_frame = false;
        g_shop_last_seen = frame;
    }

    // Which reason, if any, wants the game's own FOV on this frame.
    Excl reason = Excl::None;
    if (in_shop_room() || shop_running(frame)) {
        reason = Excl::Shop;
    } else if (algorithm == kAlgorythmTalk) {
        reason = Excl::Talk;
    } else if (demo != 0) {
        reason = Excl::Demo;
    } else if (dComIfGp_event_runCheck() &&
               (is_auru(dComIfGp_event_getPt1()) || is_auru(dComIfGp_event_getPt2()) ||
                is_auru(dComIfGp_event_getTalkPartner()) ||
                is_auru(dComIfGp_event_getItemPartner()))) {
        reason = Excl::Auru;
    } else if (scripted && staff >= 0) {
        reason = Excl::Scripted;
    }

    // How many frames in a row this reason has held. A reason that ended before it counted is
    // logged, so short flickers that would have caused a dip can be seen in the log.
    if (reason == g_excl_reason) {
        if (g_excl_frames < 1000000u) {
            ++g_excl_frames;
        }
    } else {
        if (g_excl_reason != Excl::None && g_excl_reason != Excl::Shop &&
            g_excl_reason != Excl::Talk && g_excl_frames < kExcludeDebounceFrames) {
            char msg[112];
            snprintf(msg, sizeof(msg), "FOV Slider: ignored %u-frame blip (%s)",
                     static_cast<unsigned>(g_excl_frames), excl_name(g_excl_reason));
            svc_log->info(ctx, msg);
        }
        g_excl_reason = reason;
        g_excl_frames = 1;
    }

    // Shops and the talk camera count immediately. The rest must have held for a few frames, and
    // once in effect they stay in effect until they have been gone for kExcludeReleaseUpdates, so a
    // reason that flickers does not drop the FOV and immediately restore it.
    const bool immediate = reason == Excl::Shop || reason == Excl::Talk;
    bool excluded = reason != Excl::None && (immediate || g_excl_frames >= kExcludeDebounceFrames);
    if (excluded) {
        g_excl_quiet = 0;
    } else if (g_excl_active && reason == Excl::None) {
        // Nothing wants the game's FOV this update, but an exclusion is still in effect: hold it
        // until the quiet spell has lasted kExcludeReleaseUpdates. This is the release side of the
        // hysteresis, and it must not reset its own counter.
        if (g_excl_quiet < kExcludeReleaseUpdates) {
            ++g_excl_quiet;
            excluded = true;
        }
    }

    // Log when the game's own FOV starts and stops being used, and for how long.
    if (excluded) {
        if (!g_excl_active || (reason != Excl::None && g_excl_active_reason != reason)) {
            g_excl_active = true;
            g_excl_active_reason = reason;
            g_excl_active_frames = 0;
            char msg[128];
            snprintf(msg, sizeof(msg), "FOV Slider: game FOV in use: %s (game FOV %.1f)",
                     excl_name(reason), static_cast<double>(cam->mViewCache.mFovy));
            svc_log->info(ctx, msg);
        }
        ++g_excl_active_frames;
    } else if (g_excl_active) {
        g_excl_active = false;
        char msg[112];
        snprintf(msg, sizeof(msg), "FOV Slider: slider back on after %s, %u frames",
                 excl_name(g_excl_active_reason), static_cast<unsigned>(g_excl_active_frames));
        svc_log->info(ctx, msg);
    }

    const float target = excluded ? 1.0f : want;

    // A new stage resets the game's own FOV reference: the value the new stage starts with is not a
    // jump away from the old one, it is simply a different place. The multiplier still eases, so the
    // load never shows a slide and never shows a cut either.
    if (stage_changed) {
        g_game_fovy_valid = false;
        g_scale_from = g_scale;
        g_scale_to = target;
        g_transition_elapsed = 0;
        g_transition_active = abs_f(target - g_scale) > kScaleEpsilon;
    }

    // Start a transition whenever the target moves, from wherever the multiplier is right now.
    if (!g_transition_active || abs_f(target - g_scale_to) > kScaleEpsilon) {
        g_scale_from = g_scale;
        g_scale_to = target;
        g_transition_elapsed = 0;
        g_transition_active = abs_f(g_scale_to - g_scale_from) > kScaleEpsilon;
    }

    if (g_transition_active) {
        ++g_transition_elapsed;
        if (g_transition_elapsed >= kTransitionUpdates) {
            g_scale = g_scale_to;
            g_transition_active = false;
        } else {
            // Smoothstep: zero velocity at both ends, so the zoom neither starts nor finishes with a
            // visible kick. t goes 0..1 across the transition.
            const float t = static_cast<float>(g_transition_elapsed) /
                            static_cast<float>(kTransitionUpdates);
            const float eased = t * t * (3.0f - 2.0f * t);
            g_scale = g_scale_from + (g_scale_to - g_scale_from) * eased;
        }
    }

    // Multiplier is 1: the game's FOV is used untouched, nothing to write.
    if (abs_f(g_scale - 1.0f) < kScaleEpsilon) {
        return HOOK_CONTINUE;
    }

    // The game's own FOV, eased. A change of more than kGameFovJump counts as the game jumping its
    // value (a room load, Reset(), a cutscene restoring a saved view) rather than its normal slow
    // easing, and we slide to the new value over a few updates instead of snapping to it.
    const float raw = static_cast<float>(cam->mViewCache.mFovy);
    if (!g_game_fovy_valid || abs_f(raw - g_game_fovy) > kGameFovJump) {
        g_game_fovy_valid = true;
        // Start from the old value and ease toward the new one, unless this is the first update.
        if (abs_f(g_game_fovy) < 0.001f) {
            g_game_fovy = raw;
        }
    }
    g_game_fovy += (raw - g_game_fovy) * kGameFovEase;

    // Scale the eased FOV. Write ONLY mFovy: mViewCache.mFovy is the game's easing state and
    // must stay the game's.
    float scaled = g_game_fovy * g_scale;
    if (scaled < kHardMinFov) scaled = kHardMinFov;
    if (scaled > kHardMaxFov) scaled = kHardMaxFov;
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
        "45 to 90. 60 is the game's own field of view. Lower zooms in, higher zooms out, "
        "scaled from whatever the game uses in each room. Shops and conversations use the "
        "game's view.";
    fov.binding = UI_BINDING_CONFIG_VAR;
    fov.config_var = g_fov;
    fov.min = kFovMin;
    fov.max = kFovMax;
    fov.step = 1;
    fov.suffix = "\xC2\xB0";  // degree sign (UTF-8)
    svc_ui->pane_add_control(mod_ctx, panel, &fov, nullptr);

    return MOD_OK;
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

    UiModsPanelDesc panel = UI_MODS_PANEL_DESC_INIT;
    panel.build = build_panel;
    if (svc_ui->register_mods_panel(mod_ctx, &panel) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register settings panel");
    }

    ModResult result = mods::hook::add_pre<CameraBumpCheck>(on_bump_check_pre);
    if (result != MOD_OK) {
        return mods::set_error(
            error, result, "failed to hook dCamera_c::bumpCheck (Dusklight version mismatch?)");
    }

    // The other hooks are optional: each one that fails is reported and the rest still work.
    g_scale = 1.0f;
    g_scale_pending = false;
    g_scale_from = 1.0f;
    g_scale_to = 1.0f;
    g_game_fovy = 0.0f;
    g_game_fovy_valid = false;
    g_transition_elapsed = 0;
    g_transition_active = false;
    g_shop_ever_seen = false;
    g_shop_room.valid = false;
    g_excl_reason = Excl::None;
    g_excl_frames = 0;
    g_excl_active = false;
    g_excl_quiet = 0;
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
    return MOD_OK;
}

}  // extern "C"

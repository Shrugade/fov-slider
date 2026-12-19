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

float abs_f(float v) { return v < 0.0f ? -v : v; }

// How much of the remaining distance to the target multiplier is covered per camera update.
// 0.3 per update is roughly a quarter of a second to settle at the game's 30 updates per second.
constexpr float kEase = 0.3f;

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
bool g_park_logged = false;
bool g_demo_view_logged = false;

// Cutscenes: camera_execute() takes the rendered FOV from dDemo_camera_c::mProjFovy when the shot
// enables ENABLE_PROJ_FOVY_e, not from dCamera_c::mFovy, so writing mFovy there does nothing. Scale
// the demo camera's own field instead. Vertical FOV is scaled, which keeps the vertical framing
// (heads stay where they were) and opens the view horizontally; the letterbox is a scissor rectangle
// that widezoom_correction() only rewrites when isWideZoom() is on, so the bars are untouched.
// Returns true when a demo camera was found and scaled.
// Cutscene FOV is only ever changed in whole steps of 1.5x: 1.0, 1.5, 2.25, ... The slider's own
// multiplier is rounded to the nearest such step, so a cutscene never gets an odd factor like 1.25.
// Below 1.0 the same steps go the other way (1/1.5, 1/2.25). Worked out with a plain loop rather
// than <cmath>: MSVC 14.52 fails to compile that header (same reason this file has no <chrono>).
float quantise_to_step_of_1_5(float i_scale) {
    if (i_scale <= 0.0f) {
        return 1.0f;
    }
    constexpr float kStep = 1.5f;
    float step = 1.0f;
    int n = 0;
    if (i_scale >= 0.5f * (1.0f + kStep)) {
        // upward: walk to the nearest 1.5^n step
        while (step < 1.0e6f) {
            const float next = step * kStep;
            const float mid = 0.5f * (step + next);
            if (i_scale < mid - 1.0e-4f) {
                break;   // exactly on the midpoint rounds up
            }
            step = next;
            ++n;
        }
        return step;
    }
    if (i_scale >= 1.0f) {
        return 1.0f;   // between 1.0 and the midpoint: the nearest step is 1.0
    }
    // downward: 1/1.5, 1/2.25, ...
    while (step > 1.0e-6f) {
        const float prev = step / kStep;
        const float mid = 0.5f * (step + prev);
        if (i_scale > mid + 1.0e-4f) {
            break;   // exactly on the midpoint rounds up
        }
        step = prev;
        ++n;
    }
    return step;
}

// A character the cutscene has parked looks wrong at a wider lens: the shot was framed for the
// game's own FOV and the pose was set up for it. Detect that and hold the slider off for it.
//
// The actor's own current.pos is NOT the place to look. While a JStudio demo drives a character,
// d_a_alink_demo.inc:663 chooses the demo's own position (dDemo_actor_c::getTrans()) instead of
// current.pos, so current.pos sits still for the whole shot and a movement test on it never sees
// anything move - which is exactly why the first version of this never fired.
//
// So the demo's actor list is watched instead: dDemo_c::m_object->mpActors, up to mActorNum.
struct ParkWatch {
    int index;
    cXyz lastPos;
    cXyz anchor;       // where this actor was when it was last standing still
    uint16_t stillFrames;
    uint16_t movingFrames;
    bool seen;
    bool walking;      // has walked far enough to be a real walk, not jitter
};

constexpr int kParkWatchMax = 32;         // the demo list holds at most 32 actors
constexpr uint16_t kParkStillFrames = 8;   // frames of no movement that count as stopped
constexpr uint16_t kParkMovingFrames = 8;  // frames of movement that count as walking
constexpr float kParkMoveEpsilon = 0.05f;  // demo units per frame that count as movement
constexpr float kParkWalkDistance = 40.0f; // how far a character must walk to count as moving

ParkWatch g_park[kParkWatchMax];
uint16_t g_park_hold = 0;

// The demo camera object is made anew for every camera cut (dDemo_object_c::createCamera), so its
// pointer is the shot's identity. A parked character holds the FOV off for the rest of THAT shot.
const dDemo_camera_c* g_park_shot = nullptr;

// Forget every tracked actor and any hold in progress.
void park_watch_reset() {
    for (int i = 0; i < kParkWatchMax; ++i) {
        ParkWatch& w = g_park[i];
        w.index = -1;
        w.lastPos.x = 0.0f;
        w.lastPos.y = 0.0f;
        w.lastPos.z = 0.0f;
        w.stillFrames = 0;
        w.movingFrames = 0;
        w.seen = false;
    }
    g_park_hold = 0;
}

// True for the rest of the current shot once a character in it has stopped moving.
bool park_hold_active() {
    dDemo_object_c* object = dDemo_c::m_object;
    if (object == nullptr || dDemo_c::getMode() == 0) {
        return false;
    }

    // A new camera cut is a new shot: forget the last one entirely, so a park in one shot does not
    // carry into the next and the camera never flashes.
    const dDemo_camera_c* shot = dDemo_c::getCamera();
    if (shot != g_park_shot) {
        g_park_shot = shot;
        park_watch_reset();
        g_park_hold = 0;
    }

    bool stopped = false;
    const int count = object->mActorNum < kParkWatchMax ? object->mActorNum : kParkWatchMax;
    for (int a = 0; a < count; ++a) {
        dDemo_actor_c* demo_actor = object->mpActors[a];
        if (demo_actor == nullptr) {
            continue;
        }
        // Only a character the demo is actually placing can be "parked" by it.
        if (!demo_actor->checkEnable(dDemo_actor_c::ENABLE_TRANS_e)) {
            continue;
        }
        const cXyz& pos = demo_actor->getTrans();

        ParkWatch* slot = nullptr;
        for (int i = 0; i < kParkWatchMax; ++i) {
            if (g_park[i].seen && g_park[i].index == a) {
                slot = &g_park[i];
                break;
            }
        }
        if (slot == nullptr) {
            for (int i = 0; i < kParkWatchMax; ++i) {
                if (!g_park[i].seen) {
                    slot = &g_park[i];
                    slot->seen = true;
                    slot->index = a;
                    slot->lastPos = pos;
                    slot->anchor = pos;
                    slot->stillFrames = 0;
                    slot->movingFrames = 0;
                    slot->walking = false;
                    break;
                }
            }
            if (slot == nullptr) {
                continue;
            }
        }

        const cXyz moved = pos - slot->lastPos;
        slot->lastPos = pos;
        if (moved.abs() > kParkMoveEpsilon) {
            slot->movingFrames++;
            slot->stillFrames = 0;
            // A real walk covers real ground; jitter of a few centimetres does not.
            if ((pos - slot->anchor).abs() > kParkWalkDistance) {
                slot->walking = true;
            }
        } else {
            slot->stillFrames++;
            // Was walking and has now come to a stop: this is the freeze the shot was framed for.
            if (slot->walking && slot->stillFrames >= kParkStillFrames) {
                stopped = true;
                slot->walking = false;
                slot->anchor = pos;
                slot->movingFrames = 0;
            }
        }
    }

    if (stopped) {
        g_park_hold = 1;
    }
    return g_park_hold > 0;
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
    float scaled = i_base_fovy * i_scale;
    if (scaled < kHardMinFov) scaled = kHardMinFov;
    if (scaled > kHardMaxFov) scaled = kHardMaxFov;
    *o_scaled = scaled;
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
ConfigVarHandle g_park_guard = 0;  // bool, hold the FOV off when a character just stopped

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
    bool scene_changed = false;
    {
        const char* stage = dComIfGp_getStartStageName();
        const int room = static_cast<int>(dComIfGp_roomControl_getStayNo());
        if (stage != nullptr &&
            (room != g_last_room || strncmp(stage, g_last_stage, sizeof(g_last_stage)) != 0)) {
            snprintf(g_last_stage, sizeof(g_last_stage), "%s", stage);
            g_last_room = room;
            scene_changed = true;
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
    bool park_guard_on = false;
    svc_config->get_bool(ctx, g_park_guard, &park_guard_on);
    bool snap = false;  // true: jump to the target instead of easing

    // The flow's frame stamp is refreshed here, where the camera's frame counter is available.
    const uint32_t frame = cam->mFrameCounter;
    if (g_shop_seen_this_frame) {
        g_shop_seen_this_frame = false;
        g_shop_last_seen = frame;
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

        if (algorithm == kAlgorythmTalk || algorithm == kAlgorythmOneSide) {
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
                } else if (park_guard_on && park_hold_active()) {
                    // A character in the shot has just stopped moving. The game parked it for the
                    // shot's own framing; at a wider FOV that pose reads badly, so hold the slider
                    // off until it moves again.
                    //
                    // Releasing mFovy alone does nothing here: camera_execute() reads the demo
                    // camera's own FOV and never mFovy while a demo exists. The demo camera has to
                    // be set back to the game's FOV for the render to follow.
                    target = 1.0f;
                    snap = true;
                    dDemo_camera_c* demo_cam = dDemo_c::getCamera();
                    if (demo_cam != nullptr) {
                        demo_cam->JSGSetProjectionFovy(static_cast<float>(cam->mViewCache.mFovy));
                    }
                    if (!g_park_logged) {
                        g_park_logged = true;
                        svc_log->info(ctx,
                                      "FOV Slider: parked character in shot - holding FOV at the "
                                      "game's own until it moves");
                    }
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
    if (demo != 0 && cutscene_on && !(park_guard_on && g_park_hold > 0)) {
        // Cutscenes render from the demo camera's own FOV: camera_execute() takes fovy from
        // demoCamera->getFovy() and never looks at mFovy while a demo exists. So the scaled value
        // has to be written into the demo camera - writing mFovy here changes nothing on screen.
        //
        // The base is still mViewCache.mFovy, the game's own value for this frame. It is never read
        // back out of the demo camera, so the value written cannot become the next base (that is
        // what climbed 26.3 -> 39.4 -> 59.1 -> 88.6 -> 133 -> clamped 150 across cutscenes).
        const float base_fovy = static_cast<float>(cam->mViewCache.mFovy);
        // Cutscenes only ever step by 1.5x: the slider's own multiplier is snapped to the nearest
        // whole 1.5 step, so a shot never gets an odd factor like 1.25.
        const float cutscene_step = quantise_to_step_of_1_5(want);
        g_scale = cutscene_step;
        float cutscene_fovy = 0.0f;
        if (scale_demo_fovy(cutscene_step, base_fovy, &cutscene_fovy)) {
            dDemo_camera_c* demo_cam = dDemo_c::getCamera();
            if (demo_cam != nullptr) {
                demo_cam->JSGSetProjectionFovy(cutscene_fovy);
            }
            if (!g_demo_view_logged) {
                g_demo_view_logged = true;
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "FOV Slider: cutscene FOV %.1f, step x%.3f (slider %d -> x%.2f, rounded) -> %.1f",
                         static_cast<double>(base_fovy), static_cast<double>(cutscene_step),
                         static_cast<int>(setting), static_cast<double>(want),
                         static_cast<double>(cutscene_fovy));
                svc_log->info(ctx, msg);
            }
        }
    } else {
        // Off, or no cutscene. Nothing is written to the demo camera, so the script's framing
        // stands; the flag only re-arms the log line for the next cutscene.
        g_demo_view_logged = false;
        if (demo == 0) {
            // Outside a cutscene nothing is tracked: a new one starts from a clean slate.
            park_watch_reset();
            g_park_logged = false;
        }
    }

    // Multiplier is 1: the game's FOV is used untouched, nothing to write.
    if (abs_f(g_scale - 1.0f) < kScaleEpsilon) {
        return HOOK_CONTINUE;
    }

    // Scale the game's own FOV. Write ONLY mFovy: mViewCache.mFovy is the game's easing state and
    // must stay the game's.
    float scaled = static_cast<float>(cam->mViewCache.mFovy) * g_scale;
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

    UiControlDesc park = UI_CONTROL_DESC_INIT;
    park.kind = UI_CONTROL_TOGGLE;
    park.label = "Guard parked characters";
    park.help_rml =
        "On by default. In cutscenes, when a character near the camera has just walked to a "
        "mark and stopped, the game framed that pose for its own lens - at a wider field of view "
        "it reads badly. This holds the field of view at the game's own for a moment when that "
        "happens, then widens again once the character moves.";
    park.binding = UI_BINDING_CONFIG_VAR;
    park.config_var = g_park_guard;
    svc_ui->pane_add_control(mod_ctx, panel, &park, nullptr);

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

    ConfigVarDesc cutscene = CONFIG_VAR_DESC_INIT;
    cutscene.name = "cutscene_fov";
    cutscene.type = CONFIG_VAR_BOOL;
    cutscene.default_bool = false;
    if (svc_config->register_var(mod_ctx, &cutscene, &g_cutscene) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register cutscene_fov setting");
    }

    ConfigVarDesc park = CONFIG_VAR_DESC_INIT;
    park.name = "cutscene_park_guard";
    park.type = CONFIG_VAR_BOOL;
    park.default_bool = true;
    if (svc_config->register_var(mod_ctx, &park, &g_park_guard) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register cutscene_park_guard setting");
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
    return MOD_OK;
}

}  // extern "C"

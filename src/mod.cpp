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
// (kEase), instead of being switched. Entering a conversation, event, first-person look, or
// cutscene eases the multiplier to 1 (the game's own FOV); leaving eases it back to the slider
// value. Shop rooms and scene changes snap, so a shop is never zoomed out even for a moment.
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
//   - FIRST-PERSON & AIMING: subjectCamera (4) and hookshotCamera (11),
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

#include <cmath>  // std::atan, std::tan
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
    // Capped at 90 (1.5x tangent scale) to prevent severe rectilinear edge stretching on 16:9/16:10.
    constexpr int64_t kFovMax = 90;
    constexpr int64_t kFovDefault = 60;  // the value that means "the game's own FOV"
    
    // Final safety clamp so wide gameplay states (e.g., Epona sprint) don't warp when scaled.
    constexpr float kHardMinFov = 15.0f;
    constexpr float kHardMaxFov = 100.0f;
    
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kDegToRad = kPi / 180.0f;
    constexpr float kRadToDeg = 180.0f / kPi;
    
    float abs_f(float v) {
        return v < 0.0f ? -v : v;
    }
    
    // Tangent-based FOV scaling: scales the projected half-plane linearly rather than raw degrees,
    // eliminating fish-eye/edge stretching as the slider increases.
    float scale_fovy_tangent(float base_fovy_deg, float scale) {
        if (base_fovy_deg <= 1.0f || base_fovy_deg >= 175.0f) {
            return base_fovy_deg;
        }
        const float half_rad = (base_fovy_deg * 0.5f) * kDegToRad;
        const float scaled_half_rad = std::atan(std::tan(half_rad) * scale);
        float result = (scaled_half_rad * 2.0f) * kRadToDeg;
        if (result < kHardMinFov) result = kHardMinFov;
        if (result > kHardMaxFov) result = kHardMaxFov;
        return result;
    }
    
    // How much of the remaining distance to the target multiplier is covered per camera update.
    // 0.3 per update is roughly a quarter of a second to settle at the game's 30 updates per second.
    constexpr float kEase = 0.3f;
    
    // Below this distance from 1.0 the multiplier counts as "off" and nothing is written.
    constexpr float kScaleEpsilon = 0.002f;
    
    // Algorythmn() values that must keep the game's own FOV. dCamera_c::Run() calls
    // engine_tbl[mCamParam.Algorythmn(style)], so the number IS the index into engine_tbl:
    //   0 letCamera, 1 chaseCamera, 2 lockonCamera, 3 talktoCamera, 4 subjectCamera, 5 fixedPosition,
    //   6 fixedFrame, 7 towerCamera, 8 rideCamera, 9 manualCamera, 10 eventCamera, 11 hookshotCamera,
    //   12 colosseumCamera, 13 observeCamera, 14 magneCamera, 15 railCamera, 16 paraRailCamera,
    //   17 oneSideCamera, ...
    constexpr int kAlgorythmTalk = 3;
    constexpr int kAlgorythmSubject = 4;
    constexpr int kAlgorythmHookshot = 11;
    constexpr int kAlgorythmOneSide = 17;
    
    // Set once the cutscene scaling has been logged for the current cutscene, so the log line does not
    // repeat every update.
    bool g_demo_view_logged = false;
    
    // Cutscene FOV steps, snapped to a short ladder so a shot never gets an odd factor.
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
        *o_scaled = scale_fovy_tangent(i_base_fovy, i_scale);
        return true;
    }
    
    // The shop hold is counted in frames, not milliseconds, so this file does not include <chrono>.
    constexpr uint32_t kShopHoldFrames = 20;
    
    ConfigVarHandle g_fov = 0;       // int, 45..90, 60 = game default
    ConfigVarHandle g_cutscene = 0;  // bool, false = cutscenes keep the game's own FOV
    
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
    
    // Undo-scaling state for main camera (mFovy).
    float g_pre_scale_fovy = 0.0f;
    float g_scaled_fovy = 0.0f;
    bool g_scale_pending = false;
    
    // Undo-scaling state for JStudio cutscene camera (dDemo_camera_c) so its true scripted FOV is
    // preserved across frames without compounding our writes.
    float g_demo_pre_scale_fovy = 0.0f;
    float g_demo_scaled_fovy = 0.0f;
    bool g_demo_scale_pending = false;
    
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
        g_shop_ever_seen = true;
        g_shop_seen_this_frame = true;
        auto* npc = mods::arg<dShopSystem_c*>(args, 0);
        mark_shop_room(ctx, static_cast<fopAc_ac_c*>(npc));
        return HOOK_CONTINUE;
    }
    
    // Runs at the start of every dCamera_c::Run(): hand the game its own FOV back, so nothing in the
    // camera engines, demo camera, or event save/restore code ever sees a value scaled by this mod.
    HookAction on_camera_run_pre(ModContext*, void* args, void*, void*) {
        auto* cam = mods::arg<dCamera_c*>(args, 0);
        if (cam != nullptr && g_scale_pending) {
            g_scale_pending = false;
            if (abs_f(static_cast<float>(cam->mFovy) - g_scaled_fovy) < 1.0f) {
                cam->mFovy = g_pre_scale_fovy;
            }
        }
        if (g_demo_scale_pending) {
            g_demo_scale_pending = false;
            if (dDemo_c::getMode() != 0) {
                dDemo_camera_c* demo_cam = dDemo_c::getCamera();
                if (demo_cam != nullptr &&
                    abs_f(static_cast<float>(demo_cam->getFovy()) - g_demo_scaled_fovy) < 1.0f) {
                    demo_cam->JSGSetProjectionFovy(g_demo_pre_scale_fovy);
                    }
            }
        }
        return HOOK_CONTINUE;
    }
    
    // Runs right before dCamera_c::bumpCheck(), i.e. right after mFovy = mViewCache.mFovy.
    HookAction on_bump_check_pre(ModContext* ctx, void* args, void* /*retval*/, void* /*userdata*/) {
        auto* cam = mods::arg<dCamera_c*>(args, 0);  // arg 0 is this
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
        const float want = static_cast<float>(setting) / static_cast<float>(kFovDefault);
        
        float target = want;
        bool cutscene_on = false;
        svc_config->get_bool(ctx, g_cutscene, &cutscene_on);
        bool snap = false;  // true: jump to the target instead of easing
        
        const uint32_t frame = static_cast<uint32_t>(cam->mFrameCounter);
        if (g_shop_seen_this_frame) {
            g_shop_seen_this_frame = false;
            g_shop_last_seen = frame;
        }
        
        if (in_shop_room() || shop_running(frame)) {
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
            g_title_view_logged = (fopAcM_SearchByName(fpcNm_TITLE_e) != nullptr);
            if (g_title_view_logged) {
                target = 1.0f;
                snap = true;
            } else if (algorithm == kAlgorythmTalk || algorithm == kAlgorythmOneSide ||
                algorithm == kAlgorythmSubject || algorithm == kAlgorythmHookshot) {
                // Conversations and first-person/aiming cameras keep the game's own FOV.
                target = 1.0f;
            if (!g_talk_view_logged) {
                g_talk_view_logged = true;
                char msg[112];
                snprintf(msg, sizeof(msg),
                         "FOV Slider: excluded camera (algorithm %d), game FOV %.1f - easing to game FOV",
                         algorithm, static_cast<double>(cam->mViewCache.mFovy));
                svc_log->info(ctx, msg);
            }
                } else {
                    g_talk_view_logged = false;
                    if (demo != 0) {
                        if (!cutscene_on) {
                            target = 1.0f;
                            snap = true;
                        }
                    } else if (dComIfGp_event_runCheck() &&
                        (is_auru(dComIfGp_event_getPt1()) || is_auru(dComIfGp_event_getPt2()) ||
                        is_auru(dComIfGp_event_getTalkPartner()) ||
                        is_auru(dComIfGp_event_getItemPartner()))) {
                        target = 1.0f;
                        } else if (scripted && staff >= 0) {
                            target = 1.0f;
                        }
                }
        }
        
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
        
        // Cutscene scaling: read the demo camera's actual scripted FOV (restored each frame in
        // on_camera_run_pre) rather than mViewCache.mFovy so tight close-up lenses keep their framing.
        if (demo != 0 && cutscene_on && !g_title_view_logged) {
            dDemo_camera_c* demo_cam = dDemo_c::getCamera();
            const float raw_demo_fovy =
            demo_cam != nullptr ? static_cast<float>(demo_cam->getFovy()) : 0.0f;
            const float base_fovy = (raw_demo_fovy >= 1.0f && raw_demo_fovy <= 175.0f)
            ? raw_demo_fovy
            : static_cast<float>(cam->mViewCache.mFovy);
            const float step = cutscene_step(want);
            g_scale = step;
            float cutscene_fovy = 0.0f;
            if (scale_demo_fovy(step, base_fovy, &cutscene_fovy) && demo_cam != nullptr) {
                g_demo_pre_scale_fovy = raw_demo_fovy;
                g_demo_scaled_fovy = cutscene_fovy;
                g_demo_scale_pending = true;
                demo_cam->JSGSetProjectionFovy(cutscene_fovy);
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
            g_demo_view_logged = false;
        }
        
        if (abs_f(g_scale - 1.0f) < kScaleEpsilon) {
            return HOOK_CONTINUE;
        }
        
        // Scale the game's own FOV using tangent scaling. Write ONLY mFovy.
        const float scaled = scale_fovy_tangent(static_cast<float>(cam->mViewCache.mFovy), g_scale);
        g_pre_scale_fovy = static_cast<float>(cam->mFovy);
        g_scaled_fovy = scaled;
        g_scale_pending = true;
        cam->mFovy = scaled;
        return HOOK_CONTINUE;
    }
    
    ModResult build_panel(ModContext*, UiElementHandle panel, void*, ModError*) {
        svc_ui->pane_add_section(mod_ctx, panel, "Field of View");
        
        UiControlDesc fov = UI_CONTROL_DESC_INIT;
        fov.kind = UI_CONTROL_NUMBER;
        fov.label = "Field of View";
        fov.help_rml =
        "45 to 90. 60 is the game's own field of view. Lower zooms in, higher zooms out, "
        "scaled from whatever the game uses in each room. Shops, conversations, and aiming "
        "cameras use the game's view.";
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
        "of view slightly while preserving shot framing. Off leaves every cutscene untouched.";
        cutscene.binding = UI_BINDING_CONFIG_VAR;
        cutscene.config_var = g_cutscene;
        svc_ui->pane_add_control(mod_ctx, panel, &cutscene, nullptr);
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
        
        UiModsPanelDesc panel = UI_MODS_PANEL_DESC_INIT;
        panel.build = build_panel;
        if (svc_ui->register_mods_panel(mod_ctx, &panel) != MOD_OK) {
            return mods::set_error(error, MOD_ERROR, "failed to register settings panel");
        }
        
        ModResult result = mods::hook::add_pre(on_bump_check_pre);
        if (result != MOD_OK) {
            return mods::set_error(
                error, result, "failed to hook dCamera_c::bumpCheck (Dusklight version mismatch?)");
        }
        
        // The other hooks are optional: each one that fails is reported and the rest still work.
        g_scale = 1.0f;
        g_scale_pending = false;
        g_demo_scale_pending = false;
        g_shop_ever_seen = false;
        g_shop_room.valid = false;
        
        if (mods::hook::add_pre(on_camera_run_pre) != MOD_OK) {
            svc_log->warn(mod_ctx,
                          "FOV Slider: could not hook dCamera_c::Run; the FOV may jump briefly after "
                          "an event");
        }
        g_shop_hook_ok = mods::hook::add_pre(on_shop_process_pre) == MOD_OK;
        if (!g_shop_hook_ok) {
            svc_log->warn(mod_ctx,
                          "FOV Slider: could not hook dShopSystem_c::shop_process; "
                          "shop rooms are still detected, the counter flow is not");
        }
        if (mods::hook::add_pre(on_shop_init_pre) != MOD_OK) {
            svc_log->warn(mod_ctx,
                          "FOV Slider: could not hook dShopSystem_c::initShopSystem; "
                          "shop rooms are only detected once a shop flow starts");
        }
        
        svc_log->info(mod_ctx, "FOV Slider loaded");
        return MOD_OK;
    }
    
    MOD_EXPORT ModResult mod_update(ModError*) {
        return MOD_OK;
    }
    
    MOD_EXPORT ModResult mod_shutdown(ModError*) {
        // Hooks and config registrations are removed by the loader.
        return MOD_OK;
    }
    
}  // extern "C"

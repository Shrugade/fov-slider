// FOV Slider: a Dusklight mod that adds a field of view setting.
//
// One setting, 45-90 degrees (vertical), default 60.
//
// How it works: this mirrors the upstream FOV slider (TwilitRealm/dusklight PR #1991). That change
// sets `mFovy = mViewCache.mFovy = <setting>` inside dCamera_c::Run(), right before it calls
// bumpCheck(). Run() calls bumpCheck() at exactly that point every frame, so we pre-hook
// dCamera_c::bumpCheck and make the same assignment. Camera position/target are untouched.
//
// Requires the `game` feature in CMakeLists.txt (FEATURES game fmt).
//
// Exclusions (the slider writes nothing in these cases, so the game's own FOV is used):
//   - cameras whose incoming FOV is far below the slider range (title screen camera),
//   - JStudio cutscenes (dDemo_c::getMode() != 0),
//   - events involving Auru,
//   - scripted event cameras while their camera script runs,
//   - SHOPS (see below).
//
// Shops: shop NPCs derive from dShopSystem_c, and the game calls dShopSystem_c::shop_process every
// frame while the shop's message flow is running. We pre-hook it and remember the time. While that
// was within the last 300 ms, a shop is in charge and the slider stays out of the way.
//
// Fallback: if that hook cannot be installed, we fall back to treating the talk camera as a shop.
// dCamera_c::talktoCamera is entry 3 of dCamera_c::engine_tbl (letCamera 0, chaseCamera 1,
// lockonCamera 2, talktoCamera 3, subjectCamera 4, ...), so its algorithm number is 3. The fallback
// also affects ordinary NPC conversations, which is why it is only used when needed.

#include "mods/service.hpp"
#include "mods/svc/config.h"
#include "mods/svc/hook.h"
#include "mods/svc/hook.hpp"
#include "mods/svc/log.h"
#include "mods/svc/ui.h"

#include "d/d_camera.h"  // dCamera_c
#include "d/d_com_inf_game.h"  // dComIfGp_event_*
#include "d/d_demo.h"  // dDemo_c::getMode
#include "d/d_cam_param.h"  // dCamParam_c: style ID, Algorythmn, Fovy
#include "d/d_shop_system.h"  // dShopSystem_c
#include "f_op/f_op_actor_mng.h"  // fopAcM_GetProfName
#include "f_pc/f_pc_name.h"  // fpcNm_NPC_RAFREL_e

#include <chrono>
#include <cstdint>
#include <cstdio>  // snprintf

DEFINE_MOD();  // once, in exactly one translation unit
IMPORT_SERVICE(LogService, svc_log);
IMPORT_SERVICE(ConfigService, svc_config);
IMPORT_SERVICE(HookService, svc_hook);
IMPORT_SERVICE(UiService, svc_ui);

DEFINE_HOOK(&dCamera_c::bumpCheck, CameraBumpCheck);
DEFINE_HOOK(&dShopSystem_c::shop_process, ShopProcess);

namespace {

constexpr int64_t kFovMin = 45;
constexpr int64_t kFovMax = 90;
constexpr int64_t kFovDefault = 60;

// Index of dCamera_c::talktoCamera in dCamera_c::engine_tbl (used only as a fallback).
constexpr int kAlgorythmTalk = 3;

using Clock = std::chrono::steady_clock;
constexpr auto kShopHold = std::chrono::milliseconds(300);

ConfigVarHandle g_fov = 0;  // int, vertical FOV in degrees

Clock::time_point g_shop_last_seen{};
bool g_shop_ever_seen = false;
bool g_shop_hook_ok = false;
bool g_shop_view_logged = false;  // so the log says it once, not every frame

bool shop_running() {
    return g_shop_ever_seen && (Clock::now() - g_shop_last_seen) < kShopHold;
}

// True if the actor is Auru (internal name "Rafrel").
bool is_auru(fopAc_ac_c* actor) {
    return actor != nullptr && fopAcM_GetProfName(actor) == fpcNm_NPC_RAFREL_e;
}

// True while an event owns the camera (the same test the game uses to switch to its "Event" type).
bool is_scripted_camera(dCamera_c* cam) {
    return dComIfGp_evmng_cameraPlay() != 0 || cam->chkFlag(0x20000000);
}

// Runs every frame while a shop's message flow is executing.
HookAction on_shop_process_pre(ModContext*, void*, void*, void*) {
    g_shop_last_seen = Clock::now();
    g_shop_ever_seen = true;
    return HOOK_CONTINUE;
}

// Runs right before dCamera_c::bumpCheck(), i.e. at the same point the upstream patch sets the FOV.
HookAction on_bump_check_pre(ModContext* ctx, void* args, void* /*retval*/, void* /*userdata*/) {
    auto* cam = mods::arg<dCamera_c*>(args, 0);  // arg 0 is `this`
    if (cam == nullptr) {
        return HOOK_CONTINUE;
    }

    int64_t fov = kFovDefault;
    svc_config->get_int(ctx, g_fov, &fov);
    if (fov < kFovMin) fov = kFovMin;
    if (fov > kFovMax) fov = kFovMax;

    // Shops keep the game's own FOV.
    const int algorithm = cam->mCamParam.Algorythmn();
    const bool shop = shop_running() || (!g_shop_hook_ok && algorithm == kAlgorythmTalk);
    if (shop) {
        if (!g_shop_view_logged) {
            g_shop_view_logged = true;
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "FOV Slider: shop view (%s), camera algorithm %d, style %d, game FOV %.1f - "
                     "slider off",
                     shop_running() ? "shop_process" : "talk-camera fallback", algorithm,
                     cam->mCamStyle, static_cast<double>(cam->mFovy));
            svc_log->info(ctx, msg);
        }
        return HOOK_CONTINUE;
    }

    if (g_shop_view_logged) {
        g_shop_view_logged = false;
        svc_log->info(ctx, "FOV Slider: back on the slider");
    }

    // Cameras whose incoming FOV is far below the slider range (title screen) are left alone.
    if (static_cast<float>(cam->mFovy) < static_cast<float>(kFovMin) - 5.0f) {
        return HOOK_CONTINUE;
    }

    // Scripted story cutscenes (JStudio demos): dDemo_c::getMode() is 0 when none is active.
    if (dDemo_c::getMode() != 0) {
        return HOOK_CONTINUE;
    }

    // Events involving Auru.
    if (dComIfGp_event_runCheck() &&
        (is_auru(dComIfGp_event_getPt1()) || is_auru(dComIfGp_event_getPt2()) ||
         is_auru(dComIfGp_event_getTalkPartner()) || is_auru(dComIfGp_event_getItemPartner()))) {
        return HOOK_CONTINUE;
    }

    // Scripted event cameras keep their own FOV, but only while their camera script is running.
    if (is_scripted_camera(cam) && cam->mEventData.mStaffIdx >= 0) {
        return HOOK_CONTINUE;
    }

    cam->mFovy = static_cast<f32>(fov);
    cam->mViewCache.mFovy = static_cast<f32>(fov);

    return HOOK_CONTINUE;
}

ModResult build_panel(ModContext*, UiElementHandle panel, void*, ModError*) {
    svc_ui->pane_add_section(mod_ctx, panel, "Field of View");

    UiControlDesc fov = UI_CONTROL_DESC_INIT;
    fov.kind = UI_CONTROL_NUMBER;
    fov.label = "Field of View";
    fov.help_rml =
        "Vertical field of view in degrees (45 to 90). 60 is the default.";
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

    // The shop hook is optional: without it we fall back to the talk camera check.
    g_shop_ever_seen = false;
    g_shop_hook_ok = mods::hook::add_pre<ShopProcess>(on_shop_process_pre) == MOD_OK;
    if (!g_shop_hook_ok) {
        svc_log->warn(mod_ctx,
                      "FOV Slider: could not hook dShopSystem_c::shop_process; "
                      "using the talk camera as the shop check");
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

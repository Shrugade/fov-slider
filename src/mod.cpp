// FOV Slider: a Dusklight mod that adds a field of view setting.
//
// One setting, 45-90 degrees (vertical), default 60.
//
// How it works: this mirrors the upstream FOV slider (TwilitRealm/dusklight PR #1991). That change
// sets `mFovy = mViewCache.mFovy = <setting>` inside dCamera_c::Run(), right before it calls
// bumpCheck(). Run() calls bumpCheck() at exactly that point every frame, so we pre-hook
// dCamera_c::bumpCheck and make the same assignment. The camera's FOV is then stored and
// interpolated by the game like any other camera value, and camera position/target are untouched,
// so the camera keeps following Link exactly as in vanilla.
//
// Requires the `game` feature in CMakeLists.txt (FEATURES game fmt).
//
// Cameras whose incoming FOV is well below the slider range (e.g. the ~26 degree title screen
// camera) are left alone. Gameplay eases toward our value, so it always sits inside the range.
//
// Shop views are excluded completely, and they are recognised by what they are rather than by the
// word "shop": a counter view is a talk camera driven by the game's event system, and the shop
// counter's own camera data is a talk style ("TT01") with a fixed map-tool FOV. Three things switch
// the slider off:
//
//  1. a camera event is playing (dComIfGp_evmng_cameraPlay(), or the camera's 0x20000000 flag) and
//     the event's camera script is running (mEventData.mStaffIdx >= 0). The counter view, the
//     shopkeeper's greeting, cutscenes and every other scripted camera go through here;
//  2. the style in charge is a talk style (ID 'TT01') or the map-tool camera with a fixed FOV;
//  3. the stage is an interior (ST_ROOM), the only stage type that has counters.
//
// While any of them holds the hook writes nothing at all, so the camera keeps the FOV the game
// gives it, easing included. Turning it off only for the frames the counter camera was up was not
// enough: that camera eases toward its own value, so any frame we wrote into made the view drift
// back and never settle.
//
// The mod writes a line to the log when it switches off and when it comes back, so a shop that
// still looks wrong can be reported from the log.

#include "mods/service.hpp"
#include "mods/svc/config.h"
#include "mods/svc/hook.h"
#include "mods/svc/hook.hpp"
#include "mods/svc/log.h"
#include "mods/svc/ui.h"

#include "d/d_camera.h"  // dCamera_c
#include "d/d_com_inf_game.h"  // dComIfGp_event_*
#include "d/d_demo.h"  // dDemo_c::getMode
#include "d/d_stage.h"  // dComIfGp_getStage, dStage_stagInfo_GetSTType, ST_ROOM
#include "d/d_cam_param.h"  // dCamParam_c: style ID, Algorythmn, Fovy
#include "f_op/f_op_actor_mng.h"  // fopAcM_GetProfName
#include "f_pc/f_pc_name.h"  // fpcNm_NPC_RAFREL_e

#include <cstdint>
#include <cstdio>  // snprintf

DEFINE_MOD();  // once, in exactly one translation unit
IMPORT_SERVICE(LogService, svc_log);
IMPORT_SERVICE(ConfigService, svc_config);
IMPORT_SERVICE(HookService, svc_hook);
IMPORT_SERVICE(UiService, svc_ui);

DEFINE_HOOK(&dCamera_c::bumpCheck, CameraBumpCheck);

namespace {

constexpr int64_t kFovMin = 45;
constexpr int64_t kFovMax = 90;
constexpr int64_t kFovDefault = 60;

ConfigVarHandle g_fov = 0;  // int, vertical FOV in degrees

// So the log says once, not every frame, whether a shop camera is being skipped.
bool g_shop_view_logged = false;

// True if the actor is Auru (internal name "Rafrel").
bool is_auru(fopAc_ac_c* actor) {
    return actor != nullptr && fopAcM_GetProfName(actor) == fpcNm_NPC_RAFREL_e;
}

// True while the game is driving the camera from a scripted camera event: cutscenes, and the
// camera each shop sets up when you step up to a counter.
//
// This is the test the game itself uses to decide that an event owns the camera
// (dCamera_c::Run(), dCamera_c::init() and dCamera_c::nextType() all check these two flags), and
// when it is true the camera switches to its dedicated "Event" type. Those cameras place
// themselves and pick their own FOV, so ours must not be written over the top of them.
//
// Checked on the camera rather than through dComIfGp_evmng_cameraPlay() on its own: the second
// flag (0x20000000) is the case where the event camera is still being held after the event
// manager has let go, and the game treats both the same way.
bool is_scripted_camera(dCamera_c* cam) {
    return dComIfGp_evmng_cameraPlay() != 0 || cam->chkFlag(0x20000000);
}

// True while an event's camera script is actually driving the camera (the counter view, the
// shopkeeper greeting, cutscenes). mStaffIdx is -1 whenever no camera action is running.
bool is_event_camera_running(dCamera_c* cam) {
    return is_scripted_camera(cam) && cam->mEventData.mStaffIdx >= 0;
}

// True when the style in charge is a talk camera or a fixed-FOV map-tool camera: the two shapes a
// shop counter view takes. 'TT01' is the talk style (dCamera_c::talktoEvCamera falls back to it),
// and the map-tool camera carries its own FOV in the stage/room data.
bool is_talk_or_fixed_style(dCamera_c* cam) {
    const int style = cam->mCamStyle;
    if (style < 0 || style >= cam->mCamParam.mStyleNum) {
        return false;
    }

    if (cam->mCamParam.Id(style) == 'TT01') {
        return true;
    }

    // A map-tool camera that pinned its own FOV (Fovy() != 0) owns that value; ours would fight it.
    return cam->mCamParam.Fovy() != 0;
}

// True in a shop or other interior room stage (ST_ROOM): the only stage type with counters.
bool is_shop_stage() {
    dStage_dt_c* stage_dt = dComIfGp_getStage();
    if (stage_dt == nullptr) {
        return false;
    }

    stage_stag_info_class* stag_info = stage_dt->getStagInfo();
    if (stag_info == nullptr) {
        return false;
    }

    return dStage_stagInfo_GetSTType(stag_info) == ST_ROOM;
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

    // Shop views switch the slider off entirely: no write at all, so the camera keeps whatever FOV
    // the game gives it, easing included. See the note at the top of the file for the three tests.
    if (is_event_camera_running(cam) || is_talk_or_fixed_style(cam) || is_shop_stage()) {
        if (!g_shop_view_logged) {
            g_shop_view_logged = true;
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "FOV Slider: shop view (ST_ROOM %d, event cam %d, staff %d, style %d, "
                     "style id %08x, map fov %d) - slider off",
                     is_shop_stage() ? 1 : 0, is_event_camera_running(cam) ? 1 : 0,
                     cam->mEventData.mStaffIdx, cam->mCamStyle,
                     static_cast<unsigned>(cam->mCamParam.Id(cam->mCamStyle)),
                     static_cast<int>(cam->mCamParam.Fovy()));
            svc_log->info(ctx, msg);
        }
        return HOOK_CONTINUE;
    }

    if (g_shop_view_logged) {
        g_shop_view_logged = false;
        svc_log->info(ctx, "FOV Slider: out of the shop view - slider on again");
    }

    const float seen = static_cast<float>(cam->mFovy);

    // Gameplay eases toward our value, so it always sits inside the slider range. The title screen
    // camera (~26 degrees) is far below it; leave such cameras alone.
    if (seen < static_cast<float>(kFovMin) - 5.0f) {
        return HOOK_CONTINUE;
    }

    // Don't touch the camera during scripted story cutscenes (JStudio demos). dDemo_c::getMode() is
    // 0 when no demo is active, so any other value means a cutscene is playing or ending. Ordinary
    // events such as NPC conversations are not affected.
    if (dDemo_c::getMode() != 0) {
        return HOOK_CONTINUE;
    }

    // Also leave events involving Auru alone (his conversations and the Auru's Memo hand-over).
    if (dComIfGp_event_runCheck() &&
        (is_auru(dComIfGp_event_getPt1()) || is_auru(dComIfGp_event_getPt2()) ||
         is_auru(dComIfGp_event_getTalkPartner()) || is_auru(dComIfGp_event_getItemPartner()))) {
        return HOOK_CONTINUE;
    }

    // Cutscenes and other scripted cameras keep their own FOV: leave it as the game set it.
    if (is_scripted_camera(cam)) {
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

    svc_log->info(mod_ctx, "FOV Slider loaded");
    return MOD_OK;
}

MOD_EXPORT ModResult mod_update(ModError*) { return MOD_OK; }

MOD_EXPORT ModResult mod_shutdown(ModError*) {
    // Hooks and config registrations are removed by the loader.
    return MOD_OK;
}

}  // extern "C"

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
// Shop views are excluded completely. Recognising one by a flag or a style ID did not work: the
// event flags and the talk style are the same ones a town interior, a cutscene and an ordinary
// conversation use, so every one of those lost the slider too. Comparing the requested FOV did not
// work either: a field camera eases its FOV a fraction per frame, so during any zoom its request
// sits below the slider for a while and the comparison switched the slider off in the field.
//
// What a shop view actually is: the engine dCamera_c::talktoCamera, the one the counter and the
// shopkeeper's greeting run on. Run() calls it through engine_tbl[mCamParam.Algorythmn(mCamStyle)],
// and that algorithm number is on the camera at the moment we are called. A field camera is
// algorithm 0 (letCamera), a chase camera 1; the counter view is 14 or 15. So the slider is off
// for the talk engines and on for everything else, which is a property of the camera in charge
// rather than of the stage, the flags or the numbers it happens to want this frame.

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

// Style algorithms that mean dCamera_c::talktoCamera: the shop counter view and the shopkeeper's
// greeting. engine_tbl is indexed by this number in dCamera_c::Run().
constexpr int kAlgorythmTalkA = 14;
constexpr int kAlgorythmTalkB = 15;

ConfigVarHandle g_fov = 0;  // int, vertical FOV in degrees

// So the log says once, not every frame, whether a shop camera is being skipped.
bool g_shop_view_logged = false;

// True if the actor is Auru (internal name "Rafrel").
bool is_auru(fopAc_ac_c* actor) {
    return actor != nullptr && fopAcM_GetProfName(actor) == fpcNm_NPC_RAFREL_e;
}

// True while an event owns the camera. On its own this is far too broad to switch the slider off:
// it is set in ordinary interiors and during conversations. Callers combine it with a check that
// an event camera script is actually running.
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

    // Shop views switch the slider off entirely: the talk engine owns the camera and the FOV it
    // set (85 down to 35 degrees across the counter), so nothing of ours is written.
    const int algorithm = cam->mCamParam.Algorythmn();
    if (algorithm == kAlgorythmTalkA || algorithm == kAlgorythmTalkB) {
        if (!g_shop_view_logged) {
            g_shop_view_logged = true;
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "FOV Slider: talk engine %d in charge (style %d, style id %08x, type %d, "
                     "mode %d) - slider off",
                     algorithm, cam->mCamStyle,
                     static_cast<unsigned>(cam->mCamParam.Id(cam->mCamStyle)), cam->Type(),
                     cam->Mode());
            svc_log->info(ctx, msg);
        }
        return HOOK_CONTINUE;
    }

    if (g_shop_view_logged) {
        g_shop_view_logged = false;
        svc_log->info(ctx, "FOV Slider: back on the slider");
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

    // Cutscenes and other scripted cameras keep their own FOV, but only while their camera script
    // is actually running (mEventData.mStaffIdx >= 0). The bare "an event is playing" flag is also
    // set in ordinary interiors and while talking to people, which is what took the slider out of
    // the rest of the game.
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

    svc_log->info(mod_ctx, "FOV Slider loaded");
    return MOD_OK;
}

MOD_EXPORT ModResult mod_update(ModError*) { return MOD_OK; }

MOD_EXPORT ModResult mod_shutdown(ModError*) {
    // Hooks and config registrations are removed by the loader.
    return MOD_OK;
}

}  // extern "C"

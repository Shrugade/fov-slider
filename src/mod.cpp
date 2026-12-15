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
// conversation use, so every one of those lost the slider too. A shop view is instead recognised
// by what it does: it frames the counter at a fixed spot and asks for a narrow FOV of its own
// (talktoCamera runs 85 down to 35 degrees), and the value it asks for is written into the view
// cache before Run() hands the camera to us.
//
// So the hook compares. If the FOV the game just asked for is well below what the slider is set
// to, the camera in charge owns that number and we leave it alone. Otherwise the slider is
// applied as usual. That covers the counter view and the shopkeeper's greeting wherever they are,
// and leaves field gameplay, dungeons, cutscenes and ordinary NPC conversations on the slider.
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

// How much narrower than the slider a camera's own request has to be before we treat the number as
// the camera's own. Field gameplay eases toward the slider value, so it never drops this far below
// it; a shop view asks for 35-50 degrees against a slider of 60 and above.
constexpr float kNarrowMargin = 10.0f;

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

    // The FOV the camera in charge just asked for, before we overwrite it. Run() sets this from
    // the style's own engine a few instructions before it calls bumpCheck().
    const float asked = static_cast<float>(cam->mViewCache.mFovy);

    // A shop view (counter view, shopkeeper greeting) asks for a narrow FOV of its own. Anything
    // that wants noticeably less than the slider value is owning that number: leave it alone.
    //
    // This is what keeps the slider out of shops without also keeping it out of the field: the
    // event flags and the talk style a shop view uses are the same ones ordinary interiors,
    // cutscenes and conversations use, so those tests switched the slider off everywhere.
    const float slider = static_cast<float>(fov);
    const float narrow = slider - kNarrowMargin;
    if (asked > 0.0f && asked < narrow) {
        if (!g_shop_view_logged) {
            g_shop_view_logged = true;
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "FOV Slider: camera owns its FOV (asked %.1f, slider %.1f, style %d, "
                     "style id %08x) - slider off",
                     static_cast<double>(asked), static_cast<double>(slider), cam->mCamStyle,
                     static_cast<unsigned>(cam->mCamParam.Id(cam->mCamStyle)));
            svc_log->info(ctx, msg);
        }
        return HOOK_CONTINUE;
    }

    if (g_shop_view_logged) {
        g_shop_view_logged = false;
        svc_log->info(ctx, "FOV Slider: back on the slider");
    }

    // The title screen camera (~26 degrees) is far below the slider range for the same reason;
    // the test above already covers it.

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

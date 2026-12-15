// FOV Slider: a Dusklight mod that adds a field of view setting.
//
// Mirrors the behavior of the in-progress upstream FOV slider (TwilitRealm/dusklight PR #1991):
// one setting, 45-90 degrees, default 60, applied everywhere.
//
// Service-only mod (no game-code hooks). It registers a camera operator (CameraService 1.1) that
// overrides the main camera's vertical FOV every frame, plus a settings panel under
// Mods > FOV Slider. Disable the mod to return to the game's own FOV.

#include "mods/service.hpp"
#include "mods/svc/camera.h"
#include "mods/svc/config.h"
#include "mods/svc/log.h"
#include "mods/svc/ui.h"

#include <cstdint>

DEFINE_MOD();  // once, in exactly one translation unit
IMPORT_SERVICE(LogService, svc_log);
IMPORT_SERVICE(ConfigService, svc_config);
IMPORT_SERVICE(CameraService, svc_camera);
IMPORT_SERVICE(UiService, svc_ui);

namespace {

constexpr int64_t kFovMin = 45;
constexpr int64_t kFovMax = 90;
constexpr int64_t kFovDefault = 60;

ConfigVarHandle g_fov = 0;  // int, vertical FOV in degrees
CameraOperatorHandle g_operator = 0;

// Runs on the game thread every frame for the main camera. `state` starts out holding the game's
// own eye/center/fovy; we replace only fovy and return true so the rest is kept as-is.
bool operate_camera(ModContext* ctx, CameraOperatorState* state, void*) {
    int64_t fov = kFovDefault;
    svc_config->get_int(ctx, g_fov, &fov);
    if (fov < kFovMin) fov = kFovMin;
    if (fov > kFovMax) fov = kFovMax;
    state->fovy = static_cast<float>(fov);
    return true;
}

ModResult build_panel(ModContext*, UiElementHandle panel, void*, ModError*) {
    svc_ui->pane_add_section(mod_ctx, panel, "Field of View");

    UiControlDesc fov = UI_CONTROL_DESC_INIT;
    fov.kind = UI_CONTROL_NUMBER;
    fov.label = "Field of View";
    fov.help_rml =
        "Vertical field of view in degrees (45 to 90). 60 is the default. "
        "Applies in gameplay and cutscenes.";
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

    CameraOperatorDesc op = CAMERA_OPERATOR_DESC_INIT;
    op.debug_name = "fov_slider";
    op.priority = 0;
    op.operate = operate_camera;
    if (svc_camera->register_camera_operator(mod_ctx, &op, &g_operator) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register camera operator");
    }

    svc_log->info(mod_ctx, "FOV Slider loaded");
    return MOD_OK;
}

MOD_EXPORT ModResult mod_update(ModError*) { return MOD_OK; }

MOD_EXPORT ModResult mod_shutdown(ModError*) {
    // The loader also cleans these up, but being explicit is harmless.
    if (g_operator != 0) {
        svc_camera->unregister_camera_operator(mod_ctx, g_operator);
        g_operator = 0;
    }
    return MOD_OK;
}

}  // extern "C"

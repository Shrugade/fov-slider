// FOV Slider: a Dusklight mod that adds an adjustable field of view.
//
// Service-only mod (no game-code hooks), so it stays compatible across Dusklight versions.
// It registers a camera operator (CameraService 1.1) that rewrites the main camera's vertical
// FOV each frame, and a settings panel (UiService) under Mods > FOV Slider.
//
// Two modes:
//   Offset (default): adds N degrees to whatever FOV the game wants. Scripted zooms, aiming and
//                     cutscenes keep working, just wider/narrower. 0 = vanilla, and the operator
//                     steps aside entirely so other camera mods are unaffected.
//   Fixed:            forces one vertical FOV everywhere, including cutscenes and aiming.

#include "mods/service.hpp"
#include "mods/svc/camera.h"
#include "mods/svc/config.h"
#include "mods/svc/log.h"
#include "mods/svc/ui.h"

#include <algorithm>
#include <cstdint>

DEFINE_MOD();  // once, in exactly one translation unit
IMPORT_SERVICE(LogService, svc_log);
IMPORT_SERVICE(ConfigService, svc_config);
IMPORT_SERVICE(CameraService, svc_camera);
IMPORT_SERVICE(UiService, svc_ui);

namespace {

constexpr int64_t kFixedMin = 30;
constexpr int64_t kFixedMax = 120;
constexpr int64_t kFixedDefault = 60;

constexpr int64_t kOffsetMin = -30;
constexpr int64_t kOffsetMax = 60;

// Final safety clamp so a bad value can never produce a degenerate projection.
constexpr float kHardMinFov = 10.0f;
constexpr float kHardMaxFov = 150.0f;

ConfigVarHandle g_fixedMode = 0;  // bool
ConfigVarHandle g_fixedFov = 0;   // int, degrees
ConfigVarHandle g_fovOffset = 0;  // int, degrees

CameraOperatorHandle g_operator = 0;

// Runs on the game thread every frame for the main camera. `state` starts out holding the game's
// own eye/center/fovy; returning false leaves the camera untouched.
bool operate_camera(ModContext* ctx, CameraOperatorState* state, void*) {
    bool fixed = false;
    int64_t fixedFov = kFixedDefault;
    int64_t offset = 0;
    svc_config->get_bool(ctx, g_fixedMode, &fixed);
    svc_config->get_int(ctx, g_fixedFov, &fixedFov);
    svc_config->get_int(ctx, g_fovOffset, &offset);

    float target;
    if (fixed) {
        target = static_cast<float>(fixedFov);
    } else {
        if (offset == 0) {
            return false;  // vanilla: don't claim the camera
        }
        target = state->fovy + static_cast<float>(offset);
    }

    state->fovy = std::clamp(target, kHardMinFov, kHardMaxFov);
    return true;
}

bool is_fixed_mode(ModContext* ctx, void*) {
    bool fixed = false;
    svc_config->get_bool(ctx, g_fixedMode, &fixed);
    return fixed;
}

bool offset_disabled(ModContext* ctx, void* user) { return is_fixed_mode(ctx, user); }
bool fixed_disabled(ModContext* ctx, void* user) { return !is_fixed_mode(ctx, user); }

ModResult build_panel(ModContext*, UiElementHandle panel, void*, ModError*) {
    svc_ui->pane_add_section(mod_ctx, panel, "Field of View");

    UiControlDesc offset = UI_CONTROL_DESC_INIT;
    offset.kind = UI_CONTROL_NUMBER;
    offset.label = "FOV Offset";
    offset.help_rml =
        "Degrees added to the game's own vertical FOV. 0 is vanilla. "
        "Cutscenes and aiming zoom keep working.";
    offset.binding = UI_BINDING_CONFIG_VAR;
    offset.config_var = g_fovOffset;
    offset.min = kOffsetMin;
    offset.max = kOffsetMax;
    offset.step = 1;
    offset.suffix = "\xC2\xB0";  // degree sign (UTF-8)
    offset.is_disabled = offset_disabled;
    svc_ui->pane_add_control(mod_ctx, panel, &offset, nullptr);

    UiControlDesc fixed = UI_CONTROL_DESC_INIT;
    fixed.kind = UI_CONTROL_TOGGLE;
    fixed.label = "Fixed FOV";
    fixed.help_rml =
        "Force one vertical FOV everywhere, including cutscenes and item aiming. "
        "Overrides the offset above.";
    fixed.binding = UI_BINDING_CONFIG_VAR;
    fixed.config_var = g_fixedMode;
    svc_ui->pane_add_control(mod_ctx, panel, &fixed, nullptr);

    UiControlDesc fov = UI_CONTROL_DESC_INIT;
    fov.kind = UI_CONTROL_NUMBER;
    fov.label = "Vertical FOV";
    fov.help_rml = "Vertical field of view used when Fixed FOV is on.";
    fov.binding = UI_BINDING_CONFIG_VAR;
    fov.config_var = g_fixedFov;
    fov.min = kFixedMin;
    fov.max = kFixedMax;
    fov.step = 1;
    fov.suffix = "\xC2\xB0";
    fov.is_disabled = fixed_disabled;
    svc_ui->pane_add_control(mod_ctx, panel, &fov, nullptr);

    return MOD_OK;
}

}  // namespace

extern "C" {

MOD_EXPORT ModResult mod_initialize(ModError* error) {
    ConfigVarDesc desc = CONFIG_VAR_DESC_INIT;

    desc.name = "fixedMode";
    desc.type = CONFIG_VAR_BOOL;
    desc.default_bool = false;
    if (svc_config->register_var(mod_ctx, &desc, &g_fixedMode) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register fixedMode");
    }

    desc = CONFIG_VAR_DESC_INIT;
    desc.name = "fixedFov";
    desc.type = CONFIG_VAR_INT;
    desc.default_int = kFixedDefault;
    if (svc_config->register_var(mod_ctx, &desc, &g_fixedFov) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register fixedFov");
    }

    desc = CONFIG_VAR_DESC_INIT;
    desc.name = "fovOffset";
    desc.type = CONFIG_VAR_INT;
    desc.default_int = 0;
    if (svc_config->register_var(mod_ctx, &desc, &g_fovOffset) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register fovOffset");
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

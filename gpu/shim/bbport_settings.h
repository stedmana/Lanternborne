// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: user settings changed at run time from the in-game menu (bbport_overlay.h) and kept
// in bbport.ini (BB_CONFIG overrides the path). Environment variables override the file at
// start. Readers load the atomics every frame; writers are the menu and Load().

#pragma once

#include <atomic>
#include <cstdlib>

namespace BbSettings {

enum Upscaler : int { UpscalerOff = 0, UpscalerFsr3 = 1, UpscalerFsr4 = 2, UpscalerFsr411 = 3,
                      UpscalerTaa = 4, UpscalerDlss = 5, UpscalerGsr2 = 6, UpscalerCount };
/// FSR 4 v07 or FSR 4.1.1: the same inputs, settings and placement in the frame.
inline bool IsFsr4(int upscaler) {
    return upscaler == UpscalerFsr4 || upscaler == UpscalerFsr411;
}
/// Qualcomm's Snapdragon Game Super Resolution 2 (vk_gsr2): scaled presets like FSR 3.1.
inline bool IsGsr2(int upscaler) {
    return upscaler == UpscalerGsr2;
}
inline bool IsExternalUpscaler(int upscaler) {
    return IsFsr4(upscaler) || upscaler == UpscalerDlss || IsGsr2(upscaler);
}
// Potato (x4) is for FSR 3.1 and GSR 2 only; with another upscaler it renders as Ultra Performance (RenderPreset).
enum Preset : int { NativeAA = 0, Quality, Balanced, Performance, UltraPerformance, Potato, PresetCount };
enum DebugView : int { DebugNone = 0, DebugReactive = 1, DebugMotion = 2, DebugViewCount };
enum class MenuLanguage { English, Russian };
inline constexpr float MipBiasMin = -2.0f, MipBiasMax = 1.0f;

/// Game effects switched by the community patches at start (patches.py EFFECTS): ini key,
/// menu label, default (the game's own behaviour).
struct Effect {
    const char* key;
    const char* label;
    const char* label_ru;
    bool default_on;
};
inline constexpr Effect Effects[] = {
    {"effect_chromatic_aberration", "Chromatic aberration", "Хроматическая аберрация", true},
    {"effect_dof", "Depth of field (DoF)", "Глубина резкости (DoF)", true},
    {"effect_motion_blur", "Motion blur", "Размытие в движении", true},
    {"effect_ssao", "Ambient occlusion (SSAO)", "Затенение SSAO", true},
    {"effect_game_aa", "Game's own anti-aliasing", "Собственное сглаживание игры", true},
    {"effect_dynamic_shadows", "Shadows from dynamic lights", "Тени от динамических источников", true},
    {"effect_ssr", "Screen-space reflections (not in original game)", "Отражения SSR (не было в игре)", false},
    {"skip_intro", "Skip startup intros", "Пропуск заставок при запуске", false},
    {"debug_camera", "Free camera (Cross + L3)", "Свободная камера (Cross + L3)", false},
    {"debug_menu", "Debug menu (requires font files)", "Debug menu (нужны файлы шрифтов)", false},
};
inline constexpr int EffectCount = int(sizeof(Effects) / sizeof(Effects[0]));
/// Live output resolutions: the upscaler's output and the UI host targets.
inline constexpr int OutputWidths[] = {1280, 1920, 2560, 3840};
inline constexpr int OutputHeights[] = {720, 1080, 1440, 2160};
inline constexpr int OutputCount = 4;
inline constexpr int OutputDefault = 1; ///< 1920x1080, the game's own size

struct Values {
    std::atomic<MenuLanguage> menu_language{MenuLanguage::Russian};
    std::atomic<int> upscaler{UpscalerFsr3};
    std::atomic<int> preset{NativeAA};
    std::atomic<bool> sharpen{true};
    std::atomic<float> sharpness{0.3f};
    std::atomic<bool> jitter{true};
    std::atomic<bool> reactive{false};
    std::atomic<bool> object_motion{true};
    std::atomic<float> reactive_scale{1.0f};
    std::atomic<float> reactive_threshold{0.2f};
    std::atomic<float> reactive_max{0.9f};
    std::atomic<int> debug_view{DebugNone};
    std::atomic<bool> show_fps{false};
    /// The settings menu's position (fraction of the screen), -1 until it is moved.
    std::atomic<float> menu_x{-1.0f}, menu_y{-1.0f};
    // FSR 4 checks (menu): the provider's auto exposure, the jitter sign it is given.
    std::atomic<bool> fsr4_auto_exposure{true};
    std::atomic<bool> fsr4_invert_jitter{false};
    std::atomic<int> active_render_width{1920}, active_render_height{1080};
    /// Applied at start (patches.py); the menu shows when a restart is needed.
    std::atomic<bool> effects[EffectCount]{};
    std::atomic<int> model_lod{0}; ///< -2 highest .. 2 lowest, 0 the game's
    /// Model LOD distance, percent of the game's (25 .. 100): every model drops to a lower detail level at this share of
    /// its own distance; near models keep full detail (bbport_lantern_hooks.cpp, a data write at start).
    std::atomic<int> model_lod_range{100};
    /// The sun shadow cascades' distances x this (0.25 .. 2, 1 the game's; Lantern Engine graphics.cpp). Live, through a
    /// native hook slot (bbport_lantern_hooks.cpp); bbport.ini shadow_distance, BB_SHADOW_DISTANCE.
    std::atomic<float> shadow_distance{1.0f};
    /// Texture LOD bias added to the upscaler's scene bias (Lantern Engine F93; -2 sharper .. 1 blurrier, 0 none).
    /// Only while a temporal upscaler other than TAA runs. bbport.ini mip_bias, BB_MIP_BIAS.
    std::atomic<float> mip_bias{0.0f};
    /// Set when the renderer hook slot is in (bbport_lantern_hooks.cpp): turning motion blur, SSAO or the game's AA off
    /// applies at once (they are switched per view); turning one on that started off still needs a restart.
    std::atomic<bool> live_effects{false};
    std::atomic<int> output_res{OutputDefault}; ///< index into OutputWidths
    /// Live resolution and preset changes (run.sh): 0 off by default (startup patch, fastest
    /// on the Steam Deck and older GPUs), -1 auto (strong discrete GPUs), 1 on. On restart.
    std::atomic<int> live_resolution{0};
    /// Why FSR 4 cannot run (assets, device features), or null. Set by the renderer.
    std::atomic<const char*> fsr4_problem{nullptr};
    std::atomic<bool> fsr4_supported{false}, fsr411_supported{false};
    /// DLSS (gpu/dlss_bridge, NVIDIA RTX) is ready, or why not (null before the device exists).
    std::atomic<bool> dlss_supported{false};
    std::atomic<const char*> dlss_problem{nullptr};

    /// Startup settings for the explicit BB_RENDER_RES compatibility patch only.
    int startup_preset = NativeAA;
    int startup_upscaler = UpscalerFsr3;
    bool startup_object_motion = true;
    bool startup_effects[EffectCount]{};
    int startup_model_lod = 0;
    int startup_model_lod_range = 100;
    int startup_output_res = OutputDefault;
    int startup_live_resolution = 0;
};

Values& Get();

/// Low latency (Lantern Engine; BB_LOW_LATENCY=1, bbport.ini low_latency=1; off by default): at most
/// one flip queued, the flip reported done after its present, and no submissions ahead of the
/// previous frame (BB_SUBMIT_AHEAD 0 unless set). Read once, at start.
inline bool LowLatency() {
    static const bool on = [] {
        const char* v = std::getenv("BB_LOW_LATENCY");
        return v && v[0] == '1';
    }();
    return on;
}
/// Localized overlay text; the Language selector itself stays in English.
const char* MenuText(const char* english, const char* russian);

/// Reads the file, then the environment overrides. Called once at start.
void Load();
/// Checks the loaded choice before the first frame; unsupported FSR 4 uses FSR 3.1.
void ConfigureUpscalerSupport(bool fsr4, bool fsr411);
/// After device creation: DLSS availability; a DLSS setting falls back to FSR 3.1 without it.
void ConfigureDlssSupport(bool available, const char* problem);
/// Startup-patched scene dimensions cannot change until run.sh prepares a new image.
bool FixedRenderSession();
int RenderPreset();
bool ResolutionNeedsRestart();
/// Writes the file (menu changes).
void Save();

/// Render resolution divisor of a preset (1.0 native, 1.5 quality, ...).
float PresetScale(int preset);
/// Whether the Potato preset applies with this upscaler (FSR 3.1 and GSR 2).
bool PotatoAllowed(int upscaler);
const char* PresetName(int preset);
const char* UpscalerName(int upscaler);

} // namespace BbSettings

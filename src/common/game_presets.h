// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string_view>

#include "common/game_fps.h"
#include "common/settings.h"

namespace Settings {

enum class GamePresetQuality { Low, Standard, High };

inline constexpr std::string_view GamePresetQualityToken(GamePresetQuality quality) {
    switch (quality) {
    case GamePresetQuality::Low:
        return "low";
    case GamePresetQuality::High:
        return "high";
    default:
        return "standard";
    }
}

inline constexpr std::optional<GamePresetQuality> ParseGamePresetQuality(std::string_view token) {
    if (token == "low")
        return GamePresetQuality::Low;
    if (token == "standard")
        return GamePresetQuality::Standard;
    if (token == "high")
        return GamePresetQuality::High;
    return std::nullopt;
}

// Legacy headless answers retain their meaning; quality tokens also bypass the dialog.
// Environment answers apply to this boot only and never become a saved UI preference.
inline constexpr std::optional<GamePresetQuality> GamePresetEnvironmentQuality(
    std::string_view value) {
    return value == "1" ? std::optional{GamePresetQuality::Standard}
                        : ParseGamePresetQuality(value);
}

namespace Detail {
inline auto SessionSetter() {
    return [](auto& setting, auto value) {
        setting.SetGlobal(false);
        setting.SetValue(value);
    };
}

/// Shared graphics baseline. Do not impose native GPU synchronization or clock settings here:
/// Programs with the Switch 1 layout retain those preferences.
inline void SetGraphicsBaseSettings(Values& settings) {
    const auto session = SessionSetter();
    session(settings.renderer_backend, RendererBackend::Vulkan);
    session(settings.resolution_setup, ResolutionSetup::Res1X);
    session(settings.use_asynchronous_shaders, true);
    session(settings.astc_recompression, AstcRecompression::Bc3);
    session(settings.vram_usage_mode, VramUsageMode::Conservative);
    // VSync stays the user's choice: a forced FIFO Relaxed tore whenever a frame missed the
    // vblank, a near-fixed line at 60 fps on a 60 Hz display (issue 167, Hyrule Warriors).
    session(settings.scaling_filter, ScalingFilter::ScaleForce);
    session(settings.anti_aliasing, AntiAliasing::Fxaa);
}

inline void SetSwitch2BaseSettings(Values& settings) {
    SetGraphicsBaseSettings(settings);
    const auto session = SessionSetter();
    session(settings.gpu_accuracy, GpuAccuracy::Low);
    session(settings.use_reactive_flushing, false);
}
} // namespace Detail

inline void SetDonkeyKongBananzaRecommendedSettings(Values& settings) {
    Detail::SetSwitch2BaseSettings(settings);
    const auto session = Detail::SessionSetter();
    // The game picks its resolution and swap interval from GPU timestamps (game_settings.cpp).
    session(settings.gpu_clock, GpuClock::Boost);
    if (settings.cpu_clock.UsingGlobal()) {
        session(settings.cpu_clock, CpuClock::Normal);
    }
    session(settings.fps30_patch, true);
}

inline void SetHyruleWarriorsRecommendedSettings(Values& settings) {
    Detail::SetSwitch2BaseSettings(settings);
    const auto session = Detail::SessionSetter();
    // A faster CPU clock speeds the game itself up (game_settings.cpp).
    session(settings.cpu_clock, CpuClock::Normal);
    session(settings.gpu_fence_behavior, GpuFenceBehavior::Balanced);
}

inline void SetMarioTennisFeverRecommendedSettings(Values& settings) {
    Detail::SetSwitch2BaseSettings(settings);
    const auto session = Detail::SessionSetter();
    // Balanced fences keep the characters visible; presenting from its own thread keeps 60 fps.
    session(settings.gpu_fence_behavior, GpuFenceBehavior::Balanced);
    session(settings.async_presentation, true);
}

inline void SetStarFoxRecommendedSettings(Values& settings) {
    Detail::SetSwitch2BaseSettings(settings);
    const auto session = Detail::SessionSetter();
    // Boost slows Star Fox's 60 Hz frame pacing down to ~36-40 fps (game_settings.cpp).
    if (settings.cpu_clock.UsingGlobal()) {
        session(settings.cpu_clock, CpuClock::Normal);
    }
}

inline void SetReactiveFlushingRecommendedSettings(Values& settings) {
    Detail::SetSwitch2BaseSettings(settings);
    const auto session = Detail::SessionSetter();
    // Yoshi stalls loading a save with 2162-0001 without it (issue 181); candidate fix for
    // Pokopia's black sky on a Radeon 8060S (issue 78). See ADR 0024.
    session(settings.use_reactive_flushing, true);
}

struct GamePreset {
    u64 program_id;
    const char* name;
    void (*apply)(Values& settings);
};

inline constexpr GamePreset GamePresets[] = {
    {Common::TitleId::MarioTennisFever, "Mario Tennis Fever",
     SetMarioTennisFeverRecommendedSettings},
    {Common::TitleId::DonkeyKongBananza, "Donkey Kong Bananza",
     SetDonkeyKongBananzaRecommendedSettings},
    {Common::TitleId::HyruleWarriorsAgeOfImprisonment, "Hyrule Warriors: Age of Imprisonment",
     SetHyruleWarriorsRecommendedSettings},
    {Common::TitleId::KirbyAirRiders, "Kirby Air Riders", Detail::SetSwitch2BaseSettings},
    {Common::TitleId::PokemonPokopia, "Pokemon Pokopia", SetReactiveFlushingRecommendedSettings},
    {Common::TitleId::StarFox, "Star Fox", SetStarFoxRecommendedSettings},
    {Common::TitleId::YoshiMysteriousBook, "Yoshi and the Mysterious Book",
     SetReactiveFlushingRecommendedSettings},
    {Common::TitleId::SuperMarioBrosWonder, "Super Mario Bros. Wonder",
     Detail::SetGraphicsBaseSettings},
    {Common::TitleId::KirbyForgottenLand, "Kirby and the Forgotten Land",
     Detail::SetGraphicsBaseSettings},
};

/// The title's preset, or nullptr when it has none.
inline const GamePreset* FindGamePreset(u64 program_id) {
    for (const GamePreset& preset : GamePresets) {
        if (preset.program_id == program_id) {
            return &preset;
        }
    }
    return nullptr;
}

/// Target games without a graphics preset. Switch 2 Editions use the 0400 prefix and end in 1.
inline constexpr u64 SupportedGamesWithoutPreset[] = {
    Common::TitleId::SuperMarioBrosWonderSwitch2,
    Common::TitleId::KirbyForgottenLandSwitch2,
    Common::TitleId::Orbitals,
    Common::TitleId::XenobladeDe,
    Common::TitleId::XenobladeDeSwitch2,
    Common::TitleId::Xenoblade2,
    Common::TitleId::Xenoblade2Switch2,
    Common::TitleId::XenobladeX,
    Common::TitleId::XenobladeXSwitch2,
    Common::TitleId::ZeldaBreathOfTheWildSwitch2,
    Common::TitleId::ZeldaTearsOfTheKingdomSwitch2,
};

/// Support follows the README project scope, independently of available graphics presets.
inline bool IsSupportedGame(u64 program_id) {
    for (const u64 id : SupportedGamesWithoutPreset) {
        if (id == program_id) {
            return true;
        }
    }
    return FindGamePreset(program_id) != nullptr;
}

/// Applies the title's compatibility settings and visual quality for this session. Global and
/// saved per-game values remain intact; RestoreGlobalState drops these overrides on stop.
inline bool ApplyGamePreset(Values& settings, u64 program_id, GamePresetQuality quality) {
    const GamePreset* const preset = FindGamePreset(program_id);
    if (preset == nullptr) {
        return false;
    }
    preset->apply(settings);
    const auto session = Detail::SessionSetter();
    // Tiers by host class: Low for weak GPUs, Standard for mid-range, High for high-end cards.
    // Measured on a RX 9070 XT at the fps cap (Mario Tennis Fever, Wonder, Bananza, Hyrule
    // Warriors, Pokopia): SMAA and 16x anisotropy each cost 0-2 points of GPU load at 1x, so
    // Standard has them; 2x resolution costs about 15 points and 2-3 GB of graphics memory,
    // uncompressed ASTC more memory again, so those stay in High. The console mode stays the
    // user's choice in every tier.
    switch (quality) {
    case GamePresetQuality::Low:
        session(settings.resolution_setup, ResolutionSetup::Res3_4X);
        session(settings.anti_aliasing, AntiAliasing::Fxaa);
        session(settings.astc_recompression, AstcRecompression::Bc3);
        session(settings.max_anisotropy, AnisotropyMode::X2);
        break;
    case GamePresetQuality::High:
        session(settings.resolution_setup, ResolutionSetup::Res2X);
        session(settings.anti_aliasing, AntiAliasing::Smaa);
        session(settings.astc_recompression, AstcRecompression::Uncompressed);
        session(settings.max_anisotropy, AnisotropyMode::X16);
        break;
    default:
        session(settings.resolution_setup, ResolutionSetup::Res1X);
        session(settings.anti_aliasing, AntiAliasing::Smaa);
        session(settings.astc_recompression, AstcRecompression::Bc3);
        session(settings.max_anisotropy, AnisotropyMode::X16);
        break;
    }
    return true;
}

} // namespace Settings

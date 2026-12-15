#pragma once

#include "Core/Core.h"
#include <string>

namespace Engine::ImGuiTheme
{
    enum class ThemePreset : int
    {
        VSCodeDarkModern = 0,
        VSCodeDarkPlus,
        VSCodeLightModern,
        CatppuccinMocha,
        ImGuiClassicDark,
        Count
    };

    inline constexpr ThemePreset DefaultPreset = ThemePreset::VSCodeDarkModern;
    inline constexpr float DefaultFontScale = 1.0f;
    inline constexpr float MinFontScale = 0.85f;
    inline constexpr float MaxFontScale = 1.50f;

    // Called by OpenGL / Vulkan ImGui backends right after ImGui::CreateContext()
    // and io.ConfigFlags setup, before backend init. Loads UI fonts and applies
    // the currently selected theme preset and font scale.
    T_API void ApplyOnContextInit();

    T_API ThemePreset GetPreset();
    T_API void SetPreset(ThemePreset preset);

    T_API float GetFontScale();
    T_API bool SetFontScale(float scale);

    T_API bool IsLightTheme(ThemePreset preset);
    T_API bool IsCurrentThemeLight();

    T_API int GetPresetCount();
    T_API const char* PresetDisplayName(ThemePreset preset);
    T_API const char* PresetToKey(ThemePreset preset);
    T_API bool PresetFromKey(const std::string& key, ThemePreset& outPreset);
}

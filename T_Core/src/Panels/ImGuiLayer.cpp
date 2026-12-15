#include "ImGuiLayer.h"
#include "Panels/EditorWindows.h"
#include "Panels/ImGuiTheme.h"
#include <utility>
#include "Trans/SceneCamera.h"
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>

bool& EditorWindows::Lightmap()
{
    static bool open = false;
    return open;
}

bool& EditorWindows::Skybox()
{
    static bool visible = false;
    return visible;
}

bool& EditorWindows::ShadowMap()
{
    static bool open = false;
    return open;
}

bool& EditorWindows::LocalShadowMap()
{
    static bool open = false;
    return open;
}

bool& EditorWindows::RenderGraph()
{
    static bool open = false;
    return open;
}

bool& EditorWindows::Console()
{
    static bool open = true;
    return open;
}

bool& EditorWindows::Profiler()
{
    static bool open = false;
    return open;
}

namespace Engine
{
    namespace
    {
        std::string preferenceStatus;

        std::filesystem::path PreferencesPath()
        {
            wchar_t executable[32768]{};
            const auto length = GetModuleFileNameW(nullptr, executable, 32768);
            if (!length || length == 32768)
                throw std::runtime_error("Cannot locate preferences directory");
            auto directory = std::filesystem::path(executable).parent_path();
            while (!directory.empty())
            {
                if (std::filesystem::is_directory(directory / "res"))
                    return directory / "ProjectSettings" / "Preferences.ini";
                const auto parent = directory.parent_path();
                if (parent == directory) break;
                directory = parent;
            }
            throw std::runtime_error("Cannot locate project preferences directory");
        }

        void LoadPreferences()
        {
            try
            {
                const auto path = PreferencesPath();
                if (!std::filesystem::exists(path)) return;
                std::ifstream file(path);
                if (!file)
                    throw std::runtime_error("Cannot open preferences file");

                bool hasNear = false;
                bool hasFar = false;
                float nearPlane = SceneCamera::DefaultNear;
                float farPlane = SceneCamera::DefaultFar;

                std::string line;
                while (std::getline(file, line))
                {
                    std::istringstream iss(line);
                    std::string key;
                    if (!(iss >> key) || key.empty() || key[0] == '#')
                        continue;

                    if (key == "near_clip")
                    {
                        if (!(iss >> nearPlane))
                            throw std::runtime_error("Invalid near_clip preference");
                        hasNear = true;
                    }
                    else if (key == "far_clip")
                    {
                        if (!(iss >> farPlane))
                            throw std::runtime_error("Invalid far_clip preference");
                        hasFar = true;
                    }
                    else if (key == "ui_theme")
                    {
                        std::string themeKey;
                        ImGuiTheme::ThemePreset preset = ImGuiTheme::DefaultPreset;
                        if (!(iss >> themeKey) || !ImGuiTheme::PresetFromKey(themeKey, preset))
                            throw std::runtime_error("Invalid ui_theme preference");
                        ImGuiTheme::SetPreset(preset);
                    }
                    else if (key == "ui_scale")
                    {
                        float scale = ImGuiTheme::DefaultFontScale;
                        if (!(iss >> scale) || !ImGuiTheme::SetFontScale(scale))
                            throw std::runtime_error("Invalid ui_scale preference");
                    }
                    else
                    {
                        throw std::runtime_error("Unknown preference key: " + key);
                    }
                }

                if (hasNear != hasFar)
                    throw std::runtime_error("Incomplete camera clipping preferences");
                if (hasNear && (!currentcamera || !currentcamera->SetClipPlanes(nearPlane, farPlane)))
                    throw std::runtime_error("Invalid camera clipping range");
            }
            catch (const std::exception& e) { preferenceStatus = e.what(); }
        }

        void SavePreferences()
        {
            std::filesystem::path temporary;
            try
            {
                const auto path = PreferencesPath();
                std::filesystem::create_directories(path.parent_path());
                temporary = path.wstring() + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
                std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
                const float nearPlane = currentcamera ? currentcamera->getNear() : SceneCamera::DefaultNear;
                const float farPlane = currentcamera ? currentcamera->getFar() : SceneCamera::DefaultFar;
                file << std::setprecision(std::numeric_limits<float>::max_digits10)
                     << "near_clip " << nearPlane << '\n'
                     << "far_clip " << farPlane << '\n'
                     << "ui_theme " << ImGuiTheme::PresetToKey(ImGuiTheme::GetPreset()) << '\n'
                     << "ui_scale " << ImGuiTheme::GetFontScale() << '\n';
                file.close();
                if (!file || !MoveFileExW(temporary.c_str(), path.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                    throw std::runtime_error("Cannot save preferences");
                preferenceStatus = "Preferences saved.";
            }
            catch (const std::exception& e)
            {
                preferenceStatus = e.what();
                std::error_code ignored;
                if (!temporary.empty()) std::filesystem::remove(temporary, ignored);
            }
        }

        void DrawPreferences(bool& open)
        {
            if (!open) return;
            ImGui::SetNextWindowSize(ImVec2(460, 340), ImGuiCond_FirstUseEver);
            if (ImGui::Begin("Preferences", &open))
            {
                ImGui::TextUnformatted("Appearance");
                ImGui::Separator();

                const ImGuiTheme::ThemePreset activePreset = ImGuiTheme::GetPreset();
                if (ImGui::BeginCombo("Theme", ImGuiTheme::PresetDisplayName(activePreset)))
                {
                    for (int i = 0; i < ImGuiTheme::GetPresetCount(); ++i)
                    {
                        const auto preset = static_cast<ImGuiTheme::ThemePreset>(i);
                        const bool selected = (preset == activePreset);
                        if (ImGui::Selectable(ImGuiTheme::PresetDisplayName(preset), selected))
                        {
                            ImGuiTheme::SetPreset(preset);
                            preferenceStatus = "Theme applied. Save to keep after restart.";
                        }
                        if (selected)
                            ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }

                float fontScale = ImGuiTheme::GetFontScale();
                if (ImGui::SliderFloat("UI Scale", &fontScale,
                    ImGuiTheme::MinFontScale, ImGuiTheme::MaxFontScale, "%.2fx"))
                {
                    if (ImGuiTheme::SetFontScale(fontScale))
                        preferenceStatus = "UI scale applied. Save to keep after restart.";
                }

                ImGui::Spacing();
                if (currentcamera)
                {
                    ImGui::TextUnformatted("Scene Camera");
                    ImGui::Separator();
                    float nearPlane = currentcamera->getNear();
                    float farPlane = currentcamera->getFar();
                    bool changed = ImGui::InputFloat("Near clip", &nearPlane, 0.01f, 0.1f, "%.4f");
                    changed |= ImGui::InputFloat("Far clip", &farPlane, 10.0f, 100.0f, "%.2f");
                    if (changed)
                        preferenceStatus = currentcamera->SetClipPlanes(nearPlane, farPlane)
                            ? "Applied. Save to keep these settings after restart."
                            : "Enter finite values with 0 < Near < Far.";
                    ImGui::TextWrapped("Distances use world units. Changes apply immediately.");
                }

                ImGui::Spacing();
                if (ImGui::Button("Restore defaults"))
                {
                    ImGuiTheme::SetPreset(ImGuiTheme::DefaultPreset);
                    ImGuiTheme::SetFontScale(ImGuiTheme::DefaultFontScale);
                    if (currentcamera)
                        currentcamera->SetClipPlanes(SceneCamera::DefaultNear, SceneCamera::DefaultFar);
                    preferenceStatus = "Defaults applied. Save to keep them after restart.";
                }
                ImGui::SameLine();
                if (ImGui::Button("Save preferences")) SavePreferences();
                if (!preferenceStatus.empty()) ImGui::TextWrapped("%s", preferenceStatus.c_str());
            }
            ImGui::End();
        }
    }

    static void ShowDockSpace(const std::function<void()>& drawWindowMenu, bool& showPreferences)
    {
        static bool fullscreen = true;
        static ImGuiDockNodeFlags dockspaceFlags = ImGuiDockNodeFlags_None;

        ImGuiWindowFlags windowFlags =
            ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoDocking;
        if (fullscreen)
        {
            const ImGuiViewport* viewport = ImGui::GetMainViewport();
            ImGui::SetNextWindowPos(viewport->WorkPos);
            ImGui::SetNextWindowSize(viewport->WorkSize);
            ImGui::SetNextWindowViewport(viewport->ID);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            windowFlags |= ImGuiWindowFlags_NoTitleBar |
                           ImGuiWindowFlags_NoCollapse |
                           ImGuiWindowFlags_NoResize |
                           ImGuiWindowFlags_NoMove;
            windowFlags |= ImGuiWindowFlags_NoBringToFrontOnFocus |
                           ImGuiWindowFlags_NoNavFocus;
        }
        else
        {
            dockspaceFlags &= ~ImGuiDockNodeFlags_PassthruCentralNode;
        }

        if (dockspaceFlags & ImGuiDockNodeFlags_PassthruCentralNode)
            windowFlags |= ImGuiWindowFlags_NoBackground;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::Begin("DockSpace Demo", nullptr, windowFlags);
        ImGui::PopStyleVar();
        if (fullscreen)
            ImGui::PopStyleVar(2);

        if (ImGui::BeginMenuBar())
        {
            if (ImGui::BeginMenu("Window"))
            {
                ImGui::MenuItem("Console", nullptr, &EditorWindows::Console());
                ImGui::MenuItem("Shadow Map (CSM)", nullptr, &EditorWindows::ShadowMap());
                ImGui::MenuItem("Local Shadow Map", nullptr, &EditorWindows::LocalShadowMap());
                ImGui::MenuItem("Lightmap", nullptr, &EditorWindows::Lightmap());
                ImGui::MenuItem("Skybox", nullptr, &EditorWindows::Skybox());
                ImGui::MenuItem("Render Graph", nullptr, &EditorWindows::RenderGraph());
                ImGui::MenuItem("Profiler", nullptr, &EditorWindows::Profiler());
                if (drawWindowMenu)
                    drawWindowMenu();
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Theme"))
            {
                const ImGuiTheme::ThemePreset activePreset = ImGuiTheme::GetPreset();
                for (int i = 0; i < ImGuiTheme::GetPresetCount(); ++i)
                {
                    const auto preset = static_cast<ImGuiTheme::ThemePreset>(i);
                    const bool selected = (preset == activePreset);
                    if (ImGui::MenuItem(ImGuiTheme::PresetDisplayName(preset), nullptr, selected))
                    {
                        ImGuiTheme::SetPreset(preset);
                        SavePreferences();
                    }
                }
                ImGui::EndMenu();
            }
            if (ImGui::MenuItem("Preferences..."))
                showPreferences = true;
            ImGui::EndMenuBar();
        }

        const ImGuiIO& io = ImGui::GetIO();
        if (io.ConfigFlags & ImGuiConfigFlags_DockingEnable)
        {
            const ImGuiID dockspaceId = ImGui::GetID("MyDockSpace");
            ImGui::DockSpace(dockspaceId, ImVec2(0.0f, 0.0f), dockspaceFlags);
        }
        ImGui::End();
    }

    ImGuiLayer::ImGuiLayer(std::string name)
        : Layer(name)
    {
    }

    void ImGuiLayer::OnAttach()
    {
        LoadPreferences();
    }

    void ImGuiLayer::OnDetach()
    {
    }

    void ImGuiLayer::OnUpdate()
    {
    }

    void ImGuiLayer::OnImGuiRender()
    {
        ShowDockSpace(m_DrawWindowMenu, m_ShowPreferences);
        DrawPreferences(m_ShowPreferences);
    }

    void ImGuiLayer::SetWindowMenu(std::function<void()> drawMenu)
    {
        m_DrawWindowMenu = std::move(drawMenu);
    }
}

#include "VulkanExample.h"
#include "Panels/EditorWindows.h"
#include <chrono>

void VulkanExampleLayer::DrawLightmapPanel()
{
    if (m_LightmapJob.valid() && m_LightmapJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        try
        {
            auto result = m_LightmapJob.get();
            if (m_Context->Revision != m_BakeSceneRevision || SceneChanges::Snapshot().ChangedSince(m_BakeVersions))
                m_BakeStatus = "Scene changed during Bake. Run Bake again.";
            else
            {
                m_Context->lightmap = std::move(result);
                m_BakeStatus = "Bake ready. Select Apply to use the new lightmaps.";
            }
        }
        catch (const std::exception& e) { m_BakeStatus = e.what(); }
    }
    if (!EditorWindows::Lightmap()) return;
    ImGui::SetNextWindowSize({400, 210}, ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Lightmap", &EditorWindows::Lightmap()))
    {
        ImGui::TextWrapped("Bake one diffuse bounce onto active Static mesh entities. Save the scene to keep the atlases.");
        ImGui::BeginDisabled(m_LightmapJob.valid());
        ImGui::SliderInt("Rays per texel", &m_BakeRays, 4, 64);
        if (ImGui::Button("Bake"))
        {
            try
            {
                m_BakeSceneRevision = m_Context->Revision;
                m_LightmapJob = Lightmap::StartBake(*m_Context, m_BakeRays);
                m_BakeVersions = SceneChanges::Snapshot();
                m_BakeStatus = "Baking...";
            }
            catch (const std::exception& e) { m_BakeStatus = e.what(); }
        }
        ImGui::EndDisabled();
        auto& data = m_Context->lightmap;
        if (data)
        {
            ImGui::SameLine();
            ImGui::Checkbox("Apply", &data->applied);
            ImGui::Text("%zu baked submesh instances", data->atlases.size());
        }
        if (!m_BakeStatus.empty()) ImGui::TextWrapped("%s", m_BakeStatus.c_str());
    }
    ImGui::End();
}

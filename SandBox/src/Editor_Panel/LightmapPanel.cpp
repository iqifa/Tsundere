#include "VulkanExample.h"
#include "Panels/EditorWindows.h"
#include "Platform/RHI/RHIImGUIRenderer.h"
#include <algorithm>
#include <chrono>
#include <cstdio>

namespace
{
    std::string FormatBytes(uint64_t bytes)
    {
        char buf[64];
        if (bytes >= 1024ull * 1024ull)
            std::snprintf(buf, sizeof(buf), "%.2f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
        else if (bytes >= 1024ull)
            std::snprintf(buf, sizeof(buf), "%.2f KB", static_cast<double>(bytes) / 1024.0);
        else
            std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
        return buf;
    }

    std::string FindEntityLabel(Scene& scene, uint64_t uid)
    {
        for (auto [entity, id, tag] : scene.m_Registry.view<Component::ID, Component::Tag>().each())
        {
            if (static_cast<uint64_t>(id.id) == uid)
                return tag.tag.empty() ? ("Entity " + std::to_string(uid)) : tag.tag;
        }
        return "UID " + std::to_string(uid);
    }
}

void VulkanExampleLayer::ReleaseLightmapPreview()
{
    if (m_LightmapPreviewTex)
    {
        RHIImGUIRenderer::ReleaseTexture(m_LightmapPreviewTex.get());
        m_LightmapPreviewTex.reset();
    }
    m_LightmapPreviewImGuiID = ImTextureID_Invalid;
    m_LightmapPreviewOwner.reset();
    m_HasLightmapPreviewKey = false;
}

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
                ReleaseLightmapPreview();
                m_Context->lightmap = std::move(result);
                m_BakeStatus = "Bake ready. Select Apply to use the new lightmaps.";
            }
        }
        catch (const std::exception& e) { m_BakeStatus = e.what(); }
    }

    auto& data = m_Context->lightmap;
    if (!data && m_LightmapPreviewTex)
        ReleaseLightmapPreview();

    if (!EditorWindows::Lightmap()) return;
    ImGui::SetNextWindowSize({ 460, 560 }, ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Lightmap", &EditorWindows::Lightmap()))
    {
        ImGui::TextWrapped("Bake one diffuse bounce onto active Static mesh entities. Save the scene to keep the atlases.");
        ImGui::Separator();

        // --- Bake Settings ---
        ImGui::BeginDisabled(m_LightmapJob.valid());
        ImGui::SliderInt("Rays per texel", &m_BakeRays, 4, 64);

        m_BakeCellSize = std::clamp(m_BakeCellSize, static_cast<int>(Lightmap::MinCell), static_cast<int>(Lightmap::MaxCell));
        ImGui::SliderInt("Resolution (Cell)", &m_BakeCellSize,
            static_cast<int>(Lightmap::MinCell), static_cast<int>(Lightmap::MaxCell), "%d x %d / tri");
        ImGui::TextUnformatted("Presets:");
        ImGui::SameLine();
        if (ImGui::SmallButton("Low (4)")) m_BakeCellSize = 4;
        ImGui::SameLine();
        if (ImGui::SmallButton("Med (6)")) m_BakeCellSize = 6;
        ImGui::SameLine();
        if (ImGui::SmallButton("High (8)")) m_BakeCellSize = 8;
        ImGui::SameLine();
        if (ImGui::SmallButton("Ultra (12)")) m_BakeCellSize = 12;

        // Live pre-bake estimate for current resolution
        const auto estimate = Lightmap::EstimateBakeMemory(*m_Context, static_cast<uint32_t>(m_BakeCellSize));
        if (estimate.atlasCount > 0)
        {
            const bool overBudget = estimate.totalTexels > Lightmap::MaxTexels;
            if (overBudget) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.35f, 0.35f, 1.0f));
            ImGui::Text("Est. Bake: %u submeshes, %.2fM / %.2fM texels (~%s CPU + %s GPU)",
                estimate.atlasCount,
                static_cast<double>(estimate.totalTexels) / 1e6,
                static_cast<double>(Lightmap::MaxTexels) / 1e6,
                FormatBytes(estimate.cpuBytes).c_str(),
                FormatBytes(estimate.gpuTextureBytes + estimate.gpuGeometryBytes).c_str());
            if (overBudget) ImGui::PopStyleColor();
        }
        else
        {
            ImGui::TextDisabled("No active Static opaque meshes in scene.");
        }

        if (ImGui::Button("Bake"))
        {
            try
            {
                m_BakeSceneRevision = m_Context->Revision;
                m_LightmapJob = Lightmap::StartBake(*m_Context, m_BakeRays, static_cast<uint32_t>(m_BakeCellSize));
                m_BakeVersions = SceneChanges::Snapshot();
                m_BakeStatus = "Baking...";
            }
            catch (const std::exception& e) { m_BakeStatus = e.what(); }
        }
        ImGui::EndDisabled();

        if (data)
        {
            ImGui::SameLine();
            ImGui::Checkbox("Apply", &data->applied);
            ImGui::SameLine();
            ImGui::BeginDisabled(m_LightmapJob.valid());
            if (ImGui::Button("Clear"))
            {
                ReleaseLightmapPreview();
                data.reset();
                m_BakeStatus = "Cleared baked lightmaps.";
            }
            ImGui::EndDisabled();
        }

        if (!m_BakeStatus.empty())
            ImGui::TextWrapped("%s", m_BakeStatus.c_str());

        // --- Memory Stats & Atlas Preview ---
        if (data && !data->atlases.empty())
        {
            ImGui::Separator();
            const auto stats = Lightmap::ComputeMemoryStats(data.get());
            const float budgetFrac = std::clamp(
                static_cast<float>(stats.totalTexels) / static_cast<float>(Lightmap::MaxTexels), 0.0f, 1.0f);
            char budgetLabel[64];
            std::snprintf(budgetLabel, sizeof(budgetLabel), "Texels: %llu / %llu (%.1f%%)",
                static_cast<unsigned long long>(stats.totalTexels),
                static_cast<unsigned long long>(Lightmap::MaxTexels),
                budgetFrac * 100.0f);
            ImGui::ProgressBar(budgetFrac, ImVec2(-1.0f, 0.0f), budgetLabel);

            ImGui::Text("Baked Atlases: %u", stats.atlasCount);
            ImGui::Text("CPU Memory: %s", FormatBytes(stats.cpuBytes).c_str());
            const uint64_t totalGpu = stats.gpuTextureBytes + stats.gpuGeometryBytes;
            if (data->applied)
            {
                ImGui::Text("GPU Memory: %s (Tex %s + Geo %s)",
                    FormatBytes(totalGpu).c_str(),
                    FormatBytes(stats.gpuTextureBytes).c_str(),
                    FormatBytes(stats.gpuGeometryBytes).c_str());
            }
            else
            {
                ImGui::TextDisabled("GPU Memory (on Apply): %s (Tex %s + Geo %s)",
                    FormatBytes(totalGpu).c_str(),
                    FormatBytes(stats.gpuTextureBytes).c_str(),
                    FormatBytes(stats.gpuGeometryBytes).c_str());
            }

            ImGui::Separator();
            ImGui::TextUnformatted("Baked Atlas Preview");

            // Ensure selected key is valid
            if (!m_HasLightmapPreviewKey || data->atlases.find(m_LightmapPreviewKey) == data->atlases.end())
            {
                m_LightmapPreviewKey = data->atlases.begin()->first;
                m_HasLightmapPreviewKey = true;
            }

            const auto formatItemLabel = [&](const Lightmap::Key& key, const Lightmap::Atlas& atlas) {
                const uint32_t cell = atlas.cell >= Lightmap::MinCell ? atlas.cell : Lightmap::DefaultCell;
                const uint32_t side = Lightmap::Side(atlas.triangles, cell);
                char buf[192];
                std::snprintf(buf, sizeof(buf), "%s [sub %u] (%ux%u, %u tris)",
                    FindEntityLabel(*m_Context, key.first).c_str(),
                    key.second, side, side, atlas.triangles);
                return std::string(buf);
            };

            const auto selectedIt = data->atlases.find(m_LightmapPreviewKey);
            const std::string currentLabel = formatItemLabel(selectedIt->first, selectedIt->second);
            bool needRebuildPreview = (m_LightmapPreviewOwner.lock() != data) || !m_LightmapPreviewTex;

            if (ImGui::BeginCombo("Atlas", currentLabel.c_str()))
            {
                for (const auto& [key, atlas] : data->atlases)
                {
                    const bool isSelected = (key == m_LightmapPreviewKey);
                    const std::string label = formatItemLabel(key, atlas);
                    if (ImGui::Selectable(label.c_str(), isSelected))
                    {
                        if (!isSelected)
                        {
                            m_LightmapPreviewKey = key;
                            needRebuildPreview = true;
                        }
                    }
                    if (isSelected)
                        ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }

            const int prevFilter = m_LightmapPreviewFilter;
            ImGui::RadioButton("Nearest", &m_LightmapPreviewFilter, 0);
            ImGui::SameLine();
            ImGui::RadioButton("Linear", &m_LightmapPreviewFilter, 1);
            if (m_LightmapPreviewFilter != prevFilter)
                needRebuildPreview = true;

            const auto& atlas = data->atlases.at(m_LightmapPreviewKey);
            const uint32_t cell = atlas.cell >= Lightmap::MinCell ? atlas.cell : Lightmap::DefaultCell;
            const uint32_t side = Lightmap::Side(atlas.triangles, cell);

            if (needRebuildPreview && side > 0 && atlas.rgba.size() == static_cast<size_t>(side) * side * 4)
            {
                if (m_LightmapPreviewTex)
                {
                    RHIImGUIRenderer::ReleaseTexture(m_LightmapPreviewTex.get());
                    m_LightmapPreviewTex.reset();
                }
                m_LightmapPreviewImGuiID = ImTextureID_Invalid;

                const FilterMode filter = m_LightmapPreviewFilter == 0 ? FilterMode::Nearest : FilterMode::Linear;
                m_LightmapPreviewTex = RHITexture2D::Create({
                    side, side, Format::RGBA8_UNORM, filter, filter,
                    WrapMode::ClampToEdge, WrapMode::ClampToEdge, false, atlas.rgba.data()
                });
                if (m_LightmapPreviewTex)
                    m_LightmapPreviewImGuiID = RHIImGUIRenderer::GetTextureID(m_LightmapPreviewTex.get());
                m_LightmapPreviewOwner = data;
            }

            ImGui::Text("Resolution: %u x %u  |  Cell: %ux%u  |  Triangles: %u", side, side, cell, cell, atlas.triangles);
            ImGui::Text("Peak Radiance: %.3f  |  Atlas Size: %s", atlas.range, FormatBytes(atlas.rgba.size()).c_str());

            if (m_LightmapPreviewImGuiID != ImTextureID_Invalid)
            {
                const float availW = ImGui::GetContentRegionAvail().x;
                const float availH = ImGui::GetContentRegionAvail().y;
                const float displaySize = std::max(64.0f, std::min(availW, std::max(availH, 220.0f)));
                ImGui::Image(m_LightmapPreviewImGuiID, ImVec2(displaySize, displaySize), ImVec2(0, 0), ImVec2(1, 1));
            }
            else
            {
                ImGui::TextDisabled("Preview texture unavailable.");
            }
        }
    }
    ImGui::End();
}

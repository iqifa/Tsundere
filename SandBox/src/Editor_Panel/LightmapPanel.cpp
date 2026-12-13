#include "VulkanExample.h"
#include "Panels/EditorWindows.h"
#include "Platform/FileDialog.h"
#include "Platform/RHI/RHIContext.h"
#include "Platform/RHI/RHIImGUIRenderer.h"
#include "Platform/RHI/RHIRayTracing.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>

namespace
{
    std::string FormatBytes(uint64_t bytes)
    {
        char buf[64];
        if (bytes >= 1024ull * 1024ull * 1024ull)
            std::snprintf(buf, sizeof(buf), "%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
        else if (bytes >= 1024ull * 1024ull)
            std::snprintf(buf, sizeof(buf), "%.2f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
        else if (bytes >= 1024ull)
            std::snprintf(buf, sizeof(buf), "%.2f KB", static_cast<double>(bytes) / 1024.0);
        else
            std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
        return buf;
    }

    std::string FormatCount(uint64_t count)
    {
        char buf[64];
        if (count >= 1000000000ull)
            std::snprintf(buf, sizeof(buf), "%.2fB", static_cast<double>(count) / 1e9);
        else if (count >= 1000000ull)
            std::snprintf(buf, sizeof(buf), "%.1fM", static_cast<double>(count) / 1e6);
        else if (count >= 1000ull)
            std::snprintf(buf, sizeof(buf), "%.1fK", static_cast<double>(count) / 1e3);
        else
            std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(count));
        return buf;
    }

    std::string FormatDuration(double seconds)
    {
        if (seconds < 0.0) seconds = 0.0;
        char buf[64];
        if (seconds >= 3600.0)
        {
            const int h = static_cast<int>(seconds / 3600.0);
            const int m = static_cast<int>((seconds - h * 3600.0) / 60.0);
            const int s = static_cast<int>(seconds) % 60;
            std::snprintf(buf, sizeof(buf), "%dh %02dm %02ds", h, m, s);
        }
        else if (seconds >= 60.0)
        {
            const int m = static_cast<int>(seconds / 60.0);
            const int s = static_cast<int>(seconds) % 60;
            std::snprintf(buf, sizeof(buf), "%dm %02ds", m, s);
        }
        else
        {
            std::snprintf(buf, sizeof(buf), "%.1fs", seconds);
        }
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

void VulkanExampleLayer::StepLightmapBake()
{
    if (m_PendingGpuBake)
    {
        m_PendingGpuBake = false;
        try
        {
            const uint64_t budgetTexels = static_cast<uint64_t>(std::clamp(m_BakeTexelBudgetM, 1, 4096)) * 1000000ull;
            const uint64_t hardLimit = m_EnforceTexelLimit ? budgetTexels : 0ull;
            m_GpuBakeJob = Lightmap::GpuBakeSession::Create(
                *m_Context, m_BakeRays, static_cast<uint32_t>(m_BakeCellSize), hardLimit, m_BakeProgress);
            m_BakeBackendName = m_GpuBakeJob->GetBackendName();
            m_BakeStatus = "Baking on " + m_BakeBackendName + "...";
        }
        catch (const std::exception& e)
        {
            m_GpuBakeJob.reset();
            m_BakeProgress.reset();
            m_BakeStatus = e.what();
            return;
        }
    }

    if (!m_GpuBakeJob)
        return;

    auto& ctx = RHIContext::Get();
    auto cmd = ctx ? ctx->GetCommandBuffer() : nullptr;
    if (!cmd)
    {
        m_GpuBakeJob->Cancel();
        m_GpuBakeJob.reset();
        m_BakeProgress.reset();
        m_BakeStatus = "GPU command buffer unavailable for lightmap bake.";
        return;
    }

    if (!m_GpuBakeJob->Step(*cmd))
    {
        const double elapsedSec = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - m_BakeStartTime).count();
        if (m_GpuBakeJob->IsCancelled())
        {
            m_BakeStatus = "Bake cancelled.";
        }
        else if (!m_GpuBakeJob->GetError().empty())
        {
            m_BakeStatus = m_GpuBakeJob->GetError();
        }
        else if (m_Context->Revision != m_BakeSceneRevision || SceneChanges::Snapshot().ChangedSince(m_BakeVersions))
        {
            m_BakeStatus = "Scene changed during Bake. Run Bake again.";
        }
        else
        {
            ReleaseLightmapPreview();
            Lightmap::ResetStreamingStats();
            m_Context->lightmap = m_GpuBakeJob->TakeResult();
            std::string savedNote;
            if (m_AutoSaveLightmap && m_Context->lightmap && !m_Context->FilePath.empty())
            {
                const std::string sidecar = Lightmap::DefaultSidecarPath(m_Context->FilePath);
                std::string saveErr;
                if (Lightmap::SaveAndBindFile(sidecar, *m_Context->lightmap, saveErr))
                {
                    savedNote = " Auto-saved to " + std::filesystem::path(sidecar).filename().string() + ".";
                }
                else
                {
                    savedNote = " Auto-save failed: " + saveErr + ".";
                }
            }
            m_BakeStatus = "Bake ready in " + FormatDuration(elapsedSec) +
                " (" + m_BakeBackendName + ")." + savedNote + " Select Apply to use the new lightmaps.";
        }
        m_GpuBakeJob.reset();
        m_BakeProgress.reset();
    }
}

void VulkanExampleLayer::DrawLightmapPanel()
{
    const bool baking = m_PendingGpuBake || (m_GpuBakeJob != nullptr);

    auto& data = m_Context->lightmap;
    if (!data && m_LightmapPreviewTex)
        ReleaseLightmapPreview();

    if (!EditorWindows::Lightmap()) return;
    ImGui::SetNextWindowSize({ 460, 560 }, ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Lightmap", &EditorWindows::Lightmap()))
    {
        ImGui::TextWrapped("Bake one diffuse bounce onto active Static mesh entities on GPU. Stored locally as a binary .tlightmap file.");
        const char* activeBackend = RHIRayTracingScene::IsSupported()
            ? "GPU (Vulkan Ray Query)"
            : "GPU (Compute BVH)";
        ImGui::TextDisabled("Backend: %s", baking && !m_BakeBackendName.empty() ? m_BakeBackendName.c_str() : activeBackend);
        ImGui::Separator();

        // --- Bake Settings ---
        ImGui::BeginDisabled(baking);
        ImGui::SliderInt("Rays per texel", &m_BakeRays, 4, 64);

        m_BakeCellSize = std::clamp(m_BakeCellSize, static_cast<int>(Lightmap::MinCell), static_cast<int>(Lightmap::MaxCell));
        char cellFmt[32];
        std::snprintf(cellFmt, sizeof(cellFmt), "%%d x %d / tri", m_BakeCellSize);
        ImGui::SliderInt("Resolution (Cell)", &m_BakeCellSize,
            static_cast<int>(Lightmap::MinCell), static_cast<int>(Lightmap::MaxCell), cellFmt);
        ImGui::TextUnformatted("Presets:");
        ImGui::SameLine();
        if (ImGui::SmallButton("Low (4)")) m_BakeCellSize = 4;
        ImGui::SameLine();
        if (ImGui::SmallButton("Med (6)")) m_BakeCellSize = 6;
        ImGui::SameLine();
        if (ImGui::SmallButton("High (8)")) m_BakeCellSize = 8;
        ImGui::SameLine();
        if (ImGui::SmallButton("Ultra (12)")) m_BakeCellSize = 12;

        ImGui::DragInt("Texel Budget (M)", &m_BakeTexelBudgetM, 1.0f, 1, 4096, "%d M texels");
        m_BakeTexelBudgetM = std::clamp(m_BakeTexelBudgetM, 1, 4096);
        ImGui::Checkbox("Enforce limit (block Bake when exceeded)", &m_EnforceTexelLimit);
        ImGui::Checkbox("Auto-save .tlightmap beside scene", &m_AutoSaveLightmap);

        // Live pre-bake estimate & risk warnings for current settings
        const uint64_t budgetTexels = static_cast<uint64_t>(m_BakeTexelBudgetM) * 1000000ull;
        const auto estimate = Lightmap::EstimateBakeMemory(*m_Context, static_cast<uint32_t>(m_BakeCellSize));
        bool blockedByLimit = false;
        if (estimate.atlasCount > 0)
        {
            const uint64_t intervals = static_cast<uint64_t>(m_BakeCellSize - 3);
            const uint64_t samplesPerTri = (intervals + 1) * (intervals + 2) / 2;
            const uint64_t estRays = estimate.totalTriangles * samplesPerTri * static_cast<uint64_t>(m_BakeRays);
            const uint64_t totalGpuBytes = estimate.gpuTextureBytes + estimate.gpuGeometryBytes;
            const bool overBudget = estimate.totalTexels > budgetTexels;
            const bool atlasExceedsHardLimit = estimate.maxAtlasSide > Lightmap::MaxAtlasSide;
            blockedByLimit = (m_EnforceTexelLimit && overBudget) || atlasExceedsHardLimit;

            const auto& streamCfg = Lightmap::GetStreamingConfig();
            const bool descriptorPoolRisk = estimate.atlasCount >= 400 &&
                (!streamCfg.enabled || streamCfg.maxResidentAtlases >= 450);
            const bool hasWarnings = overBudget ||
                estimate.maxAtlasSide > 8192 ||
                estimate.cpuBytes >= 256ull * 1024 * 1024 ||
                totalGpuBytes >= 512ull * 1024 * 1024 ||
                estimate.diskBytes >= 128ull * 1024 * 1024 ||
                estRays >= 500ull * 1000 * 1000 ||
                descriptorPoolRisk;

            const ImVec4 redColor(1.0f, 0.35f, 0.35f, 1.0f);
            const ImVec4 warnColor(1.0f, 0.78f, 0.28f, 1.0f);

            if (blockedByLimit) ImGui::PushStyleColor(ImGuiCol_Text, redColor);
            else if (hasWarnings) ImGui::PushStyleColor(ImGuiCol_Text, warnColor);
            ImGui::TextWrapped("Est. Bake: %u submeshes, %.2fM / %dM texels (~%s CPU + %s GPU, ~%s .tlightmap)",
                estimate.atlasCount,
                static_cast<double>(estimate.totalTexels) / 1e6,
                m_BakeTexelBudgetM,
                FormatBytes(estimate.cpuBytes).c_str(),
                FormatBytes(totalGpuBytes).c_str(),
                FormatBytes(estimate.diskBytes).c_str());
            if (blockedByLimit || hasWarnings) ImGui::PopStyleColor();

            if (atlasExceedsHardLimit)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, redColor);
                ImGui::TextWrapped("Blocked: Largest submesh atlas is %ux%u (max supported %ux%u). Lower Cell or split the mesh.",
                    estimate.maxAtlasSide, estimate.maxAtlasSide,
                    Lightmap::MaxAtlasSide, Lightmap::MaxAtlasSide);
                ImGui::PopStyleColor();
            }
            else if (estimate.maxAtlasSide > 8192)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, warnColor);
                ImGui::TextWrapped("Warning: Largest submesh atlas is %ux%u - may exceed GPU max texture size or hitch on Apply.",
                    estimate.maxAtlasSide, estimate.maxAtlasSide);
                ImGui::PopStyleColor();
            }

            if (overBudget)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, m_EnforceTexelLimit ? redColor : warnColor);
                if (m_EnforceTexelLimit)
                    ImGui::TextWrapped("Blocked: Exceeds configured %dM texel limit. Increase/uncheck limit, lower Cell, or reduce static geometry.",
                        m_BakeTexelBudgetM);
                else
                    ImGui::TextWrapped("Note: Exceeds %dM soft budget - Bake is still allowed.", m_BakeTexelBudgetM);
                ImGui::PopStyleColor();
            }

            if (estimate.cpuBytes >= 256ull * 1024 * 1024 || totalGpuBytes >= 512ull * 1024 * 1024)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, warnColor);
                ImGui::TextWrapped("Warning: High memory usage (~%s RAM + ~%s VRAM) may cause OOM or GPU stutter.",
                    FormatBytes(estimate.cpuBytes).c_str(), FormatBytes(totalGpuBytes).c_str());
                ImGui::PopStyleColor();
            }

            if (estRays >= 500ull * 1000 * 1000)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, warnColor);
                ImGui::TextWrapped("Note: ~%s bounce rays on GPU - large bake runs in chunks across frames to avoid GPU timeout.",
                    FormatCount(estRays).c_str());
                ImGui::PopStyleColor();
            }

            if (estimate.diskBytes >= 128ull * 1024 * 1024)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, warnColor);
                ImGui::TextWrapped("Note: Binary .tlightmap file will be ~%s on disk.",
                    FormatBytes(estimate.diskBytes).c_str());
                ImGui::PopStyleColor();
            }

            if (descriptorPoolRisk)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, warnColor);
                ImGui::TextWrapped("Warning: %u static submeshes with streaming disabled or high resident cap may approach Vulkan descriptor pool capacity.",
                    estimate.atlasCount);
                ImGui::PopStyleColor();
            }
        }
        else
        {
            ImGui::TextDisabled("No active Static opaque meshes in scene.");
        }

        ImGui::BeginDisabled(blockedByLimit);
        if (ImGui::Button("Bake"))
        {
            m_BakeSceneRevision = m_Context->Revision;
            m_BakeVersions = SceneChanges::Snapshot();
            m_BakeProgress = std::make_shared<Lightmap::BakeProgress>();
            m_BakeStartTime = std::chrono::steady_clock::now();
            m_BakeBackendName.clear();
            m_PendingGpuBake = true;
            m_BakeStatus = "Preparing GPU BVH...";
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();

        if (baking && m_BakeProgress)
        {
            ImGui::SameLine();
            const bool cancelling = m_BakeProgress->IsCancelRequested();
            ImGui::BeginDisabled(cancelling);
            if (ImGui::Button(cancelling ? "Cancelling..." : "Cancel"))
            {
                m_PendingGpuBake = false;
                if (m_GpuBakeJob)
                    m_GpuBakeJob->Cancel();
                m_BakeProgress->RequestCancel();
                m_BakeStatus = "Cancelling bake...";
            }
            ImGui::EndDisabled();
        }

        ImGui::SameLine();
        ImGui::BeginDisabled(baking);
        if (ImGui::Button("Load..."))
        {
            const std::string path = OpenFileDialog("Tsundere Lightmap\0*.tlightmap\0All Files\0*.*\0");
            if (!path.empty())
            {
                std::string loadErr;
                auto loaded = Lightmap::LoadFromFile(path, loadErr);
                if (loaded)
                {
                    ReleaseLightmapPreview();
                    Lightmap::ResetStreamingStats();
                    m_Context->lightmap = std::move(loaded);
                    m_BakeStatus = "Loaded lightmap from " + std::filesystem::path(path).filename().string() + ".";
                }
                else
                {
                    m_BakeStatus = "Load failed: " + loadErr;
                }
            }
        }
        ImGui::EndDisabled();

        if (data)
        {
            ImGui::SameLine();
            const bool surfelActive = m_GraphFrameData && m_GraphFrameData->SurfelGIActive;
            ImGui::BeginDisabled(surfelActive);
            if (ImGui::Checkbox("Apply", &data->applied))
            {
                if (!data->filePath.empty())
                    Lightmap::UpdateAppliedFlagInFile(data->filePath, data->applied);
            }
            ImGui::EndDisabled();
            if (surfelActive)
                ImGui::TextDisabled("Disable Surfel GI to display baked lightmaps.");

            const auto saveLightmapTo = [&](const std::string& targetPath) {
                std::string saveErr;
                if (Lightmap::SaveAndBindFile(targetPath, *data, saveErr))
                {
                    m_BakeStatus = "Saved lightmap to " + std::filesystem::path(targetPath).filename().string() + ".";
                }
                else
                {
                    m_BakeStatus = "Save failed: " + saveErr;
                }
            };

            const std::string initDir = !data->filePath.empty()
                ? std::filesystem::path(data->filePath).parent_path().string()
                : (!m_Context->FilePath.empty() ? std::filesystem::path(m_Context->FilePath).parent_path().string() : std::string());

            ImGui::BeginDisabled(baking);
            if (ImGui::Button("Save"))
            {
                std::string target = !data->filePath.empty()
                    ? data->filePath
                    : Lightmap::DefaultSidecarPath(m_Context->FilePath);
                if (target.empty())
                    target = SaveFileDialog("Tsundere Lightmap\0*.tlightmap\0", "tlightmap", initDir.empty() ? nullptr : initDir.c_str());
                if (!target.empty())
                    saveLightmapTo(target);
            }
            ImGui::SameLine();
            if (ImGui::Button("Save As..."))
            {
                const std::string target = SaveFileDialog("Tsundere Lightmap\0*.tlightmap\0", "tlightmap", initDir.empty() ? nullptr : initDir.c_str());
                if (!target.empty())
                    saveLightmapTo(target);
            }
            ImGui::SameLine();
            if (ImGui::Button("Clear"))
            {
                ReleaseLightmapPreview();
                Lightmap::ResetStreamingStats();
                data.reset();
                m_BakeStatus = "Cleared baked lightmaps.";
            }
            ImGui::EndDisabled();
        }

        if (baking && m_BakeProgress)
        {
            const auto stage = m_BakeProgress->GetStage();
            const double elapsedSec = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - m_BakeStartTime).count();
            const uint32_t doneAtlases = m_BakeProgress->completedAtlases.load(std::memory_order_relaxed);
            const uint32_t totalAtlases = m_BakeProgress->totalAtlases.load(std::memory_order_relaxed);
            const uint64_t doneTris = m_BakeProgress->completedTriangles.load(std::memory_order_relaxed);
            const uint64_t totalTris = m_BakeProgress->totalTriangles.load(std::memory_order_relaxed);
            const float frac = m_BakeProgress->Fraction();

            char progressOverlay[128];
            if (m_PendingGpuBake || stage == Lightmap::BakeStage::Idle || stage == Lightmap::BakeStage::BuildingBVH)
            {
                std::snprintf(progressOverlay, sizeof(progressOverlay), "Building GPU BVH / TLAS... (%s)",
                    FormatDuration(elapsedSec).c_str());
                ImGui::ProgressBar(0.0f, ImVec2(-1.0f, 0.0f), progressOverlay);
            }
            else
            {
                std::snprintf(progressOverlay, sizeof(progressOverlay), "%.1f%% (%u/%u submeshes, %s/%s tris)",
                    frac * 100.0f,
                    doneAtlases, totalAtlases,
                    FormatCount(doneTris).c_str(), FormatCount(totalTris).c_str());
                ImGui::ProgressBar(frac, ImVec2(-1.0f, 0.0f), progressOverlay);

                if (doneTris > 0 && doneTris < totalTris && elapsedSec >= 0.3 && frac > 1e-5f)
                {
                    const double etaSec = elapsedSec * (1.0 - static_cast<double>(frac)) / static_cast<double>(frac);
                    ImGui::TextDisabled("%s  |  Elapsed: %s  |  ETA: ~%s",
                        m_BakeBackendName.c_str(),
                        FormatDuration(elapsedSec).c_str(), FormatDuration(etaSec).c_str());
                }
                else
                {
                    ImGui::TextDisabled("%s  |  Elapsed: %s",
                        m_BakeBackendName.c_str(), FormatDuration(elapsedSec).c_str());
                }
            }
        }
        else if (!m_BakeStatus.empty())
            ImGui::TextWrapped("%s", m_BakeStatus.c_str());

        // --- Streaming & LRU Cache ---
        ImGui::Separator();
        if (ImGui::CollapsingHeader("Streaming & LRU Cache", ImGuiTreeNodeFlags_DefaultOpen))
        {
            auto& cfg = Lightmap::GetStreamingConfig();
            ImGui::Checkbox("Enable LRU Streaming", &cfg.enabled);
            ImGui::BeginDisabled(!cfg.enabled);
            ImGui::SameLine();
            ImGui::Checkbox("Frustum Culling", &cfg.frustumCulling);

            int gpuMB = static_cast<int>(cfg.gpuBudgetMB);
            if (ImGui::DragInt("GPU Cache (MB)", &gpuMB, 1.0f, 8, 4096, "%d MB"))
                cfg.gpuBudgetMB = static_cast<uint32_t>(std::clamp(gpuMB, 8, 4096));

            int cpuMB = static_cast<int>(cfg.cpuBudgetMB);
            if (ImGui::DragInt("CPU Cache (MB)", &cpuMB, 1.0f, 8, 4096, "%d MB"))
            {
                cfg.cpuBudgetMB = static_cast<uint32_t>(std::clamp(cpuMB, 8, 4096));
                if (data)
                    Lightmap::TrimCpuCache(*data, static_cast<uint64_t>(cfg.cpuBudgetMB) * 1024ull * 1024ull);
            }

            int maxRes = static_cast<int>(cfg.maxResidentAtlases);
            if (ImGui::SliderInt("Max Resident Atlases", &maxRes, 16, 450))
                cfg.maxResidentAtlases = static_cast<uint32_t>(std::clamp(maxRes, 16, 450));

            int maxUp = static_cast<int>(cfg.maxUploadsPerFrame);
            if (ImGui::SliderInt("Max Uploads / Frame", &maxUp, 1, 64))
                cfg.maxUploadsPerFrame = static_cast<uint32_t>(std::clamp(maxUp, 1, 64));
            ImGui::EndDisabled();

            if (data && !data->atlases.empty())
            {
                const auto memStats = Lightmap::ComputeMemoryStats(data.get());
                const auto& st = Lightmap::GetStreamingStats();
                const uint64_t gpuCapBytes = static_cast<uint64_t>(std::max(cfg.gpuBudgetMB, 1u)) * 1024ull * 1024ull;
                const uint64_t cpuCapBytes = static_cast<uint64_t>(std::max(cfg.cpuBudgetMB, 1u)) * 1024ull * 1024ull;

                const uint64_t resGpuBytes = st.TotalResidentGpuBytes();
                const float gpuFrac = std::clamp(static_cast<float>(static_cast<double>(resGpuBytes) / static_cast<double>(gpuCapBytes)), 0.0f, 1.0f);
                char gpuLbl[96];
                std::snprintf(gpuLbl, sizeof(gpuLbl), "GPU Resident: %s / %u MB (%u / %u atlases)",
                    FormatBytes(resGpuBytes).c_str(), cfg.gpuBudgetMB,
                    st.TotalResidentGpuAtlases(), cfg.maxResidentAtlases);
                ImGui::ProgressBar(gpuFrac, ImVec2(-1.0f, 0.0f), gpuLbl);

                const float cpuFrac = std::clamp(static_cast<float>(static_cast<double>(memStats.cpuBytes) / static_cast<double>(cpuCapBytes)), 0.0f, 1.0f);
                char cpuLbl[96];
                std::snprintf(cpuLbl, sizeof(cpuLbl), "CPU Resident: %s / %u MB (%u / %u atlases)",
                    FormatBytes(memStats.cpuBytes).c_str(), cfg.cpuBudgetMB,
                    memStats.residentCpuAtlases, memStats.atlasCount);
                ImGui::ProgressBar(cpuFrac, ImVec2(-1.0f, 0.0f), cpuLbl);

                ImGui::Text("Visible: %u  |  Culled: %u  |  Pending: %u  |  Uploads/f: %u",
                    st.TotalVisible(), st.TotalCulled(), st.TotalPendingUploads(), st.TotalUploadsLastFrame());
                ImGui::TextDisabled("Evictions: GPU %llu / CPU %llu  |  Disk Reads: %llu (%s)",
                    static_cast<unsigned long long>(st.TotalGpuEvictions()),
                    static_cast<unsigned long long>(st.cpuEvictions),
                    static_cast<unsigned long long>(st.cpuDiskReads),
                    FormatBytes(st.cpuDiskBytesRead).c_str());
            }
        }

        // --- Memory Stats & Atlas Preview ---
        if (data && !data->atlases.empty())
        {
            ImGui::Separator();
            const auto stats = Lightmap::ComputeMemoryStats(data.get());
            const double rawFrac = static_cast<double>(stats.totalTexels) / static_cast<double>(budgetTexels);
            const float budgetFrac = std::clamp(static_cast<float>(rawFrac), 0.0f, 1.0f);
            char budgetLabel[96];
            std::snprintf(budgetLabel, sizeof(budgetLabel), "Texels: %.2fM / %dM (%.1f%%)",
                static_cast<double>(stats.totalTexels) / 1e6,
                m_BakeTexelBudgetM,
                rawFrac * 100.0);
            const bool statsOverBudget = stats.totalTexels > budgetTexels;
            if (statsOverBudget) ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.95f, 0.65f, 0.15f, 1.0f));
            ImGui::ProgressBar(budgetFrac, ImVec2(-1.0f, 0.0f), budgetLabel);
            if (statsOverBudget) ImGui::PopStyleColor();

            ImGui::Text("Baked Atlases: %u (Max Atlas: %ux%u)", stats.atlasCount, stats.maxAtlasSide, stats.maxAtlasSide);
            ImGui::Text("CPU Resident: %s  |  .tlightmap: ~%s", FormatBytes(stats.cpuBytes).c_str(), FormatBytes(stats.diskBytes).c_str());
            if (!data->filePath.empty())
                ImGui::TextWrapped("File: %s", data->filePath.c_str());
            else
                ImGui::TextDisabled("File: (in memory only - click Save or save the scene)");
            const uint64_t totalGpu = stats.gpuTextureBytes + stats.gpuGeometryBytes;
            ImGui::TextDisabled("Full Scene GPU Footprint: %s (Tex %s + Geo %s)",
                FormatBytes(totalGpu).c_str(),
                FormatBytes(stats.gpuTextureBytes).c_str(),
                FormatBytes(stats.gpuGeometryBytes).c_str());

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

            if (needRebuildPreview && side > 0)
            {
                if (Lightmap::EnsurePixelsLoaded(*data, m_LightmapPreviewKey) &&
                    atlas.rgba.size() == static_cast<size_t>(side) * side * 4)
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

                    const auto& cfg = Lightmap::GetStreamingConfig();
                    if (cfg.enabled)
                    {
                        Lightmap::TrimCpuCache(*data,
                            static_cast<uint64_t>(std::max(cfg.cpuBudgetMB, 1u)) * 1024ull * 1024ull,
                            &m_LightmapPreviewKey);
                    }
                }
            }

            const uint64_t atlasBytes = atlas.pixelBytes ? atlas.pixelBytes : static_cast<uint64_t>(side) * side * 4ull;
            ImGui::Text("Resolution: %u x %u  |  Cell: %ux%u  |  Triangles: %u", side, side, cell, cell, atlas.triangles);
            ImGui::Text("Peak Radiance: %.3f  |  Atlas Size: %s (%s)",
                atlas.range, FormatBytes(atlasBytes).c_str(),
                atlas.IsPixelsResident() ? "CPU resident" : "paged on disk");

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

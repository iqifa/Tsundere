#pragma once
#include <Pipeline/Passes/SurfelGIPass.h>
#include <Panels/ImGuiTheme.h>
#include <imgui/imgui.h>
#include <algorithm>
#include <array>
#include <cstdio>

// The pass manager, viewport preview and the dedicated window share these controls.
struct SurfelGIPanel
{
    using Stats = SurfelGIPass::DiskStats;
    using Disks = SurfelGIPass::DiskSettings;

    struct Settings
    {
        Disks disk;
        int rayBudget = SurfelGIPass::DefaultRayBudget, lightsPerHit = 4, stride = 8;
        bool multiBounce = true, guiding = true, lightcuts = false;

        void Apply(SurfelGIPass& pass) const
        {
            pass.SetDiskSettings(disk);
            pass.SetRayBudget(uint32_t(rayBudget));
            pass.SetMultiBounce(multiBounce);
            pass.SetRayGuiding(guiding);
            pass.SetLightcutSize(lightcuts ? uint32_t(lightsPerHit) : 0u);
            pass.SetVisualStride(uint32_t(stride));
        }
    } settings;

    bool open = false;

    void Record(const SurfelGIPass* active)
    {
        // Record once per rendered frame, even when the window is closed.
        const Stats s = active ? active->GetDiskStats() : Stats{};
        if (!s.Live() && !s.removed)
        {
            if (next || peak)
                rejected.fill(0.0f);
            next = peak = 0;
            return;
        }
        const auto expired = uint32_t(rejected[next]);
        rejected[next] = float(s.rejected);
        next = (next + 1) % HistorySize;
        if (s.rejected >= peak)
            peak = s.rejected;
        else if (expired == peak)
            peak = uint32_t(*std::max_element(rejected.begin(), rejected.end()));
    }

    void DrawCount(const SurfelGIPass& pass)
    {
        ImGui::Text("Disks %u / %u", pass.LiveDiskCount(), SurfelGIPass::Capacity);
        if (ImGui::IsItemHovered())
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (ImGui::IsItemClicked())
            open = true;
        ImGui::SetItemTooltip("Live disks / pool capacity from the last completed frame.\n"
                              "Includes off-screen disks, regardless of preview stride.\n"
                              "Click for disk changes and Surfel GI settings.");
    }

    void DrawSampling(const SurfelGIPass* active, bool hasLights)
    {
        ImGui::Checkbox("Multi-bounce diffuse", &settings.multiBounce);
        ImGui::SetItemTooltip("Reuse indirect light at ray hits across frames. Disable for a single-bounce comparison.");
        ImGui::Checkbox("Surfel ray guiding", &settings.guiding);
        ImGui::SetItemTooltip("Mix learned directions with cosine sampling. Disable for cosine-only sampling at the same budget.");
        ImGui::Checkbox("Stochastic Lightcuts", &settings.lightcuts);
        ImGui::SetItemTooltip("Sample a spatial light tree at indirect hits. Off uses an eight-candidate reservoir and one shadow ray.");
        if (settings.lightcuts)
        {
            ImGui::SliderInt("Lights per hit", &settings.lightsPerHit, 2, 8, "%d", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SetItemTooltip("Upper bound on shadow rays per indirect hit. More samples can reduce noise at additional GPU cost.");
            if (active && hasLights && !active->ActiveLightcutSize())
                ImGui::TextDisabled("Light tree unavailable. Using reservoir sampling.");
        }
        ImGui::SliderInt("Surfel rays per frame", &settings.rayBudget, 2048, 131072, "%d", ImGuiSliderFlags_AlwaysClamp);
    }

    void Draw(bool& enabled, const char* unavailable, SurfelGIPass* active, bool hasLights,
              uint32_t width, uint32_t height)
    {
        if (!open)
            return;
        const float em = ImGui::GetFontSize();
        ImGui::SetNextWindowSize(ImVec2(32 * em, std::min(44 * em, ImGui::GetMainViewport()->WorkSize.y)),
                                 ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSizeConstraints(ImVec2(21 * em, 12 * em), ImVec2(FLT_MAX, FLT_MAX));
        if (ImGui::Begin("Surfel GI", &open))
        {
            ImGui::BeginDisabled(unavailable && !enabled);
            ImGui::Checkbox("Enable Surfel GI", &enabled);
            ImGui::EndDisabled();
            if (unavailable)
                ImGui::TextWrapped("%s", unavailable);
            else if (enabled && !active)
                ImGui::TextWrapped("Waiting for an active deferred view and Vulkan ray scene.");

            if (active && enabled)
                DrawPool(active->GetDiskStats());
            ImGui::SeparatorText("Disk footprint");
            ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.51f);
            DrawFootprint(width, height);
            ImGui::SeparatorText("Sampling");
            DrawSampling(active, hasLights);
            ImGui::SeparatorText("Preview");
            ImGui::SliderInt("Disk display stride", &settings.stride, 1, 32, "%d", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SetItemTooltip("Only affects the Surfel disks preview. Set to 1 to draw every visible disk.");
            ImGui::PopItemWidth();
            ImGui::Separator();
            ImGui::BeginDisabled(!active || !enabled);
            if (ImGui::Button("Rebuild disks"))
                active->Reset();
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Restore defaults"))
            {
                settings = {};
                edit = settings.disk;
            }
        }
        ImGui::End();
    }

private:
    static constexpr int HistorySize = 120;
    std::array<float, HistorySize> rejected{};
    uint32_t next = 0, peak = 0;
    Disks edit;

    void DrawFootprint(uint32_t width, uint32_t height)
    {
        ImGui::SliderFloat("Disk radius (px)", &edit.radiusPixels, 4.0f, 48.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
        bool dragging = ImGui::IsItemActive();
        ImGui::SetItemTooltip("Larger disks need fewer slots and cover less detail.\n"
                              "Release to rebuild the cache once. Surface slope and grid limits affect actual size.");
        ImGui::Checkbox("Scale with resolution", &edit.scaleWithResolution);
        ImGui::SetItemTooltip("Scale the radius above 1600 x 900 by the square root of the pixel count ratio.\n"
                              "Disable for an absolute pixel target.");
        const float radius = edit.TargetRadius(width, height);
        ImGui::Text("Target  %.1f px radius / %.1f px diameter", radius, 2.0f * radius);
        if (ImGui::TreeNode("World size and lifetime"))
        {
            ImGui::SliderFloat("Min world radius", &edit.minWorldRadius, 0.001f, 0.05f, "%.4f", ImGuiSliderFlags_AlwaysClamp);
            dragging |= ImGui::IsItemActive();
            ImGui::SetItemTooltip("Minimum radius in scene units, subject to the grid limit. Protects close surfaces.");
            ImGui::SliderInt("Max unused frames", &edit.unusedFrames, 30, 600, "%d", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SetItemTooltip("Age limit for unused disks. Pool pressure can recycle disks earlier.");
            ImGui::TreePop();
        }
        // Avoid clearing GI on every intermediate value while dragging a radius.
        if (!dragging)
            settings.disk = edit;
    }

    static constexpr float PoolFraction(uint32_t slots)
    {
        return float(slots) / float(SurfelGIPass::Capacity);
    }

    void DrawPool(Stats s) const
    {
        const bool light = Engine::ImGuiTheme::IsCurrentThemeLight();
        const ImVec4 amber = light ? ImVec4(0.65f, 0.35f, 0.0f, 1) : ImVec4(0.96f, 0.68f, 0.22f, 1);
        char usage[64];
        const float fraction = PoolFraction(s.Live());
        std::snprintf(usage, sizeof(usage), "Disk pool    %u / %u  (%.2f%%)", s.Live(), SurfelGIPass::Capacity, fraction * 100);
        ImGui::SeparatorText(usage);
        ImGui::ProgressBar(fraction, ImVec2(-1, ImGui::GetFontSize() * 0.55f), "");
        ImGui::SetItemTooltip("Live disks after recycling, including off-screen disks.");
        const float width = ImGui::GetContentRegionAvail().x;
        ImGui::TextColored(s.rejected ? amber : ImGui::GetStyleColorVec4(ImGuiCol_Text),
                           "Unfilled requests  %u / %u", s.rejected, s.created + s.rejected);
        ImGui::SetItemTooltip("Disk requests without a free slot. Later recycling can leave slots free at frame end.");
        if (width >= ImGui::CalcTextSize("Unfilled requests  00000 / 00000    Peak (120 frames)  00000").x)
            ImGui::SameLine();
        ImGui::Text("Peak (%d frames)  %u", HistorySize, peak);
        ImGui::PushStyleColor(ImGuiCol_PlotHistogram, amber);
        ImGui::PlotHistogram("##unfilled", rejected.data(), HistorySize, int(next), nullptr, 0.0f,
                             float(std::max(1u, peak)), ImVec2(-1, ImGui::GetFontSize() * 2));
        ImGui::PopStyleColor();

        ImGui::SeparatorText("Disk changes");
        struct Category { const char* label; uint32_t count; ImVec4 color; };
        const Category kept{"Kept", s.kept, light ? ImVec4(0.08f, 0.36f, 0.69f, 1) : ImVec4(0.32f, 0.65f, 0.95f, 1)};
        const Category created{"Created", s.created, light ? ImVec4(0.02f, 0.46f, 0.25f, 1) : ImVec4(0.23f, 0.81f, 0.51f, 1)};
        const Category removed{"Removed", s.removed, light ? ImVec4(0.74f, 0.21f, 0.12f, 1) : ImVec4(0.96f, 0.44f, 0.34f, 1)};
        const Category empty{"Empty now", SurfelGIPass::Capacity - s.Live(),
                             light ? ImVec4(0.38f, 0.40f, 0.44f, 1) : ImVec4(0.56f, 0.59f, 0.64f, 1)};

        // A deleted disk and its replacement can share a slot. Each row represents
        // one complete pool, with the same denominator even when very few slots are used.
        const float barX = ImGui::GetCursorPosX() + ImGui::CalcTextSize("Previous").x + ImGui::GetStyle().ItemSpacing.x;
        auto drawPopulation = [&](const char* label, const Category& changed) {
            ImGui::TextUnformatted(label);
            ImGui::SameLine(barX);
            const ImVec2 origin = ImGui::GetCursorScreenPos();
            const ImVec2 size(std::max(1.0f, ImGui::GetContentRegionAvail().x), ImGui::GetFontSize());
            ImGui::Dummy(size);
            const uint32_t live = kept.count + changed.count;
            const float split = origin.x + size.x * PoolFraction(kept.count);
            const float end = origin.x + size.x * PoolFraction(live);
            const float bottom = origin.y + size.y;
            auto* draw = ImGui::GetWindowDrawList();
            draw->AddRectFilled(origin, ImVec2(split, bottom), ImGui::GetColorU32(kept.color));
            draw->AddRectFilled(ImVec2(split, origin.y), ImVec2(end, bottom), ImGui::GetColorU32(changed.color));
            draw->AddRectFilled(ImVec2(end, origin.y), ImVec2(origin.x + size.x, bottom), ImGui::GetColorU32(empty.color));
            ImGui::SetItemTooltip("%s frame: %u live, %u empty.\nAll percentages use the full %u-slot pool.",
                                  label, live, SurfelGIPass::Capacity - live, SurfelGIPass::Capacity);
        };
        drawPopulation("Current", created);
        drawPopulation("Previous", removed);

        const Category categories[] = {kept, created, removed, empty};
        if (ImGui::BeginTable("##changes", IM_ARRAYSIZE(categories), ImGuiTableFlags_SizingStretchSame))
        {
            for (const auto& category : categories)
            {
                ImGui::TableNextColumn();
                ImGui::TextColored(category.color, "%s", category.label);
                ImGui::Text("%u", category.count);
                if (ImGui::GetContentRegionAvail().x >= ImGui::CalcTextSize("00000 (100.000%)").x + ImGui::GetStyle().ItemSpacing.x)
                    ImGui::SameLine();
                ImGui::Text("(%.3f%%)", 100.0f * PoolFraction(category.count));
            }
            ImGui::EndTable();
        }
    }
};

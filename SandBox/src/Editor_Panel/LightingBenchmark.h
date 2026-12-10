#pragma once
#include "Pipeline/Passes/LocalLightSettings.h"
#include "Debug/Profiler.h"
#include <imgui/imgui.h>
#include <cmath>
#include <algorithm>
#include <numeric>
#include <random>

class LightingBenchmark
{
    friend struct LightingBenchmarkTest;
    struct Series
    {
        std::vector<float> gpu;
        double cpu = 0, draws = 0, dispatches = 0;
        double Mean() const { return gpu.empty() ? 0 : std::accumulate(gpu.begin(), gpu.end(), 0.0) / gpu.size(); }
        void Add(const Engine::GpuPassSample& p)
        {
            gpu.push_back(float(p.gpuMs));
            cpu += p.cpuMs;
            draws += p.drawCalls;
            dispatches += p.dispatchCalls;
        }
    } results[2];

    int tile = 64, slices = 24, capacity = 32;
    int count = 128, seed = 42, samples = 240;
    float radius = 3, spread = 8, distance = 8, intensity = 2;
    int spotPercent = 0;
    bool heat = false, counters = false, originalPath = false;
    int warmup = 0, missing = 0;
    uint64_t lastFrame = 0;
    glm::mat4 fixedView{}, fixedProjection{};
    glm::uvec2 fixedSize{};
    const char* status = "Ready";
    std::string resultInfo;
    float plotMax = 0;
    bool regenerate = false;

    void Generate(const glm::mat4& view)
    {
        // Anchor in world space on generation. Camera motion does not move the lights.
        const auto world = glm::inverse(view);
        const glm::vec3 dir = glm::normalize(glm::vec3(world * glm::vec4(0,-0.6f,-1,0)));
        std::mt19937 rng(uint32_t(seed) + 0u);
        auto unit = [&]() { return float(rng() >> 8) / 16777216.0f; };
        settings->lights.clear();
        for (int i = 0; i < count; ++i)
        {
            glm::vec3 offset(unit() * 2 - 1, unit() * 2 - 1, unit() * 2 - 1);
            glm::vec3 position = glm::vec3(world * glm::vec4(offset * spread + glm::vec3(0,0,-distance), 1));
            glm::vec3 color(0.25f + unit() * 0.75f, 0.25f + unit() * 0.75f, 0.25f + unit() * 0.75f);
            bool spot = unit() * 100 < spotPercent;
            settings->lights.push_back({{dir,0}, {color,intensity}, {position,spot ? 2.f : 1.f},
                {radius,1,20,40}});
        }
        regenerate = false;
    }

    void Start(bool& clustered, bool& dirty, glm::uvec2 size,
               const glm::mat4& view, const glm::mat4& projection)
    {
        originalPath = clustered;
        running = true;
        fixedSize = size; fixedView = view; fixedProjection = projection;
        clustered = false; dirty = true;
        warmup = 30; missing = 0; plotMax = 0;
        results[0] = {}; results[1] = {};
        lastFrame = Engine::Profiler::GetLastFrame().frameIndex;
        status = "Running";
        resultInfo = std::to_string(size.x) + " x " + std::to_string(size.y) + "  |  " +
            (settings->generated ? std::to_string(count) + " test lights" : "Scene lights");
    }

    void Finish(bool& clustered, bool& dirty, const char* message)
    {
        if (running && clustered != originalPath) { clustered = originalPath; dirty = true; }
        running = false;
        status = message;
    }

    void Sample(bool& clustered, bool& dirty, bool ready, glm::uvec2 size,
                const glm::mat4& view, const glm::mat4& projection)
    {
        if (dirty || !ready || size != fixedSize || fixedView != view || fixedProjection != projection)
            return Finish(clustered, dirty, "Stopped: camera, viewport or pass changed");
        if (!Engine::Profiler::IsEnabled() || Engine::Profiler::IsPaused())
            return Finish(clustered, dirty, "Stopped: profiler unavailable");
        const auto& frame = Engine::Profiler::GetLastFrame();
        if (++missing > 180)
            return Finish(clustered, dirty, "Stopped: no GPU timestamps or active local lights");
        if (lastFrame == frame.frameIndex) return;
        lastFrame = frame.frameIndex;
        for (const auto& pass : frame.gpuPasses)
        {
            if (pass.name != (clustered ? "ClusteredLocalLight" : "DeferredLocalLight")) continue;
            if (!pass.freshGpu || pass.gpuMs < 0 || !(pass.drawCalls || pass.dispatchCalls)) return;
            missing = 0;
            if (warmup > 0) { --warmup; return; }
            auto& series = results[clustered];
            series.Add(pass);
            plotMax = std::max(plotMax, float(pass.gpuMs));
            if (int(series.gpu.size()) == samples)
            {
                if (clustered) Finish(clustered, dirty, "Complete");
                else { clustered = true; dirty = true; warmup = 30; }
            }
            return;
        }
    }

    void Plot() const
    {
        if (results[0].gpu.empty()) return;
        ImGui::TextUnformatted(resultInfo.c_str());
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x, h = 115;
        auto* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(start, {start.x+w,start.y+h}, IM_COL32(22,26,34,255), 4);
        const ImU32 colors[] = {IM_COL32(255,175,70,255),IM_COL32(68,211,207,255)};
        for (int i=0; i<2; ++i)
        {
            const auto& v = results[i].gpu;
            auto point = [&](size_t j) {
                return ImVec2(start.x + w * float(j)/(samples-1),
                    start.y + h - (h-6)*v[j]/std::max(plotMax,0.0001f));
            };
            for (size_t j=1; j<v.size(); ++j) draw->AddLine(point(j-1),point(j),colors[i],1.5f);
        }
        ImGui::Dummy({w,h});
        ImGui::Text("GPU  0 - %.3f ms    Samples  1 - %d", plotMax, samples);
        for (int i=0; i<2; ++i)
        {
            const auto& r = results[i];
            if (r.gpu.empty()) continue;
            auto sorted = r.gpu;
            std::sort(sorted.begin(), sorted.end());
            double n = double(sorted.size());
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(colors[i]), "%s  (%d)",
                i ? "Clustered" : "Stencil", int(n));
            ImGui::Text("GPU avg %.3f  P95 %.3f  CPU avg %.3f ms",
                r.Mean(), sorted[size_t(std::ceil(0.95*n))-1], r.cpu/n);
            ImGui::Text("Draws %.1f   Dispatches %.1f", r.draws/n, r.dispatches/n);
        }
        if (!running && int(results[1].gpu.size()) == samples && results[0].Mean() > 0)
            ImGui::Text("Clustered GPU time vs Stencil: %+.1f%%",100*(results[1].Mean()/results[0].Mean()-1));
    }

public:
    Ref<LocalLightSettings> settings = CreateRef<LocalLightSettings>();
    bool open = false, running = false;
    double graphMs = -1;

    void Draw(bool& clustered, bool& dirty, bool ready, glm::uvec2 size,
              const glm::mat4& view, const glm::mat4& projection)
    {
        if (running && open) Sample(clustered, dirty, ready, size, view, projection);
        if (open)
        {
            ImGui::SetNextWindowSize({445,640}, ImGuiCond_FirstUseEver);
            if (ImGui::Begin("Lighting Benchmark", &open))
            {
                if (!ready) ImGui::TextWrapped("Enable Gbuffer and DeferredLight and open the scene viewport.");
                ImGui::Text("%u x %u  |  %s", size.x, size.y, Engine::Profiler::GetBackendName());
                if (graphMs >= 0) ImGui::Text("Render graph GPU %.3f ms", graphMs);
                ImGui::BeginDisabled(running || !ready);
                if (ImGui::RadioButton("Stencil", !clustered)) { clustered = false; dirty = true; }
                ImGui::SameLine();
                if (ImGui::RadioButton("Clustered", clustered)) { clustered = true; dirty = true; }
                ImGui::SeparatorText("Lights");
                regenerate |= ImGui::Checkbox("Replace local lights temporarily", &settings->generated);
                if (settings->generated)
                {
                    regenerate |= ImGui::SliderInt("Lights", &count, 1, 2048, "%d", ImGuiSliderFlags_AlwaysClamp);
                    regenerate |= ImGui::SliderFloat("Radius", &radius, .1f, 100, "%.1f", ImGuiSliderFlags_AlwaysClamp);
                    regenerate |= ImGui::SliderFloat("Box half-size", &spread, .1f, 100, "%.1f", ImGuiSliderFlags_AlwaysClamp);
                    regenerate |= ImGui::SliderFloat("Center depth", &distance, .1f, 150, "%.1f", ImGuiSliderFlags_AlwaysClamp);
                    regenerate |= ImGui::SliderFloat("Intensity", &intensity, .01f, 20, "%.2f", ImGuiSliderFlags_AlwaysClamp);
                    regenerate |= ImGui::SliderInt("Spot %", &spotPercent, 0, 100, "%d", ImGuiSliderFlags_AlwaysClamp);
                    regenerate |= ImGui::InputInt("Seed", &seed);
                    regenerate |= ImGui::Button("Recenter at current view");
                    if (regenerate && ready && !running) Generate(view);
                }
                ImGui::SeparatorText("Cluster grid");
                ImGui::SliderInt("Tile (px)", &tile, 16, 128, "%d", ImGuiSliderFlags_AlwaysClamp);
                bool gridChanged = ImGui::IsItemDeactivatedAfterEdit();
                ImGui::SliderInt("Depth slices", &slices, 1, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
                gridChanged |= ImGui::IsItemDeactivatedAfterEdit();
                ImGui::SliderInt("Lights / cluster", &capacity, 1, 256, "%d", ImGuiSliderFlags_AlwaysClamp);
                gridChanged |= ImGui::IsItemDeactivatedAfterEdit();
                if (gridChanged)
                {
                    settings->tile = tile;
                    settings->slices = slices;
                    settings->capacity = capacity;
                    dirty = true;
                }
                ImGui::BeginDisabled(!clustered);
                ImGui::Checkbox("Heatmap", &heat);
                ImGui::SameLine();
                ImGui::Checkbox("GPU counters", &counters);
                ImGui::EndDisabled();
                ImGui::EndDisabled();
                if (clustered && ready && !running)
                {
                    auto g = settings->grid;
                    ImGui::Text("Grid %u x %u x %u   Effective tile %u px",g.x,g.y,g.z,g.w);
                    if (heat) ImGui::TextWrapped("Blue: empty / green: half / red: full / magenta: overflow");
                    if (counters) ImGui::TextWrapped("Diagnostics add GPU work and readback. Disabled during A/B.");
                    if (counters && settings->valid && g.x && g.y && g.z)
                    {
                        const auto& s = settings->counters;
                        double n = double(g.x)*g.y*g.z;
                        ImGui::Text("Candidates avg %.2f   Peak %u",s.total/n,s.peak);
                        ImGui::Text("Empty %.2f%%   Overflow %.2f%%",100*s.empty/n,100*s.overflow/n);
                        if (!heat) ImGui::Text("Light evaluations %llu",(uint64_t(s.evaluationsHigh)<<32)|s.evaluationsLow);
                    }
                    if (settings->cullMs >= 0 && settings->shadeMs >= 0)
                        ImGui::Text("Cull %.3f ms   Shade %.3f ms",settings->cullMs,settings->shadeMs);
                }
                if (ready && !running && Engine::Profiler::IsEnabled() && !Engine::Profiler::IsPaused())
                {
                    for (const auto& pass : Engine::Profiler::GetLastFrame().gpuPasses)
                    {
                        if (pass.name != (clustered ? "ClusteredLocalLight" : "DeferredLocalLight")) continue;
                        if (pass.gpuMs >= 0)
                            ImGui::Text("Local GPU %.3f ms   CPU %.3f ms", pass.gpuMs, pass.cpuMs);
                        ImGui::Text("Draws %u   Dispatches %u", pass.drawCalls, pass.dispatchCalls);
                    }
                }
                ImGui::SeparatorText("A/B comparison  |  local pass only");
                const bool available = Engine::Profiler::IsEnabled() && !Engine::Profiler::IsPaused();
                if (!available) ImGui::TextWrapped("Enable and resume Profiler to compare.");
                if (!running)
                {
                    ImGui::BeginDisabled(!ready || !available);
                    if (ImGui::SliderInt("Samples / path", &samples, 30, 600, "%d", ImGuiSliderFlags_AlwaysClamp))
                    { results[0] = {}; results[1] = {}; status = "Ready"; }
                    if (ImGui::Button("Run Stencil + Clustered"))
                    {
                        Start(clustered, dirty, size, view, projection);
                    }
                    ImGui::EndDisabled();
                    ImGui::TextUnformatted(status);
                }
                else
                {
                    ImGui::Text("%s  |  Warmup left %d  |  %d / %d",clustered?"Clustered":"Stencil",
                        warmup,int(results[clustered].gpu.size()),samples);
                    if (ImGui::Button("Cancel")) Finish(clustered,dirty,"Cancelled");
                }
                Plot();
            }
            ImGui::End();
        }
        if (!open)
        {
            if (running) Finish(clustered,dirty,"Cancelled");
            settings->generated = false;
            heat = counters = false;
        }
        settings->heatmap = open && !running && clustered && heat;
        settings->diagnostics = open && !running && clustered && counters;
        settings->timeStages = open && !running && clustered;
    }
};

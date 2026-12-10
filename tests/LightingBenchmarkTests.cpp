// Run after an OpenGL Debug build. Feed controlled samples to the real ImGui panel.
#include "../SandBox/src/Editor_Panel/VulkanExample.h"
#include <stdexcept>
#include <iostream>

static void Check(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

struct LightingBenchmarkTest
{
    static void Run()
    {
        LightingBenchmark panel;
        glm::mat4 view(1);
        glm::uvec2 size(1280,720);
        bool clustered = true, dirty = false;
        panel.open = true;
        panel.samples = 30;
        panel.settings->generated = true;
        panel.Generate(view);
        const auto first = panel.settings->lights.front().positionType;
        panel.Generate(view);
        Check(panel.settings->lights.size()==128 && first==panel.settings->lights.front().positionType,"seed");
        panel.heat = panel.counters = true;
        panel.Start(clustered,dirty,size,view,view);
        Check(!clustered && dirty, "Stencil first");
        auto draw = [&](bool fresh) {
            dirty = false;
            Engine::Profiler::BeginFrame();
            Engine::Profiler::RecordGpuPass(clustered ? "ClusteredLocalLight" : "DeferredLocalLight",
                "Base", clustered ? 1.0 : 2.0, 0.1, clustered ? 0 : 256, clustered ? 2 : 0, 0, fresh);
            Engine::Profiler::EndFrame();
            ImGui::NewFrame();
            panel.Draw(clustered,dirty,true,size,view,view);
            ImGui::Render();
        };
        draw(false);
        Check(panel.warmup==30 && !panel.settings->heatmap && !panel.settings->diagnostics,"stale sample");
        for (int i=0;i<60;++i) draw(true);
        Check(clustered && dirty && panel.running && panel.results[0].gpu.size()==30,"path switch");
        for (int i=0;i<60;++i) draw(true);
        Check(!panel.running && clustered && panel.results[1].gpu.size()==30 &&
            panel.results[0].Mean()==2 && panel.results[1].Mean()==1 && panel.settings->heatmap,"completion");
        panel.Start(clustered,dirty,size,view,view);
        ++size.x;
        draw(true);
        Check(!panel.running && clustered,"resize cancellation");
        panel.Start(clustered,dirty,size,view,view);
        panel.open = false;
        draw(true);
        Check(!panel.running && clustered && !panel.settings->generated && !panel.settings->heatmap,"close");
    }
};

int main() try
{
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1280,720};
    unsigned char* pixels;
    int w,h;
    io.Fonts->GetTexDataAsRGBA32(&pixels,&w,&h);
    LightingBenchmarkTest::Run();
    ImGui::DestroyContext();
    std::cout << "Lighting benchmark panel tests passed\n";
    return 0;
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}

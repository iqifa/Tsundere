#include "Core/Window.h"
#include "Debug/Debug.h"
#include "Platform/RHI/RHIContext.h"
#include "Platform/RHI/RHIVulkanContext.h"
#include "Platform/RHI/RHICommandBuffer.h"
#include "Platform/RHI/RHIDescriptorSet.h"
#include "Platform/RHI/RHIPipeline.h"
#include "Scene/BVH.h"
#include <iostream>
#include <stdexcept>

static void Check(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(msg);
}

static void TestShadows(RHIContext& ctx)
{
    BVHSceneData geometry;
    auto& tri = geometry.triangles.emplace_back();
    tri.v0 = {-4,-4,1};
    tri.v1 = {4,-4,1};
    tri.v2 = {0,4,1};
    geometry.blas.emplace_back().triangleCount = 1;
    geometry.instances.emplace_back();
    geometry.stats.instanceCount = geometry.stats.triangleCount = 1;
    auto scene = RHIRayTracingScene::Create();
    auto output = RHIBuffer::Create({6 * 64 * sizeof(float), BufferUsage::Storage, true, nullptr});
    auto set = RHIDescriptorSet::Create();
    set->BindStorageBuffer(0, output);
    set->BindAccelerationStructure(22, scene);
    PipelineDesc desc;
    desc.isCompute = true;
    desc.shader = RHIShader::CreateRayShadowVariant("tests/shaders/RayShadows.shader");
    desc.descriptorSets = {set};
    auto pipeline = RHIPipeline::Create(desc);
    Check(pipeline && scene && output, "Missing ray query test resources");

    // Block every light, mask the triangle, then move it beyond the local emitters.
    // Finally move one edge through the light center: both area shapes must
    // be partially visible when averaged over independent pixel seeds.
    float reference[5]{};
    for (int pass = 0; pass < 6; ++pass)
    {
        geometry.instances[0].objectToWorld[3].z = pass == 2 ? 2.f : 0.f;
        if (pass >= 4) geometry.instances[0].objectToWorld[3].z = pass == 4 ? -1.f : -0.99f;
        geometry.instances[0].objectToWorld[3].x = pass == 3 ? 2.f : 0.f;
        Check(scene->Update(geometry, {1}, {}, {uint8_t(pass == 1 ? 0xfe : 0xff)}), "TLAS update");
        if (pass) Check(scene->GetStats().blasBuilt == 0, "Static BLAS was rebuilt");
        ctx.BeginFrame();
        Check(ctx.IsFrameActive(), "Frame unavailable");
        set->Reset();
        set->BindStorageBuffer(0, output);
        set->BindAccelerationStructure(22, scene);
        set->Apply(0);
        auto cmd = ctx.GetCommandBuffer();
        cmd->BindPipeline(pipeline);
        cmd->BindDescriptorSet(set, 0);
        cmd->Dispatch(6, 64, 1);
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(dynamic_cast<RHIVulkanContext&>(ctx).GetCurrentVkCommandBuffer(),
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
        ctx.EndFrame();
        ctx.WaitIdle();
        const float* values = static_cast<const float*>(output->Map());
        if (pass >= 4)
        {
            for (int j = 0; j < 64; ++j)
                Check(values[320+j] == (pass == 4 ? 1.f : 0.f), "Flat receiver self-hit or missed close blocker");
            continue;
        }
        for (int i = 0; i < 5; ++i)
        {
            if (pass == 1) reference[i] = values[i];
            if (pass == 3)
            {
                if (i >= 3)
                {
                    float average = 0;
                    for (int j = 0; j < 64; ++j) average += values[5*j+i] / 64.f;
                    Check(average > 0.3f * reference[i] && average < 0.7f * reference[i], "Area penumbra");
                }
                continue;
            }
            const bool blocked = pass == 0 || (pass == 2 && i == 0);
            Check(blocked ? values[i] == 0.f : values[i] > 0.f && std::isfinite(values[i]), "Wrong shadow visibility");
        }
    }
}

int main() try
{
    Engine::Log::Init();
    std::unique_ptr<Engine::Window> window(Engine::Window::Create({"Ray shadow test", 320, 240}));
    auto context = RHIContext::Create(static_cast<GLFWwindow*>(window->GetWindow()));
    if (RHIRayTracingScene::IsSupported())
    {
        TestShadows(*context);
        Info_Core("PASS: ray shadows for directional, point, spot, rectangle and disk, masks, range and BLAS reuse");
    }
    else Warn_Core("SKIP: {}", RHIRayTracingScene::GetUnsupportedReason());
    context->Shutdown();
    RHIContext::Get().reset();
    return 0;
}
catch (const std::exception& error)
{
    std::cerr << error.what() << '\n';
    return 1;
}

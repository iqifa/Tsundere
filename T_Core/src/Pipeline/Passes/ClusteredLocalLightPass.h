#pragma once

#include "Pipeline/Passes/PassCommon.h"
#include "Pipeline/RenderGraphPass.h"
#include "Scene/LocalLights.h"
#include <cmath>

// Adds active point/spot lights to the tiered deferred base lighting image.
// All passes downstream continue to consume the same HDR image.
class ClusteredLocalLightPass : public RenderGraphPass
{
public:
    ClusteredLocalLightPass(Ref<Scene> scene, Ref<RGFrameData> frame)
        : m_Scene(std::move(scene)), m_Frame(std::move(frame)) {}

    const char* GetName() const override { return "ClusteredLocalLight"; }

    void Setup(RenderGraphBuilder& builder) override
    {
        m_Light = builder.ReadTexture("DeferredLight.Light", RGAccess::WriteUAV);
        builder.WriteTexture(m_Light);
        const auto& desc = builder.GetTextureDesc(m_Light);
        m_Width = desc.width;
        m_Height = desc.height;
        // Bound list storage for very large viewports. Layout changes only on graph rebuild.
        for (uint32_t tileSize = 64; ; tileSize *= 2)
        {
            m_Grid = { (m_Width + tileSize - 1) / tileSize, (m_Height + tileSize - 1) / tileSize,
                SliceCount, tileSize };
            uint64_t bytes = uint64_t(m_Grid.x) * m_Grid.y * SliceCount * (LightsPerCluster + 1) * sizeof(uint32_t);
            if (bytes <= 32u * 1024u * 1024u)
            {
                m_ListBytes = static_cast<uint32_t>(bytes);
                break;
            }
        }
        m_Normal = builder.ReadTexture("Gbuffer.Normal");
        m_Color = builder.ReadTexture("Gbuffer.SceneColor");
        m_Material = builder.ReadTexture("Gbuffer.MetallicRoughness");
        m_Depth = builder.ReadTexture("Gbuffer.Depth");
        m_Emissive = builder.ReadTexture("Gbuffer.Emissive");
        m_Velocity = builder.ReadTexture("Gbuffer.Velocity");
    }

    void Execute(RenderGraphContext& context) override
    {
        auto lights = GatherLocalLights(*m_Scene);
        lights.erase(std::remove_if(lights.begin(), lights.end(), [](const LocalLightData& light) {
            using Type = Component::Light::LightType;
            const auto type = static_cast<Type>(static_cast<int>(light.positionType.w));
            return (type != Type::Point && type != Type::Spot) ||
                light.colorIntensity.w <= 0.0f || light.params.x <= 0.0f;
        }), lights.end());
        if (lights.empty() || m_Width == 0 || m_Height == 0)
            return;

        const auto& camera = m_Frame->Camera;
        float nearDepth = currentcamera->getNear();
        float farDepth = currentcamera->getFar();
        ClusterFrame frame{
            camera.View, camera.JitteredProjection, glm::inverse(camera.JitteredViewProj),
            glm::vec4(currentcamera->getpos(), 1.0f),
            m_Grid,
            { m_Width, m_Height, static_cast<uint32_t>(lights.size()), LightsPerCluster },
            { nearDepth, farDepth, std::log(farDepth / nearDepth), 0.0f }
        };

        if (!m_Params)
            m_Params = RHIBuffer::Create({ sizeof(frame), BufferUsage::Uniform, true });
        m_Params->Upload(&frame, sizeof(frame));
        uint32_t bytes = static_cast<uint32_t>(lights.size() * sizeof(LocalLightData));
        if (!m_Lights || m_Lights->GetSize() < bytes)
            m_Lights = RHIBuffer::Create({ bytes, BufferUsage::Storage, true });
        m_Lights->Upload(lights.data(), bytes);
        if (!m_Lists || m_Lists->GetSize() < m_ListBytes)
            m_Lists = RHIBuffer::Create({ m_ListBytes, BufferUsage::Storage, false });

        BindSharedResources(m_CullSet);
        BindSharedResources(m_ShadeSet);
        m_ShadeSet->BindStorageTexture(5, context.GetTexture(m_Light), ImageAccess::ReadWrite, 5);
        m_ShadeSet->BindTexture(10, context.GetTexture(m_Normal), 10);
        m_ShadeSet->BindTexture(11, context.GetTexture(m_Color), 11);
        m_ShadeSet->BindTexture(12, context.GetTexture(m_Material), 12);
        m_ShadeSet->BindTexture(13, context.GetTexture(m_Depth), 13);
        m_ShadeSet->BindTexture(14, context.GetTexture(m_Emissive), 14);
        m_ShadeSet->BindTexture(15, context.GetTexture(m_Velocity), 15);

        // Vulkan derives descriptor layouts from these bindings at pipeline creation.
        if (!m_CullPipeline)
            m_CullPipeline = MakePipeline("res/shaders/ClusterLightCulling.shader", m_CullSet);
        if (!m_ShadePipeline)
            m_ShadePipeline = MakePipeline("res/shaders/ClusterLocalLight.shader", m_ShadeSet);
        if (!m_CullPipeline || !m_ShadePipeline)
            return;

        auto& cmd = context.GetCmd();
        m_CullSet->Apply(0);
        cmd.BindPipeline(m_CullPipeline);
        cmd.BindDescriptorSet(m_CullSet, 0);
        // Order this write after the preceding frame's reads of the reused lists.
        cmd.ResourceBarrier(BarrierFlags::StorageBuffer);
        cmd.Dispatch((m_Grid.x + 3) / 4, (m_Grid.y + 3) / 4, SliceCount);
        cmd.ResourceBarrier(BarrierFlags::StorageBuffer);

        m_ShadeSet->Apply(0);
        cmd.BindPipeline(m_ShadePipeline);
        cmd.BindDescriptorSet(m_ShadeSet, 0);
        cmd.Dispatch((m_Width + 7) / 8, (m_Height + 7) / 8, 1);
    }

private:
    static constexpr uint32_t SliceCount = 24;
    static constexpr uint32_t LightsPerCluster = 32;

    struct ClusterFrame
    {
        glm::mat4 view, projection, inverseViewProjection;
        glm::vec4 eye;
        glm::uvec4 grid, scene;
        glm::vec4 depthRange;
    };
    static_assert(sizeof(ClusterFrame) == 256);

    void BindSharedResources(Ref<RHIDescriptorSet>& set)
    {
        if (!set)
            set = RHIDescriptorSet::Create();
        set->Reset();
        set->BindUniformBuffer(0, m_Params);
        set->BindStorageBuffer(1, m_Lights);
        set->BindStorageBuffer(2, m_Lists);
    }

    static Ref<RHIPipeline> MakePipeline(const char* path, const Ref<RHIDescriptorSet>& set)
    {
        PipelineDesc desc;
        desc.shader = RHIShader::CreateCompute(path);
        if (!desc.shader)
            return nullptr;
        desc.isCompute = true;
        desc.descriptorSets = { set };
        return RHIPipeline::Create(desc);
    }

    Ref<Scene> m_Scene;
    Ref<RGFrameData> m_Frame;
    uint32_t m_Width = 0, m_Height = 0, m_ListBytes = 0;
    glm::uvec4 m_Grid{};
    RGTextureHandle m_Light, m_Normal, m_Color, m_Material, m_Depth, m_Emissive, m_Velocity;
    Ref<RHIBuffer> m_Params, m_Lights, m_Lists;
    Ref<RHIDescriptorSet> m_CullSet, m_ShadeSet;
    Ref<RHIPipeline> m_CullPipeline, m_ShadePipeline;
};

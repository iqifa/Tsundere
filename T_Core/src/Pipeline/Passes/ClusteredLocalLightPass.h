#pragma once

#include "Pipeline/Passes/PassCommon.h"
#include "Pipeline/RenderGraphPass.h"
#include "LocalLightSettings.h"
#include "Platform/RHI/RHIGpuTimer.h"
#include <cmath>
#include <cstring>

// Adds active point/spot lights to the tiered deferred base lighting image.
// All passes downstream continue to consume the same HDR image.
class ClusteredLocalLightPass : public RenderGraphPass
{
public:
    ClusteredLocalLightPass(Ref<Scene> scene, Ref<RGFrameData> frame, Ref<LocalLightSettings> settings = CreateRef<LocalLightSettings>())
        : m_Settings(std::move(settings)), m_Scene(std::move(scene)), m_Frame(std::move(frame)) {}

    const char* GetName() const override { return "ClusteredLocalLight"; }

    void Setup(RenderGraphBuilder& builder) override
    {
        m_Light = builder.ReadTexture("DeferredLight.Light", RGAccess::WriteUAV);
        builder.WriteTexture(m_Light);
        if (m_Frame->DenoiseShadows())
        {
            m_Soft[0] = builder.ReadTexture("DeferredLight.SoftFull", RGAccess::WriteUAV);
            m_Soft[1] = builder.ReadTexture("DeferredLight.SoftVisible", RGAccess::WriteUAV);
            for (auto h : m_Soft) builder.WriteTexture(h);
        }
        const auto& desc = builder.GetTextureDesc(m_Light);
        m_Width = desc.width;
        m_Height = desc.height;
        // Bound list storage for very large viewports. Layout changes only on graph rebuild.
        const uint32_t SliceCount = m_Settings->slices;
        const uint32_t LightsPerCluster = m_Settings->capacity;
        for (uint32_t tileSize = m_Settings->tile; ; tileSize *= 2)
        {
            m_Grid = { (m_Width + tileSize - 1) / tileSize, (m_Height + tileSize - 1) / tileSize,
                SliceCount, tileSize };
            uint64_t bytes = uint64_t(m_Grid.x) * m_Grid.y * SliceCount * (LightsPerCluster + 1) * sizeof(uint32_t);
            if (bytes <= 32u * 1024u * 1024u)
            {
                m_ListBytes = static_cast<uint32_t>(bytes);
                m_Settings->grid = m_Grid;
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
        auto& settings = *m_Settings;
        settings.valid = false;
        settings.cullMs = settings.shadeMs = -1;
        auto lights = settings.Collect(*m_Scene);
        lights.erase(std::remove_if(lights.begin(), lights.end(), [](const LocalLightData& light) {
            using Type = Component::Light::LightType;
            const auto type = static_cast<Type>(static_cast<int>(light.positionType.w));
            return (type != Type::Point && type != Type::Spot) ||
                light.colorIntensity.w <= 0.0f || light.params.x <= 0.0f;
        }), lights.end());
        if (lights.empty() || m_Width == 0 || m_Height == 0)
            return;

        // The Vulkan frame fence has completed here. GL Map synchronizes only in diagnostics.
        LocalLightSettings::Counters zero{};
        if (!m_Counters)
            m_Counters = RHIBuffer::Create({ sizeof(zero), BufferUsage::Storage, true });
        if (settings.diagnostics)
        {
            if (m_Pending)
            {
                if (auto* data = m_Counters->Map())
                {
                    std::memcpy(&settings.counters, data, sizeof(zero));
                    m_Counters->Unmap();
                    settings.valid = true;
                }
            }
            m_Counters->Upload(&zero, sizeof(zero));
        }
        m_Pending = false;
        const auto& camera = m_Frame->Camera;
        float nearDepth = currentcamera->getNear();
        float farDepth = currentcamera->getFar();
        ClusterFrame frame{
            camera.View, camera.JitteredProjection, glm::inverse(camera.JitteredViewProj),
            glm::vec4(currentcamera->getpos(), 1.0f),
            m_Grid,
            { m_Width, m_Height, static_cast<uint32_t>(lights.size()), uint32_t(settings.capacity) },
            { nearDepth, farDepth, std::log(farDepth / nearDepth), float(settings.heatmap + 2 * settings.diagnostics) }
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
        m_Frame->BindShadowTLAS(*m_ShadeSet);
        if (m_Frame->DenoiseShadows())
            for (uint32_t i = 0; i < 2; ++i)
                m_ShadeSet->BindStorageTexture(24+i, context.GetTexture(m_Soft[i]), ImageAccess::ReadWrite, 24+i);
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
            m_ShadePipeline = MakePipeline("res/shaders/ClusterLocalLight.shader", m_ShadeSet, true);
        if (!m_CullPipeline || !m_ShadePipeline)
            return;

        auto& cmd = context.GetCmd();
        m_CullSet->Apply(0);
        cmd.BindPipeline(m_CullPipeline);
        cmd.BindDescriptorSet(m_CullSet, 0);
        // Order this write after the preceding frame's reads of the reused lists.
        cmd.ResourceBarrier(BarrierFlags::StorageBuffer);
        if (settings.timeStages && !m_CullTimer)
        {
            m_CullTimer = RHIGpuTimer::Create();
            m_ShadeTimer = RHIGpuTimer::Create();
        }
        const bool timed = settings.timeStages && m_CullTimer && m_ShadeTimer;
        if (timed) m_CullTimer->Begin(cmd);
        cmd.Dispatch((m_Grid.x + 3) / 4, (m_Grid.y + 3) / 4, m_Grid.z);
        if (timed) m_CullTimer->End(cmd);
        cmd.ResourceBarrier(BarrierFlags::StorageBuffer);

        m_ShadeSet->Apply(0);
        cmd.BindPipeline(m_ShadePipeline);
        cmd.BindDescriptorSet(m_ShadeSet, 0);
        if (timed) m_ShadeTimer->Begin(cmd);
        cmd.Dispatch((m_Width + 7) / 8, (m_Height + 7) / 8, 1);
        if (timed)
        {
            m_ShadeTimer->End(cmd);
            settings.cullMs = m_CullTimer->GetMilliseconds();
            settings.shadeMs = m_ShadeTimer->GetMilliseconds();
        }
        if (settings.diagnostics)
        {
            cmd.ResourceBarrier(BarrierFlags::HostRead);
            m_Pending = true;
        }
    }

private:
    Ref<LocalLightSettings> m_Settings;
    Ref<RHIBuffer> m_Counters;
    Ref<RHIGpuTimer> m_CullTimer, m_ShadeTimer;
    bool m_Pending = false;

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
        set->BindStorageBuffer(3, m_Counters);
    }

    Ref<RHIPipeline> MakePipeline(const char* path, const Ref<RHIDescriptorSet>& set, bool lighting = false)
    {
        PipelineDesc desc;
        desc.shader = lighting ? m_Frame->LightingShader(path, true) : RHIShader::CreateCompute(path);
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
    RGTextureHandle m_Soft[2];
    RGTextureHandle m_Light, m_Normal, m_Color, m_Material, m_Depth, m_Emissive, m_Velocity;
    Ref<RHIBuffer> m_Params, m_Lights, m_Lists;
    Ref<RHIDescriptorSet> m_CullSet, m_ShadeSet;
    Ref<RHIPipeline> m_CullPipeline, m_ShadePipeline;
};

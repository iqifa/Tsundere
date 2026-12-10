#pragma once
#include "Pipeline/Passes/PassCommon.h"
#include "Pipeline/Passes/OpaqueSceneInputs.h"
#include "Scene/SceneChanges.h"

// Opaque ray shadows only. History is the temporal visibility estimate, never
// the spatially filtered image (feeding the latter back would blur in motion).
class ShadowDenoisePass final : public RenderGraphPass
{
    struct Params
    {
        glm::mat4 invVP, prevVP;
        glm::vec4 jitterDeltaValid;
    };
    Ref<RGFrameData> m_Frame;
    OpaqueSceneInputs m_Opaque{};
    RGTextureHandle m_Full, m_Visible, m_Output;
    RGTextureHandle m_Previous[2], m_Current[2], m_Scratch[2];
    Ref<RHITexture2D> m_History[2];
    Ref<RHIBuffer> m_Params;
    Ref<RHIDescriptorSet> m_TemporalSet, m_FilterSet;
    Ref<RHIPipeline> m_Temporal, m_Filter;
    SceneChanges::Versions m_Versions{};
    bool m_Valid = false;

    static Ref<RHIPipeline> Pipeline(const char* path, Ref<RHIDescriptorSet>& set, bool temporal)
    {
        set = RHIDescriptorSet::Create();
        if (temporal) set->BindUniformBuffer(9, nullptr);
        for (uint32_t i = temporal ? 0 : 1; i <= 5; ++i)
            set->BindTexture(i, static_cast<RHITexture2D*>(nullptr), i);
        for (uint32_t i = 6; i <= (temporal ? 7u : 6u); ++i)
            set->BindStorageTexture(i, nullptr, ImageAccess::WriteOnly, i);
        PipelineDesc desc;
        desc.isCompute = true;
        desc.shader = RHIShader::CreateCompute(path);
        desc.descriptorSets = {set};
        desc.pushConstantSize = temporal ? 0 : sizeof(int32_t);
        return RHIPipeline::Create(desc);
    }

public:
    explicit ShadowDenoisePass(Ref<RGFrameData> frame) : m_Frame(std::move(frame)) {}
    const char* GetName() const override { return "ShadowDenoise"; }

    void Setup(RenderGraphBuilder& b) override
    {
        m_Valid = false;
        m_Opaque = ReadOpaqueSceneInputs(b);
        if (!m_Opaque.IsValid()) return;
        const bool mixed = std::strcmp(m_Opaque.colorName, "ForwardOpaque.SceneColor") == 0;
        const std::string prefix = mixed ? "DeferredLight." : "Geometry.";
        m_Full = b.ReadTexture(prefix + "SoftFull");
        m_Visible = b.ReadTexture(prefix + "SoftVisible");
        if (m_Full.id == InvalidResourceId || m_Visible.id == InvalidResourceId) return;

        auto desc = b.GetTextureDesc(m_Opaque.color);
        desc.usage = TextureUsage::Storage | TextureUsage::Sampled | TextureUsage::TransferSrc;
        desc.format = Format::RGBA16F;
        m_Output = b.CreateTexture("SceneColor", desc);
        b.WriteTexture(m_Output);
        for (int i = 0; i < 2; ++i)
        {
            const std::string name = i ? "Guide" : "Visibility";
            m_Current[i] = b.CreateTexture(name, desc);
            m_Scratch[i] = b.CreateTexture("Scratch" + std::to_string(i), desc);
            b.WriteTexture(m_Current[i]);
            b.WriteTexture(m_Scratch[i]);
            Texture2DDesc history{};
            history.width = desc.width;
            history.height = desc.height;
            history.format = desc.format;
            history.usage = TextureUsage::Sampled | TextureUsage::TransferDst;
            m_History[i] = RHITexture2D::Create(history);
            auto imported = desc;
            imported.usage = history.usage;
            b.ImportTexture(m_History[i].get(), imported, "Prev" + name);
            m_Previous[i] = b.ReadTexture("Prev" + name);
            b.WriteTexture(m_Previous[i], RGAccess::CopyDst);
            b.ReadTexture(name, RGAccess::CopySrc);
            b.DescribeTextureCopy(m_Current[i], m_Previous[i], true);
        }
        m_Params = RHIBuffer::Create({sizeof(Params), BufferUsage::Uniform, true, nullptr});
        m_Temporal = Pipeline("res/shaders/ShadowTemporal.shader", m_TemporalSet, true);
        m_Filter = Pipeline("res/shaders/ShadowAtrous.shader", m_FilterSet, false);
    }

    void Execute(RenderGraphContext& ctx) override
    {
        if (!m_Temporal || !m_Filter) return;
        auto& cmd = ctx.GetCmd();
        const auto& camera = m_Frame->Camera;
        const auto versions = SceneChanges::Snapshot();
        // A moving caster can change a static receiver without any receiver velocity.
        const bool reuse = m_Valid && camera.HistoryValid && !versions.ChangedSince(m_Versions);
        m_Versions = versions;
        Params params{glm::inverse(camera.JitteredViewProj), camera.PrevJitteredViewProj,
            glm::vec4(camera.PrevJitterUV - camera.JitterUV, reuse ? 1.f : 0.f, 0.f)};
        m_Params->Upload(&params, sizeof(params));
        auto* output = ctx.GetTexture(m_Output);
        auto dispatch = [&](const Ref<RHIPipeline>& pipeline, const Ref<RHIDescriptorSet>& set, int32_t stride)
        {
            set->Apply(0);
            cmd.BindPipeline(pipeline);
            cmd.BindDescriptorSet(set, 0);
            if (stride) cmd.PushConstants(&stride, sizeof(stride));
            cmd.Dispatch((output->GetWidth()+7)/8, (output->GetHeight()+7)/8, 1);
        };

        m_TemporalSet->Reset();
        m_TemporalSet->BindUniformBuffer(9, m_Params);
        uint32_t slot = 0;
        for (auto handle : {m_Full, m_Visible, m_Opaque.depth, m_Opaque.velocity, m_Previous[0], m_Previous[1]})
        {
            m_TemporalSet->BindTexture(slot, ctx.GetTexture(handle), slot);
            ++slot;
        }
        for (uint32_t i = 0; i < 2; ++i)
            m_TemporalSet->BindStorageTexture(6+i, ctx.GetTexture(m_Current[i]), ImageAccess::WriteOnly, 6+i);
        dispatch(m_Temporal, m_TemporalSet, 0);

        cmd.PrepareTextureForSampling(ctx.GetTexture(m_Current[1]));
        auto input = m_Current[0];
        for (int i = 0; i < 3; ++i)
        {
            cmd.PrepareTextureForSampling(ctx.GetTexture(input));
            auto target = i < 2 ? m_Scratch[i] : m_Output;
            m_FilterSet->Reset();
            slot = 1;
            for (auto handle : {input, m_Current[1], m_Full, m_Visible, m_Opaque.color})
            {
                m_FilterSet->BindTexture(slot, ctx.GetTexture(handle), slot);
                ++slot;
            }
            m_FilterSet->BindStorageTexture(6, ctx.GetTexture(target), ImageAccess::WriteOnly, 6);
            dispatch(m_Filter, m_FilterSet, 1 << i);
            input = target;
        }
        for (int i = 0; i < 2; ++i)
            cmd.CopyTexture(ctx.GetTexture(m_Current[i]), ctx.GetTexture(m_Previous[i]));
        m_Valid = true;
    }
};

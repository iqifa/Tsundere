#pragma once

#include "Debug/Debug.h"
#include "Platform/RHI/RHICommandBuffer.h"
#include "Platform/RHI/RHIDescriptorSet.h"
#include "Platform/RHI/RHIPipeline.h"
#include "Platform/RHI/RHIShader.h"
#include "Platform/RHI/RHITexture.h"

#include <glm/glm.hpp>
#include <algorithm>
#include <cstdint>

struct IBLBakeConfig
{
    uint32_t prefilteredSize = 128;
    uint32_t prefilteredMipLevels = 5;
    uint32_t prefilteredSampleCount = 1024;

    uint32_t irradianceSize = 32;
    float irradianceSampleDelta = 0.025f;

    uint32_t brdfLutSize = 256;
    uint32_t brdfSampleCount = 512;

    bool operator==(const IBLBakeConfig& o) const
    {
        return prefilteredSize == o.prefilteredSize &&
               prefilteredMipLevels == o.prefilteredMipLevels &&
               prefilteredSampleCount == o.prefilteredSampleCount &&
               irradianceSize == o.irradianceSize &&
               irradianceSampleDelta == o.irradianceSampleDelta &&
               brdfLutSize == o.brdfLutSize &&
               brdfSampleCount == o.brdfSampleCount;
    }
    bool operator!=(const IBLBakeConfig& o) const { return !(*this == o); }
};

struct IBLMaps
{
    Ref<RHITextureCube> prefilteredMap;
    Ref<RHITextureCube> irradianceMap;
    Ref<RHITexture2D> brdfLUT;
    uint32_t prefilteredMipLevels = 0;

    bool IsReady() const
    {
        return prefilteredMap != nullptr &&
               irradianceMap != nullptr &&
               brdfLUT != nullptr &&
               prefilteredMipLevels > 0;
    }
};

// Generates Split-Sum IBL maps (Specular Prefiltered CubeMap, Diffuse Irradiance CubeMap,
// and BRDF Integration LUT) on the GPU via compute shaders. Runs once per source cubemap
// change and is a no-op on subsequent frames.
class IBLBaker
{
public:
    bool BakeIfNeeded(RHICommandBuffer& cmd,
                      const Ref<RHITextureCube>& sourceEnv,
                      const IBLBakeConfig& config = {})
    {
        if (!sourceEnv || sourceEnv->GetNativeID() == 0)
            return false;

        const uintptr_t sourceId = sourceEnv->GetNativeID();
        const bool configChanged = (m_Config != config);
        if (!configChanged && m_BakedSourceID == sourceId && m_Maps.IsReady())
            return true;

        if (!EnsureResources(sourceEnv, config))
            return false;

        // 1. BRDF Integration LUT (environment-independent; bake once or on config change).
        if (!m_BrdfBaked || configChanged)
        {
            cmd.PrepareTextureForStorage(m_Maps.brdfLUT.get());

            m_BrdfSet->Reset();
            m_BrdfSet->BindStorageTexture(0, m_Maps.brdfLUT.get(), ImageAccess::WriteOnly, 0);
            m_BrdfSet->Apply(0);

            const glm::vec4 params(
                static_cast<float>(m_Config.brdfLutSize),
                static_cast<float>(m_Config.brdfSampleCount),
                0.0f, 0.0f);
            cmd.BindPipeline(m_BrdfPipeline);
            cmd.BindDescriptorSet(m_BrdfSet, 0);
            cmd.PushConstants(&params, sizeof(params));
            const uint32_t groups = (m_Config.brdfLutSize + 7u) / 8u;
            cmd.Dispatch(groups, groups, 1u);

            cmd.PrepareTextureForSampling(m_Maps.brdfLUT.get());
            m_BrdfBaked = true;
        }

        // 2. Diffuse Irradiance CubeMap.
        {
            cmd.PrepareCubeMapForStorage(m_Maps.irradianceMap.get());

            m_IrradianceSet->Reset();
            m_IrradianceSet->BindCubeMap(0, sourceEnv, 0);
            m_IrradianceSet->BindStorageCubeMap(1, m_Maps.irradianceMap.get(), ImageAccess::WriteOnly, 1, 0);
            m_IrradianceSet->Apply(0);

            const glm::vec4 params(
                static_cast<float>(m_Config.irradianceSize),
                m_Config.irradianceSampleDelta,
                0.0f, 0.0f);
            cmd.BindPipeline(m_IrradiancePipeline);
            cmd.BindDescriptorSet(m_IrradianceSet, 0);
            cmd.PushConstants(&params, sizeof(params));
            const uint32_t groups = (m_Config.irradianceSize + 7u) / 8u;
            cmd.Dispatch(groups, groups, 6u);

            cmd.PrepareCubeMapForSampling(m_Maps.irradianceMap.get());
        }

        // 3. Specular Prefiltered Environment CubeMap (per-mip GGX convolution).
        {
            cmd.PrepareCubeMapForStorage(m_Maps.prefilteredMap.get());

            const uint32_t mips = m_Maps.prefilteredMipLevels;
            const float sourceRes = static_cast<float>(std::max<uint32_t>(1u, sourceEnv->GetSize()));

            for (uint32_t mip = 0; mip < mips; ++mip)
            {
                const uint32_t mipSize = std::max<uint32_t>(1u, m_Config.prefilteredSize >> mip);
                const float roughness = (mips > 1u)
                    ? static_cast<float>(mip) / static_cast<float>(mips - 1u)
                    : 0.0f;

                m_PrefilterSet->Reset();
                m_PrefilterSet->BindCubeMap(0, sourceEnv, 0);
                m_PrefilterSet->BindStorageCubeMap(1, m_Maps.prefilteredMap.get(), ImageAccess::WriteOnly, 1, mip);
                m_PrefilterSet->Apply(0);

                const glm::vec4 params(
                    roughness,
                    static_cast<float>(mipSize),
                    static_cast<float>(m_Config.prefilteredSampleCount),
                    sourceRes);
                cmd.BindPipeline(m_PrefilterPipeline);
                cmd.BindDescriptorSet(m_PrefilterSet, 0);
                cmd.PushConstants(&params, sizeof(params));
                const uint32_t groups = (mipSize + 7u) / 8u;
                cmd.Dispatch(groups, groups, 6u);
            }

            cmd.PrepareCubeMapForSampling(m_Maps.prefilteredMap.get());
        }

        cmd.ResourceBarrier(BarrierFlags::ShaderImage | BarrierFlags::TextureFetch);
        m_BakedSourceID = sourceId;

        Info_Core("[IBLBaker]: baked IBL maps (prefilter={}x{} {} mips, irradiance={}x{}, brdfLUT={}x{})",
            m_Config.prefilteredSize, m_Config.prefilteredSize, m_Maps.prefilteredMipLevels,
            m_Config.irradianceSize, m_Config.irradianceSize,
            m_Config.brdfLutSize, m_Config.brdfLutSize);
        return true;
    }

    void Invalidate() { m_BakedSourceID = 0; }
    const IBLMaps& GetMaps() const { return m_Maps; }
    bool IsBaked() const { return m_BakedSourceID != 0 && m_Maps.IsReady(); }

private:
    static uint32_t ClampMipLevels(uint32_t size, uint32_t requested)
    {
        uint32_t maxMips = 1;
        while ((size >> maxMips) > 0)
            ++maxMips;
        return std::clamp(requested, 1u, maxMips);
    }

    bool EnsureResources(const Ref<RHITextureCube>& sourceEnv, const IBLBakeConfig& config)
    {
        const bool needAlloc = !m_Maps.IsReady() || m_Config != config;
        if (needAlloc)
        {
            m_Config = config;
            const uint32_t mips = ClampMipLevels(m_Config.prefilteredSize, m_Config.prefilteredMipLevels);

            TextureCubeDesc prefilterDesc;
            prefilterDesc.size = m_Config.prefilteredSize;
            prefilterDesc.format = Format::RGBA16F;
            prefilterDesc.minFilter = FilterMode::Linear;
            prefilterDesc.magFilter = FilterMode::Linear;
            prefilterDesc.mipLevels = mips;
            prefilterDesc.usage = TextureUsage::Sampled | TextureUsage::Storage;
            m_Maps.prefilteredMap = RHITextureCube::Create(prefilterDesc);
            m_Maps.prefilteredMipLevels = mips;

            TextureCubeDesc irradianceDesc;
            irradianceDesc.size = m_Config.irradianceSize;
            irradianceDesc.format = Format::RGBA16F;
            irradianceDesc.minFilter = FilterMode::Linear;
            irradianceDesc.magFilter = FilterMode::Linear;
            irradianceDesc.mipLevels = 1;
            irradianceDesc.usage = TextureUsage::Sampled | TextureUsage::Storage;
            m_Maps.irradianceMap = RHITextureCube::Create(irradianceDesc);

            Texture2DDesc lutDesc;
            lutDesc.width = m_Config.brdfLutSize;
            lutDesc.height = m_Config.brdfLutSize;
            lutDesc.format = Format::RGBA16F;
            lutDesc.minFilter = FilterMode::Linear;
            lutDesc.magFilter = FilterMode::Linear;
            lutDesc.wrapS = WrapMode::ClampToEdge;
            lutDesc.wrapT = WrapMode::ClampToEdge;
            lutDesc.usage = TextureUsage::Sampled | TextureUsage::Storage;
            m_Maps.brdfLUT = RHITexture2D::Create(lutDesc);
            m_BrdfBaked = false;
        }

        if (!m_Maps.IsReady())
            return false;

        if (!m_PrefilterPipeline)
        {
            m_PrefilterShader = RHIShader::Create("res/shaders/IBLPrefilter.shader");
            m_PrefilterSet = RHIDescriptorSet::Create();
            m_PrefilterSet->BindCubeMap(0, sourceEnv, 0);
            m_PrefilterSet->BindStorageCubeMap(1, m_Maps.prefilteredMap.get(), ImageAccess::WriteOnly, 1, 0);

            PipelineDesc desc;
            desc.shader = m_PrefilterShader;
            desc.isCompute = true;
            desc.descriptorSets = { m_PrefilterSet };
            desc.pushConstantSize = sizeof(glm::vec4);
            m_PrefilterPipeline = RHIPipeline::Create(desc);
        }

        if (!m_IrradiancePipeline)
        {
            m_IrradianceShader = RHIShader::Create("res/shaders/IBLIrradiance.shader");
            m_IrradianceSet = RHIDescriptorSet::Create();
            m_IrradianceSet->BindCubeMap(0, sourceEnv, 0);
            m_IrradianceSet->BindStorageCubeMap(1, m_Maps.irradianceMap.get(), ImageAccess::WriteOnly, 1, 0);

            PipelineDesc desc;
            desc.shader = m_IrradianceShader;
            desc.isCompute = true;
            desc.descriptorSets = { m_IrradianceSet };
            desc.pushConstantSize = sizeof(glm::vec4);
            m_IrradiancePipeline = RHIPipeline::Create(desc);
        }

        if (!m_BrdfPipeline)
        {
            m_BrdfShader = RHIShader::Create("res/shaders/IBLBrdfLUT.shader");
            m_BrdfSet = RHIDescriptorSet::Create();
            m_BrdfSet->BindStorageTexture(0, m_Maps.brdfLUT.get(), ImageAccess::WriteOnly, 0);

            PipelineDesc desc;
            desc.shader = m_BrdfShader;
            desc.isCompute = true;
            desc.descriptorSets = { m_BrdfSet };
            desc.pushConstantSize = sizeof(glm::vec4);
            m_BrdfPipeline = RHIPipeline::Create(desc);
        }

        return m_PrefilterPipeline && m_IrradiancePipeline && m_BrdfPipeline;
    }

    IBLBakeConfig m_Config{};
    IBLMaps m_Maps{};
    uintptr_t m_BakedSourceID = 0;
    bool m_BrdfBaked = false;

    Ref<RHIShader> m_PrefilterShader;
    Ref<RHIDescriptorSet> m_PrefilterSet;
    Ref<RHIPipeline> m_PrefilterPipeline;

    Ref<RHIShader> m_IrradianceShader;
    Ref<RHIDescriptorSet> m_IrradianceSet;
    Ref<RHIPipeline> m_IrradiancePipeline;

    Ref<RHIShader> m_BrdfShader;
    Ref<RHIDescriptorSet> m_BrdfSet;
    Ref<RHIPipeline> m_BrdfPipeline;
};

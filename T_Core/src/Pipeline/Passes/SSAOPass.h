#pragma once
#include <Pipeline/Passes/PassCommon.h>
#include "Pipeline/RenderPassRegistry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <random>

class SSAOPass : public RenderGraphPass
{
public:
	struct Settings
	{
		float radius = 0.5f;
		float bias = 0.025f;
		float intensity = 1.0f;
		float power = 1.5f;
		int kernelSize = 32;
		bool blurEnabled = true;
		int blurRadius = 4;
		float blurDepthSharpness = 50.0f;
		float blurNormalPower = 8.0f;
	};

	static Settings& GetSettings()
	{
		static Settings s_Settings;
		return s_Settings;
	}

	SSAOPass(Ref<Scene> scene, Ref<RGFrameData> frameData)
		: m_Scene(std::move(scene)), m_FrameData(std::move(frameData))
	{
		GenerateKernel();

		m_SSAOShader = RHIShader::CreateCompute("res/shaders/SSAO.shader");
		m_BlurShader = RHIShader::CreateCompute("res/shaders/AOBilateralBlur.shader");

		m_SSAOUBO = RHIBuffer::Create(BufferDesc{ sizeof(SSAOUBOData), BufferUsage::Uniform, true, nullptr });
		m_BlurHUBO = RHIBuffer::Create(BufferDesc{ sizeof(AOBlurUBOData), BufferUsage::Uniform, true, nullptr });
		m_BlurVUBO = RHIBuffer::Create(BufferDesc{ sizeof(AOBlurUBOData), BufferUsage::Uniform, true, nullptr });

		unsigned char white[4] = { 255, 255, 255, 255 };
		m_DefaultTex = RHITexture2D::Create({ 1, 1, Format::RGBA8_UNORM, FilterMode::Nearest, FilterMode::Nearest,
											  WrapMode::ClampToEdge, WrapMode::ClampToEdge, false, white });

		m_SSAODescSet = RHIDescriptorSet::Create();
		if (m_SSAODescSet)
		{
			m_SSAODescSet->BindUniformBuffer(0, m_SSAOUBO);
			m_SSAODescSet->BindStorageTexture(5, m_DefaultTex.get(), ImageAccess::WriteOnly, 5);
			m_SSAODescSet->BindTexture(10, m_DefaultTex, 10);
			m_SSAODescSet->BindTexture(13, m_DefaultTex, 13);
		}

		m_BlurHDescSet = RHIDescriptorSet::Create();
		if (m_BlurHDescSet)
		{
			m_BlurHDescSet->BindUniformBuffer(0, m_BlurHUBO);
			m_BlurHDescSet->BindStorageTexture(4, m_DefaultTex.get(), ImageAccess::ReadOnly, 4);
			m_BlurHDescSet->BindStorageTexture(5, m_DefaultTex.get(), ImageAccess::WriteOnly, 5);
			m_BlurHDescSet->BindTexture(10, m_DefaultTex, 10);
			m_BlurHDescSet->BindTexture(13, m_DefaultTex, 13);
		}

		m_BlurVDescSet = RHIDescriptorSet::Create();
		if (m_BlurVDescSet)
		{
			m_BlurVDescSet->BindUniformBuffer(0, m_BlurVUBO);
			m_BlurVDescSet->BindStorageTexture(4, m_DefaultTex.get(), ImageAccess::ReadOnly, 4);
			m_BlurVDescSet->BindStorageTexture(5, m_DefaultTex.get(), ImageAccess::WriteOnly, 5);
			m_BlurVDescSet->BindTexture(10, m_DefaultTex, 10);
			m_BlurVDescSet->BindTexture(13, m_DefaultTex, 13);
		}
	}

	const char* GetName() const override { return "SSAO"; }

	void Setup(RenderGraphBuilder& builder) override
	{
		m_Normal = builder.ReadTexture("DepthPrepass.Normal");
		m_Depth = builder.ReadTexture("DepthPrepass.Depth");
		if (m_Normal.id == InvalidResourceId || m_Depth.id == InvalidResourceId)
		{
			m_Normal = builder.ReadTexture("Gbuffer.Normal");
			m_Depth = builder.ReadTexture("Gbuffer.Depth");
		}
		m_RawAO = {};
		m_BlurTemp = {};
		m_AOOutput = {};

		if (m_Normal.id == InvalidResourceId || m_Depth.id == InvalidResourceId)
			return;

		RDGTextureDesc aoDesc;
		aoDesc.width = m_Width;
		aoDesc.height = m_Height;
		aoDesc.format = Format::R16F;
		aoDesc.minFilter = FilterMode::Linear;
		aoDesc.magFilter = FilterMode::Linear;
		aoDesc.wrapS = WrapMode::ClampToEdge;
		aoDesc.wrapT = WrapMode::ClampToEdge;
		aoDesc.usage = TextureUsage::Storage | TextureUsage::Sampled | TextureUsage::TransferSrc;

		m_RawAO = builder.CreateTexture("RawAO", aoDesc);
		m_BlurTemp = builder.CreateTexture("BlurTemp", aoDesc);
		m_AOOutput = builder.CreateTexture("AO", aoDesc);

		builder.WriteTexture(m_RawAO, RGAccess::WriteUAV);
		builder.WriteTexture(m_BlurTemp, RGAccess::WriteUAV);
		builder.WriteTexture(m_AOOutput, RGAccess::WriteUAV);
		builder.Export(m_AOOutput);

		EnsureComputePipelines();
	}

	void Execute(RenderGraphContext& context) override
	{
		if (m_AOOutput.id == InvalidResourceId || !m_SSAOPipeline || !m_BlurPipeline)
			return;

		RHITexture2D* normalTex = context.GetTexture(m_Normal);
		RHITexture2D* depthTex = context.GetTexture(m_Depth);
		RHITexture2D* rawAOTex = context.GetTexture(m_RawAO);
		RHITexture2D* blurTempTex = context.GetTexture(m_BlurTemp);
		RHITexture2D* aoOutTex = context.GetTexture(m_AOOutput);
		if (!normalTex || !depthTex || !rawAOTex || !blurTempTex || !aoOutTex)
			return;

		auto& cmd = context.GetCmd();
		const auto& settings = GetSettings();
		const auto& frameCamera = m_FrameData->Camera;
		const glm::mat4 invProj = glm::inverse(frameCamera.JitteredProjection);

		const uint32_t groupsX = (m_Width + 7u) / 8u;
		const uint32_t groupsY = (m_Height + 7u) / 8u;
		const glm::vec4 viewportSize(
			static_cast<float>(m_Width),
			static_cast<float>(m_Height),
			m_Width > 0 ? 1.0f / static_cast<float>(m_Width) : 0.0f,
			m_Height > 0 ? 1.0f / static_cast<float>(m_Height) : 0.0f);

		// 1. Raw SSAO pass
		SSAOUBOData ssaoUBO{};
		ssaoUBO.Projection = frameCamera.JitteredProjection;
		ssaoUBO.InvProjection = invProj;
		ssaoUBO.View = frameCamera.View;
		ssaoUBO.ViewportSize = viewportSize;
		ssaoUBO.Params = glm::vec4(
			std::max(settings.radius, 0.001f),
			settings.bias,
			std::max(settings.intensity, 0.0f),
			std::max(settings.power, 0.01f));
		ssaoUBO.Config = glm::ivec4(std::clamp(settings.kernelSize, 1, 64), static_cast<int>(m_FrameIndex++), 0, 0);
		ssaoUBO.Samples = m_Kernel;
		m_SSAOUBO->Upload(&ssaoUBO, sizeof(ssaoUBO));

		RHITexture2D* ssaoTarget = settings.blurEnabled ? rawAOTex : aoOutTex;
		m_SSAODescSet->Reset();
		m_SSAODescSet->BindUniformBuffer(0, m_SSAOUBO);
		m_SSAODescSet->BindStorageTexture(5, ssaoTarget, ImageAccess::WriteOnly, 5);
		m_SSAODescSet->BindTexture(10, normalTex, 10);
		m_SSAODescSet->BindTexture(13, depthTex, 13);
		m_SSAODescSet->Apply(0);

		cmd.BindPipeline(m_SSAOPipeline);
		cmd.BindDescriptorSet(m_SSAODescSet, 0);
		cmd.Dispatch(groupsX, groupsY, 1);

		if (!settings.blurEnabled)
			return;

		cmd.ResourceBarrier(BarrierFlags::ShaderImage);

		// 2. Separable bilateral blur - Horizontal (RawAO -> BlurTemp)
		AOBlurUBOData blurH{};
		blurH.InvProjection = invProj;
		blurH.ViewportSize = viewportSize;
		blurH.BlurConfig = glm::ivec4(1, 0, std::clamp(settings.blurRadius, 1, 6), 0);
		blurH.BlurWeights = glm::vec4(std::max(settings.blurDepthSharpness, 0.0f), std::max(settings.blurNormalPower, 0.0f), 0.0f, 0.0f);
		m_BlurHUBO->Upload(&blurH, sizeof(blurH));

		m_BlurHDescSet->Reset();
		m_BlurHDescSet->BindUniformBuffer(0, m_BlurHUBO);
		m_BlurHDescSet->BindStorageTexture(4, rawAOTex, ImageAccess::ReadOnly, 4);
		m_BlurHDescSet->BindStorageTexture(5, blurTempTex, ImageAccess::WriteOnly, 5);
		m_BlurHDescSet->BindTexture(10, normalTex, 10);
		m_BlurHDescSet->BindTexture(13, depthTex, 13);
		m_BlurHDescSet->Apply(0);

		cmd.BindPipeline(m_BlurPipeline);
		cmd.BindDescriptorSet(m_BlurHDescSet, 0);
		cmd.Dispatch(groupsX, groupsY, 1);

		cmd.ResourceBarrier(BarrierFlags::ShaderImage);

		// 3. Separable bilateral blur - Vertical (BlurTemp -> AO)
		AOBlurUBOData blurV = blurH;
		blurV.BlurConfig = glm::ivec4(0, 1, std::clamp(settings.blurRadius, 1, 6), 0);
		m_BlurVUBO->Upload(&blurV, sizeof(blurV));

		m_BlurVDescSet->Reset();
		m_BlurVDescSet->BindUniformBuffer(0, m_BlurVUBO);
		m_BlurVDescSet->BindStorageTexture(4, blurTempTex, ImageAccess::ReadOnly, 4);
		m_BlurVDescSet->BindStorageTexture(5, aoOutTex, ImageAccess::WriteOnly, 5);
		m_BlurVDescSet->BindTexture(10, normalTex, 10);
		m_BlurVDescSet->BindTexture(13, depthTex, 13);
		m_BlurVDescSet->Apply(0);

		cmd.BindPipeline(m_BlurPipeline);
		cmd.BindDescriptorSet(m_BlurVDescSet, 0);
		cmd.Dispatch(groupsX, groupsY, 1);
	}

	void SetViewportSize(uint32_t width, uint32_t height) override
	{
		m_Width = width;
		m_Height = height;
	}

private:
	struct SSAOUBOData
	{
		glm::mat4 Projection;
		glm::mat4 InvProjection;
		glm::mat4 View;
		glm::vec4 ViewportSize;
		glm::vec4 Params;
		glm::ivec4 Config;
		std::array<glm::vec4, 64> Samples;
	};

	struct AOBlurUBOData
	{
		glm::mat4 InvProjection;
		glm::vec4 ViewportSize;
		glm::ivec4 BlurConfig;
		glm::vec4 BlurWeights;
	};

	void GenerateKernel()
	{
		std::mt19937 rng(1337u);
		std::uniform_real_distribution<float> dist01(0.0f, 1.0f);

		for (size_t i = 0; i < m_Kernel.size(); ++i)
		{
			glm::vec3 sample(
				dist01(rng) * 2.0f - 1.0f,
				dist01(rng) * 2.0f - 1.0f,
				dist01(rng));
			if (glm::dot(sample, sample) < 1e-5f)
				sample = glm::vec3(0.0f, 0.0f, 1.0f);
			sample = glm::normalize(sample);
			sample *= dist01(rng);

			// Accelerating interpolation so more samples cluster near the origin.
			float scale = static_cast<float>(i) / static_cast<float>(m_Kernel.size());
			scale = 0.1f + (1.0f - 0.1f) * (scale * scale);
			sample *= scale;
			m_Kernel[i] = glm::vec4(sample, 0.0f);
		}

		// Shuffle deterministically so any prefix (e.g. 16 or 32 samples) still covers
		// both near and far radii evenly.
		std::shuffle(m_Kernel.begin(), m_Kernel.end(), rng);
	}

	void EnsureComputePipelines()
	{
		auto makeCompute = [](const Ref<RHIShader>& shader, const Ref<RHIDescriptorSet>& set) -> Ref<RHIPipeline>
		{
			if (!shader || !set)
				return nullptr;
			PipelineDesc desc;
			desc.shader = shader;
			desc.isCompute = true;
			desc.descriptorSets = { set };
			return RHIPipeline::Create(desc);
		};
		if (!m_SSAOPipeline)
			m_SSAOPipeline = makeCompute(m_SSAOShader, m_SSAODescSet);
		if (!m_BlurPipeline)
			m_BlurPipeline = makeCompute(m_BlurShader, m_BlurHDescSet);
	}

	Ref<Scene> m_Scene;
	Ref<RGFrameData> m_FrameData;

	Ref<RHIShader> m_SSAOShader;
	Ref<RHIShader> m_BlurShader;
	Ref<RHIBuffer> m_SSAOUBO;
	Ref<RHIBuffer> m_BlurHUBO;
	Ref<RHIBuffer> m_BlurVUBO;
	Ref<RHITexture2D> m_DefaultTex;

	Ref<RHIDescriptorSet> m_SSAODescSet;
	Ref<RHIDescriptorSet> m_BlurHDescSet;
	Ref<RHIDescriptorSet> m_BlurVDescSet;
	Ref<RHIPipeline> m_SSAOPipeline;
	Ref<RHIPipeline> m_BlurPipeline;

	std::array<glm::vec4, 64> m_Kernel{};

	RGTextureHandle m_Normal;
	RGTextureHandle m_Depth;
	RGTextureHandle m_RawAO;
	RGTextureHandle m_BlurTemp;
	RGTextureHandle m_AOOutput;

	uint32_t m_Width = 1920;
	uint32_t m_Height = 1080;
	uint32_t m_FrameIndex = 0;
};

REGISTER_RENDER_PASS(SSAOPass, "SSAO", "Lighting", 12, false)

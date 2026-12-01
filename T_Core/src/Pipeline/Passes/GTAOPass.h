#pragma once
#include <Pipeline/Passes/PassCommon.h>
#include "Pipeline/RenderPassRegistry.h"

#include <algorithm>
#include <cmath>

class GTAOPass : public RenderGraphPass
{
public:
	struct Settings
	{
		float radius = 0.75f;
		float bias = 0.005f;
		float intensity = 1.0f;
		float power = 1.25f;
		int sliceCount = 3;
		int stepsPerDir = 6;
		float falloffStart = 0.4f;
		float distributionPower = 2.0f;
		float thinOccluder = 0.0f;
		float maxScreenRadius = 256.0f;
		bool multiBounce = true;
		bool temporalNoise = false;
		bool blurEnabled = true;
		int blurRadius = 4;
		float blurDepthSharpness = 35.0f;
		float blurNormalPower = 4.0f;
	};

	static Settings& GetSettings()
	{
		static Settings s_Settings;
		return s_Settings;
	}

	GTAOPass(Ref<Scene> scene, Ref<RGFrameData> frameData)
		: m_Scene(std::move(scene)), m_FrameData(std::move(frameData))
	{
		m_GTAOShader = RHIShader::CreateCompute("res/shaders/GTAO.shader");
		m_BlurShader = RHIShader::CreateCompute("res/shaders/AOBilateralBlur.shader");

		m_GTAOUBO = RHIBuffer::Create(BufferDesc{ sizeof(GTAOUBOData), BufferUsage::Uniform, true, nullptr });
		m_BlurHUBO = RHIBuffer::Create(BufferDesc{ sizeof(AOBlurUBOData), BufferUsage::Uniform, true, nullptr });
		m_BlurVUBO = RHIBuffer::Create(BufferDesc{ sizeof(AOBlurUBOData), BufferUsage::Uniform, true, nullptr });

		unsigned char white[4] = { 255, 255, 255, 255 };
		m_DefaultTex = RHITexture2D::Create({ 1, 1, Format::RGBA8_UNORM, FilterMode::Nearest, FilterMode::Nearest,
											  WrapMode::ClampToEdge, WrapMode::ClampToEdge, false, white });

		m_GTAODescSet = RHIDescriptorSet::Create();
		if (m_GTAODescSet)
		{
			m_GTAODescSet->BindUniformBuffer(0, m_GTAOUBO);
			m_GTAODescSet->BindStorageTexture(5, m_DefaultTex.get(), ImageAccess::WriteOnly, 5);
			m_GTAODescSet->BindTexture(10, m_DefaultTex, 10);
			m_GTAODescSet->BindTexture(13, m_DefaultTex, 13);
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

	const char* GetName() const override { return "GTAO"; }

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
		if (m_AOOutput.id == InvalidResourceId || !m_GTAOPipeline || !m_BlurPipeline)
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
		m_FrameData->AOMultiBounceEnabled = settings.multiBounce;

		const auto& frameCamera = m_FrameData->Camera;
		const glm::mat4 invProj = glm::inverse(frameCamera.JitteredProjection);

		const uint32_t groupsX = (m_Width + 7u) / 8u;
		const uint32_t groupsY = (m_Height + 7u) / 8u;
		const glm::vec4 viewportSize(
			static_cast<float>(m_Width),
			static_cast<float>(m_Height),
			m_Width > 0 ? 1.0f / static_cast<float>(m_Width) : 0.0f,
			m_Height > 0 ? 1.0f / static_cast<float>(m_Height) : 0.0f);

		// Only rotate noise across frames when TAA camera jitter is active to avoid static shimmer.
		const int useTemporalNoise = (settings.temporalNoise && m_FrameData->CameraJitterEnabled) ? 1 : 0;

		// 1. Raw GTAO horizon-integration pass
		GTAOUBOData gtaoUBO{};
		gtaoUBO.Projection = frameCamera.JitteredProjection;
		gtaoUBO.InvProjection = invProj;
		gtaoUBO.View = frameCamera.View;
		gtaoUBO.ViewportSize = viewportSize;
		gtaoUBO.Params0 = glm::vec4(
			std::max(settings.radius, 0.001f),
			std::max(settings.bias, 0.0f),
			std::max(settings.intensity, 0.0f),
			std::max(settings.power, 0.01f));
		gtaoUBO.Params1 = glm::vec4(
			std::clamp(settings.falloffStart, 0.0f, 0.95f),
			std::clamp(settings.distributionPower, 1.0f, 4.0f),
			std::clamp(settings.thinOccluder, 0.0f, 0.5f),
			std::clamp(settings.maxScreenRadius, 8.0f, 512.0f));
		gtaoUBO.Config = glm::ivec4(
			std::clamp(settings.sliceCount, 1, 8),
			std::clamp(settings.stepsPerDir, 1, 16),
			static_cast<int>(m_FrameIndex++),
			useTemporalNoise);
		m_GTAOUBO->Upload(&gtaoUBO, sizeof(gtaoUBO));

		RHITexture2D* gtaoTarget = settings.blurEnabled ? rawAOTex : aoOutTex;
		m_GTAODescSet->Reset();
		m_GTAODescSet->BindUniformBuffer(0, m_GTAOUBO);
		m_GTAODescSet->BindStorageTexture(5, gtaoTarget, ImageAccess::WriteOnly, 5);
		m_GTAODescSet->BindTexture(10, normalTex, 10);
		m_GTAODescSet->BindTexture(13, depthTex, 13);
		m_GTAODescSet->Apply(0);

		cmd.BindPipeline(m_GTAOPipeline);
		cmd.BindDescriptorSet(m_GTAODescSet, 0);
		cmd.Dispatch(groupsX, groupsY, 1);

		if (!settings.blurEnabled)
			return;

		cmd.ResourceBarrier(BarrierFlags::ShaderImage);

		// 2. Separable bilateral blur - Horizontal (RawAO -> BlurTemp)
		AOBlurUBOData blurH{};
		blurH.InvProjection = invProj;
		blurH.ViewportSize = viewportSize;
		blurH.BlurConfig = glm::ivec4(1, 0, std::clamp(settings.blurRadius, 1, 6), 0);
		blurH.BlurWeights = glm::vec4(
			std::max(settings.blurDepthSharpness, 0.0f),
			std::max(settings.blurNormalPower, 0.0f),
			0.0f,
			0.0f);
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
	struct GTAOUBOData
	{
		glm::mat4 Projection;
		glm::mat4 InvProjection;
		glm::mat4 View;
		glm::vec4 ViewportSize;
		glm::vec4 Params0;
		glm::vec4 Params1;
		glm::ivec4 Config;
	};

	struct AOBlurUBOData
	{
		glm::mat4 InvProjection;
		glm::vec4 ViewportSize;
		glm::ivec4 BlurConfig;
		glm::vec4 BlurWeights;
	};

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
		if (!m_GTAOPipeline)
			m_GTAOPipeline = makeCompute(m_GTAOShader, m_GTAODescSet);
		if (!m_BlurPipeline)
			m_BlurPipeline = makeCompute(m_BlurShader, m_BlurHDescSet);
	}

	Ref<Scene> m_Scene;
	Ref<RGFrameData> m_FrameData;

	Ref<RHIShader> m_GTAOShader;
	Ref<RHIShader> m_BlurShader;
	Ref<RHIBuffer> m_GTAOUBO;
	Ref<RHIBuffer> m_BlurHUBO;
	Ref<RHIBuffer> m_BlurVUBO;
	Ref<RHITexture2D> m_DefaultTex;

	Ref<RHIDescriptorSet> m_GTAODescSet;
	Ref<RHIDescriptorSet> m_BlurHDescSet;
	Ref<RHIDescriptorSet> m_BlurVDescSet;
	Ref<RHIPipeline> m_GTAOPipeline;
	Ref<RHIPipeline> m_BlurPipeline;

	RGTextureHandle m_Normal;
	RGTextureHandle m_Depth;
	RGTextureHandle m_RawAO;
	RGTextureHandle m_BlurTemp;
	RGTextureHandle m_AOOutput;

	uint32_t m_Width = 1920;
	uint32_t m_Height = 1080;
	uint32_t m_FrameIndex = 0;
};

REGISTER_RENDER_PASS(GTAOPass, "GTAO", "Lighting", 12, true)

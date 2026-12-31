#pragma once

#include "Pipeline/Passes/ForwardMeshRenderer.h"
#include "Pipeline/RenderPassRegistry.h"

class TransparentPass : public RenderGraphPass
{
public:
	TransparentPass(Ref<Scene> scene, Ref<RGFrameData> frameData)
		: m_Scene(scene), m_FrameData(frameData)
	{
		PipelineDesc desc;
		desc.cullMode = CullMode::Back;
		desc.depthTest = true;
		desc.depthWrite = false;
		desc.depthOp = CompareOp::GreaterEqual;
		desc.srcBlend = BlendFactor::SrcAlpha;
		desc.dstBlend = BlendFactor::OneMinusSrcAlpha;
		desc.pushConstantSize = sizeof(DrawPushConstants);
		desc.renderingSignature.colorFormats = { Format::RGBA8_UNORM };
		desc.renderingSignature.depthFormat = Format::D32_SFLOAT_S8_UINT;
		m_MeshRenderer.ConfigurePipeline(std::move(desc));
	}

	const char* GetName() const override { return "Transparent"; }

	void SetViewportSize(uint32_t width, uint32_t height) override
	{
		m_Width = width;
		m_Height = height;
	}

	void Setup(RenderGraphBuilder& builder) override
	{
		m_SceneColor = {};
		if (!IsWaterPass())
		{
			m_Probes = builder.ReadTexture("SurfelGI.Probes");
			m_ProbeUsage = builder.ReadBuffer("SurfelGI.ProbeUsage");
			if (m_ProbeUsage.id != InvalidResourceId)
				builder.WriteBuffer(m_ProbeUsage);
			m_ShadowMap = builder.ReadTexture("ShadowMap.Depth");
		}
		// ReadTexture records a dependency. Stop at the first available composite.
		m_BaseColor = {};
		for (const char* name : {"Skybox.SceneColor", "TAA.SceneColor", "Water.SceneColor",
			"ShadowDenoise.SceneColor", "ForwardOpaque.SceneColor", "DeferredLight.Light", "Geometry.SceneColor"})
		{
			m_BaseColor = builder.ReadTexture(name, RGAccess::CopySrc);
			if (m_BaseColor.id == InvalidResourceId)
				continue;
			builder.ReadTexture(name, RGAccess::ReadSRV);
			break;
		}
		if (m_BaseColor.id == InvalidResourceId)
			return;

		m_OpaqueDepth = {};
		if (!IsWaterPass())
			m_OpaqueDepth = builder.ReadTexture("TAA.Depth", RGAccess::CopySrc);
		m_StableProjection = m_OpaqueDepth.id != InvalidResourceId;
		for (const char* name : {"ForwardOpaque.Depth", "Gbuffer.Depth", "Geometry.Depth"})
		{
			if (m_OpaqueDepth.id != InvalidResourceId)
				break;
			m_OpaqueDepth = builder.ReadTexture(name, RGAccess::CopySrc);
		}
		if (m_OpaqueDepth.id == InvalidResourceId)
			return;

		RDGTextureDesc color;
		color.width = m_Width;
		color.height = m_Height;
		color.format = builder.GetTextureDesc(m_BaseColor).format;
		color.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled | TextureUsage::TransferDst;
		if (IsWaterPass())
			color.usage = color.usage | TextureUsage::TransferSrc;

		PipelineDesc pipeDesc;
		pipeDesc.cullMode = CullMode::Back;
		pipeDesc.depthTest = true;
		pipeDesc.depthWrite = false;
		pipeDesc.depthOp = CompareOp::GreaterEqual;
		pipeDesc.srcBlend = BlendFactor::SrcAlpha;
		pipeDesc.dstBlend = BlendFactor::OneMinusSrcAlpha;
		pipeDesc.pushConstantSize = sizeof(DrawPushConstants);
		pipeDesc.renderingSignature.colorFormats = { color.format };
		pipeDesc.renderingSignature.depthFormat = Format::D32_SFLOAT_S8_UINT;
		m_MeshRenderer.ConfigurePipeline(std::move(pipeDesc));

		m_SceneColor = builder.CreateTexture("SceneColor", color);
		builder.WriteTexture(m_SceneColor, RGAccess::CopyDst);
		builder.SetColorOutput(0, m_SceneColor, RGLoadOp::Load);
		builder.SetDepthOutput(m_OpaqueDepth, RGLoadOp::Load, 0.0f, true);

		// Sample a copy so OpenGL can keep the original bound for depth testing.
		RDGTextureDesc depth = color;
		depth.format = Format::D32_SFLOAT_S8_UINT;
		depth.usage = TextureUsage::Sampled | TextureUsage::TransferDst;
		depth.minFilter = FilterMode::Nearest;
		depth.magFilter = FilterMode::Nearest;
		m_OpaqueDepthSample = builder.CreateTexture("OpaqueDepth", depth);
		builder.WriteTexture(m_OpaqueDepthSample, RGAccess::CopyDst);
		builder.ReadTexture("OpaqueDepth");
		builder.DescribeTextureCopy(m_BaseColor, m_SceneColor);
		builder.DescribeTextureCopy(m_OpaqueDepth, m_OpaqueDepthSample);
		builder.Export(m_SceneColor);
	}

	void BeforeRender(RenderGraphContext& context) override
	{
		if (m_SceneColor.id == InvalidResourceId)
			return;
		auto& cmd = context.GetCmd();
		m_MeshRenderer.PrepareDefaultCube(cmd);
		if (!IsWaterPass() && currentcamera && currentcamera->skybox && currentcamera->skybox->m_Cmp && m_FrameData)
		{
			if (m_FrameData->IBL.BakeIfNeeded(cmd, currentcamera->skybox->m_Cmp))
				currentcamera->skybox->m_IBLMaps = m_FrameData->IBL.GetMaps();
		}
		cmd.CopyTexture(context.GetTexture(m_BaseColor), context.GetTexture(m_SceneColor));
		cmd.CopyTexture(context.GetTexture(m_OpaqueDepth), context.GetTexture(m_OpaqueDepthSample));
	}

	void Execute(RenderGraphContext& context) override
	{
		if (m_SceneColor.id == InvalidResourceId)
			return;

		struct DrawItem
		{
			Ref<RHIMesh> mesh;
			Ref<Engine::Material> material;
			glm::mat4 model;
			glm::mat4 previous;
			float depth;
		};
		std::vector<DrawItem> items;
		const auto& view = m_FrameData->Camera.View;
		ForwardMeshRenderer::VisitReadyMeshes(*m_Scene, *m_FrameData,
			[&](const Ref<RHIMesh>& mesh, const Ref<Engine::Material>& material,
				const glm::mat4& model, const glm::mat4& previous)
			{
				const auto& shader = material->GetShader()->GetReflection();
				if (shader.Transparent && shader.Water == IsWaterPass())
					items.push_back({ mesh, material, model, previous, -(view * model[3]).z });
			});
		if (items.empty())
			return;

		std::stable_sort(items.begin(), items.end(),
			[](const DrawItem& a, const DrawItem& b) { return a.depth > b.depth; });
		auto& cmd = context.GetCmd();
		ForwardMeshRenderer::Textures textures{
			m_ShadowMap.id != InvalidResourceId ? context.GetTexture(m_ShadowMap) : nullptr,
			context.GetTexture(m_BaseColor),
			context.GetTexture(m_OpaqueDepthSample)
		};
		if (m_FrameData && m_FrameData->IBLEnabled && m_FrameData->IBL.IsBaked())
		{
			const auto& maps = m_FrameData->IBL.GetMaps();
			textures.iblPrefilter = maps.prefilteredMap;
			textures.iblIrradiance = maps.irradianceMap;
			textures.iblBrdfLUT = maps.brdfLUT.get();
		}
		if (m_FrameData->SurfelProbeFeedback && m_Probes.id != InvalidResourceId &&
			m_ProbeUsage.id != InvalidResourceId && context.GetBuffer(m_ProbeUsage) == m_FrameData->SurfelProbeFeedback.get())
		{
			textures.surfelProbes = context.GetTexture(m_Probes);
			textures.surfelFeedback = m_FrameData->SurfelProbeFeedback;
		}
		PreparePassResources(*m_Scene, textures);
		if (textures.passUniforms)
			m_MeshRenderer.UploadCamera(*m_FrameData, m_StableProjection);
		else
			m_MeshRenderer.UploadFrame(*m_Scene, *m_FrameData, textures.shadow, m_StableProjection);
		for (const auto& item : items)
			m_MeshRenderer.Draw(cmd, *item.mesh, item.material, item.model, item.previous, textures);
	}

protected:
	virtual bool IsWaterPass() const { return false; }
	virtual void PreparePassResources(const Scene&, ForwardMeshRenderer::Textures&) {}

private:
	Ref<Scene> m_Scene;
	Ref<RGFrameData> m_FrameData;
	ForwardMeshRenderer m_MeshRenderer;
	RGTextureHandle m_ShadowMap;
	RGTextureHandle m_Probes;
	RGBufferHandle m_ProbeUsage;
	bool m_StableProjection = false;
	RGTextureHandle m_BaseColor;
	RGTextureHandle m_OpaqueDepth;
	RGTextureHandle m_OpaqueDepthSample;
	RGTextureHandle m_SceneColor;
	uint32_t m_Width = 1920;
	uint32_t m_Height = 1080;
};

REGISTER_RENDER_PASS(TransparentPass, "Transparent", "Base", 25, true)

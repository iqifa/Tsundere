#pragma once
#include "Pipeline/Passes/ForwardMeshRenderer.h"
#include "Pipeline/RenderGraphPass.h"
#include "Pipeline/RenderPassRegistry.h"

// Unified Pre-Z (Depth + World-Normal Prepass) for both Forward and Deferred pipelines.
// - Forward (1x or 4x MSAA): populates Depth/DepthMS + Normal for Early-Z in GeometryPass
//   and resolved 1x Depth/Normal for SSAO/GTAO.
// - Deferred (1x): populates Depth for Early-Z in GbufferPass (eliminates overdraw across
//   the 5-MRT GBuffer attachments and material texture fetches).
class DepthPrepass : public RenderGraphPass
{
public:
	DepthPrepass(Ref<Scene> scene, Ref<RGFrameData> frameData)
		: m_Scene(std::move(scene)), m_FrameData(std::move(frameData))
	{
		m_Shader = RHIShader::Create("res/shaders/DepthPrepass.shader");
		m_CameraUBO = RHIBuffer::Create(BufferDesc{ sizeof(CameraUBO), BufferUsage::Uniform, true, nullptr });
		m_DescriptorSet = RHIDescriptorSet::Create();
		if (m_DescriptorSet)
			m_DescriptorSet->BindUniformBuffer(2, m_CameraUBO);

		m_VertexLayout.stride = sizeof(Vertex);
		m_VertexLayout.attributes = {
			{ 0, VertexFormat::Float3, offsetof(Vertex, Position) },
			{ 1, VertexFormat::Float3, offsetof(Vertex, Normal) },
		};
	}

	const char* GetName() const override { return "DepthPrepass"; }

	void Setup(RenderGraphBuilder& builder) override
	{
		const uint32_t samples = m_Deferred ? 1u : m_SampleCount;

		RDGTextureDesc normalDesc;
		normalDesc.width = m_Width;
		normalDesc.height = m_Height;
		normalDesc.format = Format::RGBA16F;
		normalDesc.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled | TextureUsage::TransferSrc;

		RDGTextureDesc depthDesc;
		depthDesc.width = m_Width;
		depthDesc.height = m_Height;
		depthDesc.format = Format::D32_SFLOAT_S8_UINT;
		depthDesc.usage = TextureUsage::DepthStencil | TextureUsage::Sampled | TextureUsage::TransferSrc;
		depthDesc.minFilter = FilterMode::Nearest;
		depthDesc.magFilter = FilterMode::Nearest;

		m_Normal = builder.CreateTexture("Normal", normalDesc);
		m_Depth = builder.CreateTexture("Depth", depthDesc);
		m_DepthMS = {};

		if (samples > 1)
		{
			RDGTextureDesc normalMSDesc = normalDesc;
			normalMSDesc.sampleCount = samples;
			normalMSDesc.usage = TextureUsage::ColorAttachment;

			RDGTextureDesc depthMSDesc = depthDesc;
			depthMSDesc.sampleCount = samples;
			depthMSDesc.usage = TextureUsage::DepthStencil;

			RGTextureHandle normalMS = builder.CreateTexture("NormalMS", normalMSDesc);
			m_DepthMS = builder.CreateTexture("DepthMS", depthMSDesc);

			builder.SetColorOutput(0, normalMS, RGLoadOp::Clear, { 0.0f, 0.0f, 0.0f, 0.0f });
			builder.SetDepthOutput(m_DepthMS, RGLoadOp::Clear, 0.0f);
			builder.SetColorResolve(0, m_Normal);
			builder.SetDepthResolve(m_Depth);
		}
		else
		{
			builder.SetColorOutput(0, m_Normal, RGLoadOp::Clear, { 0.0f, 0.0f, 0.0f, 0.0f });
			builder.SetDepthOutput(m_Depth, RGLoadOp::Clear, 0.0f);
		}

		builder.Export(m_Normal);
		builder.Export(m_Depth);

		if (m_PipelineSampleCount != samples)
		{
			m_Pipeline.reset();
			m_PipelineSampleCount = samples;
		}
		if (!m_Pipeline && m_Shader && m_DescriptorSet)
		{
			PipelineDesc desc;
			desc.shader = m_Shader;
			desc.vertexLayout = m_VertexLayout;
			desc.topology = PrimitiveTopology::Triangles;
			// Match opaque geometry and G-buffer draws. A culled back face
			// must not occlude the surface that will actually be shaded.
			desc.cullMode = CullMode::Back;
			desc.depthTest = true;
			desc.depthWrite = true;
			desc.depthOp = CompareOp::Greater;
			desc.pushConstantSize = sizeof(DrawPushConstants);
			desc.descriptorSets = { m_DescriptorSet };
			m_Pipeline = builder.CreatePipeline(m_Shader, m_VertexLayout, &desc);
		}
	}

	void Execute(RenderGraphContext& context) override
	{
		if (!m_Pipeline || !m_DescriptorSet || !m_Scene || !m_FrameData)
			return;

		auto& cmd = context.GetCmd();
		const auto& frameCamera = m_FrameData->Camera;
		CameraUBO camera{};
		camera.jitteredViewProj = frameCamera.JitteredViewProj;
		camera.viewProj = frameCamera.ViewProj;
		camera.prevViewProj = frameCamera.PrevViewProj;
		m_CameraUBO->Upload(&camera, sizeof(camera));

		cmd.SetDepthTest(true);
		cmd.SetDepthFunc(CompareOp::Greater);

		m_DescriptorSet->Reset();
		m_DescriptorSet->BindUniformBuffer(2, m_CameraUBO);
		m_DescriptorSet->Apply(0);

		cmd.BindPipeline(m_Pipeline);
		cmd.BindDescriptorSet(m_DescriptorSet, 0);

		ForwardMeshRenderer::VisitReadyMeshes(*m_Scene, *m_FrameData,
			[&](const Ref<RHIMesh>& mesh, const Ref<Engine::Material>& material,
				const glm::mat4& model, const glm::mat4& previous)
			{
				const auto& reflection = material->GetShader()->GetReflection();
				if (reflection.Transparent)
					return;
				if (m_Deferred && reflection.RenderPass == MaterialRenderPass::GBuffer &&
					material->GetFloat("u_AlphaCutoff") > 0.0f)
					return; // G-buffer performs the coverage test and writes the surviving depth.
				if (!m_Deferred && reflection.RenderPass == MaterialRenderPass::GBuffer)
					return;
				PushDrawModel(cmd, model, previous);
				mesh->Draw(cmd);
			});
	}

	void SetViewportSize(uint32_t width, uint32_t height) override
	{
		m_Width = width;
		m_Height = height;
	}

	void SetSampleCount(uint32_t samples)
	{
		samples = samples > 1 ? samples : 1u;
		if (samples == m_SampleCount)
			return;
		m_SampleCount = samples;
		m_Pipeline.reset();
	}

	void SetDeferredMode(bool deferred)
	{
		if (m_Deferred == deferred)
			return;
		m_Deferred = deferred;
		m_Pipeline.reset();
	}

private:
	Ref<Scene> m_Scene;
	Ref<RGFrameData> m_FrameData;
	Ref<RHIShader> m_Shader;
	Ref<RHIBuffer> m_CameraUBO;
	Ref<RHIDescriptorSet> m_DescriptorSet;
	Ref<RHIPipeline> m_Pipeline;
	VertexLayout m_VertexLayout;

	RGTextureHandle m_Normal;
	RGTextureHandle m_Depth;
	RGTextureHandle m_DepthMS;

	uint32_t m_Width = 1920;
	uint32_t m_Height = 1080;
	uint32_t m_SampleCount = 4;
	uint32_t m_PipelineSampleCount = 0;
	bool m_Deferred = false;
};

REGISTER_RENDER_PASS(DepthPrepass, "DepthPrepass", "Base", 8, true)

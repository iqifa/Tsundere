#pragma once

#include "Pipeline/Passes/PassCommon.h"
#include "Pipeline/PathTracing/PathTraceBaseColorCache.h"

class SurfelGIPass final : public RenderGraphPass
{
public:
	explicit SurfelGIPass(Ref<RGFrameData> frameData) : m_FrameData(std::move(frameData)) {}

	const char* GetName() const override { return "SurfelGI"; }
	void SetViewportSize(uint32_t width, uint32_t height) { m_Width = width; m_Height = height; }
	void SetUpdatesPerFrame(uint32_t count) { m_Updates = glm::clamp(count, 512u, Capacity); }
	void SetSky(Ref<RHITextureCube> sky, float intensity)
	{
		if (m_Sky != sky || m_SkyIntensity != intensity)
			m_Relight = true;
		m_Sky = std::move(sky);
		m_SkyIntensity = intensity;
	}
	void Reset() { m_Reset = true; }

	// This should run even when the raster Ray Query shadow variant is disabled.
	static bool HasScene(const Ref<PathTraceScene>& scene)
	{
		return scene && scene->IsReady() && scene->GetRayTracingScene() &&
			scene->GetRayTracingScene()->IsValid();
	}

	bool Prepare()
	{
		if (m_Pipeline)
			return true;
		if (m_InitializationAttempted)
			return false;
		m_InitializationAttempted = true;

		auto shader = RHIShader::CreateCompute("res/shaders/SurfelGI.shader");
		if (!shader)
			return false;
		m_FrameUBO = RHIBuffer::Create({ sizeof(FrameData), BufferUsage::Uniform, true, nullptr });
		m_Cache = RHIBuffer::Create({ CacheBytes, BufferUsage::Storage, false, nullptr });
		m_Candidates = RHIBuffer::Create({ CandidateBytes, BufferUsage::Storage, false, nullptr });
		TextureCubeDesc skyDesc;
		skyDesc.size = 1;
		skyDesc.format = Format::RGBA8_UNORM;
		skyDesc.mipLevels = 1;
		skyDesc.usage = TextureUsage::Sampled;
		m_EmptySky = RHITextureCube::Create(skyDesc);
		m_Set = RHIDescriptorSet::Create();
		if (!m_FrameUBO || !m_Cache || !m_Candidates || !m_EmptySky || !m_Set)
			return false;
		m_Set->BindUniformBuffer(0, m_FrameUBO);
		m_Set->BindStorageTexture(1, nullptr, ImageAccess::WriteOnly, 1);
		m_Set->BindStorageBuffer(2, nullptr);
		m_Set->BindStorageBuffer(3, nullptr);
		m_Set->BindCubeMap(4, m_EmptySky, 4);
		m_Set->BindStorageBuffer(5, nullptr);
		m_Set->BindStorageBuffer(6, m_Cache);
		m_Set->BindStorageBuffer(7, m_Candidates);
		m_Set->BindStorageBuffer(9, nullptr);
		m_Set->BindTexture(10, nullptr, 10);
		m_Set->BindStorageBuffer(11, nullptr);
		m_Set->BindStorageBuffer(12, nullptr);
		m_Set->BindAccelerationStructure(13, nullptr);
		m_Set->BindTexture(14, nullptr, 14);

		PipelineDesc desc;
		desc.isCompute = true;
		desc.shader = shader;
		desc.pushConstantSize = sizeof(glm::uvec4);
		desc.descriptorSets = { m_Set };
		m_Pipeline = RHIPipeline::Create(desc);
		return !!m_Pipeline;
	}

	void Setup(RenderGraphBuilder& builder) override
	{
		m_Normal = builder.ReadTexture("Gbuffer.Normal");
		m_Depth = builder.ReadTexture("Gbuffer.Depth");
		if (!Prepare() || m_Normal.id == InvalidResourceId || m_Depth.id == InvalidResourceId)
			return;

		auto cache = builder.ImportBuffer(m_Cache.get(), { CacheBytes, BufferUsage::Storage }, "Cache");
		builder.WriteBuffer(cache);
		auto candidates = builder.ImportBuffer(m_Candidates.get(), { CandidateBytes, BufferUsage::Storage }, "Candidates");
		builder.WriteBuffer(candidates);

		RDGTextureDesc desc;
		desc.width = m_Width;
		desc.height = m_Height;
		desc.format = Format::RGBA16F;
		desc.usage = TextureUsage::Storage | TextureUsage::Sampled | TextureUsage::TransferSrc;
		m_Output = builder.CreateTexture("Irradiance", desc);
		builder.WriteTexture(m_Output);
		builder.Export(m_Output);
	}

	void Execute(RenderGraphContext& context) override
	{
		const auto& scene = m_FrameData->HardwareScene;
		auto* output = context.GetTexture(m_Output);
		if (!m_Pipeline || !output || !HasScene(scene))
			return;
		auto& cmd = context.GetCmd();
		const bool hasMaterials = m_BaseColors.Prepare(cmd, *scene);
		if (m_LastScene != scene.get() || m_LastGeometryRevision != scene->GetGeometryRevision())
			Reset();
		if (m_Relight || m_LastLightingRevision != scene->GetLightingRevision())
		{
			++m_LightingEpoch;
			m_RelightFrame = m_FrameNumber + 1;
			m_Relight = false;
		}
		m_LastScene = scene.get();
		m_LastGeometryRevision = scene->GetGeometryRevision();
		m_LastLightingRevision = scene->GetLightingRevision();

		FrameData ubo{};
		ubo.invViewProj = glm::inverse(m_FrameData->Camera.JitteredViewProj);
		ubo.config = {scene->GetLightCount(), Capacity, m_Width, m_Height};
		ubo.frame = {++m_FrameNumber, m_UpdateOffset, m_Reset ? 1u : 0u, m_Updates};
		ubo.relight = {m_LightingEpoch, m_RelightFrame, 0u, 0u};
		ubo.environment = {0.0f, 0.0f, 0.0f, m_Sky ? m_SkyIntensity : 0.0f};
		m_FrameUBO->Upload(&ubo, sizeof(ubo));

		const auto& geometry = scene->GetGeometry();
		m_Set->Reset();
		m_Set->BindUniformBuffer(0, m_FrameUBO);
		m_Set->BindStorageTexture(1, output, ImageAccess::WriteOnly, 1);
		m_Set->BindStorageBuffer(2, scene->GetMaterialBuffer());
		m_Set->BindStorageBuffer(3, scene->GetLightBuffer());
		auto sky = m_Sky ? m_Sky : m_EmptySky;
		cmd.PrepareCubeMapForSampling(sky.get());
		m_Set->BindCubeMap(4, sky, 4);
		m_Set->BindStorageBuffer(5, scene->GetBaseColorBuffer());
		m_Set->BindStorageBuffer(6, m_Cache);
		m_Set->BindStorageBuffer(7, m_Candidates);
		m_Set->BindStorageBuffer(9, geometry.GetInstanceBuffer());
		m_Set->BindTexture(10, context.GetTexture(m_Normal), 10);
		m_Set->BindStorageBuffer(11, geometry.GetTriangleBuffer());
		m_Set->BindStorageBuffer(12, geometry.GetTriangleAttribBuffer());
		m_Set->BindAccelerationStructure(13, scene->GetRayTracingScene());
		m_Set->BindTexture(14, context.GetTexture(m_Depth), 14);
		m_Set->Apply(0);
		cmd.BindPipeline(m_Pipeline);
		cmd.BindDescriptorSet(m_Set, 0);

		// Cache writes from the previous graph execution and each dispatch are
		// visible to subsequent dispatches on the graphics queue.
		cmd.ResourceBarrier(BarrierFlags::StorageBuffer);
		Dispatch(cmd, Clear, Capacity / 64);
		cmd.ResourceBarrier(BarrierFlags::StorageBuffer);
		if (hasMaterials)
		{
			Dispatch(cmd, Place, (m_Width + 31) / 32, (m_Height + 31) / 32);
			cmd.ResourceBarrier(BarrierFlags::StorageBuffer);
			Dispatch(cmd, Trace, (m_Updates + 63) / 64);
			cmd.ResourceBarrier(BarrierFlags::StorageBuffer);
		}
		Dispatch(cmd, hasMaterials ? Resolve : ClearOutput, (m_Width + 7) / 8, (m_Height + 7) / 8);

		m_UpdateOffset = (m_UpdateOffset + m_Updates) % Capacity;
		m_Reset = !hasMaterials;
	}

private:
	enum Stage : uint32_t { Clear, Place, Trace, Resolve, ClearOutput };
	static void Dispatch(RHICommandBuffer& cmd, Stage stage, uint32_t x, uint32_t y = 1)
	{
		const glm::uvec4 constants(stage, 0, 0, 0);
		cmd.PushConstants(&constants, sizeof(constants));
		cmd.Dispatch(x, y, 1);
	}

	struct alignas(16) FrameData
	{
		glm::mat4 invViewProj;
		glm::uvec4 frame;
		glm::uvec4 config;
		glm::vec4 environment;
		glm::uvec4 relight;
	};
	static_assert(sizeof(FrameData) == 128, "Must match SurfelGI.shader");
	static constexpr uint32_t Capacity = 32768;
	static constexpr uint32_t CacheBytes = Capacity * 64;
	static constexpr uint32_t CandidateBytes = Capacity * sizeof(uint32_t);

	Ref<RGFrameData> m_FrameData;
	Ref<RHIPipeline> m_Pipeline;
	Ref<RHIDescriptorSet> m_Set;
	Ref<RHIBuffer> m_FrameUBO, m_Cache, m_Candidates;
	Ref<RHITextureCube> m_EmptySky, m_Sky;
	PathTraceBaseColorCache m_BaseColors;
	RGTextureHandle m_Normal, m_Depth, m_Output;
	const PathTraceScene* m_LastScene = nullptr;
	uint64_t m_LastGeometryRevision = 0, m_LastLightingRevision = 0;
	uint32_t m_Width = 1, m_Height = 1, m_FrameNumber = 0, m_UpdateOffset = 0, m_Updates = 8192;
	uint32_t m_LightingEpoch = 0, m_RelightFrame = 0;
	float m_SkyIntensity = 0.0f;
	bool m_Reset = true, m_Relight = false, m_InitializationAttempted = false;
};

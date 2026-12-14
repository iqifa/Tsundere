#pragma once

#include "Pipeline/Passes/PassCommon.h"
#include "Pipeline/PathTracing/PathTraceBaseColorCache.h"

class SurfelGIPass final : public RenderGraphPass
{
public:
	static constexpr uint32_t DefaultRayBudget = 32768;
	explicit SurfelGIPass(Ref<RGFrameData> frameData) : m_FrameData(std::move(frameData)) {}

	const char* GetName() const override { return "SurfelGI"; }
	void SetViewportSize(uint32_t width, uint32_t height) override { m_Width = width; m_Height = height; }
	void SetRayBudget(uint32_t count) { m_RayBudget = glm::clamp(count, 2048u, 131072u); }
	void SetSky(Ref<RHITextureCube> sky, float intensity)
	{
		m_SkyChanged |= m_Sky != sky || m_SkyIntensity != intensity;
		m_Sky = std::move(sky);
		m_SkyIntensity = intensity;
	}
	void Reset() { m_Reset = true; }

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
		m_Pool = AllocateStorage(PoolBytes);
		m_Grid = AllocateStorage(GridBytes);
		m_Work = AllocateStorage(WorkBytes);
		m_DepthMoments = AllocateStorage(MomentBytes);
		TextureCubeDesc skyDesc;
		skyDesc.size = 1;
		skyDesc.format = Format::RGBA8_UNORM;
		skyDesc.mipLevels = 1;
		skyDesc.usage = TextureUsage::Sampled;
		m_EmptySky = RHITextureCube::Create(skyDesc);
		m_Set = RHIDescriptorSet::Create();
		if (!m_FrameUBO || !m_Pool || !m_Grid || !m_Work || !m_DepthMoments || !m_EmptySky || !m_Set)
			return false;
		m_Set->BindUniformBuffer(0, m_FrameUBO);
		m_Set->BindStorageTexture(1, nullptr, ImageAccess::WriteOnly, 1);
		m_Set->BindStorageBuffer(2, nullptr);
		m_Set->BindStorageBuffer(3, nullptr);
		m_Set->BindCubeMap(4, m_EmptySky, 4);
		m_Set->BindStorageBuffer(5, nullptr);
		m_Set->BindStorageBuffer(6, m_Pool);
		m_Set->BindStorageBuffer(7, m_Grid);
		m_Set->BindStorageBuffer(8, m_Work);
		m_Set->BindStorageBuffer(9, nullptr);
		m_Set->BindTexture(10, nullptr, 10);
		m_Set->BindStorageBuffer(11, nullptr);
		m_Set->BindStorageBuffer(12, nullptr);
		m_Set->BindAccelerationStructure(13, nullptr);
		m_Set->BindTexture(14, nullptr, 14);
		m_Set->BindStorageBuffer(15, m_DepthMoments);
		m_Set->BindStorageBuffer(16, nullptr);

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
		m_Output = {};
		m_Normal = builder.ReadTexture("Gbuffer.Normal");
		m_Depth = builder.ReadTexture("Gbuffer.Depth");
		if (!Prepare() || m_Normal.id == InvalidResourceId || m_Depth.id == InvalidResourceId)
			return;

		m_Tiles = {(m_Width + 15u) / 16u, (m_Height + 15u) / 16u};
		const uint32_t tileBytes = m_Tiles.x * m_Tiles.y * sizeof(uint32_t);
		if (!m_Candidates || m_TileBytes != tileBytes)
		{
			m_Candidates = AllocateStorage(tileBytes);
			m_TileBytes = tileBytes;
		}
		if (!m_Candidates)
			return;
		ImportStorage(builder, m_Pool, PoolBytes, "Pool");
		ImportStorage(builder, m_Grid, GridBytes, "Grid");
		ImportStorage(builder, m_Work, WorkBytes, "Work");
		ImportStorage(builder, m_DepthMoments, MomentBytes, "DepthMoments");
		ImportStorage(builder, m_Candidates, tileBytes, "Candidates");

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
		if (!m_Pipeline || m_Output.id == InvalidResourceId || !HasScene(scene))
			return;
		auto* output = context.GetTexture(m_Output);
		if (!output)
			return;
		auto& cmd = context.GetCmd();
		const bool hasMaterials = m_BaseColors.Prepare(cmd, *scene);
		if (m_LastScene != scene.get() || m_LastGeometryRevision != scene->GetGeometryRevision())
			Reset();
		if (m_Reset)
			m_LastLightingEdit = 0u;
		else if (m_SkyChanged || m_LastLightingRevision != scene->GetLightingRevision())
			m_LastLightingEdit = m_FrameNumber + 1u;
		m_SkyChanged = false;
		m_LastScene = scene.get();
		m_LastGeometryRevision = scene->GetGeometryRevision();
		m_LastLightingRevision = scene->GetLightingRevision();

		const auto& camera = m_FrameData->Camera;
		const auto& projection = camera.JitteredProjection;
		FrameData ubo{};
		ubo.invViewProj = glm::inverse(camera.JitteredViewProj);
		ubo.view = camera.View;
		// A known edit accelerates the estimator without invalidating coverage.
		const bool relighting = m_LastLightingEdit != 0u && m_FrameNumber + 1u - m_LastLightingEdit < 12u;
		ubo.projection = {2.0f / (m_Height * glm::abs(projection[1][1])),
			projection[3][3] == 0.0f ? 1.0f : 0.0f, relighting ? 0.45f : 0.0f,
			m_Sky ? m_SkyIntensity : 0.0f};
		ubo.config = {scene->GetLightCount(), m_Width, m_Height, m_RayBudget};
		ubo.frame = {++m_FrameNumber, m_Reset ? 1u : 0u, m_Tiles.x, m_Tiles.y};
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
		m_Set->BindStorageBuffer(6, m_Pool);
		m_Set->BindStorageBuffer(7, m_Grid);
		m_Set->BindStorageBuffer(8, m_Work);
		m_Set->BindStorageBuffer(9, geometry.GetInstanceBuffer());
		m_Set->BindTexture(10, context.GetTexture(m_Normal), 10);
		m_Set->BindStorageBuffer(11, geometry.GetTriangleBuffer());
		m_Set->BindStorageBuffer(12, geometry.GetTriangleAttribBuffer());
		m_Set->BindAccelerationStructure(13, scene->GetRayTracingScene());
		m_Set->BindTexture(14, context.GetTexture(m_Depth), 14);
		m_Set->BindStorageBuffer(15, m_DepthMoments);
		m_Set->BindStorageBuffer(16, m_Candidates);
		m_Set->Apply(0);
		cmd.BindPipeline(m_Pipeline);
		cmd.BindDescriptorSet(m_Set, 0);

		if (hasMaterials)
		{
			cmd.ResourceBarrier(BarrierFlags::StorageBuffer);
			Dispatch(cmd, ClearGrid, GridCapacity / 64);
			Dispatch(cmd, RebuildGrid, Capacity / 64);
			Dispatch(cmd, FindGaps, m_Tiles.x, m_Tiles.y);
			Dispatch(cmd, Spawn, (m_Tiles.x * m_Tiles.y + 63) / 64);
			Dispatch(cmd, RequestRays, Capacity / 64);
			Dispatch(cmd, Trace, Capacity / 64);
		}
		Dispatch(cmd, hasMaterials ? Resolve : ClearOutput, (m_Width + 7) / 8, (m_Height + 7) / 8, false);
		m_Reset = !hasMaterials;
	}

private:
	enum Stage : uint32_t { ClearGrid, RebuildGrid, FindGaps, Spawn, RequestRays, Trace, Resolve, ClearOutput };

	static void Dispatch(RHICommandBuffer& cmd, Stage stage, uint32_t x, uint32_t y = 1, bool barrier = true)
	{
		const glm::uvec4 constants(stage, 0, 0, 0);
		cmd.PushConstants(&constants, sizeof(constants));
		cmd.Dispatch(x, y, 1);
		if (barrier)
			cmd.ResourceBarrier(BarrierFlags::StorageBuffer);
	}

	static Ref<RHIBuffer> AllocateStorage(uint32_t bytes)
	{
		return RHIBuffer::Create({bytes, BufferUsage::Storage, false, nullptr});
	}

	static void ImportStorage(RenderGraphBuilder& builder, const Ref<RHIBuffer>& buffer, uint32_t bytes, const char* name)
	{
		builder.WriteBuffer(builder.ImportBuffer(buffer.get(), {bytes, BufferUsage::Storage}, name));
	}

	struct alignas(16) FrameData
	{
		glm::mat4 invViewProj, view;
		glm::vec4 projection;
		glm::uvec4 config, frame;
	};
	static_assert(sizeof(FrameData) == 176, "Must match SurfelGI.shader");
	// The storage layouts match the shader's std430 declarations.
	static constexpr uint32_t Capacity = 32768;
	static constexpr uint32_t GridCapacity = 131072;
	static constexpr uint32_t PoolBytes = Capacity * 96;
	static constexpr uint32_t GridBytes = (GridCapacity + Capacity * 8) * sizeof(uint32_t);
	static constexpr uint32_t WorkBytes = (4 + Capacity * 4) * sizeof(uint32_t);
	static constexpr uint32_t MomentBytes = Capacity * 32 * sizeof(glm::vec2);

	Ref<RGFrameData> m_FrameData;
	Ref<RHIPipeline> m_Pipeline;
	Ref<RHIDescriptorSet> m_Set;
	Ref<RHIBuffer> m_FrameUBO, m_Pool, m_Grid, m_Work, m_DepthMoments, m_Candidates;
	Ref<RHITextureCube> m_EmptySky, m_Sky;
	PathTraceBaseColorCache m_BaseColors;
	RGTextureHandle m_Normal, m_Depth, m_Output;
	const PathTraceScene* m_LastScene = nullptr;
	uint64_t m_LastGeometryRevision = 0, m_LastLightingRevision = 0;
	uint32_t m_LastLightingEdit = 0;
	glm::uvec2 m_Tiles{};
	uint32_t m_Width = 1, m_Height = 1, m_TileBytes = 0, m_FrameNumber = 0, m_RayBudget = DefaultRayBudget;
	float m_SkyIntensity = 0.0f;
	bool m_Reset = true, m_SkyChanged = false, m_InitializationAttempted = false;
};

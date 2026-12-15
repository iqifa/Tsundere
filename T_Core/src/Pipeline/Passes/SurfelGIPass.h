#pragma once

#include <array>
#include <map>
#include <vector>

#include "Pipeline/Passes/PassCommon.h"
#include "Platform/RHI/RHIContext.h"
#ifdef Vulkan_For_Render
#include "Platform/RHI/RHIVulkanContext.h"
#endif
#include "Pipeline/PathTracing/PathTraceBaseColorCache.h"

class SurfelGIPass final : public RenderGraphPass
{
public:
	static constexpr uint32_t DefaultRayBudget = 32768;
	explicit SurfelGIPass(Ref<RGFrameData> frameData) : m_FrameData(std::move(frameData)) {}

	const char* GetName() const override { return "SurfelGI"; }
	void SetViewportSize(uint32_t width, uint32_t height) override
	{
		m_Reset |= m_Width != width || m_Height != height;
		m_Width = width;
		m_Height = height;
	}
	void SetRayBudget(uint32_t count) { m_RayBudget = glm::clamp(count, 2048u, MaxRayBudget); }
	void SetSky(Ref<RHITextureCube> sky, float intensity)
	{
		m_SkyChanged |= m_Sky != sky || m_SkyIntensity != intensity;
		m_Sky = std::move(sky);
		m_SkyIntensity = intensity;
	}
	void Reset() { m_Reset = true; }
	void SetShowSurfels(bool enabled) { m_ShowSurfels = enabled; }
	void SetVisualStride(uint32_t stride) { m_VisualStride = glm::clamp(stride, 1u, 32u); }

	inline static constexpr std::array<const char*, 5> GpuStageNames =
		{"grid/spawn", "request/binning", "trace/integrate", "resolve", "upsample"};

	void EnableStageTimers()
	{
		for (auto& timer : m_StageTimers)
			if (!timer)
				timer = RHIGpuTimer::Create();
	}

	double FreshStageMilliseconds(size_t stage) const
	{
		const auto& timer = m_StageTimers[stage];
		return timer && timer->HasNewResult() ? timer->GetMilliseconds() : -1.0;
	}

	static bool HasScene(const Ref<PathTraceScene>& scene)
	{
		return scene && scene->IsReady() && scene->GetRayTracingScene() &&
			scene->GetRayTracingScene()->IsValid();
	}

	bool Prepare()
	{
		if (m_Pipeline)
			return m_TracePipeline && m_ScreenPipeline;
		if (m_InitializationAttempted)
			return false;
		m_InitializationAttempted = true;
#ifdef Vulkan_For_Render
		const auto* vkContext = dynamic_cast<const RHIVulkanContext*>(RHIContext::Get().get());
		if (!vkContext)
			return false;
		VkPhysicalDeviceFeatures features{};
		vkGetPhysicalDeviceFeatures(vkContext->GetPhysicalDevice(), &features);
		VkFormatProperties rg16{};
		vkGetPhysicalDeviceFormatProperties(vkContext->GetPhysicalDevice(), VK_FORMAT_R16G16_SFLOAT, &rg16);
		constexpr VkFormatFeatureFlags required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
		m_CompactDepthAtlas = features.shaderStorageImageExtendedFormats && (rg16.optimalTilingFeatures & required) == required;
#endif

		m_FrameUBO = RHIBuffer::Create({ sizeof(FrameData), BufferUsage::Uniform, true, nullptr });
		m_Pool = AllocateStorage(PoolBytes);
		m_Grid = AllocateStorage(GridBytes);
		m_GridBuild = AllocateStorage(GridBuildBytes);
		m_Indirect = AllocateStorage(3 * sizeof(glm::uvec4));
		m_CellMeans = AllocateStorage(GridCells * sizeof(glm::uvec2));
		m_Work = AllocateStorage(WorkBytes);
		m_DepthScale = AllocateStorage(Capacity * sizeof(float));
		Texture2DDesc depthDesc;
		depthDesc.width = AtlasWidth;
		depthDesc.height = AtlasHeight;
		depthDesc.format = DepthFormat();
		depthDesc.usage = TextureUsage::Storage | TextureUsage::Sampled;
		m_DepthAtlas = RHITexture2D::Create(depthDesc);
		m_Rays = AllocateStorage(RayBytes);
		m_Guide = AllocateStorage(GuideBytes);
		m_Anchors = AllocateStorage(AnchorBytes);
		m_InstanceRemap = RHIBuffer::Create({ sizeof(uint32_t), BufferUsage::Storage, true, nullptr });
		m_Bins = AllocateStorage(BinBytes);
		m_RayBatches = AllocateStorage(BatchBytes);
		TextureCubeDesc skyDesc;
		skyDesc.size = 1;
		skyDesc.format = Format::RGBA8_UNORM;
		skyDesc.mipLevels = 1;
		skyDesc.usage = TextureUsage::Sampled;
		m_EmptySky = RHITextureCube::Create(skyDesc);
		m_Set = RHIDescriptorSet::Create();
		if (!m_FrameUBO || !m_Pool || !m_Grid || !m_GridBuild || !m_Indirect || !m_CellMeans || !m_Work || !m_DepthAtlas || !m_DepthScale || !m_Rays || !m_Guide || !m_Anchors || !m_InstanceRemap || !m_Bins || !m_RayBatches || !m_EmptySky || !m_Set)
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
		m_Set->BindStorageTexture(15, m_DepthAtlas.get(), ImageAccess::ReadWrite, 15);
		m_Set->BindTexture(26, m_DepthAtlas.get(), 26);
		m_Set->BindStorageBuffer(28, m_DepthScale);
		m_Set->BindStorageBuffer(29, m_Guide);
		m_Set->BindStorageBuffer(30, m_Anchors);
		m_Set->BindStorageBuffer(31, m_InstanceRemap);
		m_Set->BindStorageBuffer(16, nullptr);
		m_Set->BindStorageBuffer(17, m_Rays);
		m_Set->BindStorageBuffer(18, m_Bins);
		m_Set->BindStorageTexture(19, nullptr, ImageAccess::ReadWrite, 19);
		m_Set->BindStorageBuffer(20, m_RayBatches);
		m_Set->BindStorageTexture(21, nullptr, ImageAccess::ReadWrite, 21);
		m_Set->BindStorageTexture(22, nullptr, ImageAccess::WriteOnly, 22);
		m_Set->BindStorageBuffer(23, m_GridBuild);
		m_Set->BindStorageBuffer(24, m_Indirect);
		m_Set->BindStorageBuffer(25, m_CellMeans);

		m_Pipeline = CreatePipeline(m_CompactDepthAtlas ? "res/shaders/SurfelGI.shader" : "res/shaders/SurfelGICompat.shader");
		m_TracePipeline = CreatePipeline(m_CompactDepthAtlas ? "res/shaders/SurfelGITrace.shader" : "res/shaders/SurfelGITraceCompat.shader");
		m_ScreenPipeline = CreatePipeline("res/shaders/SurfelGIScreen.shader");
		return m_Pipeline && m_TracePipeline && m_ScreenPipeline;
	}

	void Setup(RenderGraphBuilder& builder) override
	{
		m_Output = {};
		m_LowOutput = {};
		m_SurfaceData = {};
		m_SurfelView = {};
		m_Normal = builder.ReadTexture("Gbuffer.Normal");
		m_Depth = builder.ReadTexture("Gbuffer.Depth");
		if (!Prepare() || m_Normal.id == InvalidResourceId || m_Depth.id == InvalidResourceId)
			return;

		m_Tiles = {(m_Width + 15u) / 16u, (m_Height + 15u) / 16u};
		const uint32_t tileBytes = m_Tiles.x * m_Tiles.y * sizeof(glm::vec4) * 2;
		if (!m_Candidates || m_TileBytes != tileBytes)
		{
			m_Candidates = AllocateStorage(tileBytes);
			m_TileBytes = tileBytes;
			Reset();
		}
		if (!m_Candidates)
			return;
		ImportStorage(builder, m_Pool, PoolBytes, "Pool");
		ImportStorage(builder, m_Grid, GridBytes, "Grid");
		ImportStorage(builder, m_GridBuild, GridBuildBytes, "GridBuild");
		ImportStorage(builder, m_Indirect, 3 * sizeof(glm::uvec4), "Indirect");
		ImportStorage(builder, m_CellMeans, GridCells * sizeof(glm::uvec2), "CellMeans");
		ImportStorage(builder, m_Work, WorkBytes, "Work");
		ImportStorage(builder, m_DepthScale, Capacity * sizeof(float), "DepthScale");
		RDGTextureDesc atlasDesc;
		atlasDesc.width = AtlasWidth;
		atlasDesc.height = AtlasHeight;
		atlasDesc.format = DepthFormat();
		atlasDesc.usage = TextureUsage::Storage | TextureUsage::Sampled;
		builder.WriteTexture(builder.ImportTexture(m_DepthAtlas.get(), atlasDesc, "DepthAtlas"));
		ImportStorage(builder, m_Rays, RayBytes, "Rays");
		ImportStorage(builder, m_Guide, GuideBytes, "Guide");
		ImportStorage(builder, m_Anchors, AnchorBytes, "Anchors");
		ImportStorage(builder, m_Bins, BinBytes, "Bins");
		ImportStorage(builder, m_RayBatches, BatchBytes, "RayBatches");
		ImportStorage(builder, m_Candidates, tileBytes, "Candidates");

		RDGTextureDesc desc;
		desc.width = m_Width;
		desc.height = m_Height;
		desc.format = Format::RGBA16F;
		desc.usage = TextureUsage::Storage | TextureUsage::Sampled | TextureUsage::TransferSrc;
		m_Output = builder.CreateTexture("Irradiance", desc);
		builder.WriteTexture(m_Output);
		builder.Export(m_Output);

		if (m_ShowSurfels)
		{
			m_SurfelView = builder.CreateTexture("Disks", desc);
			builder.WriteTexture(m_SurfelView);
			builder.Export(m_SurfelView);
		}
		desc.format = Format::RGBA32F;
		desc.usage = TextureUsage::Storage;
		m_SurfaceData = builder.CreateTexture("SurfaceData", desc);
		builder.WriteTexture(m_SurfaceData);
		desc.format = Format::RGBA16F;
		desc.width = (m_Width + 1) / 2;
		desc.height = (m_Height + 1) / 2;
		desc.usage = TextureUsage::Storage;
		m_LowOutput = builder.CreateTexture("LowIrradiance", desc);
		builder.WriteTexture(m_LowOutput);
	}

	void Execute(RenderGraphContext& context) override
	{
		const auto& scene = m_FrameData->HardwareScene;
		if (!m_Pipeline || !m_TracePipeline || !m_ScreenPipeline || m_Output.id == InvalidResourceId || !HasScene(scene))
			return;
		auto* output = context.GetTexture(m_Output);
		auto* lowOutput = context.GetTexture(m_LowOutput);
		auto* surfaceData = context.GetTexture(m_SurfaceData);
		auto* disks = m_SurfelView.id != InvalidResourceId ? context.GetTexture(m_SurfelView) : nullptr;
		if (!output || !lowOutput || !surfaceData)
			return;
		auto& cmd = context.GetCmd();
		const bool hasMaterials = m_BaseColors.Prepare(cmd, *scene);
		const bool sceneChanged = m_LastScene != scene.get();
		const bool geometryChanged = sceneChanged || m_LastGeometryRevision != scene->GetGeometryRevision();
		const auto& geometry = scene->GetGeometry();
		glm::uvec4 geometryFrame(0u, 0u, geometry.GetInstanceCount(), 0u);
		if (sceneChanged)
		{
			Reset();
			m_InstanceKeys.clear();
		}
		if (geometryChanged && !UpdateInstanceRemap(geometry, geometryFrame))
			return;
		if (m_Reset)
			m_LastLightingEdit = 0u;
		else if (geometryChanged || m_SkyChanged || m_LastLightingRevision != scene->GetLightingRevision())
			m_LastLightingEdit = m_FrameNumber + 1u;
		m_SkyChanged = false;
		m_LastScene = scene.get();
		m_LastGeometryRevision = scene->GetGeometryRevision();
		m_LastLightingRevision = scene->GetLightingRevision();

		const auto& camera = m_FrameData->Camera;
		const auto& projection = camera.JitteredProjection;
		FrameData ubo{};
		ubo.invViewProj = glm::inverse(camera.JitteredViewProj);
		ubo.viewProj = camera.JitteredViewProj;
		ubo.view = camera.View;
		ubo.camera = glm::inverse(camera.View)[3];
		ubo.gridOrigin = glm::vec4(glm::round(glm::vec3(ubo.camera) / 0.16f) * 0.16f, 0);
		// A known edit accelerates the estimator without invalidating coverage.
		const bool relighting = m_LastLightingEdit != 0u && m_FrameNumber + 1u - m_LastLightingEdit < 12u;
		ubo.projection = {2.0f / (m_Height * glm::abs(projection[1][1])),
			projection[3][3] == 0.0f ? 1.0f : 0.0f, relighting ? 0.45f : 0.0f,
			m_Sky ? m_SkyIntensity : 0.0f};
		ubo.config = {scene->GetLightCount(), m_Width, m_Height, m_RayBudget};
		ubo.geometry = geometryFrame;
		ubo.frame = {++m_FrameNumber, m_Reset ? 1u : 0u, m_Tiles.x, m_Tiles.y};
		m_FrameUBO->Upload(&ubo, sizeof(ubo));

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
		m_Set->BindStorageTexture(15, m_DepthAtlas.get(), ImageAccess::ReadWrite, 15);
		m_Set->BindTexture(26, m_DepthAtlas.get(), 26);
		m_Set->BindStorageBuffer(28, m_DepthScale);
		m_Set->BindStorageBuffer(29, m_Guide);
		m_Set->BindStorageBuffer(30, m_Anchors);
		m_Set->BindStorageBuffer(31, m_InstanceRemap);
		m_Set->BindStorageBuffer(16, m_Candidates);
		m_Set->BindStorageBuffer(17, m_Rays);
		m_Set->BindStorageBuffer(18, m_Bins);
		m_Set->BindStorageTexture(19, lowOutput, ImageAccess::ReadWrite, 19);
		m_Set->BindStorageBuffer(20, m_RayBatches);
		m_Set->BindStorageTexture(21, surfaceData, ImageAccess::ReadWrite, 21);
		m_Set->BindStorageTexture(22, disks ? disks : output, ImageAccess::WriteOnly, 22);
		m_Set->BindStorageBuffer(23, m_GridBuild);
		m_Set->BindStorageBuffer(24, m_Indirect);
		m_Set->BindStorageBuffer(25, m_CellMeans);
		m_Set->Apply(0);


		if (hasMaterials)
		{
			cmd.ResourceBarrier(BarrierFlags::StorageBuffer);
			BeginTiming(0, cmd);
			Bind(cmd, m_Pipeline);
			Dispatch(cmd, Clear, (GridCells + 63) / 64);
			Bind(cmd, m_ScreenPipeline);
			Dispatch(cmd, Reconstruct, (m_Width + 7) / 8, (m_Height + 7) / 8);
			Bind(cmd, m_Pipeline);
			Dispatch(cmd, RebuildGrid, Capacity / 64);
			Bind(cmd, m_TracePipeline);
			Dispatch(cmd, Spawn, (m_Tiles.x * m_Tiles.y + 63) / 64);
			Bind(cmd, m_Pipeline);
			Dispatch(cmd, PrepareGrid, 1);
			cmd.ResourceBarrier(BarrierFlags::IndirectCommand);
			DispatchIndirect(cmd, ScanGridCells, 0);
			DispatchIndirect(cmd, ScanGridBlocks, sizeof(glm::uvec4));
			Dispatch(cmd, ScanGridSuperblocks, 1);
			DispatchIndirect(cmd, FinalizeGrid, 0);
			Dispatch(cmd, ScatterGrid, Capacity / 64);
			Dispatch(cmd, MarkRetired, Capacity / 64);
			EndTiming(0, cmd);
			BeginTiming(1, cmd);
			Dispatch(cmd, RequestRays, Capacity / 64);
			Dispatch(cmd, AllocateRays, Capacity / 64);
			Dispatch(cmd, PrepareRays, 1);
			cmd.ResourceBarrier(BarrierFlags::IndirectCommand);
			DispatchIndirect(cmd, CountBins, 2 * sizeof(glm::uvec4));
			Dispatch(cmd, ScanBins, BinCount / 64);
			Dispatch(cmd, ScanBinBlocks, 1);
			DispatchIndirect(cmd, ScatterRays, 2 * sizeof(glm::uvec4));
			EndTiming(1, cmd);
			BeginTiming(2, cmd);
			Bind(cmd, m_TracePipeline);
			DispatchIndirect(cmd, TraceSortedRays, 2 * sizeof(glm::uvec4));
			Bind(cmd, m_Pipeline);
			Dispatch(cmd, TrainGuide, Capacity / 64);
			Dispatch(cmd, Integrate, Capacity / 64);
			Dispatch(cmd, FilterAndAccumulate, Capacity / 64);
			EndTiming(2, cmd);
			BeginTiming(3, cmd);
			Bind(cmd, m_ScreenPipeline);
			DispatchIndirect(cmd, CellMeans, 0);
			Dispatch(cmd, Resolve, (m_Width + 15) / 16, (m_Height + 15) / 16);
			EndTiming(3, cmd);
			BeginTiming(4, cmd);
		}
		else
			Bind(cmd, m_ScreenPipeline);
		Dispatch(cmd, hasMaterials ? Upsample : ClearOutput, (m_Width + 7) / 8, (m_Height + 7) / 8, false);
		if (hasMaterials)
			EndTiming(4, cmd);
		if (disks)
			Dispatch(cmd, hasMaterials ? Visualize : ClearVisualization, (m_Width + 7) / 8, (m_Height + 7) / 8, false, m_VisualStride);
		m_Reset = !hasMaterials;
	}

private:
	Format DepthFormat() const { return m_CompactDepthAtlas ? Format::RG16F : Format::RGBA16F; }

	Ref<RHIPipeline> CreatePipeline(const char* shaderPath)
	{
		auto shader = RHIShader::CreateCompute(shaderPath);
		if (!shader)
			return {};
		PipelineDesc desc;
		desc.isCompute = true;
		desc.shader = shader;
		desc.pushConstantSize = sizeof(glm::uvec4);
		desc.descriptorSets = {m_Set};
		return RHIPipeline::Create(desc);
	}

	void Bind(RHICommandBuffer& cmd, const Ref<RHIPipeline>& pipeline)
	{
		cmd.BindPipeline(pipeline);
		cmd.BindDescriptorSet(m_Set, 0);
	}

	// The TLAS instance index can change after inserts, deletes or reordering.
	// Match by the entity generation and BLAS identity, accepting same-topology refits.
	using InstanceKey = std::pair<uint32_t, uint64_t>;

	bool UpdateInstanceRemap(const BVHBuilder& geometry, glm::uvec4& frame)
	{
		const auto& data = geometry.GetData();
		const auto& keys = geometry.GetBLASKeys();
		const auto& hints = geometry.GetBLASHints();
		std::map<uint32_t, size_t> blasByOffset;
		for (size_t i = 0; i < data.blas.size(); ++i)
			if (i < keys.size() && data.blas[i].triangleCount != 0)
				blasByOffset.emplace(data.blas[i].triangleOffset, i);

		std::map<InstanceKey, uint32_t> newIndices;
		std::vector<InstanceKey> newKeys;
		const uint32_t count = geometry.GetInstanceCount();
		newKeys.reserve(count);
		for (uint32_t i = 0; i < count; ++i)
		{
			const auto& instance = data.instances[i];
			auto slot = blasByOffset.find(instance.triangleOffset);
			InstanceKey key{instance.entityID, slot != blasByOffset.end() ? keys[slot->second] : 0u};
			newKeys.push_back(key);
			if (key.second == 0u)
				continue;
			newIndices.emplace(key, i);
			if (slot->second < hints.size() && hints[slot->second].refitFrom != 0)
				newIndices.emplace(InstanceKey{key.first, hints[slot->second].refitFrom}, i);
		}
		std::vector<uint32_t> remap(m_InstanceKeys.size(), UINT32_MAX);
		for (size_t i = 0; i < remap.size(); ++i)
		{
			const auto found = newIndices.find(m_InstanceKeys[i]);
			if (found != newIndices.end())
				remap[i] = found->second;
		}
		const uint32_t size = static_cast<uint32_t>(remap.size()) * sizeof(uint32_t);
		if (size > m_InstanceRemap->GetSize())
		{
			auto replacement = RHIBuffer::Create({size, BufferUsage::Storage, true, nullptr});
			if (!replacement)
				return false;
			m_InstanceRemap = std::move(replacement);
		}
		if (size != 0)
			m_InstanceRemap->Upload(remap.data(), size);
		frame = glm::uvec4(1u, static_cast<uint32_t>(remap.size()), count, 0u);
		m_InstanceKeys = std::move(newKeys);
		return true;
	}

	void BeginTiming(size_t stage, RHICommandBuffer& cmd)
	{
		if (m_StageTimers[stage])
			m_StageTimers[stage]->Begin(cmd);
	}

	void EndTiming(size_t stage, RHICommandBuffer& cmd)
	{
		if (m_StageTimers[stage])
			m_StageTimers[stage]->End(cmd);
	}

	enum Stage : uint32_t
	{
		Clear = 0, RebuildGrid = 1, Spawn = 3, RequestRays = 4, AllocateRays = 5,
		CountBins = 6, ScanBins = 7, ScanBinBlocks = 8, ScatterRays = 9, TraceSortedRays = 10,
		Integrate = 11, Resolve = 12, ClearOutput = 13, MarkRetired = 14, Upsample = 16,
		FilterAndAccumulate = 17, Reconstruct = 18, Visualize = 19, ClearVisualization = 20,
		PrepareGrid = 21, ScanGridCells = 22, ScanGridBlocks = 23, ScanGridSuperblocks = 24,
		FinalizeGrid = 25, ScatterGrid = 26, CellMeans = 27, TrainGuide = 28, PrepareRays = 29
	};

	static void Dispatch(RHICommandBuffer& cmd, Stage stage, uint32_t x, uint32_t y = 1, bool barrier = true, uint32_t parameter = 0)
	{
		const glm::uvec4 constants(stage, parameter, 0, 0);
		cmd.PushConstants(&constants, sizeof(constants));
		cmd.Dispatch(x, y, 1);
		if (barrier)
			cmd.ResourceBarrier(BarrierFlags::StorageBuffer);
	}

	void DispatchIndirect(RHICommandBuffer& cmd, Stage stage, uint32_t offset)
	{
		const glm::uvec4 constants(stage, 0, 0, 0);
		cmd.PushConstants(&constants, sizeof(constants));
		cmd.DispatchIndirect(m_Indirect, offset);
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
		glm::mat4 invViewProj, viewProj, view;
		glm::vec4 camera, gridOrigin, projection;
		glm::uvec4 config, geometry, frame;
	};
	static_assert(sizeof(FrameData) == 288, "Must match SurfelGI.shader");
	// The storage layouts match the shader's std430 declarations.
	static constexpr uint32_t Capacity = 32768;
	static constexpr uint32_t GridSide = 32;
	static constexpr uint32_t GridSlices = 192;
	static constexpr uint32_t GridCells = GridSide * GridSide * (GridSide + 6 * GridSlices);
	static constexpr uint32_t GridLinks = 64;
	static constexpr uint32_t BinCount = 65536;
	static constexpr uint32_t MaxRayBudget = 131072;
	static constexpr uint32_t PoolBytes = Capacity * 96;
	static constexpr uint32_t GridBytes = (2 * GridCells + Capacity * GridLinks) * sizeof(uint32_t);
	static constexpr uint32_t GridBlocks = (GridCells + 63) / 64;
	static constexpr uint32_t GridBuildBytes = (GridCells + Capacity * (GridLinks + 1) +
		GridBlocks + (GridBlocks + 63) / 64) * sizeof(uint32_t);
	static constexpr uint32_t WorkBytes = (4 + Capacity * 5) * sizeof(uint32_t);
	static constexpr uint32_t AtlasWidth = 256 * 4, AtlasHeight = (Capacity / 256) * 4;
	static constexpr uint32_t BatchBytes = Capacity * sizeof(glm::vec4) * 2;
	static constexpr uint32_t RayBytes = MaxRayBudget * 64;
	static constexpr uint32_t AnchorBytes = Capacity * 16;
	static constexpr uint32_t GuideBytes = Capacity * (2 * 36 + 1) * sizeof(uint32_t);
	static constexpr uint32_t BinBytes = (2 * BinCount + BinCount / 64) * sizeof(uint32_t);

	std::array<Ref<RHIGpuTimer>, GpuStageNames.size()> m_StageTimers{};
	Ref<RGFrameData> m_FrameData;
	Ref<RHIPipeline> m_Pipeline, m_TracePipeline, m_ScreenPipeline;
	Ref<RHIDescriptorSet> m_Set;
	Ref<RHIBuffer> m_FrameUBO, m_Pool, m_Grid, m_GridBuild, m_Indirect, m_CellMeans, m_Work, m_DepthScale, m_Candidates, m_Rays, m_Bins, m_RayBatches, m_Guide, m_Anchors, m_InstanceRemap;
	Ref<RHITexture2D> m_DepthAtlas;
	Ref<RHITextureCube> m_EmptySky, m_Sky;
	PathTraceBaseColorCache m_BaseColors;
	RGTextureHandle m_Normal, m_Depth, m_Output, m_LowOutput, m_SurfaceData, m_SurfelView;
	std::vector<InstanceKey> m_InstanceKeys;
	const PathTraceScene* m_LastScene = nullptr;
	uint64_t m_LastGeometryRevision = 0, m_LastLightingRevision = 0;
	uint32_t m_LastLightingEdit = 0;
	glm::uvec2 m_Tiles{};
	uint32_t m_Width = 1, m_Height = 1, m_TileBytes = 0, m_FrameNumber = 0, m_RayBudget = DefaultRayBudget;
	float m_SkyIntensity = 0.0f;
	uint32_t m_VisualStride = 8;
	bool m_ShowSurfels = false, m_CompactDepthAtlas = true;
	bool m_Reset = true, m_SkyChanged = false, m_InitializationAttempted = false;
};

#pragma once

#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <vector>

#include "Pipeline/Passes/PassCommon.h"
#include "Pipeline/Passes/SurfelLightTree.h"
#include "Platform/RHI/RHIContext.h"
#ifdef Vulkan_For_Render
#include "Platform/RHI/RHIVulkanContext.h"
#endif
#include "Pipeline/PathTracing/PathTraceBaseColorCache.h"

class SurfelGIPass final : public RenderGraphPass
{
public:
	static constexpr uint32_t Capacity = 32768;
	static constexpr uint32_t DefaultRayBudget = 32768;

	struct DiskSettings
	{
		float radiusPixels = 12.0f;
		float minWorldRadius = 0.0125f;
		int unusedFrames = 180;
		bool scaleWithResolution = true;

		float TargetRadius(uint32_t width, uint32_t height) const
		{
			const float area = float(width) * float(height);
			return scaleWithResolution ? radiusPixels * std::sqrt(glm::max(1.0f, area / (1600.0f * 900.0f))) : radiusPixels;
		}
	};

	// Matches the single uvec4 written by PrepareRays. Counts refer to disk identities,
	// so reusing a slot in one frame is both a removal and a creation.
	struct DiskStats
	{
		uint32_t created = 0, removed = 0, kept = 0, rejected = 0;
		uint32_t activeRays = 0, requestedRays = 0, rayBudget = 0, _pad = 0;
		uint32_t Live() const { return kept + created; }
	};
	static_assert(sizeof(DiskStats) == 32, "Must match SurfelGI disk statistics");

	void SetDiskSettings(DiskSettings settings)
	{
		settings.radiusPixels = glm::clamp(settings.radiusPixels, 4.0f, 48.0f);
		settings.minWorldRadius = glm::clamp(settings.minWorldRadius, 0.001f, 0.05f);
		settings.unusedFrames = glm::clamp(settings.unusedFrames, 30, 600);
		// Changing the footprint needs a fresh distribution, including off-screen disks.
		m_Reset |= settings.TargetRadius(m_Width, m_Height) != m_DiskSettings.TargetRadius(m_Width, m_Height)
			|| settings.minWorldRadius != m_DiskSettings.minWorldRadius;
		m_DiskSettings = settings;
	}

	DiskStats GetDiskStats() const { return m_Reset ? DiskStats{} : m_DiskStats; }
	uint32_t LiveDiskCount() const { return GetDiskStats().Live(); }

	explicit SurfelGIPass(Ref<RGFrameData> frameData) : m_FrameData(std::move(frameData)) {}

	const char* GetName() const override { return "SurfelGI"; }
	void SetViewportSize(uint32_t width, uint32_t height) override
	{
		m_Reset |= m_Width != width || m_Height != height;
		m_Width = width;
		m_Height = height;
	}
	void SetRayBudget(uint32_t count) { m_RayBudget = glm::clamp(count, 2048u, MaxRayBudget); }
	void SetRayGuiding(bool enabled) { m_RayGuiding = enabled; }
	// Zero selects the original eight-candidate, one-shadow-ray reservoir.
	void SetLightcutSize(uint32_t count) { m_LightcutSize = count ? glm::clamp(count, 2u, 8u) : 0u; }
	uint32_t ActiveLightcutSize() const { return m_ActiveLightcutSize; }
	uint64_t LightTreeBuildCount() const { return m_LightTreeBuilds; }
	void SetSky(Ref<RHITextureCube> sky, float intensity)
	{
		m_SkyChanged |= m_Sky != sky || m_SkyIntensity != intensity;
		m_Sky = std::move(sky);
		m_SkyIntensity = intensity;
	}
	void Reset() { m_Reset = true; }
	void SetMultiBounce(bool enabled)
	{
		m_Reset |= m_MultiBounce != enabled;
		m_MultiBounce = enabled;
	}
	enum class DebugView : uint32_t { Disks, Occupancy, Rays, Guiding, Noise };
	void SetShowSurfels(bool enabled) { m_ShowSurfels = enabled; }
	void SetDebugView(DebugView view) { m_DebugView = view; }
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
		VkPhysicalDeviceProperties properties{};
		vkGetPhysicalDeviceProperties(vkContext->GetPhysicalDevice(), &properties);
		m_MaxTreeBytes = properties.limits.maxStorageBufferRange;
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
		m_Indirect = AllocateStorage(IndirectBytes);
		m_DiskStatsReadback = RHIBuffer::Create({ sizeof(DiskStats), BufferUsage::Storage, true });
		m_CellMeans = AllocateStorage(GridCells * sizeof(glm::uvec2));
		m_Work = AllocateStorage(WorkBytes);
		m_DepthScale = AllocateStorage(Capacity * sizeof(float));
		Texture2DDesc depthDesc;
		depthDesc.width = AtlasWidth;
		depthDesc.height = AtlasHeight;
		depthDesc.format = DepthFormat();
		depthDesc.usage = TextureUsage::Storage | TextureUsage::Sampled;
		m_DepthAtlas = RHITexture2D::Create(depthDesc);
		// Four 8^3 clip levels. Each bank stores SH, MSME history and two
		// local visibility planes per probe. Row zero is the header.
		Texture2DDesc probes;
		probes.width = ProbesPerLevel;
		probes.height = ProbeAtlasRows;
		probes.format = Format::RGBA32F;
		probes.usage = TextureUsage::Storage | TextureUsage::Sampled;
		m_Probes = RHITexture2D::Create(probes);
		m_ProbeUsage = AllocateStorage(ProbeUsageBytes);
		if (!m_Probes || !m_ProbeUsage) return false;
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
		if (!m_FrameUBO || !m_Pool || !m_Grid || !m_GridBuild || !m_Indirect || !m_DiskStatsReadback || !m_CellMeans || !m_Work || !m_DepthAtlas || !m_DepthScale || !m_Rays || !m_Guide || !m_Anchors || !m_InstanceRemap || !m_Bins || !m_RayBatches || !m_EmptySky || !m_Set)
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
		m_Set->BindStorageTexture(27, m_Probes.get(), ImageAccess::ReadWrite, 27);
		m_Set->BindStorageBuffer(32, m_ProbeUsage);
		m_Set->BindStorageBuffer(33, nullptr);
		m_Set->BindStorageBuffer(34, m_DiskStatsReadback);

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
		ImportStorage(builder, m_Indirect, IndirectBytes, "Indirect");
		ImportStorage(builder, m_DiskStatsReadback, sizeof(DiskStats), "DiskStats");
		ImportStorage(builder, m_CellMeans, GridCells * sizeof(glm::uvec2), "CellMeans");
		ImportStorage(builder, m_Work, WorkBytes, "Work");
		ImportStorage(builder, m_DepthScale, Capacity * sizeof(float), "DepthScale");
		RDGTextureDesc atlasDesc;
		atlasDesc.width = AtlasWidth;
		atlasDesc.height = AtlasHeight;
		atlasDesc.format = DepthFormat();
		atlasDesc.usage = TextureUsage::Storage | TextureUsage::Sampled;
		builder.WriteTexture(builder.ImportTexture(m_DepthAtlas.get(), atlasDesc, "DepthAtlas"));
		atlasDesc.width = ProbesPerLevel;
		atlasDesc.height = ProbeAtlasRows;
		atlasDesc.format = Format::RGBA32F;
		builder.WriteTexture(builder.ImportTexture(m_Probes.get(), atlasDesc, "Probes"));
		ImportStorage(builder, m_ProbeUsage, ProbeUsageBytes, "ProbeUsage");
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
		const bool statsReady = m_DiskStatsPending;
		m_DiskStatsPending = false;
		m_DiskStats = {};
		m_FrameData->SurfelProbeFeedback.reset();
		m_ActiveLightcutSize = 0;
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
		if (geometryChanged && !UpdateInstanceRemap(*scene, geometryFrame))
			return;
		// BeginFrame has already waited for the previous frame's fence.
		if (statsReady && hasMaterials && !m_Reset)
		{
			if (const auto* stats = m_DiskStatsReadback->Map())
			{
				std::memcpy(&m_DiskStats, stats, sizeof(m_DiskStats));
				m_DiskStatsReadback->Unmap();
			}
		}
		if (m_Reset)
			m_LastLightingEdit = 0u;
		else if (m_SkyChanged || m_LastShadingRevision != scene->GetShadingRevision())
			m_LastLightingEdit = m_FrameNumber + 1u;
		m_SkyChanged = false;
		m_LastScene = scene.get();
		m_LastGeometryRevision = scene->GetGeometryRevision();
		m_LastShadingRevision = scene->GetShadingRevision();

		const auto& camera = m_FrameData->Camera;
		const auto& projection = camera.JitteredProjection;
		FrameData ubo{};
		ubo.invViewProj = glm::inverse(camera.JitteredViewProj);
		ubo.viewProj = camera.JitteredViewProj;
		ubo.view = camera.View;
		const glm::mat4 inverseView = glm::inverse(camera.View);
		ubo.camera = inverseView[3];
		ubo.gridOrigin = glm::vec4(glm::round(glm::vec3(ubo.camera) / 0.16f) * 0.16f, 0);
		// A known edit accelerates the estimator without invalidating coverage.
		const uint32_t editAge = m_LastLightingEdit ? m_FrameNumber + 1u - m_LastLightingEdit : UINT32_MAX;
		const bool relighting = editAge < 12u;
		// Indirect paths update one segment per frame. Let residual energy
		// settle after the full-budget window without disabling guiding again.
		const float settle = m_MultiBounce && editAge < 36u ? 0.01f * float(36u - editAge) : 0.0f;
		ubo.projection = {2.0f / (m_Height * glm::abs(projection[1][1])),
			projection[3][3] == 0.0f ? 1.0f : 0.0f, relighting ? 0.45f : settle,
			m_Sky ? m_SkyIntensity : 0.0f};
		ubo.config = {scene->GetLightCount(), m_Width, m_Height, m_RayBudget};
		ubo.disk = {m_DiskSettings.TargetRadius(m_Width, m_Height), m_DiskSettings.minWorldRadius,
			float(m_DiskSettings.unusedFrames), scene->HasLightSources() || ubo.projection.w > 0.0f ? 1.0f : 0.0f};
		if (m_LightcutSize && hasMaterials && scene->GetLightCount() && PrepareLightTree(scene, ubo.view, ubo.camera))
			m_ActiveLightcutSize = m_LightcutSize;
		const bool traceProbes = hasMaterials && scene->HasTransparentMaterials();
		geometryFrame.w = (m_MultiBounce ? 1u : 0u) | (scene->HasCutoutMaterials() ? 2u : 0u) |
			(m_Reset || !m_ProbesValid ? 4u : 0u) | (relighting ? 8u : 0u) | (editAge == 0u ? 16u : 0u) |
			(m_RayGuiding ? 0u : 32u) | (m_ActiveLightcutSize << 6u);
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
		m_Set->BindStorageTexture(27, m_Probes.get(), ImageAccess::ReadWrite, 27);
		m_Set->BindStorageBuffer(32, m_ProbeUsage);
		m_Set->BindStorageBuffer(33, m_ActiveLightcutSize ? m_LightTree : scene->GetLightBuffer());
		m_Set->BindStorageBuffer(34, m_DiskStatsReadback);
		m_Set->Apply(0);


		if (hasMaterials)
		{
			cmd.ResourceBarrier(BarrierFlags::StorageBuffer);
			BeginTiming(0, cmd);
			Bind(cmd, m_ScreenPipeline);
			Dispatch(cmd, Reconstruct, (m_Width + 7) / 8, (m_Height + 7) / 8);

			// Check the leading edge against the last completed grid before clearing
			// its lists. Save new anchors and wake cold contributors.
			uint32_t ahead = 0;
			if (!m_Reset && camera.HistoryValid && ubo.projection.y > 0.5f)
			{
				const glm::ivec2 span = LookaheadTiles(camera, -inverseView[2]);
				ahead = std::min(LookaheadLimit, glm::abs(span.x) * m_Tiles.y + glm::abs(span.y) * m_Tiles.x);
				if (ahead)
				{
					Bind(cmd, m_TracePipeline);
					Dispatch(cmd, FindAhead, (ahead + 63) / 64, 1, true, span.x, span.y, ahead);
				}
			}
			Bind(cmd, m_Pipeline);
			Dispatch(cmd, Clear, BinCount / 64);
			Dispatch(cmd, RebuildGrid, Capacity / 64);
			Bind(cmd, m_TracePipeline);
			Dispatch(cmd, Spawn, (m_Tiles.x * m_Tiles.y + 63) / 64);
			// Always give ordinary G-buffer gaps first choice of the free slots.
			if (ahead)
				Dispatch(cmd, SpawnAhead, (ahead + 63) / 64, 1, true, ahead);
			// Only spend spare slots on uncovered hits from last frame's diffuse rays.
			if (m_MultiBounce)
				Dispatch(cmd, SpawnBounceSeeds, BounceSeedLimit / 64);
			Bind(cmd, m_Pipeline);
			Dispatch(cmd, PrepareGrid, 1);
			cmd.ResourceBarrier(BarrierFlags::IndirectCommand);
			DispatchIndirect(cmd, ScanGridCells, 0);
			DispatchIndirect(cmd, ScanGridBlocks, sizeof(glm::uvec4));
			Dispatch(cmd, ScanGridSuperblocks, 1);
			DispatchIndirect(cmd, FinalizeGrid, 0);
			Dispatch(cmd, ScatterGrid, Capacity / 64);
			cmd.ResourceBarrier(BarrierFlags::IndirectCommand);
			DispatchIndirect(cmd, BuildDenseGrid, 3 * sizeof(glm::uvec4));
			DispatchIndirect(cmd, MarkRetired, ActiveOffset);
			EndTiming(0, cmd);
			BeginTiming(1, cmd);
			DispatchIndirect(cmd, RequestRays, ActiveOffset);
			DispatchIndirect(cmd, AllocateRays, ActiveOffset);
			Dispatch(cmd, PrepareRays, 1);
			cmd.ResourceBarrier(BarrierFlags::IndirectCommand | BarrierFlags::HostRead);
			m_DiskStatsPending = true;
			DispatchIndirect(cmd, CountBins, 2 * sizeof(glm::uvec4));
			Dispatch(cmd, ScanBins, BinCount / 64);
			Dispatch(cmd, ScanBinBlocks, 1);
			DispatchIndirect(cmd, ScatterRays, 2 * sizeof(glm::uvec4));
			EndTiming(1, cmd);
			BeginTiming(2, cmd);
			Bind(cmd, m_ActiveLightcutSize ? m_LightcutsPipeline : m_TracePipeline);
			DispatchIndirect(cmd, TraceSortedRays, 2 * sizeof(glm::uvec4));
			if (traceProbes)
				Dispatch(cmd, TraceProbes, ProbeLevels * ProbesPerLevel / 64);
			Bind(cmd, m_Pipeline);
			if (m_RayGuiding)
				DispatchIndirect(cmd, TrainGuide, ActiveOffset);
			DispatchIndirect(cmd, Integrate, ActiveOffset);
			DispatchIndirect(cmd, FilterAndAccumulate, ActiveOffset);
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
			Dispatch(cmd, hasMaterials ? Visualize : ClearVisualization, (m_Width + 7) / 8, (m_Height + 7) / 8,
				false, m_VisualStride, static_cast<uint32_t>(m_DebugView));
		m_ProbesValid = traceProbes;
		if (traceProbes)
			m_FrameData->SurfelProbeFeedback = m_ProbeUsage;
		m_Reset = !hasMaterials;
	}

private:
	Format DepthFormat() const { return m_CompactDepthAtlas ? Format::RG16F : Format::RGBA16F; }

	bool PrepareLightTree(const Ref<PathTraceScene>& scene, const glm::mat4& view, const glm::vec4& eye)
	{
		// A separate shader keeps tree traversal and the cut array out of
		// the default ray query kernel. Only build it on first opt-in.
		if (!m_LightcutsPipeline && !m_LightcutsAttempted)
		{
			m_LightcutsAttempted = true;
			m_LightcutsPipeline = CreatePipeline(m_CompactDepthAtlas ?
				"res/shaders/SurfelGILightcuts.shader" : "res/shaders/SurfelGILightcutsCompat.shader");
		}
		if (!m_LightcutsPipeline)
			return false;
		if (m_LightTree && m_TreeScene.lock() == scene && m_TreeRevision == scene->GetLightRevision())
			return true;
		const uint64_t bytes = sizeof(glm::mat4) + (2ull * scene->GetLightCount() - 1ull) * sizeof(SurfelLightTree::Node);
		// Oversize trees fall back to the ordinary reservoir.
		if (bytes > m_MaxTreeBytes)
			return false;
		glm::mat4 frame = view;
		frame[3] = eye;
		auto nodes = SurfelLightTree::Build(scene->GetLights(), frame);
		if (!m_LightTree || m_LightTree->GetSize() < bytes)
			m_LightTree = RHIBuffer::Create({static_cast<uint32_t>(bytes), BufferUsage::Storage, true, nullptr});
		if (!m_LightTree)
			return false;
		m_LightTree->Upload(&frame, sizeof(frame));
		m_LightTree->Upload(nodes.data(), static_cast<uint32_t>(bytes - sizeof(frame)), sizeof(frame));
		m_TreeScene = scene;
		m_TreeRevision = scene->GetLightRevision();
		++m_LightTreeBuilds;
		return true;
	}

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
	// Match by entity generation and stable triangle layout, not hardware BLAS lifetime.
	using InstanceKey = std::pair<uint32_t, uint64_t>;

	bool UpdateInstanceRemap(const PathTraceScene& scene, glm::uvec4& frame)
	{
		const auto& geometry = scene.GetGeometry();
		const auto& data = geometry.GetData();
		std::map<uint32_t, uint64_t> layoutByOffset;
		for (size_t i = 0; i < data.blas.size(); ++i)
			if (data.blas[i].triangleCount != 0)
				layoutByOffset.emplace(data.blas[i].triangleOffset, geometry.GetPrimitiveLayoutKey(i));

		std::map<InstanceKey, uint32_t> newIndices;
		std::vector<InstanceKey> newKeys;
		const uint32_t count = geometry.GetInstanceCount();
		newKeys.reserve(count);
		for (uint32_t i = 0; i < count; ++i)
		{
			const auto& instance = data.instances[i];
			auto slot = layoutByOffset.find(instance.triangleOffset);
			InstanceKey key{instance.entityID, slot != layoutByOffset.end() ? slot->second : 0u};
			newKeys.push_back(key);
			// An opaque-to-transparent edit keeps the triangle layout but
			// removes the surface from G-buffer and GI ray visibility.
			if (key.second == 0u || !scene.IsOpaqueRayTarget(instance.materialIndex))
				continue;
			newIndices.emplace(key, i);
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
		FinalizeGrid = 25, ScatterGrid = 26, CellMeans = 27, TrainGuide = 28, PrepareRays = 29,
		TraceProbes = 30, BuildDenseGrid = 31, FindAhead = 32, SpawnAhead = 33, SpawnBounceSeeds = 34
	};

	glm::ivec2 LookaheadTiles(const RGFrameData::CameraFrame& camera, glm::vec4 forward) const
	{
		// A direction (w=0) and unjittered transforms isolate turning from
		// translation and TAA. A cut has no useful leading edge.
		const glm::vec4 prior = camera.PrevViewProj * forward;
		if (prior.w <= 0.5f)
			return glm::ivec2(0);
		const glm::vec2 delta = glm::vec2(prior) / prior.w - glm::vec2(camera.ViewProj * forward);
		auto extent = [](float shift, float scale, int tiles) {
			// Angular motion at the edge is faster by 1 + tan(half FOV)^2.
			const float step = 0.5f * tiles * glm::abs(shift) * (1.0f + 1.0f / (scale * scale));
			if (step < 0.01f)
				return 0;
			const int width = glm::clamp(int(glm::ceil(12.0f * step)), 2, std::max(2, tiles / 2));
			return shift < 0 ? -width : width;
		};
		return {extent(delta.x, camera.Projection[0][0], m_Tiles.x),
			extent(delta.y, camera.Projection[1][1], m_Tiles.y)};
	}

	static void Dispatch(RHICommandBuffer& cmd, Stage stage, uint32_t x, uint32_t y = 1, bool barrier = true,
		uint32_t parameter = 0, uint32_t view = 0, uint32_t count = 0)
	{
		const glm::uvec4 constants(stage, parameter, view, count);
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
		glm::vec4 disk;
	};
	static_assert(sizeof(FrameData) == 304, "Must match SurfelGI.shader");
	// The storage layouts match the shader's std430 declarations.
	static constexpr uint32_t LookaheadLimit = 2048;
	static constexpr uint32_t BounceSeedLimit = 256;
	static constexpr uint32_t ActiveOffset = 4 * sizeof(glm::uvec4);
	static constexpr uint32_t IndirectBytes = ActiveOffset + sizeof(glm::uvec4);
	static constexpr uint32_t ProbeLevels = 4, ProbesPerLevel = 512;
	static constexpr uint32_t ProbeAtlasRows = 1 + 2 * ProbeLevels * 14;
	static constexpr uint32_t ProbeUsageBytes = ProbeLevels * ProbesPerLevel * sizeof(uint32_t);
	static constexpr uint32_t GridSide = 32;
	static constexpr uint32_t GridSlices = 192;
	static constexpr uint32_t GridCells = GridSide * GridSide * (GridSide + 6 * GridSlices);
	static constexpr uint32_t GridLinks = 64;
	static constexpr uint32_t QueryLimit = 48, DenseCells = 1024;
	static constexpr uint32_t DenseSlots = Capacity * GridLinks / QueryLimit + 1;
	static_assert(DenseCells * 64 * (1 + QueryLimit / 2) <= Capacity * GridLinks);
	static constexpr uint32_t BinCount = 65536;
	static constexpr uint32_t MaxRayBudget = 131072;
	static constexpr uint32_t PoolBytes = Capacity * 96;
	static constexpr uint32_t GridBytes = (2 * GridCells + Capacity * GridLinks) * sizeof(uint32_t) + sizeof(glm::vec4);
	static constexpr uint32_t GridBlocks = (GridCells + 63) / 64;
	static constexpr uint32_t GridBuildBytes = (GridCells + Capacity * (GridLinks + 1) +
		GridBlocks + (GridBlocks + 63) / 64 + DenseSlots + DenseCells) * sizeof(uint32_t);
	static constexpr uint32_t WorkBytes = (4 + Capacity * 7) * sizeof(uint32_t);
	static constexpr uint32_t AtlasWidth = 256 * 4, AtlasHeight = (Capacity / 256) * 4;
	static constexpr uint32_t BatchBytes = Capacity * sizeof(glm::vec4) * 2;
	static constexpr uint32_t RayBytes = MaxRayBudget * 64;
	// Binding 30 holds anchors, lighting normals, next-frame bounce seeds and same-frame lookahead.
	static constexpr uint32_t AnchorBytes = Capacity * (16 + sizeof(glm::vec4)) + (LookaheadLimit + BounceSeedLimit) * 16;
	static constexpr uint32_t GuideBytes = Capacity * (2 * 36 + 1) * sizeof(uint32_t);
	static constexpr uint32_t BinBytes = (2 * BinCount + BinCount / 64) * sizeof(uint32_t);

	std::array<Ref<RHIGpuTimer>, GpuStageNames.size()> m_StageTimers{};
	Ref<RGFrameData> m_FrameData;
	Ref<RHIPipeline> m_Pipeline, m_TracePipeline, m_ScreenPipeline;
	Ref<RHIPipeline> m_LightcutsPipeline;
	Ref<RHIBuffer> m_LightTree;
	std::weak_ptr<PathTraceScene> m_TreeScene;
	uint64_t m_TreeRevision = 0, m_LightTreeBuilds = 0;
	uint32_t m_LightcutSize = 0, m_ActiveLightcutSize = 0, m_MaxTreeBytes = 0;
	bool m_LightcutsAttempted = false;
	Ref<RHIDescriptorSet> m_Set;
	Ref<RHIBuffer> m_FrameUBO, m_Pool, m_Grid, m_GridBuild, m_Indirect, m_CellMeans, m_Work, m_DepthScale, m_Candidates, m_Rays, m_Bins, m_RayBatches, m_Guide, m_Anchors, m_InstanceRemap;
	Ref<RHITexture2D> m_DepthAtlas, m_Probes;
	Ref<RHIBuffer> m_ProbeUsage;
	Ref<RHIBuffer> m_DiskStatsReadback;
	DiskSettings m_DiskSettings;
	DiskStats m_DiskStats;
	bool m_DiskStatsPending = false;
	Ref<RHITextureCube> m_EmptySky, m_Sky;
	PathTraceBaseColorCache m_BaseColors;
	RGTextureHandle m_Normal, m_Depth, m_Output, m_LowOutput, m_SurfaceData, m_SurfelView;
	std::vector<InstanceKey> m_InstanceKeys;
	const PathTraceScene* m_LastScene = nullptr;
	uint64_t m_LastGeometryRevision = 0, m_LastShadingRevision = 0;
	uint32_t m_LastLightingEdit = 0;
	glm::uvec2 m_Tiles{};
	uint32_t m_Width = 1, m_Height = 1, m_TileBytes = 0, m_FrameNumber = 0, m_RayBudget = DefaultRayBudget;
	float m_SkyIntensity = 0.0f;
	uint32_t m_VisualStride = 8;
	DebugView m_DebugView = DebugView::Disks;
	bool m_ShowSurfels = false, m_CompactDepthAtlas = true;
	bool m_MultiBounce = true, m_RayGuiding = true, m_ProbesValid = false;
	bool m_Reset = true, m_SkyChanged = false, m_InitializationAttempted = false;
};

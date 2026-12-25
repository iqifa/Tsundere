#pragma once
// Shared prelude for all render passes. Split out of the original
// monolithic RenderPass.h; contents are unchanged.

#include<Platform/RenderAPI.h>
#include<Debug/Debug.h>
#include<HeadLine.h>
#include<Scene/Scene.h>
#include<Scene/Mesh.h>
#include<Scene/BVHBuilder.h>
#include<Panels/MeshFilePath.h>
#include<Core/Material.h>
#include<DDGI/DDGI.h>
#include<Pipeline/IBL/IBLBaker.h>
#include "Pipeline/Passes/DirectionalCascades.h"
#include<set>
#include<algorithm>
#include<Pipeline/RenderGraph.h>
#include<Platform/RHI/RHICommandBuffer.h>
class Scene;
class PathTraceScene;
class RHIRayTracingScene;

// CPU-side values that graph passes hand to each other.
//
// Textures travel as RGTextureHandle, but some results are plain CPU data — the
// shadow map's light view-projection, for instance, is computed by ShadowMapPass
// and needed by GeometryPass. Held by Ref so pass lambdas can capture it without
// depending on the lifetime of whoever built the graph. Ordering is guaranteed by
// the resource edges: a consumer that reads the producer's texture runs after it.
struct RGShadowSlot
{
	glm::mat4 ViewProj = glm::mat4(1.0f);
	glm::vec4 AtlasUV = glm::vec4(1.0f, 1.0f, 0.0f, 0.0f); // xy = scale, zw = offset
};

// std140 PerPass_LocalShadows (binding 7). Zero slotCount.x disables local shadow sampling.
struct LocalShadowUniforms
{
	static constexpr uint32_t MaxSlots = 16;
	static constexpr uint32_t MaxLights = 128;

	std::array<glm::mat4, MaxSlots> viewProj{};
	std::array<glm::vec4, MaxSlots> atlasUV{};
	glm::ivec4 slotCount{ 0 };
	std::array<glm::ivec4, MaxLights / 4> lightShadowSlot{};
};
static_assert(sizeof(LocalShadowUniforms) == 1808);

struct RGFrameData
{
	static constexpr uint32_t MaxShadowSlots = 16;
	// Shared across graph rebuilds and PT/raster switches. A null TLAS selects shadow maps.
	Ref<PathTraceScene> HardwareScene;
	bool SurfelGIActive = false;
	Ref<RHIBuffer> SurfelProbeFeedback;
	Ref<RHIRayTracingScene> ShadowTLAS;
	Ref<RHIBuffer> ShadowSampling;
	uint32_t ShadowSequence = 0;
	bool DenoiseShadows() const { return ShadowSampling != nullptr; }

	Ref<RHIShader> LightingShader(const std::string& path, bool compute = false) const
	{
		if (ShadowTLAS) return RHIShader::CreateRayShadowVariant(path, DenoiseShadows());
		return compute ? RHIShader::CreateCompute(path) : RHIShader::Create(path);
	}

	void BindShadowTLAS(RHIDescriptorSet& set) const
	{
		if (ShadowTLAS) set.BindAccelerationStructure(22, ShadowTLAS);
		if (ShadowSampling) set.BindUniformBuffer(23, ShadowSampling);
	}

	struct CameraFrame
	{
		glm::mat4 View = glm::mat4(1.0f);
		glm::mat4 Projection = glm::mat4(1.0f);
		glm::mat4 JitteredProjection = glm::mat4(1.0f);
		glm::mat4 ViewProj = glm::mat4(1.0f);
		glm::mat4 JitteredViewProj = glm::mat4(1.0f);
		glm::mat4 PrevViewProj = glm::mat4(1.0f);
		glm::mat4 PrevJitteredViewProj = glm::mat4(1.0f);
		// Actual screen-space UV displacement of the projection, not the Halton sample.
		glm::vec2 JitterUV = glm::vec2(0.0f);
		glm::vec2 PrevJitterUV = glm::vec2(0.0f);
		bool HistoryValid = false;
	};

	CameraFrame Camera;
	bool CameraJitterEnabled = false;

	void BeginCameraFrame(const glm::mat4& view, const glm::mat4& projection,
		uint32_t width, uint32_t height, const void* cameraIdentity)
	{
		const bool resetHistory = cameraIdentity != m_CameraIdentity ||
			width != m_CameraWidth || height != m_CameraHeight ||
			CameraJitterEnabled != m_PreviousJitterEnabled;
		if (resetHistory)
		{
			m_FrameIndex = 0;
			Camera.HistoryValid = false;
		}

		Camera.View = view;
		Camera.Projection = projection;
		Camera.ViewProj = projection * view;
		glm::mat4 jitteredProjection = projection;
		Camera.JitterUV = glm::vec2(0.0f);
		if (CameraJitterEnabled && width != 0 && height != 0)
		{
			const uint32_t index = (m_FrameIndex % 16) + 1;
			const glm::vec2 sample(Halton(index, 2) - 0.5f, Halton(index, 3) - 0.5f);
			jitteredProjection[2][0] += 2.0f * sample.x / static_cast<float>(width);
			jitteredProjection[2][1] += 2.0f * sample.y / static_cast<float>(height);
			// With this perspective projection, [2][xy] shifts NDC by -2*sample/size.
			Camera.JitterUV = -sample / glm::vec2(width, height);
		}
		Camera.JitteredProjection = jitteredProjection;
		Camera.JitteredViewProj = jitteredProjection * view;
		if (!Camera.HistoryValid)
		{
			Camera.PrevViewProj = Camera.ViewProj;
			Camera.PrevJitteredViewProj = Camera.JitteredViewProj;
			Camera.PrevJitterUV = Camera.JitterUV;
		}
		m_CameraIdentity = cameraIdentity;
		m_CameraWidth = width;
		m_CameraHeight = height;
		m_PreviousJitterEnabled = CameraJitterEnabled;
	}

	void EndCameraFrame()
	{
		Camera.PrevViewProj = Camera.ViewProj;
		Camera.PrevJitteredViewProj = Camera.JitteredViewProj;
		Camera.PrevJitterUV = Camera.JitterUV;
		Camera.HistoryValid = true;
		++m_FrameIndex;
	}

	void BeginModelFrame(const Scene& scene)
	{
		if (!Camera.HistoryValid || m_ModelScene != &scene || m_ModelRevision != scene.Revision)
			m_PreviousModels.clear();
		m_ModelScene = &scene;
		m_ModelRevision = scene.Revision;
		m_CurrentModels.clear();
		for (auto [id, transform, mesh] : scene.m_Registry.view<const Transform, const MeshRender>().each())
			if (scene.IsActive(id) && !mesh.ModelPath.empty())
				m_CurrentModels.emplace(id, transform.GetTransform());
	}

	glm::mat4 PreviousModel(entt::entity id, const glm::mat4& current) const
	{
		const auto previous = m_PreviousModels.find(id);
		return previous == m_PreviousModels.end() ? current : previous->second;
	}

	void EndModelFrame() { m_PreviousModels.swap(m_CurrentModels); }

	DirectionalCSM::Uniforms DirectionalCascades{};
	float CSMMaxDistance = 0.f; // Zero follows the camera far plane.
	bool RasterDirectOnly = false;
	entt::entity ShadowedDirectional = entt::null;
	bool HasDirectionalShadowMap = false;
	bool HasLocalShadowMap = false;
	bool HasShadowMap = false;
	bool HasComplexGBufferPixels = false;
	bool AOMultiBounceEnabled = false;
	// Local light (Spot / Point / Area) shadow slots rendered into LocalShadowMap.Depth.
	std::vector<RGShadowSlot> ShadowSlots;
	// Maps local light entt::entity -> starting index in ShadowSlots (-1 if no shadow).
	// Spot uses 1 slot, Point and Area use 6 consecutive slots (+X,-X,+Y,-Y,+Z,-Z).
	// Directional CSM is stored separately in DirectionalCascades / ShadowMap.Depth.
	std::unordered_map<uint32_t, int32_t> LightShadowSlot;

	int32_t FindShadowSlot(entt::entity entity) const
	{
		const auto it = LightShadowSlot.find(static_cast<uint32_t>(entity));
		return it != LightShadowSlot.end() ? it->second : -1;
	}

	LocalShadowUniforms BuildLocalShadowUniforms(const std::vector<entt::entity>& lightEntities, bool enabled) const
	{
		LocalShadowUniforms out{};
		for (auto& v : out.lightShadowSlot)
			v = glm::ivec4(-1);
		if (!enabled || ShadowSlots.empty())
			return out;

		const uint32_t slotCount = std::min<uint32_t>(static_cast<uint32_t>(ShadowSlots.size()), LocalShadowUniforms::MaxSlots);
		out.slotCount.x = static_cast<int32_t>(slotCount);
		for (uint32_t s = 0; s < slotCount; ++s)
		{
			out.viewProj[s] = ShadowSlots[s].ViewProj;
			out.atlasUV[s] = ShadowSlots[s].AtlasUV;
		}
		const uint32_t lightCount = std::min<uint32_t>(static_cast<uint32_t>(lightEntities.size()), LocalShadowUniforms::MaxLights);
		for (uint32_t i = 0; i < lightCount; ++i)
			out.lightShadowSlot[i / 4][i % 4] = FindShadowSlot(lightEntities[i]);
		return out;
	}

	// Native id of the shadow map produced this frame, so the editor's debug
	// view can display it without the graph having to export the texture.
	unsigned int ShadowMapDepthID = 0;

	// Outputs of passes that are still legacy-owned (compute + SSBO / image
	// write, stage 7). They are produced outside the graph, before it runs, and
	// read here at execute time rather than captured when the graph is built:
	// DDGI ping-pongs its atlases every frame, so a build-time ID goes stale.
	unsigned int ShadowMaskID = 0;
	unsigned int DDGIIrradianceAtlasID = 0;
	unsigned int DDGIDepthAtlasID = 0;

	// Persistent IBL prefilter baker (survives RDG rebuilds / viewport resizes).
	IBLBaker IBL;

	// Skybox / IBL preview & deferred lighting controls.
	int SkyboxPreviewMode = 0;      // 0 = Original, 1 = Prefiltered, 2 = Irradiance
	float SkyboxPreviewLod = 0.0f;  // Mip level when SkyboxPreviewMode == 1
	int SkyboxOutputColorSpace = 0; // 0 = Linear, 1 = sRGB
	bool IBLEnabled = false;
	float IBLIntensity = 1.0f;
	float IBLDiffuseWeight = 1.0f;
	float IBLSpecularWeight = 1.0f;

private:
	const Scene* m_ModelScene = nullptr;
	uint64_t m_ModelRevision = 0;
	std::unordered_map<entt::entity, glm::mat4> m_PreviousModels;
	std::unordered_map<entt::entity, glm::mat4> m_CurrentModels;

	static float Halton(uint32_t index, uint32_t base)
	{
		float result = 0.0f;
		float fraction = 1.0f;
		while (index != 0)
		{
			fraction /= static_cast<float>(base);
			result += fraction * static_cast<float>(index % base);
			index /= base;
		}
		return result;
	}

	uint32_t m_FrameIndex = 0;
	uint32_t m_CameraWidth = 0;
	uint32_t m_CameraHeight = 0;
	const void* m_CameraIdentity = nullptr;
	bool m_PreviousJitterEnabled = false;
};

// Per-draw transform. 128 bytes is the Vulkan minimum maxPushConstantsSize.
// viewProj stays in the per-frame camera UBO; MVP is viewProj * model in the shader.
// PushConstants copies these bytes. The shader block must use the same member
// order and offsets; the instance and member names are whatever the shader declares.
struct DrawPushConstants
{
	glm::mat4 model;
	glm::mat4 prevModel;
};
static_assert(sizeof(DrawPushConstants) == 128, "DrawPushConstants must fit in the Vulkan push-constant minimum");

// Per frame, not per draw. jitteredViewProj is what gl_Position uses;
// viewProj is the unjittered matrix motion vectors sample.
struct CameraUBO
{
	glm::mat4 jitteredViewProj;
	glm::mat4 viewProj;
	glm::mat4 prevViewProj;
};

inline void PushDrawModel(RHICommandBuffer& cmd, const glm::mat4& model, const glm::mat4& prevModel)
{
	DrawPushConstants pc;
	pc.model = model;
	pc.prevModel = prevModel;
	cmd.PushConstants(&pc, sizeof(pc));
}


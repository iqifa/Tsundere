#pragma once
#include<Pipeline/Passes/ForwardMeshRenderer.h>
#include<Pipeline/RenderPassRegistry.h>
#include<Platform/RenderAPIConfig.h>
#include<array>
#ifdef RenderAPI_OpenGL
#include<GL/glew.h>
#endif



namespace ShadowPassDetail
{
	struct ViewUBO
	{
		glm::mat4 LightviewProj;
	};

	struct Caster
	{
		Ref<RHIMesh> mesh;
		glm::mat4 model;
	};

	inline Ref<RHIPipeline> CreateDepthPipeline(
		RenderGraphBuilder& builder,
		const Ref<RHIShader>& shader,
		const Ref<RHIDescriptorSet>& descriptorSet)
	{
		VertexLayout sceneLayout;
		sceneLayout.stride = sizeof(Vertex);
		sceneLayout.attributes = {
			{ 0, VertexFormat::Float3, offsetof(Vertex, Position) },
			{ 1, VertexFormat::Float3, offsetof(Vertex, Normal) },
			{ 2, VertexFormat::Float2, offsetof(Vertex, TexCoords) },
			{ 3, VertexFormat::Float3, offsetof(Vertex, Tangent) },
			{ 4, VertexFormat::Float3, offsetof(Vertex, Bitangent) },
			{ 5, VertexFormat::Int4,   offsetof(Vertex, m_BoneIDs) },
			{ 6, VertexFormat::Float4, offsetof(Vertex, m_Weights) },
		};

		PipelineDesc scenePipeDesc;
		scenePipeDesc.descriptorSets = { descriptorSet };
		scenePipeDesc.vertexLayout = sceneLayout;
		scenePipeDesc.pushConstantSize = sizeof(DrawPushConstants);
		scenePipeDesc.shader = shader;
		scenePipeDesc.topology = PrimitiveTopology::Triangles;
		scenePipeDesc.cullMode = CullMode::None;
		scenePipeDesc.depthTest = true;
		scenePipeDesc.depthWrite = true;
		scenePipeDesc.srcBlend = BlendFactor::One;
		scenePipeDesc.dstBlend = BlendFactor::Zero;

		return builder.CreatePipeline(shader, sceneLayout, &scenePipeDesc);
	}

	inline std::vector<Caster> GatherOpaqueCasters(Scene& scene, const RGFrameData& frameData)
	{
		std::vector<Caster> casters;
		ForwardMeshRenderer::VisitReadyMeshes(scene, frameData,
			[&](const Ref<RHIMesh>& mesh, const Ref<Engine::Material>& material,
				const glm::mat4& model, const glm::mat4&)
			{
				if (!material->GetShader()->GetReflection().Transparent)
					casters.push_back({ mesh, model });
			});
		return casters;
	}
}

// Dedicated Cascaded Shadow Map pass for the primary directional light.
// Uses a fixed 2x2 atlas independent of local (spot/point/area) light shadows.
class ShadowMapPass : public RenderGraphPass {
public:
	static constexpr uint32_t kCascadeCount = DirectionalCSM::Count;
	static constexpr uint32_t kTilesPerRow = 2;
	// 256-byte stride satisfies both Vulkan minUniformBufferOffsetAlignment and
	// OpenGL GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT for dynamic UBO bindings.
	static constexpr uint32_t kViewUBOStride = 256;

	using ViewUBO = ShadowPassDetail::ViewUBO;

	ShadowMapPass(Ref<Scene> scene, Ref<RGFrameData> frameData)
		: m_Scene(scene), m_FrameData(frameData) {
		m_LightViewProjUBO = RHIBuffer::Create(BufferDesc{ kCascadeCount * kViewUBOStride, BufferUsage::Uniform, true, nullptr });
		m_ShadowMapDepthShader = RHIShader::Create("res/shaders/ShadowMapDepth.shader");

		m_ShdowPassDescriptSet = RHIDescriptorSet::Create();
		if (m_ShdowPassDescriptSet) {
			m_ShdowPassDescriptSet->BindUniformBuffer(0, m_LightViewProjUBO, sizeof(ViewUBO));
			m_ShdowPassDescriptSet->MarkBindingAsDynamic(0);
		}
		else {
			Error_Core("[ShadowMapPass]:m_ShdowPassDescriptSet is Null");
		}
	}
	const char* GetName() const override { return "ShadowMap"; }

	void Setup(RenderGraphBuilder& builder) override {
		RDGTextureDesc depthDesc;
		depthDesc.width = m_ShadowSize;
		depthDesc.height = m_ShadowSize;
		depthDesc.minFilter = FilterMode::Nearest;
		depthDesc.magFilter = FilterMode::Nearest;
		depthDesc.format = Format::D24_UNORM_S8_UINT;
		depthDesc.usage = TextureUsage::DepthStencil | TextureUsage::Sampled;
		m_ShadowMapDepth = builder.CreateTexture("Depth", depthDesc);

		RDGTextureDesc visDesc;
		visDesc.width = m_ShadowSize;
		visDesc.height = m_ShadowSize;
		visDesc.format = Format::RGBA8_UNORM;
		visDesc.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled;
		visDesc.minFilter = FilterMode::Nearest;
		visDesc.magFilter = FilterMode::Nearest;
		m_ShadowVis = builder.CreateTexture("ShadowVis", visDesc);

		builder.SetColorOutput(0, m_ShadowVis, RGLoadOp::Clear, { 1.0f, 1.0f, 1.0f, 1.0f });
		builder.SetDepthOutput(m_ShadowMapDepth, RGLoadOp::Clear, 1.0f);
		builder.Export(m_ShadowMapDepth);
		builder.Export(m_ShadowVis);

		if (!m_ScenePipeline)
			m_ScenePipeline = ShadowPassDetail::CreateDepthPipeline(builder, m_ShadowMapDepthShader, m_ShdowPassDescriptSet);
	}

	void Execute(RenderGraphContext& context) override
	{
		if (!m_FrameData) return;
		auto& cmd = context.GetCmd();

		m_FrameData->DirectionalCascades = {};
		m_FrameData->ShadowedDirectional = entt::null;
		m_FrameData->HasDirectionalShadowMap = false;
		m_FrameData->HasShadowMap = m_FrameData->HasLocalShadowMap;
		if (!m_Scene || !m_ScenePipeline || !m_ShdowPassDescriptSet) return;
		if (!currentcamera || !(currentcamera->getNear() < m_ShadowDistance)) return;

		glm::vec3 sunDirection(0.f);
		for (auto [id, transform, light] : m_Scene->m_Registry.view<const Component::Transform, const Component::Light>().each())
		{
			if (!m_Scene->IsActive(id) || light.type != Light::LightType::Directional)
				continue;
			m_FrameData->ShadowedDirectional = id;
			sunDirection = Component::LightDirection(transform);
			break;
		}
		if (m_FrameData->ShadowedDirectional == entt::null)
			return;

		const uint32_t tileSize = m_ShadowSize / kTilesPerRow;
		const float invAtlasSize = 1.0f / static_cast<float>(m_ShadowSize);

		auto& csm = m_FrameData->DirectionalCascades;
		csm = DirectionalCSM::Fit(m_FrameData->Camera.View, m_FrameData->Camera.Projection,
			currentcamera->getNear(), glm::min(currentcamera->getFar(), m_ShadowDistance),
			sunDirection, tileSize, m_CasterMargin);
		if (csm.farDepth.w <= 0.0f)
		{
			m_FrameData->ShadowedDirectional = entt::null;
			return;
		}

		for (uint32_t cascade = 0; cascade < kCascadeCount; ++cascade)
		{
			ViewUBO vbo{ csm.viewProj[cascade] };
			m_LightViewProjUBO->Upload(&vbo, sizeof(ViewUBO), cascade * kViewUBOStride);
		}

		cmd.SetDepthTest(true);
		cmd.SetDepthFunc(CompareOp::Less);

#ifdef RenderAPI_OpenGL
		// Match Vulkan: shadow depth is 0 at the near plane and 1 at the far plane.
		glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
		glEnable(GL_SCISSOR_TEST);
#endif

		m_ShadowMapDepthShader->Bind();
		m_ShdowPassDescriptSet->Reset();
		m_ShdowPassDescriptSet->BindUniformBuffer(0, m_LightViewProjUBO, sizeof(ViewUBO));
		m_ShdowPassDescriptSet->Apply(0);

		cmd.BindPipeline(m_ScenePipeline);

		const auto casters = ShadowPassDetail::GatherOpaqueCasters(*m_Scene, *m_FrameData);

		for (uint32_t cascade = 0; cascade < kCascadeCount; ++cascade)
		{
			const uint32_t tileX = (cascade % kTilesPerRow) * tileSize;
			const uint32_t tileY = (cascade / kTilesPerRow) * tileSize;

			Viewport vp{};
			vp.x = static_cast<float>(tileX);
			vp.y = static_cast<float>(tileY);
			vp.width = static_cast<float>(tileSize);
			vp.height = static_cast<float>(tileSize);
			vp.minDepth = 0.0f;
			vp.maxDepth = 1.0f;
			cmd.SetViewport(vp);

			Scissor sc{};
			sc.x = static_cast<int32_t>(tileX);
			sc.y = static_cast<int32_t>(tileY);
			sc.width = tileSize;
			sc.height = tileSize;
			cmd.SetScissor(sc);

			csm.atlasUV[cascade] = glm::vec4(
				static_cast<float>(tileSize) * invAtlasSize,
				static_cast<float>(tileSize) * invAtlasSize,
				static_cast<float>(tileX) * invAtlasSize,
				static_cast<float>(tileY) * invAtlasSize);

			const uint32_t dynamicOffset = cascade * kViewUBOStride;
			cmd.BindDescriptorSet(m_ShdowPassDescriptSet, 0, &dynamicOffset, 1);
			for (const auto& caster : casters)
			{
				PushDrawModel(cmd, caster.model, caster.model);
				caster.mesh->Draw(cmd);
			}
		}

		m_FrameData->HasDirectionalShadowMap = true;
		m_FrameData->HasShadowMap = true;

		cmd.SetViewport({ 0.0f, 0.0f, static_cast<float>(m_ShadowSize), static_cast<float>(m_ShadowSize), 0.0f, 1.0f });
		cmd.SetScissor({ 0, 0, m_ShadowSize, m_ShadowSize });

#ifdef RenderAPI_OpenGL
		glDisable(GL_SCISSOR_TEST);
		glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
#endif
	}

	void SetViewportSize(uint32_t width, uint32_t height) override
	{
		m_Width = width;
		m_Height = height;
	}

public:
	Ref<Scene> m_Scene;
	Ref<RGFrameData> m_FrameData;
	Ref<RHIBuffer> m_LightViewProjUBO;
	Ref<RHIDescriptorSet> m_ShdowPassDescriptSet;
	RGTextureHandle m_ShadowMapDepth;
	RGTextureHandle m_ShadowVis;
	Ref<RHIPipeline> m_ScenePipeline;
	Ref<RHIShader> m_ShadowMapDepthShader;

	uint32_t m_Width = 1920;
	uint32_t m_Height = 1080;
	uint32_t m_ShadowSize = 2048;
	float m_ShadowDistance = 50.0f;
	float m_CasterMargin = 40.0f;
};
REGISTER_RENDER_PASS(ShadowMapPass, "ShadowMap", "Base", 10, true)

// Dedicated shadow atlas pass for local lights (Spot, Point and Area), separated from
// directional CSM so local lights never reduce CSM cascade resolution or share slots.
class LocalShadowMapPass : public RenderGraphPass {
public:
	static constexpr uint32_t kMaxShadowSlots = RGFrameData::MaxShadowSlots;
	static constexpr uint32_t kViewUBOStride = 256;

	using ViewUBO = ShadowPassDetail::ViewUBO;

	LocalShadowMapPass(Ref<Scene> scene, Ref<RGFrameData> frameData)
		: m_Scene(scene), m_FrameData(frameData) {
		m_LightViewProjUBO = RHIBuffer::Create(BufferDesc{ kMaxShadowSlots * kViewUBOStride, BufferUsage::Uniform, true, nullptr });
		m_ShadowMapDepthShader = RHIShader::Create("res/shaders/ShadowMapDepth.shader");

		m_ShadowPassDescriptorSet = RHIDescriptorSet::Create();
		if (m_ShadowPassDescriptorSet) {
			m_ShadowPassDescriptorSet->BindUniformBuffer(0, m_LightViewProjUBO, sizeof(ViewUBO));
			m_ShadowPassDescriptorSet->MarkBindingAsDynamic(0);
		}
		else {
			Error_Core("[LocalShadowMapPass]: m_ShadowPassDescriptorSet is Null");
		}
	}

	const char* GetName() const override { return "LocalShadowMap"; }

	void Setup(RenderGraphBuilder& builder) override {
		RDGTextureDesc depthDesc;
		depthDesc.width = m_ShadowSize;
		depthDesc.height = m_ShadowSize;
		depthDesc.minFilter = FilterMode::Nearest;
		depthDesc.magFilter = FilterMode::Nearest;
		depthDesc.format = Format::D24_UNORM_S8_UINT;
		depthDesc.usage = TextureUsage::DepthStencil | TextureUsage::Sampled;
		m_ShadowMapDepth = builder.CreateTexture("Depth", depthDesc);

		RDGTextureDesc visDesc;
		visDesc.width = m_ShadowSize;
		visDesc.height = m_ShadowSize;
		visDesc.format = Format::RGBA8_UNORM;
		visDesc.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled;
		visDesc.minFilter = FilterMode::Nearest;
		visDesc.magFilter = FilterMode::Nearest;
		m_ShadowVis = builder.CreateTexture("ShadowVis", visDesc);

		builder.SetColorOutput(0, m_ShadowVis, RGLoadOp::Clear, { 1.0f, 1.0f, 1.0f, 1.0f });
		builder.SetDepthOutput(m_ShadowMapDepth, RGLoadOp::Clear, 1.0f);
		builder.Export(m_ShadowMapDepth);
		builder.Export(m_ShadowVis);

		if (!m_ScenePipeline)
			m_ScenePipeline = ShadowPassDetail::CreateDepthPipeline(builder, m_ShadowMapDepthShader, m_ShadowPassDescriptorSet);
	}

	void Execute(RenderGraphContext& context) override
	{
		if (!m_FrameData) return;
		auto& cmd = context.GetCmd();

		m_FrameData->HasLocalShadowMap = false;
		m_FrameData->ShadowSlots.clear();
		m_FrameData->LightShadowSlot.clear();
		m_FrameData->HasShadowMap = m_FrameData->HasDirectionalShadowMap;
		if (!m_Scene || !m_ScenePipeline || !m_ShadowPassDescriptorSet) return;

		std::vector<glm::mat4> lightViewProjs;
		lightViewProjs.reserve(kMaxShadowSlots);

		for (auto [lightID, transform, light] : m_Scene->m_Registry.view<Component::Transform, Component::Light>().each())
		{
			if (!m_Scene->IsActive(lightID)) continue;
			if (light.type != Light::LightType::Spot && light.type != Light::LightType::Point &&
				light.type != Light::LightType::Area)
				continue;

			const uint32_t entityKey = static_cast<uint32_t>(lightID);
			if (light.type == Light::LightType::Spot)
			{
				if (lightViewProjs.size() >= kMaxShadowSlots)
				{
					m_FrameData->LightShadowSlot[entityKey] = -1;
					continue;
				}
				m_FrameData->LightShadowSlot[entityKey] = static_cast<int32_t>(lightViewProjs.size());
				lightViewProjs.push_back(BuildSpotViewProj(
					transform.Position,
					Component::LightDirection(transform),
					light.Params.Spot.OuterAngle,
					light.Params.Spot.Radius));
			}
			else
			{
				if (lightViewProjs.size() + 6 > kMaxShadowSlots)
				{
					m_FrameData->LightShadowSlot[entityKey] = -1;
					continue;
				}
				m_FrameData->LightShadowSlot[entityKey] = static_cast<int32_t>(lightViewProjs.size());
				std::array<glm::mat4, 6> pointVPs{};
				// Area emitters have no attenuation cutoff. Approximate visibility
				// from the center, covering grazing receivers on all cube faces.
				const float range = light.type == Light::LightType::Area
					? (currentcamera ? currentcamera->getFar() + glm::distance(currentcamera->getpos(), transform.Position) : 1000.0f)
					: light.Params.Attenuation.Radius;
				BuildPointViewProjs(transform.Position, range, pointVPs);
				for (const glm::mat4& vp : pointVPs)
					lightViewProjs.push_back(vp);
			}
		}

		if (lightViewProjs.empty())
			return;

		const uint32_t slotCount = static_cast<uint32_t>(lightViewProjs.size());
		uint32_t tilesPerRow = 1;
		while (tilesPerRow * tilesPerRow < slotCount && tilesPerRow < 4)
			++tilesPerRow;
		const uint32_t tileSize = m_ShadowSize / tilesPerRow;
		const float invAtlasSize = 1.0f / static_cast<float>(m_ShadowSize);

		for (uint32_t slot = 0; slot < slotCount; ++slot)
		{
			ViewUBO vbo{ lightViewProjs[slot] };
			m_LightViewProjUBO->Upload(&vbo, sizeof(ViewUBO), slot * kViewUBOStride);
		}

		cmd.SetDepthTest(true);
		cmd.SetDepthFunc(CompareOp::Less);

#ifdef RenderAPI_OpenGL
		glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
		glEnable(GL_SCISSOR_TEST);
#endif

		m_ShadowMapDepthShader->Bind();
		m_ShadowPassDescriptorSet->Reset();
		m_ShadowPassDescriptorSet->BindUniformBuffer(0, m_LightViewProjUBO, sizeof(ViewUBO));
		m_ShadowPassDescriptorSet->Apply(0);

		cmd.BindPipeline(m_ScenePipeline);

		const auto casters = ShadowPassDetail::GatherOpaqueCasters(*m_Scene, *m_FrameData);

		for (uint32_t slot = 0; slot < slotCount; ++slot)
		{
			const uint32_t tileX = (slot % tilesPerRow) * tileSize;
			const uint32_t tileY = (slot / tilesPerRow) * tileSize;

			Viewport vp{};
			vp.x = static_cast<float>(tileX);
			vp.y = static_cast<float>(tileY);
			vp.width = static_cast<float>(tileSize);
			vp.height = static_cast<float>(tileSize);
			vp.minDepth = 0.0f;
			vp.maxDepth = 1.0f;
			cmd.SetViewport(vp);

			Scissor sc{};
			sc.x = static_cast<int32_t>(tileX);
			sc.y = static_cast<int32_t>(tileY);
			sc.width = tileSize;
			sc.height = tileSize;
			cmd.SetScissor(sc);

			RGShadowSlot slotInfo;
			slotInfo.ViewProj = lightViewProjs[slot];
			slotInfo.AtlasUV = glm::vec4(
				static_cast<float>(tileSize) * invAtlasSize,
				static_cast<float>(tileSize) * invAtlasSize,
				static_cast<float>(tileX) * invAtlasSize,
				static_cast<float>(tileY) * invAtlasSize);
			m_FrameData->ShadowSlots.push_back(slotInfo);

			const uint32_t dynamicOffset = slot * kViewUBOStride;
			cmd.BindDescriptorSet(m_ShadowPassDescriptorSet, 0, &dynamicOffset, 1);
			for (const auto& caster : casters)
			{
				PushDrawModel(cmd, caster.model, caster.model);
				caster.mesh->Draw(cmd);
			}
		}

		m_FrameData->HasLocalShadowMap = true;
		m_FrameData->HasShadowMap = true;

		cmd.SetViewport({ 0.0f, 0.0f, static_cast<float>(m_ShadowSize), static_cast<float>(m_ShadowSize), 0.0f, 1.0f });
		cmd.SetScissor({ 0, 0, m_ShadowSize, m_ShadowSize });

#ifdef RenderAPI_OpenGL
		glDisable(GL_SCISSOR_TEST);
		glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
#endif
	}

	void SetViewportSize(uint32_t width, uint32_t height) override
	{
		m_Width = width;
		m_Height = height;
	}

private:
	glm::mat4 BuildSpotViewProj(
		const glm::vec3& position,
		const glm::vec3& direction,
		float outerAngleDeg,
		float radius) const
	{
		const glm::vec3 dir = glm::length(direction) > 0.0001f
			? glm::normalize(direction)
			: glm::vec3(0.0f, -1.0f, 0.0f);
		const glm::vec3 up = (glm::abs(dir.y) > 0.99f)
			? glm::vec3(0.0f, 0.0f, 1.0f)
			: glm::vec3(0.0f, 1.0f, 0.0f);

		const float fovDeg = glm::clamp(outerAngleDeg * 2.0f, 1.0f, 175.0f);
		const float zNear = 0.1f;
		const float zFar = glm::max(radius, zNear + 0.1f);

		const glm::mat4 lightView = glm::lookAt(position, position + dir, up);
		const glm::mat4 lightProj = glm::perspectiveRH_ZO(glm::radians(fovDeg), 1.0f, zNear, zFar);
		return lightProj * lightView;
	}

	void BuildPointViewProjs(
		const glm::vec3& position,
		float radius,
		std::array<glm::mat4, 6>& outViewProjs) const
	{
		struct FaceBasis
		{
			glm::vec3 targetOffset;
			glm::vec3 up;
		};
		// +X, -X, +Y, -Y, +Z, -Z
		static constexpr FaceBasis kFaces[6] = {
			{ glm::vec3( 1.0f,  0.0f,  0.0f), glm::vec3(0.0f, 1.0f,  0.0f) },
			{ glm::vec3(-1.0f,  0.0f,  0.0f), glm::vec3(0.0f, 1.0f,  0.0f) },
			{ glm::vec3( 0.0f,  1.0f,  0.0f), glm::vec3(0.0f, 0.0f, -1.0f) },
			{ glm::vec3( 0.0f, -1.0f,  0.0f), glm::vec3(0.0f, 0.0f,  1.0f) },
			{ glm::vec3( 0.0f,  0.0f,  1.0f), glm::vec3(0.0f, 1.0f,  0.0f) },
			{ glm::vec3( 0.0f,  0.0f, -1.0f), glm::vec3(0.0f, 1.0f,  0.0f) },
		};

		const float zNear = 0.1f;
		const float zFar = glm::max(radius, zNear + 0.1f);
		const glm::mat4 lightProj = glm::perspectiveRH_ZO(glm::radians(90.0f), 1.0f, zNear, zFar);

		for (size_t face = 0; face < 6; ++face)
		{
			const glm::mat4 lightView = glm::lookAt(
				position,
				position + kFaces[face].targetOffset,
				kFaces[face].up);
			outViewProjs[face] = lightProj * lightView;
		}
	}

public:
	Ref<Scene> m_Scene;
	Ref<RGFrameData> m_FrameData;
	Ref<RHIBuffer> m_LightViewProjUBO;
	Ref<RHIDescriptorSet> m_ShadowPassDescriptorSet;
	RGTextureHandle m_ShadowMapDepth;
	RGTextureHandle m_ShadowVis;
	Ref<RHIPipeline> m_ScenePipeline;
	Ref<RHIShader> m_ShadowMapDepthShader;

	uint32_t m_Width = 1920;
	uint32_t m_Height = 1080;
	uint32_t m_ShadowSize = 2048;
};
REGISTER_RENDER_PASS(LocalShadowMapPass, "LocalShadowMap", "Base", 10, true)

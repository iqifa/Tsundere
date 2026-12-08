#pragma once
#include<Pipeline/Passes/ForwardMeshRenderer.h>
#include<Pipeline/RenderPassRegistry.h>
#include<Platform/RenderAPIConfig.h>
#include<array>
#ifdef RenderAPI_OpenGL
#include<GL/glew.h>
#endif



class ShadowMapPass :public RenderGraphPass {
public:
	static constexpr uint32_t kMaxShadowSlots = RGFrameData::MaxShadowSlots;
	// 256-byte stride satisfies both Vulkan minUniformBufferOffsetAlignment and
	// OpenGL GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT for dynamic UBO bindings.
	static constexpr uint32_t kViewUBOStride = 256;

	ShadowMapPass(Ref<Scene> scene, Ref<RGFrameData> frameData)
		: m_Scene(scene), m_FrameData(frameData) {


		m_LightViewProjUBO = RHIBuffer::Create(BufferDesc{ kMaxShadowSlots * kViewUBOStride, BufferUsage::Uniform, true, nullptr });
		m_FrameUBO = RHIBuffer::Create(BufferDesc{ sizeof(FramData), BufferUsage::Uniform, true, nullptr });

		m_ShadowMapDepthShader = RHIShader::Create("res/shaders/ShadowMapDepth.shader");

		

		
		
		m_ShdowPassDescriptSet = RHIDescriptorSet::Create();

		if (m_ShdowPassDescriptSet){
			m_ShdowPassDescriptSet->BindUniformBuffer(0, m_LightViewProjUBO, sizeof(ViewUBO));
			m_ShdowPassDescriptSet->MarkBindingAsDynamic(0);
		}
		else {
			Error_Core("[ShadowMapPass]:m_ShdowPassDescriptSet is Null");
		}
	}
	const char* GetName() const override { return "ShadowMap"; }


	void Setup(RenderGraphBuilder& builder) override{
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

			m_ScenePipelineDesc.descriptorSets = { m_ShdowPassDescriptSet };
			PipelineDesc scenePipeDesc;
			scenePipeDesc.descriptorSets = { m_ShdowPassDescriptSet };
			scenePipeDesc.vertexLayout = sceneLayout;
			scenePipeDesc.pushConstantSize = sizeof(DrawPushConstants);
			scenePipeDesc.shader = m_ShadowMapDepthShader;
			scenePipeDesc.topology = PrimitiveTopology::Triangles;
			scenePipeDesc.cullMode = CullMode::None;
			scenePipeDesc.depthTest = true;
			scenePipeDesc.depthWrite = true;
			scenePipeDesc.srcBlend = BlendFactor::One;
			scenePipeDesc.dstBlend = BlendFactor::Zero;

			m_ScenePipeline = builder.CreatePipeline(m_ShadowMapDepthShader, sceneLayout, &scenePipeDesc);
		}
	}


	void Execute(RenderGraphContext& context)override
	{
		if (!m_FrameData) return;
		auto& cmd = context.GetCmd();

		m_FrameData->DirectionalCascades = {};
		m_FrameData->ShadowedDirectional = entt::null;
		m_FrameData->HasShadowMap = false;
		m_FrameData->ShadowSlots.clear();
		m_FrameData->LightShadowSlot.clear();
		if (!m_Scene || !m_ScenePipeline || !m_ShdowPassDescriptSet) return;

		cmd.SetDepthTest(true);
		cmd.SetDepthFunc(CompareOp::Less);

#ifdef RenderAPI_OpenGL
		// Match Vulkan: shadow depth is 0 at the near plane and 1 at the far plane.
		glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
		glEnable(GL_SCISSOR_TEST);
#endif

		std::vector<glm::mat4> lightViewProjs;
		lightViewProjs.reserve(kMaxShadowSlots);

		// Reserve the sun's four tiles before assigning point faces and spot lights.
		glm::vec3 sunDirection(0.f);
		if (currentcamera && currentcamera->getNear() < m_ShadowDistance)
		{
			for (auto [id, transform, light] : m_Scene->m_Registry.view<const Component::Transform, const Component::Light>().each())
			{
				if (!m_Scene->IsActive(id) || light.type != Light::LightType::Directional)
					continue;
				m_FrameData->ShadowedDirectional = id;
				m_FrameData->LightShadowSlot[static_cast<uint32_t>(id)] = 0;
				sunDirection = Component::LightDirection(transform);
				lightViewProjs.resize(DirectionalCSM::Count);
				break;
			}
		}

		for (auto [lightID, transform, light] : m_Scene->m_Registry.view<Component::Transform, Component::Light>().each())
		{
			if (!m_Scene->IsActive(lightID)) continue;
			if (lightID == m_FrameData->ShadowedDirectional) continue;
			const uint32_t entityKey = static_cast<uint32_t>(lightID);
			if (lightViewProjs.size() >= kMaxShadowSlots)
			{
				m_FrameData->LightShadowSlot[entityKey] = -1;
				continue;
			}

			if (light.type == Light::LightType::Spot)
			{
				m_FrameData->LightShadowSlot[entityKey] = static_cast<int32_t>(lightViewProjs.size());

				lightViewProjs.push_back(BuildSpotViewProj(
					transform.Position,
					Component::LightDirection(transform),
					light.Params.Spot.OuterAngle,
					light.Params.Spot.Radius));
			}
			else if (light.type == Light::LightType::Point)
			{
				if (lightViewProjs.size() + 6 > kMaxShadowSlots)
				{
					m_FrameData->LightShadowSlot[entityKey] = -1;
					continue;
				}

				m_FrameData->LightShadowSlot[entityKey] = static_cast<int32_t>(lightViewProjs.size());

				std::array<glm::mat4, 6> pointVPs{};
				BuildPointViewProjs(
					transform.Position,
					light.Params.Attenuation.Radius,
					pointVPs);
				for (const glm::mat4& vp : pointVPs)
					lightViewProjs.push_back(vp);
			}
			else
			{
				// Directional (handled by CSM) and Area are skipped here.
				m_FrameData->LightShadowSlot[entityKey] = -1;
			}
		}

		if (lightViewProjs.empty())
		{
#ifdef RenderAPI_OpenGL
			glDisable(GL_SCISSOR_TEST);
			glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
#endif
			return;
		}

		const uint32_t slotCount = static_cast<uint32_t>(lightViewProjs.size());
		uint32_t tilesPerRow = 1;
		while (tilesPerRow * tilesPerRow < slotCount && tilesPerRow < 4)
			++tilesPerRow;
		const uint32_t tileSize = m_ShadowSize / tilesPerRow;
		const float invAtlasSize = 1.0f / static_cast<float>(m_ShadowSize);

		if (m_FrameData->ShadowedDirectional != entt::null)
		{
			auto& csm = m_FrameData->DirectionalCascades;
			csm = DirectionalCSM::Fit(m_FrameData->Camera.View, m_FrameData->Camera.Projection,
				currentcamera->getNear(), glm::min(currentcamera->getFar(), m_ShadowDistance),
				sunDirection, tileSize, m_CasterMargin);
			std::copy(csm.viewProj.begin(), csm.viewProj.end(), lightViewProjs.begin());
		}

		for (uint32_t slot = 0; slot < slotCount; ++slot)
		{
			ViewUBO vbo{ lightViewProjs[slot] };
			m_LightViewProjUBO->Upload(&vbo, sizeof(ViewUBO), slot * kViewUBOStride);
		}

		m_ShadowMapDepthShader->Bind();
		if (m_ShdowPassDescriptSet)
		{
			m_ShdowPassDescriptSet->Reset();
			m_ShdowPassDescriptSet->BindUniformBuffer(0, m_LightViewProjUBO, sizeof(ViewUBO));
			m_ShdowPassDescriptSet->Apply(0);
		}

		cmd.BindPipeline(m_ScenePipeline);

		struct Caster { Ref<RHIMesh> mesh; glm::mat4 model; };
		std::vector<Caster> casters;
		ForwardMeshRenderer::VisitReadyMeshes(*m_Scene, *m_FrameData,
			[&](const Ref<RHIMesh>& mesh, const Ref<Engine::Material>& material,
				const glm::mat4& model, const glm::mat4&)
			{
				if (!material->GetShader()->GetReflection().Transparent)
					casters.push_back({mesh, model});
			});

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
			if (m_FrameData->ShadowedDirectional != entt::null && slot < DirectionalCSM::Count)
				m_FrameData->DirectionalCascades.atlasUV[slot] = slotInfo.AtlasUV;
			m_FrameData->ShadowSlots.push_back(slotInfo);
			m_FrameData->HasShadowMap = true;

			const uint32_t dynamicOffset = slot * kViewUBOStride;

			cmd.BindDescriptorSet(m_ShdowPassDescriptSet, 0, &dynamicOffset, 1);
			for (const auto& caster : casters)
			{
				PushDrawModel(cmd, caster.model, caster.model);
				caster.mesh->Draw(cmd);
			}
		}

		cmd.SetViewport({ 0.0f, 0.0f, static_cast<float>(m_ShadowSize), static_cast<float>(m_ShadowSize), 0.0f, 1.0f });
		cmd.SetScissor({ 0, 0, m_ShadowSize, m_ShadowSize });

#ifdef RenderAPI_OpenGL
		glDisable(GL_SCISSOR_TEST);
		glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
#endif
	}


	void SetViewportSize(uint32_t width, uint32_t height)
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

	struct ViewUBO {
		glm::mat4 LightviewProj;
	};


	struct FramData {
		glm::mat4 model_mat;
	};

	Ref<Scene> m_Scene;
	Ref<RGFrameData> m_FrameData;
	Ref<RHIBuffer> m_LightViewProjUBO;




	RGTextureHandle m_Depth;
	Ref<RHIBuffer> m_DrawUBO;
	Ref<RHIBuffer> m_FrameUBO;
	Ref<RHIDescriptorSet> m_ShdowPassDescriptSet;
	Ref<RHITexture2D> m_DefaultTex;
	RGTextureHandle m_ShadowMapDepth;
	RGTextureHandle m_ShadowVis;

	Ref<RHIPipeline> m_ScenePipeline;


	uint32_t m_Width = 1920;
	uint32_t m_Height = 1080;
	uint32_t m_ShadowSize = 2048;
	float m_ShadowDistance = 50.0f;
	float m_CasterMargin = 40.0f;

	int m_FrameCount = 0;
	glm::mat4 m_PrevViewProjMatrix = glm::mat4(1.0f);
	Ref<RHIShader> m_ShadowMapDepthShader;

	PipelineDesc m_ScenePipelineDesc;
};
REGISTER_RENDER_PASS(ShadowMapPass, "ShadowMap", "Base", 10, true)

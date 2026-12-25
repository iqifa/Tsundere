#pragma once
#include "Pipeline/Passes/PassCommon.h"
#include "Scene/Vertex.h"
#include "Scene/LocalLights.h"
#include "Core/MaterialLibrary.h"
#include <cstddef>
#include <algorithm>
#include <unordered_map>

// Draws material shaders using the selected pass interface.
class ForwardMeshRenderer
{
public:
	struct Textures
	{
		RHITexture2D* shadow = nullptr;
		RHITexture2D* opaqueColor = nullptr;
		RHITexture2D* opaqueDepth = nullptr;
		RHITexture2D* ao = nullptr;
		Ref<RHITextureCube> iblPrefilter;
		Ref<RHITextureCube> iblIrradiance;
		RHITexture2D* iblBrdfLUT = nullptr;
		RHITexture2D* localShadow = nullptr;
		RHITexture2D* surfelProbes = nullptr;
		Ref<RHIBuffer> surfelFeedback;
		Ref<RHIBuffer> passUniforms; // Optional replacement for the geometry frame block.
		Ref<RHIBuffer> passLights;
		Ref<RHITextureCube> sceneSky;
	};

	explicit ForwardMeshRenderer(bool gbuffer = false) : m_GBuffer(gbuffer)
	{
		m_CameraUBO = RHIBuffer::Create(BufferDesc{ sizeof(CameraUBO), BufferUsage::Uniform, true, nullptr });
		if (m_GBuffer)
		{
			const GBufferDrawUBO withoutNormal{ 0, {} };
			const GBufferDrawUBO withNormal{ 1, {} };
			m_FrameUBO = RHIBuffer::Create(BufferDesc{
				sizeof(GBufferDrawUBO), BufferUsage::Uniform, true, &withoutNormal });
			m_NormalMapUBO = RHIBuffer::Create(BufferDesc{
				sizeof(GBufferDrawUBO), BufferUsage::Uniform, true, &withNormal });
		}
		else
		{
			m_FrameUBO = RHIBuffer::Create(BufferDesc{ sizeof(GeometryFrameUBO), BufferUsage::Uniform, true, nullptr });
			m_CascadeUBO = RHIBuffer::Create({ sizeof(DirectionalCSM::Uniforms), BufferUsage::Uniform, true, nullptr });
			m_LocalShadowUBO = RHIBuffer::Create({ sizeof(LocalShadowUniforms), BufferUsage::Uniform, true, nullptr });
		}

		// 创建默认纹理
		unsigned char white[4] = { 255, 255, 255, 255 };
		m_DefaultTex = RHITexture2D::Create({ 1, 1, Format::RGBA8_UNORM, FilterMode::Linear, FilterMode::Linear,
											 WrapMode::ClampToEdge, WrapMode::ClampToEdge, false, white });
		TextureCubeDesc defaultCubeDesc;
		defaultCubeDesc.size = 1;
		defaultCubeDesc.format = Format::RGBA16F;
		defaultCubeDesc.mipLevels = 1;
		defaultCubeDesc.usage = TextureUsage::Sampled | TextureUsage::Storage;
		m_DefaultCube = RHITextureCube::Create(defaultCubeDesc);
	}

	void PrepareDefaultCube(RHICommandBuffer& cmd)
	{
		if (m_DefaultCube && !m_DefaultCubePrepared)
		{
			cmd.PrepareCubeMapForSampling(m_DefaultCube.get());
			m_DefaultCubePrepared = true;
		}
	}

	void ConfigurePipeline(PipelineDesc desc)
	{
		desc.vertexLayout.stride = sizeof(Vertex);
		desc.vertexLayout.attributes = {
			{ 0, VertexFormat::Float3, offsetof(Vertex, Position) },
			{ 1, VertexFormat::Float3, offsetof(Vertex, Normal) },
			{ 2, VertexFormat::Float2, offsetof(Vertex, TexCoords) },
			{ 3, VertexFormat::Float3, offsetof(Vertex, Tangent) },
			{ 4, VertexFormat::Float3, offsetof(Vertex, Bitangent) },
			{ 5, VertexFormat::Int4,   offsetof(Vertex, m_BoneIDs) },
			{ 6, VertexFormat::Float4, offsetof(Vertex, m_Weights) },
		};
		if (m_PipelineDesc.renderingSignature.sampleCount != desc.renderingSignature.sampleCount ||
			m_PipelineDesc.renderingSignature.colorFormats != desc.renderingSignature.colorFormats ||
			m_PipelineDesc.renderingSignature.depthFormat != desc.renderingSignature.depthFormat ||
			m_PipelineDesc.depthWrite != desc.depthWrite ||
			m_PipelineDesc.depthOp != desc.depthOp)
		{
			m_ShaderStates.clear();
			m_RejectedShaders.clear();
		}
		m_PipelineDesc = std::move(desc);
	}

	void UploadCamera(const RGFrameData& frameData, bool stableProjection)
	{
		const auto& frameCamera = frameData.Camera;
		CameraUBO camera;
		camera.jitteredViewProj = stableProjection ? frameCamera.ViewProj : frameCamera.JitteredViewProj;
		camera.viewProj = frameCamera.ViewProj;
		camera.prevViewProj = frameCamera.PrevViewProj;
		m_CameraUBO->Upload(&camera, sizeof(camera));
	}

	void UploadFrame(Scene& scene, const RGFrameData& frameData, RHITexture2D* shadowTex,
		bool stableProjection = false, RHITexture2D* localShadowTex = nullptr)
	{
		UploadCamera(frameData, stableProjection);
		if (m_GBuffer)
			return;
		if (m_ShadowTLAS != frameData.ShadowTLAS || m_ShadowSampling != frameData.ShadowSampling)
		{
			m_ShaderStates.clear();
			m_RejectedShaders.clear();
			m_ShadowTLAS = frameData.ShadowTLAS;
			m_ShadowSampling = frameData.ShadowSampling;
		}
		const auto shadowedDirectional = shadowTex ? frameData.ShadowedDirectional : entt::null;
		const auto& cascades = frameData.DirectionalCascades;
		m_CascadeUBO->Upload(&cascades, sizeof(cascades));
		std::vector<entt::entity> lightEntities;
		auto localLights = GatherLocalLights(scene, true, shadowedDirectional, &lightEntities);
		const auto localShadows = frameData.BuildLocalShadowUniforms(lightEntities, localShadowTex != nullptr);
		m_LocalShadowUBO->Upload(&localShadows, sizeof(localShadows));
		// A zero-intensity sentinel keeps the descriptor valid for empty scenes.
		if (localLights.empty()) localLights.push_back({});
		const uint32_t lightBytes = static_cast<uint32_t>(localLights.size() * sizeof(LocalLightData));
		if (!m_LocalLights || m_LocalLights->GetSize() != lightBytes)
			m_LocalLights = RHIBuffer::Create({lightBytes, BufferUsage::Storage, true, localLights.data()});
		else m_LocalLights->Upload(localLights.data(), lightBytes);
		glm::vec3 lightDir = glm::vec3(-0.5f, -1.0f, -0.5f);
		glm::vec3 lightColor = glm::vec3(0.0f);
		float ambientStrength = 0.0f;
		glm::vec3 viewPos = currentcamera->getpos();

		for (auto [entityID, transform, dl] : scene.m_Registry.view<const Component::Transform, const Component::Light>().each())
		{
			if (!scene.IsActive(entityID)) continue;
			if (dl.type != Component::Light::LightType::Directional)
				continue;
			lightDir = Component::LightDirection(transform);
			lightColor = dl.Color * dl.Intensity;
			ambientStrength = frameData.RasterDirectOnly ? 0.f : dl.Ambient;
			break;
		}

		GeometryFrameUBO fubo{};
		fubo.lightDir = glm::vec4(lightDir, 0.0f);
		fubo.lightColor = glm::vec4(lightColor, 0.0f);
		fubo.ambientStrength = ambientStrength;
		const bool iblReady = !frameData.RasterDirectOnly && frameData.IBLEnabled && frameData.IBL.IsBaked();
		const auto& iblMaps = frameData.IBL.GetMaps();
		fubo.iblIntensity = iblReady ? frameData.IBLIntensity : 0.0f;
		fubo.iblMaxLod = iblReady && iblMaps.prefilteredMipLevels > 0
			? static_cast<float>(iblMaps.prefilteredMipLevels - 1u) : 0.0f;
		fubo.iblDiffuseWeight = frameData.IBLDiffuseWeight;
		fubo.viewPos = glm::vec4(viewPos, 0.0f);
		fubo.u_LightViewProj = glm::mat4(1.f);
		if (shadowedDirectional != entt::null && cascades.farDepth.w > 0.0f)
		{
			// Legacy single-map material shaders still address the first cascade in atlas coordinates.
			const glm::vec4& uv = cascades.atlasUV[0];
			glm::mat4 toAtlas(1.f);
			toAtlas[0][0] = uv.x;
			toAtlas[1][1] = uv.y;
			toAtlas[3][0] = 2.f * uv.z + uv.x - 1.f;
			toAtlas[3][1] = 2.f * uv.w + uv.y - 1.f;
			fubo.u_LightViewProj = toAtlas * cascades.viewProj[0];
			fubo.u_ShadowMapEnabled = 1;
		}
		fubo.u_ShadowMapSize = shadowTex ? glm::vec2(shadowTex->GetWidth(), shadowTex->GetHeight()) : glm::vec2(1.f);
		fubo.u_LightSize = 50.0f;
		fubo.iblSpecularWeight = frameData.IBLSpecularWeight;
		fubo.hasNormalMap = 0;
		m_FrameUBO->Upload(&fubo, sizeof(fubo));
	}

	void BindFrameDescriptors(RHIDescriptorSet& descriptors) const
	{
		if (m_CascadeUBO) descriptors.BindUniformBuffer(0, m_CascadeUBO);
		descriptors.BindUniformBuffer(1, m_FrameUBO);
		descriptors.BindUniformBuffer(2, m_CameraUBO);
	}

	const Ref<RHITexture2D>& DefaultTexture() const { return m_DefaultTex; }

	void Draw(RHICommandBuffer& cmd, RHIMesh& mesh, const Ref<Engine::Material>& material,
		const glm::mat4& model, const glm::mat4& prevModel, const Textures& textures)
	{
		ShaderState* state = GetShaderState(material->GetShader(), textures);
		if (!state)
			return;
		cmd.BindPipeline(state->pipeline);
		material->ApplyToShader(state->shader);
		BindMaterialDescriptors(*state, material, textures);
		if (state->hasDescriptors)
			cmd.BindDescriptorSet(state->descriptors, 0);
		if (!state->shader->GetReflection().PushConstants.empty())
			PushDrawModel(cmd, model, prevModel);
		mesh.Draw(cmd);
	}

	// The first draw after an asynchronous import can be the G-buffer itself
	// when the inspector is closed and the depth prepass is disabled.
	static void EnsureMaterialSlots(Component::MeshRender& renderer, size_t count)
	{
		auto& slots = renderer.materials;
		const size_t oldCount = slots.size();
		if (oldCount < count)
			slots.resize(count);
		bool changed = false;
		for (size_t i = 0; i < count; ++i)
		{
			if (slots[i])
				continue;
			slots[i] = oldCount && slots[0] && slots[0]->GetName() != "ModelPreview"
				? slots[0] : Engine::MaterialLibrary::CreateModelDefault(static_cast<int>(i));
			changed = true;
		}
		if (changed)
			SceneChanges::NotifyMaterialAssignment();
	}

	template<typename Visitor>
	static bool VisitReadyMeshes(Scene& scene, const RGFrameData& frameData, Visitor&& visit)
	{
		bool hadReadyMesh = false;
		for (auto [id, transform, renderer] : scene.m_Registry.view<Transform, MeshRender>().each())
		{
			if (!scene.IsActive(id) || renderer.ModelPath.empty())
				continue;
			const auto model = My_map::GetModel(renderer.ModelPath);
			if (!model || model->meshes.empty())
				continue;

			EnsureMaterialSlots(renderer, model->meshes.size());

			const glm::mat4 current = transform.GetTransform();
			const glm::mat4 previous = frameData.PreviousModel(id, current);
			for (size_t i = 0; i < model->meshes.size(); ++i)
			{
				auto& mesh = model->meshes[i];
				if (!mesh.Active || !mesh.IsGPUReady())
					continue;
				hadReadyMesh = true;
				const auto& material = renderer.materials[i];
				if (material && material->GetShader())
					visit(renderer.DrawMesh(i, mesh), material, current, previous);
			}
		}
		return hadReadyMesh;
	}

private:
	struct GBufferDrawUBO
	{
		int32_t hasNormalMap;
		int32_t padding[3];
	};
	bool m_GBuffer;

	struct MaterialUBOEntry
	{
		Ref<RHIBuffer> buffer;
		std::vector<char> bytes;
	};

	struct MaterialBlockState
	{
		Ref<RHIBuffer> defaultMaterialUBO;
		std::unordered_map<const Engine::Material*, MaterialUBOEntry> materialUBOs;
		uint32_t materialBlockSize = 0;
	};

	struct ShaderState
	{
		Ref<RHIShader> sourceShader;
		Ref<RHIShader> shader;
		Ref<RHIPipeline> pipeline;
		Ref<RHIDescriptorSet> descriptors;
		std::unordered_map<uint32_t, MaterialBlockState> materialBlocks;
		bool hasDescriptors = false;
	};

	ShaderState* GetShaderState(const Ref<RHIShader>& shader, const Textures& textures)
	{
		if (auto it = m_ShaderStates.find(shader.get()); it != m_ShaderStates.end())
			return &it->second;
		if (m_RejectedShaders.find(shader.get()) != m_RejectedShaders.end())
			return nullptr;

		const ShaderReflection& reflection = shader->GetReflection();
		const ShaderBlock* frameBlock = reflection.FindUniformBlock(1);
		const ShaderBlock* cameraBlock = reflection.FindUniformBlock(2);
        const auto memberAt = [](const ShaderBlock* block, uint32_t offset, const char* type) {
            if (!block) return true;
            return std::any_of(block->Members.begin(), block->Members.end(), [&](const auto& member) {
                return member.Offset == offset && member.Type == type;
            });
        };
        const ShaderBlock* push = reflection.PushConstants.empty() ? nullptr : &reflection.PushConstants[0];
		const bool validStorage = std::all_of(reflection.StorageBlocks.begin(), reflection.StorageBlocks.end(),
			[&](const ShaderBlock& block) {
				if (!m_GBuffer && reflection.Transparent && block.Set == 0 && block.Binding == 28 &&
					block.Name == "SurfelProbeUsage" && !reflection.FindUniformBlock(28))
					return block.Members.size() == 1 && block.Members[0].ArrayStride == sizeof(uint32_t);
				return !m_GBuffer && block.Set == 0 && block.Binding == 4 && block.Name == "ForwardLocalLights" &&
					!reflection.FindUniformBlock(4) && block.Members.size() == 1 &&
					block.Members[0].Offset == 0 && block.Members[0].ArrayStride == sizeof(LocalLightData);
			});
		const bool validLayout = (m_GBuffer ? (!frameBlock || frameBlock->Size == sizeof(GBufferDrawUBO))
			: (frameBlock && frameBlock->Size == (textures.passUniforms ? textures.passUniforms->GetSize() : sizeof(GeometryFrameUBO)))) &&
			(m_GBuffer ? (!cameraBlock || cameraBlock->Size == sizeof(CameraUBO))
			 : (cameraBlock && cameraBlock->Size == sizeof(CameraUBO))) &&
			((m_GBuffer && reflection.PushConstants.empty()) ||
			 (!reflection.PushConstants.empty() && reflection.PushConstants[0].Size == sizeof(DrawPushConstants))) &&
			validStorage && reflection.StorageImages.empty() &&
            memberAt(cameraBlock, 0, "mat4") && memberAt(cameraBlock, 64, "mat4") &&
            memberAt(cameraBlock, 128, "mat4") && memberAt(push, 0, "mat4") && memberAt(push, 64, "mat4") &&
            (!m_GBuffer || memberAt(frameBlock, 0, "int"));
		if (!validLayout)
		{
			Error_Core("ForwardMeshRenderer: material shader '{}' does not implement the pass camera/frame/push-constant interface", shader->GetPath());
			m_RejectedShaders.emplace(shader.get(), shader);
			return nullptr;
		}

		ShaderState state;
		state.sourceShader = shader;
		state.shader = m_ShadowTLAS && reflection.FindStorageBlock(4) && reflection.FindUniformBlock(7)
			? RHIShader::CreateRayShadowVariant(shader->GetPath(), m_ShadowSampling && !reflection.Transparent) : shader;
		state.hasDescriptors = !reflection.UniformBlocks.empty() || !reflection.SampledImages.empty() || !reflection.StorageBlocks.empty();
		state.descriptors = RHIDescriptorSet::Create();
		if (!state.descriptors)
			return nullptr;
		BindDeclaredFrameDescriptors(state, textures);
		for (const auto& block : reflection.UniformBlocks)
		{
			if (!m_GBuffer && block.Set == 0 && block.Binding == 0 &&
				block.Name == "PerPass_DirectionalCSM" && block.Size == sizeof(DirectionalCSM::Uniforms))
				continue;
			if (!m_GBuffer && block.Set == 0 && block.Binding == 7 &&
				block.Name == "PerPass_LocalShadows" && block.Size == sizeof(LocalShadowUniforms))
				continue;
			if (block.Set == 0 && (block.Binding == 1 || block.Binding == 2))
				continue;
			if (block.Set != 0 || block.Binding < 3 || block.Size == 0)
			{
				Error_Core("ForwardMeshRenderer: material shader '{}' has an unsupported uniform block binding", shader->GetPath());
				m_RejectedShaders.emplace(shader.get(), shader);
				return nullptr;
			}
			auto& materialBlock = state.materialBlocks[block.Binding];
			materialBlock.materialBlockSize = block.Size;
			std::vector<char> zero(block.Size, 0);
			materialBlock.defaultMaterialUBO = RHIBuffer::Create(BufferDesc{
				block.Size, BufferUsage::Uniform, true, zero.data() });
			state.descriptors->BindUniformBuffer(block.Binding, materialBlock.defaultMaterialUBO);
		}
		for (const auto& image : reflection.SampledImages)
		{
			const bool isSampler2D = image.Type == "sampler2D";
			const bool isSamplerCube = image.Type == "samplerCube";
			if (image.Set != 0 || image.Binding < 10 || (!isSampler2D && !isSamplerCube) ||
                reflection.FindUniformBlock(image.Binding) || reflection.FindStorageBlock(image.Binding) ||
				(!reflection.Transparent && IsSceneTexture(image.Name)))
			{
				Error_Core("ForwardMeshRenderer: material shader '{}' has an unsupported sampler", shader->GetPath());
				m_RejectedShaders.emplace(shader.get(), shader);
				return nullptr;
			}
			if (isSamplerCube)
				state.descriptors->BindCubeMap(image.Binding, m_DefaultCube, image.Binding);
			else
				state.descriptors->BindTexture(image.Binding, m_DefaultTex, image.Binding);
		}
		// Vulkan freezes the descriptor layout when the pipeline is created.
		state.descriptors->Apply(0);
		PipelineDesc desc = m_PipelineDesc;
		desc.shader = state.shader;
		desc.pushConstantSize = reflection.PushConstants.empty() ? 0 : sizeof(DrawPushConstants);
		if (m_GBuffer)
		{
			// Encode per-material shading complexity in low Stencil bits:
			// Alpha-tested draws skip the opaque depth prepass.
			if (const auto* material = reflection.FindUniformBlock(3))
				for (const auto& member : material->Members)
					if (member.Name == "u_AlphaCutoff") desc.depthWrite = true;
			// 0x00 = Unlit/Sky, 0x01 = Simple Lit, 0x03 = Complex Lit.
			uint32_t stencilRef = 0x01;
			if (reflection.ShadingModel == DeferredShadingModel::Unlit)
				stencilRef = 0x00;
			else if (IsComplexShadingModel(reflection.ShadingModel))
				stencilRef = 0x03;
			desc.stencilTest = true;
			desc.frontStencil = { StencilOp::Keep, StencilOp::Replace, StencilOp::Keep, CompareOp::Always, 0xFF, 0x03, stencilRef };
			desc.backStencil = desc.frontStencil;
		}
		desc.descriptorSets.clear();
		if (state.hasDescriptors) desc.descriptorSets.push_back(state.descriptors);
		state.pipeline = RHIPipeline::Create(desc);
		if (!state.pipeline)
			return nullptr;
		auto [it, inserted] = m_ShaderStates.emplace(shader.get(), std::move(state));
		return &it->second;
	}

	Ref<RHIBuffer> AcquireMaterialUBO(ShaderState& shaderState, uint32_t binding, const Ref<Engine::Material>& mat)
	{
		auto& state = shaderState.materialBlocks.at(binding);
		if (state.materialBlockSize == 0)
			return nullptr;
		std::vector<char> packed;
		if (!mat || mat->PackMaterialBlock(shaderState.shader->GetReflection(), packed, binding) != state.materialBlockSize)
			return state.defaultMaterialUBO;
		auto& entry = state.materialUBOs[mat.get()];
		if (!entry.buffer || entry.bytes != packed)
		{
			if (!entry.buffer)
				entry.buffer = RHIBuffer::Create(BufferDesc{
					state.materialBlockSize, BufferUsage::Uniform, true, packed.data() });
			else
				entry.buffer->Upload(packed.data(), state.materialBlockSize);
			entry.bytes = std::move(packed);
		}
		return entry.buffer;
	}

    void BindDeclaredFrameDescriptors(ShaderState& state, const Textures& textures)
    {
        const auto& reflection = state.shader->GetReflection();
        if (m_ShadowTLAS && !reflection.AccelerationStructures.empty())
            state.descriptors->BindAccelerationStructure(22, m_ShadowTLAS);
        if (m_ShadowSampling && reflection.FindUniformBlock(23))
            state.descriptors->BindUniformBuffer(23, m_ShadowSampling);
        if (m_CascadeUBO && reflection.FindUniformBlock(0)) state.descriptors->BindUniformBuffer(0, m_CascadeUBO);
        if (reflection.FindUniformBlock(1)) state.descriptors->BindUniformBuffer(1, textures.passUniforms ? textures.passUniforms : m_FrameUBO);
        if (reflection.FindUniformBlock(2)) state.descriptors->BindUniformBuffer(2, m_CameraUBO);
        if (reflection.FindStorageBlock(4)) state.descriptors->BindStorageBuffer(4, textures.passLights ? textures.passLights : m_LocalLights);
        if (reflection.FindStorageBlock(28))
        {
            // A 1x1 texture disables probe lookups. Keep the mandatory
            // writable descriptor separate from read-only light storage.
            if (!m_EmptyFeedback)
                m_EmptyFeedback = RHIBuffer::Create({sizeof(uint32_t), BufferUsage::Storage, false, nullptr});
            state.descriptors->BindStorageBuffer(28, m_EmptyFeedback);
        }
        if (m_LocalShadowUBO && reflection.FindUniformBlock(7)) state.descriptors->BindUniformBuffer(7, m_LocalShadowUBO);
    }

	void BindMaterialDescriptors(ShaderState& state, const Ref<Engine::Material>& mat,
		const Textures& textures)
	{
		state.descriptors->Reset();
		BindDeclaredFrameDescriptors(state, textures);
		if (textures.surfelFeedback && state.shader->GetReflection().FindStorageBlock(28))
			state.descriptors->BindStorageBuffer(28, textures.surfelFeedback);
		if (m_GBuffer)
			for (const auto& image : state.shader->GetReflection().SampledImages)
				if (state.shader->GetReflection().FindUniformBlock(1) &&
					image.Name == "texture_normal1" && mat->GetTexture(image.Name))
					state.descriptors->BindUniformBuffer(1, m_NormalMapUBO);
		for (const auto& [binding, block] : state.materialBlocks)
			state.descriptors->BindUniformBuffer(binding, AcquireMaterialUBO(state, binding, mat));
		for (const auto& image : state.shader->GetReflection().SampledImages)
		{
			if (image.Type == "samplerCube")
			{
				Ref<RHITextureCube> cube = m_DefaultCube;
				if (image.Name == "u_SceneSky" && textures.sceneSky)
					cube = textures.sceneSky;
				else if (image.Name == "u_IBLPrefilter" && textures.iblPrefilter)
					cube = textures.iblPrefilter;
				else if (image.Name == "u_IBLIrradiance" && textures.iblIrradiance)
					cube = textures.iblIrradiance;
				state.descriptors->BindCubeMap(image.Binding, cube, image.Binding);
				continue;
			}
			RHITexture2D* texture = image.Name == "u_ShadowMap" && textures.shadow
				? textures.shadow : nullptr;
			if (image.Name == "u_LocalShadowMap")
				texture = textures.localShadow;
			else if (image.Name == "u_OpaqueColor")
				texture = textures.opaqueColor;
			else if (image.Name == "u_OpaqueDepth")
				texture = textures.opaqueDepth;
			else if (image.Name == "u_SurfelProbes")
				texture = textures.surfelProbes ? textures.surfelProbes : m_DefaultTex.get();
			else if (image.Name == "u_AO")
				texture = textures.ao;
			else if (image.Name == "u_IBLBrdfLUT")
				texture = textures.iblBrdfLUT;
			Ref<RHITexture2D> materialTexture = mat->GetTexture(image.Name);
			if (image.Name == "u_BaseColorMap" || image.Name == "texture_diffuse1")
				materialTexture = mat->GetBaseColorTexture();
			if (!texture && materialTexture && !IsSceneTexture(image.Name))
				texture = materialTexture.get();
			state.descriptors->BindTexture(image.Binding,
				texture ? texture : m_DefaultTex.get(), image.Binding);
		}
		state.descriptors->Apply(0);
	}

	struct GeometryFrameUBO
	{
		glm::vec4 lightDir;
		glm::vec4 lightColor;
		float ambientStrength;
		float iblIntensity;
		float iblMaxLod;
		float iblDiffuseWeight;
		glm::vec4 viewPos;
		glm::mat4 u_LightViewProj;
		int32_t hasNormalMap;
		int32_t u_ShadowMapEnabled;
		glm::vec2 u_ShadowMapSize;
		float u_LightSize;
		float iblSpecularWeight;
		int32_t _pad1[2];
	};

	Ref<RHIBuffer> m_CameraUBO;
	Ref<RHIBuffer> m_FrameUBO;
	Ref<RHIBuffer> m_CascadeUBO;
	Ref<RHIBuffer> m_ShadowSampling;
	Ref<RHIRayTracingScene> m_ShadowTLAS;
	Ref<RHIBuffer> m_LocalShadowUBO;
	Ref<RHIBuffer> m_NormalMapUBO;
	Ref<RHIBuffer> m_LocalLights;
	Ref<RHIBuffer> m_EmptyFeedback;
	Ref<RHITexture2D> m_DefaultTex;
	Ref<RHITextureCube> m_DefaultCube;
	bool m_DefaultCubePrepared = false;
	PipelineDesc m_PipelineDesc;
	std::unordered_map<const RHIShader*, ShaderState> m_ShaderStates;
	std::unordered_map<const RHIShader*, Ref<RHIShader>> m_RejectedShaders;
};

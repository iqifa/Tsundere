#include "PathTraceScene.h"

#include "Scene/Scene.h"
#include "Scene/LocalLights.h"
#include "Panels/MeshFilePath.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <type_traits>
#include <variant>
#include <limits>
#include <stdexcept>

using namespace PathTracing;

namespace
{

	using MaterialParameter = Engine::MaterialParameter;

	const MaterialParameter* FindParameter(const Engine::Material* material,
		std::initializer_list<const char*> names)
	{
		for (const char* name : names)
			if (const MaterialParameter* p = material->GetParameter(name))
				return p;
		return nullptr;
	}

	bool ReadColor(const MaterialParameter* p, glm::vec3& out)
	{
		if (!p)
			return false;
		if (const auto* v = p->Get<glm::vec4>()) { out = glm::vec3(*v); return true; }
		if (const auto* v = p->Get<glm::vec3>()) { out = *v; return true; }
		if (p->type == MaterialParameter::Type::Float)
			if (const auto* v = p->Get<float>()) { out = glm::vec3(*v); return true; }
		return false;
	}

	float ReadFloat(const MaterialParameter* p, float fallback)
	{
		if (!p)
			return fallback;
		if (const auto* v = p->Get<float>()) return *v;
		if (const auto* v = p->Get<int>()) return static_cast<float>(*v);
		return fallback;
	}

	template<typename T>
	void UploadArray(Ref<RHIBuffer>& buffer, uint32_t& capacity, const std::vector<T>& data)
	{
		const uint32_t count = static_cast<uint32_t>(std::max<size_t>(data.size(), 1));
		if (!buffer || capacity < count)
		{
			capacity = std::max(count, capacity * 2);
			buffer = RHIBuffer::Create(BufferDesc{ capacity * static_cast<uint32_t>(sizeof(T)),
				BufferUsage::Storage, true, nullptr });
		}
		if (!data.empty())
			buffer->Upload(data.data(), static_cast<uint32_t>(data.size() * sizeof(T)));
		else
		{
			T zero{};
			buffer->Upload(&zero, sizeof(T));
		}
	}
}

namespace PathTracing
{
	GPUMaterial ExtractMaterial(const Engine::Material* material)
	{
		GPUMaterial out;
		if (!material)
			return out;

		if (auto shader = material->GetShader(); shader && shader->GetReflection().Water)
		{
			auto coefficients = [&](const char* name, glm::vec3 value) {
				ReadColor(material->GetParameter(name), value);
				return glm::max(value, glm::vec3(0.0f));
			};
			out.type = MaterialWater;
			out.baseColor = glm::vec4(coefficients("u_WaterColor", {0.24f, 0.39f, 0.45f}), 1.0f);
			out.absorptionIOR = glm::vec4(coefficients("u_Absorption", {1.65f, 0.42f, 0.18f}),
				glm::max(1.001f, ReadFloat(material->GetParameter("u_IOR"), 1.333f)));
			out.scatteringWave = glm::vec4(coefficients("u_Scattering", {0.1f, 0.48f, 0.55f}),
				ReadFloat(material->GetParameter("u_WaveStrength"), 1.0f));
			return out;
		}

		glm::vec3 color(0.8f);
		if (ReadColor(FindParameter(material, { "u_BaseColor", "u_Color", "baseColor", "albedo", "color", "diffuseColor" }), color))
			out.baseColor = glm::vec4(glm::max(color, glm::vec3(0.0f)), 1.0f);

		glm::vec3 emissive(0.0f);
		ReadColor(FindParameter(material, { "u_EmissiveColor", "emission", "emissive" }), emissive);
		const float strength = ReadFloat(FindParameter(material, { "u_EmissiveStrength" }), 1.0f);
		out.emission = glm::vec4(glm::max(emissive * strength, glm::vec3(0.0f)), 0.0f);

		out.roughness = glm::clamp(ReadFloat(FindParameter(material, { "u_Roughness", "roughness" }), 0.5f), 0.0f, 1.0f);
		out.metallic = glm::clamp(ReadFloat(FindParameter(material, { "u_Metallic", "metallic" }), 0.0f), 0.0f, 1.0f);
		// Standard uses the continuous metallic/roughness BSDF.
		// Reserved flags word carries the cutout threshold as float bits.
		const float cutoff = glm::clamp(material->GetFloat("u_AlphaCutoff"), 0.0f, 1.0f);
		if (cutoff > 0.0f)
		{
			std::memcpy(&out.flags, &cutoff, sizeof(cutoff));
			if (const auto* p = material->GetParameter("u_BaseColor"))
				if (const auto* v = p->Get<glm::vec4>()) out.baseColor.a = v->a;
		}
		if (const auto* p = material->GetParameter("u_Tiling"))
			if (const auto* v = p->Get<glm::vec2>()) { out.tilingOffset.x = v->x; out.tilingOffset.y = v->y; }
		if (const auto* p = material->GetParameter("u_Offset"))
			if (const auto* v = p->Get<glm::vec2>()) { out.tilingOffset.z = v->x; out.tilingOffset.w = v->y; }
		return out;
	}
}

PathTraceScene::PathTraceScene(Backend backend)
	: m_Backend(backend)
	, m_Validator(std::make_unique<PTDirtyValidator>())
{
	BVHBuildSettings& settings = m_Geometry.GetSettings();
	settings.buildTrees = backend == Backend::SoftwareBVH;
	// 着色器遍历栈是定长数组：树深上限必须不超过它（见 BVH.glsl）
	settings.maxTLASDepth = std::min(settings.maxTLASDepth, ShaderTLASStack);
	settings.maxBLASDepth = std::min(settings.maxBLASDepth, ShaderBLASStack);

	if (backend == Backend::RayQuery)
	{
		m_RayTracing = RHIRayTracingScene::Create();
		if (!m_RayTracing)
		{
			m_Failed = true;
			m_Status = RHIRayTracingScene::GetUnsupportedReason();
		}
	}
}

PathTraceScene::~PathTraceScene() = default;

bool PathTraceScene::IsReady() const
{
	if (!m_Geometry.IsGPUReady() || !m_MaterialBuffer || !m_LightBuffer || !m_BaseColorBuffer)
		return false;
	return m_Backend == Backend::SoftwareBVH || (m_RayTracing && m_RayTracing->IsValid());
}

void PathTraceScene::SetTLASBuilder(BVHTLASBuilder builder)
{
	BVHBuildSettings& settings = m_Geometry.GetSettings();
	if (settings.tlasBuilder == builder)
		return;
	settings.tlasBuilder = builder;
	if (settings.buildTrees)
	{
		m_Geometry.InvalidateTLAS();
		m_ForceTLAS = true;
	}
}

void PathTraceScene::SetValidation(bool enabled, uint32_t interval)
{
	const bool enable = ValidationCompiled && enabled;
	// 关闭期间的修改不该被当成漏标：重新打开时从当前状态建立基线
	if (enable && !m_ValidationEnabled && m_Validator)
		m_Validator->Reset();
	m_ValidationEnabled = enable;
	m_ValidationInterval = std::max(interval, 1u);
}

uint64_t PathTraceScene::GetMissedNotificationTotal() const
{
	return m_Validator ? m_Validator->GetMissedTotal() : 0;
}

const std::string& PathTraceScene::GetLastValidationReport() const
{
	static const std::string kEmpty;
	return m_Validator ? m_Validator->GetLastReport() : kEmpty;
}

bool PathTraceScene::RebuildMaterialTable(const Scene& scene)
{
	// 0 = 默认材质。顺序确定（registry 遍历顺序），只有指针序列变了才算变化。
	std::vector<Ref<Engine::Material>> refs;
	std::unordered_map<Engine::Material*, unsigned int> index;
	refs.push_back(nullptr);
	for (auto [entity, meshrender] : scene.m_Registry.view<const Component::MeshRender>().each())
	{
		for (const auto& material : meshrender.materials)
		{
			if (!material || index.count(material.get()))
				continue;
			index[material.get()] = static_cast<unsigned int>(refs.size());
			refs.push_back(material);
		}
	}

	bool same = refs.size() == m_MaterialRefs.size();
	for (size_t i = 0; same && i < refs.size(); ++i)
		same = refs[i] == m_MaterialRefs[i];
	if (same)
		return false;
	m_MaterialRefs = std::move(refs);
	m_MaterialIndex = std::move(index);
	return true;
}

bool PathTraceScene::UpdateGeometry(const Scene& scene, UpdateInfo& info)
{
	m_Geometry.SetMaterialMap(&m_MaterialIndex);
	info.geometry = m_Geometry.UpdateIncremental(scene);
	m_Geometry.SetMaterialMap(nullptr);
	const BVHIncrementalResult& result = info.geometry;
	// Bit 0 is reserved for opaque raster shadow casters. PT uses 0xff
	// and continues to see every instance, including transparent materials.
	std::vector<uint8_t> masks;
	if (m_RayTracing)
	{
		for (const auto& mat : m_MaterialRefs)
			masks.push_back(mat && mat->GetShader() && mat->GetShader()->GetReflection().Transparent ? 0xfe : 0xff);
	}
	const bool masksChanged = masks != m_MaterialMasks;
	if (!result.Changed() && !masksChanged)
		return false;

	const BVHStats& stats = m_Geometry.GetStats();
	if (m_Backend == Backend::SoftwareBVH &&
		(stats.tlasDepth > ShaderTLASStack || stats.blasDepth > ShaderBLASStack))
	{
		// 构建器按设置钳了深度，这里只是防御：深度超出着色器栈就不能运行
		m_Status = "BVH deeper than the shader traversal stack";
		m_Failed = true;
	}

	// A material assignment can change an instance's shadow mask without changing its BLAS.
	if (result.uploadFailed && m_RayTracing)
	{
		m_Failed = true;
		m_Status = "ray scene geometry upload failed";
	}
	if (!result.uploadFailed && m_Backend == Backend::RayQuery && m_RayTracing &&
		(result.geometryChanged || result.instancesChanged || result.materialsPatched || masksChanged))
	{
		info.accelUpdated = true;
		if (!m_RayTracing->Update(m_Geometry.GetData(), m_Geometry.GetBLASKeys(),
			m_Geometry.GetBLASHints(), masks, m_Geometry.GetSkinningBatch()))
		{
			m_Failed = true;
			m_Status = "acceleration structure build failed";
		}
		else
			m_Geometry.CommitSkinning();
	}
	m_HasTransparent = std::find(masks.begin(), masks.end(), 0xfe) != masks.end();
	m_MaterialMasks = std::move(masks);
	++m_GeometryRevision;
	return true;
}

bool PathTraceScene::UpdateMaterials()
{
	std::vector<GPUMaterial> materials;
	std::vector<BaseColorSource> sources;
	std::unordered_map<const RHITexture2D*, glm::uvec4> textureLayouts;
	uint64_t texelCount = 0;
	materials.reserve(std::max<size_t>(m_MaterialRefs.size(), 1));
	for (const auto& material : m_MaterialRefs)
	{
		auto gpu = ExtractMaterial(material.get());
		if (auto texture = material ? material->GetBaseColorTexture() : nullptr)
		{
			auto [it, added] = textureLayouts.try_emplace(texture.get());
			if (added)
			{
				const uint32_t w = texture->GetWidth(), h = texture->GetHeight();
				const uint64_t count = (uint64_t(w) + 2) * (uint64_t(h) + 2);
				if (w == 0 || h == 0 || texelCount + count > std::numeric_limits<uint32_t>::max() / sizeof(glm::uvec2))
					throw std::runtime_error("PT base-color texture buffer exceeds the RHI buffer size limit");
				uint32_t flags = Engine::Material::BaseColorTextureFlags(texture.get());
				if (texture->GetWrapS() == WrapMode::Repeat) flags |= 4u;
				if (texture->GetWrapT() == WrapMode::Repeat) flags |= 8u;
				it->second = glm::uvec4(static_cast<uint32_t>(texelCount), w, h, flags);
				sources.push_back({ texture, glm::uvec4(static_cast<uint32_t>(texelCount), w + 2, h + 2, flags) });
				texelCount += count;
			}
			gpu.baseColorTexture = it->second;
		}
		materials.push_back(gpu);
	}
	if (materials.empty())
		materials.emplace_back();

	bool texturesSame = m_BaseColorBuffer && sources.size() == m_BaseColorSources.size();
	for (size_t i = 0; texturesSame && i < sources.size(); ++i)
		texturesSame = sources[i].texture == m_BaseColorSources[i].texture && sources[i].layout == m_BaseColorSources[i].layout;
	if (!texturesSame)
	{
		// GPU-only cache: no disk reload/readback, no descriptor-array texture limit.
		m_BaseColorBuffer = RHIBuffer::Create({ static_cast<uint32_t>(std::max<uint64_t>(texelCount, 1) * sizeof(glm::uvec2)),
			BufferUsage::Storage, false, nullptr });
		m_BaseColorSources = std::move(sources);
	}
	// Texture replacement also resets accumulation, even if dimensions are unchanged.
	const bool same = m_MaterialBuffer && materials.size() == m_Materials.size() &&
		std::memcmp(materials.data(), m_Materials.data(), materials.size() * sizeof(GPUMaterial)) == 0;
	if (same)
		return !texturesSame;
	m_HasWater = std::any_of(materials.begin(), materials.end(),
		[](const GPUMaterial& m) { return m.type == MaterialWater; });
	m_HasCutout = std::any_of(materials.begin(), materials.end(),
		[](const GPUMaterial& m) { return m.flags != 0u; });
	m_HasEmission = std::any_of(materials.begin(), materials.end(),
		[](const GPUMaterial& m) { return glm::any(glm::greaterThan(glm::vec3(m.emission), glm::vec3(0))); });
	m_Materials = std::move(materials);
	UploadArray(m_MaterialBuffer, m_MaterialCapacity, m_Materials);
	return true;
}

bool PathTraceScene::UpdateLights(const Scene& scene)
{
	std::vector<GPULight> lights;
    for (const auto& light : GatherLocalLights(scene, true))
        lights.push_back({light.directionAmbient, light.colorIntensity, light.positionType, light.params});

	const bool same = m_LightBuffer && lights.size() == m_Lights.size() &&
		(lights.empty() || std::memcmp(lights.data(), m_Lights.data(), lights.size() * sizeof(GPULight)) == 0);
	if (same)
		return false;
	m_HasActiveLights = std::any_of(lights.begin(), lights.end(),
		[](const GPULight& light) { return light.colorIntensity.w > 0.0f; });
	m_Lights = std::move(lights);
	UploadArray(m_LightBuffer, m_LightCapacity, m_Lights);
	++m_LightRevision;
	return true;
}

void PathTraceScene::RefreshStatus()
{
	if (m_Failed)
		return;
	const BVHStats& s = m_Geometry.GetStats();
	m_Status = std::to_string(s.instanceCount) + " instances, " + std::to_string(s.meshCount) +
		" meshes, " + std::to_string(s.triangleCount) + " triangles, " +
		std::to_string(m_Materials.size()) + " materials, " + std::to_string(m_Lights.size()) + " lights";
}

bool PathTraceScene::Update(const Scene& scene, bool shadowsOnly)
{
	using SceneChanges::Bit;
	using SceneChanges::Category;
	if (m_Failed)
		return false;

	// 换了场景对象 / 场景被整体替换（加载）：全部类别视为脏
	const bool sceneSwapped = !m_HasSeen || m_LastScene != &scene || m_LastSceneRevision != scene.Revision;
	if (sceneSwapped)
	{
		m_LastScene = &scene;
		m_LastSceneRevision = scene.Revision;
		if (m_Validator)
			m_Validator->Reset();
	}

	// ---- 开发期校验：在读取 / 消费版本号之前（自愈会补发通知，下面就能看到）----
	uint32_t missed = 0;
#if ENABLE_PT_DIRTY_VALIDATION
	if (m_ValidationEnabled && m_Validator)
	{
		if (m_ValidationCountdown == 0)
		{
			missed = m_Validator->Check(scene).missedMask;
			m_ValidationCountdown = m_ValidationInterval;
		}
		--m_ValidationCountdown;
	}
#endif

	// ---- 取快照后再处理：处理期间发生的修改让版本继续前进，下一帧照常看到 ----
	const SceneChanges::Versions now = SceneChanges::Snapshot();
	uint32_t dirty = sceneSwapped ? SceneChanges::AllCategories : now.ChangedSince(m_Seen);
	if (m_ForceTLAS)
		dirty |= Bit(Category::InstanceTransform);   // 走实例 / TLAS 路径
	m_ForceTLAS = false;
	if (!shadowsOnly)
	{
		dirty |= m_PendingShading;
		m_PendingShading = 0;
	}
	m_Seen = now;
	m_HasSeen = true;
	if (dirty == 0)
		return false;   // 静态场景：不扫描任何东西

	const auto start = std::chrono::steady_clock::now();
	UpdateInfo info;
	info.dirtyMask = dirty;
	info.missedMask = missed;

	// 材质表依赖哪些实体 / 槽位在场景里
	bool tableChanged = false;
	if (dirty & (Bit(Category::InstanceSet) | Bit(Category::MaterialAssignment)))
		tableChanged = RebuildMaterialTable(scene);

	bool changed = false;
	if ((dirty & SceneChanges::GeometryCategories) || tableChanged)
		changed |= UpdateGeometry(scene, info);
	if (shadowsOnly)
	{
		m_PendingShading |= dirty & (Bit(Category::MaterialParameters) | Bit(Category::Lights));
		if (tableChanged) m_PendingShading |= Bit(Category::MaterialParameters);
	}
	else
	{
		if (tableChanged || (dirty & Bit(Category::MaterialParameters)) || !m_MaterialBuffer)
			changed |= info.materialsUploaded = UpdateMaterials();
		if ((dirty & Bit(Category::Lights)) || !m_LightBuffer)
			changed |= info.lightsUploaded = UpdateLights(scene);
	}

	if (changed) ++m_LightingRevision;
	if (info.materialsUploaded || info.lightsUploaded || info.geometry.materialsPatched)
		++m_ShadingRevision;
	info.resetAccumulation = changed;
	info.cpuMilliseconds = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
	m_LastUpdate = info;
	RefreshStatus();
	return changed;
}

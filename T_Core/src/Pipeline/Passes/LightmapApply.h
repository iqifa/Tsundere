#pragma once
#include "Pipeline/Passes/PassCommon.h"
#include "Pipeline/PathTracing/PathTraceScene.h"
#include "Scene/LightmapBake.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <unordered_map>
#include <vector>

// Runs inside either opaque pass so MSAA, HDR, velocity and TAA use the same
// attachments and jitter as the base surface. All descriptors are private.
// Supports frustum-culled, distance-prioritized GPU LRU residency caching
// backed by on-demand disk streaming from .tlightmap.
class LightmapApply
{
    struct VertexData { glm::vec3 position; glm::vec2 atlasUV, materialUV; };
    struct Receiver { glm::vec4 diffuseScale, tilingOffset; glm::uvec4 flags; };
    struct DrawData
    {
        uint64_t meshID = 0, revision = 0;
        uint64_t gpuBytes = 0;
        uint64_t lastUsedFrame = 0;
        float lastPriority = 0.0f;
        Ref<RHIMesh> geometry;
        Ref<RHITexture2D> atlas, albedo;
        Ref<RHIBuffer> uniform;
        Ref<RHIDescriptorSet> descriptors;
        Receiver receiver{};
    };
    struct RetiredDraw
    {
        uint64_t retireFrame = 0;
        DrawData draw;
    };
    struct MeshBounds
    {
        uint64_t revision = 0;
        glm::vec3 min{ 0.0f };
        glm::vec3 max{ 0.0f };
        bool valid = false;
    };

    std::shared_ptr<const Lightmap::Data> m_Data;
    std::map<Lightmap::Key, DrawData> m_Draws;
    std::vector<RetiredDraw> m_Retired;
    std::unordered_map<uint64_t, MeshBounds> m_BoundsCache;
    Ref<RHIShader> m_Shader;
    Ref<RHIPipeline> m_Pipeline;
    RenderingSignature m_RenderingSignature;
    uint64_t m_FrameIndex = 0;
    uint64_t m_ResidentGpuBytes = 0;
    uint64_t m_GpuEvictions = 0;

    static constexpr uint64_t kRetireDelayFrames = 3;

    static VertexLayout Layout()
    {
        VertexLayout layout;
        layout.stride = sizeof(VertexData);
        layout.attributes = {{0, VertexFormat::Float3, offsetof(VertexData, position)},
                             {1, VertexFormat::Float2, offsetof(VertexData, atlasUV)},
                             {2, VertexFormat::Float2, offsetof(VertexData, materialUV)}};
        return layout;
    }

    static uint64_t EstimateAtlasGpuBytes(const Lightmap::Atlas& a)
    {
        const uint32_t cell = a.cell >= Lightmap::MinCell ? a.cell : Lightmap::DefaultCell;
        const uint64_t side = Lightmap::Side(a.triangles, cell);
        const uint64_t texBytes = side * side * 4ull;
        const uint64_t geoBytes = static_cast<uint64_t>(a.triangles) * 3ull * (sizeof(VertexData) + sizeof(uint32_t));
        return texBytes + geoBytes;
    }

    const MeshBounds& GetMeshBounds(const Mesh& mesh)
    {
        const uint64_t id = mesh.GeometryId.Get();
        auto& b = m_BoundsCache[id];
        if (b.valid && b.revision == mesh.GeometryRevision)
            return b;
        b.revision = mesh.GeometryRevision;
        if (mesh.vertices.empty())
        {
            b.min = b.max = glm::vec3(0.0f);
            b.valid = false;
            return b;
        }
        glm::vec3 lo(std::numeric_limits<float>::max());
        glm::vec3 hi(-std::numeric_limits<float>::max());
        for (const auto& v : mesh.vertices)
        {
            lo = (glm::min)(lo, v.Position);
            hi = (glm::max)(hi, v.Position);
        }
        b.min = lo;
        b.max = hi;
        b.valid = true;
        return b;
    }

    static bool TestFrustumAndPriority(const MeshBounds& bounds, const glm::mat4& mvp, float& outPriority)
    {
        if (!bounds.valid)
        {
            outPriority = 0.0f;
            return true;
        }
        bool allLeft = true, allRight = true, allBottom = true, allTop = true;
        bool allNear = true, allFar = true, allOrtho = true;
        float minW = std::numeric_limits<float>::max();
        float maxZ = std::numeric_limits<float>::lowest();
        for (int i = 0; i < 8; ++i)
        {
            const glm::vec3 corner(
                (i & 1) ? bounds.max.x : bounds.min.x,
                (i & 2) ? bounds.max.y : bounds.min.y,
                (i & 4) ? bounds.max.z : bounds.min.z);
            const glm::vec4 c = mvp * glm::vec4(corner, 1.0f);
            allLeft   &= (c.x < -c.w);
            allRight  &= (c.x >  c.w);
            allBottom &= (c.y < -c.w);
            allTop    &= (c.y >  c.w);
            allNear   &= (c.z > c.w);
            allFar    &= (c.z < 0.0f);
            allOrtho  &= (std::abs(c.w - 1.0f) < 1e-4f);
            minW = std::min(minW, c.w);
            maxZ = std::max(maxZ, c.z);
        }
        if (allLeft || allRight || allBottom || allTop || allNear || allFar)
            return false;
        outPriority = allOrtho ? 1.0f - maxZ : std::max(minW, 0.0f);
        return true;
    }

    void FlushRetired()
    {
        if (m_Retired.empty())
            return;
        m_Retired.erase(
            std::remove_if(m_Retired.begin(), m_Retired.end(),
                [&](const RetiredDraw& r) { return r.retireFrame <= m_FrameIndex; }),
            m_Retired.end());
    }

    void RetireDraw(DrawData&& d)
    {
        if (m_ResidentGpuBytes >= d.gpuBytes)
            m_ResidentGpuBytes -= d.gpuBytes;
        else
            m_ResidentGpuBytes = 0;
        if (d.lastUsedFrame + kRetireDelayFrames <= m_FrameIndex)
            return;
        m_Retired.push_back({ std::max(d.lastUsedFrame + kRetireDelayFrames, m_FrameIndex + 1), std::move(d) });
    }

    bool EvictOneLRU(uint64_t currentFrame, bool allowEvictFartherVisible, float candidatePriority)
    {
        auto victim = m_Draws.end();
        uint64_t oldestFrame = std::numeric_limits<uint64_t>::max();
        for (auto it = m_Draws.begin(); it != m_Draws.end(); ++it)
        {
            if (it->second.lastUsedFrame < currentFrame && it->second.lastUsedFrame < oldestFrame)
            {
                oldestFrame = it->second.lastUsedFrame;
                victim = it;
            }
        }
        if (victim == m_Draws.end() && allowEvictFartherVisible)
        {
            float worstPriority = candidatePriority + 0.5f;
            for (auto it = m_Draws.begin(); it != m_Draws.end(); ++it)
            {
                if (it->second.lastUsedFrame == currentFrame && it->second.lastPriority > worstPriority)
                {
                    worstPriority = it->second.lastPriority;
                    victim = it;
                }
            }
        }
        if (victim == m_Draws.end())
            return false;
        RetireDraw(std::move(victim->second));
        m_Draws.erase(victim);
        ++m_GpuEvictions;
        return true;
    }

    static bool PrepareGeometry(DrawData& d, const Mesh& mesh, const Lightmap::Atlas& a)
    {
        d.meshID = mesh.GeometryId.Get();
        d.revision = mesh.GeometryRevision;
        if (a.triangles * size_t(3) != mesh.indices.size() || Lightmap::GeometryHash(mesh) != a.geometry)
            return false;
        const uint32_t cell = a.cell >= Lightmap::MinCell ? a.cell : Lightmap::DefaultCell;
        const auto side = Lightmap::Side(a.triangles, cell);
        const size_t expectedBytes = static_cast<size_t>(side) * static_cast<size_t>(side) * 4;
        if (side == 0 || a.rgba.size() != expectedBytes)
            return false;
        std::vector<VertexData> vertices;
        vertices.reserve(mesh.indices.size());
        for (uint32_t i = 0; i < mesh.indices.size(); ++i)
        {
            const auto& v = mesh.vertices.at(mesh.indices[i]);
            vertices.push_back({v.Position, Lightmap::CornerUV(i / 3, i % 3, side, cell), v.TexCoords});
        }
        std::vector<uint32_t> indices(vertices.size());
        std::iota(indices.begin(), indices.end(), 0u);
        d.geometry = RHIMesh::Create({vertices.data(), uint32_t(vertices.size()), indices.data(),
                                      uint32_t(indices.size()), Layout()});
        d.atlas = RHITexture2D::Create({side, side, Format::RGBA8_UNORM, FilterMode::Linear, FilterMode::Linear,
            WrapMode::ClampToEdge, WrapMode::ClampToEdge, false, a.rgba.data()});
        if (!d.geometry || !d.atlas)
        {
            d.geometry.reset();
            d.atlas.reset();
            return false;
        }
        d.gpuBytes = EstimateAtlasGpuBytes(a);
        return true;
    }

    static void BindReceiver(DrawData& d, const Ref<Engine::Material>& mat, float range, const Ref<RHITexture2D>& white)
    {
        const auto params = PathTracing::ExtractMaterial(mat.get());
        const auto texture = mat ? mat->GetBaseColorTexture() : nullptr;
        const auto albedo = texture ? texture : white;
        const Receiver receiver{params.baseColor * ((1.0f - params.metallic) * range), params.tilingOffset,
            glm::uvec4(Engine::Material::BaseColorTextureFlags(texture.get()), 0, 0, 0)};
        if (!d.uniform || std::memcmp(&d.receiver, &receiver, sizeof(receiver)) || albedo != d.albedo)
        {
            if (d.uniform) RHIContext::Get()->WaitIdle();
            d.receiver = receiver;
            d.uniform = RHIBuffer::Create({sizeof(Receiver), BufferUsage::Uniform, false, &d.receiver});
            d.albedo = albedo;
            d.descriptors = RHIDescriptorSet::Create();
            d.descriptors->BindTexture(0, d.atlas, 0);
            d.descriptors->BindTexture(1, d.albedo, 1);
            d.descriptors->BindUniformBuffer(2, d.uniform);
            d.descriptors->Apply(0);
        }
    }

    void ClearAllGpu()
    {
        if (!m_Draws.empty() || !m_Retired.empty())
        {
            if (auto& ctx = RHIContext::Get())
                ctx->WaitIdle();
        }
        m_Retired.clear();
        m_Draws.clear();
        m_ResidentGpuBytes = 0;
        m_GpuEvictions = 0;
    }

public:
    ~LightmapApply()
    {
        ClearAllGpu();
    }

    void SetRenderingSignature(const RenderingSignature& signature)
    {
        if (m_RenderingSignature == signature)
            return;
        m_Pipeline.reset();
        m_RenderingSignature = signature;
    }

    void Draw(Scene& scene, RHICommandBuffer& cmd, const glm::mat4& viewProjection,
              const Ref<RHITexture2D>& white, bool forwardOnly)
    {
        const size_t passSlot = forwardOnly ? 1u : 0u;
        ++m_FrameIndex;
        FlushRetired();

        if (m_Data != scene.lightmap)
        {
            ClearAllGpu();
            m_Pipeline.reset();
            m_Data = scene.lightmap;
        }

        auto& passStats = Lightmap::GetStreamingStats().passes[passSlot];
        if (!m_Data || !m_Data->applied)
        {
            passStats.visibleAtlases = 0;
            passStats.culledAtlases = 0;
            passStats.uploadsLastFrame = 0;
            passStats.pendingUploads = 0;
            passStats.residentGpuAtlases = static_cast<uint32_t>(m_Draws.size());
            passStats.retiredGpuAtlases = static_cast<uint32_t>(m_Retired.size());
            passStats.residentGpuBytes = m_ResidentGpuBytes;
            passStats.gpuEvictions = m_GpuEvictions;
            return;
        }

        const auto& cfg = Lightmap::GetStreamingConfig();
        const uint64_t gpuBudgetBytes = static_cast<uint64_t>(std::max(cfg.gpuBudgetMB, 1u)) * 1024ull * 1024ull;
        const uint64_t cpuBudgetBytes = static_cast<uint64_t>(std::max(cfg.cpuBudgetMB, 1u)) * 1024ull * 1024ull;
        const uint32_t maxResident = std::max(cfg.maxResidentAtlases, 1u);
        const uint32_t maxUploadsPerFrame = std::max(cfg.maxUploadsPerFrame, 1u);
        const uint64_t maxUploadBytesPerFrame = static_cast<uint64_t>(std::max(cfg.maxUploadMBPerFrame, 1u)) * 1024ull * 1024ull;

        struct Candidate
        {
            Lightmap::Key key;
            const Mesh* mesh = nullptr;
            const Lightmap::Atlas* atlas = nullptr;
            Ref<Engine::Material> mat;
            glm::mat4 world{ 1.0f };
            float priority = 0.0f;
            uint64_t estGpuBytes = 0;
        };

        std::vector<Candidate> candidates;
        uint32_t culledCount = 0;

        for (auto [id, tag, transform, renderer] :
            scene.m_Registry.view<Component::Tag, Component::Transform, Component::MeshRender>().each())
        {
            if (!tag.Static || !scene.IsActive(id) || renderer.ModelPath.empty() || renderer.materials.empty()) continue;
            const auto model = My_map::GetModel(renderer.ModelPath);
            if (!model) continue;
            const auto world = transform.GetTransform();
            const glm::mat4 mvp = viewProjection * world;
            const auto uid = uint64_t(scene.m_Registry.get<Component::ID>(id).id);
            for (size_t i = 0; i < model->meshes.size(); ++i)
            {
                const auto& mesh = model->meshes[i];
                const Lightmap::Key key{uid, mesh.SourceIndex};
                const auto it = m_Data->atlases.find(key);
                if (it == m_Data->atlases.end() || !mesh.Active || !mesh.IsGPUReady() || it->second.model != world) continue;
                const auto& mat = renderer.materials[i < renderer.materials.size() ? i : 0];
                if (!mat || !mat->GetShader()) continue;
                const auto& shader = mat->GetShader()->GetReflection();
                if (shader.Transparent || shader.ShadingModel == DeferredShadingModel::Unlit ||
                    (forwardOnly && shader.RenderPass == MaterialRenderPass::GBuffer)) continue;

                float priority = 0.0f;
                if (cfg.enabled && cfg.frustumCulling)
                {
                    if (!TestFrustumAndPriority(GetMeshBounds(mesh), mvp, priority))
                    {
                        ++culledCount;
                        continue;
                    }
                }
                candidates.push_back({ key, &mesh, &it->second, mat, world, priority, EstimateAtlasGpuBytes(it->second) });
            }
        }

        if (cfg.enabled && candidates.size() > 1)
        {
            std::sort(candidates.begin(), candidates.end(),
                [](const Candidate& a, const Candidate& b) { return a.priority < b.priority; });
        }

        // Pass A: Touch all already-resident visible candidates so LRU eviction prioritizes off-screen atlases.
        for (const auto& cand : candidates)
        {
            auto it = m_Draws.find(cand.key);
            if (it != m_Draws.end() &&
                it->second.meshID == cand.mesh->GeometryId.Get() &&
                it->second.revision == cand.mesh->GeometryRevision)
            {
                it->second.lastUsedFrame = m_FrameIndex;
                it->second.lastPriority = cand.priority;
            }
        }

        // Pass B: Stream missing visible candidates in priority order within per-frame & GPU LRU budgets.
        uint32_t uploadsThisFrame = 0;
        uint64_t uploadBytesThisFrame = 0;
        uint32_t pendingUploads = 0;

        for (const auto& cand : candidates)
        {
            auto it = m_Draws.find(cand.key);
            const bool validResident = (it != m_Draws.end() &&
                it->second.meshID == cand.mesh->GeometryId.Get() &&
                it->second.revision == cand.mesh->GeometryRevision &&
                it->second.geometry && it->second.atlas);
            if (validResident)
                continue;

            if (cfg.enabled)
            {
                if (uploadsThisFrame > 0 &&
                    (uploadsThisFrame >= maxUploadsPerFrame ||
                     uploadBytesThisFrame + cand.estGpuBytes > maxUploadBytesPerFrame))
                {
                    ++pendingUploads;
                    continue;
                }

                // If replacing an invalidated entry for the same key, retire it first.
                if (it != m_Draws.end())
                {
                    RetireDraw(std::move(it->second));
                    m_Draws.erase(it);
                    it = m_Draws.end();
                }

                // Evict LRU entries until GPU budget and descriptor cap are satisfied.
                while ((m_ResidentGpuBytes + cand.estGpuBytes > gpuBudgetBytes && m_ResidentGpuBytes > 0) ||
                       m_Draws.size() >= maxResident)
                {
                    if (!EvictOneLRU(m_FrameIndex, true, cand.priority))
                        break;
                }

                if (m_Draws.size() >= maxResident ||
                    (m_ResidentGpuBytes + cand.estGpuBytes > gpuBudgetBytes && !m_Draws.empty()))
                {
                    ++pendingUploads;
                    continue;
                }
            }
            else if (it != m_Draws.end())
            {
                RetireDraw(std::move(it->second));
                m_Draws.erase(it);
            }

            // Stream pixels from .tlightmap into CPU LRU cache if paged out.
            if (!Lightmap::EnsurePixelsLoaded(*scene.lightmap, cand.key))
                continue;

            DrawData fresh{};
            if (!PrepareGeometry(fresh, *cand.mesh, *cand.atlas))
                continue;
            fresh.lastUsedFrame = m_FrameIndex;
            fresh.lastPriority = cand.priority;
            m_ResidentGpuBytes += fresh.gpuBytes;
            ++uploadsThisFrame;
            uploadBytesThisFrame += fresh.gpuBytes;
            m_Draws.emplace(cand.key, std::move(fresh));

            if (cfg.enabled)
                Lightmap::TrimCpuCache(*scene.lightmap, cpuBudgetBytes, &cand.key);
        }

        // Pass C: If the user lowered GPU cache budget in UI, proactively trim unused entries.
        if (cfg.enabled)
        {
            while ((m_ResidentGpuBytes > gpuBudgetBytes && m_Draws.size() > 1) ||
                   m_Draws.size() > maxResident)
            {
                if (!EvictOneLRU(m_FrameIndex, false, 0.0f))
                    break;
            }
        }

        // Pass D: Record draws for all resident visible candidates.
        for (const auto& cand : candidates)
        {
            auto it = m_Draws.find(cand.key);
            if (it == m_Draws.end())
                continue;
            DrawData& d = it->second;
            if (!d.geometry || !d.atlas)
                continue;
            d.lastUsedFrame = m_FrameIndex;
            BindReceiver(d, cand.mat, cand.atlas->range, white);
            if (!m_Pipeline)
            {
                if (!m_Shader) m_Shader = RHIShader::Create("res/shaders/LightmapApply.shader");
                if (!m_Shader) break;
                PipelineDesc desc;
                desc.shader = m_Shader;
                desc.vertexLayout = Layout();
                desc.depthOp = CompareOp::Equal;
                desc.depthWrite = false;
                desc.srcBlend = desc.dstBlend = BlendFactor::One;
                desc.pushConstantSize = sizeof(DrawPushConstants);
                desc.descriptorSets = {d.descriptors};
                desc.renderingSignature = m_RenderingSignature;
                m_Pipeline = RHIPipeline::Create(desc);
                if (!m_Pipeline) break;
            }
            cmd.BindPipeline(m_Pipeline);
            cmd.BindDescriptorSet(d.descriptors);
            PushDrawModel(cmd, cand.world, viewProjection);
            d.geometry->Draw(cmd);
        }

        passStats.visibleAtlases = static_cast<uint32_t>(candidates.size());
        passStats.culledAtlases = culledCount;
        passStats.residentGpuAtlases = static_cast<uint32_t>(m_Draws.size());
        passStats.retiredGpuAtlases = static_cast<uint32_t>(m_Retired.size());
        passStats.uploadsLastFrame = uploadsThisFrame;
        passStats.pendingUploads = pendingUploads;
        passStats.residentGpuBytes = m_ResidentGpuBytes;
        passStats.gpuEvictions = m_GpuEvictions;
    }
};

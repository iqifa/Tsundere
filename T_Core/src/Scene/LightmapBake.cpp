#include "Scene/LightmapBake.h"
#include "Scene/LocalLights.h"
#include "Pipeline/PathTracing/PathTraceScene.h"
#include "Platform/RHI/RHIBuffer.h"
#include "Platform/RHI/RHICommandBuffer.h"
#include "Platform/RHI/RHIContext.h"
#include "Platform/RHI/RHIDescriptorSet.h"
#include "Platform/RHI/RHIPipeline.h"
#include "Platform/RHI/RHIRayTracing.h"
#include "Platform/RHI/RHIShader.h"
#include "Debug/Debug.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace Lightmap
{
    uint64_t GeometryHash(const Mesh& mesh)
    {
        uint64_t h = 14695981039346656037ull;
        auto add = [&](const void* data, size_t size) {
            auto bytes = static_cast<const uint8_t*>(data);
            for (size_t i = 0; i < size; ++i) h = (h ^ bytes[i]) * 1099511628211ull;
        };
        for (const auto& v : mesh.vertices)
        {
            add(&v.Position.x, 3 * sizeof(float));
            add(&v.Normal.x, 3 * sizeof(float));
        }
        add(mesh.indices.data(), mesh.indices.size() * sizeof(uint32_t));
        return h;
    }

    namespace
    {
        constexpr float Pi = 3.14159265359f;
        struct Surface
        {
            Key key;
            uint64_t geometry;
            PathTracing::GPUMaterial material;
        };
        struct Inputs
        {
            std::vector<BVHMeshInput> meshes;
            std::vector<BVHInstanceInput> instances;
            std::vector<Surface> surfaces;
            std::vector<LocalLightData> lights;
        };

        Inputs Gather(Scene& scene, uint32_t cell, uint64_t maxTexels)
        {
            Inputs in;
            in.lights = GatherLocalLights(scene, true);
            std::unordered_map<const Mesh*, uint32_t> meshIndices;
            uint64_t texels = 0;
            for (auto [id, tag, transform, renderer] :
                scene.m_Registry.view<Component::Tag, Component::Transform, Component::MeshRender>().each())
            {
                if (!tag.Static || !scene.IsActive(id) || renderer.ModelPath.empty()) continue;
                auto model = My_map::GetModel(renderer.ModelPath);
                if (!model) throw std::runtime_error("A static model is still loading. Retry Bake when ready.");
                const auto world = transform.GetTransform();
                if (std::abs(glm::determinant(glm::mat3(world))) < 1e-10f) continue;
                for (size_t i = 0; i < model->meshes.size(); ++i)
                {
                    const Mesh& mesh = model->meshes[i];
                    if (!mesh.Active || mesh.indices.size() < 3) continue;
                    const auto* mat = renderer.materials.empty() ? nullptr :
                        renderer.materials[i < renderer.materials.size() ? i : 0].get();
                    if (mat && mat->GetShader() && (mat->GetShader()->GetReflection().Transparent ||
                        mat->GetShader()->GetReflection().ShadingModel == DeferredShadingModel::Unlit)) continue;
                    const uint64_t side = Side(static_cast<uint32_t>(mesh.indices.size() / 3), cell);
                    if (side == 0 || side > MaxAtlasSide)
                    {
                        throw std::runtime_error(
                            "A static submesh requires a lightmap atlas larger than " +
                            std::to_string(MaxAtlasSide) + "x" + std::to_string(MaxAtlasSide) +
                            ". Lower resolution or split the mesh.");
                    }
                    const uint64_t atlasTexels = side * side;
                    if (atlasTexels > std::numeric_limits<uint64_t>::max() - texels)
                        throw std::runtime_error("Lightmap texel count overflow.");
                    texels += atlasTexels;
                    if (maxTexels > 0 && texels > maxTexels)
                    {
                        char msg[192];
                        std::snprintf(msg, sizeof(msg),
                            "Lightmap exceeds configured limit (%.2fM texels). Increase/disable the limit, lower resolution, or reduce static geometry.",
                            static_cast<double>(maxTexels) / 1e6);
                        throw std::runtime_error(msg);
                    }
                    auto [it, inserted] = meshIndices.emplace(&mesh, static_cast<uint32_t>(in.meshes.size()));
                    if (inserted)
                    {
                        if (mesh.indices.size() % 3 || *std::max_element(mesh.indices.begin(), mesh.indices.end()) >= mesh.vertices.size())
                            throw std::runtime_error("Static mesh has invalid triangle indices");
                        auto& input = in.meshes.emplace_back();
                        input.indices = mesh.indices;
                        input.positions.reserve(mesh.vertices.size());
                        input.normals.reserve(mesh.vertices.size());
                        for (const auto& vertex : mesh.vertices)
                        {
                            input.positions.push_back(vertex.Position);
                            input.normals.push_back(vertex.Normal);
                        }
                    }
                    const auto uid = uint64_t(scene.m_Registry.get<Component::ID>(id).id);
                    in.instances.push_back({it->second, world, static_cast<uint32_t>(in.surfaces.size()), uint32_t(id)});
                    in.surfaces.push_back({{uid, mesh.SourceIndex}, GeometryHash(mesh), PathTracing::ExtractMaterial(mat)});
                }
            }
            if (in.instances.empty()) throw std::runtime_error("Mark an active opaque mesh entity Static before baking.");
            return in;
        }

        float OriginBias(glm::vec3 p)
        {
            return 0.0001f + 0.000002f * std::max({std::abs(p.x), std::abs(p.y), std::abs(p.z)});
        }

        glm::vec3 Incident(const LocalLightData& light, glm::vec3 p, glm::vec3 n, const BVHSceneData& bvh)
        {
            const int type = int(light.positionType.w);
            glm::vec3 l = -glm::vec3(light.directionAmbient);
            float distance = FLT_MAX, factor = 1.0f;
            if (type != 0)
            {
                const glm::vec3 delta = glm::vec3(light.positionType) - p;
                distance = glm::length(delta);
                if (distance <= OriginBias(p)) return {};
                l = delta / distance;
                if (type == 3)
                {
                    const float area = light.params.z > 0.5f ? Pi * 0.25f * light.params.x * light.params.x :
                        light.params.x * light.params.y;
                    factor = std::max(0.0f, glm::dot(-l, glm::vec3(light.directionAmbient))) *
                        std::max(0.0f, area) / (distance * distance);
                }
                else
                {
                    if (!(distance < light.params.x)) return {};
                    const float f = 1.0f - std::pow(distance / light.params.x, 4.0f);
                    factor = std::pow(f * f / (distance * distance + 1.0f), std::max(0.1f, light.params.y));
                    if (type == 2)
                    {
                        const float inner = glm::clamp(light.params.z, 0.0f, 89.0f);
                        const float ci = std::cos(glm::radians(inner));
                        const float co = std::cos(glm::radians(glm::clamp(light.params.w, inner, 89.0f)));
                        const float cone = glm::dot(-l, glm::vec3(light.directionAmbient));
                        factor *= ci - co > 1e-6f ? glm::smoothstep(co, ci, cone) : float(cone >= co);
                    }
                }
            }
            factor *= std::max(0.0f, glm::dot(n, l));
            if (!(factor > 0.0f)) return {};
            BVHHit shadow;
            const float bias = OriginBias(p);
            if (BVHRayCast(bvh, p + n * bias, l, distance - bias, shadow, true)) return {};
            return glm::vec3(light.colorIntensity) * (factor * light.colorIntensity.w);
        }

        glm::vec3 Bounce(glm::vec3 p, glm::vec3 n, const Inputs& in, const BVHSceneData& bvh, int samples)
        {
            const glm::vec3 axis = std::abs(n.y) < 0.9f ? glm::vec3(0,1,0) : glm::vec3(1,0,0);
            const auto tangent = glm::normalize(glm::cross(axis, n));
            const auto bitangent = glm::cross(n, tangent);
            glm::vec3 sum(0);
            for (int i = 0; i < samples; ++i)
            {
                const float r2 = (i + 0.5f) / samples;
                const float phi = i * 2.39996323f; // golden-angle, cosine-weighted hemisphere
                const glm::vec3 ray = std::sqrt(r2) * (std::cos(phi) * tangent + std::sin(phi) * bitangent)
                                    + std::sqrt(1.0f - r2) * n;
                const glm::vec3 origin = p + OriginBias(p) * n;
                BVHHit hit;
                if (!BVHRayCast(bvh, origin, ray, FLT_MAX, hit)) continue;
                const auto& inst = bvh.instances[hit.instanceIndex];
                const auto& tri = bvh.triangles[hit.triangleIndex];
                const auto& attr = bvh.attribs[hit.triangleIndex];
                const glm::mat3 normalMatrix = glm::transpose(glm::mat3(inst.worldToObject));
                const auto face = glm::normalize(normalMatrix * glm::cross(tri.v1 - tri.v0, tri.v2 - tri.v0));
                if (glm::dot(face, -ray) <= 0.0f) continue;
                auto normal = normalMatrix * glm::vec3(attr.n0 * (1 - hit.u - hit.v) + attr.n1 * hit.u + attr.n2 * hit.v);
                normal = glm::dot(normal, normal) > 1e-12f ? glm::normalize(normal) : face;
                const glm::vec3 q = origin + ray * hit.t;
                const auto& mat = in.surfaces[inst.materialIndex].material;
                glm::vec3 direct(0);
                for (const auto& light : in.lights) direct += Incident(light, q, normal, bvh);
                sum += glm::vec3(mat.emission) + direct * glm::vec3(mat.baseColor) * ((1.0f - mat.metallic) / Pi);
            }
            // Cosine sampling cancels the receiver's Lambertian cosine / pi.
            return sum / float(samples);
        }

        Atlas BakeAtlas(const Inputs& in, const BVHSceneData& bvh, size_t index, int samples, uint32_t cell,
                        const std::shared_ptr<BakeProgress>& progress)
        {
            const auto& instance = in.instances[index];
            const auto& mesh = in.meshes[instance.meshIndex];
            const uint32_t intervals = cell - 3;
            Atlas a;
            a.model = instance.objectToWorld;
            a.geometry = in.surfaces[index].geometry;
            a.triangles = uint32_t(mesh.indices.size() / 3);
            a.cell = cell;
            const uint32_t side = Side(a.triangles, cell);
            const glm::mat3 normals = glm::transpose(glm::inverse(glm::mat3(a.model)));
            std::vector<glm::vec3> pixels(static_cast<size_t>(side) * static_cast<size_t>(side), glm::vec3(0));
            std::vector<glm::vec3> grid(static_cast<size_t>(intervals + 1) * static_cast<size_t>(intervals + 1));
            float peak = 0;
            uint64_t batch = 0;
            for (uint32_t tri = 0; tri < a.triangles; ++tri)
            {
                if (progress && progress->IsCancelRequested())
                    throw std::runtime_error("Bake cancelled.");
                const auto* ix = mesh.indices.data() + tri * 3;
                glm::vec3 p[3], n[3];
                for (int c = 0; c < 3; ++c)
                {
                    p[c] = glm::vec3(a.model * glm::vec4(mesh.positions[ix[c]], 1));
                    n[c] = normals * mesh.normals[ix[c]];
                }
                const glm::vec3 face = glm::cross(p[1] - p[0], p[2] - p[0]);
                if (glm::dot(face, face) > 1e-20f)
                {
                    std::fill(grid.begin(), grid.end(), glm::vec3(0));
                    for (uint32_t y = 0; y <= intervals; ++y)
                        for (uint32_t x = 0; x + y <= intervals; ++x)
                        {
                            // Tiny inset keeps shared edges on their own face.
                            const float u = (x + 0.003f) / (intervals + 0.009f), v = (y + 0.003f) / (intervals + 0.009f);
                            glm::vec3 normal = n[0] * (1-u-v) + n[1]*u + n[2]*v;
                            if (!(glm::dot(normal, normal) > 1e-14f)) normal = face;
                            auto color = Bounce(p[0]*(1-u-v) + p[1]*u + p[2]*v, glm::normalize(normal), in, bvh, samples);
                            if (!std::isfinite(color.x) || !std::isfinite(color.y) || !std::isfinite(color.z))
                                throw std::runtime_error("Non-finite lightmap radiance");
                            grid[y * (intervals + 1) + x] = glm::max(color, glm::vec3(0));
                            peak = std::max({peak, color.x, color.y, color.z});
                        }
                    const uint32_t ox = tri % (side / cell) * cell, oy = tri / (side / cell) * cell;
                    for (uint32_t y = 0; y < cell; ++y)
                        for (uint32_t x = 0; x < cell; ++x)
                        {
                            int sx = std::clamp(int(x)-1, 0, int(intervals)), sy = std::clamp(int(y)-1, 0, int(intervals));
                            const int excess = std::max(0, sx + sy - int(intervals));
                            sx -= excess / 2;
                            sy -= excess - excess / 2;
                            pixels[static_cast<size_t>(oy + y) * side + ox + x] =
                                grid[static_cast<size_t>(sy) * (intervals + 1) + sx];
                        }
                }
                ++batch;
                if (progress && (batch >= 8 || tri + 1 == a.triangles))
                {
                    progress->completedTriangles.fetch_add(batch, std::memory_order_relaxed);
                    batch = 0;
                }
            }
            a.range = peak > 0 ? peak : 1.0f;
            a.rgba.resize(pixels.size() * 4, 255);
            a.pixelBytes = a.rgba.size();
            for (size_t i = 0; i < pixels.size(); ++i)
                for (int c = 0; c < 3; ++c) a.rgba[4*i+c] = uint8_t(std::round(pixels[i][c] / a.range * 255.0f));
            return a;
        }
    }

    MemoryStats EstimateBakeMemory(Scene& scene, uint32_t cellSize)
    {
        MemoryStats stats{};
        const uint32_t cell = std::clamp(cellSize, MinCell, MaxCell);
        constexpr uint64_t kGpuBytesPerTriangle = 3ull * (sizeof(glm::vec3) + 2 * sizeof(glm::vec2) + sizeof(uint32_t));
        for (auto [id, tag, transform, renderer] :
            scene.m_Registry.view<Component::Tag, Component::Transform, Component::MeshRender>().each())
        {
            if (!tag.Static || !scene.IsActive(id) || renderer.ModelPath.empty()) continue;
            auto model = My_map::GetModel(renderer.ModelPath);
            if (!model) continue;
            const auto world = transform.GetTransform();
            if (std::abs(glm::determinant(glm::mat3(world))) < 1e-10f) continue;
            for (size_t i = 0; i < model->meshes.size(); ++i)
            {
                const Mesh& mesh = model->meshes[i];
                if (!mesh.Active || mesh.indices.size() < 3) continue;
                const auto* mat = renderer.materials.empty() ? nullptr :
                    renderer.materials[i < renderer.materials.size() ? i : 0].get();
                if (mat && mat->GetShader() && (mat->GetShader()->GetReflection().Transparent ||
                    mat->GetShader()->GetReflection().ShadingModel == DeferredShadingModel::Unlit)) continue;
                const uint32_t tris = static_cast<uint32_t>(mesh.indices.size() / 3);
                const uint64_t side = Side(tris, cell);
                const uint64_t texels = side * side;
                stats.atlasCount += 1;
                stats.totalTexels += texels;
                stats.cpuBytes += texels * 4ull;
                stats.gpuTextureBytes += texels * 4ull;
                stats.gpuGeometryBytes += static_cast<uint64_t>(tris) * kGpuBytesPerTriangle;
                stats.diskBytes += 104ull + texels * 4ull;
                stats.totalTriangles += tris;
                stats.maxAtlasSide = std::max(stats.maxAtlasSide, static_cast<uint32_t>(side));
            }
        }
        if (stats.atlasCount > 0)
            stats.diskBytes += 16ull;
        return stats;
    }

    std::future<std::shared_ptr<Data>> StartBake(
        Scene& scene, int raysPerTexel, uint32_t cellSize, uint64_t maxTexels, std::shared_ptr<BakeProgress> progress)
    {
        const uint32_t cell = std::clamp(cellSize, MinCell, MaxCell);
        auto inputs = Gather(scene, cell, maxTexels);
        if (progress)
        {
            uint64_t totalTris = 0;
            for (const auto& inst : inputs.instances)
                totalTris += inputs.meshes[inst.meshIndex].indices.size() / 3;
            progress->completedAtlases.store(0, std::memory_order_relaxed);
            progress->totalAtlases.store(static_cast<uint32_t>(inputs.instances.size()), std::memory_order_relaxed);
            progress->completedTriangles.store(0, std::memory_order_relaxed);
            progress->totalTriangles.store(totalTris, std::memory_order_relaxed);
            progress->cancelRequested.store(false, std::memory_order_relaxed);
            progress->stage.store(static_cast<uint32_t>(BakeStage::BuildingBVH), std::memory_order_release);
        }
        return std::async(std::launch::async,
            [in = std::move(inputs), samples = std::clamp(raysPerTexel, 1, 128), cell, progress = std::move(progress)] {
                try
                {
                    if (progress && progress->IsCancelRequested())
                        throw std::runtime_error("Bake cancelled.");
                    BVHSceneData bvh;
                    BuildSceneBVH(in.meshes, in.instances, {}, bvh);
                    if (progress)
                    {
                        if (progress->IsCancelRequested())
                            throw std::runtime_error("Bake cancelled.");
                        progress->stage.store(static_cast<uint32_t>(BakeStage::Baking), std::memory_order_release);
                    }
                    auto result = std::make_shared<Data>();
                    for (size_t i = 0; i < in.instances.size(); ++i)
                    {
                        if (!result->atlases.emplace(in.surfaces[i].key, BakeAtlas(in, bvh, i, samples, cell, progress)).second)
                            throw std::runtime_error("Duplicate static submesh ID");
                        if (progress)
                            progress->completedAtlases.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (progress)
                        progress->stage.store(static_cast<uint32_t>(BakeStage::Finished), std::memory_order_release);
                    return result;
                }
                catch (...)
                {
                    if (progress)
                    {
                        const auto endStage = progress->IsCancelRequested() ? BakeStage::Cancelled : BakeStage::Failed;
                        progress->stage.store(static_cast<uint32_t>(endStage), std::memory_order_release);
                    }
                    throw;
                }
            });
    }

    namespace
    {
        struct GPULightmapTri
        {
            glm::vec4 p0{ 0.0f };
            glm::vec4 p1{ 0.0f };
            glm::vec4 p2{ 0.0f };
            glm::vec4 n0{ 0.0f };
            glm::vec4 n1{ 0.0f };
            glm::vec4 n2{ 0.0f };
        };
        static_assert(sizeof(GPULightmapTri) == 96, "GPULightmapTri must match LMWorkTriangle in LightmapBakeCore.glsl");

        struct GPULightmapPush
        {
            glm::uvec4 info0{ 0u }; // totalPoints, samplesPerTri, intervals, raysPerTexel
            glm::uvec4 info1{ 0u }; // lightCount, 0, 0, 0
        };
        static_assert(sizeof(GPULightmapPush) == 32, "GPULightmapPush must match LightmapBakePush");

        constexpr uint32_t kMaxChunkPoints = 262144u; // 4 MB vec4 readback buffer
        constexpr uint32_t kMaxChunkTris = 32768u;    // 3 MB receiver triangle upload buffer

        Ref<RHIBuffer> CreateStorageBuffer(const void* data, size_t byteSize, bool cpuAccess)
        {
            if (byteSize == 0 || byteSize > std::numeric_limits<uint32_t>::max())
                throw std::runtime_error("GPU lightmap buffer size out of range");
            return RHIBuffer::Create({ static_cast<uint32_t>(byteSize), BufferUsage::Storage, cpuAccess, data });
        }

        void SplatTriangleCell(
            std::vector<glm::vec3>& pixels,
            std::vector<glm::vec3>& grid,
            uint32_t tri,
            uint32_t side,
            uint32_t cell,
            uint32_t intervals,
            const glm::vec4* sampleOut,
            float& peak)
        {
            std::fill(grid.begin(), grid.end(), glm::vec3(0.0f));
            uint32_t idx = 0;
            for (uint32_t y = 0; y <= intervals; ++y)
            {
                for (uint32_t x = 0; x + y <= intervals; ++x)
                {
                    const glm::vec4 c = sampleOut[idx++];
                    if (!std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(c.z))
                        throw std::runtime_error("Non-finite lightmap radiance from GPU bake");
                    const glm::vec3 clamped = glm::max(glm::vec3(c), glm::vec3(0.0f));
                    grid[static_cast<size_t>(y) * (intervals + 1) + x] = clamped;
                    peak = std::max({ peak, clamped.x, clamped.y, clamped.z });
                }
            }
            const uint32_t cols = side / cell;
            const uint32_t ox = (tri % cols) * cell;
            const uint32_t oy = (tri / cols) * cell;
            for (uint32_t y = 0; y < cell; ++y)
            {
                for (uint32_t x = 0; x < cell; ++x)
                {
                    int sx = std::clamp(int(x) - 1, 0, int(intervals));
                    int sy = std::clamp(int(y) - 1, 0, int(intervals));
                    const int excess = std::max(0, sx + sy - int(intervals));
                    sx -= excess / 2;
                    sy -= excess - excess / 2;
                    pixels[static_cast<size_t>(oy + y) * side + ox + x] =
                        grid[static_cast<size_t>(sy) * (intervals + 1) + sx];
                }
            }
        }
    }

    struct GpuBakeSession::Impl
    {
        struct PendingAtlas
        {
            Atlas atlas;
            uint32_t side = 0;
            uint32_t remainingTris = 0;
            float peak = 0.0f;
            std::vector<glm::vec3> pixels;
        };

        struct DispatchedTri
        {
            size_t atlasIdx = 0;
            uint32_t triIdx = 0;
        };

        Inputs in;
        uint32_t cell = DefaultCell;
        uint32_t intervals = DefaultCell - 3;
        uint32_t samplesPerTri = 10;
        uint32_t samples = 16;
        uint32_t lightCount = 0;
        uint32_t maxChunkTris = 1;
        uint32_t maxChunkPoints = 1;

        bool useRayQuery = false;
        std::string backendName;
        std::string error;
        bool done = false;
        bool cancelled = false;
        bool chunkInFlight = false;
        bool gpuResourcesReleased = false;

        std::shared_ptr<BakeProgress> progress;
        std::shared_ptr<Data> result = std::make_shared<Data>();

        size_t curAtlasIdx = 0;
        uint32_t curTriIdx = 0;
        std::unordered_map<size_t, PendingAtlas> pendingAtlases;
        std::vector<DispatchedTri> inFlightTris;
        std::vector<GPULightmapTri> workTriScratch;
        std::vector<glm::vec3> gridScratch;
        uint64_t inFlightSkippedTris = 0;

        // GPU objects
        Ref<RHIShader> shader;
        Ref<RHIPipeline> pipeline;
        Ref<RHIDescriptorSet> descriptors;
        Ref<RHIRayTracingScene> rayTracing;
        Ref<RHIBuffer> tlasNodesBuf;
        Ref<RHIBuffer> instancesBuf;
        Ref<RHIBuffer> blasNodesBuf;
        Ref<RHIBuffer> trianglesBuf;
        Ref<RHIBuffer> attribsBuf;
        Ref<RHIBuffer> materialsBuf;
        Ref<RHIBuffer> lightsBuf;
        Ref<RHIBuffer> workTrisBuf;
        Ref<RHIBuffer> outRadianceBuf;

        ~Impl()
        {
            ReleaseGpuResources();
        }

        void ReleaseGpuResources()
        {
            if (gpuResourcesReleased)
                return;
            gpuResourcesReleased = true;
            if (auto& ctx = RHIContext::Get())
                ctx->WaitIdle();
            chunkInFlight = false;
            pipeline.reset();
            descriptors.reset();
            shader.reset();
            rayTracing.reset();
            tlasNodesBuf.reset();
            instancesBuf.reset();
            blasNodesBuf.reset();
            trianglesBuf.reset();
            attribsBuf.reset();
            materialsBuf.reset();
            lightsBuf.reset();
            workTrisBuf.reset();
            outRadianceBuf.reset();
            pendingAtlases.clear();
            inFlightTris.clear();
            workTriScratch.clear();
        }

        PendingAtlas& EnsurePendingAtlas(size_t atlasIdx)
        {
            auto it = pendingAtlases.find(atlasIdx);
            if (it != pendingAtlases.end())
                return it->second;
            const auto& instance = in.instances[atlasIdx];
            const auto& mesh = in.meshes[instance.meshIndex];
            PendingAtlas pa;
            pa.atlas.model = instance.objectToWorld;
            pa.atlas.geometry = in.surfaces[atlasIdx].geometry;
            pa.atlas.triangles = static_cast<uint32_t>(mesh.indices.size() / 3);
            pa.atlas.cell = cell;
            pa.side = Side(pa.atlas.triangles, cell);
            pa.remainingTris = pa.atlas.triangles;
            pa.pixels.assign(static_cast<size_t>(pa.side) * static_cast<size_t>(pa.side), glm::vec3(0.0f));
            return pendingAtlases.emplace(atlasIdx, std::move(pa)).first->second;
        }

        void FinalizeAtlasIfComplete(size_t atlasIdx)
        {
            auto it = pendingAtlases.find(atlasIdx);
            if (it == pendingAtlases.end() || it->second.remainingTris > 0)
                return;
            PendingAtlas& pa = it->second;
            pa.atlas.range = pa.peak > 0.0f ? pa.peak : 1.0f;
            pa.atlas.rgba.resize(pa.pixels.size() * 4, 255);
            pa.atlas.pixelBytes = pa.atlas.rgba.size();
            for (size_t i = 0; i < pa.pixels.size(); ++i)
            {
                for (int c = 0; c < 3; ++c)
                {
                    const float scaled = std::clamp(pa.pixels[i][c] / pa.atlas.range * 255.0f, 0.0f, 255.0f);
                    pa.atlas.rgba[4 * i + c] = static_cast<uint8_t>(std::round(scaled));
                }
            }
            if (!result->atlases.emplace(in.surfaces[atlasIdx].key, std::move(pa.atlas)).second)
                throw std::runtime_error("Duplicate static submesh ID");
            if (progress)
                progress->completedAtlases.fetch_add(1, std::memory_order_relaxed);
            pendingAtlases.erase(it);
        }

        void ReadbackInFlightChunk()
        {
            if (!chunkInFlight)
                return;
            if (auto& ctx = RHIContext::Get())
                ctx->WaitIdle();

            if (cancelled || (progress && progress->IsCancelRequested()))
            {
                chunkInFlight = false;
                return;
            }

            const auto* mapped = static_cast<const glm::vec4*>(outRadianceBuf->Map());
            if (!mapped)
                throw std::runtime_error("Failed to map GPU lightmap output buffer for readback");

            try
            {
                for (size_t k = 0; k < inFlightTris.size(); ++k)
                {
                    const DispatchedTri dt = inFlightTris[k];
                    PendingAtlas& pa = pendingAtlases.at(dt.atlasIdx);
                    SplatTriangleCell(
                        pa.pixels, gridScratch, dt.triIdx, pa.side, cell, intervals,
                        mapped + k * samplesPerTri, pa.peak);
                    if (pa.remainingTris > 0)
                        --pa.remainingTris;
                    FinalizeAtlasIfComplete(dt.atlasIdx);
                }
            }
            catch (...)
            {
                outRadianceBuf->Unmap();
                throw;
            }
            outRadianceBuf->Unmap();

            if (progress)
                progress->completedTriangles.fetch_add(inFlightTris.size() + inFlightSkippedTris, std::memory_order_relaxed);
            inFlightTris.clear();
            inFlightSkippedTris = 0;
            chunkInFlight = false;
        }
    };

    GpuBakeSession::GpuBakeSession(std::unique_ptr<Impl> impl) : m_Impl(std::move(impl)) {}
    GpuBakeSession::~GpuBakeSession() = default;

    std::unique_ptr<GpuBakeSession> GpuBakeSession::Create(
        Scene& scene, int raysPerTexel, uint32_t cellSize, uint64_t maxTexels, std::shared_ptr<BakeProgress> progress)
    {
        if (!RHIContext::Get())
            throw std::runtime_error("GPU lightmap bake requires an active RHI context.");

        auto impl = std::make_unique<Impl>();
        impl->progress = std::move(progress);
        impl->cell = std::clamp(cellSize, MinCell, MaxCell);
        impl->intervals = impl->cell - 3;
        impl->samplesPerTri = (impl->intervals + 1) * (impl->intervals + 2) / 2;
        impl->samples = static_cast<uint32_t>(std::clamp(raysPerTexel, 1, 128));
        impl->gridScratch.resize(static_cast<size_t>(impl->intervals + 1) * static_cast<size_t>(impl->intervals + 1));

        impl->in = Gather(scene, impl->cell, maxTexels);

        uint64_t totalTris = 0;
        for (const auto& inst : impl->in.instances)
            totalTris += impl->in.meshes[inst.meshIndex].indices.size() / 3;

        if (impl->progress)
        {
            impl->progress->completedAtlases.store(0, std::memory_order_relaxed);
            impl->progress->totalAtlases.store(static_cast<uint32_t>(impl->in.instances.size()), std::memory_order_relaxed);
            impl->progress->completedTriangles.store(0, std::memory_order_relaxed);
            impl->progress->totalTriangles.store(totalTris, std::memory_order_relaxed);
            impl->progress->cancelRequested.store(false, std::memory_order_relaxed);
            impl->progress->stage.store(static_cast<uint32_t>(BakeStage::BuildingBVH), std::memory_order_release);
        }

        // 1. Try hardware VK_KHR_ray_query first; automatically fall back to software GPU BVH.
        BVHSceneData bvh;
        if (RHIRayTracingScene::IsSupported())
        {
            Ref<RHIShader> rqShader = RHIShader::CreateCompute("res/shaders/LightmapBakeRayQuery.shader");
            Ref<RHIRayTracingScene> rtScene = rqShader ? RHIRayTracingScene::Create() : nullptr;
            if (rqShader && rtScene)
            {
                BVHBuildSettings flatSettings;
                flatSettings.buildTrees = false;
                BuildSceneBVH(impl->in.meshes, impl->in.instances, flatSettings, bvh);
                std::vector<uint64_t> blasKeys(bvh.blas.size());
                for (size_t i = 0; i < blasKeys.size(); ++i)
                    blasKeys[i] = static_cast<uint64_t>(i + 1);
                if (rtScene->Update(bvh, blasKeys, {}))
                {
                    impl->useRayQuery = true;
                    impl->backendName = "GPU (Vulkan Ray Query)";
                    impl->shader = std::move(rqShader);
                    impl->rayTracing = std::move(rtScene);
                }
                else
                {
                    Warn_Core("[Lightmap] Hardware Ray Query TLAS build failed; falling back to GPU Compute BVH.");
                    bvh.Clear();
                }
            }
        }

        if (!impl->useRayQuery)
        {
            impl->shader = RHIShader::CreateCompute("res/shaders/LightmapBakeBVH.shader");
            if (!impl->shader)
                throw std::runtime_error("Failed to compile GPU lightmap bake compute shader.");
            BVHBuildSettings treeSettings;
            treeSettings.buildTrees = true;
            treeSettings.maxTLASDepth = PathTracing::ShaderTLASStack;
            treeSettings.maxBLASDepth = PathTracing::ShaderBLASStack;
            BuildSceneBVH(impl->in.meshes, impl->in.instances, treeSettings, bvh);
            impl->backendName = "GPU (Compute BVH)";
        }

        // 2. Upload scene BVH, materials, and lights to device-local SSBOs.
        impl->instancesBuf = CreateStorageBuffer(bvh.instances.data(), bvh.instances.size() * sizeof(GPUBVHInstance), false);
        impl->trianglesBuf = CreateStorageBuffer(bvh.triangles.data(), bvh.triangles.size() * sizeof(GPUBVHTriangle), false);
        impl->attribsBuf = CreateStorageBuffer(bvh.attribs.data(), bvh.attribs.size() * sizeof(GPUBVHTriangleAttrib), false);
        if (!impl->useRayQuery)
        {
            impl->tlasNodesBuf = CreateStorageBuffer(bvh.tlasNodes.data(), bvh.tlasNodes.size() * sizeof(GPUBVHNode), false);
            impl->blasNodesBuf = CreateStorageBuffer(bvh.blasNodes.data(), bvh.blasNodes.size() * sizeof(GPUBVHNode), false);
        }

        std::vector<PathTracing::GPUMaterial> materials;
        materials.reserve(std::max<size_t>(impl->in.surfaces.size(), 1));
        for (const auto& s : impl->in.surfaces)
            materials.push_back(s.material);
        if (materials.empty())
            materials.emplace_back();
        impl->materialsBuf = CreateStorageBuffer(materials.data(), materials.size() * sizeof(PathTracing::GPUMaterial), false);

        impl->lightCount = static_cast<uint32_t>(impl->in.lights.size());
        if (impl->in.lights.empty())
        {
            LocalLightData dummyLight{};
            impl->lightsBuf = CreateStorageBuffer(&dummyLight, sizeof(LocalLightData), false);
        }
        else
        {
            impl->lightsBuf = CreateStorageBuffer(impl->in.lights.data(), impl->in.lights.size() * sizeof(LocalLightData), false);
        }

        // 3. Allocate bounded reusable chunk buffers (prevents Windows GPU TDR & caps temp VRAM).
        const uint64_t targetRaysPerChunk = impl->useRayQuery ? 32000000ull : 8000000ull;
        const uint64_t totalScenePoints = std::max<uint64_t>(totalTris * impl->samplesPerTri, impl->samplesPerTri);
        const uint64_t budgetedPoints = std::clamp(
            targetRaysPerChunk / std::max<uint64_t>(impl->samples, 1u),
            static_cast<uint64_t>(impl->samplesPerTri),
            static_cast<uint64_t>(kMaxChunkPoints));
        impl->maxChunkPoints = static_cast<uint32_t>(std::min<uint64_t>(totalScenePoints, budgetedPoints));
        impl->maxChunkTris = static_cast<uint32_t>(std::min<uint64_t>(
            std::max<uint64_t>(totalTris, 1ull),
            std::min<uint64_t>(kMaxChunkTris, std::max<uint64_t>(1ull, impl->maxChunkPoints / impl->samplesPerTri))));
        impl->maxChunkPoints = std::max<uint32_t>(impl->maxChunkPoints, impl->maxChunkTris * impl->samplesPerTri);

        impl->workTrisBuf = CreateStorageBuffer(nullptr, static_cast<size_t>(impl->maxChunkTris) * sizeof(GPULightmapTri), true);
        impl->outRadianceBuf = CreateStorageBuffer(nullptr, static_cast<size_t>(impl->maxChunkPoints) * sizeof(glm::vec4), true);

        // 4. Bind descriptor set & build compute pipeline.
        impl->descriptors = RHIDescriptorSet::Create();
        impl->descriptors->BindStorageBuffer(0, impl->workTrisBuf);
        impl->descriptors->BindStorageBuffer(1, impl->outRadianceBuf);
        impl->descriptors->BindStorageBuffer(2, impl->materialsBuf);
        impl->descriptors->BindStorageBuffer(3, impl->lightsBuf);
        impl->descriptors->BindStorageBuffer(9, impl->instancesBuf);
        impl->descriptors->BindStorageBuffer(11, impl->trianglesBuf);
        impl->descriptors->BindStorageBuffer(12, impl->attribsBuf);
        if (impl->useRayQuery)
        {
            impl->descriptors->BindAccelerationStructure(13, impl->rayTracing);
        }
        else
        {
            impl->descriptors->BindStorageBuffer(8, impl->tlasNodesBuf);
            impl->descriptors->BindStorageBuffer(10, impl->blasNodesBuf);
        }

        PipelineDesc pipeDesc;
        pipeDesc.shader = impl->shader;
        pipeDesc.isCompute = true;
        pipeDesc.pushConstantSize = sizeof(GPULightmapPush);
        pipeDesc.descriptorSets = { impl->descriptors };
        impl->pipeline = RHIPipeline::Create(pipeDesc);
        if (!impl->pipeline)
            throw std::runtime_error("Failed to create GPU lightmap bake compute pipeline.");

        // Commit descriptor set writes once (buffer bindings stay constant across all chunks).
        impl->descriptors->Apply(0);

        if (impl->progress)
            impl->progress->stage.store(static_cast<uint32_t>(BakeStage::Baking), std::memory_order_release);

        return std::unique_ptr<GpuBakeSession>(new GpuBakeSession(std::move(impl)));
    }

    bool GpuBakeSession::Step(RHICommandBuffer& cmd)
    {
        if (!m_Impl || m_Impl->done)
            return false;

        try
        {
            // 1. Read back the previous frame's GPU chunk (waits for completion first).
            if (m_Impl->chunkInFlight)
                m_Impl->ReadbackInFlightChunk();

            // 2. Check cancellation.
            if (m_Impl->cancelled || (m_Impl->progress && m_Impl->progress->IsCancelRequested()))
            {
                m_Impl->cancelled = true;
                m_Impl->error = "Bake cancelled.";
                m_Impl->done = true;
                if (m_Impl->progress)
                    m_Impl->progress->stage.store(static_cast<uint32_t>(BakeStage::Cancelled), std::memory_order_release);
                m_Impl->ReleaseGpuResources();
                return false;
            }

            // 3. Pack next chunk of non-degenerate receiver triangles across atlases.
            m_Impl->workTriScratch.clear();
            m_Impl->inFlightTris.clear();
            m_Impl->inFlightSkippedTris = 0;

            while (m_Impl->curAtlasIdx < m_Impl->in.instances.size() &&
                   m_Impl->workTriScratch.size() < m_Impl->maxChunkTris)
            {
                const size_t atlasIdx = m_Impl->curAtlasIdx;
                const auto& instance = m_Impl->in.instances[atlasIdx];
                const auto& mesh = m_Impl->in.meshes[instance.meshIndex];
                const uint32_t totalAtlasTris = static_cast<uint32_t>(mesh.indices.size() / 3);
                auto& pa = m_Impl->EnsurePendingAtlas(atlasIdx);
                const glm::mat3 normalMat = glm::transpose(glm::inverse(glm::mat3(instance.objectToWorld)));

                while (m_Impl->curTriIdx < totalAtlasTris &&
                       m_Impl->workTriScratch.size() < m_Impl->maxChunkTris)
                {
                    const uint32_t tri = m_Impl->curTriIdx++;
                    const auto* ix = mesh.indices.data() + tri * 3;
                    glm::vec3 p[3], n[3];
                    for (int c = 0; c < 3; ++c)
                    {
                        p[c] = glm::vec3(instance.objectToWorld * glm::vec4(mesh.positions[ix[c]], 1.0f));
                        n[c] = normalMat * mesh.normals[ix[c]];
                    }
                    const glm::vec3 face = glm::cross(p[1] - p[0], p[2] - p[0]);
                    if (!(glm::dot(face, face) > 1e-20f))
                    {
                        if (pa.remainingTris > 0)
                            --pa.remainingTris;
                        ++m_Impl->inFlightSkippedTris;
                        continue;
                    }
                    m_Impl->workTriScratch.push_back({
                        glm::vec4(p[0], 0.0f), glm::vec4(p[1], 0.0f), glm::vec4(p[2], 0.0f),
                        glm::vec4(n[0], 0.0f), glm::vec4(n[1], 0.0f), glm::vec4(n[2], 0.0f)
                    });
                    m_Impl->inFlightTris.push_back({ atlasIdx, tri });
                }

                // If an atlas consisted solely of degenerate triangles, finalize it right away.
                if (pa.remainingTris == 0)
                    m_Impl->FinalizeAtlasIfComplete(atlasIdx);

                if (m_Impl->curTriIdx >= totalAtlasTris)
                {
                    m_Impl->curTriIdx = 0;
                    ++m_Impl->curAtlasIdx;
                }
            }

            // 4. If nothing left to dispatch, we're done!
            if (m_Impl->workTriScratch.empty())
            {
                if (m_Impl->inFlightSkippedTris > 0 && m_Impl->progress)
                {
                    m_Impl->progress->completedTriangles.fetch_add(m_Impl->inFlightSkippedTris, std::memory_order_relaxed);
                    m_Impl->inFlightSkippedTris = 0;
                }
                m_Impl->done = true;
                if (m_Impl->progress)
                    m_Impl->progress->stage.store(static_cast<uint32_t>(BakeStage::Finished), std::memory_order_release);
                m_Impl->ReleaseGpuResources();
                return false;
            }

            // 5. Upload work triangles & record compute dispatch into the active frame command buffer.
            m_Impl->workTrisBuf->Upload(
                m_Impl->workTriScratch.data(),
                static_cast<uint32_t>(m_Impl->workTriScratch.size() * sizeof(GPULightmapTri)));

            const uint32_t totalPoints = static_cast<uint32_t>(m_Impl->workTriScratch.size()) * m_Impl->samplesPerTri;
            GPULightmapPush push{
                { totalPoints, m_Impl->samplesPerTri, m_Impl->intervals, m_Impl->samples },
                { m_Impl->lightCount, 0u, 0u, 0u }
            };

            cmd.BindPipeline(m_Impl->pipeline);
            cmd.BindDescriptorSet(m_Impl->descriptors, 0);
            cmd.PushConstants(&push, sizeof(push));
            cmd.Dispatch((totalPoints + 63u) / 64u, 1u, 1u);
            cmd.ResourceBarrier(BarrierFlags::HostRead);
            m_Impl->chunkInFlight = true;
            return true;
        }
        catch (const std::exception& e)
        {
            m_Impl->error = e.what();
            m_Impl->done = true;
            if (m_Impl->progress)
                m_Impl->progress->stage.store(static_cast<uint32_t>(BakeStage::Failed), std::memory_order_release);
            m_Impl->ReleaseGpuResources();
            return false;
        }
    }

    void GpuBakeSession::Cancel()
    {
        if (!m_Impl)
            return;
        m_Impl->cancelled = true;
        if (m_Impl->progress)
            m_Impl->progress->RequestCancel();
    }

    bool GpuBakeSession::IsDone() const { return !m_Impl || m_Impl->done; }
    bool GpuBakeSession::IsCancelled() const { return m_Impl && m_Impl->cancelled; }
    bool GpuBakeSession::UsingHardwareRayQuery() const { return m_Impl && m_Impl->useRayQuery; }
    const std::string& GpuBakeSession::GetBackendName() const
    {
        static const std::string kEmpty;
        return m_Impl ? m_Impl->backendName : kEmpty;
    }
    const std::string& GpuBakeSession::GetError() const
    {
        static const std::string kEmpty;
        return m_Impl ? m_Impl->error : kEmpty;
    }
    std::shared_ptr<Data> GpuBakeSession::TakeResult()
    {
        if (!m_Impl || !m_Impl->done || m_Impl->cancelled || !m_Impl->error.empty())
            return nullptr;
        return std::move(m_Impl->result);
    }
}

#include "Scene/LightmapBake.h"
#include "Scene/LocalLights.h"
#include "Pipeline/PathTracing/PathTraceScene.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>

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

        Inputs Gather(Scene& scene, uint32_t cell)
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
                    texels += side * side;
                    if (texels > MaxTexels)
                        throw std::runtime_error("Lightmap exceeds 4M texels. Lower resolution or reduce static geometry.");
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

        Atlas BakeAtlas(const Inputs& in, const BVHSceneData& bvh, size_t index, int samples, uint32_t cell)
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
            std::vector<glm::vec3> pixels(side * side, glm::vec3(0));
            std::vector<glm::vec3> grid((intervals + 1) * (intervals + 1));
            float peak = 0;
            for (uint32_t tri = 0; tri < a.triangles; ++tri)
            {
                const auto* ix = mesh.indices.data() + tri * 3;
                glm::vec3 p[3], n[3];
                for (int c = 0; c < 3; ++c)
                {
                    p[c] = glm::vec3(a.model * glm::vec4(mesh.positions[ix[c]], 1));
                    n[c] = normals * mesh.normals[ix[c]];
                }
                const glm::vec3 face = glm::cross(p[1] - p[0], p[2] - p[0]);
                if (!(glm::dot(face, face) > 1e-20f)) continue;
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
                        pixels[(oy+y)*side+ox+x] = grid[sy * (intervals + 1) + sx];
                    }
            }
            a.range = peak > 0 ? peak : 1.0f;
            a.rgba.resize(pixels.size() * 4, 255);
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
            }
        }
        return stats;
    }

    std::future<std::shared_ptr<Data>> StartBake(Scene& scene, int raysPerTexel, uint32_t cellSize)
    {
        const uint32_t cell = std::clamp(cellSize, MinCell, MaxCell);
        auto inputs = Gather(scene, cell);
        return std::async(std::launch::async, [in = std::move(inputs), samples = std::clamp(raysPerTexel, 1, 128), cell] {
            BVHSceneData bvh;
            BuildSceneBVH(in.meshes, in.instances, {}, bvh);
            auto result = std::make_shared<Data>();
            for (size_t i = 0; i < in.instances.size(); ++i)
                if (!result->atlases.emplace(in.surfaces[i].key, BakeAtlas(in, bvh, i, samples, cell)).second)
                    throw std::runtime_error("Duplicate static submesh ID");
            return result;
        });
    }
}

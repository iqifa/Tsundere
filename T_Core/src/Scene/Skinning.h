#pragma once

#include "Scene/Mesh.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

// Runtime pose in mesh space. The animation system supplies final matrices
// (including inverse bind), in Model::bones order. The imported mesh is immutable.
struct SkinPose
{
    struct Part
    {
        MeshGeometryId identity;
        uint64_t sourceID = 0, sourceRevision = 0, drawnRevision = 0;
        Ref<RHIMesh> output;
        bool gpuEligible = false;
    };

    std::vector<glm::mat4> matrices;
    uint64_t revision = 0, uploadedRevision = 0;
    Ref<RHIBuffer> palette;
    std::vector<Ref<Part>> parts;

    // The AS update waits for the skinning dispatch before returning, so the
    // next pose can reuse its host-visible palette, including across submeshes.
    Ref<RHIBuffer> UploadPalette()
    {
        if (uploadedRevision != revision)
        {
            const auto bytes = uint32_t(matrices.size() * sizeof(glm::mat4));
            if (!palette || palette->GetSize() != bytes)
                palette = RHIBuffer::Create({bytes, BufferUsage::Storage, true, matrices.data()});
            else
                palette->Upload(matrices.data(), bytes);
            uploadedRevision = revision;
        }
        return palette;
    }

    Ref<Part> Resolve(size_t index, const Mesh& source)
    {
        if (parts.size() <= index)
            parts.resize(index + 1);
        auto& part = parts[index];
        if (!part || part->sourceID != source.GeometryId.Get())
        {
            part = CreateRef<Part>();
            part->sourceID = source.GeometryId.Get();
            part->sourceRevision = UINT64_MAX;
        }
        if (part->sourceRevision != source.GeometryRevision)
        {
            part->sourceRevision = source.GeometryRevision;
            part->output.reset();
            part->drawnRevision = 0;
            // A filtered primitive list would not match the original index buffer.
            part->gpuEligible = std::all_of(source.indices.begin(), source.indices.end(),
                [&](uint32_t i) { return i < source.vertices.size() &&
                    std::isfinite(source.vertices[i].Position.x) &&
                    std::isfinite(source.vertices[i].Position.y) &&
                    std::isfinite(source.vertices[i].Position.z); });
        }
        return part;
    }

    // Software BVH, CPU-only snapshots and raster without a hardware scene.
    // Keep the conventions here in sync with SkinMesh.shader.
    std::vector<Vertex> Deform(const Mesh& mesh) const
    {
        auto vertices = mesh.vertices;
        auto unit = [](const glm::vec3& v)
        {
            float l2 = glm::dot(v, v);
            return l2 > 1e-24f && std::isfinite(l2) ? v * glm::inversesqrt(l2) : glm::vec3(0);
        };
        for (auto& v : vertices)
        {
            float sum = 0;
            glm::mat4 skin(0);
            for (int k = 0; k < MAX_BONE_INFLUENCE; ++k)
            {
                const int id = v.m_BoneIDs[k];
                const float w = v.m_Weights[k];
                if (id >= 0 && size_t(id) < matrices.size() && w > 0 && std::isfinite(w))
                {
                    skin += matrices[id] * w;
                    sum += w;
                }
            }
            if (!(sum > 0) || !std::isfinite(sum))
                continue;
            skin /= sum;
            const glm::mat3 linear(skin);
            const auto normal = std::abs(glm::determinant(linear)) > 1e-8f
                ? glm::transpose(glm::inverse(linear)) : linear;
            v.Position = glm::vec3(skin * glm::vec4(v.Position, 1));
            v.Normal = unit(normal * v.Normal);
            v.Tangent = unit(linear * v.Tangent);
            v.Bitangent = unit(linear * v.Bitangent);
        }
        return vertices;
    }
};

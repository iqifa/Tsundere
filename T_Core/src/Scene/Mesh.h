#pragma once
#ifndef MESH_H
#define MESH_H

#include "Scene/Vertex.h"           // Vertex struct + MAX_BONE_INFLUENCE
#include "Core/Assets/MeshAsset.h"  // MeshAsset (CPU mesh data)
#include "Platform/RenderAPI.h"     // backend selector — provides RHIMesh + GLMesh factory
#include "Scene/SceneChanges.h"     // MeshGeometryId
#include <cstddef>                  // offsetof

// ---------------------------------------------------------------------------
// Mesh — 场景网格
//
// CPU 数据（vertices, indices）：长期保留，供 BVH 构建、物理等使用。
// GPU 数据（gpuMesh）：通过 setupMesh() 在主 GL 线程上传，可延迟调用。
//
// 两阶段构造：
//   1. CreatePending(v, i)  — CPU only，可在任意线程构造（异步加载）
//   2. setupMesh()          — 主线程：从 CPU 数据创建 RHIMesh（VAO/VBO/IBO）
//
// IsGPUReady() == false 时禁止渲染该 Mesh。
// ---------------------------------------------------------------------------
class Mesh {
public:
    // CPU 数据（公开，供 BVH/物理访问）
    std::vector<Vertex>        vertices;
    std::vector<unsigned int>  indices;

    // GPU 数据：由 setupMesh() 创建，析构时通过 GPUDeletionQueue 安全释放
    Ref<RHIMesh> gpuMesh;

    // Shared model state: affects preview and every scene instance.
    bool Active = true;
    // Import index stays stable when another submesh is removed in the editor.
    uint32_t SourceIndex = 0;

    // 几何身份 + 版本：派生加速结构（PT 的 BLAS）以 (GeometryId, GeometryRevision) 缓存。
    // 就地修改 vertices / indices 之后必须调用 SceneChanges::NotifyMeshGeometry(mesh)。
    MeshGeometryId GeometryId;
    uint64_t GeometryRevision = 0;

    Mesh() = default;

    // 同步构造：立即上传 GPU（仅在主 GL 线程调用）
    Mesh(std::vector<Vertex>& verts, std::vector<unsigned int>& idx)
    {
        vertices = verts;
        indices  = idx;
        setupMesh();
    }

    // ── 异步加载用：CPU only，不调用任何 GL ──
    // 返回一个 gpuMesh == nullptr 的 Mesh（IsGPUReady() == false）。
    // 后续在主线程调用 setupMesh() 完成 GPU 上传。
    static Mesh CreatePending(std::vector<Vertex>& verts, std::vector<unsigned int>& idx)
    {
        Mesh m;
        m.vertices = std::move(verts);
        m.indices  = std::move(idx);
        return m;
    }

    // ── 从 MeshAsset 构造（仅移动 CPU 数据，不上传 GPU） ──
    static Mesh CreateFromAsset(MeshAsset&& asset)
    {
        Mesh m;
        m.vertices = std::move(asset.vertices);
        m.indices  = std::move(asset.indices);
        return m;
    }

    // GPU 上传（主 GL 线程）
    void setupMesh()
    {
        if (vertices.empty()) return;
        gpuMesh = CreateGPU(vertices, indices);
    }

    static Ref<RHIMesh> CreateGPU(const std::vector<Vertex>& vertices,
                                  const std::vector<unsigned int>& indices)
    {
        VertexLayout layout;
        layout.stride = sizeof(Vertex);
        layout.attributes = {
            { 0, VertexFormat::Float3, offsetof(Vertex, Position) },
            { 1, VertexFormat::Float3, offsetof(Vertex, Normal) },
            { 2, VertexFormat::Float2, offsetof(Vertex, TexCoords) },
            { 3, VertexFormat::Float3, offsetof(Vertex, Tangent) },
            { 4, VertexFormat::Float3, offsetof(Vertex, Bitangent) },
            { 5, VertexFormat::Int4,   offsetof(Vertex, m_BoneIDs) },
            { 6, VertexFormat::Float4, offsetof(Vertex, m_Weights) },
        };

        MeshDesc desc;
        desc.vertexData  = vertices.data();
        desc.vertexCount = (uint32_t)vertices.size();
        desc.indexData   = indices.data();
        desc.indexCount  = (uint32_t)indices.size();
        desc.layout      = layout;

        return RHIMesh::Create(desc);
    }

    bool IsGPUReady() const { return gpuMesh != nullptr; }

    void Bind()   const { if (gpuMesh) gpuMesh->Bind(); }
    void UnBind() const { if (gpuMesh) gpuMesh->Unbind(); }
};

#endif // MESH_H

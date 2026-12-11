#pragma once
#include "Pipeline/Passes/PassCommon.h"
#include "Pipeline/PathTracing/PathTraceScene.h"
#include "Scene/LightmapBake.h"
#include <numeric>

// Runs inside either opaque pass so MSAA, HDR, velocity and TAA use the same
// attachments and jitter as the base surface. All descriptors are private.
class LightmapApply
{
    struct VertexData { glm::vec3 position; glm::vec2 atlasUV, materialUV; };
    struct Receiver { glm::vec4 diffuseScale, tilingOffset; glm::uvec4 flags; };
    struct DrawData
    {
        uint64_t meshID = 0, revision = 0;
        Ref<RHIMesh> geometry;
        Ref<RHITexture2D> atlas, albedo;
        Ref<RHIBuffer> uniform;
        Ref<RHIDescriptorSet> descriptors;
        Receiver receiver{};
    };
    std::shared_ptr<const Lightmap::Data> m_Data;
    std::map<Lightmap::Key, DrawData> m_Draws;
    Ref<RHIShader> m_Shader;
    Ref<RHIPipeline> m_Pipeline;
    uint32_t m_Samples = 0;

    static VertexLayout Layout()
    {
        VertexLayout layout;
        layout.stride = sizeof(VertexData);
        layout.attributes = {{0, VertexFormat::Float3, offsetof(VertexData, position)},
                             {1, VertexFormat::Float2, offsetof(VertexData, atlasUV)},
                             {2, VertexFormat::Float2, offsetof(VertexData, materialUV)}};
        return layout;
    }

    static void PrepareGeometry(DrawData& d, const Mesh& mesh, const Lightmap::Atlas& a)
    {
        d.meshID = mesh.GeometryId.Get();
        d.revision = mesh.GeometryRevision;
        if (a.triangles * size_t(3) != mesh.indices.size() || Lightmap::GeometryHash(mesh) != a.geometry)
            return;
        const uint32_t cell = a.cell >= Lightmap::MinCell ? a.cell : Lightmap::DefaultCell;
        const auto side = Lightmap::Side(a.triangles, cell);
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
        }
        d.descriptors->Apply(0);
    }

public:
    void Draw(Scene& scene, RHICommandBuffer& cmd, const glm::mat4& viewProjection,
              const Ref<RHITexture2D>& white, uint32_t samples, bool forwardOnly)
    {
        if (m_Data != scene.lightmap || samples != m_Samples)
        {
            if (!m_Draws.empty()) RHIContext::Get()->WaitIdle();
            m_Pipeline.reset();
            m_Draws.clear();
            m_Data = scene.lightmap;
            m_Samples = samples;
        }
        if (!m_Data || !m_Data->applied) return;
        for (auto [id, tag, transform, renderer] :
            scene.m_Registry.view<Component::Tag, Component::Transform, Component::MeshRender>().each())
        {
            if (!tag.Static || !scene.IsActive(id) || renderer.ModelPath.empty() || renderer.materials.empty()) continue;
            const auto model = My_map::GetModel(renderer.ModelPath);
            if (!model) continue;
            const auto world = transform.GetTransform();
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
                auto& d = m_Draws[key];
                if (d.meshID != mesh.GeometryId.Get() || d.revision != mesh.GeometryRevision)
                {
                    if (d.geometry) RHIContext::Get()->WaitIdle();
                    d = {};
                    PrepareGeometry(d, mesh, it->second);
                }
                if (!d.geometry || !d.atlas) continue;
                BindReceiver(d, mat, it->second.range, white);
                if (!m_Pipeline)
                {
                    if (!m_Shader) m_Shader = RHIShader::Create("res/shaders/LightmapApply.shader");
                    if (!m_Shader) return;
                    PipelineDesc desc;
                    desc.shader = m_Shader;
                    desc.vertexLayout = Layout();
                    desc.depthOp = CompareOp::Equal;
                    desc.depthWrite = false;
                    desc.srcBlend = desc.dstBlend = BlendFactor::One;
                    desc.pushConstantSize = sizeof(DrawPushConstants);
                    desc.descriptorSets = {d.descriptors};
                    desc.renderingSignature.colorFormats = {Format::RGBA16F, Format::RG16F};
                    desc.renderingSignature.depthFormat = Format::D24_UNORM_S8_UINT;
                    desc.renderingSignature.sampleCount = samples;
                    m_Pipeline = RHIPipeline::Create(desc);
                    if (!m_Pipeline) return;
                }
                cmd.BindPipeline(m_Pipeline);
                cmd.BindDescriptorSet(d.descriptors);
                PushDrawModel(cmd, world, viewProjection);
                d.geometry->Draw(cmd);
            }
        }
    }
};

#include "Core/Window.h"
#include "Pipeline/Passes/DeferredLight.h"
#include "Pipeline/Passes/GBufferPass.h"
#include "Pipeline/Passes/SurfelGIPass.h"
#include "Platform/RHI/RHIContext.h"
#include "Trans/SceneCamera.h"

#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace
{
    constexpr uint32_t Size = 96;
    constexpr uint32_t TestBudget = 8192;
    constexpr std::array<const char*, 6> DiagnosticInputs = {
        "SurfelGI.Work", "SurfelGI.Rays", "SurfelGI.Bins",
        "SurfelGI.DepthScale", "SurfelGI.Pool", "SurfelGI.Grid"};
    using Pixels = std::array<glm::vec4, 9>;

    void Check(bool condition, const char* message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    class ReadbackPass final : public RenderGraphPass
    {
    public:
        explicit ReadbackPass(const Ref<SurfelGIPass>& owner) : m_Owner(owner)
        {
            m_Values = RHIBuffer::Create({sizeof(Pixels), BufferUsage::Storage, true, nullptr});
            m_Set = RHIDescriptorSet::Create();
            for (uint32_t binding = 0; binding < 3; ++binding)
                m_Set->BindTexture(binding, nullptr, binding);
            m_Set->BindStorageBuffer(3, m_Values);
            for (uint32_t index = 0; index < DiagnosticInputs.size(); ++index)
                m_Set->BindStorageBuffer(4 + index, m_Values);
            m_Set->BindTexture(10, nullptr, 10);
            PipelineDesc pipe;
            pipe.isCompute = true;
            pipe.pushConstantSize = sizeof(glm::uvec4);
            pipe.shader = RHIShader::CreateCompute("tests/shaders/SurfelGIReadback.shader");
            pipe.descriptorSets = {m_Set};
            Check(!!pipe.shader, "Readback shader");
            m_Pipeline = RHIPipeline::Create(pipe);
            Check(!!m_Pipeline, "Readback pipeline");
        }

        const char* GetName() const override { return "Readback"; }
        void DiagnoseNextFrame() { m_Diagnose = true; }

        void Setup(RenderGraphBuilder& builder) override
        {
            m_Deferred = builder.ReadTexture("ForwardOpaque.SceneColor");
            m_Surfel = builder.ReadTexture("SurfelGI.Irradiance");
            m_Normal = builder.ReadTexture("Gbuffer.Normal");
            m_Atlas = builder.ReadTexture("SurfelGI.DepthAtlas");
            for (size_t i = 0; i < DiagnosticInputs.size(); ++i)
                m_Diagnostics[i] = builder.ReadBuffer(DiagnosticInputs[i]);
        }

        void Execute(RenderGraphContext& context) override
        {
            auto* deferred = context.GetTexture(m_Deferred);
            auto* surfel = m_Surfel.id != InvalidResourceId ? context.GetTexture(m_Surfel) : nullptr;
            Check(deferred && context.GetTexture(m_Normal), "Missing graph input to readback");
            m_Set->Reset();
            m_Set->BindTexture(0, deferred, 0);
            m_Set->BindTexture(1, surfel ? surfel : deferred, 1);
            m_Set->BindTexture(2, context.GetTexture(m_Normal), 2);
            m_Set->BindStorageBuffer(3, m_Values);
            const bool diagnose = m_Diagnose && surfel;
            for (uint32_t i = 0; i < DiagnosticInputs.size(); ++i)
            {
                auto* buffer = diagnose && m_Diagnostics[i].id != InvalidResourceId ?
                    context.GetBuffer(m_Diagnostics[i]) : nullptr;
                Check(!diagnose || buffer, "Missing GI diagnostic buffer");
                m_Set->BindStorageBuffer(4 + i, buffer ? Ref<RHIBuffer>(m_Owner, buffer) : m_Values);
            }
            auto* atlas = diagnose && m_Atlas.id != InvalidResourceId ? context.GetTexture(m_Atlas) : nullptr;
            Check(!diagnose || atlas, "Surfel depth atlas unavailable");
            m_Set->BindTexture(10, atlas ? atlas : deferred, 10);
            m_Set->Apply(0);
            auto& cmd = context.GetCmd();
            cmd.BindPipeline(m_Pipeline);
            cmd.BindDescriptorSet(m_Set, 0);
            const glm::uvec4 diagnostic(diagnose ? TestBudget : 0, 0, 0, 0);
            cmd.PushConstants(&diagnostic, sizeof(diagnostic));
            cmd.Dispatch(1);
            m_Diagnose = false;
            cmd.ResourceBarrier(BarrierFlags::HostRead);
        }

        Pixels GetPixels() const
        {
            const auto* data = static_cast<const Pixels*>(m_Values->Map());
            Check(data != nullptr, "Readback map failed");
            const auto values = *data;
            m_Values->Unmap();
            return values;
        }

    private:
        Ref<SurfelGIPass> m_Owner;
        Ref<RHIPipeline> m_Pipeline;
        Ref<RHIDescriptorSet> m_Set;
        Ref<RHIBuffer> m_Values;
        RGTextureHandle m_Deferred, m_Surfel, m_Normal, m_Atlas;
        std::array<RGBufferHandle, DiagnosticInputs.size()> m_Diagnostics{};
        bool m_Diagnose = false;
    };

    class TestAOPass final : public RenderGraphPass
    {
    public:
        const char* GetName() const override { return "SSAO"; }
        void Setup(RenderGraphBuilder& builder) override
        {
            RDGTextureDesc desc;
            desc.width = Size;
            desc.height = Size;
            desc.format = Format::R8_UNORM;
            desc.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled;
            builder.SetColorOutput(0, builder.CreateTexture("AO", desc), RGLoadOp::Clear,
                                   {0.25f, 0.25f, 0.25f, 1.0f});
        }
        void Execute(RenderGraphContext&) override {}
    };

    Entity Quad(Scene& scene, const char* name, float extent, float z, float nz, glm::vec4 albedo)
    {
        auto entity = scene.CreateEntity(name);
        auto& renderer = entity.AddComponent<Component::MeshRender>();
        renderer.ModelPath = std::filesystem::absolute(std::string("build/surfel-gi-tests/") + name + ".obj").string();
        std::ofstream(renderer.ModelPath) << "# In-memory test mesh\n";
        auto model = CreateRef<Model>();
        auto& mesh = model->meshes.emplace_back();
        mesh.vertices = {Vertex({-extent, -extent, z}), Vertex({extent, -extent, z}),
                         Vertex({extent, extent, z}), Vertex({-extent, extent, z})};
        for (auto& vertex : mesh.vertices)
            vertex.Normal = {0, 0, nz};
        mesh.indices = nz > 0 ? std::vector<uint32_t>{0, 1, 2, 0, 2, 3} :
                                std::vector<uint32_t>{0, 2, 1, 0, 3, 2};
        mesh.setupMesh();
        My_map::m_ModleMap[renderer.ModelPath] = model;
        auto shader = RHIShader::Create("res/shaders/GBuffer.shader");
        Check(!!shader, "Fixture G-buffer shader");
        auto material = CreateRef<Engine::Material>(name, shader);
        material->SetVec4("u_BaseColor", albedo);
        material->SetFloat("u_Metallic", 0);
        renderer.materials = {material};
        return entity;
    }

    void Run(RHIContext& context)
    {
        std::filesystem::create_directories("build/surfel-gi-tests");
        auto scene = CreateRef<Scene>();
        auto receiver = Quad(*scene, "White receiver", 2, 0, 1, glm::vec4(1));
        auto wall = Quad(*scene, "Off-screen red reflector", 6, 3, -1, glm::vec4(0.95f, 0.04f, 0.02f, 1));
        auto sun = scene->CreateEntity("White directional");
        auto& light = sun.AddComponent<Component::Light>();
        light.Ambient = 0;
        light.Intensity = 5;
        sun.GetComponent<Component::Transform>().Rotation =
            Component::LightRotationFromDirection(glm::normalize(glm::vec3(1, 0, 0.55f)));

        SceneCamera camera(glm::vec3(0, 0, 2));
        currentcamera = &camera;
        const glm::mat4 view = glm::lookAtRH(camera.getpos(), glm::vec3(0), glm::vec3(0, 1, 0));
        const glm::mat4 projection = glm::orthoRH_ZO(-1.f, 1.f, -1.f, 1.f, 0.1f, 10.f);
        Check((projection * view * glm::vec4(0, 0, 3, 1)).z < 0.0f, "Reflector is inside the camera frustum");

        auto shared = CreateRef<RGFrameData>();
        shared->IBLEnabled = false;
        auto gbuffer = CreateRef<GbufferPass>(scene, shared);
        auto surfel = CreateRef<SurfelGIPass>(shared);
        surfel->SetRayBudget(TestBudget);
        auto deferred = CreateRef<DeferredLightPass>(scene, shared);
        auto forward = CreateRef<ForwardOpaquePass>(scene, shared);
        auto readback = CreateRef<ReadbackPass>(surfel);
        for (const auto& pass : std::array<Ref<RenderGraphPass>, 4>{gbuffer, surfel, deferred, forward})
            pass->SetViewportSize(Size, Size);

        RenderGraph graph;
        auto setup = [&](bool enabled, bool withAO = false)
        {
            graph.Reset();
            shared->SurfelGIActive = enabled;
            graph.AddPass(gbuffer);
            if (enabled)
                graph.AddPass(surfel);
            if (withAO)
                graph.AddPass(CreateRef<TestAOPass>());
            graph.AddPass(deferred);
            graph.AddPass(forward);
            graph.AddPass(readback);
            graph.Compile();
        };
        auto render = [&]
        {
            context.BeginFrame();
            Check(context.IsFrameActive(), "Vulkan frame unavailable");
            shared->BeginCameraFrame(view, projection, Size, Size, &camera);
            graph.Execute(context);
            shared->EndCameraFrame();
            context.EndFrame();
        };

        setup(false);
        Check(graph.GetTextureByName("SurfelGI.Irradiance").id == InvalidResourceId, "GI allocated while disabled");
        render();
        context.WaitIdle();
        const auto disabled = readback->GetPixels();
        Check(disabled[2].z > 0.9f, "Receiver missing in the G-buffer");
        Check(disabled[3].x == 1.0f && std::abs(disabled[3].y - 1.0f / 17.0f) < 1e-5f && disabled[3].z == 0,
              "Radial depth does not match the single-sided Chebyshev bound");
        Check(disabled[4] == glm::vec4(6, 1, 1, 32) && disabled[5] == glm::vec4(24, 4, 4, 30001),
              "GIBS proportional allocation failed upscaling, downscaling or exact rounding");
        Check(disabled[6] == glm::vec4(1), "Grid failed a center, slice, face or oriented disk overlap case");
        Check(disabled[0].r < 0.001f, "The receiver is lit with GI disabled");

        // Seed a green atlas so we can distinguish baked lighting from the red bounce.
        receiver.GetComponent<Component::Tag>().Static = true;
        const auto& renderer = receiver.GetComponent<Component::MeshRender>();
        const auto& mesh = My_map::GetModel(renderer.ModelPath)->meshes[0];
        scene->lightmap = CreateRef<Lightmap::Data>();
        scene->lightmap->applied = true;
        const auto uid = uint64_t(receiver.GetComponent<Component::ID>().id);
        auto& atlas = scene->lightmap->atlases[{uid, mesh.SourceIndex}];
        atlas.geometry = Lightmap::GeometryHash(mesh);
        atlas.triangles = static_cast<uint32_t>(mesh.indices.size() / 3);
        const auto side = Lightmap::Side(atlas.triangles, atlas.cell);
        atlas.rgba.resize(side * side * 4);
        for (size_t i = 0; i < atlas.rgba.size(); i += 4)
            atlas.rgba[i + 1] = atlas.rgba[i + 3] = 255;
        render();
        context.WaitIdle();
        const auto baked = readback->GetPixels();
        Check(baked[0].g > 0.5f && baked[0].r < 0.001f, "Lightmap control did not apply");

        shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
        shared->HardwareScene->Update(*scene);
        Check(SurfelGIPass::HasScene(shared->HardwareScene) && !shared->ShadowTLAS,
              "GI requires a complete ray scene independent of the shadow TLAS");
        Check(surfel->Prepare(), "Surfel GI pipeline");
        setup(true);
        for (int i = 0; i < 31; ++i)
            render();
        readback->DiagnoseNextFrame();
        render();
        context.WaitIdle();
        const auto bounced = readback->GetPixels();
        Check(bounced[1].a > 0.5f, "Receiver lacks valid surfel coverage");
        Check(bounced[1].r > 0.15f && bounced[1].r > 10 * bounced[1].g, "Off-screen red bounce missing");
        Check(bounced[0].r > 0.1f && bounced[0].r > 10 * bounced[0].g, "Deferred did not apply red indirect light");

        Check(bounced[7].x > 0 && bounced[7].x < TestBudget && bounced[7].y == TestBudget && bounced[7].w == 0,
              "Live GPU grid membership or ray-bin permutation failed");
        Check(bounced[7].z == 0, "Far hits or misses created a false directional blocker");

        Check(bounced[8].x > 0 && bounced[8].y > 0, "Directional guide did not contribute rays");
        setup(true, true);
        render();
        context.WaitIdle();
        const auto ao = readback->GetPixels();
        Check(ao[1].r > 0.15f && std::abs(ao[0].r / ao[1].r - 0.25f * bounced[0].r / bounced[1].r) < 0.05f,
              "Deferred surfel indirect diffuse did not retain SSAO");
        setup(true);

        auto blocker = Quad(*scene, "Close depth witness", 0.24f, 0.14f, -1, glm::vec4(1));
        blocker.GetComponent<Component::Transform>().Position.x = 0.55f;
        shared->HardwareScene->Update(*scene);
        for (int i = 0; i < 15; ++i)
            render();
        readback->DiagnoseNextFrame();
        render();
        context.WaitIdle();
        const auto occluded = readback->GetPixels();
        Check(occluded[7].z > 0 && occluded[7].w == 0, "Actual near hits failed to write single-hemisphere depth moments");

        scene->DestoryEntity(blocker);
        scene->DestoryEntity(wall);
        shared->HardwareScene->Update(*scene);
        for (int i = 0; i < 12; ++i)
            render();
        context.WaitIdle();
        const auto removed = readback->GetPixels();
        Check(removed[1].a > 0.5f && removed[1].r < 0.001f && removed[0].r < 0.001f,
              "Red light survived removal of the off-screen reflector");

        receiver.GetComponent<Component::Transform>().Position.z = -0.15f;
        SceneChanges::Notify(SceneChanges::Category::InstanceTransform);
        shared->HardwareScene->Update(*scene);
        readback->DiagnoseNextFrame();
        render();
        context.WaitIdle();
        const auto moved = readback->GetPixels();
        Check(moved[8].w > 0 && moved[8].z == moved[8].w && moved[8].y == bounced[8].y,
              "Existing surfels did not follow the receiver instance while retaining identity");
        receiver.GetComponent<Component::Transform>().Position.z = 0.0f;
        SceneChanges::Notify(SceneChanges::Category::InstanceTransform);

        setup(false);
        render();
        context.WaitIdle();
        const auto restored = readback->GetPixels();
        Check(scene->lightmap->applied && restored[0].g > 0.5f && restored[0].r < 0.001f,
              "Baked lightmap did not resume when GI was disabled");

        std::cout << "PASS: Vulkan Deferred, Ray Query shadows disabled\n"
                  << "Reference red " << disabled[0].r << ", bounced RGB "
                  << bounced[0].r << " / " << bounced[0].g << " / " << bounced[0].b
                  << ", coverage " << bounced[1].a << ", reflector removed " << removed[0].r
                  << ", baked green restored " << restored[0].g << '\n'
                  << "Requested " << bounced[7].x << ", sorted " << bounced[7].y
                  << ", near-hit depth bins " << occluded[7].z << ", guided rays " << bounced[8].x
                  << ", moved anchors " << moved[8].z << '\n';
        currentcamera = nullptr;
    }
}

int main() try
{
    Engine::Log::Init();
    std::unique_ptr<Engine::Window> window(Engine::Window::Create({"Surfel GI test", 320, 240}));
    auto context = RHIContext::Create(static_cast<GLFWwindow*>(window->GetWindow()));
    Check(RHIRayTracingScene::IsSupported(), "The acceptance test requires hardware Ray Query");
    int result = 0;
    try
    {
        Run(*context);
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        result = 1;
    }
    context->WaitIdle();
    currentcamera = nullptr;
    My_map::Clear();
    ShaderLibiray::Clear();
    context->Shutdown();
    RHIContext::Get().reset();
    return result;
}
catch (const std::exception& error)
{
    std::cerr << error.what() << '\n';
    return 1;
}

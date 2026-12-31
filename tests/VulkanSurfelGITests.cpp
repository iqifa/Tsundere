#include "Core/Window.h"
#include "Pipeline/Passes/DeferredLight.h"
#include "Pipeline/Passes/DepthPrepass.h"
#include "Pipeline/Passes/GBufferPass.h"
#include "Pipeline/Passes/GeometryPass.h"
#include "Pipeline/Passes/SurfelGIPass.h"
#include "Pipeline/Passes/TransparentPass.h"
#include "Platform/RHI/RHIContext.h"
#include "Platform/RHI/RHIVulkanContext.h"
#include "Platform/Vulkan/VulkanContext.h"
#include "Scene/SceneSerializer.h"
#include "Trans/SceneCamera.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>

namespace
{
    // Exercise the actual shader selection and bindings even on a device
    // that supports storage writes in fragment shaders.
    class ProbeFallbackContext final : public VulkanContext
    {
    public:
        using VulkanContext::VulkanContext;
        bool SupportsFragmentAtomics() const override { return false; }
    };

    constexpr uint32_t Size = 96;
    constexpr uint32_t TestBudget = 8192;
    constexpr std::array<const char*, 8> DiagnosticInputs = {
        "SurfelGI.Work", "SurfelGI.Rays", "SurfelGI.Bins",
        "SurfelGI.DepthScale", "SurfelGI.Pool", "SurfelGI.Grid", "SurfelGI.Anchors", "SurfelGI.CellMeans"};
    using Pixels = std::array<glm::vec4, 16>;
    struct Record
    {
        glm::vec4 positionRed, normalSamples;
        glm::uvec4 identity, usage;
        glm::vec4 shortMean, variance, lightingNormal;
    };
    static_assert(sizeof(Record) == 112 && sizeof(Pixels) == 256);
    constexpr uint32_t Capacity = 32768;
    using Surface = std::map<uint32_t, Record>;

    void Check(bool condition, const char* message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    float ExpectedSortedRays(const glm::vec4& rayStats, uint32_t budget)
    {
        return std::min(rayStats.x, float(budget));
    }

    struct MotionStats
    {
        float minMixed = 1, minRetention = 1, minSamples = 1e9f, minRed = 1e9f, maxRed = 0;

        void Observe(const Surface& original, const Surface& current)
        {
            Check(!original.empty() && !current.empty(), "Lost a tracked GI surface");
            float rays = 0, mixed = 0, samples = 0, red = 0, retained = 0;
            for (const auto& [id, s] : current)
            {
                auto old = original.find(id);
                if (old != original.end() && old->second.identity.y == s.identity.y)
                    ++retained;
                rays += s.identity.z;
                mixed += s.identity.w;
                samples += s.normalSamples.w;
                red += s.positionRed.w;
            }
            Check(rays > 0, "Tracked GI surface received no rays");
            minMixed = std::min(minMixed, mixed / rays);
            minRetention = std::min(minRetention, retained / original.size());
            minSamples = std::min(minSamples, samples / current.size());
            minRed = std::min(minRed, red / current.size());
            maxRed = std::max(maxRed, red / current.size());
        }
        void Print(const char* label) const
        {
            std::cout << label << " min mixed/retained/history, red range: " << minMixed << '/'
                      << minRetention << '/' << minSamples << ", " << minRed << '-' << maxRed << std::endl;
        }
    };

    class ReadbackPass final : public RenderGraphPass
    {
    public:
        explicit ReadbackPass(const Ref<SurfelGIPass>& owner) : m_Owner(owner)
        {
            m_Values = RHIBuffer::Create({sizeof(Pixels) + Capacity * sizeof(Record), BufferUsage::Storage, true, nullptr});
            m_Set = RHIDescriptorSet::Create();
            for (uint32_t binding = 0; binding < 3; ++binding)
                m_Set->BindTexture(binding, nullptr, binding);
            m_Set->BindStorageBuffer(3, m_Values);
            for (uint32_t index = 0; index < DiagnosticInputs.size(); ++index)
                m_Set->BindStorageBuffer(4 + index, m_Values);
            m_Set->BindTexture(12, nullptr, 12);
            m_Set->BindTexture(13, nullptr, 13);
            m_Set->BindTexture(14, nullptr, 14);
            m_Set->BindStorageBuffer(15, m_Values);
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
        void DiagnoseNextFrame(uint32_t budget = TestBudget) { m_Diagnose = budget; }
        bool checkProbes = false, checkSphere = false;
        enum class Region : uint32_t { None, Full, RightEdge, LeftEdge, PitchEdges };
        Region region = Region::None;

        void Setup(RenderGraphBuilder& builder) override
        {
            m_Deferred = builder.ReadTexture("Transparent.SceneColor");
            if (m_Deferred.id == InvalidResourceId)
                m_Deferred = builder.ReadTexture("ForwardOpaque.SceneColor");
            m_Surfel = builder.ReadTexture("SurfelGI.Irradiance");
            const bool forwardOnly = m_Deferred.id == InvalidResourceId;
            if (forwardOnly)
                m_Deferred = builder.ReadTexture("Geometry.SceneColor");
            m_Normal = builder.ReadTexture(forwardOnly ? "DepthPrepass.Normal" : "Gbuffer.Normal");
            m_Depth = builder.ReadTexture(forwardOnly ? "Geometry.Depth" : "Gbuffer.Depth");
            m_Probes = builder.ReadTexture("SurfelGI.Probes");
            m_Indirect = builder.ReadBuffer("SurfelGI.Indirect");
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
            m_Set->BindTexture(12, atlas ? atlas : deferred, 12);
            auto* depth = context.GetTexture(m_Depth);
            Check(depth && depth->GetFormat() == Format::D32_SFLOAT_S8_UINT, "Expected D32FS8 camera depth");
            m_Set->BindTexture(13, depth, 13);
            m_Set->BindTexture(14, checkProbes && diagnose ? context.GetTexture(m_Probes) : deferred, 14);
            auto* indirect = diagnose ? context.GetBuffer(m_Indirect) : nullptr;
            Check(!diagnose || indirect, "Missing indirect dispatch arguments");
            m_Set->BindStorageBuffer(15, indirect ? Ref<RHIBuffer>(m_Owner, indirect) : m_Values);
            m_Set->Apply(0);
            auto& cmd = context.GetCmd();
            cmd.BindPipeline(m_Pipeline);
            cmd.BindDescriptorSet(m_Set, 0);
            const glm::uvec4 diagnostic(diagnose ? m_Diagnose : 0, checkProbes && diagnose,
                                        checkSphere && diagnose, diagnose ? uint32_t(region) : 0u);
            cmd.PushConstants(&diagnostic, sizeof(diagnostic));
            cmd.Dispatch(1);
            m_Diagnose = 0;
            cmd.ResourceBarrier(BarrierFlags::HostRead);
        }

        // Call after a diagnosed frame has completed. Preserve pool slots so
        // movement checks can follow the exact same anchors across refits.
        Surface GetSurface(const PathTraceScene& scene, uint32_t entity) const
        {
            const auto& instances = scene.GetGeometry().GetData().instances;
            const auto* pixels = static_cast<const Pixels*>(m_Values->Map());
            Check(pixels != nullptr, "Diagnostic map failed");
            const auto* records = reinterpret_cast<const Record*>(pixels + 1);
            Surface surface;
            for (uint32_t id = 0; id < Capacity; ++id)
            {
                const auto& key = records[id].identity;
                if (key.y && key.x < instances.size() && instances[key.x].entityID == entity)
                    surface.emplace(id, records[id]);
            }
            m_Values->Unmap();
            return surface;
        }

        // Birth frame and slot together identify a disk even if a freed slot was
        // immediately reused. This scan is independent of the runtime counters.
        SurfelGIPass::DiskStats ScanDiskChanges(std::vector<uint32_t>& births) const
        {
            const auto* data = static_cast<const Pixels*>(m_Values->Map());
            Check(data && region == Region::PitchEdges, "Missing disk diagnostics");
            const auto* records = reinterpret_cast<const Record*>(data + 1);
            SurfelGIPass::DiskStats result;
            for (uint32_t i = 0; i < Capacity; ++i)
            {
                const uint32_t now = records[i].identity.y;
                result.kept += now && now == births[i];
                result.created += now && now != births[i];
                result.removed += births[i] && now != births[i];
                births[i] = now;
            }
            const auto attempts = uint32_t((*data)[15].w);
            m_Values->Unmap();
            Check(attempts >= result.created, "Unaccounted disk creation");
            result.rejected = attempts - result.created;
            return result;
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
        RGTextureHandle m_Deferred, m_Surfel, m_Normal, m_Atlas, m_Depth, m_Probes;
        RGBufferHandle m_Indirect;
        std::array<RGBufferHandle, DiagnosticInputs.size()> m_Diagnostics{};
        uint32_t m_Diagnose = 0;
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

    enum class Suite { Preview, Sphere, Close, FarDepth, Turn, Pitch, Skin, Cutout, Energy, Guiding, Lightcuts, Probes, Main };

    void Run(RHIContext& context, Suite suite)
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
        glm::mat4 view = glm::lookAtRH(camera.getpos(), glm::vec3(0), glm::vec3(0, 1, 0));
        glm::mat4 projection = glm::orthoRH_ZO(-1.f, 1.f, -1.f, 1.f, 10.f, 0.1f);
        Check((projection * view * glm::vec4(0, 0, 3, 1)).z > 1.0f, "Reflector is inside the camera frustum");

        auto shared = CreateRef<RGFrameData>();
        shared->IBLEnabled = false;
        auto gbuffer = CreateRef<GbufferPass>(scene, shared);
        auto surfel = CreateRef<SurfelGIPass>(shared);
        surfel->SetRayBudget(TestBudget);
        auto deferred = CreateRef<DeferredLightPass>(scene, shared);
        auto forward = CreateRef<ForwardOpaquePass>(scene, shared);
        auto readback = CreateRef<ReadbackPass>(surfel);
        const uint32_t viewSize = (suite == Suite::Close || suite == Suite::Turn) ? 768 : Size;
        const uint32_t width = suite == Suite::Pitch ? 1920 : viewSize;
        const uint32_t height = suite == Suite::Pitch ? 1080 : viewSize;
        for (const auto& pass : std::array<Ref<RenderGraphPass>, 4>{gbuffer, surfel, deferred, forward})
            pass->SetViewportSize(width, height);

        RenderGraph graph;
        auto setup = [&](bool enabled, bool withAO = false, bool glass = false, bool preZ = false)
        {
            graph.Reset();
            shared->SurfelGIActive = enabled;
            // Exercise the editor's early depth path as well as G-buffer only.
            if (preZ || suite == Suite::Cutout || suite == Suite::Skin)
            {
                auto prepass = CreateRef<DepthPrepass>(scene, shared);
                prepass->SetDeferredMode(true);
                prepass->SetViewportSize(width, height);
                graph.AddPass(prepass);
            }
            graph.AddPass(gbuffer);
            if (enabled)
                graph.AddPass(surfel);
            if (withAO)
                graph.AddPass(CreateRef<TestAOPass>());
            graph.AddPass(deferred);
            graph.AddPass(forward);
            if (glass)
            {
                auto transparent = CreateRef<TransparentPass>(scene, shared);
                transparent->SetViewportSize(width, height);
                graph.AddPass(transparent);
            }
            graph.AddPass(readback);
            graph.Compile();
        };
        auto render = [&]
        {
            context.BeginFrame();
            Check(context.IsFrameActive(), "Vulkan frame unavailable");
            shared->BeginCameraFrame(view, projection, width, height, &camera);
            graph.Execute(context);
            shared->EndCameraFrame();
            context.EndFrame();
        };

        auto measure = [&](int frames, uint32_t budget = TestBudget) {
            for (int i = 1; i < frames; ++i) render();
            readback->DiagnoseNextFrame(budget);
            render();
            context.WaitIdle();
            return readback->GetPixels();
        };
        auto surface = [&](const Entity& e) { return readback->GetSurface(*shared->HardwareScene, uint32_t(e)); };
        if (suite == Suite::Preview)
        {
            // Saved scenes reference the preview shader directly. Changing only
            // the material factory would leave all those receivers forward-only.
            receiver.GetComponent<Component::MeshRender>().materials = {Engine::MaterialLibrary::CreateModelDefault()};
            const std::string file = "build/surfel-gi-tests/preview.tscene";
            std::string error;
            if (!SceneSerializer::Save(*scene, file, error) || !SceneSerializer::Load(*scene, file, error))
                throw std::runtime_error(error);
            Entity restored;
            for (auto [id, tag] : scene->m_Registry.view<Component::Tag>().each())
                if (tag.tag == "White receiver") restored = Entity{scene.get(), id};
            Check(restored.m_EntityHandle != entt::null, "Missing preview receiver after scene load");
            auto& slots = restored.GetComponent<Component::MeshRender>().materials;
            Check(slots.size() == 1 && slots[0] && slots[0]->GetName() == "ModelPreview", "Lost default material");
            const auto tint = Engine::MaterialLibrary::DefaultMeshColor(0);
            Check(slots[0]->GetVec4("u_BaseColor") == glm::vec4(tint, 1), "Lost preview tint");
            shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
            shared->HardwareScene->Update(*scene);
            Check(SurfelGIPass::HasScene(shared->HardwareScene) && surfel->Prepare(), "Preview GI pipeline");
            for (bool preZ : {true, false})
            {
                setup(false, false, false, preZ);
                const auto disabled = measure(1);
                surfel->Reset();
                setup(true, false, false, preZ);
                const auto lit = measure(32);
                const auto anchors = surface(restored);
                std::cout << "ModelPreview prepass " << preZ << ", normal Z " << lit[2].z
                          << ", anchors " << anchors.size() << ", coverage " << lit[1].a
                          << ", irradiance " << lit[1].r << ", final red off/on "
                          << disabled[0].r << '/' << lit[0].r << std::endl;
                Check(disabled[2].z > 0.99f && lit[2].z > 0.99f && lit[2].w == 0,
                      "ModelPreview skipped the DefaultLit G-buffer");
                Check(!anchors.empty() && lit[1].a > 0.9f && lit[1].r > 0.15f, "ModelPreview missing surfel coverage");
                Check(disabled[0].r < 0.001f && lit[0].r > 0.1f && lit[0].r > 10 * lit[0].g &&
                      std::abs(lit[0].r / lit[1].r - tint.r) < 0.015f,
                      "Preview tint lost or ForwardOpaque overwrote indirect diffuse");
            }

            // In the pure forward view the original shader must still draw.
            for (auto [id, transform, source] : scene->m_Registry.view<Component::Transform, Component::Light>().each())
                transform.Rotation = Component::LightRotationFromDirection({0, 0, -1});
            graph.Reset();
            shared->SurfelGIActive = false;
            auto depth = CreateRef<DepthPrepass>(scene, shared);
            auto geometry = CreateRef<GeometryPass>(scene, shared);
            depth->SetSampleCount(1);
            geometry->SetSampleCount(1);
            depth->SetViewportSize(Size, Size);
            geometry->SetViewportSize(Size, Size);
            graph.AddPass(depth);
            graph.AddPass(geometry);
            graph.AddPass(readback);
            graph.Compile();
            const auto direct = measure(1);
            std::cout << "ModelPreview forward RGB " << direct[0].r << '/' << direct[0].g << '/' << direct[0].b << std::endl;
            Check(direct[0].r > direct[0].g && direct[0].g > 0.01f, "Preview missing in pure forward view");

            // A culled back face must not hide the lit receiver in the
            // prepass, leaving only a depth value with no G-buffer normal.
            auto back = Quad(*scene, "Culled preview face", 0.5f, 0.3f, -1, glm::vec4(0, 1, 0, 1));
            setup(false);
            const auto noPrepass = measure(1);
            setup(false, false, false, true);
            const auto withPrepass = measure(1);
            Check(noPrepass[2].z > 0.99f && withPrepass[2].z > 0.99f &&
                  glm::length(withPrepass[0] - noPrepass[0]) < 0.002f,
                  "A culled face blocked the preview receiver in the depth prepass");
            scene->DestoryEntity(back);

            // Explicit forward shaders still bypass the G-buffer, even with
            // a user-assigned material name identical to the import default.
            slots[0] = CreateRef<Engine::Material>("ModelPreview", RHIShader::Create("res/shaders/Lit.shader"));
            SceneChanges::NotifyMaterialAssignment();
            setup(false);
            const auto custom = measure(1);
            Check(custom[2].z == 0 && custom[0].r > 0.01f, "Explicit forward material rerouted or lost");

            // An asynchronous import can finish with no inspector and no
            // prepass to populate its slots before the first G-buffer draw.
            slots.clear();
            SceneChanges::NotifyMaterialAssignment();
            const auto first = measure(1);
            Check(slots.size() == 1 && slots[0] && first[2].z > 0.99f,
                  "New model missing from first G-buffer without a depth prepass");
            currentcamera = nullptr;
            return;
        }
        if (suite == Suite::Close)
        {
            // A floor and a wall share a 4 cm subcell. Keep both in view
            // while approaching the seam, then hold the camera completely still.
            const glm::vec3 corner(0, 0, -1);
            receiver.GetComponent<Component::Transform>().Position = corner + glm::vec3(0, 2, 0);
            auto floor = Quad(*scene, "Corner floor", 2, 0, 1, glm::vec4(1));
            auto& transform = floor.GetComponent<Component::Transform>();
            transform.Position = corner + glm::vec3(0, 0, 2);
            transform.Rotation.x = glm::radians(-90.0f);
            light.Intensity = 0;
            auto emitter = wall.GetComponent<Component::MeshRender>().materials[0];
            emitter->SetVec3("u_EmissiveColor", {1, 0, 0});
            emitter->SetFloat("u_EmissiveStrength", 1);
            shared->CameraJitterEnabled = false;
            shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
            shared->HardwareScene->Update(*scene);
            Check(SurfelGIPass::HasScene(shared->HardwareScene) && surfel->Prepare(), "Close GI pipeline");
            surfel->SetMultiBounce(false);
            readback->region = ReadbackPass::Region::Full;
            setup(true, false, false, true);
            projection = glm::perspectiveRH_ZO(glm::radians(45.0f), 1.0f, 10.0f, 0.03f);
            for (int i = 0; i < 48; ++i)
            {
                const auto eye = corner + glm::mix(glm::vec3(0, 1, 1.7f), glm::vec3(0, 0.2145f, 0.297f),
                                                   glm::smoothstep(8.0f, 47.0f, float(i)));
                camera.SetPos(eye);
                view = glm::lookAtRH(eye, corner, glm::vec3(0, 1, 0));
                render();
            }
            auto previous = measure(80);
            float births = 0, refined = 0, change = 0, total = 0, gaps = 0, dark = 0;
            constexpr int frames = 32;
            for (int i = 0; i < frames; ++i)
            {
                auto frame = measure(1);
                Check(frame[7].w == 0 && frame[7].y == ExpectedSortedRays(frame[7], TestBudget) && frame[15].w < Capacity,
                      "Invalid close-up dispatch or exhausted pool");
                births += frame[15].x;
                refined = std::max(refined, frame[15].z);
                change += std::abs(frame[1].r - previous[1].r);
                total += frame[1].r;
                gaps += frame[14].y;
                dark += frame[14].z;
                previous = frame;
            }
            std::cout << "Close hold births/refined/gaps/dark, mean and step: " << births << '/' << refined
                      << '/' << gaps << '/' << dark << ", " << total / frames << '/' << change / total << std::endl;
            Check(refined > 0, "Corner never overflowed a dense subcell");
            Check(births <= frames / 2, "A stationary corner kept spawning redundant surfels");
            Check(gaps == 0 && dark == 0 && total > 0.05f * frames && change < 0.01f * total,
                  "Stationary corner lost light or flickered");
            std::cout << "PASS: stable near-field GI after camera motion" << std::endl;
            currentcamera = nullptr;
            return;
        }
        if (suite == Suite::FarDepth)
        {
            // At z = 315 a D24 step spans ~0.059 world units. With this narrow
            // field of view the old depth buffer produced multi-pixel plateaus.
            scene->DestoryEntity(wall);
            auto& transform = receiver.GetComponent<Component::Transform>();
            transform.Position.z = -315.0f;
            transform.Rotation = glm::radians(glm::vec3(8, 20, 0));
            transform.Scale = glm::vec3(5);
            camera.SetPose(glm::vec3(0), -90.0f, 0.0f, 1.5f, 0.1f, 1000.0f);
            view = glm::mat4(1);
            camera.SetAspect(float(width), float(height));
            projection = camera.GetProj();
            const auto nearClip = projection * glm::vec4(0, 0, -camera.getNear(), 1);
            const auto farClip = projection * glm::vec4(0, 0, -camera.getFar(), 1);
            Check(std::abs(nearClip.z / nearClip.w - 1.f) < 1e-6f && std::abs(farClip.z / farClip.w) < 1e-6f,
                  "Camera must map near to one and far to zero");
            shared->CameraJitterEnabled = true;
            light.Intensity = 1.0f;
            light.Ambient = 0.1f;
            shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
            shared->HardwareScene->Update(*scene);
            Check(SurfelGIPass::HasScene(shared->HardwareScene) && surfel->Prepare(), "Far wall GI pipeline");

            // The sun is behind the wall. Verify the fixed ambient control,
            // then catch flashes on the first frame before any disks exist.
            setup(false);
            const auto disabled = measure(1);
            Check(std::abs(disabled[0].r - 0.1f) < 0.002f, "Far wall ambient control");
            readback->region = ReadbackPass::Region::Full;
            setup(true);
            const auto empty = measure(1);
            Check(empty[1].a == 0 && empty[0].r < 0.001f, "Uncovered far wall flashed ambient");

            measure(48);
            const auto anchors = surface(receiver);
            Check(!anchors.empty(), "No surfels spawned on the far wall");
            float gaps = 0, peakRed = 0, maxPlaneError = 0;
            const glm::vec3 wallNormal = glm::vec3(transform.GetRotation()[2]);
            // The center texel of an even-sized viewport is half a pixel past NDC zero.
            const glm::vec2 centerNDC(1.0f / width, 1.0f / height);
            // Check full-frame coverage and the central 8x8 lighting sample
            // on every phase of the 16-frame Halton cycle.
            for (int i = 0; i < 16; ++i)
            {
                const auto jitter = shared->Camera.JitterUV;
                const auto frame = measure(1);
                Check(shared->Camera.JitterUV != jitter, "Far wall camera jitter did not advance");
                Check(frame[7].w == 0 && frame[14].x == width * height, "Invalid far wall diagnostics");
                const float depth = frame[3].w;
                Check(depth > 0.0f && depth < 0.001f, "Expected reversed far-wall depth");
                const auto p = glm::inverse(shared->Camera.JitteredViewProj) * glm::vec4(centerNDC, depth, 1);
                const float error = std::abs(glm::dot(wallNormal, glm::vec3(p) / p.w - transform.Position));
                Check(error < 0.0005f, "Far-wall depth reconstruction lost D32F precision");
                maxPlaneError = std::max(maxPlaneError, error);
                gaps += frame[14].y; // Pixels below 0.99 coverage.
                Check(frame[0].r < 0.001f, "Dark far wall flashed under camera jitter");
                peakRed = std::max(peakRed, frame[0].r);
            }
            std::cout << "Far wall anchors/gaps, peak center red: " << anchors.size() << '/' << gaps
                      << ", " << peakRed << ", max plane error " << maxPlaneError << std::endl;
            Check(gaps == 0, "Far wall coverage dropped under camera jitter");
            std::cout << "PASS: stable far-depth surfel coverage and deferred lighting" << std::endl;
            currentcamera = nullptr;
            return;
        }
        if (suite == Suite::Pitch)
        {
            // Open-front Cornell shell. Start looking at the floor, then cross
            // the saved camera pitch (-9.3 degrees) on both halves of the sweep.
            scene->DestoryEntity(receiver);
            scene->DestoryEntity(wall);
            auto face = [&](const char* name, glm::vec3 center, glm::vec3 rotation, glm::vec4 albedo) {
                auto e = Quad(*scene, name, 1, 0, 1, albedo);
                auto& tr = e.GetComponent<Component::Transform>();
                tr.Position = center;
                tr.Rotation = glm::radians(rotation);
                return e;
            };
            const glm::vec4 white(0.73f, 0.73f, 0.73f, 1);
            auto backWall = face("Pitch back", {0,1,-1}, {0,0,0}, white);
            face("Pitch left", {-1,1,0}, {0,90,0}, {0.65f,0.05f,0.05f,1});
            face("Pitch right", {1,1,0}, {0,-90,0}, {0.12f,0.45f,0.15f,1});
            face("Pitch floor", {0,0,0}, {-90,0,0}, white);
            auto ceiling = face("Pitch ceiling", {0,2,0}, {90,0,0}, white);
            auto& lamp = sun.GetComponent<Component::Transform>();
            lamp.Position = {0,1.98f,0};
            lamp.Rotation = glm::vec3(0);
            light.type = Component::Light::LightType::Area;
            light.ResetParams();
            light.Params.Area = {1,1,0,0};
            light.Color = {1,0.95f,0.85f};
            light.Intensity = 15;

            constexpr uint32_t budget = SurfelGIPass::DefaultRayBudget;
            shared->CameraJitterEnabled = false;
            shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
            shared->HardwareScene->Update(*scene);
            Check(SurfelGIPass::HasScene(shared->HardwareScene) && surfel->Prepare(), "Pitch GI pipeline");
            surfel->SetRayBudget(budget);
            surfel->SetMultiBounce(true);
            readback->region = ReadbackPass::Region::PitchEdges;
            setup(true, false, false, true);
            camera.SetPos({0.0450077541f,1.55664086f,1.87180424f});
            camera.SetAspect(float(width), float(height));
            camera.SetFov(45);
            camera.SetClipPlanes(0.1f, 100);
            projection = camera.GetProj();
            constexpr int steps = 60;
            auto aim = [&](int step) {
                camera.SetOrientation(-88.7f, glm::mix(-37.3f, 23.7f, float(step) / steps));
                view = camera.GetViewFront();
            };
            aim(0);
            // The HUD reads the last completed frame. The test shader independently
            // walks every pool slot after retirement and records its live total.
            auto previousLive = uint32_t(measure(64, budget)[8].w);
            Check(previousLive > 0 && previousLive <= SurfelGIPass::Capacity, "Invalid live disk reference");
            uint32_t prelit = 0;
            for (const auto& [id, s] : surface(ceiling))
                if (s.usage.x == 0 && s.normalSamples.w >= 8 && s.positionRed.w > 0.01f)
                    ++prelit;
            std::cout << "Pitch prelit ceiling: " << prelit << std::endl;

            auto measurePitch = [&](uint32_t rays = SurfelGIPass::DefaultRayBudget) {
                const auto frame = measure(1, rays);
                Check(surfel->LiveDiskCount() == previousLive, "Displayed disk count differs from previous pool scan");
                previousLive = uint32_t(frame[8].w);
                const float expectedRays = ExpectedSortedRays(frame[7], rays);
                if (frame[7].w != 0 || frame[7].y != expectedRays)
                    std::cerr << "Pitch " << camera.getPitch() << " degrees, requested/sorted/errors: "
                              << frame[7].x << '/' << frame[7].y << '/' << frame[7].w << std::endl;
                Check(frame[7].w == 0 && frame[7].y == expectedRays, "Pitch changed the ray budget or lost ray work");
                return frame;
            };

            // Compare each strip against the identical pose on the way back.
            // A fully covered strip can still be dark from missing higher bounces.
            struct Edges { glm::vec2 pixels, gaps, energy; };
            auto observe = [&](int step) {
                aim(step);
                const auto frame = measurePitch();
                return Edges{glm::vec2(frame[14]), {frame[14].z, frame[14].w}, glm::vec2(frame[15])};
            };
            std::array<Edges, steps + 1> up;
            for (int i = 0; i <= steps; ++i)
                up[i] = observe(i);
            previousLive = uint32_t(measure(16, budget)[8].w);
            glm::vec2 count(0), gaps(0), worst(0), difference(0), energy(0);
            for (int i = steps; i >= 0; --i)
            {
                const auto down = observe(i);
                Check(up[i].pixels == down.pixels, "Pitch pair geometry changed");
                for (int edge = 0; edge < 2; ++edge)
                {
                    const auto& incoming = edge == 0 ? up[i] : down;
                    const float pixels = incoming.pixels[edge];
                    if (pixels == 0) continue;
                    count[edge] += pixels;
                    gaps[edge] += incoming.gaps[edge];
                    worst[edge] = std::max(worst[edge], incoming.gaps[edge] / pixels);
                    difference[edge] += std::abs(up[i].energy[edge] - down.energy[edge]);
                    energy[edge] += (edge == 0 ? down : up[i]).energy[edge];
                }
            }
            for (int edge = 0; edge < 2; ++edge)
            {
                Check(count[edge] > 20 * 16 * width && energy[edge] > 0.01f * count[edge], "Missing pitch samples");
                std::cout << "Pitch " << (edge ? "bottom" : "top") << " gaps/worst/paired luminance error: "
                          << gaps[edge] / count[edge] << '/' << worst[edge] << '/' << difference[edge] / energy[edge] << std::endl;
                Check(gaps[edge] < 0.005f * count[edge] && worst[edge] < 0.05f, "Pitch exposed a strip without GI");
                Check(difference[edge] < 0.08f * energy[edge], "Pitch exposed an unconverged strip");
            }
            Check(prelit > 16, "Bounce hits did not light the unseen ceiling before the first pitch");

            // Rotate in place inside the box. Both bands see the same flat wall.
            // Check actual allocations, including zeros, before the heatmap clamps at 8.
            camera.SetPos({0, 1.25f, 0.75f});
            auto checkInside = [&](int sign, uint32_t rayBudget) {
                surfel->SetRayBudget(rayBudget);
                auto look = [&](int step) {
                    camera.SetOrientation(-90.0f, sign * (-20.0f + 1.5f * step));
                    view = camera.GetViewFront();
                };
                surfel->Reset();
                Check(surfel->LiveDiskCount() == 0, "Reset retained a stale disk count");
                look(0);
                previousLive = uint32_t(measure(48, rayBudget)[8].w);
                constexpr int turns = 10;
                uint32_t longestWait = 0;
                float minRatio = std::numeric_limits<float>::max(), maxRatio = 0, error = 0;
                for (int step = 1; step <= turns; ++step)
                {
                    look(step);
                    const auto frame = measurePitch(rayBudget);
                    const int edge = sign > 0 ? 0 : 1;
                    const float pixels = frame[14][edge];
                    Check(pixels > 0 && frame[14][edge + 2] < 0.005f * pixels && frame[15][edge] > 0.01f * pixels,
                          "Incoming wall lost GI inside the box");
                    const auto disks = surface(backWall);
                    uint32_t latest = 0;
                    for (const auto& [id, disk] : disks)
                        latest = std::max(latest, disk.usage.x);
                    const glm::mat4 vp = projection * view;
                    glm::vec2 count(0), rays(0);
                    for (const auto& [id, disk] : disks)
                    {
                        const glm::vec4 clip = vp * glm::vec4(glm::vec3(disk.positionRed), 1);
                        if (clip.w <= 0 || std::abs(clip.x) >= clip.w) continue;
                        // First 24 pixels from the incoming edge vs. 72-144 pixels inside.
                        const float row = 0.5f * height * (1.0f - sign * clip.y / clip.w);
                        if (row < 0 || row >= height) continue;
                        // A visible disk with no observations cannot refresh
                        // its screen stamp in Gather, so check it before filtering.
                        if (disk.normalSamples.w == 0 && disk.usage.x == disk.identity.y)
                            longestWait = std::max(longestWait, latest - disk.identity.y);
                        if (disk.usage.x != latest || row >= 144 || (row >= 24 && row < 72)) continue;
                        const int band = row < 24 ? 0 : 1;
                        ++count[band];
                        rays[band] += float(disk.identity.z);
                    }
                    Check(latest != 0 && count.x >= 32 && count.y >= 64 && rays.y > 0,
                          "Insufficient inside pitch disks");
                    const glm::vec2 mean = rays / count;
                    const float ratio = mean.x / mean.y;
                    minRatio = std::min(minRatio, ratio);
                    maxRatio = std::max(maxRatio, ratio);
                    error += std::abs(ratio - 1.0f);
                }
                std::cout << "Pitch inside " << (sign > 0 ? "top" : "bottom") << " ray ratio min/max: "
                          << minRatio << '/' << maxRatio << ", budget/max wait: "
                          << rayBudget << '/' << longestWait << std::endl;
                // Under adaptive ray scaling, converged interior or prewarmed edge disks
                // drop toward 0/1 rays while unconverged disks keep full priority.
                Check(minRatio > 0.2f && longestWait < 6,
                      "Incoming edge disks were starved during a pitch rotation");
            };
            for (int sign : {1, -1})
            {
                checkInside(sign, budget);
                checkInside(sign, TestBudget);
            }
            std::cout << "PASS: vertical multi-bounce turn" << std::endl;

            // Small footprints deliberately fill the pool. Turn in place to
            // force replacement, then change the footprint to release pressure.
            using Settings = SurfelGIPass::DiskSettings;
            Check(std::abs(Settings{}.TargetRadius(width, height) - 14.4f) < 1e-4f &&
                  Settings{}.TargetRadius(1280, 720) == 12.0f, "Default disk resolution scaling changed");
            surfel->SetRayBudget(budget);
            auto testFootprint = [&](Settings settings) {
                surfel->SetDiskSettings(settings);
                Check(!surfel->LiveDiskCount(), "Footprint change did not invalidate old statistics");
                SurfelGIPass::DiskStats expected;
                std::vector<uint32_t> births(Capacity);
                uint32_t peak = 0, rejected = 0, removed = 0;
                for (int i = 0; i < 36; ++i)
                {
                    surfel->SetDiskSettings(settings); // Simulate applying the panel every frame.
                    surfel->SetVisualStride(i % 2 ? 1u : 32u);
                    camera.SetOrientation(-90.0f, glm::clamp(float(i - 15) * 5.0f, 0.0f, 50.0f));
                    view = camera.GetViewFront();
                    auto frame = measure(1, budget);
                    const auto stats = surfel->GetDiskStats();
                    Check(stats.kept == expected.kept && stats.created == expected.created &&
                          stats.removed == expected.removed && stats.rejected == expected.rejected,
                          "Disk counters differ from the previous frame's full identity scan");
                    expected = readback->ScanDiskChanges(births);
                    Check(expected.Live() == uint32_t(frame[8].w) && expected.Live() <= SurfelGIPass::Capacity,
                          "Invalid live population in disk stress test");
                    peak = std::max(peak, stats.Live());
                    rejected += stats.rejected;
                    removed += stats.removed;
                }
                std::cout << "Disk radius " << settings.TargetRadius(width, height)
                          << " px, peak/rejected/removed " << peak << '/' << rejected << '/' << removed << std::endl;
                return glm::uvec3(peak, rejected, removed);
            };
            Settings fineSettings;
            fineSettings.radiusPixels = 4.0f;
            fineSettings.scaleWithResolution = false;
            fineSettings.minWorldRadius = 0.001f;
            Check(fineSettings.TargetRadius(width, height) == 4.0f, "Absolute disk radius ignored");
            const auto fine = testFootprint(fineSettings);
            Settings coarseSettings;
            coarseSettings.radiusPixels = 20.0f;
            const auto coarse = testFootprint(coarseSettings);
            Check(fine.x > 0.95f * SurfelGIPass::Capacity && fine.y > 0 && fine.z > 0,
                  "Disk test missed pool exhaustion or retirement");
            Check(coarse.x > 0 && coarse.x < fine.x * 0.8f && coarse.y == 0,
                  "Increasing radius did not relieve pool pressure");
            std::cout << "PASS: disk footprint, turnover and exhaustion" << std::endl;
            currentcamera = nullptr;
            return;
        }
        if (suite == Suite::Turn)
        {
            // A fixed eye sees fresh parts of the same plane on the outward sweep.
            // Inspect the leading 16 pixels every frame, including the reversal.
            light.Intensity = 0;
            auto emitter = wall.GetComponent<Component::MeshRender>().materials[0];
            emitter->SetVec3("u_EmissiveColor", {1, 0, 0});
            emitter->SetFloat("u_EmissiveStrength", 1);
            shared->CameraJitterEnabled = true;
            shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
            shared->HardwareScene->Update(*scene);
            Check(SurfelGIPass::HasScene(shared->HardwareScene) && surfel->Prepare(), "Turn GI pipeline");
            constexpr uint32_t fullBudget = 32768;
            surfel->SetRayBudget(fullBudget);
            surfel->SetMultiBounce(false);
            setup(true, false, false, true);
            const glm::vec3 eye(0, 0, 1);
            camera.SetPos(eye);
            projection = glm::perspectiveRH_ZO(glm::radians(45.0f), 1.0f, 10.0f, 0.03f);
            auto aim = [&](int step, float pitchDegrees = 0.0f) {
                float yaw = glm::radians(2.0f * step - 30.0f);
                glm::vec3 dir(std::sin(yaw), std::tan(glm::radians(pitchDegrees)), -std::cos(yaw));
                view = glm::lookAtRH(eye, eye + dir, glm::vec3(0, 1, 0));
            };
            aim(0);
            measure(48, fullBudget);
            for (const auto& [id, s] : surface(receiver))
                Check(s.positionRed.x < 0.0f, "Projection jitter alone triggered lookahead");

            for (int direction : {1, -1})
            {
                // On the way back the old disks must wake up even at a lower ray budget.
                const auto budget = direction > 0 ? fullBudget : TestBudget;
                surfel->SetRayBudget(budget);
                uint32_t warm = 0, returning = 0, refreshed = 0;
                readback->region = direction > 0 ? ReadbackPass::Region::RightEdge : ReadbackPass::Region::LeftEdge;
                float total = 0, gaps = 0, dark = 0, worst = 0;
                for (int i = 1; i <= 30; ++i)
                {
                    aim(direction > 0 ? i : 30 - i);
                    auto frame = measure(1, budget);
                    Check(frame[7].w == 0 && frame[7].y == ExpectedSortedRays(frame[7], budget) && frame[14].x == 16 * viewSize,
                          "Invalid turn dispatch, ray budget or edge sample count");
                    total += frame[14].x;
                    gaps += frame[14].y;
                    dark += frame[14].z;
                    worst = std::max(worst, frame[14].y / frame[14].x);
                    if (i == 15)
                    {
                        // At zero yaw the edges are x = +/-tan(22.5 degrees).
                        const auto disks = surface(receiver);
                        uint32_t now = 0;
                        for (const auto& [id, s] : disks)
                            now = std::max(now, s.usage.x);
                        for (const auto& [id, s] : disks)
                        {
                            const float x = s.positionRed.x;
                            if (direction > 0 && x > 0.50f && s.positionRed.w > 0.05f &&
                                s.normalSamples.w >= 2 && s.usage.x == 0 && s.usage.z == 0)
                                ++warm;
                            if (direction < 0 && x < -0.50f && x > -0.65f && std::abs(s.positionRed.y) < 0.35f &&
                                s.usage.x != 0 && s.usage.x + 8 < now)
                            {
                                ++returning;
                                refreshed += s.usage.w + 8 >= now;
                            }
                        }
                    }
                }
                std::cout << "Turn " << direction << " edge gaps/dark/worst, prelit, refreshed/returning: "
                          << gaps / total << '/' << dark / total << '/' << worst << ", " << warm << ", "
                          << refreshed << '/' << returning << std::endl;
                Check(gaps < total * 0.005f && dark < total * 0.01f && worst < 0.08f,
                      "A band of missing GI followed the leading edge");
                if (direction > 0)
                    Check(warm > 32, "No independently lit off-screen anchors ahead of the camera");
                else
                    Check(returning > 32 && refreshed > 0.75f * returning,
                          "Visible history was not refreshed ahead of the return sweep");
            }
            // After returning to -30 degrees, pan up and right. A pair of
            // independent axis-aligned strips leaves the outer corner cold.
            surfel->SetRayBudget(fullBudget);
            readback->region = ReadbackPass::Region::RightEdge;
            for (int i = 1; i < 15; ++i)
            {
                aim(i, 1.5f * i);
                render();
            }
            aim(15, 22.5f);
            auto diagonal = measure(1, fullBudget);
            uint32_t corner = 0;
            for (const auto& [id, s] : surface(receiver))
            {
                glm::vec4 clip = projection * view * glm::vec4(glm::vec3(s.positionRed), 1);
                if (clip.w > 0 && std::min(clip.x, clip.y) > 1.2f * clip.w &&
                    s.usage.x == 0 && s.usage.z == 0 && s.normalSamples.w >= 2 && s.positionRed.w > 0.05f)
                    ++corner;
            }
            std::cout << "Turn diagonal prelit corner: " << corner << std::endl;
            Check(corner > 16 && diagonal[7].w == 0 && diagonal[7].y == ExpectedSortedRays(diagonal[7], fullBudget),
                  "A diagonal turn left the incoming corner unlit or changed the ray budget");
            std::cout << "PASS: continuous GI coverage while turning" << std::endl;
            currentcamera = nullptr;
            return;
        }
        if (suite == Suite::Sphere)
        {
            // A smooth UV sphere has a continuous shading normal but distinct
            // geometric faces. Use only an off-screen emissive wall for GI.
            auto& actor = receiver.GetComponent<Component::MeshRender>();
            auto& mesh = My_map::GetModel(actor.ModelPath)->meshes[0];
            mesh.vertices.clear();
            mesh.indices.clear();
            constexpr uint32_t slices = 48, stacks = 32;
            constexpr float pi = 3.141592654f;
            for (uint32_t y = 0; y <= stacks; ++y)
            {
                float phi = pi * (float(y) / stacks - 0.5f);
                for (uint32_t x = 0; x < slices; ++x)
                {
                    float theta = 2 * pi * float(x) / slices;
                    glm::vec3 n(std::sin(theta) * std::cos(phi), std::sin(phi), std::cos(theta) * std::cos(phi));
                    mesh.vertices.emplace_back(n * 0.24f);
                    mesh.vertices.back().Normal = n;
                    if (y == stacks) continue;
                    uint32_t a = y * slices + x, b = y * slices + (x + 1) % slices;
                    if (y > 0) mesh.indices.insert(mesh.indices.end(), {a, b, a + slices});
                    if (y + 1 < stacks) mesh.indices.insert(mesh.indices.end(), {a + slices, b, b + slices});
                }
            }
            mesh.setupMesh();
            SceneChanges::NotifyMeshGeometry(mesh);
            projection = glm::orthoRH_ZO(-0.27f, 0.27f, -0.27f, 0.27f, 10.f, 0.1f);
            light.Intensity = 0;
            auto& emitter = wall.GetComponent<Component::MeshRender>().materials[0];
            emitter->SetVec3("u_EmissiveColor", {1, 0, 0});
            emitter->SetFloat("u_EmissiveStrength", 1);
            shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
            shared->HardwareScene->Update(*scene);
            Check(SurfelGIPass::HasScene(shared->HardwareScene) && surfel->Prepare(), "Sphere GI pipeline");
            surfel->SetMultiBounce(false);
            surfel->SetRayGuiding(false);
            readback->checkSphere = true;
            setup(true, false, false, true);
            auto validate = [&](const Pixels& frame, glm::vec3 scale, bool guided) {
                auto disks = surface(receiver);
                size_t distinct = 0;
                float error = 0;
                for (const auto& [id, disk] : disks)
                {
                    glm::vec3 geometric(disk.normalSamples), lighting(disk.lightingNormal);
                    glm::vec3 expected = glm::normalize(glm::vec3(disk.positionRed) / (scale * scale));
                    error = std::max(error, glm::distance(lighting, expected));
                    Check(std::abs(glm::dot(geometric, lighting) - disk.lightingNormal.w) < 1e-5f,
                          "Missing face cosine for clipped sampling");
                    if (glm::distance(lighting, geometric) > 0.01f) ++distinct;
                }
                std::cout << "Sphere anchors/smoothed, normal error, pixels/gaps/dark, clipped rays: "
                          << disks.size() << '/' << distinct << ", " << error << ", "
                          << frame[14].x << '/' << frame[14].y << '/' << frame[14].z << ", "
                          << frame[14].w << std::endl;
                Check(disks.size() > 30 && distinct > disks.size() * 0.8f && error < 0.001f,
                      "Lighting normal did not follow smooth vertices or the inverse-transpose transform");
                Check(frame[7].w == 0 && frame[7].y == ExpectedSortedRays(frame[7], TestBudget) &&
                      (guided ? (frame[7].y == 0 || frame[8].x > 0) : frame[8].x == 0),
                      "Sampling, guide or geometric hemisphere clipping disagreed with the two normals");
                Check(frame[14].x > 3000 && frame[14].y == 0 && frame[14].z == 0,
                      "Uncovered or invalid indirect light on the sphere");
                Check(frame[1].r > 0.65f && frame[1].r < 1.05f, "Sphere center lost diffuse energy");
            };
            float clipped = 0;
            for (int f = 0; f < 16; ++f)
                clipped += measure(1)[14].w;
            auto frame = measure(96);
            validate(frame, glm::vec3(1), false);
            glm::vec3 scale(0.85f, 1.0f, 1.1f);
            receiver.GetComponent<Component::Transform>().Scale = scale;
            SceneChanges::Notify(SceneChanges::Category::InstanceTransform);
            shared->HardwareScene->Update(*scene);
            surfel->SetRayGuiding(true);
            auto scaled = measure(64);
            validate(scaled, scale, true);
            Check(clipped + frame[14].w + scaled[14].w > 0, "Sphere did not exercise the face hemisphere clip");
            std::cout << "PASS: smooth sphere GI, geometric clipping and non-uniform scaling" << std::endl;
            currentcamera = nullptr;
            return;
        }
        if (suite == Suite::Skin)
        {
            auto& actor = receiver.GetComponent<Component::MeshRender>();
            auto& bind = My_map::GetModel(actor.ModelPath)->meshes[0];
            for (auto& v : bind.vertices)
            {
                v.m_BoneIDs[0] = 0;
                v.m_BoneIDs[1] = 1;
                v.m_BoneIDs[2] = -1;
                v.m_BoneIDs[3] = 41;
                v.m_Weights[1] = v.Position.x > 0.0f ? 1.8f : 0.2f;
                v.m_Weights[0] = 2.0f - v.m_Weights[1];
                v.m_Weights[2] = v.m_Weights[3] = 1; // invalid IDs must not enter normalization
            }
            bind.setupMesh();
            SceneChanges::NotifyMeshGeometry(bind);
            auto bones = [](float z, float angle, float spread) {
                auto r = glm::rotate(glm::mat4(1), angle, glm::vec3(1,0,0));
                return std::vector<glm::mat4>{glm::translate(glm::mat4(1), {0,0,z-spread}) * r,
                                              glm::translate(glm::mat4(1), {0,0,z+spread}) * r};
            };
            actor.SetSkinningPalette(bones(0,0,0));
            auto sibling = scene->CreateEntity("Independent pose");
            sibling.GetComponent<Component::Transform>().Position.x = 5;
            auto& other = sibling.AddComponent<Component::MeshRender>();
            other = actor;
            other.SetSkinningPalette(bones(-0.25f,0,0));
            shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
            auto& hw = *shared->HardwareScene;
            hw.SetBLASRefit(true, 64, 4.0f);
            hw.Update(*scene);
            auto stats = [&] { return hw.GetRayTracingScene()->GetStats(); };
            Check(SurfelGIPass::HasScene(shared->HardwareScene) && stats().skinnedMeshes == 2,
                "Expected independent GPU skinning jobs for shared model");
            Check(surfel->Prepare(), "Skinning GI pipeline");
            setup(true);
            measure(36);
            auto original = surface(receiver);
            Check(!original.empty(), "Missing initial GPU skin anchors");
            auto shading = hw.GetShadingRevision();
            float worst = 0, worstN = 0, worstDepth = 0;
            float worstCpu = 0;
            BVHBuilder software;
            auto validateCpu = [&](float z, float angle, float spread) {
                software.UpdateIncremental(*scene, false);
                const auto& data = software.GetData();
                for (bool second : {false, true})
                    for (float x : {-1.25f, 0.5f})
                    {
                        const float y = 0.375f;
                        const glm::vec3 origin(x + (second ? 5.0f : 0.0f), y, 2.0f);
                        const float expected = second ? -0.25f : z + y * std::tan(angle) + 0.4f * spread * x;
                        BVHHit hit;
                        const Entity& expectedEntity = second ? sibling : receiver;
                        Check(BVHRayCast(data, origin, {0,0,-1}, 5, hit) &&
                              data.instances.at(hit.instanceIndex).entityID == uint32_t(expectedEntity),
                              "Software BVH missed a posed mesh");
                        worstCpu = std::max(worstCpu, std::abs(2.0f - hit.t - expected));
                        Check(worstCpu < 1e-5f, "Software BVH used the wrong skinning pose");
                    }
            };
            validateCpu(0, 0, 0);
            MotionStats history;
            auto validate = [&](const Pixels& frame, float z, float angle, float spread, bool track) {
                const auto n = glm::vec3(0, -std::sin(angle), std::cos(angle));
                const auto expectedDepth = (projection * view * glm::vec4(0,0,z,1)).z;
                worstDepth = std::max(worstDepth, std::abs(frame[9].z - expectedDepth));
                Check(worstDepth < 1e-5f && glm::distance(glm::vec3(frame[2]), n) < 0.002f,
                      "Raster depth/normal differs from skinned surface");
                auto records = surface(receiver);
                Check(!records.empty() && frame[1].a > 0.5f, "GPU-skinned surface was not covered");
                if (track) history.Observe(original, records);
                const auto geometric = glm::normalize(glm::vec3(-0.4f*spread, -std::tan(angle), 1));
                for (const auto& [id, record] : records)
                {
                    auto p = glm::vec3(record.positionRed);
                    float y = p.y / std::cos(angle);
                    auto old = original.find(id);
                    bool retained = track && old != original.end() && old->second.identity.y == record.identity.y;
                    if (retained) y = old->second.positionRed.y;
                    float x = retained ? old->second.positionRed.x : p.x;
                    glm::vec3 expected(x, y*std::cos(angle), z + y*std::sin(angle) + 0.4f*spread*x);
                    worst = std::max(worst, glm::distance(expected, p));
                    worstN = std::max(worstN, glm::distance(geometric, glm::vec3(record.normalSamples)));
                    Check(glm::distance(n, glm::vec3(record.lightingNormal)) < 0.001f,
                          "Lighting normal did not follow GPU-skinned vertex normals");
                }
                Check(worst < 0.0002f && worstN < 0.0002f, "GPU-skinned triangle position or normal mismatch");
            };
            for (int i = 1; i <= 20; ++i)
            {
                auto pose = bones(0.01f*i, 0.005f*i, 0.003f*i);
                actor.SetSkinningPalette(pose);
                hw.Update(*scene);
                Check(stats().skinnedMeshes == 1 && stats().blasRefitted == 1 && !stats().blasBuilt &&
                      hw.GetShadingRevision() == shading, "Pose changed unrelated lighting/BLAS");
                actor.SetSkinningPalette(pose);
                Check(!hw.Update(*scene), "Repeated pose invalidated geometry");
                validate(measure(1), 0.01f*i, 0.005f*i, 0.003f*i, true);
                validateCpu(0.01f*i, 0.005f*i, 0.003f*i);
            }
            auto invalid = bones(0.2f, 0.1f, 0.06f);
            invalid[1][3][0] = std::numeric_limits<float>::quiet_NaN();
            bool rejected = false;
            try { actor.SetSkinningPalette(invalid); }
            catch (const std::invalid_argument&) { rejected = true; }
            Check(rejected && !hw.Update(*scene), "Invalid pose changed the active mesh");
            validateCpu(0.2f, 0.1f, 0.06f);
            hw.SetBLASRefit(false, 0, 1);
            const auto oldTriangles = hw.GetGeometry().GetTriangleBuffer();
            const auto oldAttributes = hw.GetGeometry().GetTriangleAttribBuffer();
            actor.SetSkinningPalette(bones(0.21f, 0.1f, 0.06f));
            hw.Update(*scene);
            Check(stats().blasBuilt == 1 && stats().skinnedMeshes == 1 &&
                  hw.GetGeometry().GetTriangleBuffer() == oldTriangles &&
                  hw.GetGeometry().GetTriangleAttribBuffer() == oldAttributes,
                  "A pose-only BLAS rebuild reallocated static geometry");
            validate(measure(1), 0.21f, 0.1f, 0.06f, true);
            history.Print("GPU skin");
            Check(history.minRetention > 0.8f && history.minMixed > 0.2f, "GPU skinning lost history");
            surfel->Reset();
            validate(measure(20), 0.21f, 0.1f, 0.06f, false); // new anchors require a fresh BLAS intersection
            view = glm::lookAtRH(glm::vec3(5,0,2), glm::vec3(5,0,0), glm::vec3(0,1,0));
            auto second = measure(20);
            Check(std::abs(second[9].z - (projection * view * glm::vec4(5,0,-0.25f,1)).z) < 1e-5f &&
                  !surface(sibling).empty(), "Independent pose lost after repack");
            for (const auto& [id, record] : surface(sibling))
                Check(std::abs(record.positionRed.z + 0.25f) < 0.0001f, "Pose leaked to another instance");
            view = glm::lookAtRH(camera.getpos(), glm::vec3(0), glm::vec3(0,1,0));
            scene->DestoryEntity(sibling);
            hw.Update(*scene);
            Check(stats().skinnedMeshes == 1 && !stats().blasBuilt && hw.GetGeometry().GetTriangleBuffer() != oldTriangles,
                  "Reused skin missing during BLAS removal");
            validate(measure(2), 0.21f, 0.1f, 0.06f, false);
            auto tracked = surface(receiver);
            auto keepIdentity = [&] {
                auto now = surface(receiver);
                size_t retained = 0;
                for (const auto& [id, record] : now)
                    if (tracked.count(id) && tracked.at(id).identity.y == record.identity.y)
                        ++retained;
                Check(retained > 0.95f * tracked.size(), "Off-screen skin toggle discarded triangle identities");
            };
            view = glm::lookAtRH(glm::vec3(5,0,2), glm::vec3(5,0,0), glm::vec3(0,1,0));
            actor.SetSkinningPalette({});
            hw.Update(*scene);
            Check(stats().skinnedMeshes == 0 && actor.DrawMesh(0, bind) == bind.gpuMesh &&
                bind.vertices[0].Position.z == 0, "Clearing skin did not restore immutable bind pose");
            measure(1);
            keepIdentity();
            actor.SetSkinningPalette(bones(0.04f,0,0));
            hw.Update(*scene);
            measure(1);
            keepIdentity();
            for (const auto& [id, record] : surface(receiver))
                Check(std::abs(record.positionRed.z - 0.04f) < 0.0001f, "GPU skinning did not start off-screen");
            actor.SetSkinningPalette({});
            hw.Update(*scene);
            view = glm::lookAtRH(camera.getpos(), glm::vec3(0), glm::vec3(0,1,0));
            validate(measure(20), 0, 0, 0, false);
            std::cout << "GPU skin max position/normal/depth errors: " << worst << '/' << worstN << '/' << worstDepth
                      << ", software hit " << worstCpu
                      << ", 20 refits, rebuild, repack, independent pose, bind restore PASS" << std::endl;
            currentcamera = nullptr;
            return;
        }

        if (suite == Suite::Cutout)
        {
            const uint8_t texels[] = {255,255,255,0, 255,255,255,255};
            Texture2DDesc desc;
            desc.width = 2;
            desc.height = 1;
            desc.pixelData = texels;
            desc.wrapS = WrapMode::Repeat;
            desc.magFilter = desc.minFilter = FilterMode::Nearest;
            auto opacity = RHITexture2D::Create(desc);
            const glm::vec4 black(0,0,0,1);
            auto screen = Quad(*scene, "Textured cutout", 8, 0.1f, -1, black);
            auto& sheet = screen.GetComponent<Component::MeshRender>();
            auto masked = sheet.materials[0];
            masked->SetTexture("texture_diffuse1", opacity);
            masked->SetFloat("u_AlphaCutoff", 0.5f);
            // The two columns occupy [-1,0) and [0,1) and repeat beyond.
            auto& geometry = My_map::GetModel(sheet.ModelPath)->meshes.front();
            for (auto& v : geometry.vertices)
                v.TexCoords = {0.5f*v.Position.x + 0.5f, 0.5f};
            geometry.setupMesh();
            SceneChanges::NotifyMeshGeometry(geometry);
            auto red = wall.GetComponent<Component::MeshRender>().materials[0];
            red->SetVec3("u_EmissiveColor", {2,0,0});
            red->SetFloat("u_EmissiveStrength", 1);
            sun.GetComponent<Component::Light>().Intensity = 0;
            shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
            auto& hw = *shared->HardwareScene;
            hw.Update(*scene);
            Check(hw.HasCutoutMaterials() && surfel->Prepare(), "Cutout GI pipeline");
            setup(true);
            surfel->SetMultiBounce(false);
            projection = glm::orthoRH_ZO(-0.25f, 0.25f, -0.25f, 0.25f, 10.f, 0.01f);
            auto sample = [&](float x, float target, int frames) {
                view = glm::lookAtRH(glm::vec3(x,0,0.05f), glm::vec3(x,0,target), glm::vec3(0,1,0));
                return measure(frames);
            };
            auto hole = sample(-0.5f, 3, 24);
            auto solid = sample(0.5f, 3, 24);
            Check(std::abs(hole[9].z - (10.f-2.95f)/9.99f) < 1e-5f &&
                  std::abs(solid[9].z - (10.f-0.05f)/9.99f) < 1e-5f &&
                  !surface(screen).empty() && !surface(wall).empty(),
                  "Raster alpha test and ray-query anchor disagreed about the hole");
            const float open = sample(-0.5f, 0, 40)[1].r;
            const float closed = sample(0.5f, 0, 40)[1].r;
            const auto oldMasked = surface(screen).size();
            masked->SetVec2("u_Offset", {-0.5f, 0});
            hw.Update(*scene);
            sample(0.5f, 0, 1);
            const auto staleMasked = surface(screen).size();
            const float shifted = sample(0.5f, 0, 39)[1].r;
            std::cout << "Textured cutout open/closed/UV shift: " << open << '/' << closed << '/' << shifted << std::endl;
            std::cout << "Masked anchors before/after UV shift: " << oldMasked << '/' << staleMasked << std::endl;
            Check(open > 1 && closed < open*0.08f && shifted > open*0.75f,
                  "GI closest hit ignored the cutout texture or UV transform");
            Check(oldMasked && !staleMasked, "UV change left surfels floating over alpha holes");
            // The blocker now lies entirely outside the receiver-to-wall path.
            // Only the secondary hit's shadow query intersects this plane.
            auto& tr = screen.GetComponent<Component::Transform>();
            tr.Position = {-2.2f,0,1.5f};
            tr.Rotation.y = glm::radians(90.0f);
            wall.GetComponent<Component::Transform>().Scale = {0.25f,0.25f,1};
            sun.GetComponent<Component::Light>().Intensity = 5;
            red->SetFloat("u_EmissiveStrength", 0);
            masked->SetVec2("u_Tiling", {0,0});
            masked->SetVec2("u_Offset", {0.75f,0.5f});
            SceneChanges::Notify(SceneChanges::Category::InstanceTransform);
            SceneChanges::Notify(SceneChanges::Category::Lights);
            hw.Update(*scene);
            surfel->Reset();
            auto shade = sample(0, 0, 40)[1].r;
            masked->SetVec2("u_Offset", {0.25f,0.5f});
            hw.Update(*scene);
            auto lightThrough = sample(0, 0, 40)[1].r;
            std::cout << "Textured GI shadow blocked/open: " << shade << '/' << lightThrough << std::endl;
            Check(lightThrough > 0.06f && shade < lightThrough*0.05f, "GI shadow ignored alpha-tested candidates");
            // A single even column lies between all bottom-right 2x2 resolve
            // samples. There is valid, well-covered geometry behind the strip.
            scene->DestoryEntity(screen);
            scene->DestoryEntity(sun);
            red->SetFloat("u_EmissiveStrength", 1);
            hw.Update(*scene);
            view = glm::lookAtRH(glm::vec3(0,0,2), glm::vec3(0), glm::vec3(0,1,0));
            projection = glm::orthoRH_ZO(-1.f, 1.f, -1.f, 1.f, 10.f, 0.1f);
            surfel->Reset();
            measure(40);
            auto strip = Quad(*scene, "One pixel foreground", 1, 0.2f, 1, glm::vec4(1));
            auto& thin = strip.GetComponent<Component::Transform>();
            thin.Scale = {0.009f,0.85f,1};
            thin.Position.x = 1.0f / Size;
            hw.Update(*scene);
            auto result = measure(56);
            const auto stripAnchors = surface(strip);
            std::cout << "One-pixel anchors/center red/coverage: " << stripAnchors.size() << '/'
                      << result[11].r << '/' << result[11].a << std::endl;
            Check(stripAnchors.size() >= 8 && result[11].a > 0.8f && result[11].r > 0.1f,
                  "Thin foreground was permanently hidden by the quarter-resolution sample pattern");
            auto glass = CreateRef<Engine::Material>("Converted to glass", RHIShader::Create("res/shaders/Transparent.shader"));
            glass->SetVec4("u_Tint", glm::vec4(1));
            strip.GetComponent<Component::MeshRender>().materials[0] = glass;
            SceneChanges::NotifyMaterialAssignment();
            hw.Update(*scene);
            setup(true, false, true);
            measure(1);
            Check(surface(strip).empty() && !surface(receiver).empty(),
                  "Transparent reassignment failed to retire only the affected opaque anchors");
            currentcamera = nullptr;
            return;
        }
        if (suite == Suite::Guiding)
        {
            // A small, bright window near the horizon (GIBS p. 110).
            // The window is outside the view, so only the receiver emits rays.
            scene->DestoryEntity(sun);
            auto& tr = wall.GetComponent<Component::Transform>();
            tr.Position = {2.4f, 0, -2};  // original quad is at z=3
            tr.Scale = {0.125f, 0.125f, 1}; // half-width 0.75
            auto emitter = wall.GetComponent<Component::MeshRender>().materials[0];
            emitter->SetVec3("u_EmissiveColor", {1,0,0});
            emitter->SetFloat("u_EmissiveStrength", 1);
            shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
            shared->HardwareScene->Update(*scene);
            Check(surfel->Prepare(), "Guiding GI pipeline");
            projection = glm::orthoRH_ZO(-0.1f, 0.1f, -0.1f, 0.1f, 10.f, 0.1f);
            surfel->SetMultiBounce(false);
            constexpr uint32_t budget = 16384;
            surfel->SetRayBudget(budget);
            setup(true);
            measure(48, budget);
            Check(!surface(receiver).empty() && surface(wall).empty(), "Window in camera view");

            // Integrate cos(theta_i) cos(theta_o) / (pi * distance^2) over
            // the parallel emitter as an independent center-point reference.
            double reference = 0;
            constexpr double step = 1.5 / 128.0;
            for (int j = 0; j < 128; ++j)
                for (int i = 0; i < 128; ++i)
                {
                    const double x = 1.65 + (i + 0.5) * step, y = -0.75 + (j + 0.5) * step;
                    const double d2 = 1 + x*x + y*y;
                    reference += step * step / (glm::pi<double>() * d2 * d2);
                }
            glm::dvec4 sum[2]{glm::dvec4(0), glm::dvec4(0)};
            Surface previous = surface(receiver);
            uint32_t adaptive = 0, noiseDriven = 0, minRequest = 24, maxRequest = 0;
            double maxRounding = 0;
            for (int i = 0; i < 32; ++i)
            {
                const bool guided = (i & 1) != 0;
                surfel->SetRayGuiding(guided);
                const auto frame = measure(1, budget);
                const float activeRays = ExpectedSortedRays(frame[7], budget);
                Check(frame[12].w == activeRays && frame[7].w == 0 &&
                      (guided ? (activeRays == 0 || frame[8].x > 0.8f * activeRays) : frame[8].x == 0),
                      "Window test lost samples or used the wrong PDF");
                sum[guided] += glm::dvec4(frame[12]);
                // Reconstruct mature, visible requests from last frame's
                // moments. Scaled prefix differences can round either way.
                auto current = surface(receiver);
                for (const auto& [id, record] : current)
                {
                    const auto it = previous.find(id);
                    if (it == previous.end() || record.identity.y != it->second.identity.y)
                        continue;
                    const Record& old = it->second;
                    if (record.usage.x != old.usage.x + 1 || record.usage.x - old.identity.y < 8 ||
                        old.normalSamples.w < 32 || old.usage.w == 0 || record.usage.x > old.usage.w + 3)
                        continue;
                    const glm::vec3 luma(0.2126f, 0.7152f, 0.0722f);
                    const float noise = glm::dot(luma, glm::sqrt(glm::max(glm::vec3(old.variance), glm::vec3(0)))) /
                                        glm::max(0.04f, glm::dot(luma, glm::vec3(old.shortMean)));
                    const float standardError = noise / std::sqrt(std::max(1.0f, old.normalSamples.w));
                    const float inconsistency = std::max(0.0f, old.shortMean.w - 0.25f);
                    const float change = std::max(standardError, inconsistency);
                    const bool converged = old.usage.w != 0 && old.normalSamples.w >= 64.0f &&
                                           standardError < 0.06f && old.shortMean.w < 0.25f;
                    if (converged)
                        continue;
                    const uint32_t request = 1u + uint32_t(23 * glm::smoothstep(0.05f, 0.75f, change));
                    const double expected = frame[7].x > 0 ? double(request) * double(activeRays) / frame[7].x : 0.0;
                    maxRounding = std::max(maxRounding, std::abs(double(record.identity.z) - expected));
                    ++adaptive;
                    if (standardError > inconsistency) ++noiseDriven;
                    minRequest = std::min(minRequest, request);
                    maxRequest = std::max(maxRequest, request);
                }
                previous = std::move(current);
            }
            std::cout << "Adaptive noise-driven/mature, request range, max rounding: " << noiseDriven << '/'
                      << adaptive << ", " << minRequest << '-' << maxRequest << ", " << maxRounding << std::endl;
            Check(noiseDriven > 32 && maxRequest > minRequest && maxRounding <= 1.0001,
                  "Ray allocations did not track previous-frame variance and the global budget");
            for (auto& s : sum)
            {
                s /= s.w;
                s.y -= s.x * s.x;
            }
            std::cout << "Window reference " << reference << ", cosine/guided mean " << sum[0].x << '/' << sum[1].x
                      << ", variance " << sum[0].y << '/' << sum[1].y << ", hit ratio " << sum[0].z << '/' << sum[1].z
                      << std::endl;
            Check(std::abs(sum[0].x/reference - 1) < 0.08 && std::abs(sum[1].x/reference - 1) < 0.08 &&
                  sum[1].y < 0.7 * sum[0].y && sum[1].z > 1.5 * sum[0].z,
                  "Direction guiding failed to conserve energy or reduce per-ray variance");
            currentcamera = nullptr;
            return;
        }
        if (suite == Suite::Lightcuts)
        {
            // Compare raw single-bounce estimates at the same cosine PDF.
            // Disable all feedback from the choice of sampler to ray guiding.
            shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
            auto& hw = *shared->HardwareScene;
            hw.Update(*scene);
            surfel->SetMultiBounce(false);
            surfel->SetRayGuiding(false);
            Check(surfel->Prepare(), "Lightcuts GI pipeline");
            surfel->EnableStageTimers();
            setup(true);
            measure(32);
            struct Stats { glm::dvec3 mean; double variance, hit; };
            auto sample = [&](uint32_t size, int frames) {
                surfel->SetLightcutSize(size);
                glm::dvec4 sum(0), moments(0);
                double expectedSamples = 0;
                std::vector<double> traceTimes;
                for (int i = 0; i < frames; ++i)
                {
                    auto frame = measure(1);
                    Check(surfel->ActiveLightcutSize() == size, "Lightcuts silently fell back or stayed enabled");
                    expectedSamples += ExpectedSortedRays(frame[7], TestBudget);
                    sum += glm::dvec4(frame[13]);
                    moments += glm::dvec4(frame[12]);
                    const double ms = surfel->FreshStageMilliseconds(2);
                    if (i >= 4 && ms >= 0) traceTimes.push_back(ms);
                }
                Check(sum.w > 0 && sum.w == expectedSamples && moments.w == sum.w, "Lightcuts lost ray samples");
                const auto rgb = glm::dvec3(sum) / sum.w;
                const Stats result{rgb, moments.y / sum.w - rgb.r * rgb.r, moments.z / sum.w};
                std::cout << "Light sampling " << hw.GetLightCount() << " lights, cut " << size
                          << ", mean " << rgb.r << '/' << rgb.g << '/' << rgb.b
                          << ", variance " << result.variance << ", hit fraction " << result.hit;
                if (!traceTimes.empty())
                {
                    std::sort(traceTimes.begin(), traceTimes.end());
                    std::cout << ", trace/integrate median " << traceTimes[(traceTimes.size() - 1) / 2] << " ms";
                }
                std::cout << std::endl;
                return result;
            };
            auto matches = [](const Stats& a, const Stats& b, double tolerance) {
                return glm::all(glm::lessThan(glm::abs(a.mean / b.mean - 1.0), glm::dvec3(tolerance)));
            };
            const auto one = sample(0, 8);
            Check(surfel->LightTreeBuildCount() == 0 && one.mean.r > 0.1, "Default path built a light tree");
            Check(matches(sample(4, 8), one, 0.05), "Single-leaf tree changed diffuse energy");

            using Type = Component::Light::LightType;
            std::vector<Entity> lamps{sun};
            auto add = [&](Type type, glm::vec3 p, glm::vec3 color, float power) {
                auto e = scene->CreateEntity("Light tree fixture");
                auto& tr = e.GetComponent<Component::Transform>();
                tr.Position = p;
                tr.Rotation = Component::LightRotationFromDirection(glm::vec3(0, 0, 1));
                auto& l = e.AddComponent<Component::Light>();
                l.type = type;
                l.ResetParams();
                l.Intensity = power;
                l.Ambient = 0;
                l.Color = color;
                lamps.push_back(e);
            };
            auto update = [&] {
                SceneChanges::Notify(SceneChanges::Category::Lights);
                hw.Update(*scene);
                Check(hw.GetLightCount() == lamps.size(), "Truncated lights or stale light list");
            };
            add(Type::Point, {0,0,1}, {0.1f,1,0.1f}, 18);
            add(Type::Spot, {-1,0,1}, {0.1f,0.1f,1}, 35);
            add(Type::Area, {1,0,1}, {1,0.1f,0.1f}, 8);
            lamps.back().GetComponent<Component::Light>().Params.Area = {1.5f, 1, 0, 0};
            add(Type::Area, {0,1,1}, {0.2f,1,1}, 10);
            lamps.back().GetComponent<Component::Light>().Params.Area = {1.5f, 0, 1, 0};
            update();
            // A limit larger than the light count visits each leaf exactly once.
            const auto exhaustive = sample(8, 20);
            Check(exhaustive.mean.r > one.mean.r && exhaustive.mean.g > 1.25 * one.mean.g &&
                  exhaustive.mean.b > 1.25 * one.mean.b && matches(sample(0, 20), exhaustive, 0.05),
                  "Mixed directional, punctual, spot, rectangle or disk energy changed");

            // All extra lights are active, bright and out of range. Sampling
            // one of them in place of the five useful lights gives zero.
            for (int i = 0; i < 1395; ++i)
                add(Type::Point, {40.f + i % 31, float(i / 31), 1}, {1,1,1}, 18);
            update();
            const auto reservoir = sample(0, 24);
            const auto cut2 = sample(2, 24);
            const auto cut4 = sample(4, 24);
            const auto cut8 = sample(8, 24);
            Check(matches(reservoir, exhaustive, 0.18) && matches(cut2, exhaustive, 0.09) &&
                  matches(cut4, exhaustive, 0.06) && matches(cut8, exhaustive, 0.06),
                  "Sparse many-light sampling lost inverse probability normalization");
            Check(cut4.variance < 0.3 * reservoir.variance && cut4.hit > 5.0 * reservoir.hit,
                  "Lightcuts failed to isolate the nearby lights");
            Check(cut4.variance < 0.6 * cut2.variance && cut8.variance < 1.15 * exhaustive.variance,
                  "Out-of-range branches consumed the lightcut budget");
            Check(surfel->LightTreeBuildCount() == 3, "Static tree rebuilt on a mode or budget change");

            // Keep the build coordinate system during a camera move. Then
            // move a bright source without changing the length of the SSBO.
            const auto originalView = view;
            view = glm::lookAtRH(glm::vec3(0.25f,0,2), glm::vec3(0), glm::vec3(0,1,0));
            const auto moved = sample(4, 8);
            Check(surfel->LightTreeBuildCount() == 3 && matches(moved, exhaustive, 0.12),
                  "Camera motion invalidated light tree bounds");
            lamps[1].GetComponent<Component::Transform>().Position = {200,0,1};
            update();
            const auto dim = sample(4, 16);
            Check(surfel->LightTreeBuildCount() == 4 && dim.mean.g < 0.92 * moved.mean.g,
                  "Light motion failed to update the tree or its coordinate frame");
            view = originalView;
            Check(matches(sample(8, 12), dim, 0.10) && surfel->LightTreeBuildCount() == 4,
                  "Tree built in a moving view did not survive a camera cut");
            // Dense case with repeated Morton codes. Replace the 1,395
            // distant lights with 279 additional copies of each source.
            lamps[1].GetComponent<Component::Transform>().Position = {0,0,1};
            for (int i = int(lamps.size()) - 1; i >= 0; --i)
            {
                const auto source = lamps[i % 5].GetComponent<Component::Light>();
                auto& l = lamps[i].GetComponent<Component::Light>();
                l = source;
                l.Intensity /= 280.0f;
                auto& tr = lamps[i].GetComponent<Component::Transform>();
                const auto& original = lamps[i % 5].GetComponent<Component::Transform>();
                tr.Position = original.Position;
                tr.Rotation = original.Rotation;
            }
            update();
            const auto denseReservoir = sample(0, 24);
            const auto dense4 = sample(4, 24);
            const auto dense8 = sample(8, 24);
            Check(matches(denseReservoir, exhaustive, 0.05) && matches(dense4, exhaustive, 0.05) &&
                  matches(dense8, exhaustive, 0.05), "Coincident Morton keys lost light power");
            const auto geometryRevision = hw.GetGeometryRevision();
            wall.GetComponent<Component::Transform>().Position.x = 0.03f;
            SceneChanges::Notify(SceneChanges::Category::InstanceTransform);
            hw.Update(*scene);
            Check(hw.GetGeometryRevision() != geometryRevision && matches(sample(4, 6), exhaustive, 0.07) &&
                  surfel->LightTreeBuildCount() == 5, "Moving the reflector rebuilt the light tree");
            for (auto& e : lamps) e.GetComponent<Component::Light>().Intensity = 0;
            update();
            Check(sample(4, 2).mean == glm::dvec3(0), "Zero-power light tree returned stale radiance");
            for (auto& e : lamps) e.RemoveComponent<Component::Light>();
            hw.Update(*scene);
            Check(hw.GetLightCount() == 0 && measure(2)[13].x == 0 && !surfel->ActiveLightcutSize(),
                  "Removing the last light left a stale tree bound");
            currentcamera = nullptr;
            return;
        }
        if (suite == Suite::Energy)
        {
            shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
            auto& hw = *shared->HardwareScene;
            hw.Update(*scene);
            Check(surfel->Prepare(), "Energy GI pipeline");
            setup(true);
            const float reference = measure(48)[1].r;
            // Compare unfiltered estimates across all rays. A single 8x8
            // patch contains only a few independent surfel histories.
            auto rawPower = [&] {
                glm::dvec4 sum(0);
                double expectedSamples = 0;
                for (int i = 0; i < 12; ++i)
                {
                    const auto frame = measure(1);
                    expectedSamples += ExpectedSortedRays(frame[7], TestBudget);
                    sum += glm::dvec4(frame[13]);
                }
                Check(sum.w > 0 && sum.w == expectedSamples, "Missing reservoir samples");
                return glm::dvec3(sum) / sum.w;
            };
            const auto referenceRGB = rawPower();
            // Split one light into identical, individually weaker sources. Sampling
            // eight candidates must still reproduce the full analytic energy.
            const auto rotation = sun.GetComponent<Component::Transform>().Rotation;
            const auto base = sun.GetComponent<Component::Light>();
            sun.GetComponent<Component::Light>().Intensity = base.Intensity / 128.0f;
            std::vector<Entity> lights{sun};
            for (int i = 1; i < 128; ++i)
            {
                auto e = scene->CreateEntity("Split light");
                e.GetComponent<Component::Transform>().Rotation = rotation;
                auto& copy = e.AddComponent<Component::Light>();
                copy = base;
                copy.Intensity /= 128.0f;
                lights.push_back(e);
            }
            hw.Update(*scene);
            Check(hw.GetLightCount() == 128, "Many-light fixture did not upload all lights");
            auto split = measure(48);
            std::cout << "Reservoir one vs 128 lights: " << reference << '/' << split[1].r << std::endl;
            Check(reference > 0.1f && std::abs(split[1].r / reference - 1) < 0.09f,
                  "Eight-candidate reservoir changed the total power of split lights");
            for (uint32_t budget : {2048u, 32768u, 131072u})
            {
                surfel->SetRayBudget(budget);
                auto frame = measure(8, budget);
                std::cout << "Ray budget/requested/sorted/bins: " << budget << '/' << frame[7].x << '/'
                          << frame[7].y << '/' << frame[9].w << std::endl;
                const float expectedRays = ExpectedSortedRays(frame[7], budget);
                Check(frame[7].y == expectedRays && frame[7].w == 0 &&
                      (expectedRays == 0 || frame[9].w > 0) &&
                      frame[9].w <= budget && std::abs(frame[1].r / reference - 1) < 0.12f,
                      "Ray dispatch lost samples, sort order or power during budget changes");
            }
            // GIBS p. 187 uses 1,400 lights. Exercise nonuniform RGB weights
            // and rejected candidates, including reservoirs with no winner.
            // Each group of ten has the same total visible RGB as ten equal
            // white lights, independently of the chosen candidate budget.
            constexpr uint32_t stressCount = 1400;
            const glm::vec3 colors[] = {{5,1,2}, {1,6,0}, {2,1,7}, {2,2,1}};
            const auto away = Component::LightRotationFromDirection(glm::normalize(glm::vec3(1,0,-0.55f)));
            for (uint32_t i = 0; i < stressCount; ++i)
            {
                if (i >= lights.size())
                {
                    auto e = scene->CreateEntity("Reservoir stress light");
                    e.AddComponent<Component::Light>() = base;
                    lights.push_back(e);
                }
                const uint32_t group = i % 10;
                auto& l = lights[i].GetComponent<Component::Light>();
                l.Color = group < 4 ? colors[group] / 7.0f : glm::vec3(1);
                l.Intensity = base.Intensity * (group < 4 ? 7.0f : 1.0f) / float(stressCount);
                lights[i].GetComponent<Component::Transform>().Rotation = group < 4 ? rotation : away;
            }
            SceneChanges::Notify(SceneChanges::Category::Lights);
            hw.Update(*scene);
            Check(hw.GetLightCount() == stressCount, "Truncated reservoir stress lights");
            surfel->SetRayBudget(TestBudget);
            surfel->Reset();
            measure(48);
            auto ratio = rawPower() / referenceRGB;
            std::cout << "Reservoir 1400 heterogeneous vs one, RGB ratio: "
                      << ratio.r << '/' << ratio.g << '/' << ratio.b << std::endl;
            Check(glm::all(glm::lessThan(glm::abs(ratio - 1.0), glm::dvec3(0.1))),
                  "Heterogeneous light sampling did not preserve per-channel energy");
            scene->Clear();
            // Closed cube with equal diffuse albedo and emission on every face.
            // Complete coverage would have E/pi = emission / (1 - albedo).
            const glm::vec3 directions[] = {{0,0,-1}, {0,0,1}, {-1,0,0}, {1,0,0}, {0,1,0}, {0,-1,0}};
            const glm::vec3 angles[] = {{0,0,0}, {0,180,0}, {0,90,0}, {0,-90,0}, {90,0,0}, {-90,0,0}};
            std::vector<Entity> faces;
            const float albedo = 0.92f, emission = 0.1f, analytic = emission / (1-albedo);
            for (int i = 0; i < 6; ++i)
            {
                const auto name = "Closed face " + std::to_string(i);
                auto e = Quad(*scene, name.c_str(), 1, 0, 1, {albedo,albedo,albedo,1});
                auto& transform = e.GetComponent<Component::Transform>();
                transform.Position = directions[i];
                transform.Rotation = glm::radians(angles[i]);
                auto mat = e.GetComponent<Component::MeshRender>().materials[0];
                mat->SetVec3("u_EmissiveColor", {emission,0,0});
                mat->SetFloat("u_EmissiveStrength", 1);
                faces.push_back(e);
            }
            hw.Update(*scene);
            Check(hw.GetLightCount() == 0, "Closed room has extra lights");
            surfel->Reset();
            surfel->SetMultiBounce(false);
            auto faceView = [&](int i) {
                view = glm::lookAtRH(glm::vec3(0), directions[i], i < 4 ? glm::vec3(0,1,0) : glm::vec3(0,0,1));
            };
            faceView(0);
            const float single = measure(36)[1].r;
            Check(std::abs(single - emission) < 0.01f, "Closed room single bounce does not match emissive walls");
            surfel->SetMultiBounce(true);
            for (int i = 0; i < 6; ++i)
            {
                faceView(i);
                auto frame = measure(32);
                Check(frame[1].a > 0.95f && !surface(faces[i]).empty(), "Missing closed-room face");
            }
            float roomPeak = 0;
            auto roomEnergy = [&](int frames) {
                measure(frames);
                float sum = 0;
                size_t count = 0;
                for (auto e : faces)
                {
                    auto active = surface(e);
                    Check(!active.empty(), "Lost all off-screen surfels on a closed-room face");
                    for (const auto& [id, s] : active)
                    {
                        Check(std::isfinite(s.positionRed.w) && s.positionRed.w >= 0, "Nonfinite or negative energy");
                        roomPeak = std::max(roomPeak, s.positionRed.w);
                        sum += s.positionRed.w;
                        ++count;
                    }
                }
                return sum / count;
            };
            float warm = roomEnergy(120), steady = roomEnergy(240), late = roomEnergy(240);
            std::cout << "Closed room single/analytic, mean at 120/360/600 frames, peak: "
                      << single << '/' << analytic << ", " << warm << '/' << steady << '/' << late
                      << ", " << roomPeak << std::endl;
            Check(std::abs(late / analytic - 1) < 0.04f && roomPeak < analytic * 1.25f &&
                  std::abs(late / steady - 1) < 0.04f, "Closed-room energy diverged or feedback failed");
            for (auto e : faces)
                e.GetComponent<Component::MeshRender>().materials[0]->SetFloat("u_EmissiveStrength", 0);
            hw.Update(*scene);
            float dark40 = roomEnergy(40), dark200 = roomEnergy(160);
            std::cout << "Closed room cutoff at 40/200: " << dark40 << '/' << dark200 << std::endl;
            Check(dark40 < late && dark200 < dark40 && dark200 < late * 0.1f, "Closed room retained stale energy");
            currentcamera = nullptr;
            return;
        }

        if (suite == Suite::Probes)
        {
            scene->DestoryEntity(sun);
            scene->DestoryEntity(wall);
            scene->DestoryEntity(receiver);
            // A wide uniform red sky plane with a black floor keeps radiance
            // constant as the receiver crosses each clipmap blend region.
            const glm::vec4 black(0,0,0,1);
            Quad(*scene, "Black floor", 1024, -0.2f, 1, black);
            auto roof = Quad(*scene, "Red sky", 4096, 140, -1, black);
            auto red = roof.GetComponent<Component::MeshRender>().materials[0];
            red->SetVec3("u_EmissiveColor", {1.5f,0,0});
            red->SetFloat("u_EmissiveStrength", 1);
            auto glass = Quad(*scene, "Clipmap receiver", 100, 0.35f, 1, glm::vec4(1));
            auto shader = RHIShader::Create("res/shaders/Transparent.shader");
            auto mat = CreateRef<Engine::Material>("Moving glass", shader);
            mat->SetVec4("u_Tint", glm::vec4(1));
            glass.GetComponent<Component::MeshRender>().materials[0] = mat;
            shared->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
            shared->HardwareScene->Update(*scene);
            Check(surfel->Prepare(), "Clipmap GI pipeline");
            readback->checkProbes = true;
            setup(true, false, true);
            projection = glm::orthoRH_ZO(-0.8f, 0.8f, -0.8f, 0.8f, 128.f, 0.05f);
            auto move = [&](float x, float height, int frames) {
                view = glm::lookAtRH(glm::vec3(x,0,height), glm::vec3(x,0,0), glm::vec3(0,1,0));
                auto sample = measure(frames);
                Check(sample[10] == glm::vec4(512), "Toroidal slot has the wrong world key after scrolling");
                Check(sample[0].g < 0.001f && sample[0].b < 0.001f, "Unexpected non-probe lighting on glass");
                return sample;
            };
            auto initial = move(0.1f, 0.75f, 128);
            auto slide = move(0.6f, 0.75f, 1);
            std::cout << "Clipmap first scroll primed/64: " << slide[11].x << std::endl;
            Check(slide[11].x >= 32 && slide[11].x <= 64 && slide[11].y == 0,
                  "Exposed fine probes lost coarse history or overwrote overlapping keys");
            float previous = slide[0].r, low = previous, high = previous, jump = 0;
            auto track = [&](const Pixels& frame) {
                const float value = frame[0].r;
                low = std::min(low, value);
                high = std::max(high, value);
                jump = std::max(jump, std::abs(previous - value));
                previous = value;
            };
            // The three fades span 1-1.5, 4-6 and 16-24 world units.
            for (float scale : {0.5f, 2.f, 8.f})
                for (int step = 0; step <= 24; ++step)
                    track(move(0.6f, 0.35f + scale * (1.8f + 0.06f * step), 1));
            track(move(0.6f, 60.f, 1));
            // Cross zero, wrap in negative space and revisit a recycled slot.
            for (float x : {-0.6f, -4.4f, -8.1f, 4.4f, 0.1f})
                track(move(x, 0.75f, 4));
            std::cout << "Clipmap initial/min/max, max step: " << initial[0].r << '/' << low << '/'
                      << high << ", " << jump << std::endl;
            Check(initial[0].r > 0.2f && low > 0.7f * initial[0].r && high < 1.3f * initial[0].r &&
                  jump < 0.2f * initial[0].r, "Probe scroll or blend introduced a visible discontinuity");
            currentcamera = nullptr;
            return;
        }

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
        Check(!shared->HardwareScene->HasCutoutMaterials(), "Opaque scenes must use the fast Ray Query path");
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

        Check(bounced[7].x > 0 && bounced[7].x < TestBudget &&
              bounced[7].y == ExpectedSortedRays(bounced[7], TestBudget) && bounced[7].w == 0,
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

        // No analytical lights. The receiver sees only the black back side of
        // the emitter. Its front illuminates the facing, initially visible relay.
        scene->DestoryEntity(sun);
        auto relay = Quad(*scene, "Bounce relay", 1.3f, 1.2f, -1, glm::vec4(0.8f, 0.8f, 0.8f, 1));
        auto emitter = Quad(*scene, "One sided emitter", 0.38f, 0.08f, 1, glm::vec4(0, 0, 0, 1));
        emitter.GetComponent<Component::Transform>().Position.x = 0.72f;
        auto emission = emitter.GetComponent<Component::MeshRender>().materials[0];
        emission->SetVec3("u_EmissiveColor", glm::vec3(8, 0, 0));
        emission->SetFloat("u_EmissiveStrength", 1);
        shared->HardwareScene->Update(*scene);
        Check(shared->HardwareScene->GetLightCount() == 0, "Expected an emissive-only scene");
        setup(true);
        const auto look = [](float z) {
            return glm::lookAtRH(glm::vec3(0, 0, 0.6f), glm::vec3(0, 0, z), glm::vec3(0, 1, 0));
        };
        auto indirect = [&](bool multi) {
            surfel->SetMultiBounce(multi);
            view = look(1.2f);
            auto lit = measure(40);
            Check(lit[1].r > 0.1f, "Emitter did not illuminate the relay");
            view = look(0);
            return measure(48)[1];
        };
        auto single = indirect(false);
        auto multi = indirect(true);
        auto sustained = measure(192);
        std::cout << "Emissive relay single/multi/240 frames off-screen: "
                  << single.r << '/' << multi.r << '/' << sustained[1].r << std::endl;
        Check(single.a > 0.5f && single.r < 0.001f && multi.a > 0.5f && multi.r > 0.03f &&
              multi.g < 0.001f && sustained[1].r > multi.r * 0.5f && sustained[1].r < multi.r * 2.0f,
              "Multi-bounce feedback failed or lost its off-screen relay");
        const auto staticBase = surface(receiver), movingBase = surface(relay);
        std::cout << "Tracked receiver/relay anchors: " << staticBase.size() << '/' << movingBase.size() << std::endl;
        const auto shading = shared->HardwareScene->GetShadingRevision();
        MotionStats stationary, moving;
        float minCoverage = 1;
        for (int i = 0; i < 120; ++i)
        {
            relay.GetComponent<Component::Transform>().Position.x += (i / 30) % 2 == 0 ? 0.003f : -0.003f;
            SceneChanges::Notify(SceneChanges::Category::InstanceTransform);
            shared->HardwareScene->Update(*scene);
            Check(shared->HardwareScene->GetShadingRevision() == shading, "Local movement triggered global relighting");
            const auto frame = measure(1);
            minCoverage = std::min(minCoverage, frame[1].a);
            Check(frame[1].r > 0.02f, "Off-screen relay went dark during motion");
            stationary.Observe(staticBase, surface(receiver));
            moving.Observe(movingBase, surface(relay));
        }
        stationary.Print("Stationary");
        moving.Print("Moving");
        std::cout << "Minimum receiver coverage: " << minCoverage << std::endl;
        Check(stationary.minMixed > 0.5f && stationary.minSamples > 128 && stationary.minRetention > 0.8f &&
              minCoverage > 0.5f, "Local motion invalidated stationary guides or coverage");
        Check(moving.minMixed > 0.2f && moving.minRetention > 0.5f, "Smooth movement starved the relay guide");
        // Apply a weighted two-bone pose to the CPU vertices as well as the
        // raster mesh. The off-screen triangle cannot respawn from G-buffer.
        auto& skin = My_map::GetModel(relay.GetComponent<Component::MeshRender>().ModelPath)->meshes[0];
        for (auto& v : skin.vertices)
        {
            v.m_BoneIDs[0] = 0;
            v.m_BoneIDs[1] = 1;
            v.m_Weights[1] = v.Position.x > 0.0f ? 0.9f : 0.1f;
            v.m_Weights[0] = 1.0f - v.m_Weights[1];
        }
        const auto bindPose = skin.vertices;
        const auto rest = surface(relay);
        const auto translation = relay.GetComponent<Component::Transform>().Position;
        float worstDistance = 0, worstNormal = 0;
        MotionStats skinned;
        auto checkPose = [&] {
            const auto pose = surface(relay);
            skinned.Observe(rest, pose);
            // Independent reference from the original square, without reading
            // the GPU triangle ID or barycentrics. Its diagonal runs from 0 to 2.
            for (const auto& [id, point] : pose)
            {
                const auto it = rest.find(id);
                Check(it != rest.end() && point.identity.y == it->second.identity.y,
                      "Off-screen anchor was replaced during skinning");
                const glm::vec3 p = glm::vec3(it->second.positionRed) - translation;
                float u = (p.x + 1.3f) / 2.6f, v = (p.y + 1.3f) / 2.6f;
                const auto a = skin.vertices[0].Position;
                const auto diagonal = skin.vertices[2].Position - a;
                const auto edge = skin.vertices[u > v ? 1 : 3].Position - a;
                const glm::vec3 expected = translation + a + std::min(u, v) * diagonal + std::abs(u - v) * edge;
                const auto normal = glm::normalize(u > v ? glm::cross(diagonal, edge) : glm::cross(edge, diagonal));
                float error = glm::distance(expected, glm::vec3(point.positionRed));
                float normalError = glm::distance(normal, glm::vec3(point.normalSamples));
                Check(error < 0.0002f && normalError < 0.0002f, "Skinned anchor detached from triangle or normal");
                worstDistance = std::max(worstDistance, error);
                worstNormal = std::max(worstNormal, normalError);
            }
            Check(shared->HardwareScene->GetShadingRevision() == shading, "Skinning triggered global relighting");
        };
        shared->HardwareScene->SetBLASRefit(true, 64, 4.0f);
        for (int step = 1; step <= 16; ++step)
        {
            const glm::vec3 pivot(0, 0, 1.2f);
            const glm::mat4 bones[] = {
                glm::translate(glm::mat4(1), glm::vec3(0, 0.002f * step, 0)),
                glm::translate(glm::mat4(1), pivot) *
                    glm::rotate(glm::mat4(1), 0.012f * step, glm::normalize(glm::vec3(0.35f, 1, 0))) *
                    glm::translate(glm::mat4(1), -pivot)};
            for (size_t i = 0; i < skin.vertices.size(); ++i)
            {
                const auto& v = bindPose[i];
                glm::mat4 blend(0);
                for (int j = 0; j < MAX_BONE_INFLUENCE; ++j)
                    if (v.m_Weights[j] > 0)
                        blend += v.m_Weights[j] * bones[v.m_BoneIDs[j]];
                skin.vertices[i].Position = glm::vec3(blend * glm::vec4(v.Position, 1));
                skin.vertices[i].Normal = glm::normalize(glm::mat3(blend) * v.Normal);
            }
            skin.setupMesh();
            SceneChanges::NotifyMeshGeometry(skin);
            shared->HardwareScene->Update(*scene);
            Check(shared->HardwareScene->GetLastUpdate().geometry.blasRefitted > 0, "Expected a deforming BLAS refit");
            measure(1);
            checkPose();
        }
        auto deformed = measure(24);
        Check(deformed[1].r > 0.02f && deformed[8].x > 0, "Deformed off-screen relay lost its anchors");
        shared->HardwareScene->SetBLASRefit(false, 0, 1.0f);
        skin.vertices[0].Position.z += 0.01f;
        skin.setupMesh();
        SceneChanges::NotifyMeshGeometry(skin);
        shared->HardwareScene->Update(*scene);
        Check(shared->HardwareScene->GetLastUpdate().geometry.blasBuilt > 0, "Expected a complete BLAS rebuild");
        auto rebuilt = measure(1);
        checkPose();
        skinned.Print("Skin");
        std::cout << "Skin max position/normal errors: " << worstDistance << '/' << worstNormal << std::endl;
        Check(skinned.minRetention > 0.8f && skinned.minMixed > 0.2f, "Deformation lost anchor or guide history");
        rebuilt = measure(47);
        Check(rebuilt[1].r > 0.02f && rebuilt[8].y == deformed[8].y,
              "Same-topology rebuild invalidated the off-screen relay");
        emission->SetFloat("u_EmissiveStrength", 0);
        shared->HardwareScene->Update(*scene);
        auto dark = measure(32);
        Check(dark[1].r < multi.r * 0.05f, "Indirect feedback retained energy after cutoff");

        auto panel = relay.GetComponent<Component::MeshRender>().materials[0];
        panel->SetVec3("u_EmissiveColor", glm::vec3(2, 0, 0));
        panel->SetFloat("u_EmissiveStrength", 1);
        auto mask = Quad(*scene, "Masked sheet", 4, 0.8f, -1, glm::vec4(0, 0, 0, 1));
        auto masked = mask.GetComponent<Component::MeshRender>().materials[0];
        masked->SetFloat("u_AlphaCutoff", 0.5f);
        shared->HardwareScene->Update(*scene);
        Check(shared->HardwareScene->HasCutoutMaterials(), "Masked scene did not enable candidate testing");
        auto blocked = measure(24);
        masked->SetVec4("u_BaseColor", glm::vec4(0));
        shared->HardwareScene->Update(*scene);
        auto open = measure(24);
        std::cout << "Cutout closed/open: " << blocked[1].r << '/' << open[1].r << std::endl;
        Check(blocked[1].r < 0.005f && open[1].r > 0.2f, "Cutout candidates did not control GI visibility");

        // Black backing removes refracted background light. Only the
        // transparent surface's SH lookup can produce red here.
        receiver.GetComponent<Component::MeshRender>().materials[0]->SetVec4("u_BaseColor", glm::vec4(0, 0, 0, 1));
        auto glass = Quad(*scene, "Glass probe receiver", 1, 0.35f, 1, glm::vec4(1));
        auto glassShader = RHIShader::Create("res/shaders/Transparent.shader");
        Check(!!glassShader, "Transparent shader");
        auto glassMat = CreateRef<Engine::Material>("Glass", glassShader);
        glassMat->SetVec4("u_Tint", glm::vec4(1));
        glass.GetComponent<Component::MeshRender>().materials[0] = glassMat;
        SceneChanges::NotifyMaterialAssignment();
        shared->HardwareScene->Update(*scene);
        Check(shared->HardwareScene->HasTransparentMaterials(), "Missing transparent material mask");
        setup(true, false, true);
        auto glassLit = measure(48);
        // The glass at z=.35 interpolates probes at 0 and .5. Put a black
        // partition behind the camera but in front of the bright upper probes.
        auto divider = Quad(*scene, "Probe partition", 8, 0.42f, -1, glm::vec4(0, 0, 0, 1));
        view = glm::lookAtRH(glm::vec3(0, 0, 0.4f), glm::vec3(0), glm::vec3(0, 1, 0));
        projection = glm::orthoRH_ZO(-1.f, 1.f, -1.f, 1.f, 10.f, 0.01f);
        shared->HardwareScene->Update(*scene);
        auto glassShielded = measure(48);
        divider.GetComponent<Component::Transform>().Position.x = 30;
        SceneChanges::Notify(SceneChanges::Category::InstanceTransform);
        shared->HardwareScene->Update(*scene);
        auto glassOpen = measure(48);
        std::cout << "SH partition lit/blocked/reopened: " << glassLit[0].r << '/' << glassShielded[0].r
                  << '/' << glassOpen[0].r << std::endl;
        Check(glassShielded[0].r < 0.01f && glassOpen[0].r > 0.03f, "Probe interpolation crossed a partition");
        scene->DestoryEntity(divider);
        projection = glm::orthoRH_ZO(-1.f, 1.f, -1.f, 1.f, 10.f, 0.1f);
        view = look(0);
        panel->SetFloat("u_EmissiveStrength", 0);
        shared->HardwareScene->Update(*scene);
        auto glassDark = measure(32);
        std::cout << "Transparent SH lit/dark: " << glassLit[0].r << '/' << glassDark[0].r << std::endl;
        Check(glassLit[0].r > 0.03f && glassDark[0].r < glassLit[0].r * 0.05f, "Transparent probe lighting failed");

        // Two facing layers. The vertical black baffle blocks E -> R, while
        // the emitter's black back faces B. A and R are coplanar, so the
        // shortest illuminated path is E -> A -> B -> R.
        for (auto e : {glass, mask, relay, receiver, emitter})
            scene->DestoryEntity(e);
        const glm::vec4 white(0.92f, 0.92f, 0.92f, 1), black(0, 0, 0, 1);
        auto a = Quad(*scene, "First relay", 0.82f, 1.2f, -1, white);
        auto b = Quad(*scene, "Second relay", 0.78f, 0, 1, white);
        auto target = Quad(*scene, "Three hit receiver", 0.8f, 1.2f, -1, white);
        auto source = Quad(*scene, "Hidden emitter", 0.17f, 0.15f, 1, black);
        auto shield = Quad(*scene, "Black baffle", 1, 0, 1, black);
        a.GetComponent<Component::Transform>().Position.x = -1.25f;
        b.GetComponent<Component::Transform>().Position.x = 0.1f;
        target.GetComponent<Component::Transform>().Position.x = 0.85f;
        source.GetComponent<Component::Transform>().Position.x = -1.25f;
        auto& baffle = shield.GetComponent<Component::Transform>();
        baffle.Rotation.y = glm::radians(90.0f);
        baffle.Position = {-0.94f, 0, 0.225f};
        baffle.Scale = {0.425f, 2, 1};
        auto lamp = source.GetComponent<Component::MeshRender>().materials[0];
        lamp->SetVec3("u_EmissiveColor", glm::vec3(48, 0, 0));
        auto switchLamp = [&](float power) {
            lamp->SetFloat("u_EmissiveStrength", power);
            shared->HardwareScene->Update(*scene);
            Check(shared->HardwareScene->GetLightCount() == 0, "Unexpected direct light in relay scene");
        };
        auto aim = [&](float x, float z) {
            view = glm::lookAtRH(glm::vec3(x, 0, 0.7f), glm::vec3(x, 0, z), glm::vec3(0, 1, 0));
        };
        switchLamp(1);
        setup(true);
        auto seed = [&](bool enabled) {
            surfel->SetMultiBounce(enabled);
            aim(-1.25f, 1.2f);
            auto first = measure(20);
            aim(0.1f, 0);
            auto second = measure(20);
            aim(0.85f, 1.2f);
            auto last = measure(20);
            Check(first[1].a > 0.5f && second[1].a > 0.5f && last[1].a > 0.5f, "Missing relay coverage");
            return glm::vec3(first[1].r, second[1].r, last[1].r);
        };
        auto control = seed(false);
        Check(control.x > 0.1f && control.y < 1e-5f && control.z < 1e-5f, "Unblocked shortcut in relay scene");
        switchLamp(0);
        Check(glm::length(seed(true)) < 1e-5f, "Cold chain was already lit");
        auto meanRed = [](const Surface& records) {
            Check(!records.empty(), "Missing propagation surface");
            float sum = 0;
            for (const auto& [id, s] : records)
                sum += s.positionRed.w;
            return sum / records.size();
        };
        switchLamp(1);
        for (int frame = 1; frame <= 3; ++frame)
        {
            measure(1);
            const float rA = meanRed(surface(a)), rB = meanRed(surface(b)), rR = meanRed(surface(target));
            std::cout << "Pulse " << frame << " A/B/R: " << rA << '/' << rB << '/' << rR << std::endl;
            Check(rA > 0.001f && (frame < 2 ? rB == 0 : rB > 1e-5f) && (frame < 3 ? rR == 0 : rR > 1e-6f),
                  "Expected one new diffuse transfer per completed frame");
        }
        const auto frame12 = measure(9);
        const auto frame13 = measure(1);
        Check(frame12[8].x == 0 && frame13[8].x > 0, "Guiding did not resume after the 12-frame light edit");
        auto steady = measure(51);
        auto late = measure(176);
        uint32_t now = 0;
        for (const auto& [id, s] : surface(target))
            now = std::max(now, s.usage.w);
        auto contributors = [&](const Surface& records) {
            uint32_t count = 0;
            for (const auto& [id, s] : records)
                if (s.usage.x + 180 < now && s.usage.y + 1 >= now && s.usage.z + 8 >= now && s.positionRed.w > 0)
                    ++count;
            return count;
        };
        uint32_t activeA = contributors(surface(a)), activeB = contributors(surface(b));
        std::cout << "Off-screen A/B contributors, R at 64/240: " << activeA << '/' << activeB
                  << ", " << steady[1].r << '/' << late[1].r << std::endl;
        Check(activeA && activeB && steady[1].r > 0.001f && late[1].r > steady[1].r * 0.3f &&
              late[1].r < steady[1].r * 3.0f, "Off-screen chain expired or accumulated unbounded energy");
        switchLamp(0);
        auto cutoff = measure(40);
        std::cout << "Chain cutoff at 40: " << cutoff[1].r << std::endl;
        Check(cutoff[1].r < late[1].r * 0.05f, "Two-hop feedback failed to decay");
        aim(10, 1.2f);
        const auto empty = measure(200);
        Check(empty[7] == glm::vec4(0) && empty[8].w == 0 && empty[9].w == 0,
              "An empty view dispatched stale grid, active-list or ray work");
        Check(surface(a).empty() && surface(b).empty() && surface(target).empty(),
              "Disconnected feedback cycle kept invisible surfaces alive");

        // A single 16 cm cell can legitimately contain well over 48 small
        // surfels. Pan over its four quadrants, hold still, then zoom out 6x.
        for (auto e : {a, b, target, source, shield})
            scene->DestoryEntity(e);
        auto plane = Quad(*scene, "Dense surface", 2, 0.04f, 1, white);
        auto ceiling = Quad(*scene, "Uniform ceiling", 8, 1.2f, -1, black);
        auto ceilingMat = ceiling.GetComponent<Component::MeshRender>().materials[0];
        ceilingMat->SetVec3("u_EmissiveColor", glm::vec3(1, 0, 0));
        ceilingMat->SetFloat("u_EmissiveStrength", 1);
        shared->HardwareScene->Update(*scene);
        surfel->Reset();
        auto framePlane = [&](float x, float y, float extent) {
            projection = glm::orthoRH_ZO(-extent, extent, -extent, extent, 10.f, 0.1f);
            view = glm::lookAtRH(glm::vec3(x, y, 0.6f), glm::vec3(x, y, 0), glm::vec3(0, 1, 0));
        };
        auto inCell = [&] {
            int count = 0;
            for (const auto& [id, s] : surface(plane))
                if (s.positionRed.x >= 0 && s.positionRed.x < 0.16f &&
                    s.positionRed.y >= 0 && s.positionRed.y < 0.16f)
                    ++count;
            return count;
        };
        for (float x : {0.04f, 0.12f})
            for (float y : {0.04f, 0.12f})
            {
                framePlane(x, y, 0.048f);
                measure(32);
            }
        int denseStart = inCell();
        auto packed = measure(72);
        int denseEnd = inCell();
        framePlane(0.08f, 0.08f, 0.288f);
        auto zoomed = measure(96);
        int thinned = inCell();
        std::cout << "Dense hold start/end/zoom, red before/after: " << denseStart << '/' << denseEnd
                  << '/' << thinned << ", " << packed[1].r << '/' << zoomed[1].r << std::endl;
        Check(denseStart > 48 && packed[9].x > 48 && denseEnd < denseStart * 1.3f, "Dense cell kept spawning redundant surfels");
        Check(thinned < denseEnd * 0.5f && packed[1].a > 0.9f && zoomed[1].a > 0.9f &&
              packed[1].r > 0.7f && zoomed[1].r > 0.7f, "Zoom-out did not prune excess density while retaining light");

        // Two opposite sides occupy the same cells. They must retain distinct
        // means while the camera alternates between illuminated and dark sides.
        auto underside = Quad(*scene, "Dense underside", 2, 0.02f, -1, white);
        shared->HardwareScene->Update(*scene);
        view = glm::lookAtRH(glm::vec3(0.08f, 0.08f, -0.6f), glm::vec3(0.08f, 0.08f, 0), glm::vec3(0, 1, 0));
        const auto lower = measure(48);
        framePlane(0.08f, 0.08f, 0.288f);
        const auto upper = measure(2);
        std::cout << "Multi-plane anchors, lit/dark: " << lower[9].y << ", " << upper[1].r << '/' << lower[1].r << std::endl;
        Check(lower[9].y > 0 && lower[1].a > 0.9f && lower[1].r < 0.001f && upper[1].r > 0.7f,
              "Cell averages crossed the opposing faces of a thin wall");

        // No opaque surface is visible after turning around. Only the
        // transparent fragments can keep this relay active past 180 frames.
        for (auto e : {plane, underside, ceiling})
            scene->DestoryEntity(e);
        auto mirror = Quad(*scene, "Probe relay", 1.5f, 1.2f, -1, white);
        auto sideLamp = Quad(*scene, "Probe lamp", 0.34f, 0.08f, 1, black);
        sideLamp.GetComponent<Component::Transform>().Position.x = 1.55f;
        auto glow = sideLamp.GetComponent<Component::MeshRender>().materials[0];
        glow->SetVec3("u_EmissiveColor", glm::vec3(64, 0, 0));
        glow->SetFloat("u_EmissiveStrength", 1);
        auto window = Quad(*scene, "Only glass", 0.95f, 0.35f, 1, white);
        window.GetComponent<Component::MeshRender>().materials[0] = glassMat;
        SceneChanges::NotifyMaterialAssignment();
        shared->HardwareScene->Update(*scene);
        setup(true, false, true);
        surfel->Reset();
        projection = glm::orthoRH_ZO(-1.f, 1.f, -1.f, 1.f, 10.f, 0.1f);
        view = look(1.2f);
        auto seeded = measure(48);
        Check(seeded[1].r > 0.02f && !surface(mirror).empty(), "Missing glass-only relay seed");
        view = look(0);
        auto onlyGlass = measure(240);
        auto probeDonors = surface(mirror);
        uint32_t marked = 0;
        for (const auto& [id, s] : probeDonors)
            if (s.usage.z > s.usage.x + 180 && s.usage.y >= s.usage.z && s.positionRed.w > 0)
                ++marked;
        std::cout << "Glass-only relay 240 frames: " << probeDonors.size() << " retained, " << marked
                  << " marked, relay red " << (probeDonors.empty() ? 0.f : meanRed(probeDonors))
                  << ", glass red " << onlyGlass[0].r << ", opaque coverage " << onlyGlass[1].a << std::endl;
        Check(onlyGlass[1].a == 0, "Opaque geometry visible in glass-only frame");
        if (dynamic_cast<const RHIVulkanContext&>(context).SupportsFragmentAtomics())
            Check(onlyGlass[0].r > 0.005f && marked > 0,
                  "Transparent-only contributions did not keep off-screen surfels alive");
        else
            Check(probeDonors.empty(), "Unused relay survived without fragment feedback");
        window.GetComponent<Component::Transform>().Position.x = 20;
        SceneChanges::Notify(SceneChanges::Category::InstanceTransform);
        shared->HardwareScene->Update(*scene);
        measure(200);
        Check(surface(mirror).empty(), "Off-screen glass refreshed unused probes indefinitely");

        std::cout << "PASS: Vulkan Deferred, Ray Query shadows disabled\n"
                  << "Reference red " << disabled[0].r << ", bounced RGB "
                  << bounced[0].r << " / " << bounced[0].g << " / " << bounced[0].b
                  << ", coverage " << bounced[1].a << ", reflector removed " << removed[0].r
                  << ", baked green restored " << restored[0].g << '\n'
                  << "Requested " << bounced[7].x << ", sorted " << bounced[7].y
                  << ", near-hit depth bins " << occluded[7].z << ", guided rays " << bounced[8].x
                  << ", moved anchors " << moved[8].z << std::endl;
        currentcamera = nullptr;
    }
}

int main(int argc, char** argv) try
{
    Engine::Log::Init();
    std::unique_ptr<Engine::Window> window(Engine::Window::Create({"Surfel GI test", 320, 240}));
    const std::string mode = argc > 1 ? argv[1] : "";
    const bool fallback = mode == "--probe-fallback";
    auto* handle = static_cast<GLFWwindow*>(window->GetWindow());
    Ref<RHIContext> context;
    if (fallback)
    {
        context = CreateRef<ProbeFallbackContext>(handle);
        context->Init(handle);
        RHIContext::Get() = context;
        std::cout << "Testing probe sampling without fragment feedback" << std::endl;
    }
    else
        context = RHIContext::Create(handle);
    Check(RHIRayTracingScene::IsSupported(), "The acceptance test requires hardware Ray Query");
    int result = 0;
    try
    {
        Check(fallback || mode.empty() || mode == "--preview-only" || mode == "--sphere-only" ||
              mode == "--close-only" || mode == "--far-depth-only" || mode == "--turn-only" || mode == "--pitch-only" ||
              mode == "--skin-only" || mode == "--energy-only" || mode == "--cutout-only" ||
              mode == "--guiding-only" || mode == "--lightcuts-only" || mode == "--probes-only" || mode == "--main-only",
              "Use --preview-only, --sphere-only, --close-only, --far-depth-only, --turn-only, --pitch-only, --skin-only, --cutout-only, --energy-only, "
              "--guiding-only, --lightcuts-only, --probes-only, --probe-fallback or --main-only");
        if (mode.empty() || mode == "--preview-only") Run(*context, Suite::Preview);
        if (mode.empty() || mode == "--sphere-only") Run(*context, Suite::Sphere);
        if (mode.empty() || mode == "--close-only") Run(*context, Suite::Close);
        if (mode.empty() || mode == "--far-depth-only") Run(*context, Suite::FarDepth);
        if (mode.empty() || mode == "--turn-only") Run(*context, Suite::Turn);
        if (mode.empty() || mode == "--turn-only" || mode == "--pitch-only") Run(*context, Suite::Pitch);
        if (mode.empty() || mode == "--skin-only") Run(*context, Suite::Skin);
        if (mode.empty() || mode == "--cutout-only") Run(*context, Suite::Cutout);
        if (mode.empty() || mode == "--energy-only") Run(*context, Suite::Energy);
        if (mode.empty() || mode == "--guiding-only") Run(*context, Suite::Guiding);
        if (mode.empty() || mode == "--lightcuts-only") Run(*context, Suite::Lightcuts);
        if (fallback || mode.empty() || mode == "--probes-only") Run(*context, Suite::Probes);
        if (fallback || mode.empty() || mode == "--main-only") Run(*context, Suite::Main);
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

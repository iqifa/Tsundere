#include "Core/Window.h"
#include "Debug/Profiler.h"
#include "Pipeline/Passes/ClusteredLocalLightPass.h"
#include "Pipeline/Passes/DeferredLight.h"
#include "Pipeline/Passes/GBufferPass.h"
#include "Pipeline/Passes/SurfelGIPass.h"
#include "Platform/RHI/RHIContext.h"
#include "Platform/RHI/RHIGpuTimer.h"
#include "Platform/RHI/RHITextureLibrary.h"
#include "Trans/SceneCamera.h"

#include <assimp/Importer.hpp>
#include <assimp/postprocess.h>
#include <assimp/scene.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string_view>

namespace
{
    constexpr uint32_t Width = 1600, Height = 900;
    constexpr uint32_t GridX = 32, GridY = 18, ProbeCount = GridX * GridY;
    constexpr const char* OutputPath = "build/surfel-gi-tests/sponza.csv";
    constexpr const char* MotionPath = "build/surfel-gi-tests/sponza-motion.csv";
    const glm::vec3 Eye(-11.0f, 2.15f, 0.0f);
    const glm::vec3 Target(2.5f, 2.8f, 0.0f);

    void Check(bool condition, const char* message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    struct Probe
    {
        glm::vec4 position;
        glm::vec4 normal;
        glm::vec4 irradiance;
    };
    static_assert(sizeof(Probe) == 48);
    using Probes = std::array<Probe, ProbeCount>;

    float Luminance(const Probe& probe)
    {
        return glm::dot(glm::vec3(probe.irradiance), glm::vec3(0.2126f, 0.7152f, 0.0722f));
    }

    double Percentile(std::vector<double> samples, double fraction)
    {
        Check(!samples.empty(), "No samples for percentile");
        std::sort(samples.begin(), samples.end());
        return samples[static_cast<size_t>(fraction * (samples.size() - 1))];
    }

    class ProbePass final : public RenderGraphPass
    {
    public:
        explicit ProbePass(Ref<RGFrameData> frame) : m_Frame(std::move(frame))
        {
            m_Uniform = RHIBuffer::Create({sizeof(Uniform), BufferUsage::Uniform, true, nullptr});
            m_Anchors = RHIBuffer::Create({sizeof(Probes), BufferUsage::Storage, true, nullptr});
            m_Results = RHIBuffer::Create({sizeof(Probes), BufferUsage::Storage, true, nullptr});
            m_Set = RHIDescriptorSet::Create();
            for (uint32_t binding = 0; binding < 3; ++binding)
                m_Set->BindTexture(binding, nullptr, binding);
            m_Set->BindUniformBuffer(3, m_Uniform);
            m_Set->BindStorageBuffer(4, m_Anchors);
            m_Set->BindStorageBuffer(5, m_Results);
            PipelineDesc desc;
            desc.shader = RHIShader::CreateCompute("tests/shaders/SurfelGISponzaProbes.shader");
            Check(!!desc.shader, "Probe shader");
            desc.isCompute = true;
            desc.descriptorSets = {m_Set};
            m_Pipeline = RHIPipeline::Create(desc);
            Check(!!m_Pipeline, "Probe pipeline");
        }

        const char* GetName() const override { return "SponzaProbes"; }

        void Setup(RenderGraphBuilder& builder) override
        {
            m_GI = builder.ReadTexture("SurfelGI.Irradiance");
            m_Depth = builder.ReadTexture("Gbuffer.Depth");
            m_Normal = builder.ReadTexture("Gbuffer.Normal");
        }

        void Capture() { m_Count = ProbeCount; m_Capture = true; }
        void Follow(const Probes& probes, uint32_t count)
        {
            m_Anchors->Upload(probes.data(), count * sizeof(Probe));
            m_Count = count;
            m_Capture = false;
        }

        void Execute(RenderGraphContext& context) override
        {
            auto* gi = context.GetTexture(m_GI);
            auto* depth = context.GetTexture(m_Depth);
            auto* normal = context.GetTexture(m_Normal);
            Check(gi && depth && normal, "Probe geometry buffers");
            const auto& vp = m_Frame->Camera.JitteredViewProj;
            const Uniform params{vp, glm::inverse(vp), {m_Count, GridX, GridY, m_Capture ? 1u : 0u}};
            m_Uniform->Upload(&params, sizeof(params));
            m_Set->Reset();
            m_Set->BindTexture(0, gi, 0);
            m_Set->BindTexture(1, depth, 1);
            m_Set->BindTexture(2, normal, 2);
            m_Set->BindUniformBuffer(3, m_Uniform);
            m_Set->BindStorageBuffer(4, m_Anchors);
            m_Set->BindStorageBuffer(5, m_Results);
            m_Set->Apply(0);
            auto& cmd = context.GetCmd();
            cmd.BindPipeline(m_Pipeline);
            cmd.BindDescriptorSet(m_Set, 0);
            cmd.Dispatch((m_Count + 63) / 64);
            cmd.ResourceBarrier(BarrierFlags::HostRead);
        }

        Probes Read() const
        {
            const auto* mapped = static_cast<const Probe*>(m_Results->Map());
            Check(mapped != nullptr, "Probe readback");
            Probes result{};
            std::copy_n(mapped, m_Count, result.begin());
            m_Results->Unmap();
            return result;
        }

    private:
        struct Uniform { glm::mat4 vp, inverse; glm::uvec4 config; };
        Ref<RGFrameData> m_Frame;
        Ref<RHIDescriptorSet> m_Set;
        Ref<RHIPipeline> m_Pipeline;
        Ref<RHIBuffer> m_Uniform, m_Anchors, m_Results;
        RGTextureHandle m_GI, m_Depth, m_Normal;
        uint32_t m_Count = ProbeCount;
        bool m_Capture = true;
    };

    class ViewCapturePass final : public RenderGraphPass
    {
    public:
        ViewCapturePass()
        {
            m_Pixels = RHIBuffer::Create({2 * CaptureWidth * CaptureHeight * sizeof(uint32_t),
                                         BufferUsage::Storage, true, nullptr});
            m_Set = RHIDescriptorSet::Create();
            m_Set->BindTexture(0, nullptr, 0);
            m_Set->BindTexture(1, nullptr, 1);
            m_Set->BindStorageBuffer(2, m_Pixels);
            PipelineDesc desc;
            desc.isCompute = true;
            desc.shader = RHIShader::CreateCompute("tests/shaders/SurfelGIViewCapture.shader");
            desc.descriptorSets = {m_Set};
            Check(!!desc.shader, "Surfel GI view capture shader");
            m_Pipeline = RHIPipeline::Create(desc);
            Check(!!m_Pipeline, "Surfel GI view capture pipeline");
        }

        const char* GetName() const override { return "SurfelGIViewCapture"; }
        void Setup(RenderGraphBuilder& builder) override
        {
            m_GI = builder.ReadTexture("SurfelGI.Irradiance");
            m_Disks = builder.ReadTexture("SurfelGI.Disks");
        }

        void CaptureNextFrame() { m_Capture = true; }

        void Execute(RenderGraphContext& context) override
        {
            if (!m_Capture)
                return;
            m_Capture = false;
            auto* gi = context.GetTexture(m_GI);
            auto* disks = context.GetTexture(m_Disks);
            Check(gi && disks, "Surfel GI viewport views unavailable");
            m_Set->Reset();
            m_Set->BindTexture(0, gi, 0);
            m_Set->BindTexture(1, disks, 1);
            m_Set->BindStorageBuffer(2, m_Pixels);
            m_Set->Apply(0);
            auto& cmd = context.GetCmd();
            cmd.BindPipeline(m_Pipeline);
            cmd.BindDescriptorSet(m_Set, 0);
            cmd.Dispatch((CaptureWidth + 7) / 8, (CaptureHeight + 7) / 8);
            cmd.ResourceBarrier(BarrierFlags::HostRead);
        }

        void SaveViews() const
        {
            const auto* data = static_cast<const uint32_t*>(m_Pixels->Map());
            Check(data != nullptr, "Surfel GI viewport readback");
            std::array<std::vector<char>, 2> rgb;
            uint32_t image = 0;
            for (auto& pixels : rgb)
            {
                pixels.reserve(CaptureWidth * CaptureHeight * 3);
                for (uint32_t i = 0; i < CaptureWidth * CaptureHeight; ++i)
                {
                    const uint32_t flipped = (CaptureHeight - 1 - i / CaptureWidth) * CaptureWidth + i % CaptureWidth;
                    const uint32_t packed = data[image * CaptureWidth * CaptureHeight + flipped];
                    for (uint32_t channel = 0; channel < 3; ++channel)
                        pixels.push_back(static_cast<char>((packed >> (8 * channel)) & 255));
                }
                ++image;
            }
            m_Pixels->Unmap();
            constexpr const char* paths[] = {"build/surfel-gi-tests/sponza-gi.ppm",
                                             "build/surfel-gi-tests/sponza-surfels.ppm"};
            for (size_t i = 0; i < rgb.size(); ++i)
            {
                std::ofstream stream(paths[i], std::ios::binary);
                stream << "P6\n" << CaptureWidth << ' ' << CaptureHeight << "\n255\n";
                stream.write(rgb[i].data(), rgb[i].size());
                Check(!!stream, "Writing Sponza viewport capture failed");
                std::cout << "Saved " << paths[i] << '\n';
            }
        }

    private:
        static constexpr uint32_t CaptureWidth = Width / 2, CaptureHeight = Height / 2;
        Ref<RHIBuffer> m_Pixels;
        Ref<RHIDescriptorSet> m_Set;
        Ref<RHIPipeline> m_Pipeline;
        RGTextureHandle m_GI, m_Disks;
        bool m_Capture = false;
    };

    Ref<Engine::Material> Material(const Ref<RHIShader>& shader, const std::string& name, glm::vec4 color)
    {
        auto material = CreateRef<Engine::Material>(name, shader);
        material->SetVec4("u_BaseColor", color);
        material->SetFloat("u_Metallic", 0.0f);
        material->SetFloat("u_Roughness", 0.8f);
        return material;
    }

    void LoadSponza(Scene& scene, const Ref<RHIShader>& shader, const std::filesystem::path& path)
    {
        Assimp::Importer importer;
        const auto* obj = importer.ReadFile(path.string(),
            aiProcess_Triangulate | aiProcess_GenSmoothNormals | aiProcess_JoinIdenticalVertices);
        Check(obj && obj->HasMeshes(), importer.GetErrorString());
        auto entity = scene.CreateEntity("Sponza Deferred");
        auto& binding = entity.AddComponent<Component::MeshRender>();
        binding.ModelPath = path.string();
        entity.GetComponent<Component::Transform>().Scale = glm::vec3(0.01f);

        std::vector<Ref<Engine::Material>> materials(obj->mNumMaterials);
        uint32_t textures = 0;
        for (uint32_t i = 0; i < obj->mNumMaterials; ++i)
        {
            const auto& source = *obj->mMaterials[i];
            aiColor3D diffuse(0.5f, 0.5f, 0.5f);
            source.Get(AI_MATKEY_COLOR_DIFFUSE, diffuse);
            auto material = Material(shader, source.GetName().C_Str(), {diffuse.r, diffuse.g, diffuse.b, 1});
            aiString file;
            if (source.GetTexture(aiTextureType_DIFFUSE, 0, &file) == AI_SUCCESS)
            {
                auto texture = TextureLibiary::Load((path.parent_path() / file.C_Str()).string());
                Check(!!texture, "Sponza albedo did not load");
                material->SetTexture("texture_diffuse1", texture);
                ++textures;
            }
            materials[i] = std::move(material);
        }
        Check(textures > 0, "Sponza loaded without textured materials");

        auto model = CreateRef<Model>();
        uint64_t triangles = 0;
        for (uint32_t i = 0; i < obj->mNumMeshes; ++i)
        {
            const auto& source = *obj->mMeshes[i];
            auto& mesh = model->meshes.emplace_back();
            mesh.SourceIndex = i;
            for (uint32_t v = 0; v < source.mNumVertices; ++v)
            {
                const auto& p = source.mVertices[v];
                const auto& n = source.mNormals[v];
                const auto uv = source.HasTextureCoords(0) ? source.mTextureCoords[0][v] : aiVector3D();
                mesh.vertices.emplace_back(glm::vec3(p.x, p.y, p.z), glm::vec3(n.x, n.y, n.z), glm::vec2(uv.x, uv.y));
            }
            for (uint32_t f = 0; f < source.mNumFaces; ++f)
            {
                const auto& face = source.mFaces[f];
                if (face.mNumIndices == 3)
                    mesh.indices.insert(mesh.indices.end(), face.mIndices, face.mIndices + 3);
            }
            triangles += mesh.indices.size() / 3;
            mesh.setupMesh();
            binding.materials.push_back(materials.at(source.mMaterialIndex));
        }

        My_map::m_ModleMap[binding.ModelPath] = model;
        std::cout << "Sponza " << model->meshes.size() << " meshes, " << triangles
                  << " triangles, " << textures << " textured materials, OBJ scale 0.01\n";
    }

    Entity Quad(Scene& scene, const Ref<Engine::Material>& material, const char* name,
                glm::vec3 corner, glm::vec3 across, glm::vec3 up)
    {
        auto entity = scene.CreateEntity(name);
        auto& binding = entity.AddComponent<Component::MeshRender>();
        binding.ModelPath = std::filesystem::absolute(std::string("build/surfel-gi-tests/") + name + ".obj").string();
        auto model = CreateRef<Model>();
        auto& mesh = model->meshes.emplace_back();
        const auto normal = glm::normalize(glm::cross(across, up));
        for (auto p : {corner, corner + across, corner + across + up, corner + up})
            mesh.vertices.emplace_back(p, normal);
        mesh.indices = {0, 1, 2, 0, 2, 3};
        mesh.setupMesh();
        My_map::m_ModleMap[binding.ModelPath] = model;
        binding.materials = {material};
        return entity;
    }

    Probes AddThinWall(Scene& scene, const Ref<RHIShader>& shader)
    {
        auto matte = Material(shader, "Witness matte", glm::vec4(1));
        auto emissive = Material(shader, "Witness emitter", glm::vec4(1));
        emissive->SetVec3("u_EmissiveColor", {1, 0, 0});
        emissive->SetFloat("u_EmissiveStrength", 20);
        constexpr float Edge = 0.15f;
        Quad(scene, matte, "Lit receiver", {Edge - 1.2f, 3.25f, 0.02f}, {1.2f, 0, 0}, {0, 1.5f, 0});
        Quad(scene, matte, "Dark receiver", {Edge, 3.25f, 0}, {1.2f, 0, 0}, {0, 1.5f, 0});
        // A two-centimetre divider separates the two sides. Each face has both
        // real geometry and its own vertex normal, even at the shared seam.
        Quad(scene, matte, "Divider left", {Edge - 0.01f, 1.0f, -0.5f}, {0, 0, 4.0f}, {0, 6, 0});
        Quad(scene, matte, "Divider right", {Edge + 0.01f, 1.0f, 3.5f}, {0, 0, -4.0f}, {0, 6, 0});
        Quad(scene, emissive, "Off-screen red source", {Edge - 0.02f, 2.8f, 2.6f}, {-2, 0, 0}, {0, 2.4f, 0});
        Probes probes{};
        uint32_t index = 0;
        for (float y : {3.79f, 4.03f, 4.23f})
            for (float x : {0.045f, 0.075f, 0.13f})
                for (float sign : {-1.f, 1.f})
                    probes[index++] = {{Edge + sign * x, y, sign < 0 ? 0.02f : 0.0f, 1}, {0, 0, 1, 0}, {}};
        return probes;
    }

    class Benchmark
    {
    public:
        Benchmark(RHIContext& context, Ref<Scene> scene)
            : m_Context(context), m_Scene(std::move(scene)), m_Frame(CreateRef<RGFrameData>()),
              m_Surfel(CreateRef<SurfelGIPass>(m_Frame)), m_Probe(CreateRef<ProbePass>(m_Frame))
        {
            currentcamera = &m_Camera;
            m_Frame->IBLEnabled = false;
            m_Projection = glm::perspectiveRH_ZO(glm::radians(55.f), float(Width) / Height, 0.05f, 80.f);
        }

        void Graph(bool gi, bool probes, const Ref<ViewCapturePass>& capture = {})
        {
            m_Context.WaitIdle();
            m_Graph.Reset();
            m_Frame->SurfelGIActive = gi;
            if (gi)
            {
                if (!m_Frame->HardwareScene)
                    m_Frame->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
                m_Frame->HardwareScene->Update(*m_Scene);
                Check(SurfelGIPass::HasScene(m_Frame->HardwareScene), "Sponza hardware scene unavailable");
                Check(m_Surfel->Prepare(), "Sponza surfel pipeline unavailable");
                m_Surfel->SetShowSurfels(!!capture);
                m_Surfel->Reset();
            }
            auto gbuffer = CreateRef<GbufferPass>(m_Scene, m_Frame);
            auto deferred = CreateRef<DeferredLightPass>(m_Scene, m_Frame);
            auto forward = CreateRef<ForwardOpaquePass>(m_Scene, m_Frame);
            for (const auto& pass : std::array<Ref<RenderGraphPass>, 4>{gbuffer, m_Surfel, deferred, forward})
                pass->SetViewportSize(Width, Height);
            m_Graph.AddPass(gbuffer);
            if (gi)
                m_Graph.AddPass(m_Surfel);
            m_Graph.AddPass(deferred);
            m_Graph.AddPass(CreateRef<ClusteredLocalLightPass>(m_Scene, m_Frame));
            m_Graph.AddPass(forward);
            if (probes)
                m_Graph.AddPass(m_Probe);
            if (capture)
                m_Graph.AddPass(capture);
            m_Graph.Compile();
        }

        void Render(glm::vec3 eye = Eye, glm::vec3 target = Target, RHIGpuTimer* timing = nullptr)
        {
            Engine::Profiler::BeginFrame();
            m_Context.BeginFrame();
            Check(m_Context.IsFrameActive(), "Vulkan frame unavailable");
            m_Camera.SetPos(eye);
            m_Frame->BeginCameraFrame(glm::lookAtRH(eye, target, {0, 1, 0}), m_Projection, Width, Height, &m_Camera);
            if (m_Frame->SurfelGIActive)
                m_Frame->HardwareScene->Update(*m_Scene);
            if (timing)
                timing->Begin(*m_Context.GetCommandBuffer());
            m_Graph.Execute(m_Context);
            if (timing)
                timing->End(*m_Context.GetCommandBuffer());
            m_Frame->EndCameraFrame();
            m_Context.EndFrame();
            Engine::Profiler::EndFrame();
        }

        void CaptureViews()
        {
            auto capture = CreateRef<ViewCapturePass>();
            Graph(true, false, capture);
            for (int frame = 0; frame < 63; ++frame)
                Render();
            capture->CaptureNextFrame();
            Render();
            m_Context.WaitIdle();
            capture->SaveViews();
        }

        void Measure(std::ostream& csv)
        {
            std::array<std::vector<double>, 2> graphTimes;
            std::vector<double> surfelTimes;
            std::array<std::vector<double>, SurfelGIPass::GpuStageNames.size()> stages;
            m_Surfel->EnableStageTimers();
            Engine::Profiler::SetEnabled(true);
            for (const bool gi : {false, true, true, false})
            {
                Graph(gi, false);
                auto timer = RHIGpuTimer::Create();
                Check(!!timer, "Vulkan timestamps unavailable");
                for (int frame = 0; frame < 46; ++frame)
                {
                    Render(Eye, Target, timer.get());
                    if (frame < 16 || !timer->HasNewResult())
                        continue;
                    const double elapsed = timer->GetMilliseconds();
                    graphTimes[gi].push_back(elapsed);
                    double surfelMs = 0;
                    for (const auto& pass : Engine::Profiler::GetLastFrame().gpuPasses)
                        if (pass.name == "SurfelGI" && pass.freshGpu)
                        {
                            surfelMs = pass.gpuMs;
                            surfelTimes.push_back(surfelMs);
                        }
                    csv << "gpu_" << (gi ? "on" : "off") << ',' << frame << ',' << elapsed << ',' << surfelMs << '\n';
                    if (gi)
                        for (size_t stage = 0; stage < stages.size(); ++stage)
                            if (const double ms = m_Surfel->FreshStageMilliseconds(stage); ms >= 0.0)
                            {
                                stages[stage].push_back(ms);
                                csv << "gpu_stage," << frame << ',' << ms << ',' << SurfelGIPass::GpuStageNames[stage] << '\n';
                            }
                }
            }
            Engine::Profiler::SetEnabled(false);
            Check(graphTimes[0].size() >= 50 && graphTimes[1].size() >= 50 && surfelTimes.size() >= 50,
                  "Insufficient GPU timestamp samples");
            for (bool gi : {false, true})
                std::cout << "GPU GI " << (gi ? "on " : "off ") << graphTimes[gi].size()
                          << " frames median/p95 " << Percentile(graphTimes[gi], 0.5) << '/'
                          << Percentile(graphTimes[gi], 0.95) << " ms\n";
            std::cout << "GPU SurfelGI pass median/p95 " << Percentile(surfelTimes, 0.5) << '/'
                      << Percentile(surfelTimes, 0.95) << " ms\n";
            for (size_t stage = 0; stage < stages.size(); ++stage)
            {
                Check(stages[stage].size() >= 50, "Insufficient Surfel GI stage timestamps");
                std::cout << "GPU stage " << SurfelGIPass::GpuStageNames[stage] << " median/p95 "
                          << Percentile(stages[stage], 0.5) << '/' << Percentile(stages[stage], 0.95) << " ms\n";
            }
        }

        void Quality(std::ostream& csv)
        {
            Graph(true, true);
            m_Probe->Capture();
            for (int i = 0; i < 64; ++i)
                Render();
            m_Context.WaitIdle();
            const auto reference = m_Probe->Read();
            m_Probe->Follow(reference, ProbeCount);
            std::ofstream detail(MotionPath);
            Check(!!detail, "Sponza motion CSV");
            detail << "frame,probe,offset,x,y,z,moved_x,moved_y,moved_z,reference,current,reference_coverage,current_coverage\n";
            std::vector<double> errors;
            double worstCoverage = 1.0;
            for (int frame = 0; frame <= 32; ++frame)
            {
                const float offset = 0.85f * std::sin(glm::pi<float>() * frame / 32.0f);
                Render(Eye + glm::vec3(0, 0, offset), Target);
                m_Context.WaitIdle();
                const auto moved = m_Probe->Read();
                int visible = 0, covered = 0;
                for (size_t i = 0; i < moved.size(); ++i)
                {
                    const float initial = Luminance(reference[i]);
                    if (moved[i].position.w == 0.0f || reference[i].irradiance.a < 0.5f || initial < 0.025f)
                        continue;
                    ++visible;
                    if (moved[i].irradiance.a >= 0.5f)
                        ++covered;
                    const auto& p = reference[i].position;
                    const auto& q = moved[i].position;
                    const float current = Luminance(moved[i]);
                    detail << frame << ',' << i << ',' << offset << ',' << p.x << ',' << p.y << ',' << p.z
                           << ',' << q.x << ',' << q.y << ',' << q.z << ',' << initial << ',' << current
                           << ',' << reference[i].irradiance.a << ',' << moved[i].irradiance.a << '\n';
                    errors.push_back(std::abs(current - initial) / initial);
                }
                Check(visible >= 80, "Too few reference points visible during camera motion");
                const double coverage = double(covered) / visible;
                worstCoverage = std::min(worstCoverage, coverage);
                csv << "motion," << frame << ',' << coverage << ',' << visible << '\n';
            }
            std::cout << "Motion common probe samples " << errors.size() << ", relative luminance median/p95 "
                      << Percentile(errors, 0.5) << '/' << Percentile(errors, 0.95)
                      << ", worst coverage " << worstCoverage << '\n';

            const auto before = m_Probe->Read();
            auto luminance = [&](const Probes& after)
            {
                double sum = 0;
                int count = 0;
                for (size_t i = 0; i < after.size(); ++i)
                {
                    if (before[i].position.w > 0.0f && before[i].irradiance.a >= 0.5f && Luminance(before[i]) >= 0.025f)
                    {
                        sum += Luminance(after[i]) * after[i].irradiance.a;
                        ++count;
                    }
                }
                Check(count >= 80, "Too few reference points for lighting convergence");
                return sum / count;
            };
            const double initial = luminance(before);
            for (auto [entity, light] : m_Scene->m_Registry.view<Component::Light>().each())
                light.Intensity *= 2;
            SceneChanges::Notify(SceneChanges::Category::Lights);

            std::vector<double> series;
            for (int frame = 0; frame < 80; ++frame)
            {
                Render();
                m_Context.WaitIdle();
                series.push_back(luminance(m_Probe->Read()));
                csv << "relight," << frame + 1 << ',' << series.back() << ',' << initial << '\n';
            }
            const double steady = std::accumulate(series.end() - 16, series.end(), 0.0) / 16.0;
            int settled = 0;
            for (size_t i = 0; i + 8 <= series.size(); ++i)
                if (std::all_of(series.begin() + i, series.begin() + i + 8,
                    [&](double value) { return std::abs(value - steady) <= 0.1 * steady; }))
                {
                    settled = static_cast<int>(i + 1);
                    break;
                }
            Check(series.front() >= 0.75 * initial, "Lighting edit blacked out the established GI cache");
            Check(steady > initial * 1.4 && settled > 0, "Doubled light did not settle in the expected indirect range");
            std::cout << "Relight initial/first/steady " << initial << '/' << series.front() << '/' << steady
                      << ", frames to +/-10% for eight frames " << settled << '\n';

            for (auto [entity, light] : m_Scene->m_Registry.view<Component::Light>().each())
                light.Intensity = 0;
            SceneChanges::Notify(SceneChanges::Category::Lights);
            for (int frame = 0; frame < 12; ++frame)
                Render();
            m_Context.WaitIdle();
            const double cutoff = luminance(m_Probe->Read());
            Check(cutoff < 0.01 * steady, "Stale surfel lighting survived the light cutoff");
            csv << "cutoff,12," << cutoff << ',' << steady << '\n';
            std::cout << "Relight cutoff after 12 frames " << cutoff << '\n';
        }

        void ThinWall(const Ref<RHIShader>& shader, std::ostream& csv)
        {
            const auto reference = AddThinWall(*m_Scene, shader);
            Graph(true, true);
            m_Probe->Follow(reference, 18);
            for (int i = 0; i < 96; ++i)
                Render({0.15f, 4.0f, 1.65f}, {0.15f, 4.0f, 0});
            m_Context.WaitIdle();
            const auto result = m_Probe->Read();
            double lit = 0.0, dark = 0.0, darkMax = 0.0, darkCoverage = 1.0;
            for (size_t i = 0; i < 18; ++i)
            {
                Check(result[i].position.w > 0.0f &&
                      std::abs(result[i].position.z - reference[i].position.z) < 0.006f,
                      "Thin-wall probe did not read its intended receiver");
                const auto& rgba = result[i].irradiance;
                const double red = rgba.r * rgba.a;
                if (i % 2 == 0)
                    lit += red / 9;
                else
                {
                    dark += red / 9;
                    darkMax = std::max(darkMax, red);
                    darkCoverage = std::min(darkCoverage, double(rgba.a));
                }
                csv << "thin_wall," << i << ',' << red << ',' << rgba.a << '\n';
            }
            Check(lit > 0.1, "Thin-wall reference side did not receive red light");
            Check(darkCoverage >= 0.5, "Dark-side probes lack surfel coverage");
            Check(darkMax / lit <= 0.05, "Red bounce leaked across the thin-wall fixture");
            std::cout << "Thin wall red lit/dark/worst dark " << lit << '/' << dark << '/' << darkMax
                      << ", dark/lit " << dark / lit << ", min dark confidence " << darkCoverage << '\n';
        }

    private:
        RHIContext& m_Context;
        Ref<Scene> m_Scene;
        Ref<RGFrameData> m_Frame;
        Ref<SurfelGIPass> m_Surfel;
        Ref<ProbePass> m_Probe;
        SceneCamera m_Camera;
        glm::mat4 m_Projection;
        RenderGraph m_Graph;
    };

    void Run(RHIContext& context, const std::filesystem::path& path, bool capture)
    {
        auto scene = CreateRef<Scene>();
        auto shader = RHIShader::Create("res/shaders/GBuffer.shader");
        Check(!!shader, "Deferred material shader unavailable");
        LoadSponza(*scene, shader, std::filesystem::absolute(path).lexically_normal());
        auto sun = scene->CreateEntity("Sun");
        auto& sunLight = sun.AddComponent<Component::Light>();
        sunLight.Intensity = 3;
        sunLight.Ambient = 0;
        sun.GetComponent<Component::Transform>().Rotation =
            Component::LightRotationFromDirection(glm::normalize(glm::vec3(-0.18f, -1, 0.18f)));
        for (const auto position : {glm::vec3(-7, 3.4f, 0), glm::vec3(4, 4.3f, 0)})
        {
            auto local = scene->CreateEntity("Interior fill");
            local.GetComponent<Component::Transform>().Position = position;
            auto& light = local.AddComponent<Component::Light>();
            light.type = Component::Light::LightType::Point;
            light.Intensity = 45;
            light.Params.Attenuation = {16, 0.5f, {0, 0}};
        }
        Benchmark benchmark(context, scene);
        std::filesystem::create_directories("build/surfel-gi-tests");
        if (capture)
        {
            benchmark.CaptureViews();
            return;
        }
        std::ofstream csv(OutputPath);
        Check(!!csv, "Sponza CSV could not be created");
        csv << "test,frame_or_probe,value,secondary\n";
        benchmark.Measure(csv);
        benchmark.Quality(csv);
        benchmark.ThinWall(shader, csv);
        std::cout << "Sponza samples: " << OutputPath << '\n';
    }
}

int main(int argc, char** argv) try
{
    Check(argc == 2 || (argc == 3 && std::string_view(argv[2]) == "--capture-views"),
          "Usage: VulkanSurfelGISponza path-to-sponza.obj [--capture-views]");
    Engine::Log::Init();
    std::unique_ptr<Engine::Window> window(Engine::Window::Create({"Sponza Surfel GI validation", 320, 240}));
    auto context = RHIContext::Create(static_cast<GLFWwindow*>(window->GetWindow()));
    int result = 0;
    try
    {
        Check(RHIRayTracingScene::IsSupported(), "Sponza validation requires Vulkan Ray Query");
        Run(*context, argv[1], argc == 3);
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        result = 1;
    }
    context->WaitIdle();
    currentcamera = nullptr;
    My_map::Clear();
    TextureLibiary::Clear();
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

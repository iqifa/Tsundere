#include "Core/Assets/AssetDatabase.h"
#include "Core/MaterialLibrary.h"
#include "Core/Window.h"
#include "Pipeline/Passes/ClusteredLocalLightPass.h"
#include "Pipeline/Passes/DeferredLight.h"
#include "Pipeline/Passes/GBufferPass.h"
#include "Pipeline/Passes/PathTracingPass.h"
#include "Pipeline/Passes/SurfelGIPass.h"
#include "Platform/RHI/RHIContext.h"
#include "Scene/SceneSerializer.h"
#include "Trans/SceneCamera.h"

#include <assimp/Importer.hpp>
#include <assimp/postprocess.h>
#include <assimp/scene.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
    constexpr uint32_t Width = 512;
    constexpr uint32_t Height = 512;
    constexpr uint32_t PixelCount = Width * Height;

    void Check(bool condition, const std::string& message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    float Luminance(const glm::vec3& rgb)
    {
        return glm::dot(rgb, glm::vec3(0.2126f, 0.7152f, 0.0722f));
    }

    // ACES filmic tone map + sRGB transfer for readable visual captures.
    glm::vec3 ToneMapSRGB(glm::vec3 hdr)
    {
        hdr = glm::max(hdr, glm::vec3(0.0f));
        const glm::vec3 mapped = (hdr * (2.51f * hdr + 0.03f)) / (hdr * (2.43f * hdr + 0.59f) + 0.14f);
        const glm::vec3 clamped = glm::clamp(mapped, glm::vec3(0.0f), glm::vec3(1.0f));
        return glm::pow(clamped, glm::vec3(1.0f / 2.2f));
    }

    void SavePPM(const std::string& path, const std::vector<glm::vec4>& hdr, float exposure = 1.0f)
    {
        std::vector<char> rgb;
        rgb.reserve(PixelCount * 3);
        for (uint32_t y = 0; y < Height; ++y)
        {
            // Raster and PT targets store row 0 at bottom (OpenGL/ImGui UV convention).
            const uint32_t srcY = Height - 1 - y;
            for (uint32_t x = 0; x < Width; ++x)
            {
                const glm::vec3 srgb = ToneMapSRGB(glm::vec3(hdr[srcY * Width + x]) * exposure);
                rgb.push_back(static_cast<char>(std::clamp(int(std::lround(srgb.r * 255.0f)), 0, 255)));
                rgb.push_back(static_cast<char>(std::clamp(int(std::lround(srgb.g * 255.0f)), 0, 255)));
                rgb.push_back(static_cast<char>(std::clamp(int(std::lround(srgb.b * 255.0f)), 0, 255)));
            }
        }
        std::ofstream file(path, std::ios::binary);
        file << "P6\n" << Width << ' ' << Height << "\n255\n";
        file.write(rgb.data(), static_cast<std::streamsize>(rgb.size()));
        Check(!!file, "Failed to write " + path);
        std::cout << "Saved " << path << std::endl;
    }

    // Sample average over a small box centered at normalized (u, v), where
    // u in [0,1] runs left->right and v in [0,1] runs bottom->top.
    glm::vec4 SamplePatch(const std::vector<glm::vec4>& image, float u, float v, int halfRadius = 6)
    {
        const int cx = std::clamp(int(std::lround(u * float(Width - 1))), 0, int(Width - 1));
        const int cy = std::clamp(int(std::lround(v * float(Height - 1))), 0, int(Height - 1));
        glm::vec4 sum(0.0f);
        int count = 0;
        for (int dy = -halfRadius; dy <= halfRadius; ++dy)
        {
            for (int dx = -halfRadius; dx <= halfRadius; ++dx)
            {
                const int px = std::clamp(cx + dx, 0, int(Width - 1));
                const int py = std::clamp(cy + dy, 0, int(Height - 1));
                sum += image[static_cast<size_t>(py) * Width + static_cast<size_t>(px)];
                ++count;
            }
        }
        return sum / float(count);
    }

    // Synchronous model loader mirroring ResourceLoader::ExecuteModelLoad so tests
    // exercise the exact .obj.meta import settings used by the editor.
    void LoadSceneModels(Scene& scene)
    {
        for (auto [id, tag, meshRender] : scene.m_Registry.view<Component::Tag, Component::MeshRender>().each())
        {
            if (meshRender.ModelPath.empty())
                continue;
            if (My_map::m_ModleMap.count(meshRender.ModelPath))
                continue;

            const auto settings = Engine::AssetDatabase::GetModelImportSettings(meshRender.ModelPath);
            unsigned int flags = aiProcess_Triangulate;
            switch (settings.normals)
            {
            case Engine::ModelNormalMode::SmoothIfMissing: flags |= aiProcess_GenSmoothNormals; break;
            case Engine::ModelNormalMode::FlatIfMissing:   flags |= aiProcess_GenNormals; break;
            case Engine::ModelNormalMode::RecomputeSmooth: flags |= aiProcess_GenSmoothNormals | aiProcess_ForceGenNormals; break;
            case Engine::ModelNormalMode::RecomputeFlat:   flags |= aiProcess_GenNormals | aiProcess_ForceGenNormals; break;
            }
            if (settings.flipUVs) flags |= aiProcess_FlipUVs;
            if (settings.calcTangents) flags |= aiProcess_CalcTangentSpace;
            if (settings.convertToLeftHanded) flags |= aiProcess_ConvertToLeftHanded;
            if (settings.joinVertices) flags |= aiProcess_JoinIdenticalVertices;

            Assimp::Importer importer;
            importer.SetPropertyFloat(AI_CONFIG_PP_GSN_MAX_SMOOTHING_ANGLE, settings.smoothingAngle);
            const aiScene* imported = importer.ReadFile(meshRender.ModelPath, flags);
            Check(imported && imported->HasMeshes(),
                  "Assimp failed to load " + meshRender.ModelPath + ": " + importer.GetErrorString());

            auto model = CreateRef<Model>();
            uint64_t totalTriangles = 0;
            for (uint32_t m = 0; m < imported->mNumMeshes; ++m)
            {
                const aiMesh& src = *imported->mMeshes[m];
                auto& dst = model->meshes.emplace_back();
                dst.SourceIndex = m;
                dst.vertices.reserve(src.mNumVertices);
                for (uint32_t v = 0; v < src.mNumVertices; ++v)
                {
                    Vertex vert;
                    for (int b = 0; b < MAX_BONE_INFLUENCE; ++b)
                        vert.m_BoneIDs[b] = 0;
                    vert.Position = { src.mVertices[v].x, src.mVertices[v].y, src.mVertices[v].z };
                    vert.Normal = src.HasNormals()
                        ? glm::vec3(src.mNormals[v].x, src.mNormals[v].y, src.mNormals[v].z)
                        : glm::vec3(0.0f, 1.0f, 0.0f);
                    if (src.HasTextureCoords(0))
                    {
                        vert.TexCoords = { src.mTextureCoords[0][v].x, src.mTextureCoords[0][v].y };
                        if (src.HasTangentsAndBitangents())
                        {
                            vert.Tangent = { src.mTangents[v].x, src.mTangents[v].y, src.mTangents[v].z };
                            vert.Bitangent = { src.mBitangents[v].x, src.mBitangents[v].y, src.mBitangents[v].z };
                        }
                    }
                    dst.vertices.push_back(vert);
                }
                for (uint32_t f = 0; f < src.mNumFaces; ++f)
                {
                    const aiFace& face = src.mFaces[f];
                    Check(face.mNumIndices == 3, "Non-triangle face in " + meshRender.ModelPath);
                    const uint32_t i0 = face.mIndices[0], i1 = face.mIndices[1], i2 = face.mIndices[2];
                    dst.indices.push_back(i0);
                    dst.indices.push_back(i1);
                    dst.indices.push_back(i2);
                    // Verify right-handed CCW winding agrees with authored vertex normals.
                    const glm::vec3 geoNormal = glm::cross(
                        dst.vertices[i1].Position - dst.vertices[i0].Position,
                        dst.vertices[i2].Position - dst.vertices[i0].Position);
                    Check(glm::dot(geoNormal, dst.vertices[i0].Normal) > 0.0f,
                          "Inverted triangle winding in " + tag.tag + " (" + meshRender.ModelPath + ")");
                    ++totalTriangles;
                }
                dst.setupMesh();
            }
            Check(meshRender.materials.size() == model->meshes.size(),
                  "Material slot count mismatch on " + tag.tag + ": expected " +
                  std::to_string(model->meshes.size()) + ", got " + std::to_string(meshRender.materials.size()));
            My_map::m_ModleMap[meshRender.ModelPath] = model;
            std::cout << "Loaded " << tag.tag << ": " << model->meshes.size()
                      << " submesh(es), " << totalTriangles << " triangles" << std::endl;
        }
    }

    class CapturePass final : public RenderGraphPass
    {
    public:
        explicit CapturePass(std::string colorSource)
            : m_ColorSource(std::move(colorSource))
        {
            const uint32_t bytes = PixelCount * sizeof(glm::vec4);
            m_ColorBuf = RHIBuffer::Create({ bytes, BufferUsage::Storage, true, nullptr });
            m_NormalBuf = RHIBuffer::Create({ bytes, BufferUsage::Storage, true, nullptr });
            m_GIBuf = RHIBuffer::Create({ bytes, BufferUsage::Storage, true, nullptr });
            m_Set = RHIDescriptorSet::Create();
            for (uint32_t b = 0; b < 3; ++b)
                m_Set->BindTexture(b, nullptr, b);
            m_Set->BindStorageBuffer(3, m_ColorBuf);
            m_Set->BindStorageBuffer(4, m_NormalBuf);
            m_Set->BindStorageBuffer(5, m_GIBuf);

            PipelineDesc desc;
            desc.isCompute = true;
            desc.shader = RHIShader::CreateCompute("tests/shaders/CornellBoxCapture.shader");
            desc.descriptorSets = { m_Set };
            Check(!!desc.shader, "CornellBoxCapture compute shader failed to compile");
            m_Pipeline = RHIPipeline::Create(desc);
            Check(!!m_Pipeline, "CornellBoxCapture pipeline creation failed");
        }

        const char* GetName() const override { return "CornellBoxCapture"; }

        void Setup(RenderGraphBuilder& builder) override
        {
            m_Color = builder.ReadTexture(m_ColorSource);
            m_Normal = builder.ReadTexture("Gbuffer.Normal");
            m_GI = builder.ReadTexture("SurfelGI.Irradiance");
        }

        void Execute(RenderGraphContext& context) override
        {
            auto* color = context.GetTexture(m_Color);
            Check(color != nullptr, "Missing capture color source: " + m_ColorSource);
            auto* normal = m_Normal.id != InvalidResourceId ? context.GetTexture(m_Normal) : color;
            auto* gi = m_GI.id != InvalidResourceId ? context.GetTexture(m_GI) : color;

            m_Set->Reset();
            m_Set->BindTexture(0, color, 0);
            m_Set->BindTexture(1, normal ? normal : color, 1);
            m_Set->BindTexture(2, gi ? gi : color, 2);
            m_Set->BindStorageBuffer(3, m_ColorBuf);
            m_Set->BindStorageBuffer(4, m_NormalBuf);
            m_Set->BindStorageBuffer(5, m_GIBuf);
            m_Set->Apply(0);

            auto& cmd = context.GetCmd();
            cmd.BindPipeline(m_Pipeline);
            cmd.BindDescriptorSet(m_Set, 0);
            cmd.Dispatch((Width + 7) / 8, (Height + 7) / 8);
            cmd.ResourceBarrier(BarrierFlags::HostRead);
        }

        std::vector<glm::vec4> ReadBuffer(const Ref<RHIBuffer>& buf) const
        {
            const auto* mapped = static_cast<const glm::vec4*>(buf->Map());
            Check(mapped != nullptr, "Capture buffer map failed");
            std::vector<glm::vec4> out(mapped, mapped + PixelCount);
            buf->Unmap();
            return out;
        }

        std::vector<glm::vec4> ReadColor() const { return ReadBuffer(m_ColorBuf); }
        std::vector<glm::vec4> ReadNormal() const { return ReadBuffer(m_NormalBuf); }
        std::vector<glm::vec4> ReadGI() const { return ReadBuffer(m_GIBuf); }

    private:
        std::string m_ColorSource;
        Ref<RHIBuffer> m_ColorBuf, m_NormalBuf, m_GIBuf;
        Ref<RHIDescriptorSet> m_Set;
        Ref<RHIPipeline> m_Pipeline;
        RGTextureHandle m_Color, m_Normal, m_GI;
    };

    void Run(RHIContext& context)
    {
        std::filesystem::create_directories("build/cornell-box-tests");
        Engine::AssetDatabase::Sync("Assets");

        SceneCamera camera;
        camera.SetAspect(float(Width), float(Height));
        currentcamera = &camera;

        auto scene = CreateRef<Scene>();
        std::string loadError;
        Check(SceneSerializer::Load(*scene, "Assets/CornellBox/CornellBox.tscene", loadError),
              "Failed to load Assets/CornellBox/CornellBox.tscene: " + loadError);
        camera.SetAspect(float(Width), float(Height));

        size_t entityCount = 0;
        size_t lightCount = 0;
        for (auto [id, tag] : scene->m_Registry.view<Component::Tag>().each())
        {
            ++entityCount;
            if (scene->m_Registry.all_of<Component::Light>(id))
                ++lightCount;
        }
        Check(entityCount == 5, "Expected 5 entities in CornellBox.tscene, got " + std::to_string(entityCount));
        Check(lightCount == 1, "Expected 1 Area Light in CornellBox.tscene, got " + std::to_string(lightCount));

        LoadSceneModels(*scene);

        const glm::mat4 view = camera.GetViewFront();
        const glm::mat4 proj = camera.GetProj();

        auto frame = CreateRef<RGFrameData>();
        frame->IBLEnabled = false;
        frame->IBLIntensity = 0.0f;
        frame->HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
        frame->HardwareScene->Update(*scene);
        Check(SurfelGIPass::HasScene(frame->HardwareScene), "RayQuery hardware scene unavailable for Cornell Box");
        frame->ShadowTLAS = frame->HardwareScene->GetRayTracingScene();

        auto gbuffer = CreateRef<GbufferPass>(scene, frame);
        auto surfel = CreateRef<SurfelGIPass>(frame);
        surfel->SetRayBudget(65536);
        surfel->SetMultiBounce(true);
        surfel->SetRayGuiding(true);
        Check(surfel->Prepare(), "SurfelGIPass failed to prepare");
        auto deferred = CreateRef<DeferredLightPass>(scene, frame);
        auto clustered = CreateRef<ClusteredLocalLightPass>(scene, frame);
        auto forward = CreateRef<ForwardOpaquePass>(scene, frame);
        auto captureDeferred = CreateRef<CapturePass>("ForwardOpaque.SceneColor");

        for (const auto& pass : std::array<Ref<RenderGraphPass>, 5>{ gbuffer, surfel, deferred, clustered, forward })
            pass->SetViewportSize(Width, Height);

        RenderGraph graph;
        auto runDeferred = [&](bool enableGI, int frames)
        {
            graph.Reset();
            frame->SurfelGIActive = enableGI;
            if (enableGI)
                surfel->Reset();
            graph.AddPass(gbuffer);
            if (enableGI)
                graph.AddPass(surfel);
            graph.AddPass(deferred);
            graph.AddPass(clustered);
            graph.AddPass(forward);
            graph.AddPass(captureDeferred);
            graph.Compile();

            for (int f = 0; f < frames; ++f)
            {
                context.BeginFrame();
                Check(context.IsFrameActive(), "Vulkan frame unavailable");
                frame->BeginCameraFrame(view, proj, Width, Height, &camera);
                graph.Execute(context);
                frame->EndCameraFrame();
                context.EndFrame();
            }
            context.WaitIdle();
        };

        // ---- 1. Deferred Direct Lighting Only (Surfel GI OFF) ----
        runDeferred(false, 2);
        const auto directColor = captureDeferred->ReadColor();
        const auto normals = captureDeferred->ReadNormal();
        SavePPM("build/cornell-box-tests/cornell-deferred-direct.ppm", directColor);

        // Probe coordinates (u: left->right, v: bottom->top)
        // Left red wall:        (0.08, 0.50), normal (+1, 0, 0)
        // Right green wall:     (0.92, 0.50), normal (-1, 0, 0)
        // Back wall upper:      (0.50, 0.72), normal (0, 0, +1)
        // Ceiling left:         (0.22, 0.92), normal (0, -1, 0)
        // Ceiling lamp:         (0.50, 0.87), normal (0, -1, 0)
        // Floor front-left:     (0.30, 0.06), normal (0, +1, 0)
        // Short box front face: (0.60, 0.20), in shadow from ceiling light (lit only by GI)
        const glm::vec3 nLeft  = glm::normalize(glm::vec3(SamplePatch(normals, 0.08f, 0.50f, 3)));
        const glm::vec3 nRight = glm::normalize(glm::vec3(SamplePatch(normals, 0.92f, 0.50f, 3)));
        const glm::vec3 nBack  = glm::normalize(glm::vec3(SamplePatch(normals, 0.50f, 0.72f, 3)));
        const glm::vec3 nCeil  = glm::normalize(glm::vec3(SamplePatch(normals, 0.22f, 0.92f, 3)));
        const glm::vec3 nFloor = glm::normalize(glm::vec3(SamplePatch(normals, 0.30f, 0.06f, 3)));

        std::cout << std::fixed << std::setprecision(3);
        std::cout << "GBuffer normals -> Left(" << nLeft.x << ',' << nLeft.y << ',' << nLeft.z
                  << ") Right(" << nRight.x << ',' << nRight.y << ',' << nRight.z
                  << ") Back(" << nBack.x << ',' << nBack.y << ',' << nBack.z
                  << ") Ceil(" << nCeil.x << ',' << nCeil.y << ',' << nCeil.z
                  << ") Floor(" << nFloor.x << ',' << nFloor.y << ',' << nFloor.z << ")" << std::endl;

        Check(nLeft.x > 0.95f,  "Left red wall normal should point +X");
        Check(nRight.x < -0.95f,"Right green wall normal should point -X");
        Check(nBack.z > 0.95f,  "Back white wall normal should point +Z");
        Check(nCeil.y < -0.95f, "Ceiling normal should point -Y");
        Check(nFloor.y > 0.95f, "Floor normal should point +Y");

        const glm::vec3 directLeftWall  = glm::vec3(SamplePatch(directColor, 0.08f, 0.50f));
        const glm::vec3 directRightWall = glm::vec3(SamplePatch(directColor, 0.92f, 0.50f));
        const glm::vec3 directCeiling   = glm::vec3(SamplePatch(directColor, 0.22f, 0.92f));
        const glm::vec3 directLamp      = glm::vec3(SamplePatch(directColor, 0.50f, 0.87f, 4));
        const glm::vec3 directFloorMid  = glm::vec3(SamplePatch(directColor, 0.30f, 0.06f));
        const glm::vec3 directShortFront = glm::vec3(SamplePatch(directColor, 0.60f, 0.20f));

        std::cout << "Direct RGB -> LeftWall(" << directLeftWall.r << ',' << directLeftWall.g << ',' << directLeftWall.b
                  << ") RightWall(" << directRightWall.r << ',' << directRightWall.g << ',' << directRightWall.b
                  << ") Ceiling(" << directCeiling.r << ',' << directCeiling.g << ',' << directCeiling.b
                  << ") Lamp(" << directLamp.r << ',' << directLamp.g << ',' << directLamp.b
                  << ") Floor(" << directFloorMid.r << ',' << directFloorMid.g << ',' << directFloorMid.b
                  << ") ShortFront(" << directShortFront.r << ',' << directShortFront.g << ',' << directShortFront.b << ")" << std::endl;

        Check(directLeftWall.r > directLeftWall.g * 4.0f && directLeftWall.r > 0.05f, "Left wall should be lit red");
        Check(directRightWall.g > directRightWall.r * 2.0f && directRightWall.g > 0.05f, "Right wall should be lit green");
        Check(Luminance(directCeiling) < 0.005f, "Direct-only ceiling away from lamp should be dark");
        Check(Luminance(directLamp) > 1.0f, "Ceiling light panel should be emissive");
        Check(Luminance(directFloorMid) > 0.15f, "Floor should receive direct illumination from ceiling area light");
        Check(Luminance(directShortFront) < 0.005f, "Short box front face facing away from ceiling light should be dark without GI");

        // ---- 2. Deferred + Multi-bounce Surfel GI ----
        runDeferred(true, 96);
        const auto giSceneColor = captureDeferred->ReadColor();
        const auto surfelIrrad = captureDeferred->ReadGI();
        const auto stableStats = surfel->GetDiskStats();
        const float avgRaysPerDisk = stableStats.Live() > 0
            ? float(stableStats.activeRays) / float(stableStats.Live())
            : 0.0f;
        std::cout << "Surfel GI steady state -> LiveDisks=" << stableStats.Live()
                  << " ActiveRays=" << stableStats.activeRays << '/' << stableStats.rayBudget
                  << " (requested=" << stableStats.requestedRays
                  << ", avgRaysPerDisk=" << avgRaysPerDisk << ")" << std::endl;
        Check(stableStats.Live() > 0 && stableStats.activeRays < stableStats.rayBudget / 4,
              "Converged Cornell Box should scale active rays far below the max budget");
        Check(avgRaysPerDisk <= 1.25f,
              "Converged surfels should average at most ~1 ray per disk");
        SavePPM("build/cornell-box-tests/cornell-deferred-gi.ppm", giSceneColor);
        SavePPM("build/cornell-box-tests/cornell-surfel-irradiance.ppm", surfelIrrad);

        const glm::vec3 giCeiling     = glm::vec3(SamplePatch(giSceneColor, 0.22f, 0.92f));
        const glm::vec3 giShortFront  = glm::vec3(SamplePatch(giSceneColor, 0.60f, 0.20f));
        const glm::vec3 giFloorLeft   = glm::vec3(SamplePatch(surfelIrrad, 0.18f, 0.07f, 6));
        const glm::vec3 giFloorRight  = glm::vec3(SamplePatch(surfelIrrad, 0.84f, 0.16f, 6));
        const glm::vec3 giCeilLeft    = glm::vec3(SamplePatch(surfelIrrad, 0.20f, 0.92f, 8));
        const glm::vec3 giCeilRight   = glm::vec3(SamplePatch(surfelIrrad, 0.80f, 0.92f, 8));

        std::cout << "Surfel GI -> CeilingRGB(" << giCeiling.r << ',' << giCeiling.g << ',' << giCeiling.b
                  << ") ShortFrontRGB(" << giShortFront.r << ',' << giShortFront.g << ',' << giShortFront.b
                  << ") FloorLeftIrrad(" << giFloorLeft.r << ',' << giFloorLeft.g << ',' << giFloorLeft.b
                  << ") FloorRightIrrad(" << giFloorRight.r << ',' << giFloorRight.g << ',' << giFloorRight.b
                  << ") CeilLeftIrrad(" << giCeilLeft.r << ',' << giCeilLeft.g << ',' << giCeilLeft.b
                  << ") CeilRightIrrad(" << giCeilRight.r << ',' << giCeilRight.g << ',' << giCeilRight.b << ")" << std::endl;

        Check(Luminance(giCeiling) > Luminance(directCeiling) + 0.04f,
              "Surfel GI should illuminate the ceiling via indirect bounce");
        Check(Luminance(giShortFront) > Luminance(directShortFront) + 0.03f,
              "Surfel GI should illuminate the shadowed front face of the short box");
        Check(giFloorLeft.r > giFloorLeft.g * 1.10f && giFloorLeft.r > giFloorLeft.b * 1.10f,
              "Surfel GI should show red color bleeding on the left floor");
        Check(giFloorRight.g > giFloorRight.r * 1.05f && giFloorRight.g > giFloorRight.b * 1.05f,
              "Surfel GI should show green color bleeding on the right floor");
        Check(giCeilLeft.r > giCeilLeft.g && giCeilRight.g > giCeilRight.r,
              "Surfel GI ceiling corners should show red-left / green-right color bleeding");

        // ---- 3. Hardware Ray-Query Path Tracing Reference ----
        auto& ptSettings = GPUPathTracePass::GetSettings();
        ptSettings.maxBounces = 4;
        ptSettings.samplesPerFrame = 4;
        ptSettings.maxSamples = 256;
        ptSettings.environmentIntensity = 0.0f;
        ptSettings.forceSoftwareBVH = false;
        ptSettings.resetRequested = true;

        auto pathTrace = CreateRef<GPUPathTracePass>(scene, frame);
        pathTrace->SetViewportSize(Width, Height);
        auto capturePT = CreateRef<CapturePass>("PathTrace.SceneColor");

        graph.Reset();
        frame->SurfelGIActive = false;
        graph.AddPass(pathTrace);
        graph.AddPass(capturePT);
        graph.Compile();

        for (int f = 0; f < 16; ++f) // 16 * 4 = 64 spp
        {
            context.BeginFrame();
            Check(context.IsFrameActive(), "Vulkan frame unavailable during PathTrace");
            frame->BeginCameraFrame(view, proj, Width, Height, &camera);
            graph.Execute(context);
            frame->EndCameraFrame();
            context.EndFrame();
        }
        context.WaitIdle();

        const auto ptColor = capturePT->ReadColor();
        SavePPM("build/cornell-box-tests/cornell-pathtrace.ppm", ptColor);

        const glm::vec3 ptCeiling    = glm::vec3(SamplePatch(ptColor, 0.22f, 0.92f, 10));
        const glm::vec3 ptShortFront = glm::vec3(SamplePatch(ptColor, 0.60f, 0.20f, 10));
        const glm::vec3 ptCeilLeft   = glm::vec3(SamplePatch(ptColor, 0.20f, 0.92f, 10));
        const glm::vec3 ptCeilRight  = glm::vec3(SamplePatch(ptColor, 0.80f, 0.92f, 10));
        const glm::vec3 ptFloorMid   = glm::vec3(SamplePatch(ptColor, 0.30f, 0.06f, 10));

        std::cout << "PathTrace (64 spp) -> Ceiling(" << ptCeiling.r << ',' << ptCeiling.g << ',' << ptCeiling.b
                  << ") ShortFront(" << ptShortFront.r << ',' << ptShortFront.g << ',' << ptShortFront.b
                  << ") CeilLeft(" << ptCeilLeft.r << ',' << ptCeilLeft.g << ',' << ptCeilLeft.b
                  << ") CeilRight(" << ptCeilRight.r << ',' << ptCeilRight.g << ',' << ptCeilRight.b
                  << ") Floor(" << ptFloorMid.r << ',' << ptFloorMid.g << ',' << ptFloorMid.b << ")" << std::endl;

        Check(Luminance(ptCeiling) > 0.04f, "PathTrace ceiling should receive indirect bounce");
        Check(Luminance(ptShortFront) > 0.03f, "PathTrace short box front face should receive indirect bounce");
        Check(ptCeilLeft.r > ptCeilLeft.g && ptCeilRight.g > ptCeilRight.r,
              "PathTrace ceiling corners should exhibit red-left / green-right color bleeding");

        std::cout << "ALL CORNELL BOX SCENE TESTS PASSED!" << std::endl;
    }
}

int main() try
{
    Engine::Log::Init();
    std::unique_ptr<Engine::Window> window(Engine::Window::Create({ "Cornell Box Scene Test", 320, 240 }));
    auto context = RHIContext::Create(static_cast<GLFWwindow*>(window->GetWindow()));
    int result = 0;
    try
    {
        Check(RHIRayTracingScene::IsSupported(), "Cornell Box Vulkan test requires Vulkan Ray Query");
        Run(*context);
    }
    catch (const std::exception& error)
    {
        std::cerr << "FAILED: " << error.what() << std::endl;
        result = 1;
    }
    context->WaitIdle();
    currentcamera = nullptr;
    My_map::Clear();
    Engine::MaterialLibrary::Clear();
    TextureLibiary::Clear();
    ShaderLibiray::Clear();
    context->Shutdown();
    RHIContext::Get().reset();
    return result;
}
catch (const std::exception& error)
{
    std::cerr << "FATAL: " << error.what() << std::endl;
    return 1;
}

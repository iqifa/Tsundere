#include "Pipeline/Passes/LightmapApply.h"
#include "Scene/SceneSerializer.h"
#include "GL/glew.h"
#include "GLFW/glfw3.h"
#include <glm/gtc/matrix_transform.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace
{
    void Check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }

    Entity Triangle(Scene& scene, uint64_t uid, float extent, float z, bool downward,
        uint32_t extraDegenerateTriangles = 0)
    {
        auto entity = scene.CreateEntityWithUID(UID(uid), "Lightmap fixture");
        auto& renderer = entity.AddComponent<Component::MeshRender>();
        renderer.ModelPath = std::filesystem::absolute("build/lightmap-tests/" + std::to_string(uid) + ".obj").string();
        std::ofstream(renderer.ModelPath) << "# in-memory test model";
        auto model = CreateRef<Model>();
        auto& mesh = model->meshes.emplace_back();
        mesh.vertices = {Vertex({-extent,-extent,z}), Vertex({extent,-extent,z}), Vertex({0,extent,z})};
        for (auto& vertex : mesh.vertices) vertex.Normal = {0,0,downward ? -1.0f : 1.0f};
        mesh.indices = downward ? std::vector<uint32_t>{0,2,1} : std::vector<uint32_t>{0,1,2};
        mesh.indices.resize(mesh.indices.size() + 3 * extraDegenerateTriangles, 0);
        mesh.setupMesh();
        My_map::m_ModleMap[renderer.ModelPath] = model;
        entity.GetComponent<Component::Tag>().Static = true;
        return entity;
    }

    void TestBakeAboveOldBudget()
    {
        Scene scene;
        constexpr uint32_t cell = 16;
        constexpr uint32_t trianglesPerSide = 128;
        constexpr uint64_t expectedTexels = 2048ull * 2048 + cell * cell;
        // The first atlas fills the former budget exactly. The second adds one cell.
        // Zero-area triangles still reserve atlas cells but skip hemisphere sampling.
        Triangle(scene, 20, 0, 0, false, trianglesPerSide * trianglesPerSide - 1);
        Triangle(scene, 21, 0, 0, false);

        // Explicit custom limit below expectedTexels must reject the bake.
        bool rejectedByCustomLimit = false;
        try { Lightmap::StartBake(scene, 1, cell, expectedTexels - 1).get(); }
        catch (const std::runtime_error&) { rejectedByCustomLimit = true; }
        Check(rejectedByCustomLimit, "explicit custom texel limit must block bake when exceeded");

        // Default (0 = unlimited) must allow baking above the old 4M budget,
        // and BakeProgress must track atlases, triangles, and completion state.
        auto progress = std::make_shared<Lightmap::BakeProgress>();
        scene.lightmap = Lightmap::StartBake(scene, 1, cell, 0, progress).get();
        Check(progress->GetStage() == Lightmap::BakeStage::Finished &&
            progress->completedAtlases.load() == 2 && progress->totalAtlases.load() == 2 &&
            progress->completedTriangles.load() == trianglesPerSide * trianglesPerSide + 1 &&
            progress->totalTriangles.load() == trianglesPerSide * trianglesPerSide + 1 &&
            progress->Fraction() == 1.0f, "bake progress must reach 100% on completion");

        // Pre-cancelled progress must abort cleanly.
        auto cancelProgress = std::make_shared<Lightmap::BakeProgress>();
        auto cancelFuture = Lightmap::StartBake(scene, 1, cell, 0, cancelProgress);
        cancelProgress->RequestCancel();
        try { (void)cancelFuture.get(); }
        catch (const std::runtime_error&) { Check(cancelProgress->GetStage() == Lightmap::BakeStage::Cancelled, "cancelled stage"); }

        const auto stats = Lightmap::ComputeMemoryStats(scene.lightmap.get());
        Check(stats.atlasCount == 2 && stats.totalTexels == expectedTexels &&
            stats.cpuBytes == expectedTexels * 4 &&
            stats.diskBytes == 16 + 2 * 104 + expectedTexels * 4 &&
            stats.maxAtlasSide == 2048, "bake must allocate both atlases above 4M texels");

        const std::string path = "build/lightmap-tests/above-old-budget.tscene";
        const std::string sidecar = Lightmap::DefaultSidecarPath(path);
        std::string error;
        if (!SceneSerializer::Save(scene, path, error))
            throw std::runtime_error(error);
        Check(std::filesystem::exists(sidecar), "binary .tlightmap sidecar must be created on scene save");
        Check(Lightmap::UpdateAppliedFlagInFile(sidecar, true), "update applied flag in .tlightmap");
        Scene restored;
        if (!SceneSerializer::Load(restored, path, error))
            throw std::runtime_error(error);
        Check(restored.lightmap && restored.lightmap->applied && restored.lightmap->atlases.size() == 2, "large scene atlas count and applied flag");
        for (const auto& [key, atlas] : scene.lightmap->atlases)
        {
            const auto& loaded = restored.lightmap->atlases.at(key);
            Check(loaded.triangles == atlas.triangles && loaded.cell == cell && loaded.rgba == atlas.rgba,
                "large scene atlas metadata and pixels must round-trip");
        }
        std::filesystem::remove(path);
        std::filesystem::remove(sidecar);
    }

    void Run()
    {
        Scene scene;
        auto receiver = Triangle(scene, 10, 1, 0, false);
        auto emitter = Triangle(scene, 11, 100, 1, true);
        auto shader = RHIShader::Create("res/shaders/MaterialTest.shader");
        Check(bool(shader), "receiver shader");
        auto white = CreateRef<Engine::Material>("White", shader);
        white->SetVec4("u_BaseColor", {1,1,1,1});
        receiver.GetComponent<Component::MeshRender>().materials = {white};
        auto red = CreateRef<Engine::Material>("Emitter", shader);
        red->SetVec3("u_EmissiveColor", {2,0,0});
        red->SetFloat("u_EmissiveStrength", 1);
        emitter.GetComponent<Component::MeshRender>().materials = {red};

        scene.lightmap = Lightmap::StartBake(scene, 16).get();
        const auto& atlas = scene.lightmap->atlases.at({10,0});
        Check(!scene.lightmap->applied && atlas.triangles == 1 && std::abs(atlas.range-2) < 0.001f, "bake staging");
        for (size_t i = 0; i < atlas.rgba.size(); i += 4)
            Check(atlas.rgba[i] == 255 && atlas.rgba[i+1] == 0 && atlas.rgba[i+2] == 0, "uniform red irradiance and gutters");
        scene.lightmap->applied = true;
        std::string error;
        const std::string path = "build/lightmap-tests/baked.tscene";
        Check(SceneSerializer::Save(scene, path, error), error.c_str());
        Scene restored;
        Check(SceneSerializer::Load(restored, path, error), error.c_str());
        Check(restored.lightmap && restored.lightmap->applied &&
            restored.lightmap->atlases.at({10,0}).rgba == atlas.rgba, "scene round trip");

        auto blocker = Triangle(scene, 12, 100, 0.5f, true);
        auto blocked = Lightmap::StartBake(scene, 16).get();
        const auto& dark = blocked->atlases.at({10,0});
        Check(dark.rgba[0] == 0, "opaque blocker must hide emitter");
        blocker.GetComponent<Component::Tag>().Static = false;
        Check(Lightmap::StartBake(scene, 16).get()->atlases.size() == 2, "dynamic mesh excluded");
        scene.DestoryEntity(blocker);
        red->SetFloat("u_EmissiveStrength", 0);
        auto lamp = scene.CreateEntity("Directional");
        auto& light = lamp.AddComponent<Component::Light>();
        light.Color = {0, 1, 0};
        light.Intensity = 4;
        lamp.GetComponent<Component::Transform>().Rotation = Component::LightRotationFromDirection({0,0,1});
        auto bounced = Lightmap::StartBake(scene, 32).get();
        const auto& green = bounced->atlases.at({10,0});
        Check(green.rgba[1] > 0 && green.rgba[0] == 0, "directional light bounced off static geometry");
        emitter.GetComponent<Component::Tag>().Static = false;
        lamp.GetComponent<Component::Transform>().Rotation = Component::LightRotationFromDirection({0,0,-1});
        auto noBounce = Lightmap::StartBake(scene, 32).get();
        const auto& unlit = noBounce->atlases.at({10,0});
        Check(unlit.rgba[1] == 0, "direct lighting must not be baked a second time");
        emitter.GetComponent<Component::Tag>().Static = true;

        std::stringstream truncated("Lightmap: 1 1 Atlas: 10 0 1 123 2 1 0 0 0 0 1 0 0 0 0 1 0 0 0 0 1 ff");
        bool rejected = false;
        try { Lightmap::Read(truncated); } catch (const std::runtime_error&) { rejected = true; }
        Check(rejected, "truncated atlas rejected");

        // Verify custom cell resolution, memory estimation, and serialization round-trip.
        const auto est8 = Lightmap::EstimateBakeMemory(scene, 8);
        Check(est8.atlasCount == 2 && est8.totalTexels == 128 && est8.cpuBytes == 512, "estimate bake memory for cell 8");
        auto highRes = Lightmap::StartBake(scene, 8, 8).get();
        const auto& hiAtlas = highRes->atlases.at({10, 0});
        Check(hiAtlas.cell == 8 && hiAtlas.rgba.size() == 8 * 8 * 4, "custom cell resolution bake");
        const auto hiStats = Lightmap::ComputeMemoryStats(highRes.get());
        Check(hiStats.atlasCount == 2 && hiStats.totalTexels == 128 && hiStats.cpuBytes == 512, "compute memory stats for cell 8");
        std::stringstream ssHigh;
        Lightmap::Write(ssHigh, highRes.get());
        auto restoredHigh = Lightmap::Read(ssHigh);
        Check(restoredHigh && restoredHigh->atlases.at({10, 0}).cell == 8 &&
            restoredHigh->atlases.at({10, 0}).rgba == hiAtlas.rgba, "custom cell resolution round trip");

        GLuint fbo{}, attachments[4]{}, depth{};
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glGenTextures(4, attachments);
        for (int i = 0; i < 4; ++i)
        {
            glBindTexture(GL_TEXTURE_2D, attachments[i]);
            glTexStorage2D(GL_TEXTURE_2D, 1, i == 1 ? GL_RG16F : GL_RGBA16F, 16, 16);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0+i, GL_TEXTURE_2D, attachments[i], 0);
        }
        glGenRenderbuffers(1, &depth);
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH32F_STENCIL8, 16, 16);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
        const GLenum outputs[]{GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1,
            GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3};
        Check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "lightmap framebuffer");
        glViewport(0,0,16,16);
        const uint8_t whitePixel[]{255,255,255,255};
        auto fallback = RHITexture2D::Create({1,1,Format::RGBA8_UNORM,FilterMode::Linear,FilterMode::Linear,
            WrapMode::ClampToEdge,WrapMode::ClampToEdge,false,whitePixel});
        LightmapApply apply;
        const auto vp = glm::orthoRH_ZO(-1.f, 1.f, -1.f, 1.f, 1.f, -1.f);
        auto draw = [&](float z, float expectedRed, bool denoise = false) {
            RenderingSignature signature;
            signature.colorFormats = {Format::RGBA16F, Format::RG16F};
            signature.depthFormat = Format::D32_SFLOAT_S8_UINT;
            if (denoise)
                signature.colorFormats.resize(4, Format::RGBA16F);
            glDrawBuffers(static_cast<GLsizei>(signature.colorFormats.size()), outputs);
            apply.SetRenderingSignature(signature);
            glDepthMask(GL_TRUE);
            glClearBufferfi(GL_DEPTH_STENCIL, 0, z, 0);
            const float base[]{0.25f,0.25f,0.25f,1.0f}, velocity[]{0.5f,0.25f,0,0};
            const float shadowInputs[2][4]{{0.5f,0.25f,0.125f,1.0f}, {0.125f,0.0625f,0.0f,0.5f}};
            glClearBufferfv(GL_COLOR,0,base);
            glClearBufferfv(GL_COLOR,1,velocity);
            if (denoise)
            {
                glClearBufferfv(GL_COLOR, 2, shadowInputs[0]);
                glClearBufferfv(GL_COLOR, 3, shadowInputs[1]);
            }
            apply.Draw(scene,*RHIContext::Get()->GetCommandBuffer(),vp,fallback,true);
            float pixel[4]{};
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            glReadPixels(8,8,1,1,GL_RGBA,GL_FLOAT,pixel);
            Check(std::abs(pixel[0]-expectedRed) < 0.01f && pixel[1] == 0.25f && pixel[3] == 1.0f, "applied HDR radiance/coverage");
            glReadBuffer(GL_COLOR_ATTACHMENT1);
            glReadPixels(8,8,1,1,GL_RG,GL_FLOAT,pixel);
            Check(pixel[0] == 0.5f && pixel[1] == 0.25f, "preserve velocity");
            if (denoise)
            {
                for (int i = 0; i < 2; ++i)
                {
                    glReadBuffer(outputs[i + 2]);
                    glReadPixels(8,8,1,1,GL_RGBA,GL_FLOAT,pixel);
                    Check(std::equal(pixel, pixel + 4, shadowInputs[i]), "preserve shadow denoiser inputs");
                }
            }
        };
        draw(0.5f, 2.25f);
        draw(0.5f, 2.25f, true);
        draw(0.5f, 2.25f);
        draw(0.75f, 0.25f);
        scene.lightmap->applied = false;
        draw(0.5f, 0.25f);
        scene.lightmap->applied = true;
        receiver.GetComponent<Component::Transform>().Position.x = 0.1f;
        draw(0.5f, 0.25f);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(4, attachments);
        glDeleteRenderbuffers(1, &depth);
        TestBakeAboveOldBudget();
        My_map::Clear();
    }
}

int main()
{
    try
    {
        Engine::Log::Init();
        std::filesystem::create_directories("build/lightmap-tests");
        Check(glfwInit(), "GLFW initialization");
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        GLFWwindow* window = glfwCreateWindow(32,32,"Lightmap tests",nullptr,nullptr);
        Check(window != nullptr, "hidden GL context");
        glfwMakeContextCurrent(window);
        RHIContext::Create(window);
        Run();
        RHIContext::Get()->Shutdown();
        RHIContext::Get().reset();
        glfwDestroyWindow(window);
        glfwTerminate();
        std::cout << "Lightmap bake, serialization and OpenGL apply checks passed.\n";
        return 0;
    }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}

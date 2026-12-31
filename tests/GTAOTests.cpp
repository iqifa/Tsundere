#include <GL/glew.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include "Platform/ShaderCompiler.h"
#include "Debug/Debug.h"
#include <spdlog/sinks/stdout_color_sinks.h>

namespace Engine {
Ref<spdlog::logger> Log::s_CoreLogger;
Ref<spdlog::logger> Log::s_ClientLogger;
void Log::Init() { s_CoreLogger = spdlog::stderr_color_mt("gtao-test"); }
void Log::CopyClientConsole(std::vector<ConsoleLine>&) {}
void Log::ClearClientConsole() {}
unsigned char* LoadImageSTB(const char*, int*, int*, int*, int, bool) { return nullptr; }
}

Ref<RHIShader> RHIShader::Create(const std::string&) { return {}; }
Ref<RHIShader> RHIShader::Create(const std::string&, const std::string&) { return {}; }
std::shared_mutex ShaderLibiray::s_Mutex;
std::unordered_map<std::string, Ref<RHIShader>> ShaderLibiray::m_Shaders;

static void Require(bool cond, const std::string& msg)
{
    if (!cond)
        throw std::runtime_error(msg);
}

static GLuint BuildProgram(const char* path)
{
    auto compiled = CompileShaderFile(path, ShaderTarget::OpenGL);
    Require(compiled.Success, std::string("Failed to compile OpenGL shader: ") + path);
    GLuint program = glCreateProgram();
    for (auto& [stage, source] : compiled.Glsl)
    {
        GLenum glStage = stage == ShaderStage::Vertex ? GL_VERTEX_SHADER
                       : stage == ShaderStage::Compute ? GL_COMPUTE_SHADER
                       : GL_FRAGMENT_SHADER;
        GLuint shader = glCreateShader(glStage);
        const char* src = source.c_str();
        glShaderSource(shader, 1, &src, nullptr);
        glCompileShader(shader);
        GLint ok = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[8192];
            glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
            throw std::runtime_error(std::string("GL compile error in ") + path + ": " + log);
        }
        glAttachShader(program, shader);
        glDeleteShader(shader);
    }
    glLinkProgram(program);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok)
    {
        char log[8192];
        glGetProgramInfoLog(program, sizeof(log), nullptr, log);
        throw std::runtime_error(std::string("GL link error in ") + path + ": " + log);
    }
    return program;
}

struct GTAOUBOData
{
    glm::mat4 Projection;
    glm::mat4 InvProjection;
    glm::mat4 View;
    glm::vec4 ViewportSize;
    glm::vec4 Params0;
    glm::vec4 Params1;
    glm::ivec4 Config;
};

struct AOBlurUBOData
{
    glm::mat4 InvProjection;
    glm::vec4 ViewportSize;
    glm::ivec4 BlurConfig;
    glm::vec4 BlurWeights;
};

static float ViewZToGLDeviceDepth(float viewZ, const glm::mat4& proj)
{
    glm::vec4 clip = proj * glm::vec4(0.0f, 0.0f, viewZ, 1.0f);
    return clip.z / clip.w;
}

static GLuint CreateTexture(GLenum internalFormat, int w, int h, GLenum format, const float* data)
{
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, internalFormat, w, h, 0, format, GL_FLOAT, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return tex;
}

static std::vector<float> RunGTAO(
    GLuint gtaoProgram,
    GLuint ubo,
    GLuint normalTex,
    GLuint depthTex,
    GLuint outAOTex,
    int W,
    int H,
    const GTAOUBOData& uboData)
{
    glBindBuffer(GL_UNIFORM_BUFFER, ubo);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(GTAOUBOData), &uboData);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);

    glUseProgram(gtaoProgram);
    glBindImageTexture(5, outAOTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R16F);
    glActiveTexture(GL_TEXTURE10);
    glBindTexture(GL_TEXTURE_2D, normalTex);
    glActiveTexture(GL_TEXTURE13);
    glBindTexture(GL_TEXTURE_2D, depthTex);

    glDispatchCompute((W + 7) / 8, (H + 7) / 8, 1);
    glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);

    std::vector<float> result(W * H, 0.0f);
    glBindTexture(GL_TEXTURE_2D, outAOTex);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RED, GL_FLOAT, result.data());
    return result;
}

int main()
{
    try
    {
        Engine::Log::Init();

        // 1. Verify compilation for BOTH Vulkan and OpenGL targets
        for (auto target : { ShaderTarget::Vulkan, ShaderTarget::OpenGL })
        {
            for (const char* path : {
                "res/shaders/GTAO.shader",
                "res/shaders/SSAO.shader",
                "res/shaders/AOBilateralBlur.shader",
                "res/shaders/DeferredLight.shader",
                "res/shaders/DeferredDirectionalComplex.shader",
                "res/shaders/DeferredTileLightSimple.shader",
                "res/shaders/DeferredTileLightComplex.shader" })
            {
                auto res = CompileShaderFile(path, target);
                Require(res.Success, std::string("Shader compile failed (") +
                    (target == ShaderTarget::Vulkan ? "Vulkan" : "OpenGL") + "): " + path);
            }
        }
        std::cout << "[PASS] Vulkan & OpenGL shader compilation succeeded.\n";

        // 2. Initialize hidden OpenGL 4.5 compute context
        Require(glfwInit() == GLFW_TRUE, "GLFW init failed");
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        GLFWwindow* window = glfwCreateWindow(128, 128, "GTAO Tests", nullptr, nullptr);
        Require(window != nullptr, "Failed to create OpenGL 4.5 context");
        glfwMakeContextCurrent(window);
        glewExperimental = GL_TRUE;
        Require(glewInit() == GLEW_OK, "GLEW init failed");
        glGetError();
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);

        GLuint gtaoProg = BuildProgram("res/shaders/GTAO.shader");
        GLuint blurProg = BuildProgram("res/shaders/AOBilateralBlur.shader");

        const int W = 128, H = 128;
        const glm::mat4 proj = glm::perspectiveRH_ZO(glm::radians(60.0f), 1.0f, 100.0f, 0.1f);
        const glm::mat4 invProj = glm::inverse(proj);
        const glm::mat4 view = glm::mat4(1.0f);

        GLuint ubo = 0;
        glGenBuffers(1, &ubo);
        glBindBuffer(GL_UNIFORM_BUFFER, ubo);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(GTAOUBOData), nullptr, GL_DYNAMIC_DRAW);

        GLuint blurUbo = 0;
        glGenBuffers(1, &blurUbo);
        glBindBuffer(GL_UNIFORM_BUFFER, blurUbo);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(AOBlurUBOData), nullptr, GL_DYNAMIC_DRAW);

        GLuint outAOTex = CreateTexture(GL_R16F, W, H, GL_RED, nullptr);
        GLuint blurTempTex = CreateTexture(GL_R16F, W, H, GL_RED, nullptr);
        GLuint blurredAOTex = CreateTexture(GL_R16F, W, H, GL_RED, nullptr);

        GTAOUBOData baseUBO{};
        baseUBO.Projection = proj;
        baseUBO.InvProjection = invProj;
        baseUBO.View = view;
        baseUBO.ViewportSize = glm::vec4(float(W), float(H), 1.0f / float(W), 1.0f / float(H));
        baseUBO.Params0 = glm::vec4(0.75f, 0.002f, 1.0f, 1.0f); // radius, bias, intensity, power=1 for analytical check
        baseUBO.Params1 = glm::vec4(0.4f, 2.0f, 0.0f, 128.0f);
        baseUBO.Config = glm::ivec4(4, 8, 0, 0);

        auto idx = [&](int x, int y) { return y * W + x; };

        // Test A: Flat camera-facing plane -> AO must be ~1.0 everywhere in center
        {
            std::vector<float> depth(W * H, ViewZToGLDeviceDepth(-4.0f, proj));
            std::vector<float> normals(W * H * 4, 0.0f);
            for (int i = 0; i < W * H; ++i) { normals[i * 4 + 2] = 1.0f; normals[i * 4 + 3] = 0.0f; }

            GLuint depthTex = CreateTexture(GL_R32F, W, H, GL_RED, depth.data());
            GLuint normalTex = CreateTexture(GL_RGBA16F, W, H, GL_RGBA, normals.data());

            auto ao = RunGTAO(gtaoProg, ubo, normalTex, depthTex, outAOTex, W, H, baseUBO);
            float centerAO = ao[idx(W / 2, H / 2)];
            std::cout << "[INFO] Flat plane center AO = " << centerAO << "\n";
            Require(std::isfinite(centerAO) && centerAO > 0.99f, "Flat plane should have AO ~ 1.0");

            glDeleteTextures(1, &depthTex);
            glDeleteTextures(1, &normalTex);
        }

        // Test B: Tilted grazing plane (60 deg around Y) -> AO must be ~1.0 even with 1 slice!
        {
            const float angle = glm::radians(60.0f);
            const glm::vec3 n = glm::normalize(glm::vec3(std::sin(angle), 0.0f, std::cos(angle)));
            // Plane passing through (0, 0, -4.0) with normal n: dot(n, P - (0,0,-4)) = 0
            std::vector<float> depth(W * H, 0.0f);
            std::vector<float> normals(W * H * 4, 0.0f);
            for (int y = 0; y < H; ++y)
            {
                for (int x = 0; x < W; ++x)
                {
                    glm::vec2 uv((x + 0.5f) / W, (y + 0.5f) / H);
                    glm::vec4 rayClip(uv * 2.0f - 1.0f, 1.0f, 1.0f);
                    glm::vec4 rayView = invProj * rayClip;
                    glm::vec3 rd = glm::normalize(glm::vec3(rayView) / rayView.w);
                    float denom = glm::dot(n, rd);
                    float t = glm::dot(n, glm::vec3(0.0f, 0.0f, -4.0f)) / denom;
                    glm::vec3 p = rd * t;
                    depth[idx(x, y)] = std::max(0.f, ViewZToGLDeviceDepth(p.z, proj));
                    normals[idx(x, y) * 4 + 0] = n.x;
                    normals[idx(x, y) * 4 + 1] = n.y;
                    normals[idx(x, y) * 4 + 2] = n.z;
                }
            }

            GLuint depthTex = CreateTexture(GL_R32F, W, H, GL_RED, depth.data());
            GLuint normalTex = CreateTexture(GL_RGBA16F, W, H, GL_RGBA, normals.data());

            GTAOUBOData oneSliceUBO = baseUBO;
            oneSliceUBO.Config.x = 1; // Stress test grazing angle with a SINGLE slice!
            auto ao = RunGTAO(gtaoProg, ubo, normalTex, depthTex, outAOTex, W, H, oneSliceUBO);
            float minCenter = 1.0f;
            for (int y = 48; y < 80; ++y)
                for (int x = 48; x < 80; ++x)
                    minCenter = std::min(minCenter, ao[idx(x, y)]);
            std::cout << "[INFO] Grazing 60 deg plane (1 slice) min center AO = " << minCenter << "\n";
            Require(minCenter > 0.98f, "Tilted grazing plane should have AO ~ 1.0 without grazing bias");

            glDeleteTextures(1, &depthTex);
            glDeleteTextures(1, &normalTex);
        }

        // Test C: Concave 90-deg step wall -> analytical ~0.5 visibility at crease, 1.0 away from wall
        {
            std::vector<float> depth(W * H, ViewZToGLDeviceDepth(-4.0f, proj));
            std::vector<float> normals(W * H * 4, 0.0f);
            for (int y = 0; y < H; ++y)
            {
                for (int x = 0; x < W; ++x)
                {
                    normals[idx(x, y) * 4 + 2] = 1.0f;
                    // Right half (x >= 64) rises forward by 0.30m (within falloffStart=0.4m for radius=1.0m)
                    if (x >= 64)
                        depth[idx(x, y)] = ViewZToGLDeviceDepth(-3.70f, proj);
                }
            }

            GLuint depthTex = CreateTexture(GL_R32F, W, H, GL_RED, depth.data());
            GLuint normalTex = CreateTexture(GL_RGBA16F, W, H, GL_RGBA, normals.data());

            GTAOUBOData cornerUBO = baseUBO;
            cornerUBO.Params0.x = 1.0f; // radius = 1.0m so dz=0.30m is at full weight (falloff = 1.0)
            auto ao = RunGTAO(gtaoProg, ubo, normalTex, depthTex, outAOTex, W, H, cornerUBO);
            float nearWallAO = ao[idx(63, 64)];
            float farFromWallAO = ao[idx(16, 64)];
            float topWallAO = ao[idx(80, 64)];
            std::cout << "[INFO] Step wall: crease AO = " << nearWallAO
                      << ", far floor AO = " << farFromWallAO
                      << ", raised top AO = " << topWallAO << "\n";
            Require(nearWallAO > 0.42f && nearWallAO < 0.62f, "Crease next to 90-deg wall should match analytical ~0.50 visibility");
            Require(farFromWallAO > 0.95f, "Floor far from wall must be unoccluded");
            Require(topWallAO > 0.95f, "Raised wall top must be unoccluded");

            // Also run separable bilateral blur and confirm edge preservation across the step discontinuity!
            glUseProgram(blurProg);
            AOBlurUBOData blurH{};
            blurH.InvProjection = invProj;
            blurH.ViewportSize = baseUBO.ViewportSize;
            blurH.BlurConfig = glm::ivec4(1, 0, 3, 0);
            blurH.BlurWeights = glm::vec4(60.0f, 8.0f, 0.0f, 0.0f);
            glBindBuffer(GL_UNIFORM_BUFFER, blurUbo);
            glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(AOBlurUBOData), &blurH);
            glBindBufferBase(GL_UNIFORM_BUFFER, 0, blurUbo);
            glBindImageTexture(4, outAOTex, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R16F);
            glBindImageTexture(5, blurTempTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R16F);
            glActiveTexture(GL_TEXTURE10);
            glBindTexture(GL_TEXTURE_2D, normalTex);
            glActiveTexture(GL_TEXTURE13);
            glBindTexture(GL_TEXTURE_2D, depthTex);
            glDispatchCompute((W + 7) / 8, (H + 7) / 8, 1);
            glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);

            AOBlurUBOData blurV = blurH;
            blurV.BlurConfig = glm::ivec4(0, 1, 3, 0);
            glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(AOBlurUBOData), &blurV);
            glBindImageTexture(4, blurTempTex, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R16F);
            glBindImageTexture(5, blurredAOTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R16F);
            glDispatchCompute((W + 7) / 8, (H + 7) / 8, 1);
            glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);

            std::vector<float> blurred(W * H, 0.0f);
            glBindTexture(GL_TEXTURE_2D, blurredAOTex);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RED, GL_FLOAT, blurred.data());
            float blurredTopEdge = blurred[idx(64, 64)];
            float blurredFloorEdge = blurred[idx(63, 64)];
            std::cout << "[INFO] Bilateral blur across step: floor edge AO = " << blurredFloorEdge
                      << ", raised edge AO = " << blurredTopEdge << "\n";
            Require(blurredTopEdge > 0.92f && blurredFloorEdge < 0.70f,
                "Bilateral blur must preserve sharp depth discontinuity without halo bleed");

            glDeleteTextures(1, &depthTex);
            glDeleteTextures(1, &normalTex);
        }

        // Test D: Deep recessed pit (surrounded 360 deg by walls within radius) -> strong occlusion (< 0.25)
        {
            std::vector<float> depth(W * H, ViewZToGLDeviceDepth(-3.70f, proj));
            std::vector<float> normals(W * H * 4, 0.0f);
            for (int y = 0; y < H; ++y)
            {
                for (int x = 0; x < W; ++x)
                {
                    normals[idx(x, y) * 4 + 2] = 1.0f;
                    int dx = x - W / 2;
                    int dy = y - H / 2;
                    if (dx * dx + dy * dy <= 2 * 2)
                        depth[idx(x, y)] = ViewZToGLDeviceDepth(-4.0f, proj);
                }
            }

            GLuint depthTex = CreateTexture(GL_R32F, W, H, GL_RED, depth.data());
            GLuint normalTex = CreateTexture(GL_RGBA16F, W, H, GL_RGBA, normals.data());

            GTAOUBOData pitUBO = baseUBO;
            pitUBO.Params0.x = 1.0f;
            auto ao = RunGTAO(gtaoProg, ubo, normalTex, depthTex, outAOTex, W, H, pitUBO);
            float pitCenterAO = ao[idx(W / 2, H / 2)];
            std::cout << "[INFO] Recessed pit center AO = " << pitCenterAO << "\n";
            Require(pitCenterAO < 0.25f, "Deep recessed pit should be strongly occluded");

            glDeleteTextures(1, &depthTex);
            glDeleteTextures(1, &normalTex);
        }

        // Test E: Far foreground occluder beyond radius -> NO dark halo on distant background wall
        {
            std::vector<float> depth(W * H, ViewZToGLDeviceDepth(-10.0f, proj));
            std::vector<float> normals(W * H * 4, 0.0f);
            for (int y = 0; y < H; ++y)
            {
                for (int x = 0; x < W; ++x)
                {
                    normals[idx(x, y) * 4 + 2] = 1.0f;
                    if (x >= 64)
                        depth[idx(x, y)] = ViewZToGLDeviceDepth(-2.0f, proj); // 8m in front (>> radius 0.75m)
                }
            }

            GLuint depthTex = CreateTexture(GL_R32F, W, H, GL_RED, depth.data());
            GLuint normalTex = CreateTexture(GL_RGBA16F, W, H, GL_RGBA, normals.data());

            auto ao = RunGTAO(gtaoProg, ubo, normalTex, depthTex, outAOTex, W, H, baseUBO);
            float bgNearFgAO = ao[idx(62, 64)];
            std::cout << "[INFO] Distant foreground silhouette background AO = " << bgNearFgAO << "\n";
            Require(bgNearFgAO > 0.98f, "Distant foreground object must not cast dark halo onto background");

            glDeleteTextures(1, &depthTex);
            glDeleteTextures(1, &normalTex);
        }

        glDeleteTextures(1, &outAOTex);
        glDeleteTextures(1, &blurTempTex);
        glDeleteTextures(1, &blurredAOTex);
        glDeleteBuffers(1, &ubo);
        glDeleteBuffers(1, &blurUbo);
        glDeleteProgram(gtaoProg);
        glDeleteProgram(blurProg);
        glfwDestroyWindow(window);
        glfwTerminate();

        std::cout << "[ALL PASS] GTAO GPU verification tests passed!\n";
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
}

#include <GL/glew.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include "Platform/ShaderCompiler.h"
#include "Debug/Debug.h"
#include <glm/gtc/matrix_transform.hpp>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <vector>

// The shader compiler is linked directly, as in the other offscreen rendering tests.
namespace Engine {
Ref<spdlog::logger> Log::s_CoreLogger;
Ref<spdlog::logger> Log::s_ClientLogger;
void Log::Init() { s_CoreLogger = spdlog::stderr_color_mt("cluster-test"); }
void Log::CopyClientConsole(std::vector<ConsoleLine>&) {}
void Log::ClearClientConsole() {}
unsigned char* LoadImageSTB(const char*, int*, int*, int, bool) { return nullptr; }
}
Ref<RHIShader> RHIShader::Create(const std::string&) { return {}; }
Ref<RHIShader> RHIShader::Create(const std::string&, const std::string&) { return {}; }
std::shared_mutex ShaderLibiray::s_Mutex;
std::unordered_map<std::string, Ref<RHIShader>> ShaderLibiray::m_Shaders;

void Require(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

GLuint Program(const char* file)
{
    Require(CompileShaderFile(file, ShaderTarget::Vulkan).Success, file);
    auto gl = CompileShaderFile(file, ShaderTarget::OpenGL);
    Require(gl.Success, file);
    const char* source = gl.Glsl.at(ShaderStage::Compute).c_str();
    GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[8192];
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        throw std::runtime_error(log);
    }
    GLuint program = glCreateProgram();
    glAttachShader(program, shader);
    glLinkProgram(program);
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    Require(ok, "GL program link");
    glDeleteShader(shader);
    return program;
}

constexpr uint32_t Width = 131, Height = 93, Tile = 32, Slices = 8, Capacity = 32;
constexpr uint32_t Columns = (Width + Tile - 1) / Tile, Rows = (Height + Tile - 1) / Tile;
using Pixels = std::vector<glm::vec4>;
struct Light { glm::vec4 direction, color, position, params; };
struct Frame {
    glm::mat4 view, projection, inverseVP;
    glm::vec4 eye;
    glm::uvec4 grid, scene;
    glm::vec4 depths;
};

GLuint Texture(int unit, GLenum format, const Pixels& values)
{
    GLuint tex;
    glGenTextures(1, &tex);
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, format, Width, Height);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, Width, Height, GL_RGBA, GL_FLOAT, values.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return tex;
}

void Buffer(GLuint buffer, GLenum target, GLuint binding, size_t bytes, const void* data)
{
    glBindBuffer(target, buffer);
    glBufferData(target, bytes, data, GL_DYNAMIC_DRAW);
    glBindBufferBase(target, binding, buffer);
}

int main() try {
    Engine::Log::Init();
    Require(glfwInit() != 0, "GLFW init");
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
    auto window = glfwCreateWindow(32, 32, "cluster test", nullptr, nullptr);
    Require(window != nullptr, "OpenGL 4.5 context");
    glfwMakeContextCurrent(window);
    glewExperimental = GL_TRUE;
    Require(glewInit() == GLEW_OK, "GLEW init");
    glGetError();
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    GLuint cull = Program("res/shaders/ClusterLightCulling.shader");
    GLuint shade = Program("res/shaders/ClusterLocalLight.shader");

    Frame frame{};
    frame.eye = { 5, -2, 3, 1 };
    frame.view = glm::lookAt(glm::vec3(frame.eye), glm::vec3(0), glm::vec3(0,1,0));
    frame.projection = glm::perspectiveRH_ZO(glm::radians(70.0f), float(Width)/Height, 64.0f, 0.25f);
    frame.projection[2][0] += 0.6f / Width;
    frame.projection[2][1] -= 0.4f / Height;
    frame.inverseVP = glm::inverse(frame.projection * frame.view);
    frame.grid = {Columns, Rows, Slices, Tile};
    frame.depths = {0.25f, 64.0f, std::log(256.0f), 0};
    const glm::mat4 invView = glm::inverse(frame.view);
    const glm::vec3 towardEye(invView[2]);
    const glm::vec4 base(0.125f, 0.25f, 0.5f, 0.75f);
    Pixels depth(Width*Height), normal(Width*Height), baseImage(Width*Height, base);
    for (uint32_t y=0; y<Height; ++y) for (uint32_t x=0; x<Width; ++x) {
        const auto p = y*Width+x;
        float viewDepth = x < Width/2 ? 2.0f : 9.0f;
        auto clip = frame.projection * glm::vec4(0,0,-viewDepth,1);
        depth[p] = glm::vec4(y==0 ? 0.0f : clip.z/clip.w);
        normal[p] = glm::vec4(towardEye, float(y%4)); // lit, unlit, clear coat, subsurface
    }
    Texture(10,GL_RGBA32F,normal);
    Texture(11,GL_RGBA32F,Pixels(Width*Height,glm::vec4(0.7f,0.5f,0.3f,1)));
    Texture(12,GL_RGBA32F,Pixels(Width*Height,glm::vec4(0.1f,0.5f,0,0)));
    Texture(13,GL_RGBA32F,depth);
    Texture(14,GL_RGBA32F,Pixels(Width*Height,glm::vec4(0)));
    Texture(15,GL_RGBA32F,Pixels(Width*Height,glm::vec4(0)));
    GLuint output = Texture(0, GL_RGBA16F, baseImage);
    GLuint copied = Texture(0, GL_RGBA16F, Pixels(Width*Height, glm::vec4(0)));
    glBindImageTexture(5,output,0,GL_FALSE,0,GL_READ_WRITE,GL_RGBA16F);

    auto makeLight = [&](glm::vec3 pos, float range, bool spot) {
        return Light{glm::vec4(-towardEye,0), {1,0.6f,0.2f,1},
            glm::vec4(glm::vec3(invView*glm::vec4(pos,1)), spot ? 2.0f : 1.0f), {range,1,20,65}};
    };
    GLuint buffers[4];
    glGenBuffers(4,buffers);
    uint32_t stats[6]{};
    Buffer(buffers[3],GL_SHADER_STORAGE_BUFFER,3,sizeof(stats),stats);
    auto render = [&] {
        glBindTexture(GL_TEXTURE_2D,output);
        glTexSubImage2D(GL_TEXTURE_2D,0,0,0,Width,Height,GL_RGBA,GL_FLOAT,baseImage.data());
        glUseProgram(shade);
        glDispatchCompute((Width+7)/8,(Height+7)/8,1);
        glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
        Pixels result(Width*Height);
        // Match ForwardOpaque, which copies the storage image before drawing.
        glCopyImageSubData(output,GL_TEXTURE_2D,0,0,0,0,copied,GL_TEXTURE_2D,0,0,0,0,Width,Height,1);
        glBindTexture(GL_TEXTURE_2D,copied);
        glGetTexImage(GL_TEXTURE_2D,0,GL_RGBA,GL_FLOAT,result.data());
        return result;
    };

    for (int count : {0, 4, 40}) {
        std::vector<Light> lights;
        for (int i=0; i<count; ++i)
            lights.push_back(makeLight(i==0 ? glm::vec3(6,3,-8) : glm::vec3(-0.6f,0,-1),
                i==0 ? 4.0f : 1.8f, (i%2)==0));
        frame.scene = {Width, Height, uint32_t(count), Capacity};
        Buffer(buffers[0],GL_UNIFORM_BUFFER,0,sizeof(frame),&frame);
        if (lights.empty()) lights.emplace_back();
        Buffer(buffers[1],GL_SHADER_STORAGE_BUFFER,1,lights.size()*sizeof(Light),lights.data());
        std::vector<uint32_t> lists(Columns*Rows*Slices*(1+Capacity), 0xffffffffu);
        const auto bytes = lists.size()*sizeof(uint32_t);
        Buffer(buffers[2],GL_SHADER_STORAGE_BUFFER,2,bytes,lists.data());
        glUseProgram(cull);
        glDispatchCompute((Columns+3)/4,(Rows+3)/4,Slices);
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
        glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,bytes,lists.data());
        size_t empty=0, overflow=0;
        for (size_t i=0; i<lists.size(); i+=Capacity+1) {
            Require(lists[i]<=Capacity+1, "unwritten cluster or list count out of bounds");
            if (!lists[i]) ++empty;
            if (lists[i]>Capacity) ++overflow;
            for (uint32_t j=1; j<=std::min(lists[i], Capacity); ++j)
                Require(lists[i+j]<uint32_t(count), "invalid light index");
        }
        Require(empty>0 && (overflow>0)==(count>int(Capacity)), "empty or overflowing clusters");
        Pixels clustered = render();
        frame.depths.w = 2;
        Buffer(buffers[0],GL_UNIFORM_BUFFER,0,sizeof(frame),&frame);
        uint32_t counters[6]{};
        Buffer(buffers[3],GL_SHADER_STORAGE_BUFFER,3,sizeof(counters),counters);
        glUseProgram(cull);
        glDispatchCompute((Columns+3)/4,(Rows+3)/4,Slices);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        Pixels diagnostic = render();
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[3]);
        glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,sizeof(counters),counters);
        Require(counters[0]==empty && counters[1]==overflow, "cluster diagnostic counters");
        Require((counters[3]>Capacity)==(overflow>0) && (counters[4]>0)==(count>0), "peak and evaluations");
        Require(diagnostic==clustered, "diagnostics changed shading");
        frame.depths.w = 1;
        Buffer(buffers[0],GL_UNIFORM_BUFFER,0,sizeof(frame),&frame);
        Pixels heat = render();
        bool magenta = false;
        for (auto pixel : heat)
            magenta |= pixel.r==1 && pixel.g==0 && pixel.b==1;
        Require(magenta==(overflow>0), "overflow heatmap");
        frame.depths.w = 0;
        Buffer(buffers[0],GL_UNIFORM_BUFFER,0,sizeof(frame),&frame);
        for (size_t i=0; i<lists.size(); i+=Capacity+1) lists[i]=Capacity+1;
        Buffer(buffers[2],GL_SHADER_STORAGE_BUFFER,2,bytes,lists.data());
        Pixels reference = render(); // every pixel evaluates every point and spot light
        bool litNear=false, litFar=false;
        for (uint32_t p=0; p<Width*Height; ++p) {
            for (int c=0; c<4; ++c)
                Require(std::isfinite(clustered[p][c]) && std::abs(clustered[p][c]-reference[p][c])<0.001f,
                    "clustered/brute-force mismatch");
            if (p<Width || (p/Width)%4==1 || count==0)
                Require(clustered[p]==base, "unlit, sky or empty scene changed");
            Require(clustered[p].a==base.a, "HDR alpha changed");
            if (clustered[p].r>base.r) {
                if (p%Width<Width/2) litNear=true; else litFar=true;
            }
        }
        Require(count==0 || (litNear && litFar), "expected direct light on both depth planes");
        std::cout << count << " lights, " << empty << " empty clusters, " << overflow << " overflowing clusters\n";
    }
    Require(glGetError()==GL_NO_ERROR,"OpenGL error");
    glfwTerminate();
    std::cout << "Clustered lighting tests passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}

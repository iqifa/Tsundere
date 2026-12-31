#include <GL/glew.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include "Platform/ShaderCompiler.h"
#include "Pipeline/Passes/DirectionalCascades.h"
#include "Debug/Debug.h"
#include <spdlog/sinks/stdout_color_sinks.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>

namespace Engine {
Ref<spdlog::logger> Log::s_CoreLogger;
Ref<spdlog::logger> Log::s_ClientLogger;
void Log::Init() { s_CoreLogger = spdlog::stderr_color_mt("base-color-test"); }
void Log::CopyClientConsole(std::vector<ConsoleLine>&) {}
void Log::ClearClientConsole() {}
unsigned char* LoadImageSTB(const char*, int*, int*, int*, int, bool) { return nullptr; }
}
Ref<RHIShader> RHIShader::Create(const std::string&) { return {}; }
Ref<RHIShader> RHIShader::Create(const std::string&, const std::string&) { return {}; }
std::shared_mutex ShaderLibiray::s_Mutex;
std::unordered_map<std::string, Ref<RHIShader>> ShaderLibiray::m_Shaders;
static void Require(bool b, const char* text) { if (!b) throw std::runtime_error(text); }
static GLuint Program(const char* path) {
    auto compiled = CompileShaderFile(path, ShaderTarget::OpenGL);
    Require(compiled.Success, path);
    GLuint p = glCreateProgram();
    for (auto& [stage, source] : compiled.Glsl) {
        GLuint s = glCreateShader(stage == ShaderStage::Compute ? GL_COMPUTE_SHADER :
            stage == ShaderStage::Vertex ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER);
        const char* text = source.c_str(); glShaderSource(s,1,&text,nullptr); glCompileShader(s);
        GLint ok; glGetShaderiv(s,GL_COMPILE_STATUS,&ok);
        if (!ok) { char log[8192]; glGetShaderInfoLog(s,sizeof(log),nullptr,log); throw std::runtime_error(log); }
        glAttachShader(p,s); glDeleteShader(s);
    }
    glLinkProgram(p); GLint ok; glGetProgramiv(p,GL_LINK_STATUS,&ok);
    if (!ok) { char log[8192]; glGetProgramInfoLog(p,sizeof(log),nullptr,log); throw std::runtime_error(log); }
    return p;
}
static GLuint Texture(GLenum format, int width=1, int height=1, const void* data=nullptr) {
    GLuint t; glGenTextures(1,&t); glBindTexture(GL_TEXTURE_2D,t);
    glTexImage2D(GL_TEXTURE_2D,0,format,width,height,0,GL_RGBA,data ? GL_UNSIGNED_BYTE : GL_FLOAT,data);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    return t;
}
struct LightData { glm::vec4 direction, color, position, params; };
static double GoldenGGXAlbedo(double mu, double rough) {
    static const double kLUT[64] = {
        1.00000, 1.00000, 1.00000, 1.00000, 1.00000, 1.00000, 1.00000, 1.00000,
        0.91341, 0.98784, 0.99715, 0.99948, 0.99977, 0.99990, 0.99996, 1.00000,
        0.92598, 0.89534, 0.94997, 0.97349, 0.98333, 0.98794, 0.99083, 0.99185,
        0.91184, 0.85500, 0.86415, 0.89373, 0.91895, 0.93662, 0.94856, 0.95680,
        0.87389, 0.82100, 0.79529, 0.79438, 0.80632, 0.82289, 0.83965, 0.85473,
        0.80833, 0.75265, 0.71235, 0.68739, 0.67450, 0.67036, 0.67217, 0.67773,
        0.71754, 0.65305, 0.60184, 0.56231, 0.53168, 0.50796, 0.48970, 0.47581,
        0.61069, 0.53699, 0.47733, 0.42959, 0.39054, 0.35799, 0.33045, 0.30686
    };
    double u = std::clamp(mu, 0.0, 1.0) * 7.0;
    double v = std::clamp(rough, 0.0, 1.0) * 7.0;
    int i0 = std::min(int(u), 6), j0 = std::min(int(v), 6);
    double fu = u - i0, fv = v - j0;
    int r0 = j0 * 8, r1 = r0 + 8;
    double e0 = kLUT[r0 + i0] * (1.0 - fu) + kLUT[r0 + i0 + 1] * fu;
    double e1 = kLUT[r1 + i0] * (1.0 - fu) + kLUT[r1 + i0 + 1] * fu;
    return e0 * (1.0 - fv) + e1 * fv;
}
static double GoldenGGXAvgAlbedo(double rough) {
    static const double kAvg[8] = {
        1.00000, 0.99855, 0.97936, 0.92474, 0.82315, 0.68229, 0.52465, 0.37714
    };
    double v = std::clamp(rough, 0.0, 1.0) * 7.0;
    int j0 = std::min(int(v), 6);
    double fv = v - j0;
    return kAvg[j0] * (1.0 - fv) + kAvg[j0 + 1] * fv;
}
static glm::vec3 GoldenBRDF(glm::vec3 base,float metal,float rough,glm::vec3 L) {
    const double pi=3.141592653589793;
    const glm::dvec3 N(0,0,1), V(0,0,1), H=glm::normalize(glm::dvec3(L)+V);
    const double nv=1.0, nl=glm::dot(N,glm::dvec3(L)), nh=glm::dot(N,H), vh=glm::dot(V,H);
    if(nl<=0) return glm::vec3(0);
    double a=std::max(double(rough)*rough,0.0025), a2=a*a, d=(1-nh*nh)+nh*nh*a2;
    double D=a2/(pi*d*d), G=2*nl/(nl+std::sqrt(a2+(1-a2)*nl*nl));
    glm::dvec3 f0=glm::mix(glm::dvec3(0.04),glm::dvec3(base),double(metal));
    glm::dvec3 F=f0+(1.0-f0)*std::pow(1-vh,5);
    glm::dvec3 spec=D*G*F/4.0;
    double eAvg=GoldenGGXAvgAlbedo(rough), oneMinusEavg=1.0-eAvg;
    if(oneMinusEavg>1e-6) {
        double eo=GoldenGGXAlbedo(nv,rough), ei=GoldenGGXAlbedo(nl,rough);
        glm::dvec3 fAvg=f0+(1.0-f0)/21.0;
        glm::dvec3 fMs=(fAvg*fAvg*eAvg)/glm::max(glm::dvec3(1.0)-fAvg*oneMinusEavg,glm::dvec3(1e-6));
        spec+=fMs*((1.0-eo)*(1.0-ei)/(pi*oneMinusEavg))*nl;
    }
    return glm::vec3((1.0-F)*glm::dvec3(base)*(1.0-double(metal))*(nl/pi)+spec);
}
static void Close(glm::vec3 a,glm::vec3 b,float relative,const char* label) {
    for(int c=0;c<3;c++) if(!std::isfinite(a[c]) || !std::isfinite(b[c]) ||
        std::abs(a[c]-b[c])>0.0005f+relative*std::max(std::abs(a[c]),std::abs(b[c]))) {
        std::cerr<<label<<": "<<a[c]<<" vs "<<b[c]<<" channel "<<c<<"\n";
        throw std::runtime_error(label);
    }
}
static void TestCascadeFit()
{
    // A tall atrium can have a nearby floor and an off-screen roof hundreds
    // of units upstream. Both must be present in the same light projection.
    const auto camera = glm::perspectiveRH_ZO(glm::radians(45.f), 1.2f, 1000.f, 0.1f);
    const auto large = DirectionalCSM::FitCamera(glm::mat4(1), camera, 0.1f, 1000.f, {0,-1,0}, 1024, 0.f);
    Require(std::abs(large.farDepth.w - 1000.f) < 0.01f && large.farDepth.x < 10.f, "Camera CSM range");
    for (float distance : {4.f, 35.f, 150.f, 350.f})
    {
        int i = 0;
        while (i < 3 && distance > large.farDepth[i]) ++i;
        auto floorPos = large.viewProj[i] * glm::vec4(0, 0, -distance, 1);
        auto roofPos = large.viewProj[i] * glm::vec4(0, 250, -distance, 1);
        Require(roofPos.z > 0 && roofPos.z < floorPos.z && floorPos.z < 1 &&
            glm::length(glm::vec2(roofPos - floorPos)) < 1e-5f, "CSM lost off-screen roof");
    }
    const auto capped = DirectionalCSM::FitCamera(glm::mat4(1), camera, 0.1f, 1000.f, {0,-1,0}, 1024, 50.f);
    Require(std::abs(capped.farDepth.w - 50.f) < 0.001f, "Explicit CSM range");
    const auto view = glm::lookAtRH(glm::vec3(3, 7, -4), glm::vec3(-1, 0, 2), glm::vec3(0, 1, 0));
    const auto inverseView = glm::inverse(view);
    // Frustum fitting depends on the camera rays, independent of the depth order.
    for (bool reversed : {false, true})
    {
        auto proj = reversed ? glm::perspectiveRH_ZO(1.f, 1.8f, 300.f, 0.1f)
                             : glm::perspectiveRH_ZO(1.f, 1.8f, 0.1f, 300.f);
        const auto csm = DirectionalCSM::Fit(view, proj, 0.1f, 50.f, {0,-1,0}, 682, 40.f);
        Require(std::abs(csm.farDepth.w - 50.f) < 0.001f, "CSM distance limit");
        for (int i = 0; i < 4; ++i)
        {
            float start = i ? csm.blendStart[i-1] : 0.1f;
            Require(start < csm.blendStart[i] && csm.blendStart[i] < csm.farDepth[i], "CSM split order");
            for (float d : {start, csm.farDepth[i]})
            for (float x : {-1.f, 1.f})
            for (float y : {-1.f, 1.f})
            {
                auto world = inverseView * glm::vec4(d*x/proj[0][0], d*y/proj[1][1], -d, 1);
                auto p = csm.viewProj[i] * world;
                Require(std::abs(p.x) < 1 && std::abs(p.y) < 1 && p.z >= 0 && p.z <= 1, "CSM slice coverage");
                Require(std::abs(glm::dot(csm.viewDepthRow, world) - d) < 0.001f, "CSM linear view depth");
            }
        }
    }
}

static void TestCascadeDepthRaster()
{
    constexpr int tile = 32;
    constexpr int atlas = tile * 2;
    const glm::mat4 identity(1);
    const auto csm = DirectionalCSM::Fit(identity, glm::perspectiveRH_ZO(1.f, 1.f, 300.f, 0.1f),
        0.1f, 50.f, {0,-1,0}, tile, 40.f);
    const GLuint program = Program("res/shaders/ShadowMapDepth.shader");
    glUseProgram(program);
    glUniformMatrix4fv(glGetUniformLocation(program, "pc.model"), 1, GL_FALSE, &identity[0][0]);

    GLuint fbo, depth, vao, vertices, view;
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &depth); glBindTexture(GL_TEXTURE_2D, depth);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT32F, atlas, atlas);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
    glDrawBuffer(GL_NONE); glReadBuffer(GL_NONE);
    Require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "CSM depth atlas FBO");
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS);
    glClearDepth(1.0); glClear(GL_DEPTH_BUFFER_BIT); glEnable(GL_SCISSOR_TEST);
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenBuffers(1, &vertices); glBindBuffer(GL_ARRAY_BUFFER, vertices);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,0,nullptr);
    glGenBuffers(1, &view); glBindBuffer(GL_UNIFORM_BUFFER, view); glBindBufferBase(GL_UNIFORM_BUFFER, 0, view);
    for (int i = 0; i < 4; ++i)
    {
        const int x = i%2 * tile, y = i/2 * tile;
        glViewport(x,y,tile,tile); glScissor(x,y,tile,tile);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(glm::mat4), &csm.viewProj[i], GL_DYNAMIC_DRAW);
        const float d = 0.5f * (csm.farDepth[i] + (i ? csm.farDepth[i-1] : 0.1f));
        const float r = d * 0.35f;
        const float triangle[] = {-r,0,-d-r, r,0,-d-r, 0,0,-d+r};
        glBufferData(GL_ARRAY_BUFFER, sizeof(triangle), triangle, GL_DYNAMIC_DRAW);
        glDrawArrays(GL_TRIANGLES,0,3);
        const glm::vec4 expected = csm.viewProj[i] * glm::vec4(0,0,-d,1);
        float center = 1, corner = 0;
        glReadPixels(x + int((0.5f*expected.x+0.5f)*tile), y + int((0.5f*expected.y+0.5f)*tile),
            1,1,GL_DEPTH_COMPONENT,GL_FLOAT,&center);
        glReadPixels(x,y,1,1,GL_DEPTH_COMPONENT,GL_FLOAT,&corner);
        Require(std::abs(center - expected.z) < 0.0001f && corner == 1.f, "CSM caster depth or atlas viewport");
    }
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST);
    glDeleteBuffers(1,&view); glDeleteBuffers(1,&vertices); glDeleteVertexArrays(1,&vao);
    glDeleteFramebuffers(1,&fbo); glDeleteTextures(1,&depth); glDeleteProgram(program);
}

// Run the same compute kernels with deterministic synthetic inputs. Odd dimensions
// exercise partial workgroups. The right half is a separate receiver.
static void TestShadowDenoise()
{
    constexpr int W = 33, H = 17;
    using Image = std::array<glm::vec4, W*H>;
    const GLuint temporal = Program("res/shaders/ShadowTemporal.shader");
    const GLuint filter = Program("res/shaders/ShadowAtrous.shader");
    GLuint tex[12];
    for (auto& t : tex) t = Texture(GL_RGBA16F, W, H);
    auto fill = [&](int i, const Image& pixels) {
        glTextureSubImage2D(tex[i], 0, 0, 0, W, H, GL_RGBA, GL_FLOAT, pixels.data());
    };
    auto read = [&](int i) {
        Image data;
        glGetTextureImage(tex[i], 0, GL_RGBA, GL_FLOAT, sizeof(data), data.data());
        return data;
    };
    auto run = [&](int out) {
        glBindImageTexture(6, tex[out], 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        glDispatchCompute((W+7)/8, (H+7)/8, 1);
        glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
    };
    Image full{}, lit{}, guide{}, history{}, scene{}, depth{}, velocity{};
    for (int i=0; i<W*H; ++i) {
        const int x = i%W;
        full[i] = {1, 1, 1, x < 16 ? 0 : 1};
        lit[i] = glm::vec4(glm::vec3(x < 16 ? float((x+i/W)%2) : 0.f), 0);
        scene[i] = lit[i] + glm::vec4(0.125f,0.25f,0.5f,0.75f);
        depth[i] = glm::vec4(0.5f);
        guide[i] = {0,0,1,0.25f};
        history[i] = {0.5f,0.5f,0.5f,7};
    }
    guide[0].z = 2.f;
    velocity[1].x = 2.f;
    fill(1,full); fill(2,lit); fill(3,depth); fill(4,velocity); fill(5,history); fill(6,guide); fill(0,scene);
    struct Params { glm::mat4 inv, prev; glm::vec4 jitter; } params{glm::mat4(1),glm::mat4(1),{0,0,1,0}};
    GLuint ubo; glGenBuffers(1,&ubo); glBindBuffer(GL_UNIFORM_BUFFER,ubo);
    glBufferData(GL_UNIFORM_BUFFER,sizeof(params),&params,GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER,9,ubo);
    glUseProgram(temporal);
    for (int i=1; i<=6; ++i) glBindTextureUnit(i-1,tex[i]);
    glBindImageTexture(7,tex[8],0,GL_FALSE,0,GL_WRITE_ONLY,GL_RGBA16F);
    run(7);
    const auto accumulated = read(7);
    Require(accumulated[0].a == 1 && accumulated[1].a == 1 && accumulated[16].a == 1,
        "Reject depth, offscreen and normal mismatches");
    Require(accumulated[2].a == 8 && std::abs(accumulated[2].r - 0.4375f) < 0.001f, "Temporal visibility");
    params.jitter.z = 0;
    glBufferSubData(GL_UNIFORM_BUFFER,0,sizeof(params),&params);
    run(7);
    Require(read(7)[2].a == 1, "Invalidated shadow history");
    glUseProgram(filter);
    glBindTextureUnit(2,tex[8]); glBindTextureUnit(3,tex[1]);
    glBindTextureUnit(4,tex[2]); glBindTextureUnit(5,tex[0]);
    const auto step = glGetUniformLocation(filter,"pc.stride");
    Require(step >= 0, "Shadow filter push constants");
    int src = 7;
    for (int i=0; i<3; ++i) {
        glBindTextureUnit(1,tex[src]);
        glUniform1i(step,1<<i);
        src = 9+i;
        run(src);
    }
    auto result = read(src);
    for (int i=0; i<W*H; ++i) {
        if (i%W >= 16) Require(glm::length(result[i]-scene[i]) < 0.001f, "Shadow bleeding across normals");
        else Require(std::abs(result[i].r-0.625f)<0.12f, "Shadow noise not reduced");
        Require(result[i].a==0.75f && std::abs(result[i].g-result[i].r-0.125f)<0.002f, "Coverage or indirect changed");
    }
    Require(glGetError()==GL_NO_ERROR, "Shadow denoise GL error");
    glDeleteTextures(12,tex); glDeleteBuffers(1,&ubo);
    glDeleteProgram(filter); glDeleteProgram(temporal);
}

int main() { try {
    TestCascadeFit();
    Engine::Log::Init();
    for(auto target:{ShaderTarget::OpenGL,ShaderTarget::Vulkan})
        for(auto path:{"res/shaders/Lit.shader","res/shaders/Lamber.shader","res/shaders/ShadowMapDepth.shader",
                      "res/shaders/MaterialTest.shader","res/shaders/SceneModelPreview.shader",
                      "res/shaders/DeferredLight.shader","res/shaders/DeferredDirectionalComplex.shader",
                      "res/shaders/DeferredTileLightSimple.shader","res/shaders/DeferredTileLightComplex.shader",
                      "res/shaders/DeferredLocalLightSimple.shader","res/shaders/DeferredLocalLightComplex.shader",
                      "res/shaders/IBLBrdfLUT.shader","res/shaders/PathTraceBVH.shader",
                      "tests/shaders/DirectLightingPT.shader"})
            Require(CompileShaderFile(path,target).Success,path);
    for (auto path : {"res/shaders/ShadowTemporal.shader", "res/shaders/ShadowAtrous.shader"})
        Require(CompileShaderFile(path, ShaderTarget::Vulkan).Success, path);
    Require(CompileShaderFile("res/shaders/DeferredTileLightUnlit.shader",ShaderTarget::Vulkan,true,true).Success,"Unlit signal clear");
    for (auto path : {"res/shaders/ClusterLocalLight.shader", "res/shaders/MaterialTest.shader", "res/shaders/SceneModelPreview.shader",
                      "res/shaders/DeferredLight.shader", "res/shaders/DeferredDirectionalComplex.shader",
                      "res/shaders/DeferredTileLightSimple.shader", "res/shaders/DeferredTileLightComplex.shader",
                      "res/shaders/DeferredLocalLightSimple.shader", "res/shaders/DeferredLocalLightComplex.shader"}) {
        const auto ray = CompileShaderFile(path, ShaderTarget::Vulkan, true);
        const auto& accel = ray.Reflection.AccelerationStructures;
        Require(ray.Success && accel.size() == 1 && accel[0].Set == 0 && accel[0].Binding == 22, path);
        const auto filtered = CompileShaderFile(path, ShaderTarget::Vulkan, true, true);
        Require(filtered.Success && filtered.Reflection.FindUniformBlock(23) &&
                filtered.Reflection.AccelerationStructures.size() == 1, path);
        const auto fallback = CompileShaderFile(path, ShaderTarget::Vulkan);
        Require(fallback.Success && fallback.Reflection.AccelerationStructures.empty(), "Fallback must not require TLAS");
    }
    Require(CompileShaderFile("res/shaders/PathTraceRayQuery.shader",ShaderTarget::Vulkan).Success,"PathTraceRayQuery.shader");
    Require(glfwInit(),"GLFW");glfwWindowHint(GLFW_VISIBLE,GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR,4);glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR,5);
    auto window=glfwCreateWindow(4,4,"lighting test",nullptr,nullptr);Require(window,"GL context");
    glfwMakeContextCurrent(window);glewExperimental=GL_TRUE;Require(glewInit()==GLEW_OK,"GLEW");glGetError();
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    TestShadowDenoise();
    TestCascadeDepthRaster();
    GLuint forward=Program("res/shaders/MaterialTest.shader"), deferred=Program("res/shaders/DeferredLight.shader");
    GLuint pt=Program("tests/shaders/DirectLightingPT.shader");
    GLuint vao,vbo;glGenVertexArrays(1,&vao);glBindVertexArray(vao);
    float vertices[]={-1,-1,0,3,-1,0,-1,3,0};
    glGenBuffers(1,&vbo);glBindBuffer(GL_ARRAY_BUFFER,vbo);glBufferData(GL_ARRAY_BUFFER,sizeof(vertices),vertices,GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,0,nullptr);glVertexAttrib2f(2,0.5f,0.5f);
    glm::mat4 identity(1);
    glUseProgram(forward);
    glUniformMatrix4fv(glGetUniformLocation(forward,"pc.model"),1,GL_FALSE,&identity[0][0]);
    glUniformMatrix4fv(glGetUniformLocation(forward,"pc.prevModel"),1,GL_FALSE,&identity[0][0]);
    GLuint buffers[9];glGenBuffers(9,buffers);
    auto upload=[&](int i,GLenum target,int binding,const void* data,size_t size) {
        glBindBuffer(target,buffers[i]);glBufferData(target,size,data,GL_DYNAMIC_DRAW);glBindBufferBase(target,binding,buffers[i]);
    };
    // Place the forward triangle at depth 0.5, matching the synthetic GBuffer.
    const auto vp = glm::orthoRH_ZO(-1.f, 1.f, -1.f, 1.f, 1.f, -1.f);
    const auto invVP = glm::inverse(vp);
    glm::mat4 camera[]={vp,vp,vp};upload(0,GL_UNIFORM_BUFFER,2,camera,sizeof(camera));
    std::array<float,40> frame{};frame[14]=1;upload(1,GL_UNIFORM_BUFFER,1,frame.data(),sizeof(frame));
    GLuint fbo;glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    GLuint color=Texture(GL_RGBA32F),motion=Texture(GL_RGBA32F);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,color,0);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT1,GL_TEXTURE_2D,motion,0);
    GLenum outputs[]={GL_COLOR_ATTACHMENT0,GL_COLOR_ATTACHMENT1};glDrawBuffers(2,outputs);
    Require(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE,"FBO");glViewport(0,0,1,1);
    const unsigned char whiteBytes[]={255,255,255,255};GLuint white=Texture(GL_RGBA8,1,1,whiteBytes);
    GLuint inputs[6];for(auto& t:inputs)t=Texture(GL_RGBA32F);
    auto setTexture=[&](GLuint t,glm::vec4 v,int unit) {
        glActiveTexture(GL_TEXTURE0+unit);glBindTexture(GL_TEXTURE_2D,t);
        glTexSubImage2D(GL_TEXTURE_2D,0,0,0,1,1,GL_RGBA,GL_FLOAT,&v[0]);
    };
    glm::vec3 base(0.6f,0.2f,0.08f);
    std::vector<LightData> lights;
    DirectionalCSM::Uniforms cascades{};
    struct TestLocalShadowUniforms {
        std::array<glm::mat4, 16> viewProj{};
        std::array<glm::vec4, 16> atlasUV{};
        glm::ivec4 slotCount{0};
        std::array<glm::ivec4, 32> lightShadowSlot{};
    } localShadows{};
    for (auto& v : localShadows.lightShadowSlot) v = glm::ivec4(-1);
    GLuint localShadowAtlas = white;
    // Four small tiles with alternating blocker and clear depth.
    std::array<unsigned char, 8*8*4> atlasDepth{};
    for (int y=0; y<8; ++y)
    for (int x=4; x<8; ++x)
        atlasDepth[4*(y*8+x)] = 255;
    GLuint atlas = Texture(GL_RGBA8, 8, 8, atlasDepth.data());
    auto raster=[&](bool isForward,float metallic,float rough) {
        upload(3,GL_SHADER_STORAGE_BUFFER,isForward?4:1,lights.data(),lights.size()*sizeof(LightData));
        if(isForward) {
            glVertexAttrib3f(1,0,0,1);
            std::array<float,32> mat{};mat[0]=base.r;mat[1]=base.g;mat[2]=base.b;mat[3]=1;
            mat[8]=mat[9]=1;mat[12]=rough;mat[13]=metallic;
            upload(2,GL_UNIFORM_BUFFER,3,mat.data(),sizeof(mat));
            glActiveTexture(GL_TEXTURE10);glBindTexture(GL_TEXTURE_2D,white);glUseProgram(forward);
        } else {
            glVertexAttrib2f(1,0.5f,0.5f);
            setTexture(inputs[0],{0,0,1,0},10);setTexture(inputs[1],glm::vec4(base,1),11);
            setTexture(inputs[2],{metallic,rough,0,0},12);setTexture(inputs[3],glm::vec4(0.5f),13);
            setTexture(inputs[4],glm::vec4(0),14);setTexture(inputs[5],glm::vec4(0),15);
            std::array<float,52> data{};std::memcpy(data.data(),&invVP,sizeof(invVP));
            data[34]=1;data[42]=float(lights.size());upload(4,GL_UNIFORM_BUFFER,0,data.data(),sizeof(data));glUseProgram(deferred);
        }
        upload(7, GL_UNIFORM_BUFFER, isForward ? 0 : 6, &cascades, sizeof(cascades));
        upload(8, GL_UNIFORM_BUFFER, 7, &localShadows, sizeof(localShadows));
        glActiveTexture(GL_TEXTURE0 + (isForward ? 13 : 20)); glBindTexture(GL_TEXTURE_2D, atlas);
        glActiveTexture(GL_TEXTURE21); glBindTexture(GL_TEXTURE_2D, localShadowAtlas);
        glDrawArrays(GL_TRIANGLES,0,3);glm::vec4 c;glReadBuffer(GL_COLOR_ATTACHMENT0);glReadPixels(0,0,1,1,GL_RGBA,GL_FLOAT,&c[0]);
        return glm::vec3(c);
    };
    auto trace=[&](float metallic,float rough,uint32_t samples,uint32_t mode=0,bool blocked=false,bool shadowed=false) {
        std::array<uint32_t,52> data{};data[40]=uint32_t(lights.size());upload(4,GL_UNIFORM_BUFFER,0,data.data(),sizeof(data));
        struct TestSurface {glm::vec4 baseMetal,positionRough,normal,view;glm::uvec4 config;};
        TestSurface test{glm::vec4(base,metallic),glm::vec4(0,0,0,rough),glm::vec4(0,0,1,0),glm::vec4(0,0,1,0),
            glm::uvec4(samples,mode,blocked,shadowed)};
        upload(5,GL_UNIFORM_BUFFER,6,&test,sizeof(test));
        upload(3,GL_SHADER_STORAGE_BUFFER,3,lights.data(),lights.size()*sizeof(LightData));
        upload(6,GL_SHADER_STORAGE_BUFFER,7,nullptr,samples*sizeof(glm::vec4));
        glUseProgram(pt);glDispatchCompute((samples+63)/64,1,1);glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        std::vector<glm::vec4> values(samples);glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[6]);
        glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,samples*sizeof(glm::vec4),values.data());
        glm::dvec3 sum(0);for(auto v:values) {Require(std::isfinite(v.x)&&std::isfinite(v.y)&&std::isfinite(v.z),"PT NaN/Inf");sum+=glm::dvec3(v);}
        return glm::vec3(sum/double(samples));
    };
    LightData directional{{0,0,-1,0},{1,0.7f,0.3f,2},{0,0,0,0},{0,0,0,0}};
    LightData point{{0,0,-1,0},{1,0.7f,0.3f,2},{0.4f,0.2f,2,1},{8,2,15,30}};
    LightData spot=point;spot.position.w=2;
    LightData area{{0,0,-1,0},{1,0.7f,0.3f,2},{0.2f,0.1f,2,3},{2,1.5f,0,0}};
    LightData disk=area;disk.params.z=1;
    int cases=0;float maxPunctualError=0,maxAreaError=0;
    for(auto light:{directional,point,spot,area,disk})
    for(float rough:{0.0f,0.2f,0.5f,1.0f})
    for(float metallic:{0.0f,0.03f,0.499f,0.501f,1.0f}) {
        lights={light};auto a=raster(true,metallic,rough),b=raster(false,metallic,rough);
        auto c=trace(metallic,rough,light.position.w==3?65536:1);
        Close(a,b,0.0001f,"Forward/deferred");Close(a,c,light.position.w==3?0.04f:0.0002f,"Raster/PT direct");
        for(int ch=0;ch<3;ch++) {
            float e=std::abs(a[ch]-c[ch])/std::max(0.01f,std::max(a[ch],c[ch]));
            if(light.position.w==3)maxAreaError=std::max(maxAreaError,e);else maxPunctualError=std::max(maxPunctualError,e);
        }
        if(light.position.w==0) Close(a,GoldenBRDF(base,metallic,rough,{0,0,1})*glm::vec3(light.color)*light.color.w,rough==0.0f?0.003f:0.0003f,"CPU GGX reference");
        ++cases;
    }
    // Sweep an emitter edge across fixed GGX directions. A hard hit/miss
    // transition produces a step even for sub-texel changes in light position.
    for (auto emitter : {area, disk}) {
        float previous = 0, previousSlope = 0;
        for (int i = 0; i <= 256; ++i) {
            emitter.position.x = 0.5f + i / 256.f;
            lights = {emitter};
            float value = raster(false, 0.f, 0.5f).x;
            float slope = value - previous;
            if (i >= 2) Require(std::abs(slope - previousSlope) < 0.0001f, "Area emitter edge banding");
            previous = value;
            previousSlope = slope;
        }
    }
    lights={directional};auto lo=trace(0.499f,0.5f,1),hi=trace(0.501f,0.5f,1);
    Close(lo,hi,0.01f,"Metallic threshold discontinuity");
    Close(trace(0,0.5f,1,false,true,true),glm::vec3(0),0,"PT shadow blocker ignored");
    Close(trace(0,0.5f,1,false,true,false),raster(true,0,0.5f),0.0002f,"Unoccluded direct view");
    const float ior=1.333f, f0=std::pow((ior-1)/(ior+1),2.0f), T=std::exp(-1.0f);
    Close(trace(0,0,262144,2),glm::vec3(f0,f0+(1-f0)/(ior*ior),1),0.002f,"Water normal incidence");
    Close(trace(0,0,64,3),glm::vec3(1,1,0.5f),0.0001f,"Water total internal reflection");
    Close(trace(0,0,64,4),glm::vec3(T,(1+T)*0.5f,1),0.0001f,"Water extinction and in-scattering");
    // Finite mixture weights, plus a high-resolution independent hemisphere integral.
    for(float metallic:{0.0f,0.5f,1.0f}) {
        glm::dvec3 expected(0);const int n=512;
        for(int i=0;i<n;i++) {double z=(i+0.5)/n;
            expected+=glm::dvec3(GoldenBRDF(base,metallic,0.5f,glm::vec3(std::sqrt(1-z*z),0,z)))*(2.0*3.141592653589793/n);}
        Close(trace(metallic,0.5f,262144,true),glm::vec3(expected),0.015f,"BSDF mixture PDF/energy");
    }
    for(auto invalid:{0,1,2,3,4}) {
        auto light=invalid==0?directional:invalid==1?point:invalid==2?spot:area;
        if(invalid==0||invalid==2)light.direction=glm::vec4(0);
        if(invalid==1||invalid==3)light.params.x=0;
        if(invalid==4)light.direction.z=1;
        lights={light};Close(raster(true,0,0.5f),glm::vec3(0),0,"Invalid/back-facing light");
        Close(trace(0,0.5f,64),glm::vec3(0),0,"PT invalid/back-facing light");
    }
    spot.params.z=spot.params.w=30;lights={spot};Close(raster(true,0.2f,0.5f),trace(0.2f,0.5f,1),0.0002f,"Equal spot angles");
    glm::vec3 sum(0);for(auto light:{directional,point,spot,area}){lights={light};sum+=raster(true,0.3f,0.5f);}
    lights={directional,point,spot,area};Close(raster(true,0.3f,0.5f),sum,0.0002f,"Mixed light sum");
    Close(trace(0.3f,0.5f,65536),sum,0.02f,"Mixed PT direct sum");
    lights={directional};auto singleDirectional=raster(true,0,0.5f);
    lights={directional,directional};Close(raster(true,0,0.5f),2.0f*singleDirectional,0.0002f,"Multiple directional lights");
    Close(trace(0,0.5f,1),2.0f*singleDirectional,0.0002f,"PT multiple directional lights");
    // The sample lies on each tile's right edge. All nine taps must stay within it.
    cascades.farDepth = {2, 4, 6, 8};
    cascades.blendStart = {1.8f, 3.8f, 5.8f, 7.8f};
    for (int i=0; i<4; ++i) {
        cascades.viewProj[i] = glm::translate(identity, glm::vec3(1,0,0.5f));
        cascades.atlasUV[i] = {0.5f, 0.5f, 0.5f*(i%2), 0.5f*(i/2)};
    }
    auto sun = directional; sun.params.w = 1;
    lights = {sun, directional};
    const std::array<float, 7> depths = {1, 1.9f, 3, 5, 7, 8, 100};
    const std::array<float, 7> expected = {1, 1.5f, 2, 1, 2, 2, 2};
    for (bool forwardPath : {false, true})
    for (size_t i=0; i<depths.size(); ++i) {
        cascades.viewDepthRow.w = depths[i];
        const auto measured = raster(forwardPath,0,0.5f);
        if (std::abs(measured.x - expected[i]*singleDirectional.x) > 0.001f)
            std::cerr << "CSM path=" << (forwardPath ? "forward" : "deferred") << " depth=" << depths[i] << "\n";
        Close(measured, expected[i]*singleDirectional, 0.001f, "CSM selection, blending or atlas bleed");
    }
    cascades.atlasUV[3] = cascades.atlasUV[2]; // blocked last tile fades to fully lit
    cascades.viewDepthRow.w = 7.9f;
    Close(raster(false,0,0.5f), 1.5f*singleDirectional, 0.001f, "CSM distance fade");
    cascades = {};
    lights = {sun};
    Close(raster(false,0,0.5f), singleDirectional, 0.001f, "CSM disabled after graph rebuild");
    // Grazing 65-degree sloped receiver rasterized into a real CSM depth atlas must not self-shadow,
    // while an actual occluder in front of it must still cast a full shadow.
    {
        constexpr int slopeTile = 256;
        constexpr int slopeAtlas = slopeTile * 2;
        const glm::mat4 slopeView = glm::lookAtRH(glm::vec3(0, 0, 2), glm::vec3(0, 0, 0), glm::vec3(0, 1, 0));
        const glm::mat4 slopeProj = glm::perspectiveRH_ZO(glm::radians(45.f), 16.f / 9.f, 300.f, 0.1f);
        auto slopeCSM = DirectionalCSM::Fit(slopeView, slopeProj, 0.1f, 50.f, {0, 0, -1}, slopeTile, 40.f);
        for (int i = 0; i < 4; ++i)
            slopeCSM.atlasUV[i] = {0.5f, 0.5f, 0.5f * (i % 2), 0.5f * (i / 2)};

        glm::vec3 slopeN = glm::normalize(glm::vec3(std::sin(glm::radians(65.f)), 0.f, std::cos(glm::radians(65.f))));
        const glm::vec3 t1(0.f, 1.f, 0.f);
        const glm::vec3 t2 = glm::normalize(glm::cross(slopeN, t1));
        const float half = 2.0f;
        const glm::vec3 p0 = -half * t1 - half * t2;
        const glm::vec3 p1 =  half * t1 - half * t2;
        const glm::vec3 p2 =  half * t1 + half * t2;
        const glm::vec3 p3 = -half * t1 + half * t2;
        glm::vec3 slopeQuad[6] = {p0, p1, p2, p0, p2, p3};
        glm::vec3 blockerQuad[6] = {
            {-1,-1,0.5f}, {1,-1,0.5f}, {1,1,0.5f},
            {-1,-1,0.5f}, {1, 1,0.5f}, {-1,1,0.5f}
        };

        const GLuint shadowProg = Program("res/shaders/ShadowMapDepth.shader");
        GLuint sfbo = 0, sdepth = 0, svao = 0, svbo = 0, svp = 0;
        glGenFramebuffers(1, &sfbo);
        glGenTextures(1, &sdepth);
        glBindTexture(GL_TEXTURE_2D, sdepth);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT32F, slopeAtlas, slopeAtlas);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, sdepth, 0);
        glDrawBuffer(GL_NONE); glReadBuffer(GL_NONE);
        Require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "CSM slope depth FBO");

        glGenVertexArrays(1, &svao); glBindVertexArray(svao);
        glGenBuffers(1, &svbo); glBindBuffer(GL_ARRAY_BUFFER, svbo);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
        glGenBuffers(1, &svp); glBindBuffer(GL_UNIFORM_BUFFER, svp);

        auto drawSlope = [&](const glm::mat4& vp, bool withBlocker) {
            glUseProgram(shadowProg);
            glUniformMatrix4fv(glGetUniformLocation(shadowProg, "pc.model"), 1, GL_FALSE, &identity[0][0]);
            glBindVertexArray(svao);
            glBindBufferBase(GL_UNIFORM_BUFFER, 0, svp);
            glBufferData(GL_UNIFORM_BUFFER, sizeof(vp), &vp, GL_DYNAMIC_DRAW);
            glBindBuffer(GL_ARRAY_BUFFER, svbo);
            glBufferData(GL_ARRAY_BUFFER, sizeof(slopeQuad), slopeQuad, GL_DYNAMIC_DRAW);
            glDrawArrays(GL_TRIANGLES, 0, 6);
            if (withBlocker) {
                glBufferData(GL_ARRAY_BUFFER, sizeof(blockerQuad), blockerQuad, GL_DYNAMIC_DRAW);
                glDrawArrays(GL_TRIANGLES, 0, 6);
            }
        };
        auto renderSlopeAtlas = [&](bool withBlocker) {
            glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
            glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS);
            glClearDepth(1.0); glClear(GL_DEPTH_BUFFER_BIT);
            glEnable(GL_SCISSOR_TEST);
            for (int i = 0; i < 4; ++i) {
                const int ox = (i % 2) * slopeTile, oy = (i / 2) * slopeTile;
                glViewport(ox, oy, slopeTile, slopeTile);
                glScissor(ox, oy, slopeTile, slopeTile);
                drawSlope(slopeCSM.viewProj[i], withBlocker);
            }
            glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glViewport(0, 0, 1, 1);
            glBindVertexArray(vao);
        };

        glm::mat4 receiverInvVP = invVP;
        glm::vec3 receiverEye(0, 0, 1);
        auto evalSlopeDeferred = [&](bool shadowed, glm::vec2 uv = glm::vec2(0.5f), float depth = 0.5f) {
            auto l = directional; l.params.w = shadowed ? 1.f : 0.f;
            lights = {l};
            upload(3, GL_SHADER_STORAGE_BUFFER, 1, lights.data(), lights.size() * sizeof(LightData));
            glVertexAttrib2f(1, uv.x, uv.y);
            setTexture(inputs[0], glm::vec4(slopeN, 0.f), 10);
            setTexture(inputs[1], glm::vec4(base, 1.f), 11);
            setTexture(inputs[2], {0.f, 0.5f, 0.f, 0.f}, 12);
            setTexture(inputs[3], glm::vec4(depth), 13);
            setTexture(inputs[4], glm::vec4(0.f), 14);
            setTexture(inputs[5], glm::vec4(0.f), 15);
            std::array<float, 52> data{};
            std::memcpy(data.data(), &receiverInvVP, sizeof(receiverInvVP));
            std::memcpy(data.data() + 32, &receiverEye, sizeof(receiverEye));
            data[42] = 1.f;
            upload(4, GL_UNIFORM_BUFFER, 0, data.data(), sizeof(data));
            upload(7, GL_UNIFORM_BUFFER, 6, &slopeCSM, sizeof(slopeCSM));
            glActiveTexture(GL_TEXTURE20); glBindTexture(GL_TEXTURE_2D, sdepth);
            glUseProgram(deferred);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glm::vec4 c; glReadBuffer(GL_COLOR_ATTACHMENT0); glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, &c[0]);
            return glm::vec3(c);
        };

        renderSlopeAtlas(false);
        const glm::vec3 unshadowedSlope = evalSlopeDeferred(false);
        const glm::vec3 selfShadowedSlope = evalSlopeDeferred(true);
        Close(selfShadowedSlope, unshadowedSlope, 0.001f, "CSM 65-deg slope self-shadow acne");

        renderSlopeAtlas(true);
        const glm::vec3 blockedSlope = evalSlopeDeferred(true);
        Close(blockedSlope, glm::vec3(0.f), 0.001f, "CSM occluder shadow on sloped receiver");

        // A parallel blocker closer than the old multi-texel normal offset.
        for (int i = 0; i < 6; ++i)
            blockerQuad[i] = slopeQuad[i] + glm::vec3(0, 0, 0.03f);
        renderSlopeAtlas(true);
        Close(evalSlopeDeferred(true), glm::vec3(0.f), 0.001f, "CSM close parallel blocker");

        // A receiver beyond the old fixed 50-unit cutoff must still sample the atlas.
        slopeCSM = DirectionalCSM::FitCamera(glm::lookAtRH(glm::vec3(0,0,150), glm::vec3(0), glm::vec3(0,1,0)),
            glm::perspectiveRH_ZO(glm::radians(45.f), 1.2f, 1000.f, 0.1f), 0.1f, 1000.f, {0,0,-1}, slopeTile, 0.f);
        for (int i = 0; i < 4; ++i)
            slopeCSM.atlasUV[i] = {0.5f, 0.5f, 0.5f * (i % 2), 0.5f * (i / 2)};
        for (int i = 0; i < 6; ++i)
            blockerQuad[i] = 40.f * slopeQuad[i] + glm::vec3(0, 0, 250);
        renderSlopeAtlas(true);
        Close(evalSlopeDeferred(true), glm::vec3(0.f), 0.001f, "CSM distant indoor receiver");

        // Render a tilted wall into the reversed-Z camera buffer. The CSM stays standard Z.
        constexpr int pixels = 32;
        const auto projection = glm::perspectiveRH_ZO(glm::radians(1.2f), 1.f, 1000.f, 0.1f);
        receiverInvVP = glm::inverse(projection);
        receiverEye = glm::vec3(0);
        const glm::vec2 tilt(0.25f, 0.125f);
        slopeN = glm::normalize(glm::vec3(tilt, 1.f));
        const glm::vec2 corners[] = {{-4,-4}, {4,-4}, {4,4}, {-4,-4}, {4,4}, {-4,4}};
        for (int i = 0; i < 6; ++i) {
            slopeQuad[i] = glm::vec3(corners[i], -300.f - glm::dot(tilt, corners[i]));
            blockerQuad[i] = slopeQuad[i] + glm::vec3(0, 0, 0.5f);
        }
        // Keep the whole row in cascade 3, outside the blend region.
        slopeCSM.farDepth = {10, 50, 200, 1000};
        slopeCSM.blendStart = {9, 46, 185, 920};
        slopeCSM.viewDepthRow = {0, 0, -1, 0};
        slopeCSM.viewProj[3] = glm::orthoRH_ZO(-4.f, 4.f, -4.f, 4.f, 290.f, 310.f);

        GLuint cameraDepth;
        glGenTextures(1, &cameraDepth);
        glBindTexture(GL_TEXTURE_2D, cameraDepth);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH32F_STENCIL8, pixels, pixels);
        glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, cameraDepth, 0);
        Require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "CSM camera D32F FBO");
        glViewport(0, 0, pixels, pixels);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_GREATER);
        glClearDepth(0.0); glClear(GL_DEPTH_BUFFER_BIT);
        drawSlope(projection, false);
        std::array<float, pixels> row{};
        glReadPixels(0, pixels / 2, pixels, 1, GL_DEPTH_COMPONENT, GL_FLOAT, row.data());
        glDisable(GL_DEPTH_TEST);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, sdepth, 0);
        glDeleteTextures(1, &cameraDepth);
        // At z=300 one D24 step spans ~0.054 world units. Require a reconstruction
        // error below 1% of that step for every rasterized sample.
        float maxWallError = 0.f;
        for (int x = 0; x < pixels; ++x) {
            Require(row[x] > 0.f && (x == 0 || row[x] < row[x-1]), "CSM reversed-Z wall depth order");
            const glm::vec2 uv = (glm::vec2(x, pixels / 2) + 0.5f) / float(pixels);
            const auto p = receiverInvVP * glm::vec4(uv * 2.f - 1.f, row[x], 1.f);
            const auto world = glm::vec3(p) / p.w;
            const float error = std::abs(world.z + 300.f + glm::dot(tilt, glm::vec2(world)));
            Require(error < 0.0005f, "CSM reversed-Z D32F far wall precision");
            maxWallError = std::max(maxWallError, error);
        }
        std::cout << "Reversed-Z D32F far wall max error = " << maxWallError << "\n";

        // Replay each pixel with its own screen UV in the one-pixel deferred fixture.
        for (bool blocked : {false, true}) {
            renderSlopeAtlas(blocked);
            for (int x = 0; x < pixels; ++x) {
                const glm::vec2 uv = (glm::vec2(x, pixels / 2) + 0.5f) / float(pixels);
                const auto reference = evalSlopeDeferred(false, uv, row[x]);
                Require(reference.r > 0.1f, "CSM far wall reference is dark");
                Close(evalSlopeDeferred(true, uv, row[x]), blocked ? glm::vec3(0) : reference, 0.001f,
                    blocked ? "CSM far wall blocker" : "CSM far wall D32F self-shadow acne");
            }
        }

        glDeleteBuffers(1, &svp); glDeleteBuffers(1, &svbo); glDeleteVertexArrays(1, &svao);
        glDeleteFramebuffers(1, &sfbo); glDeleteTextures(1, &sdepth); glDeleteProgram(shadowProg);
    }
    // Local light (Spot & Point) shadow atlas sampling: sloped receiver stays unshadowed,
    // real occluder casts shadow, and unshadowed lights remain unaffected (forward & deferred).
    {
        constexpr int ltile = 128;
        constexpr int latlas = ltile * 4;
        const GLuint shadowProg = Program("res/shaders/ShadowMapDepth.shader");
        GLuint lfbo = 0, ldepth = 0, lvao = 0, lvbo = 0, lvp = 0;
        glGenFramebuffers(1, &lfbo);
        glGenTextures(1, &ldepth);
        glBindTexture(GL_TEXTURE_2D, ldepth);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT32F, latlas, latlas);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, lfbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, ldepth, 0);
        glDrawBuffer(GL_NONE); glReadBuffer(GL_NONE);
        Require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "Local shadow depth FBO");

        glGenVertexArrays(1, &lvao); glBindVertexArray(lvao);
        glGenBuffers(1, &lvbo); glBindBuffer(GL_ARRAY_BUFFER, lvbo);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
        glGenBuffers(1, &lvp); glBindBuffer(GL_UNIFORM_BUFFER, lvp);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glViewport(0, 0, 1, 1);
        glBindVertexArray(vao);

        LightData testSpot = spot;
        testSpot.position = {0.f, 0.f, 2.f, 2.f};
        testSpot.direction = {0.f, 0.f, -1.f, 0.f};
        testSpot.params = {8.f, 2.f, 20.f, 35.f};

        LightData testPoint = point;
        testPoint.position = {0.f, 0.f, 2.f, 1.f};
        testPoint.params = {8.f, 2.f, 0.f, 0.f};

        // Slot 0 = Spot, Slots 1..6 = Point (+X,-X,+Y,-Y,+Z,-Z)
        std::array<glm::mat4, 7> vps{};
        vps[0] = glm::perspectiveRH_ZO(glm::radians(70.f), 1.f, 0.1f, 8.f) *
                 glm::lookAt(glm::vec3(0, 0, 2), glm::vec3(0, 0, 1), glm::vec3(0, 1, 0));
        const glm::vec3 dirs[6] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
        const glm::vec3 ups[6]  = {{0,1,0},{0,1,0},{0,0,-1},{0,0,1},{0,1,0},{0,1,0}};
        const glm::mat4 pProj = glm::perspectiveRH_ZO(glm::radians(90.f), 1.f, 0.1f, 8.f);
        for (int f = 0; f < 6; ++f)
            vps[1 + f] = pProj * glm::lookAt(glm::vec3(0, 0, 2), glm::vec3(0, 0, 2) + dirs[f], ups[f]);

        const glm::vec3 receiverQuad[6] = {
            {-2,-2,0},{2,-2,0},{2,2,0}, {-2,-2,0},{2,2,0},{-2,2,0}
        };
        const glm::vec3 occluderQuad[6] = {
            {-1,-1,1},{1,-1,1},{1,1,1}, {-1,-1,1},{1,1,1},{-1,1,1}
        };

        auto renderLocalAtlas = [&](bool withOccluder) {
            glBindFramebuffer(GL_FRAMEBUFFER, lfbo);
            glUseProgram(shadowProg);
            glUniformMatrix4fv(glGetUniformLocation(shadowProg, "pc.model"), 1, GL_FALSE, &identity[0][0]);
            glBindVertexArray(lvao);
            glBindBufferBase(GL_UNIFORM_BUFFER, 0, lvp);
            glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS);
            glClearDepth(1.0); glClear(GL_DEPTH_BUFFER_BIT);
            glEnable(GL_SCISSOR_TEST);
            for (int s = 0; s < 7; ++s) {
                const int ox = (s % 4) * ltile, oy = (s / 4) * ltile;
                glViewport(ox, oy, ltile, ltile);
                glScissor(ox, oy, ltile, ltile);
                glBindBuffer(GL_UNIFORM_BUFFER, lvp);
                glBufferData(GL_UNIFORM_BUFFER, sizeof(glm::mat4), &vps[s], GL_DYNAMIC_DRAW);
                glBindBuffer(GL_ARRAY_BUFFER, lvbo);
                glBufferData(GL_ARRAY_BUFFER, sizeof(receiverQuad), receiverQuad, GL_DYNAMIC_DRAW);
                glDrawArrays(GL_TRIANGLES, 0, 6);
                if (withOccluder) {
                    glBufferData(GL_ARRAY_BUFFER, sizeof(occluderQuad), occluderQuad, GL_DYNAMIC_DRAW);
                    glDrawArrays(GL_TRIANGLES, 0, 6);
                }
            }
            glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glViewport(0, 0, 1, 1);
            glBindVertexArray(vao);
        };

        localShadowAtlas = ldepth;
        for (int s = 0; s < 7; ++s) {
            localShadows.viewProj[s] = vps[s];
            localShadows.atlasUV[s] = {0.25f, 0.25f, 0.25f * (s % 4), 0.25f * (s / 4)};
        }

        // Unshadowed references (slotCount = 0)
        localShadows.slotCount = glm::ivec4(0);
        lights = {testSpot};
        const glm::vec3 spotRef = raster(false, 0, 0.5f);
        lights = {testPoint};
        const glm::vec3 pointRef = raster(false, 0, 0.5f);

        // Enable local shadow slots: light 0 -> spot (slot 0), light 1 -> point (slot 1), light 2 -> unshadowed (-1)
        localShadows.slotCount = glm::ivec4(7, 0, 0, 0);
        localShadows.lightShadowSlot[0] = glm::ivec4(0, 1, -1, -1);

        renderLocalAtlas(false);
        for (bool isFwd : {false, true}) {
            lights = {testSpot, testPoint, testSpot};
            Close(raster(isFwd, 0, 0.5f), 2.f * spotRef + pointRef, 0.002f, "Local spot/point self-shadow");
        }

        renderLocalAtlas(true);
        for (bool isFwd : {false, true}) {
            lights = {testSpot, testPoint, testSpot};
            // Light 0 (spot) & Light 1 (point) are occluded; Light 2 (unshadowed spot) still illuminates.
            Close(raster(isFwd, 0, 0.5f), spotRef, 0.002f, "Local spot/point occluder shadow");
        }

        // Rectangles and disks use the six center projections starting at slot 1.
        for (auto emitter : {area, disk}) {
            emitter.position = {0, 0, 2, 3};
            lights = {emitter};
            localShadows.lightShadowSlot[0].x = -1;
            const auto reference = raster(false, 0, 0.5f);
            Require(reference.x > 0.01f, "Area reference is dark");
            localShadows.lightShadowSlot[0].x = 1;
            renderLocalAtlas(false);
            for (bool isFwd : {false, true})
                Close(raster(isFwd, 0, 0.5f), reference, 0.002f, "Area self-shadow");
            renderLocalAtlas(true);
            for (bool isFwd : {false, true})
                Close(raster(isFwd, 0, 0.5f), glm::vec3(0), 0.002f, "Area occluder shadow");
        }

        localShadows = {};
        for (auto& v : localShadows.lightShadowSlot) v = glm::ivec4(-1);
        localShadowAtlas = white;
        glDeleteBuffers(1, &lvp); glDeleteBuffers(1, &lvbo); glDeleteVertexArrays(1, &lvao);
        glDeleteFramebuffers(1, &lfbo); glDeleteTextures(1, &ldepth); glDeleteProgram(shadowProg);
    }
    lights={directional};lights[0].color.w=100;
    GLuint hdr=Texture(GL_RGBA16F);glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,hdr,0);
    auto bright=raster(true,0,0.5f);Require(bright.x>1,"Forward HDR clipped");Close(bright,trace(0,0.5f,1),0.001f,"Forward HDR precision");
    // Restore RGBA32F FBO target for solid-angle light consistency tests.
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,color,0);
    LightData sunDisk=directional; sunDisk.params.x=5.0f;
    LightData spherePoint=point; spherePoint.position={0.2f,0.1f,2,1}; spherePoint.direction.w=0.4f;
    LightData sphereSpot=spot; sphereSpot.position={0.2f,0.1f,2,2}; sphereSpot.direction.w=0.35f;
    for(auto light:{sunDisk,spherePoint,sphereSpot})
    for(float rough:{0.0f,0.2f,0.5f,1.0f})
    for(float metallic:{0.0f,0.5f,1.0f}) {
        lights={light};
        auto a=raster(true,metallic,rough),b=raster(false,metallic,rough);
        auto c=trace(metallic,rough,65536);
        Close(a,b,0.0001f,"Solid-angle forward/deferred");
        Close(a,c,0.04f,"Solid-angle raster/PT direct");
        ++cases;
    }
    // Independent CPU solid-angle reference integral for an off-axis sphere point light (grazing specular edge).
    {
        LightData grazingSphere=point; grazingSphere.direction.w=0.4f;
        lights={grazingSphere};
        const glm::dvec3 center(0.4, 0.2, 2.0);
        const double d = glm::length(center), r = 0.4;
        const glm::dvec3 axis = center / d;
        const double sin2Max = (r * r) / (d * d);
        const double cosMax = std::sqrt(1.0 - sin2Max);
        const double oneMinusCosMax = sin2Max / (1.0 + cosMax);
        const double f = std::max(0.0, 1.0 - std::pow(d / 8.0, 4.0));
        const double atten = std::pow((f * f) / (d * d + 1.0), 2.0);
        const glm::dvec3 baseRad = glm::dvec3(1.0, 0.7, 0.3) * 2.0 * atten;
        const glm::dvec3 ref = std::abs(axis.y) < 0.999 ? glm::dvec3(0, 1, 0) : glm::dvec3(1, 0, 0);
        const glm::dvec3 tAxis = glm::normalize(glm::cross(ref, axis));
        const glm::dvec3 bAxis = glm::cross(axis, tAxis);
        for (float rough : {0.0f, 0.3f}) {
            glm::dvec3 cpuRef(0);
            const int nTheta = 128, nPhi = 128;
            for (int it = 0; it < nTheta; ++it) {
                const double u = (it + 0.5) / nTheta;
                const double omc = u * oneMinusCosMax;
                const double cosT = 1.0 - omc;
                const double sinT = std::sqrt(std::max(0.0, omc * (2.0 - omc)));
                for (int ip = 0; ip < nPhi; ++ip) {
                    const double phi = 2.0 * 3.141592653589793 * (ip + 0.5) / nPhi;
                    const glm::dvec3 L = glm::normalize(tAxis * (sinT * std::cos(phi)) + bAxis * (sinT * std::sin(phi)) + axis * cosT);
                    cpuRef += glm::dvec3(GoldenBRDF(base, 1.0f, rough, glm::vec3(L))) * baseRad;
                }
            }
            cpuRef /= double(nTheta * nPhi);
            Close(trace(1.0f, rough, 65536), glm::vec3(cpuRef), 0.03f, "Grazing sphere PT vs CPU integral");
        }
    }
    // Small solid-angle limit must converge cleanly to punctual light (no float32 cancellation or double count).
    {
        LightData tinySun=directional; tinySun.params.x=0.02f;
        lights={directional}; auto pDir=trace(0.3f,0.4f,1);
        lights={tinySun}; Close(trace(0.3f,0.4f,4096),pDir,0.01f,"Tiny sun disk limit");
        LightData tinyPoint=point; tinyPoint.direction.w=0.002f;
        lights={point}; auto pPt=trace(0.3f,0.4f,1);
        lights={tinyPoint}; Close(trace(0.3f,0.4f,4096),pPt,0.01f,"Tiny sphere point limit");
        LightData tinySpot=spot; tinySpot.direction.w=0.002f;
        lights={spot}; auto pSp=trace(0.3f,0.4f,1);
        lights={tinySpot}; Close(trace(0.3f,0.4f,4096),pSp,0.01f,"Tiny sphere spot limit");
        // Shading point inside bulb (sourceRadius > centerDist) must stay finite and match raster/PT.
        LightData insideBulb=point; insideBulb.direction.w=5.0f;
        lights={insideBulb}; Close(raster(true,0.2f,0.5f),trace(0.2f,0.5f,65536),0.04f,"Point inside sphere bulb");
    }
    // White furnace test (multiscatter GGX energy conservation + VNDF at normal & grazing angles).
    {
        glm::vec3 savedBase = base;
        base = glm::vec3(1.0f);
        auto traceView = [&](float metallic, float rough, uint32_t samples, glm::vec3 viewDir) {
            std::array<uint32_t,52> data{}; upload(4,GL_UNIFORM_BUFFER,0,data.data(),sizeof(data));
            struct TestSurface {glm::vec4 baseMetal,positionRough,normal,view;glm::uvec4 config;};
            TestSurface test{glm::vec4(base,metallic),glm::vec4(0,0,0,rough),glm::vec4(0,0,1,0),glm::vec4(viewDir,0),
                glm::uvec4(samples,1,0,0)};
            upload(5,GL_UNIFORM_BUFFER,6,&test,sizeof(test));
            upload(6,GL_SHADER_STORAGE_BUFFER,7,nullptr,samples*sizeof(glm::vec4));
            glUseProgram(pt);glDispatchCompute((samples+63)/64,1,1);glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
            std::vector<glm::vec4> values(samples);glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[6]);
            glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,samples*sizeof(glm::vec4),values.data());
            glm::dvec3 sum(0);for(auto v:values) {Require(std::isfinite(v.x)&&std::isfinite(v.y)&&std::isfinite(v.z),"White furnace NaN/Inf");sum+=glm::dvec3(v);}
            return glm::vec3(sum/double(samples));
        };
        const glm::vec3 grazingV = glm::normalize(glm::vec3(0.95f, 0.0f, 0.312f));
        for (float rough : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f}) {
            Close(traceView(1.0f, rough, 131072, {0, 0, 1}), glm::vec3(1.0f), 0.025f, "White furnace normal");
            Close(traceView(1.0f, rough, 131072, grazingV), glm::vec3(1.0f), 0.035f, "White furnace grazing VNDF");
        }
        base = savedBase;
    }
    Require(glGetError()==GL_NO_ERROR,"GL error");
    std::cout<<"PASS: "<<cases<<" direct-light cases; max relative punctual error="<<maxPunctualError
        <<", area error="<<maxAreaError<<"; CSM frustum fit, four depth tiles, blend, PCF edges and per-light visibility; GL/Vulkan compile; Multiscatter GGX + VNDF white furnace, CPU reference, solid-angle/area MIS, metallic continuity, BSDF PDF, shadows, HDR\n";
    glfwDestroyWindow(window);glfwTerminate();return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;} }

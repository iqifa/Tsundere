#include <GL/glew.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include <cstring>
#include <array>
#include <initializer_list>
#include <vector>
#include <filesystem>
#include <stdexcept>
#include "Platform/ShaderCompiler.h"
#include "Debug/Debug.h"
#include <fstream>
#include <spdlog/sinks/stdout_color_sinks.h>

namespace Engine {
Ref<spdlog::logger> Log::s_CoreLogger;
Ref<spdlog::logger> Log::s_ClientLogger;
void Log::Init() { s_CoreLogger = spdlog::stderr_color_mt("shader-test"); }
void Log::CopyClientConsole(std::vector<ConsoleLine>&) {}
void Log::ClearClientConsole() {}
unsigned char* LoadImageSTB(const char*, int*, int*, int*, int, bool) { return nullptr; }
}

Ref<RHIShader> RHIShader::Create(const std::string&) { return {}; }
Ref<RHIShader> RHIShader::Create(const std::string&, const std::string&) { return {}; }
std::shared_mutex ShaderLibiray::s_Mutex;
std::unordered_map<std::string, Ref<RHIShader>> ShaderLibiray::m_Shaders;


static void Require(bool b, const char* message) { if (!b) throw std::runtime_error(message); }
static GLuint Program(const char* path) {
    auto c = CompileShaderFile(path, ShaderTarget::OpenGL);
    Require(c.Success, path);
    GLuint program = glCreateProgram();
    for (auto& [stage, source] : c.Glsl) {
        GLuint shader = glCreateShader(stage == ShaderStage::Vertex ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER);
        const char* text = source.c_str(); glShaderSource(shader, 1, &text, nullptr); glCompileShader(shader);
        GLint ok; glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok) { char log[8192]; glGetShaderInfoLog(shader, sizeof(log), nullptr, log); throw std::runtime_error(log); }
        glAttachShader(program, shader); glDeleteShader(shader);
    }
    glLinkProgram(program); GLint ok; glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) { char log[8192]; glGetProgramInfoLog(program, sizeof(log), nullptr, log); throw std::runtime_error(log); }
    return program;
}
static GLuint Texture(GLenum format, int w, int h, GLenum channels=GL_RGBA, const float* data=nullptr) {
    GLuint t; glGenTextures(1,&t); glBindTexture(GL_TEXTURE_2D,t);
    glTexImage2D(GL_TEXTURE_2D,0,format,w,h,0,channels,GL_FLOAT,data);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    return t;
}

// A flat interface at z=-1 seen through a 90 degree perspective camera.
// Red encodes the sampled U coordinate, green measures transmission.
static void TestWaterRefraction() {
    constexpr int width = 4096, height = 5, x = 3686;
    constexpr float u = (x + 0.5f) / width, sigma = 0.55f;
    const glm::vec3 normal(0,0,1);
    glm::vec3 p(2*u-1, 0, -1);
    const glm::mat4 vp = glm::perspectiveRH_ZO(glm::radians(90.f), 1.f, 10.f, 0.1f);
    const glm::mat4 identity(1);
    glm::mat4 camera[] = {vp, vp, vp};
    GLuint program = Program("res/shaders/Water.shader");
    glUseProgram(program);
    glUniformMatrix4fv(glGetUniformLocation(program, "pc.model"), 1, GL_FALSE, &identity[0][0]);
    GLuint vao, vbo, fbo, buffers[3];
    glGenVertexArrays(1,&vao); glBindVertexArray(vao);
    const float triangle[] = {-1,-1,-1, 3,-1,-1, -1,3,-1};
    glGenBuffers(1,&vbo); glBindBuffer(GL_ARRAY_BUFFER,vbo);
    glBufferData(GL_ARRAY_BUFFER,sizeof(triangle),triangle,GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,0,nullptr);
    glVertexAttrib3f(1,0,0,1);
    glGenBuffers(3,buffers);
    auto upload = [&](int binding, const void* data, size_t size) {
        glBindBuffer(GL_UNIFORM_BUFFER,buffers[binding-1]);
        glBufferData(GL_UNIFORM_BUFFER,size,data,GL_DYNAMIC_DRAW);
        glBindBufferBase(GL_UNIFORM_BUFFER,binding,buffers[binding-1]);
    };
    struct { glm::vec4 eye, sky; float time; int hasSky; glm::vec2 padding; }
        scene = {{}, {0.22f,0.57f,0.25f,0.75f}, 0, 0, {}};
    upload(1,&scene,sizeof(scene)); upload(2,camera,sizeof(camera));
    glGenFramebuffers(1,&fbo); glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    GLuint target = Texture(GL_RGBA32F,width,height);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,target,0);
    Require(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE,"Water framebuffer");
    glViewport(0,0,width,height);
    std::vector<glm::vec4> colors(width*height);
    for (int i=0;i<width*height;++i) colors[i] = {(i%width+0.5f)/width,1,0,1};
    // ShaderCompiler can remap samplers declared in includes for OpenGL.
    auto bindUnit = [&](const char* name) {
        GLint unit = -1;
        glGetUniformiv(program,glGetUniformLocation(program,name),&unit);
        Require(unit >= 0,"Missing scene sampler");
        glActiveTexture(GL_TEXTURE0+unit);
    };
    bindUnit("u_OpaqueColor");
    GLuint color = Texture(GL_RGBA32F,width,height,GL_RGBA,&colors[0].x);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    bindUnit("u_OpaqueDepth");
    GLuint depth = Texture(GL_DEPTH_COMPONENT32F,width,height,GL_DEPTH_COMPONENT);
    struct Light { glm::vec4 direction, color, positionType, params; };
    GLuint lights;
    glGenBuffers(1,&lights);
    auto setLights = [&](std::initializer_list<Light> values) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,lights);
        glBufferData(GL_SHADER_STORAGE_BUFFER,sizeof(Light)*values.size(),values.begin(),GL_DYNAMIC_DRAW);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,4,lights);
    };
    setLights({Light{}}); // Empty-scene sentinel.
    glm::vec2 reflected = glm::vec2(scene.sky) * scene.sky.w;
    auto draw = [&](float ior, float left, float split, float right, bool scatter = false) {
        const float material[12] = {0,scatter ? 0.f : sigma,0,ior, 0,scatter ? sigma : 0.f,0,0, 0,1,0,0};
        upload(3,material,sizeof(material));
        std::vector<float> depths(width*height);
        for (int i=0;i<width;++i) {
            float d = colors[i].x < split ? left : right;
            glm::vec4 clip = vp * glm::vec4(0,0,-1-d,1);
            for (int y=0;y<height;++y)
                depths[y*width+i] = clip.z / clip.w;
        }
        glTexSubImage2D(GL_TEXTURE_2D,0,0,0,width,height,GL_DEPTH_COMPONENT,GL_FLOAT,depths.data());
        glDrawArrays(GL_TRIANGLES,0,3);
        glm::vec4 pixel;
        glReadPixels(x,height/2,1,1,GL_RGBA,GL_FLOAT,&pixel);
        Require(glGetError()==GL_NO_ERROR,"Water draw/readback GL error");
        const float ci = -glm::normalize(p).z, ct = std::sqrt(1-(1-ci*ci)/(ior*ior));
        const float rs = (ci-ior*ct)/(ci+ior*ct), rp = (ior*ci-ct)/(ior*ci+ct);
        const float F = (rs*rs+rp*rp)*0.5f;
        return (glm::vec2(pixel)-F*reflected)*(ior*ior)/(1-F);
    };
    // Before TAA the mesh, color ramp and depth share the jittered camera.
    // Compare the projected Snell hit at a fixed pixel for both jitter signs.
    for (float shift : {-0.4375f,0.375f,0.0f}) {
        const glm::vec2 jitter(shift/width,-shift/height);
        camera[0] = vp;
        camera[0][2][0] -= 2*jitter.x;
        camera[0][2][1] -= 2*jitter.y;
        p = {2*(u-jitter.x)-1, -2*jitter.y, -1};
        upload(2,camera,sizeof(camera));
        for (float ior : {1.001f,1.33f,1.5f}) {
            auto ray = glm::refract(glm::normalize(p),normal,1/ior);
            auto hit = camera[0] * glm::vec4(p-ray*(1.2f/ray.z),1);
            auto sample = draw(ior,1.2f,1,1.2f);
            Require(std::abs(sample.x-(0.5f+0.5f*hit.x/hit.w)) < 0.5f/width,"Water Snell offset on jittered grid");
            Require(std::abs(sample.y-std::exp(sigma*1.2f/ray.z)) < 0.001f,"Water absorption distance");
        }
    }
    // Move the bottom down only at the attenuated sample. Absorption must
    // follow this second depth, while the first depth still controls the UV.
    auto shallow = draw(1.33f,0.02f,1,0.02f);
    auto step = draw(1.33f,0.02f,u-0.002f,1.2f);
    auto ray = glm::refract(glm::normalize(p),normal,1/1.33f);
    float deepTransmission = std::exp(sigma*1.2f/ray.z);
    Require(shallow.x < u && shallow.x > u-0.002f && shallow.y > 0.98f,"Water contact fade");
    Require(std::abs(step.x-shallow.x) < 0.5f/width && std::abs(step.y-deepTransmission) < 0.001f,
            "Water final UV depth");
    auto edge = draw(1.33f,0.05f,u-0.02f,1.2f);
    Require(edge.x > u-0.02f && edge.x < u && std::abs(edge.y-deepTransmission) < 0.001f,
            "Water silhouette fallback");

    // The light path ends at a submerged emitter or crosses one interface.
    const auto unlit = draw(1.33f,1.2f,1,1.2f);
    const float through = 1.0f - std::pow((1.33f-1)/(1.33f+1),2.0f);
    Light sun{{0,0,-1,0},{1,1,1,1},{},{}};
    setLights({sun});
    const auto above = draw(1.33f,1.2f,1,1.2f);
    Require(glm::length(above-unlit*glm::vec2(through,through*std::exp(-sigma*1.2f))) < 0.001f,
            "Water light path from air");
    auto scattered = draw(1.33f,1.2f,1,1.2f,true);
    Require(std::abs(scattered.y-(above.y+1-deepTransmission)) < 0.001f,
            "Water light loss must not attenuate in-scattering");
    const glm::vec3 receiver = p-ray*(1.2f/ray.z);
    // Both emitter shapes use their center. The portion in air adds no absorption.
    for (float shape : {0.f,1.f}) {
        Light area{{0,0,-1,0},{1,1,1,1},{receiver+glm::vec3(0,0,2),3},{2,2,shape,0}};
        setLights({area});
        Require(glm::length(draw(1.33f,1.2f,1,1.2f)-above) < 0.001f,"Water area light crossing");
    }
    Light bulb{{},{1,1,1,1},{receiver+glm::vec3(0,0,0.5f),1},{4,1,0,0}};
    setLights({bulb});
    const auto below = draw(1.33f,1.2f,1,1.2f);
    Require(glm::length(below-unlit*glm::vec2(1,std::exp(-sigma*0.5f))) < 0.001f,
            "Water submerged source should not cross the interface");
    setLights({sun,bulb});
    const float cutoff = 1.f - std::pow(0.5f/4.f,4.f);
    const float weight = cutoff*cutoff/1.25f;
    Require(glm::length(draw(1.33f,1.2f,1,1.2f)-(above+weight*below)/(1+weight)) < 0.001f,
            "Water mixed light attenuation");
    Light spot = bulb;
    spot.positionType.w = 2;
    spot.direction = {0,0,1,0};
    spot.params = {4,1,10,20};
    setLights({spot});
    Require(glm::length(draw(1.33f,1.2f,1,1.2f)-unlit) < 0.001f,"Water outside spotlight cone");
    // Different colors must not share a single luminance-weighted depth.
    sun.color = {1,0,0,1};
    bulb.color = {0,1,0,1};
    setLights({sun,bulb});
    auto both = draw(1.33f,1.2f,1,1.2f);
    Require(glm::length(both-glm::vec2(above.x,below.y)) < 0.001f,"Water colored light weights");
    setLights({Light{}});

    // Simulate TAA leaking a foreground color onto the first background texel.
    // Keep the deeper hit and its absorption, but avoid that contaminated color.
    auto floor = draw(1.33f,1.2f,1,1.2f);
    int boundary = int(floor.x * width);
    const float contaminated[] = {0,0,0,1};
    bindUnit("u_OpaqueColor");
    glTexSubImage2D(GL_TEXTURE_2D,0,boundary,height/2,1,1,GL_RGBA,GL_FLOAT,contaminated);
    bindUnit("u_OpaqueDepth");
    auto resolved = draw(1.33f,0.05f,float(boundary)/width,1.2f);
    Require(std::abs(resolved.x-floor.x) < 2.5f/width && std::abs(resolved.y-deepTransmission) < 0.001f,
            "Water foreground color leakage");
    // A reflected miss samples the same sRGB cubemap and intensity as PT.
    GLuint sky;
    bindUnit("u_SceneSky");
    glGenTextures(1,&sky); glBindTexture(GL_TEXTURE_CUBE_MAP,sky);
    const unsigned char texel[]={128,64,192,255};
    for(int face=0;face<6;++face)
        glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X+face,0,GL_RGBA8,1,1,0,GL_RGBA,GL_UNSIGNED_BYTE,texel);
    glTexParameteri(GL_TEXTURE_CUBE_MAP,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    scene.hasSky=1;
    scene.sky.w=2.0f;
    upload(1,&scene,sizeof(scene));
    reflected = glm::vec2(0.2158605f,0.05126946f)*scene.sky.w;
    bindUnit("u_OpaqueDepth");
    const auto cube = draw(1.33f,0.02f,1,0.02f);
    Require(glm::length(cube-shallow)<0.0001f,"Water reflection cubemap and environment intensity");
    glDeleteTextures(1,&sky);
    glDeleteBuffers(1,&lights);
    const GLuint textures[] = {color,depth,target};
    glDeleteTextures(3,textures); glDeleteFramebuffers(1,&fbo);
    glDeleteBuffers(3,buffers); glDeleteBuffers(1,&vbo); glDeleteVertexArrays(1,&vao);
    glDeleteProgram(program); glActiveTexture(GL_TEXTURE0);
}

int main() {
try {
    Engine::Log::Init();
    for (auto target : {ShaderTarget::OpenGL, ShaderTarget::Vulkan})
    {
        for (auto path : {"res/shaders/TAA.shader", "res/shaders/Transparent.shader"})
            Require(CompileShaderFile(path, target).Success, path);
        const auto water = CompileShaderFile("res/shaders/Water.shader", target);
        const auto& reflection = water.Reflection;
        Require(water.Success && reflection.Transparent && reflection.Water, "Water render queue");
        const auto* frame = reflection.FindUniformBlock(1);
        const auto* camera = reflection.FindUniformBlock(2);
        const auto* lighting = reflection.FindStorageBlock(4);
        Require(!reflection.FindStorageBlock(8) && lighting && lighting->Name=="ForwardLocalLights" &&
            lighting->Members.size()==1 && lighting->Members[0].ArrayStride==64, "Water light buffer layout");
        Require(frame && frame->Size == 48 && camera && camera->Size == 192 &&
            reflection.PushConstants.size() == 1 && reflection.PushConstants.front().Size == 128,
            "Water forward mesh interface");
    }
    Require(glfwInit(), "GLFW init");
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4); glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
    auto* window = glfwCreateWindow(8,8,"TAA depth tests",nullptr,nullptr);
    Require(window, "GL context"); glfwMakeContextCurrent(window);
    glewExperimental=GL_TRUE; Require(glewInit()==GLEW_OK,"GLEW"); glGetError();
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    TestWaterRefraction();
    GLuint program=Program("res/shaders/TAA.shader"); glUseProgram(program);
    GLuint vao,vbo,ubo,fbo; glGenVertexArrays(1,&vao); glBindVertexArray(vao);
    float vertices[]={-1,-1,0,0, 3,-1,2,0, -1,3,0,2};
    glGenBuffers(1,&vbo); glBindBuffer(GL_ARRAY_BUFFER,vbo);
    glBufferData(GL_ARRAY_BUFFER,sizeof(vertices),vertices,GL_STATIC_DRAW);
    for(int i=0;i<2;++i) { glEnableVertexAttribArray(i); glVertexAttribPointer(i,2,GL_FLOAT,GL_FALSE,4*sizeof(float),(void*)(i*2*sizeof(float))); }
    std::array<float,8*8*4> colors{};
    std::array<float,8*8> depths{};
    for(int y=0;y<8;++y) for(int x=0;x<8;++x) {
        int p=y*8+x; colors[p*4]=float(x)/8; colors[p*4+3]=1;
        depths[p]=(x<4?0.75f:0.0f);
    }
    GLuint source=Texture(GL_RGBA32F,8,8,GL_RGBA,colors.data());
    // Motion at the closest edge reprojects the adjacent sky pixel offscreen.
    std::array<float,8*8*4> motion{};
    for(int y=0;y<8;++y) motion[(y*8+3)*4]=2.f;
    GLuint velocity=Texture(GL_RGBA32F,8,8,GL_RGBA,motion.data());
    GLuint depth=Texture(GL_DEPTH_COMPONENT32F,8,8,GL_DEPTH_COMPONENT,depths.data());
    GLuint output=Texture(GL_RGBA32F,8,8);
    GLuint outputDepth; glGenTextures(1,&outputDepth); glBindTexture(GL_TEXTURE_2D,outputDepth);
    glTexStorage2D(GL_TEXTURE_2D,1,GL_DEPTH32F_STENCIL8,8,8);
    glGenFramebuffers(1,&fbo); glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,output,0);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_TEXTURE_2D,outputDepth,0);
    Require(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE,"TAA framebuffer");
    GLuint inputs[]={source,source,velocity,depth};
    for(int i=0;i<4;++i) {glActiveTexture(GL_TEXTURE10+i); glBindTexture(GL_TEXTURE_2D,inputs[i]);}
    glGenBuffers(1,&ubo); glBindBuffer(GL_UNIFORM_BUFFER,ubo); glBindBufferBase(GL_UNIFORM_BUFFER,0,ubo);
    glViewport(0,0,8,8); glEnable(GL_DEPTH_TEST); glDepthFunc(GL_ALWAYS); glDepthMask(GL_TRUE);
    glClearDepth(0.0); glClear(GL_DEPTH_BUFFER_BIT);
    // Signed offsets cross a silhouette; zero verifies the unjittered grid.
    for(float jitter : {-0.75f,0.0f,0.75f}) {
        std::array<float,36> params{};
        for(int i=0;i<4;++i) {params[i*5]=1; params[16+i*5]=1;}
        params[32]=jitter/8;
        glBufferData(GL_UNIFORM_BUFFER,sizeof(params),params.data(),GL_DYNAMIC_DRAW);
        glDrawArrays(GL_TRIANGLES,0,3);
        std::array<float,8*8> actualDepth{};
        std::array<float,8*8*4> actualColor{};
        glReadPixels(0,0,8,8,GL_DEPTH_COMPONENT,GL_FLOAT,actualDepth.data());
        glReadPixels(0,0,8,8,GL_RGBA,GL_FLOAT,actualColor.data());
        for(int x=1;x<7;++x) {
            int sx=int(std::floor(float(x)+0.5f+jitter));
            Require(std::abs(actualDepth[3*8+x]-depths[3*8+sx])<1e-5f,"Stable depth sampled at wrong jitter offset");
            Require(std::abs(actualColor[(3*8+x)*4]-float(sx)/8)<1e-5f,"Color/depth grids disagree");
        }
        Require(glGetError()==GL_NO_ERROR,"TAA draw/readback GL error");
    }
    // Water can cover a pixel without writing opaque depth. It should accumulate
    // color history, while the uncovered sky must stay empty for SkyboxPass.
    auto previous=colors;
    for(int i=0;i<8*8;++i) previous[i*4]+=0.05f;
    glActiveTexture(GL_TEXTURE11);
    GLuint history=Texture(GL_RGBA32F,8,8,GL_RGBA,previous.data());
    glBindTexture(GL_TEXTURE_2D,history);
    std::array<float,36> params{};
    const int valid=1;
    std::memcpy(&params[34],&valid,sizeof(valid));
    glBufferData(GL_UNIFORM_BUFFER,sizeof(params),params.data(),GL_DYNAMIC_DRAW);
    for(float coverage : {1.0f,0.0f}) {
        constexpr int p=(3*8+5)*4;
        colors[p+3]=coverage;
        glActiveTexture(GL_TEXTURE10);
        glBindTexture(GL_TEXTURE_2D,source);
        glTexSubImage2D(GL_TEXTURE_2D,0,0,0,8,8,GL_RGBA,GL_FLOAT,colors.data());
        glDrawArrays(GL_TRIANGLES,0,3);
        float result[4]{}, depthAtWater=0;
        glReadPixels(5,3,1,1,GL_RGBA,GL_FLOAT,result);
        glReadPixels(5,3,1,1,GL_DEPTH_COMPONENT,GL_FLOAT,&depthAtWater);
        Require(depthAtWater==0.0f && result[3]==coverage,"TAA changed sky depth or water coverage");
        if(coverage>0.0f)
            Require(result[0]>colors[p]+0.01f && result[0]<=previous[p]+1e-5f,"TAA skipped water over clear depth");
        else
            Require(std::abs(result[0]-colors[p])<1e-5f,"Uncovered sky retained history");
        glReadPixels(4,3,1,1,GL_RGBA,GL_FLOAT,result);
        Require(std::abs(result[0]-colors[(3*8+4)*4])<1e-5f,"TAA ignored closest reversed-Z motion");
        Require(glGetError()==GL_NO_ERROR,"TAA coverage readback GL error");
    }
    glfwDestroyWindow(window); glfwTerminate();
    std::cout << "PASS: Vulkan/OpenGL shaders, water IOR/Fresnel/radiance/sky/contact/absorption/occlusion, pre-TAA projection and light paths, TAA coverage, color/depth and jitter\n";
    return 0;
} catch(const std::exception& e) {std::cerr<<e.what()<<'\n'; return 1;}
}

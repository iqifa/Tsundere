#shader vertex
#version 430 core

layout(location = 0) in vec3 a_Position;

layout(push_constant) uniform LightVolumePush
{
    mat4 u_ModelViewProj;
    int  u_LightIndex;
    int  _pad0;
    int  _pad1;
    int  _pad2;
} pc;

layout(location = 0) flat out int v_LightIndex;

void main()
{
    v_LightIndex = pc.u_LightIndex;
    gl_Position = pc.u_ModelViewProj * vec4(a_Position, 1.0);
}

#shader fragment
#version 460 core
#ifdef TS_RAY_SHADOWS
#extension GL_EXT_ray_query : require
#endif

#define TS_GBUFFER_READ
#include "include/DeferredShading.glsl"
layout(binding = 21) uniform sampler2D u_LocalShadowMap;
#include "include/LocalShadow.glsl"
#define TS_SHADOW_SLOT 1
#include "include/ShadowSignal.glsl"

layout(location = 0) flat in int v_LightIndex;
layout(location = 0) out vec4 o_Color;

layout(binding = 13) uniform sampler2D u_Depth;

layout(std140, binding = 0) uniform PerPass_DeferredLighting
{
    mat4  u_InvViewProjNoTrans;
    mat4  u_View;
    vec4  u_ViewPos;
    vec2  u_ViewportSize;
    vec2  u_ShadowMapSize;
    float u_Near;
    float u_Far;
    float u_LightCounts;
    vec4  u_Ambient;
};

layout(std430, binding = 1) readonly buffer LightBuffer
{
    Light lights[];
};

// Local Light Simple PSO: Stencil filters to (bit7=1, Complex=0, Lit=1).
// Zero shading-model switch, minimal VGPR footprint, additive blend.
void main()
{
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    float depth = texelFetch(u_Depth, pixel, 0).r;
    if (depth >= 1.0)
        discard;

    vec2 uv = gl_FragCoord.xy / u_ViewportSize;
    vec3 worldPos = GBufferWorldPosition(uv, depth, u_InvViewProjNoTrans);
    GBufferSurface g = ReadGBuffer(pixel);
    Surface surf = MakePBRSurface(worldPos, g.normal, u_ViewPos.xyz - worldPos, g.baseColor, g.metallic);

    float visibility = RasterShadowVisibility(v_LightIndex, lights[v_LightIndex], surf, pixel);
    vec3 contrib = visibility * EvaluateSimpleLight(lights[v_LightIndex], surf, g.roughness);
    o_Color = vec4(contrib, 0.0);
#ifdef TS_DENOISE_SHADOWS
    StoreShadow(vec3(0));
#endif
}

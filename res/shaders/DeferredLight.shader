#shader vertex
#version 430 core

layout(location = 0) in vec2 a_Position;
layout(location = 1) in vec2 a_TexCoord;

layout(location = 0) out vec2 v_TexCoord;

void main()
{
    v_TexCoord = a_TexCoord;
    gl_Position = vec4(a_Position, 0.0, 1.0);
}

#shader fragment
#version 460 core
#ifdef TS_RAY_SHADOWS
#extension GL_EXT_ray_query : require
#endif

#define TS_GBUFFER_READ
#define TS_DEFERRED_SURFEL_GI
#include "include/DeferredShading.glsl"
layout(binding = 20) uniform sampler2D u_ShadowMap;
#include "include/DirectionalCSM.glsl"
layout(binding = 21) uniform sampler2D u_LocalShadowMap;
#include "include/LocalShadow.glsl"
#define TS_SHADOW_SLOT 1
#include "include/ShadowSignal.glsl"

layout(location = 0) in vec2 v_TexCoord;
layout(location = 0) out vec4 o_Color;

layout(binding = 13) uniform sampler2D u_Depth;
layout(binding = 16) uniform sampler2D u_SSAO;
layout(binding = 17) uniform samplerCube u_IBLPrefilter;
layout(binding = 18) uniform samplerCube u_IBLIrradiance;
layout(binding = 19) uniform sampler2D u_IBLBrdfLUT;

layout(std140, binding = 0) uniform PerPass_DeferredLighting
{
    mat4  u_InvViewProjNoTrans;     // offset 0
    mat4  u_View;                   // offset 64
    vec4  u_ViewPos;                // offset 128
    vec2  u_ViewportSize;           // offset 144
    vec2  u_ShadowMapSize;          // offset 152
    float u_Near;                   // offset 160
    float u_Far;                    // offset 164
    float u_LightCounts;            // offset 168
    vec4  u_Ambient;                // offset 176 (rgb = ambient radiance)
    vec4  u_IBLParams;              // offset 192
};

layout(std430, binding = 1) readonly buffer LightBuffer
{
    Light lights[];
};

// Traditional single-pass Uber-shader: loops over all lights and switches on
// shadingModel per pixel (baseline for comparison against UE tiered lighting).
void main()
{
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    float depth = texelFetch(u_Depth, pixel, 0).r;
    if (depth >= 1.0)
        discard;

    vec3 rawNormal = texelFetch(u_GBufferNormal, pixel, 0).xyz;
    if (dot(rawNormal, rawNormal) < 1e-6)
        discard;

    vec3 worldPos = GBufferWorldPosition(v_TexCoord, depth, u_InvViewProjNoTrans);

    GBufferSurface g = ReadGBuffer(pixel);
    if (g.shadingModel == TS_UNLIT)
    {
#ifdef TS_DENOISE_SHADOWS
        StoreShadow(vec3(0));
#endif
        o_Color = vec4(g.baseColor + g.emissive, 1.0);
        return;
    }

    Surface surf = MakeDeferredSurface(worldPos, g, u_ViewPos.xyz, depth, u_InvViewProjNoTrans);
    float screenAO = texture(u_SSAO, v_TexCoord).r;
    float combinedAO = g.ao * screenAO;
    vec3 aoFactor = u_Ambient.w > 0.5 ? GTAOMultiBounce(combinedAO, g.baseColor) : vec3(combinedAO);
    vec4 surfel = DeferredSurfelIrradiance(pixel, u_ViewPos.w > 0.0);
    vec3 indirect = u_IBLParams.x > 0.0
        ? EvaluateIBL(surf, g.roughness, u_IBLPrefilter, u_IBLIrradiance, u_IBLBrdfLUT, u_IBLParams, aoFactor, combinedAO, surfel)
        : (u_ViewPos.w > 0.0
            ? surf.diffuseColor * surfel.rgb * surfel.a * aoFactor
            : EvaluateAmbient(surf, u_Ambient.rgb) * aoFactor);
    vec3 result = g.emissive + indirect;
    int count = min(int(u_LightCounts + 0.5), lights.length());
    for (int i = 0; i < count; ++i)
    {
        float vis = RasterShadowVisibility(i, lights[i], surf, pixel);
        result += vis * EvaluateComplexLight(lights[i], g, surf);
    }
    o_Color = vec4(result, 1.0);
#ifdef TS_DENOISE_SHADOWS
    StoreShadow(surf.N);
#endif
}

#shader compute
#version 460 core
#ifdef TS_RAY_SHADOWS
#extension GL_EXT_ray_query : require
#endif

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#define TS_GBUFFER_READ
#define TS_DEFERRED_SURFEL_GI
#include "include/DeferredShading.glsl"
layout(binding = 20) uniform sampler2D u_ShadowMap;
#include "include/DirectionalCSM.glsl"
layout(binding = 21) uniform sampler2D u_LocalShadowMap;
#include "include/LocalShadow.glsl"
#define TS_SHADOW_COMPUTE
#include "include/ShadowSignal.glsl"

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
    vec4  u_IBLParams;
};

layout(std430, binding = 1) readonly buffer LightBuffer { Light lights[]; };
layout(std430, binding = 2) readonly buffer SimpleTileList { uint simpleTiles[]; };
layout(rgba16f, binding = 5) writeonly uniform image2D u_LightOutput;
layout(binding = 13) uniform sampler2D u_Depth;
layout(binding = 16) uniform sampler2D u_SSAO;
layout(binding = 17) uniform samplerCube u_IBLPrefilter;
layout(binding = 18) uniform samplerCube u_IBLIrradiance;
layout(binding = 19) uniform sampler2D u_IBLBrdfLUT;

// UE-style Simple Tile Shader: guaranteed zero Complex pixels in this 8x8 tile.
// No shadingModel switch, minimal VGPR footprint.
void main()
{
    uint packedTile = simpleTiles[gl_WorkGroupID.x];
    ivec2 pixel = ivec2(packedTile & 0xFFFFu, packedTile >> 16u) * 8 + ivec2(gl_LocalInvocationID.xy);
    ivec2 size = ivec2(u_ViewportSize + 0.5);
    if (pixel.x >= size.x || pixel.y >= size.y)
        return;

    float depth = texelFetch(u_Depth, pixel, 0).r;
    if (depth <= 0.0)
        return;

    vec3 rawNormal = texelFetch(u_GBufferNormal, pixel, 0).xyz;
    if (dot(rawNormal, rawNormal) < 1e-6)
        return;

    GBufferSurface g = ReadGBuffer(pixel);
    if (g.shadingModel == TS_UNLIT)
    {
#ifdef TS_DENOISE_SHADOWS
        StoreShadow(pixel, vec3(0));
#endif
        imageStore(u_LightOutput, pixel, vec4(g.baseColor + g.emissive, 1.0));
        return;
    }

    vec2 uv = (vec2(pixel) + 0.5) / u_ViewportSize;
    vec3 worldPos = GBufferWorldPosition(uv, depth, u_InvViewProjNoTrans);
    Surface surf = MakeDeferredSurface(worldPos, g, u_ViewPos.xyz, depth, u_InvViewProjNoTrans);

    float screenAO = texture(u_SSAO, uv).r;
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
        result += vis * EvaluateSimpleLight(lights[i], surf, g.roughness);
    }
    imageStore(u_LightOutput, pixel, vec4(result, 1.0));
#ifdef TS_DENOISE_SHADOWS
    StoreShadow(pixel, surf.N);
#endif
}

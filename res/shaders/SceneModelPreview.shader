#shader vertex
#version 430 core

// Use the same pass routing as MaterialTest. Deferred packs u_BaseColor into
// the built-in G-buffer. Forward renders with the two stages in this file.

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aTexCoords;

layout(push_constant) uniform DrawPush
{
    mat4 model;
    mat4 prevModel;
} pc;

layout(std140, binding = 2) uniform PerFrame_Camera
{
    mat4 jitteredViewProj;
    mat4 viewProj;
    mat4 prevViewProj;
};

layout(location = 0) out vec2 v_TexCoords;
layout(location = 1) out vec3 v_Normal;
layout(location = 2) out vec4 v_CurrentClipPos;
layout(location = 3) out vec4 v_PreviousClipPos;
layout(location = 4) out vec3 v_WorldPos;
invariant gl_Position;

void main()
{
    vec4 worldPos = pc.model * vec4(aPos, 1.0);
    v_WorldPos = worldPos.xyz;
    gl_Position = jitteredViewProj * worldPos;
    v_TexCoords = vec2(aTexCoords.x, 1.0 - aTexCoords.y);
    v_Normal = normalize(mat3(transpose(inverse(pc.model))) * aNormal);
    v_CurrentClipPos = viewProj * worldPos;
    v_PreviousClipPos = prevViewProj * pc.prevModel * vec4(aPos, 1.0);
}

#shader fragment
#version 460 core
#ifdef TS_RAY_SHADOWS
#extension GL_EXT_ray_query : require
#endif

layout(location = 0) in vec2 v_TexCoords;
layout(location = 1) in vec3 v_Normal;
layout(location = 2) in vec4 v_CurrentClipPos;
layout(location = 3) in vec4 v_PreviousClipPos;
layout(location = 4) in vec3 v_WorldPos;

#include "include/PBR.glsl"
#define TS_CSM_FORWARD
layout(binding = 13) uniform sampler2D u_ShadowMap;
#include "include/DirectionalCSM.glsl"
layout(binding = 21) uniform sampler2D u_LocalShadowMap;
#include "include/LocalShadow.glsl"
#define TS_SHADOW_SLOT 2
#include "include/ShadowSignal.glsl"
layout(std430, binding = 4) readonly buffer ForwardLocalLights
{
    Light localLights[];
};

layout(location = 0) out vec4 FragColor;
layout(location = 1) out vec2 MotionVector;

layout(std140, binding = 1) uniform PerFrame_Geometry
{
    vec4  lightDir;
    vec4  lightColor;
    float ambientStrength;
    float u_IBLIntensity;
    float u_IBLMaxLod;
    float u_IBLDiffuseWeight;
    vec4  viewPos;
    mat4  u_LightViewProj;
    int   hasNormalMap;
    int   u_ShadowMapEnabled;
    vec2  u_ShadowMapSize;
    float u_LightSize;
    float u_IBLSpecularWeight;
    int   _pad4;
    int   _pad5;
};

layout(std140, binding = 3) uniform MaterialParams
{
    vec4 u_BaseColor;
};

layout(binding = 16) uniform sampler2D   u_AO;
layout(binding = 17) uniform samplerCube u_IBLPrefilter;
layout(binding = 18) uniform samplerCube u_IBLIrradiance;
layout(binding = 19) uniform sampler2D   u_IBLBrdfLUT;

vec3 EvalPreviewIBL(Surface s, float roughness, float ao)
{
    float NdotV = max(dot(s.N, s.V), 0.001);
    float r = clamp(roughness, 0.0, 1.0);
    vec3 R = reflect(-s.V, s.N);

    vec3 irradiance = textureLod(u_IBLIrradiance, s.N, 0.0).rgb;
    vec3 prefiltered = textureLod(u_IBLPrefilter, R, r * u_IBLMaxLod).rgb;
    vec2 brdf = textureLod(u_IBLBrdfLUT, vec2(NdotV, r), 0.0).rg;

    // Fdez-Aguera 2019 multiscatter IBL energy compensation
    vec3 FssEss = s.specularColor * brdf.x + brdf.y;
    float Ess = brdf.x + brdf.y;
    float Ems = max(1.0 - Ess, 0.0);
    vec3 Favg = s.specularColor + (1.0 - s.specularColor) * (1.0 / 21.0);
    vec3 Fms = FssEss * Favg / max(vec3(1.0) - Favg * Ems, vec3(1e-6));
    vec3 FmsEms = Fms * Ems;

    vec3 kD = s.diffuseColor * max(vec3(1.0) - FssEss - FmsEms, vec3(0.0));
    vec3 diffuse = kD * irradiance * u_IBLDiffuseWeight * ao;
    float specAO = clamp(pow(NdotV + ao, exp2(-16.0 * r - 1.0)) - 1.0 + ao, 0.0, 1.0);
    vec3 specular = (prefiltered * FssEss + irradiance * FmsEms) * u_IBLSpecularWeight * specAO;
    return (diffuse + specular) * u_IBLIntensity;
}

void main()
{
    ivec2 aoCoord = clamp(ivec2(gl_FragCoord.xy), ivec2(0), textureSize(u_AO, 0) - 1);
    float ao = texelFetch(u_AO, aoCoord, 0).r;
    Surface surf = MakePBRSurface(v_WorldPos,v_Normal,viewPos.xyz-v_WorldPos,u_BaseColor.rgb,0.0);
    vec3 color = u_IBLIntensity > 0.0
        ? EvalPreviewIBL(surf, 0.5, ao)
        : EvaluateAmbient(surf,lightColor.rgb*ambientStrength) * ao;
    for (int i=0;i<localLights.length();++i)
    {
        float vis = RasterShadowVisibility(i, localLights[i], surf, ivec2(gl_FragCoord.xy));
        color += vis * PBREvaluateLight(localLights[i],surf,0.5);
    }
    FragColor = vec4(color, 1.0);

    vec2 currentNDC = v_CurrentClipPos.xy / v_CurrentClipPos.w;
    vec2 previousNDC = v_PreviousClipPos.xy / v_PreviousClipPos.w;
    MotionVector = (currentNDC - previousNDC) * 0.5;
#ifdef TS_DENOISE_SHADOWS
    StoreShadow(surf.N);
#endif
}

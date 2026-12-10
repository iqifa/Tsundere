#shader vertex
#version 430 core

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aTexCoords;
layout(location = 3) in vec3 aTangent;
layout(location = 4) in vec3 aBitangent;

// OpenGL: SPIRV-Cross lowers this block to `uniform DrawPush pc`.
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
layout(location = 2) out vec3 v_WorldPos;
layout(location = 3) out vec4 v_CurrentClipPos;
layout(location = 4) out vec4 v_PreviousClipPos;
invariant gl_Position;

void main()
{
    vec4 worldPos = pc.model * vec4(aPos, 1.0);
    v_WorldPos = worldPos.xyz;
    gl_Position = jitteredViewProj * worldPos;
    v_Normal = transpose(inverse(mat3(pc.model))) * aNormal;
    v_TexCoords = aTexCoords;
    v_CurrentClipPos = viewProj * worldPos;
    v_PreviousClipPos = prevViewProj * pc.prevModel * vec4(aPos, 1.0);
}

#shader fragment
#version 460 core
#ifdef TS_RAY_SHADOWS
#extension GL_EXT_ray_query : require
#endif

#include "include/MaterialSampling.glsl"
#include "include/PBR.glsl"
#define TS_CSM_FORWARD
layout(binding = 13) uniform sampler2D u_ShadowMap;
#include "include/DirectionalCSM.glsl"
layout(binding = 21) uniform sampler2D u_LocalShadowMap;
#include "include/LocalShadow.glsl"
#define TS_SHADOW_SLOT 2
#include "include/ShadowSignal.glsl"
// Binding name retained for the forward descriptor ABI; contains ALL scene lights.
layout(std430, binding=4) readonly buffer ForwardLocalLights { Light sceneLights[]; };

layout(location = 0) out vec4 FragColor;
layout(location = 1) out vec2 MotionVector;

layout(location = 0) in vec2 v_TexCoords;
layout(location = 1) in vec3 v_Normal;
layout(location = 2) in vec3 v_WorldPos;
layout(location = 3) in vec4 v_CurrentClipPos;
layout(location = 4) in vec4 v_PreviousClipPos;

layout(std140, binding = 1) uniform PerFrame_Geometry
{
    vec4  lightDir;             // vec3 → vec4
    vec4  lightColor;           // vec3 → vec4
    float ambientStrength;
    float u_IBLIntensity;
    float u_IBLMaxLod;
    float u_IBLDiffuseWeight;
    vec4  viewPos;              // vec3 → vec4
    mat4  u_LightViewProj;
    int   hasNormalMap;
    int   u_ShadowMapEnabled;
    vec2  u_ShadowMapSize;
    float u_LightSize;
    float u_IBLSpecularWeight;
    int   _pad4;
    int   _pad5;
};

// ---- Material-editable parameters (shown in the material inspector) ----
// One std140 block so Vulkan accepts it; SPIRV-Cross emits the same block for
// OpenGL and reflection exposes each member to the material editor by name.
layout(std140, binding = 3) uniform MaterialParams
{
    vec4  u_BaseColor;          // color picker (vec4)
    vec3  u_EmissiveColor;      // color picker (vec3)
    uint _matpadBaseColorFlags;
    vec2  u_Tiling;             // drag2
    vec2  u_Offset;             // drag2
    float u_Roughness;          // drag
    float u_Metallic;           // drag
    float u_EmissiveStrength;   // drag
    int   u_CheckerMode;        // drag int: 0=off 1=uv checker 2=world grid
    int   _matpad1[3];
};

layout(binding = 10) uniform sampler2D u_BaseColorMap;   // Texture2D slot
layout(binding = 17) uniform samplerCube u_IBLPrefilter;
layout(binding = 18) uniform samplerCube u_IBLIrradiance;
layout(binding = 19) uniform sampler2D u_IBLBrdfLUT;

vec3 EvalMaterialIBL(Surface s, float roughness)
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
    vec3 diffuse = kD * irradiance * u_IBLDiffuseWeight;
    vec3 specular = (prefiltered * FssEss + irradiance * FmsEms) * u_IBLSpecularWeight;
    return (diffuse + specular) * u_IBLIntensity;
}

void main()
{
    vec2 uv = MaterialUV(v_TexCoords, vec4(u_Tiling, u_Offset));

    vec3 baseColor = u_BaseColor.rgb * MaterialSampleBaseColor(u_BaseColorMap, uv, _matpadBaseColorFlags).rgb;

    // Optional debug patterns
    if (u_CheckerMode == 1)
    {
        vec2 c = floor(uv * 8.0);
        float checker = mod(c.x + c.y, 2.0);
        baseColor = mix(vec3(0.9, 0.2, 0.8), vec3(0.1, 0.7, 0.9), checker);
    }
    else if (u_CheckerMode == 2)
    {
        vec3 g = floor(v_WorldPos * 2.0);
        float grid = mod(g.x + g.y + g.z, 2.0);
        baseColor = mix(vec3(1.0, 0.6, 0.1), vec3(0.2, 0.3, 1.0), grid);
    }

    Surface surf = MakePBRSurface(v_WorldPos,v_Normal,viewPos.xyz-v_WorldPos,baseColor,u_Metallic);
    vec3 indirect = u_IBLIntensity > 0.0
        ? EvalMaterialIBL(surf, u_Roughness)
        : EvaluateAmbient(surf, lightColor.rgb * ambientStrength);
    vec3 result = indirect + max(u_EmissiveColor*u_EmissiveStrength,vec3(0));
    for (int i=0;i<sceneLights.length();++i)
    {
        float vis = RasterShadowVisibility(i, sceneLights[i], surf, ivec2(gl_FragCoord.xy));
        result += vis * PBREvaluateLight(sceneLights[i],surf,u_Roughness);
    }
    // Opaque output alpha is geometric coverage for post-TAA sky composition.
    FragColor = vec4(result,1.0);
    vec2 currentNDC = v_CurrentClipPos.xy / v_CurrentClipPos.w;
    vec2 previousNDC = v_PreviousClipPos.xy / v_PreviousClipPos.w;
    MotionVector = (currentNDC - previousNDC) * 0.5;
#ifdef TS_DENOISE_SHADOWS
    StoreShadow(surf.N);
#endif
}

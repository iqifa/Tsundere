#render_pass forward
#shader vertex
#version 420 core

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

layout(location = 0) out vec3 v_FragPos;
layout(location = 1) out vec2 v_TexCoords;
layout(location = 2) out vec3 v_Normal;
layout(location = 3) out vec3 v_Tangent;
layout(location = 4) out vec3 v_Bitangent;
layout(location = 5) out vec4 v_CurrentClipPos;
layout(location = 6) out vec4 v_PreviousClipPos;
invariant gl_Position;

void main()
{
    vec4 worldPos = pc.model * vec4(aPos, 1.0);
    v_FragPos = worldPos.xyz;
    v_TexCoords = aTexCoords;
    v_Normal = normalize(mat3(transpose(inverse(pc.model))) * aNormal);
    v_Tangent = normalize(mat3(pc.model) * aTangent);
    v_Bitangent = normalize(mat3(pc.model) * aBitangent);

    gl_Position = jitteredViewProj * worldPos;
    v_CurrentClipPos = viewProj * worldPos;
    v_PreviousClipPos = prevViewProj * pc.prevModel * vec4(aPos, 1.0);
}

#shader fragment
#version 420 core

layout(location = 0) out vec4 FragColor;
layout(location = 1) out vec2 MotionVector;

layout(location = 0) in vec3 v_FragPos;
layout(location = 1) in vec2 v_TexCoords;
layout(location = 2) in vec3 v_Normal;
layout(location = 3) in vec3 v_Tangent;
layout(location = 4) in vec3 v_Bitangent;
layout(location = 5) in vec4 v_CurrentClipPos;
layout(location = 6) in vec4 v_PreviousClipPos;

layout(std140, binding = 1) uniform PerFrame_Geometry
{
    vec4  lightDir;             // vec3 → vec4
    vec4  lightColor;           // vec3 → vec4
    float ambientStrength;
    float _pad0;
    float _pad1;
    float _pad2;
    vec4  viewPos;              // vec3 → vec4
    mat4  u_LightViewProj;
    int   hasNormalMap;
    int   u_ShadowMapEnabled;
    vec2  u_ShadowMapSize;
    float u_LightSize;
    int   _pad3;
    int   _pad4;
    int   _pad5;
};

layout(binding = 10) uniform sampler2D texture_diffuse1;
layout(binding = 11) uniform sampler2D texture_specular1;
layout(binding = 12) uniform sampler2D texture_normal1;
#define TS_CSM_FORWARD
layout(binding = 13) uniform sampler2D u_ShadowMap;
#include "include/DirectionalCSM.glsl"
const float shininess = 32.0;
layout(binding = 16) uniform sampler2D u_AO;

void main()
{
    vec3 normal;
    if (hasNormalMap == 1)
    {
        vec3 normalTex = texture(texture_normal1, v_TexCoords).rgb;
        normalTex = normalize(normalTex * 2.0 - 1.0);
        vec3 T = normalize(v_Tangent);
        vec3 B = normalize(v_Bitangent);
        vec3 N = normalize(v_Normal);
        mat3 TBN = mat3(T, B, N);
        normal = normalize(TBN * normalTex);
    }
    else
    {
        normal = normalize(v_Normal);
    }

    vec3 lightDirection = normalize(-lightDir.xyz);
    vec3 viewDirection = normalize(viewPos.xyz - v_FragPos);

    vec3 diffuseColor = texture(texture_diffuse1, v_TexCoords).rgb;
    vec3 specularColor = texture(texture_specular1, v_TexCoords).rgb;

    ivec2 aoCoord = clamp(ivec2(gl_FragCoord.xy), ivec2(0), textureSize(u_AO, 0) - 1);
    float ao = texelFetch(u_AO, aoCoord, 0).r;
    vec3 ambient = ambientStrength * lightColor.xyz * diffuseColor * ao;
    float diff = max(dot(normal, lightDirection), 0.0);
    diff=diff*0.5+0.5;
    vec3 diffuse = diff * lightColor.xyz * diffuseColor;
    vec3 halfwayDir = normalize(lightDirection + viewDirection);
    float spec = pow(max(dot(normal, halfwayDir), 0.0), shininess);
    vec3 specular = spec * lightColor.xyz * specularColor;

    float shadowMapFactor = u_ShadowMapEnabled != 0 ? DirectionalVisibility(v_FragPos, normal, lightDirection) : 1.0;

    vec3 result = ambient + (diffuse + specular) * shadowMapFactor;
    FragColor = vec4(result, 1.0);

    vec3 currentNDC = v_CurrentClipPos.xyz / v_CurrentClipPos.w;
    vec3 previousNDC = v_PreviousClipPos.xyz / v_PreviousClipPos.w;
    MotionVector = (currentNDC - previousNDC).xy * 0.5;
}


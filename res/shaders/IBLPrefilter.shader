#shader compute
#version 450

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0) uniform samplerCube u_EnvironmentMap;
layout(rgba16f, binding = 1) writeonly uniform imageCube u_PrefilteredMap;

layout(push_constant) uniform PrefilterPush
{
    // x: roughness [0, 1], y: mipSize, z: sampleCount, w: sourceResolution
    vec4 params;
} pc;

#include "include/SkyboxSampling.glsl"

const float PI = 3.14159265359;

vec3 CubeTexelDirection(uint face, vec2 uv)
{
    // OpenGL / Vulkan standard cubemap face basis, uv in [-1, 1]
    switch (face)
    {
    case 0u: return normalize(vec3( 1.0, -uv.y, -uv.x)); // +X
    case 1u: return normalize(vec3(-1.0, -uv.y,  uv.x)); // -X
    case 2u: return normalize(vec3( uv.x,  1.0,  uv.y)); // +Y
    case 3u: return normalize(vec3( uv.x, -1.0, -uv.y)); // -Y
    case 4u: return normalize(vec3( uv.x, -uv.y,  1.0)); // +Z
    default: return normalize(vec3(-uv.x, -uv.y, -1.0)); // -Z
    }
}

float RadicalInverse_VdC(uint bits)
{
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10;
}

vec2 Hammersley(uint i, uint N)
{
    return vec2(float(i) / float(N), RadicalInverse_VdC(i));
}

vec3 ImportanceSampleGGX(vec2 Xi, vec3 N, float roughness)
{
    float a = roughness * roughness;
    float phi = 2.0 * PI * Xi.x;
    float denom = max(1.0 + (a * a - 1.0) * Xi.y, 1e-6);
    float cosTheta = sqrt(max((1.0 - Xi.y) / denom, 0.0));
    float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));

    vec3 H = vec3(cos(phi) * sinTheta, sin(phi) * sinTheta, cosTheta);

    vec3 up = abs(N.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
    vec3 tangent = normalize(cross(up, N));
    vec3 bitangent = cross(N, tangent);

    return normalize(tangent * H.x + bitangent * H.y + N * H.z);
}

void main()
{
    uint mipSize = uint(pc.params.y + 0.5);
    uvec3 gid = gl_GlobalInvocationID;
    if (gid.x >= mipSize || gid.y >= mipSize || gid.z >= 6u)
        return;

    vec2 uv = ((vec2(gid.xy) + 0.5) / float(mipSize)) * 2.0 - 1.0;
    vec3 N = CubeTexelDirection(gid.z, uv);
    float roughness = clamp(pc.params.x, 0.0, 1.0);

    // Mip 0 (mirror reflection) copies linear environment directly.
    if (roughness <= 1e-4)
    {
        vec3 color = SampleSkyboxLinear(u_EnvironmentMap, N);
        imageStore(u_PrefilteredMap, ivec3(gid), vec4(color, 1.0));
        return;
    }

    vec3 R = N;
    vec3 V = R;
    uint sampleCount = max(1u, uint(pc.params.z + 0.5));

    vec3 prefilteredColor = vec3(0.0);
    float totalWeight = 0.0;

    for (uint i = 0u; i < sampleCount; ++i)
    {
        vec2 Xi = Hammersley(i, sampleCount);
        vec3 H = ImportanceSampleGGX(Xi, N, roughness);
        vec3 L = normalize(2.0 * dot(V, H) * H - V);

        float NdotL = max(dot(N, L), 0.0);
        if (NdotL > 0.0)
        {
            prefilteredColor += SampleSkyboxLinear(u_EnvironmentMap, L) * NdotL;
            totalWeight += NdotL;
        }
    }

    prefilteredColor = totalWeight > 0.0 ? (prefilteredColor / totalWeight) : vec3(0.0);
    imageStore(u_PrefilteredMap, ivec3(gid), vec4(prefilteredColor, 1.0));
}

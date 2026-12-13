#shader compute
#version 450 core
#include "../../res/shaders/include/ScreenSpaceCommon.glsl"

layout(local_size_x = 64) in;
layout(binding = 0) uniform sampler2D u_Irradiance;
layout(binding = 1) uniform sampler2D u_Depth;
layout(binding = 2) uniform sampler2D u_Normal;
layout(std140, binding = 3) uniform ProbeFrame
{
    mat4 u_ViewProj;
    mat4 u_InvViewProj;
    uvec4 u_Config; // count, grid width, grid height, capture on-screen positions
};

struct Probe { vec4 position; vec4 normal; vec4 irradiance; };
layout(std430, binding = 4) readonly buffer Anchors { Probe u_Anchors[]; };
layout(std430, binding = 5) writeonly buffer Results { Probe u_Results[]; };

void main()
{
    uint index = gl_GlobalInvocationID.x;
    if (index >= u_Config.x)
        return;

    Probe result = Probe(vec4(0), vec4(0), vec4(0));
    ivec2 size = textureSize(u_Depth, 0);
    vec2 uv;
    if (u_Config.w != 0u)
        uv = (vec2(index % u_Config.y, index / u_Config.y) + 0.5) / vec2(u_Config.yz);
    else
    {
        Probe anchor = u_Anchors[index];
        vec4 clip = u_ViewProj * vec4(anchor.position.xyz, 1);
        if (anchor.position.w == 0.0 || clip.w <= 0.0 ||
            any(greaterThan(abs(clip.xy), clip.ww)) || clip.z < 0.0 || clip.z > clip.w)
        {
            u_Results[index] = result;
            return;
        }
        uv = clip.xy / clip.w * 0.5 + 0.5;
    }

    ivec2 pixel = clamp(ivec2(uv * vec2(size)), ivec2(0), size - 1);
    float depth = texelFetch(u_Depth, pixel, 0).r;
    vec3 normal = texelFetch(u_Normal, pixel, 0).xyz;
    if (depth < 1.0 && dot(normal, normal) > 0.5)
    {
        vec3 p = ReconstructWorldPosition((vec2(pixel) + 0.5) / vec2(size), depth, u_InvViewProj);
        vec3 referenceNormal = u_Config.w != 0u ? normal : u_Anchors[index].normal.xyz;
        if (u_Config.w != 0u || (distance(p, u_Anchors[index].position.xyz) < 0.07 && dot(normal, referenceNormal) > 0.96))
        {
            result.position = vec4(p, 1);
            result.normal = vec4(normal, 0);
            result.irradiance = texelFetch(u_Irradiance, pixel, 0);
        }
    }
    u_Results[index] = result;
}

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
    uvec4 u_Config; // count, grid width, optional GI frame for pool stats, mode (follow, capture, bin stats)
};

struct Probe { vec4 position; vec4 normal; vec4 irradiance; uvec4 pool; };
layout(std430, binding = 4) readonly buffer Anchors { Probe u_Anchors[]; };
layout(std430, binding = 5) writeonly buffer Results { Probe u_Results[]; };
layout(std430, binding = 6) readonly buffer Bins { uint binCounts[65536]; };
const uint Capacity = 32768u;
layout(std430, binding = 7) readonly buffer Work
{
    uint freeCount, spawned, requested, touched;
    uint slots[Capacity], lastUsed[Capacity], lastScreen[Capacity];
    uvec2 requests[Capacity];
    uint reach[2 * Capacity];
};
layout(std430, binding = 8) readonly buffer DispatchArgs { uvec4 args[5]; };
shared uvec4 bins[64];

// The production GPU timers have already stopped. Read every spatial and
// directional bin, including inactive entries, into 64 small partial sums.
void CountRays()
{
    uint lane = gl_LocalInvocationIndex;
    uvec4 stats = uvec4(0);
    for (uint i = gl_GlobalInvocationID.x; i < 65536u; i += 4096u)
    {
        uint n = binCounts[i];
        stats += uvec4(n, uint(n > 0u), uint(n == 1u), n >= 8u ? n : 0u);
    }
    bins[lane] = stats;
    barrier();
    for (uint step = 32u; step > 0u; step >>= 1u)
    {
        if (lane < step) bins[lane] += bins[lane + step];
        barrier();
    }
    if (lane == 0u)
        u_Results[gl_WorkGroupID.x] = Probe(vec4(bins[0]), vec4(requested, touched, args[4].w, args[3].x), vec4(0), uvec4(0));
}

void main()
{
    if (u_Config.w == 2u)
    {
        CountRays();
        return;
    }
    uint index = gl_GlobalInvocationID.x;
    if (index >= u_Config.x)
        return;

    Probe result = Probe(vec4(0), vec4(0), vec4(0), uvec4(0));
    ivec2 size = textureSize(u_Depth, 0);
    vec2 uv;
    if (u_Config.w != 0u)
        uv = (vec2(index % u_Config.y, index / u_Config.y) + 0.5) / vec2(u_Config.y, u_Config.x / u_Config.y);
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
    // In the resolution sweep count only off-screen records that were
    // actually hit by a path with a fresh source in this frame. Plain
    // filter neighbors and stale entries in the other bank do not count.
    uint frame = u_Config.z;
    if (frame > 0u)
    {
        result.pool = uvec4(args[4].w, freeCount, spawned, 0u);
        for (uint i = index; i < args[4].w; i += u_Config.x)
        {
            uint id = slots[i];
            uint origin = reach[(frame & 1u) * Capacity + id];
            if (frame - lastScreen[id] > 8u && lastUsed[id] == frame &&
                origin != 0u && frame - origin <= 8u)
                ++result.pool.w;
        }
    }
    u_Results[index] = result;
}

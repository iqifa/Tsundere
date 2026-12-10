#shader compute
#version 430 core
#define TS_GBUFFER_READ
#include "include/DeferredShading.glsl"
#include "include/ClusteredLighting.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(std430, binding = 1) readonly buffer LocalLights { Light lights[]; };
layout(std430, binding = 2) readonly buffer ClusterLists { uint entries[]; };
layout(rgba16f, binding = 5) uniform image2D u_Light;
layout(binding = 13) uniform sampler2D u_Depth;

void main()
{
    uvec2 pixel = gl_GlobalInvocationID.xy;
    if (any(greaterThanEqual(pixel, u_Scene.xy)))
        return;
    ivec2 p = ivec2(pixel);
    float depth = texelFetch(u_Depth, p, 0).r;
    if (depth >= 1.0)
        return;
    vec4 packedNormal = texelFetch(u_GBufferNormal, p, 0);
    if (int(round(packedNormal.w)) == TS_UNLIT || dot(packedNormal.xyz, packedNormal.xyz) < 1e-6)
        return;

    vec2 uv = (vec2(pixel) + 0.5) / vec2(u_Scene.xy);
    vec3 world = GBufferWorldPosition(uv, depth, u_InverseViewProjection);
    float viewDepth = -(u_View * vec4(world, 1.0)).z;
    uint offset = ClusterOffset(uvec3(pixel / u_Grid.w, DepthSlice(viewDepth)));
    uint count = entries[offset];
    bool overflow = count > u_Scene.w;
    uint iterations = overflow ? u_Scene.z : count;
    if ((uint(u_DepthRange.w) & 1u) != 0u)
    {
        float t = float(count) / float(u_Scene.w);
        vec3 cold = vec3(0.01, 0.05, 0.55), mid = vec3(0.0, 0.85, 0.34);
        vec3 color = t < 0.5 ? mix(cold, mid, 2.0*t) : mix(mid, vec3(1,0.12,0), 2.0*t-1.0);
        if (overflow) color = vec3(1,0,1);
        imageStore(u_Light, p, vec4(color, imageLoad(u_Light, p).a));
        return;
    }
    if (count == 0u)
        return;

    GBufferSurface g = ReadGBuffer(p);
    Surface s = MakePBRSurface(world, g.normal, u_Eye.xyz - world, g.baseColor, g.metallic);
    if (CollectCounters())
    {
        uint prev = atomicAdd(evaluationsLow, iterations);
        if (prev + iterations < prev) atomicAdd(evaluationsHigh, 1u);
    }
    vec3 local = vec3(0.0);
    for (uint i = 0u; i < iterations; ++i)
    {
        uint index = overflow ? i : entries[offset + i + 1u];
        local += EvaluateComplexLight(lights[index], g, s);
    }
    vec4 base = imageLoad(u_Light, p);
    imageStore(u_Light, p, vec4(base.rgb + local, base.a));
}

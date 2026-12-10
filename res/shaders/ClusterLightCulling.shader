#shader compute
#version 430 core
#include "include/ClusteredLighting.glsl"
#include "include/Lighting.glsl"

layout(local_size_x = 4, local_size_y = 4, local_size_z = 1) in;
layout(std430, binding = 1) readonly buffer LocalLights { Light lights[]; };
layout(std430, binding = 2) writeonly buffer ClusterLists { uint entries[]; };

// A clip-space tile boundary transformed to view space is a plane. Normalize
// all four coefficients so testing a sphere against it uses the radius in metres.
vec4 NormalizePlane(vec4 plane)
{
    return plane / length(plane.xyz);
}

void main()
{
    uvec3 cell = gl_GlobalInvocationID;
    if (any(greaterThanEqual(cell, u_Grid.xyz)))
        return;

    vec2 extent = vec2(u_Scene.xy);
    vec2 tileMin = vec2(cell.xy * u_Grid.w);
    vec2 ndcMin = tileMin * (2.0 / extent) - 1.0;
    vec2 ndcMax = min(tileMin + float(u_Grid.w), extent) * (2.0 / extent) - 1.0;
    mat4 rows = transpose(u_Projection);
    vec4 left = NormalizePlane(rows[0] - ndcMin.x * rows[3]);
    vec4 right = NormalizePlane(ndcMax.x * rows[3] - rows[0]);
    vec4 bottom = NormalizePlane(rows[1] - ndcMin.y * rows[3]);
    vec4 top = NormalizePlane(ndcMax.y * rows[3] - rows[1]);
    float zMin = SliceBoundary(cell.z);
    float zMax = SliceBoundary(cell.z + 1u);
    uint offset = ClusterOffset(cell);
    uint count = 0u;
    for (uint i = 0u; i < u_Scene.z; ++i)
    {
        vec4 center = u_View * vec4(lights[i].positionType.xyz, 1.0);
        // The spot cone is contained by its range sphere; the BRDF resolves the cone.
        // Widen by a few ulps at large depths so a tangent sphere survives rounding.
        float radius = lights[i].params.x + max(1.0, abs(center.z)) * 1e-5;
        if (-center.z + radius < zMin || -center.z - radius > zMax ||
            dot(left, center) < -radius || dot(right, center) < -radius ||
            dot(bottom, center) < -radius || dot(top, center) < -radius)
            continue;

        ++count;
        if (count > u_Scene.w)
        {
            if (CollectCounters()) continue; // count exact overlap only during inspection
            break;
        }
        entries[offset + count] = i;
    }
    if (CollectCounters())
    {
        if (count == 0u) atomicAdd(emptyCount, 1u);
        if (count > u_Scene.w) atomicAdd(overflowCount, 1u);
        atomicAdd(totalCandidates, count);
        atomicMax(peakCandidates, count);
    }
    entries[offset] = min(count, u_Scene.w + 1u);
}

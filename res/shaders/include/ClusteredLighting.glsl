#ifndef TS_CLUSTERED_LIGHTING_GLSL
#define TS_CLUSTERED_LIGHTING_GLSL

layout(std140, binding = 0) uniform ClusterFrame
{
    mat4 u_View;
    mat4 u_Projection;
    mat4 u_InverseViewProjection;
    vec4 u_Eye;
    uvec4 u_Grid;       // columns, rows, slices, tile edge in pixels
    uvec4 u_Scene;      // viewport width, height, number of lights, list capacity
    vec4 u_DepthRange;  // near, far, log(far/near), flags: 1 heatmap, 2 diagnostics
};

layout(std430, binding = 3) buffer ClusterCounters
{
    uint emptyCount, overflowCount, totalCandidates, peakCandidates;
    uint evaluationsLow, evaluationsHigh;
};
bool CollectCounters() { return (uint(u_DepthRange.w) & 2u) != 0u; }

uint ClusterOffset(uvec3 cell)
{
    return ((cell.z * u_Grid.y + cell.y) * u_Grid.x + cell.x) * (1u + u_Scene.w);
}

float SliceBoundary(uint slice)
{
    return u_DepthRange.x * exp(float(slice) * u_DepthRange.z / float(u_Grid.z));
}

uint DepthSlice(float viewDepth)
{
    float t = log(max(viewDepth, u_DepthRange.x) / u_DepthRange.x) / u_DepthRange.z;
    return uint(clamp(floor(t * float(u_Grid.z)), 0.0, float(u_Grid.z - 1u)));
}
#endif

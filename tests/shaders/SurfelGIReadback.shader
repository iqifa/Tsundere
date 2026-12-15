#shader compute
#version 450 core
#include "../../res/shaders/include/SurfelFilters.glsl"
#include "../../res/shaders/include/SurfelGrid.glsl"

layout(local_size_x = 64) in;
layout(push_constant) uniform Diagnostic { uvec4 u_Check; }; // ray budget, zero when disabled
layout(binding = 0) uniform sampler2D u_Deferred;
layout(binding = 1) uniform sampler2D u_Surfel;
layout(binding = 2) uniform sampler2D u_Normal;
layout(std430, binding = 3) writeonly buffer Readback { vec4 values[8]; };

const uint TestCapacity = 32768u;
const uint TestRayCapacity = 131072u;
layout(std430, binding = 4) readonly buffer Work { uint freeCount, spawned, requested; };
layout(std430, binding = 5) readonly buffer Rays
{
    uint owners[TestRayCapacity];
    uvec2 ranks[TestRayCapacity];
    uint sorted[TestRayCapacity];
};
layout(std430, binding = 6) readonly buffer Bins
{
    uint counts[SURFEL_BIN_COUNT];
    uint offsets[SURFEL_BIN_COUNT];
    uint blocks[SURFEL_BIN_BLOCKS];
};
struct DepthMoment { vec2 moments; float farthest; uint samples; };
layout(std430, binding = 7) readonly buffer Depth { DepthMoment moments[]; };
struct Surfel { vec4 positionRadius, normal, mean, shortMean, variance; uvec4 state; };
layout(std430, binding = 8) readonly buffer Pool { Surfel surfels[]; };
layout(std430, binding = 9) readonly buffer Grid
{
    uint heads[SURFEL_GRID_CELLS];
    uint links[];
};
shared uvec4 checks[64];

void CheckLiveDispatch(uint lane)
{
    uvec4 result = uvec4(0);
    if (u_Check.x != 0u)
    {
        for (uint i = lane; i < u_Check.x; i += 64u)
        {
            uint source = sorted[i];
            if (source >= u_Check.x || owners[source] >= TestCapacity)
                continue;
            uvec2 rank = ranks[source];
            if (rank.x < SURFEL_BIN_COUNT && rank.y < counts[rank.x] &&
                blocks[rank.x / 64u] + offsets[rank.x] + rank.y == i)
                ++result.x;
        }
        for (uint id = lane; id < TestCapacity; id += 64u)
        {
            Surfel s = surfels[id];
            if (s.state.x == 0u)
                continue;
            bool found = false;
            if (s.state.y < SURFEL_GRID_CELLS)
            {
                uint node = heads[s.state.y];
                for (uint visited = 0u; node != 0xffffffffu && visited < TestCapacity; ++visited)
                {
                    if (node / 64u == id)
                    {
                        found = true;
                        break;
                    }
                    node = links[node];
                }
            }
            if (!found)
                ++result.z;
            for (uint bin = 0u; bin < 16u; ++bin)
            {
                DepthMoment d = moments[id * 16u + bin];
                if (d.samples == 0u)
                    continue;
                ++result.y;
                if (d.moments.x <= 0.0 || d.moments.x > d.farthest ||
                    d.moments.y < d.moments.x * d.moments.x - 1e-5 ||
                    d.farthest > 2.0 * s.positionRadius.w + 1e-5)
                    ++result.w;
            }
        }
    }
    checks[lane] = result;
    barrier();
    for (uint step = 32u; step > 0u; step >>= 1u)
    {
        if (lane < step)
            checks[lane] += checks[lane + step];
        barrier();
    }
}

vec4 CheckGridGeometry()
{
    float h = SURFEL_GRID_HALF;
    vec3 n = vec3(0, 0, 1);
    vec3 p = vec3(h, 0.04, 0.04);
    int halfSide = SURFEL_GRID_SIDE / 2;
    int edge = SURFEL_GRID_SIDE - 1;
    ivec3 center = ivec3(edge, halfSide, halfSide), shell = ivec3(halfSide, halfSide, 0);
    bool centerAndShell = SurfelGridLookup(p - vec3(0.01, 0, 0)) == SurfelGridCellIndex(SURFEL_GRID_CENTER, center) &&
                          SurfelGridLookup(p + vec3(0.01, 0, 0)) == SurfelGridCellIndex(0, shell) &&
                          SurfelDiskIntersectsCell(p, n, 0.04, SURFEL_GRID_CENTER, center) &&
                          SurfelDiskIntersectsCell(p, n, 0.04, 0, shell);
    float d = SurfelGridBoundary(2);
    p = vec3(d, 0.04, 0.04);
    bool depthSeam = SurfelGridLookup(p - vec3(0.01, 0, 0)) == SurfelGridCellIndex(0, ivec3(halfSide, halfSide, 1)) &&
                     SurfelGridLookup(p + vec3(0.01, 0, 0)) == SurfelGridCellIndex(0, ivec3(halfSide, halfSide, 2)) &&
                     SurfelDiskIntersectsCell(p, n, 0.04, 0, ivec3(halfSide, halfSide, 1)) &&
                     SurfelDiskIntersectsCell(p, n, 0.04, 0, ivec3(halfSide, halfSide, 2));
    p = vec3(h + 0.3, h + 0.3, 0.04);
    int z = SurfelGridSlice(p.x);
    bool faceSeam = SurfelDiskIntersectsCell(p, n, 0.04, 0, ivec3(edge, halfSide, z)) &&
                    SurfelDiskIntersectsCell(p, n, 0.04, 2, ivec3(halfSide, edge, z));
    bool exactDisk = !SurfelDiskIntersectsCell(vec3(0.018, 0.018, 0.04), n, 0.022,
                                               SURFEL_GRID_CENTER, ivec3(halfSide - 1, halfSide - 1, halfSide));
    return vec4(centerAndShell, depthSeam, faceSeam, exactDisk);
}

void main()
{
    uint lane = gl_LocalInvocationIndex;
    CheckLiveDispatch(lane);
    if (lane != 0u)
        return;

    vec4 deferred = vec4(0), surfel = vec4(0), normal = vec4(0);
    ivec2 center = textureSize(u_Deferred, 0) / 2;
    for (int y = -4; y < 4; ++y)
    for (int x = -4; x < 4; ++x)
    {
        ivec2 pixel = center + ivec2(x, y);
        deferred += texelFetch(u_Deferred, pixel, 0);
        surfel += texelFetch(u_Surfel, pixel, 0);
        normal += texelFetch(u_Normal, pixel, 0);
    }
    values[0] = deferred / 64.0;
    values[1] = surfel / 64.0;
    values[2] = normal / 64.0;
    vec2 moments = vec2(0.4, 0.17); // Mean 0.4 and variance 0.01.
    values[3] = vec4(SurfelVisibility(moments, 0.35), SurfelVisibility(moments, 0.80),
                     SurfelVisibility(vec2(0.4, 0.16), 0.80), 0);
    uint first = SurfelRayPrefix(12u, 16u, 8u);
    uint second = SurfelRayPrefix(14u, 16u, 8u);
    uint end = SurfelRayPrefix(16u, 16u, 8u);
    values[4] = vec4(first, second - first, end - second, SurfelRayPrefix(16u, 16u, 32u));
    first = SurfelRayPrefix(12u, 16u, 32u);
    second = SurfelRayPrefix(14u, 16u, 32u);
    end = SurfelRayPrefix(16u, 16u, 32u);
    values[5] = vec4(first, second - first, end - second, SurfelRayPrefix(30014u, 30014u, 30001u));
    values[6] = CheckGridGeometry();
    values[7] = vec4(u_Check.x != 0u ? requested : 0u, checks[0].x, checks[0].y, checks[0].z + checks[0].w);
}

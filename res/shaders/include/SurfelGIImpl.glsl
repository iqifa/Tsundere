layout(binding = 1, rgba16f) uniform writeonly image2D u_Accum;
layout(binding = 4) uniform samplerCube u_Sky;
layout(binding = 10) uniform sampler2D u_Normal;
layout(binding = 14) uniform sampler2D u_Depth;
layout(binding = 19, rgba16f) uniform image2D u_LowAccum;
layout(binding = 21, rgba32f) uniform image2D u_SurfaceData;
layout(binding = 22, rgba16f) uniform writeonly image2D u_SurfelView;

layout(std140, binding = 0) uniform SurfelFrame
{
    mat4 u_InvViewProj;
    mat4 u_ViewProj;
    mat4 u_View;
    vec4 u_Camera; // actual camera center
    vec4 u_GridOrigin; // camera center snapped to the uniform cell width
    vec4 u_Environment; // world units per pixel at unit view depth, perspective flag, light edit blend floor, sky intensity
    uvec4 u_Config;      // light count, viewport width, height, ray budget
    uvec4 u_Geometry;    // remapped this frame, previous instance count, current count
    uvec4 u_Frame;       // frame, reset, tile columns, tile rows
};

#define PT_CUSTOM_FRAME
#define PT_RAY_INSTANCE_MASK 0x01u
#ifdef TS_SURFEL_TRACE
#include "PathTraceTraceRayQuery.glsl"
#include "PathTraceMaterial.glsl"
#else
#define BVH_NO_NODE_BUFFERS
#include "PathTraceCommon.glsl"
#endif
#include "GBuffer.glsl"
#include "PBR.glsl"
#include "SurfelMean.glsl"
#include "SurfelFilters.glsl"
#include "SurfelGrid.glsl"

layout(local_size_x = 8, local_size_y = 8) in;
layout(push_constant) uniform SurfelStage { uvec4 stage; } pc;

const uint CAPACITY = 32768u;
const uint EMPTY = 0xffffffffu;
const uint GRID_LINKS = 64u;
const uint QUERY_SURFELS = 48u;
const uint DEPTH_TEXELS = 16u;
const uint MAX_RAYS = 131072u;
const uint RECYCLE_AGE = 180u;
const float TARGET_RADIUS_PIXELS = 12.0;

struct Surfel
{
    vec4 positionRadius;
    vec4 normal;       // xyz: surface normal, w: smallest radius since spawn
    vec4 mean;         // irradiance / pi, variance-based blend reduction
    vec4 shortMean;    // short-term estimate, inconsistency
    vec4 variance;
    uvec4 state;       // birth frame, containing cell, radiance sample count, last ray frame
};
layout(std430, binding = 6) buffer Pool { Surfel u_Surfels[CAPACITY]; };
const uint GRID_BLOCKS = (SURFEL_GRID_CELLS + 63u) / 64u;
const uint GRID_SUPERBLOCKS = (GRID_BLOCKS + 63u) / 64u;
layout(std430, binding = 7) buffer Grid
{
    uint u_CellCounts[SURFEL_GRID_CELLS]; // counts during build, absolute ends after scatter
    uint u_CellStarts[SURFEL_GRID_CELLS];
    uint u_CellIds[CAPACITY * GRID_LINKS];
};
layout(std430, binding = 23) buffer GridBuild
{
    uint u_TouchedCells[SURFEL_GRID_CELLS];
    uint u_Registrations[CAPACITY * GRID_LINKS];
    uint u_RegistrationCount[CAPACITY];
    uint u_GridBlocks[GRID_BLOCKS];
    uint u_GridSuperblocks[GRID_SUPERBLOCKS];
};
layout(std430, binding = 25) buffer CellMeans { uvec2 u_CellMean[SURFEL_GRID_CELLS]; };
layout(std430, binding = 24) buffer Indirect
{
    uvec4 u_GridArgs, u_GridBlockArgs, u_RayArgs;
};

uvec2 CellSpan(uint cell)
{
    uint end = u_CellCounts[cell];
    return end == 0u ? uvec2(0) : uvec2(u_CellStarts[cell], end);
}

layout(std430, binding = 8) buffer Work
{
    uint u_FreeCount, u_SpawnCount, u_TotalRequested, u_TouchedCount;
    uint u_Free[CAPACITY];
    uint u_LastUsed[CAPACITY];
    uint u_LastScreen[CAPACITY];
    uvec2 u_Requests[CAPACITY]; // exclusive prefix and requested rays
};
#ifndef TS_SURFEL_SCREEN
#ifdef TS_SURFEL_RGBA_DEPTH
layout(binding = 15, rgba16f) uniform image2D u_DepthAtlas;
#else
layout(binding = 15, rg16f) uniform image2D u_DepthAtlas;
#endif
#endif
layout(binding = 26) uniform sampler2D u_DepthSample;
layout(std430, binding = 28) buffer DepthScale { float u_DepthScale[CAPACITY]; };
layout(std430, binding = 16) buffer TileCandidates { vec4 u_TileCandidates[]; };
layout(std430, binding = 17) buffer Rays
{
    uint u_RayOwners[MAX_RAYS];
    uvec2 u_RayRanks[MAX_RAYS]; // bin and rank within that bin
    uint u_SortedRays[MAX_RAYS]; // source ray indices in bin order
    vec4 u_RayDirection[MAX_RAYS]; // world direction and mixture PDF
    vec4 u_RayOffset[MAX_RAYS];    // disk sample offset including origin bias
    vec4 u_RayResults[MAX_RAYS]; // rgb radiance and closest hit distance, in source order
};
layout(std430, binding = 18) buffer Bins
{
    uint u_BinCounts[SURFEL_BIN_COUNT];
    uint u_BinOffsets[SURFEL_BIN_COUNT];
    uint u_BinBlocks[SURFEL_BIN_BLOCKS];
};

layout(std430, binding = 20) buffer RayBatches
{
    vec4 u_BatchMean[CAPACITY]; // RGB mean, populated depth flag
    vec4 u_BatchSecond[CAPACITY];
};

const uint GUIDE_SIZE = 36u;
layout(std430, binding = 29) buffer RayGuide
{
    uint u_GuideRgb[CAPACITY * GUIDE_SIZE];
    float u_GuideCdf[CAPACITY * GUIDE_SIZE];
    float u_GuideScale[CAPACITY];
};

struct Anchor
{
    uint instance;
    uint triangleAndSide;
    vec2 bary;
};
layout(std430, binding = 30) buffer Anchors { Anchor u_Anchors[CAPACITY]; };
layout(std430, binding = 31) readonly buffer InstanceRemap { uint u_InstanceRemap[]; };

bool AnchorSurface(Anchor anchor, out vec3 p, out vec3 n)
{
    BVHInstance instance = u_BVHInstances[anchor.instance];
    BVHTriangle triangle = u_BVHTriangles[instance.triangleOffset + (anchor.triangleAndSide & 0x7fffffffu)];
    vec3 a = (instance.objectToWorld * vec4(triangle.v0, 1)).xyz;
    mat3 linearTransform = mat3(instance.objectToWorld);
    vec3 ab = linearTransform * (triangle.v1 - triangle.v0);
    vec3 ac = linearTransform * (triangle.v2 - triangle.v0);
    vec3 area = cross(ab, ac);
    float areaSquared = dot(area, area);
    if (areaSquared <= 1e-24)
        return false;
    p = a + anchor.bary.x * ab + anchor.bary.y * ac;
    n = area * inversesqrt(areaSquared);
    if ((anchor.triangleAndSide & 0x80000000u) != 0u)
        n = -n;
    return true;
}

#ifndef TS_SURFEL_SCREEN
float SurfelRadius(vec3 p);
void ResetDepth(uint id, float radius);

bool RemapSurfel(uint id, inout Surfel s)
{
    if (u_Geometry.x == 0u)
        return true;
    Anchor anchor = u_Anchors[id];
    if (anchor.instance >= u_Geometry.y)
        return false;
    anchor.instance = u_InstanceRemap[anchor.instance];
    if (anchor.instance >= u_Geometry.z)
        return false;
    vec3 p, n;
    if (!AnchorSurface(anchor, p, n))
        return false;
    u_Anchors[id] = anchor;
    if (distance(p, s.positionRadius.xyz) > 1e-4 || dot(n, s.normal.xyz) < 0.99999)
    {
        s.positionRadius = vec4(p, SurfelRadius(p));
        s.normal = vec4(n, s.positionRadius.w);
        s.state.z = 0u;
        s.variance = vec4(0);
        s.shortMean = vec4(0);
        s.mean = vec4(0, 0, 0, 1);
        ResetDepth(id, s.positionRadius.w);
        u_GuideScale[id] = 0.0;
    }
    return true;
}

#endif

shared float g_Coverage[64];
shared uint g_Candidate[64];
shared uint g_Scan[64];
shared uint g_UsedInGroup[128];

void ClearUsedInGroup()
{
    uint lane = gl_LocalInvocationIndex;
    g_UsedInGroup[lane] = EMPTY;
    g_UsedInGroup[lane + 64u] = EMPTY;
    barrier();
}

void MarkUsed(uint id)
{
    // At most one global update per ID and workgroup unless its slot
    // collides, in which case update directly without losing recency.
    uint previous = atomicCompSwap(g_UsedInGroup[PT_Pcg(id) & 127u], EMPTY, id);
    if (previous != id)
    {
        atomicMax(u_LastUsed[id], u_Frame.x);
        atomicMax(u_LastScreen[id], u_Frame.x);
    }
}

vec3 ReconstructPosition(ivec2 pixel, float depth)
{
    return GBufferWorldPosition((vec2(pixel) + 0.5) / vec2(u_Config.yz), depth, u_InvViewProj);
}

vec3 SurfaceDerivative(ivec2 pixel, ivec2 axis, float depth, vec3 position)
{
    ivec2 lo = max(ivec2(0), pixel - axis);
    ivec2 hi = min(ivec2(u_Config.yz) - 1, pixel + axis);
    float nearDepth = texelFetch(u_Depth, lo, 0).r;
    float farDepth = texelFetch(u_Depth, hi, 0).r;
    bool backward = hi == pixel || (lo != pixel && abs(nearDepth - depth) < abs(farDepth - depth));
    return backward ? position - ReconstructPosition(lo, nearDepth) : ReconstructPosition(hi, farDepth) - position;
}

vec4 ReconstructSurface(ivec2 p)
{
    float depth = texelFetch(u_Depth, p, 0).r;
    vec4 n = texelFetch(u_Normal, p, 0);
    if (depth >= 1.0 || dot(n.xyz, n.xyz) < 0.25 || int(round(n.w)) == TS_UNLIT)
        return vec4(0, 0, 0, 1);
    vec3 position = ReconstructPosition(p, depth);
    vec3 dx = SurfaceDerivative(p, ivec2(1, 0), depth, position);
    vec3 dy = SurfaceDerivative(p, ivec2(0, 1), depth, position);
    vec3 geometric = cross(dx, dy);
    float areaSquared = dot(geometric, geometric);
    vec3 normal = areaSquared > 1e-24 ? geometric * inversesqrt(areaSquared) : normalize(n.xyz);
    return vec4(dot(normal, n.xyz) < 0.0 ? -normal : normal, depth);
}

bool ReadSurface(uvec2 pixel, out vec3 position, out vec3 normal)
{
    vec4 surface = imageLoad(u_SurfaceData, ivec2(pixel));
    if (surface.w >= 1.0)
        return false;
    normal = surface.xyz;
    position = ReconstructPosition(ivec2(pixel), surface.w);
    return true;
}

float WorldPixelSize(vec3 p)
{
    float z = -(u_View * vec4(p, 1)).z;
    return u_Environment.x * mix(1.0, max(z, 0.001), u_Environment.y);
}

float SurfelRadius(vec3 p)
{
    return min(max(WorldPixelSize(p) * TARGET_RADIUS_PIXELS, 0.0125),
               SurfelGridRadiusLimit(p - u_GridOrigin.xyz));
}

// The .45-cell radius bound limits a disk to 8 center cells and, on each
// of at most 3 signed faces, 3×3 angular cells in at most 2 radial slices.
void InsertGridCell(uint id, uint cell, inout uint count)
{
    if (count >= GRID_LINKS)
        return;
    u_Registrations[id * GRID_LINKS + count++] = cell;
    if (atomicAdd(u_CellCounts[cell], 1u) == 0u)
        u_TouchedCells[atomicAdd(u_TouchedCount, 1u)] = cell;
}

void InsertSurfel(uint id, Surfel s)
{
    vec3 p = s.positionRadius.xyz - u_GridOrigin.xyz;
    vec3 n = s.normal.xyz;
    float r = s.positionRadius.w;
    float extent = r + max(1e-6, r * 1e-5);
    uint count = 0u;

    if (all(lessThanEqual(abs(p), vec3(SURFEL_GRID_HALF + extent))))
    {
        ivec3 lo = max(ivec3(0), ivec3(floor((p - extent + SURFEL_GRID_HALF) / SURFEL_GRID_CELL)));
        ivec3 hi = min(ivec3(SURFEL_GRID_SIDE - 1),
                       ivec3(floor((p + extent + SURFEL_GRID_HALF) / SURFEL_GRID_CELL)));
        for (int z = lo.z; z <= hi.z; ++z)
            for (int y = lo.y; y <= hi.y; ++y)
                for (int x = lo.x; x <= hi.x; ++x)
                {
                    ivec3 cell = ivec3(x, y, z);
                    if (SurfelDiskIntersectsCell(p, n, r, SURFEL_GRID_CENTER, cell))
                        InsertGridCell(id, SurfelGridCellIndex(SURFEL_GRID_CENTER, cell), count);
                }
    }

    for (int face = 0; face < SURFEL_GRID_CENTER; ++face)
    {
        vec3 f = SurfelFaceCoordinates(p, face);
        float farDepth = f.z + extent;
        if (farDepth < SURFEL_GRID_HALF || any(greaterThan(abs(f.xy) - extent, vec2(farDepth))))
            continue;
        float nearDepth = max(SURFEL_GRID_HALF, f.z - extent);
        int firstSlice = SurfelGridSlice(nearDepth);
        int lastSlice = min(SURFEL_GRID_SLICES - 1, SurfelGridSlice(farDepth));
        for (int z = firstSlice; z <= lastSlice; ++z)
        {
            float d0 = max(nearDepth, SurfelGridBoundary(z));
            float d1 = min(farDepth, SurfelGridBoundary(z + 1));
            if (d0 > d1)
                continue;
            vec2 a = f.xy - extent, b = f.xy + extent;
            ivec2 lo = SurfelGridSlopeCells(min(a / d0, a / d1));
            ivec2 hi = SurfelGridSlopeCells(max(b / d0, b / d1));
            for (int y = lo.y; y <= hi.y; ++y)
                for (int x = lo.x; x <= hi.x; ++x)
                {
                    ivec3 cell = ivec3(x, y, z);
                    if (SurfelDiskIntersectsCell(p, n, r, face, cell))
                        InsertGridCell(id, SurfelGridCellIndex(face, cell), count);
                }
        }
    }
    u_RegistrationCount[id] = count;
}

vec2 DepthUV(vec3 direction, vec3 normal)
{
    vec3 tangent, bitangent;
    PT_Basis(normal, tangent, bitangent);
    vec3 local = vec3(dot(direction, tangent), dot(direction, bitangent), max(dot(direction, normal), 0.0));
    vec2 diamond = local.xy / max(dot(abs(local), vec3(1)), 1e-5);
    return 0.5 + 0.5 * vec2(diamond.x + diamond.y, diamond.x - diamond.y);
}

ivec2 DepthOrigin(uint id)
{
    return 4 * ivec2(id & 255u, id >> 8u);
}

// A power-of-two world scale leaves FP16 headroom without changing the
// Chebyshev test. Hysteresis avoids erasing history at a size boundary.
#ifndef TS_SURFEL_SCREEN
void ResetDepth(uint id, float radius)
{
    u_DepthScale[id] = exp2(ceil(log2(2.0 * radius)));
    for (uint bin = 0u; bin < DEPTH_TEXELS; ++bin)
        imageStore(u_DepthAtlas, DepthOrigin(id) + ivec2(bin & 3u, bin >> 2u), vec4(1));
}

bool RecordDepth(uint id, Surfel s, vec3 direction, float hitDistance)
{
    float diameter = 2.0 * s.positionRadius.w;
    float scale = u_DepthScale[id];
    bool nearby = hitDistance < diameter;
    ivec2 texel = DepthOrigin(id) + clamp(ivec2(4.0 * DepthUV(direction, s.normal.xyz)), ivec2(0), ivec2(3));
    vec2 previous = imageLoad(u_DepthAtlas, texel).xy;
    if (!nearby && previous.x >= 1.0)
        return false;

    float z = min(hitDistance, diameter) / scale;
    vec2 state = previous.x >= 1.0 ? vec2(z, z * z) :
        mix(previous, vec2(z, z * z), nearby ? 0.20 : 0.10);
    imageStore(u_DepthAtlas, texel, vec4(state, 0, 0));
    return nearby;
}

#endif

float Visibility(uint id, Surfel s, vec3 delta, float len)
{
    if (len <= 1e-5)
        return 1.0;
    float radius = s.positionRadius.w;
    if (dot(delta, s.normal.xyz) < -0.025 * radius)
        return 0.0;
    if (s.variance.w == 0.0)
        return 1.0;

    // Clamp before the lookup so bilinear taps never leave the 4x4 tile.
    vec2 texel = vec2(DepthOrigin(id)) + clamp(4.0 * DepthUV(delta / len, s.normal.xyz), 0.5, 3.5);
    vec2 moments = textureLod(u_DepthSample, texel / vec2(textureSize(u_DepthSample, 0)), 0.0).rg;
    return SurfelVisibility(moments, min(len, 2.0 * radius) / u_DepthScale[id]);
}

// GIBS pp. 25–29. Use pooled lifetimes and a rotating probability for
// excess density rather than repeatedly gathering nine coverage points.
void RecycleSurfel(uint id)
{
    Surfel s = u_Surfels[id];
    if (s.state.x == 0u || u_Frame.x - s.state.x < 12u)
        return;
    uint unused = u_Frame.x - u_LastUsed[id];
    float pressure = 1.0 - min(1.0, float(u_FreeCount) / float(CAPACITY / 8u));
    float distance = length(s.positionRadius.xyz - u_Camera.xyz);
    float inactive = pressure * smoothstep(8.0, 45.0, float(unused)) * mix(0.25, 1.0, distance / (distance + 8.0));
    float growth = s.positionRadius.w / max(s.normal.w, 1e-5);
    uvec2 span = s.state.y < SURFEL_GRID_CELLS ? CellSpan(s.state.y) : uvec2(0);
    float density = float(span.y - span.x);
    // High absolute occupancy can prune even when the camera is stationary.
    // Growth only accelerates pruning where there are already other records.
    float crowded = smoothstep(48.0, 144.0, density);
    float expanded = smoothstep(1.2, 3.0, growth) * smoothstep(12.0, 48.0, density);
    float probability = max(inactive, mix(0.015, 0.09, pressure) * max(crowded, expanded));
    vec4 clip = u_ViewProj * vec4(s.positionRadius.xyz, 1);
    bool inView = clip.w > 0.0 && clip.z >= 0.0 && clip.z <= clip.w &&
        all(lessThanEqual(abs(clip.xy), vec2(1.05 * clip.w)));
    if (inView || u_Frame.x - u_LastScreen[id] <= 8u)
    {
        // Routine turnover of visible contributors destabilizes moving-view
        // lighting. Prune them only under meaningful growth or saturation.
        float grown = smoothstep(1.5, 3.0, growth) * smoothstep(24.0, 64.0, density);
        float saturated = pressure * smoothstep(96.0, 192.0, density);
        probability = 0.008 * max(grown, saturated);
    }
    uint rng = PT_InitRng(id, unused, u_Frame.x);
    if (PT_Rand(rng) < probability)
        u_Surfels[id].state.x = 0u;
}

// Cache a grid-cell mean where a single surface and unobstructed
// support make it independent of the receiver. Mixed cells fall back
// to visibility-weighted donors during their bounded local resolve.
void BuildCellMean(uint index)
{
    if (index >= u_TouchedCount)
        return;
    uint cell = u_TouchedCells[index];
    uvec2 span = CellSpan(cell);
    uint representative = EMPTY;
    for (uint entry = span.x; entry < span.y; ++entry)
    {
        uint id = u_CellIds[entry];
        Surfel s = u_Surfels[id];
        if (s.state.x != 0u && s.state.z != 0u)
            representative = min(representative, id);
    }
    u_CellMean[cell] = uvec2(0);
    if (representative == EMPTY)
        return;

    Surfel anchor = u_Surfels[representative];
    vec3 sum = vec3(0);
    float total = 0.0;
    float low = PT_INF, high = 0.0;
    for (uint entry = span.x; entry < span.y; ++entry)
    {
        Surfel s = u_Surfels[u_CellIds[entry]];
        if (s.state.x == 0u || s.state.z == 0u)
            continue;
        vec3 delta = s.positionRadius.xyz - anchor.positionRadius.xyz;
        float tolerance = 0.025 * min(s.positionRadius.w, anchor.positionRadius.w);
        if (s.variance.w != 0 || dot(s.normal.xyz, anchor.normal.xyz) < 0.995 ||
            max(abs(dot(delta, s.normal.xyz)), abs(dot(delta, anchor.normal.xyz))) > tolerance)
            return;
        float w = s.positionRadius.w * s.positionRadius.w * min(1.0, float(s.state.z) / 8.0);
        sum += s.mean.rgb * w;
        total += w;
        float luminance = PT_Luminance(s.mean.rgb);
        low = min(low, luminance);
        high = max(high, luminance);
    }
    if (total > 0.0 && high - low <= 0.25 * high + 0.01)
    {
        vec3 mean = sum / total;
        if (all(lessThanEqual(mean, vec3(65504.0))))
            u_CellMean[cell] = uvec2(packHalf2x16(mean.xy),
                (packHalf2x16(vec2(mean.z, 0.0)) & 65535u) | ((representative + 1u) << 16u));
    }
}

// GIBS p. 40. Resolve the containing cell, blend its first N surfels by
// distance and orientation, then use its mean for any remaining weight.
// Use the same visibility test for the mean, so it cannot reintroduce an
// occluded contribution discarded by the local reconstruction.
vec4 Gather(vec3 p, vec3 n, out float coverage)
{
    coverage = 0.0;
    uint cell = SurfelGridLookup(p - u_GridOrigin.xyz);
    if (cell == SURFEL_GRID_CELLS || u_CellCounts[cell] == 0u)
        return vec4(0);
    uvec2 cached = u_CellMean[cell];
    uint representative = EMPTY;
    uint encodedId = cached.y >> 16u;
    if (encodedId != 0u)
    {
        uint id = encodedId - 1u;
        Surfel s = u_Surfels[id];
        vec3 delta = p - s.positionRadius.xyz;
        if (dot(n, s.normal.xyz) >= 0.99 &&
            abs(dot(delta, s.normal.xyz)) <= 0.025 * s.positionRadius.w)
            representative = id;
    }
    vec3 light = vec3(0), cellLight = vec3(0);
    float total = 0.0, cellTotal = 0.0;
    uvec2 span = CellSpan(cell);
    uint visited = 0u, donors = 0u;
    for (uint entry = span.x; entry < span.y && visited < QUERY_SURFELS; ++entry)
    {
        uint id = u_CellIds[entry];
        Surfel s = u_Surfels[id];
        if (s.state.x == 0u)
            continue;
        vec3 delta = p - s.positionRadius.xyz;
        float distanceSquared = dot(delta, delta);
        float radius = s.positionRadius.w;
        bool local = distanceSquared < radius * radius;
        float alignment = smoothstep(0.75, 0.99, dot(n, s.normal.xyz));
        bool fallback = representative == EMPTY && donors < QUERY_SURFELS && s.state.z != 0u;
        if ((!local && !fallback) || alignment <= 0.0 || dot(delta, s.normal.xyz) < -0.025 * radius)
            continue;
        float len = sqrt(distanceSquared);
        float support = alignment * Visibility(id, s, delta, len);
        if (support <= 0.0)
            continue;
        float localWeight = local ? support * (1.0 - smoothstep(0.35 * radius, radius, len)) : 0.0;
        coverage += localWeight;
        visited += localWeight > 0.0 ? 1u : 0u;
        float confidence = min(1.0, float(s.state.z) / 8.0);
        // The smooth radial kernel integrates to 0.47675 of the disk area.
        // Normalize radiance weights by this area; coverage stays geometric.
        float radianceWeight = localWeight * confidence / 0.47675;
        light += s.mean.rgb * radianceWeight;
        total += radianceWeight;
        if (fallback)
        {
            float weight = support * confidence / (1.0 + distanceSquared / (radius * radius));
            cellLight += s.mean.rgb * weight;
            cellTotal += weight;
            ++donors;
        }
        if ((localWeight > 0.0 || fallback) && confidence > 0.0)
            MarkUsed(id);
    }
    if (total < 1.0 && (representative != EMPTY || cellTotal > 0.0))
    {
        light += (1.0 - total) * (representative != EMPTY ? vec3(unpackHalf2x16(cached.x), unpackHalf2x16(cached.y & 65535u).x) : cellLight / cellTotal);
        if (representative != EMPTY)
            MarkUsed(representative);
        total = 1.0;
    }
    return vec4(light / max(total, 1e-5), clamp(total, 0.0, 1.0));
}

vec4 ResolveAt(vec3 p, vec3 n)
{
    float coverage;
    return Gather(p, n, coverage);
}

bool BetterGap(float coverage, uint pixel, float bestCoverage, uint bestPixel)
{
    uint seed = PT_Pcg(u_Frame.x);
    return coverage < bestCoverage || (coverage == bestCoverage && PT_Pcg(pixel ^ seed) < PT_Pcg(bestPixel ^ seed));
}

// The same quarter-area dispatch applies lighting and reduces the 64
// coverage samples in each 16x16 full-resolution tile.
void StoreGap(uint candidate, float coverage)
{
    uint lane = gl_LocalInvocationIndex;
    uvec2 tile = gl_WorkGroupID.xy;
    uint tileIndex = tile.y * u_Frame.z + tile.x;
    uint rng = PT_InitRng(tileIndex, 0u, u_Frame.x);
    float threshold = mix(0.55, 0.80, PT_Rand(rng));
    float least = coverage;
    if (coverage >= threshold)
        candidate = EMPTY;
    g_Coverage[lane] = least;
    g_Candidate[lane] = candidate;
    barrier();
    for (uint stride = 32u; stride > 0u; stride >>= 1u)
    {
        if (lane < stride && BetterGap(g_Coverage[lane + stride], g_Candidate[lane + stride],
                                      g_Coverage[lane], g_Candidate[lane]))
        {
            g_Coverage[lane] = g_Coverage[lane + stride];
            g_Candidate[lane] = g_Candidate[lane + stride];
        }
        barrier();
    }
    if (lane != 0u)
        return;

    u_TileCandidates[tileIndex * 2u] = vec4(0);
    candidate = g_Candidate[0];
    if (candidate == EMPTY)
        return;
    uvec2 pixel = uvec2(candidate % u_Config.y, candidate / u_Config.y);
    vec3 p, n;
    if (!ReadSurface(pixel, p, n))
        return;
    vec3 viewNormal = mat3(u_View) * n;
    vec3 viewPoint = (u_View * vec4(p, 1)).xyz;
    vec3 toCamera = u_Environment.y > 0.5 ? normalize(-viewPoint) : vec3(0, 0, 1);
    float pixelSize = WorldPixelSize(p);
    float radius = SurfelRadius(p);
    float projectedTileArea = 256.0 * pixelSize * pixelSize / max(abs(dot(viewNormal, toCamera)), 0.2);
    float probability = clamp(0.9 * projectedTileArea / (PI * radius * radius), 0.15, 0.85);
    if (PT_Rand(rng) < probability)
    {
        u_TileCandidates[tileIndex * 2u] = vec4(p, 1);
        u_TileCandidates[tileIndex * 2u + 1u] = vec4(n, 0);
    }
}

#ifdef TS_SURFEL_TRACE
void SpawnSurfel(uint tileIndex)
{
    if (u_Frame.y != 0u)
        return;
    vec4 candidate = u_TileCandidates[tileIndex * 2u];
    if (candidate.w == 0.0)
        return;
    vec3 p = candidate.xyz;
    vec3 n = u_TileCandidates[tileIndex * 2u + 1u].xyz;
    vec4 clip = u_ViewProj * vec4(p, 1);
    vec2 uv = clip.xy / clip.w * 0.5 + 0.5;
    if (clip.w <= 0.0 || any(lessThan(uv, vec2(0))) || any(greaterThanEqual(uv, vec2(1))))
        return;
    vec3 projected, currentNormal;
    if (!ReadSurface(uvec2(uv * vec2(u_Config.yz)), projected, currentNormal) ||
        length(projected - p) > 2.0 * WorldPixelSize(p) || dot(n, currentNormal) < 0.95)
        return;

    // Match the G-buffer sample with the exact triangle that generated
    // it. A short normal ray avoids a second traversal from the camera.
    float reach = max(0.0002, min(0.01, WorldPixelSize(p) * 0.75));
    PTHit hit;
    if (!PT_IntersectScene(PTRay(p + n * reach, 0.0, -n, 2.0 * reach), hit))
        return;
    Anchor anchor = Anchor(hit.instance, hit.primitive, hit.bary);
    vec3 hitPosition, hitNormal;
    if (!AnchorSurface(anchor, hitPosition, hitNormal) || abs(dot(n, hitNormal)) < 0.95)
        return;
    if (dot(n, hitNormal) < 0.0)
    {
        anchor.triangleAndSide |= 0x80000000u;
        hitNormal = -hitNormal;
    }
    p = hitPosition;
    n = hitNormal;

    uint nextFree = atomicAdd(u_SpawnCount, 1u);
    if (nextFree >= u_FreeCount)
        return;
    uint id = u_Free[nextFree];
    float radius = SurfelRadius(p);
    uint cell = SurfelGridLookup(p - u_GridOrigin.xyz);
    Surfel s = Surfel(vec4(p, radius), vec4(n, radius),
        vec4(0, 0, 0, 1), vec4(0), vec4(0), uvec4(u_Frame.x, cell, 0, 0));
    u_Surfels[id] = s;
    u_Anchors[id] = anchor;
    u_LastUsed[id] = u_Frame.x;
    u_LastScreen[id] = u_Frame.x;
    ResetDepth(id, radius);
    u_GuideScale[id] = 0.0;
    InsertSurfel(id, s);
}

vec3 TraceBounce(vec3 position, vec3 direction, inout uint rng, out float hitDistance)
{
    PTRay ray = PTRay(position, 0.0, direction, PT_INF);
    PTHit hit;
    hitDistance = PT_INF;
    if (!PT_IntersectScene(ray, hit))
        return u_Environment.a > 0.0 ? SampleSkyboxLinear(u_Sky, direction) * u_Environment.a : vec3(0);

    hitDistance = hit.t;
    PTSurface bounce = PT_ReconstructSurface(hit, direction);
    PTMaterial material = u_Materials[bounce.material];
    vec3 radiance = bounce.frontFace ? material.emission.rgb : vec3(0);
    if (u_Config.x == 0u || material.metallic >= 1.0)
        return radiance;
    // GIBS pp. 141–145. Evaluate unshadowed candidates, trace one winner.
    Surface surface = Surface(bounce.position, bounce.shadingNormal, -direction, vec3(0), vec3(0), 0.0);
    uint candidateCount = min(u_Config.x, 8u);
    float weightSum = 0.0, selectedWeight = 0.0, selectedDistance = 0.0;
    LightSample chosen;
    for (uint i = 0u; i < candidateCount; ++i)
    {
        uint lightIndex = candidateCount == u_Config.x ? i :
            min(uint(PT_Rand(rng) * float(u_Config.x)), u_Config.x - 1u);
        float u = PT_Rand(rng), v = PT_Rand(rng);
        LightSample candidate;
        float distance;
        if (!PBRSampleLight(u_Lights[lightIndex], surface, vec2(u, v), candidate, distance) ||
            dot(bounce.geometricNormal, candidate.L) <= 0.0)
            continue;
        float weight = PT_Luminance(candidate.radiance * candidate.diffuseTerm);
        if (weight <= 0.0)
            continue;
        weightSum += weight;
        if (PT_Rand(rng) * weightSum < weight)
        {
            selectedWeight = weight;
            selectedDistance = distance;
            chosen = candidate;
        }
    }
    if (selectedWeight == 0.0)
        return radiance;

    PTRay shadow = PTRay(PT_OffsetOrigin(bounce.position, bounce.geometricNormal, chosen.L),
                          0.0, chosen.L, selectedDistance * 0.999);
    if (!PT_Occluded(shadow))
    {
        vec3 color = material.baseColor.rgb *
            PT_SampleBaseColor(material.baseColorTexture, MaterialUV(bounce.uv, material.tilingOffset)).rgb;
        float normalizer = weightSum * float(u_Config.x) / (selectedWeight * float(candidateCount));
        radiance += chosen.radiance * chosen.diffuseTerm * color *
            ((1.0 - material.metallic) * normalizer / PI);
    }
    return radiance;
}

#endif

void Request(uint id)
{
    u_Requests[id] = uvec2(0);
    Surfel s = u_Surfels[id];
    if (s.state.x == 0u)
        return;
    uint sinceSpawn = u_Frame.x - s.state.x;
    uint sinceUsed = u_Frame.x - u_LastUsed[id];
    uint sinceTrace = u_Frame.x - s.state.w;
    uint request;
    if (sinceSpawn < 8u || (s.state.z < 8u && sinceUsed <= 8u))
        request = 24u;
    else if (u_Environment.z > 0.0 && sinceUsed <= 8u)
        request = 24u;
    else if (sinceUsed > 8u)
        request = sinceTrace > 12u ? 1u : 0u;
    else
    {
        float brightness = max(PT_Luminance(s.shortMean.rgb), 0.04);
        float noise = PT_Luminance(sqrt(max(s.variance.rgb, vec3(0.0)))) / brightness;
        float change = max(s.shortMean.a, noise);
        request = 1u + uint(23.0 * smoothstep(0.05, 1.8, change));
    }
    if (request != 0u)
        u_Requests[id] = uvec2(atomicAdd(u_TotalRequested, request), request);
}

// Convert request intervals into ray intervals in either direction (GIBS p. 78).
void AllocateRays(uint id)
{
    uvec2 request = u_Requests[id];
    if (request.y == 0u)
        return;
    uint first = SurfelRayPrefix(request.x, u_TotalRequested, u_Config.w);
    uint end = SurfelRayPrefix(request.x + request.y, u_TotalRequested, u_Config.w);
    u_Requests[id] = uvec2(first, end - first);
    for (uint i = first; i < end; ++i)
        u_RayOwners[i] = id;
}

uint GuideBin(vec3 direction, vec3 n, vec3 t, vec3 b)
{
    vec2 plane = vec2(dot(direction, t), dot(direction, b));
    float phi = dot(plane, plane) > 1e-12 ? fract(atan(plane.y, plane.x) / (2.0 * PI) + 1.0) : 0.0;
    uvec2 texel = min(uvec2(vec2(phi, max(dot(n, direction), 0.0)) * 6.0), uvec2(5));
    return texel.y * 6u + texel.x;
}

float GuideMass(uint first, uint bin)
{
    return u_GuideCdf[first + bin] - (bin == 0u ? 0.0 : u_GuideCdf[first + bin - 1u]);
}

vec4 SampleDirection(uint id, Surfel s, inout uint rng)
{
    vec3 n = s.normal.xyz;
    vec3 t, b;
    PT_Basis(n, t, b);
    uint first = id * GUIDE_SIZE;
    float mixture = u_Environment.z == 0.0 && u_GuideScale[id] > 0.0 ?
        0.5 * smoothstep(24.0, 128.0, float(s.state.z)) : 0.0;
    float choose = PT_Rand(rng);
    float u = PT_Rand(rng), v = PT_Rand(rng);
    vec3 direction;
    uint bin;
    if (choose < mixture)
    {
        float target = PT_Rand(rng);
        uint lo = 0u, hi = GUIDE_SIZE - 1u;
        while (lo < hi)
        {
            uint mid = (lo + hi) / 2u;
            if (target < u_GuideCdf[first + mid])
                hi = mid;
            else
                lo = mid + 1u;
        }
        bin = lo;
        float phi = (float(bin % 6u) + u) * (2.0 * PI / 6.0);
        float z = (float(bin / 6u) + v) / 6.0;
        float radial = sqrt(max(0.0, 1.0 - z * z));
        direction = normalize(t * (radial * cos(phi)) + b * (radial * sin(phi)) + n * z);
    }
    else
    {
        direction = PT_CosineSample(n, u, v);
        bin = GuideBin(direction, n, t, b);
    }
    float cosinePdf = max(dot(n, direction), 0.0) / PI;
    float guidedPdf = mixture > 0.0 ? GuideMass(first, bin) * (36.0 / (2.0 * PI)) : 0.0;
    return vec4(direction, max(mix(cosinePdf, guidedPdf, mixture), 1e-8));
}

// GIBS pp. 123–126. Generate once; binning, trace and integration all
// operate on the same stored direction and density.
void CountBin(uint index)
{
    uint id = u_RayOwners[index];
    Surfel s = u_Surfels[id];
    uint rng = PT_InitRng(id, index - u_Requests[id].x, u_Frame.x);
    vec4 ray = SampleDirection(id, s, rng);
    u_RayDirection[index] = ray;
    vec3 t, b;
    PT_Basis(s.normal.xyz, t, b);
    float phi = 2.0 * PI * PT_Rand(rng);
    float radius = min(0.25 * s.positionRadius.w, 0.01) * sqrt(PT_Rand(rng));
    vec3 position = s.positionRadius.xyz + radius * (t * cos(phi) + b * sin(phi));
    u_RayOffset[index] = vec4(PT_OffsetOrigin(position, s.normal.xyz, ray.xyz) - s.positionRadius.xyz, 0);
    uint bin = SurfelRayBin(SurfelSpatialBin(s.state.y), ray.xyz);
    u_RayRanks[index] = uvec2(bin, atomicAdd(u_BinCounts[bin], 1u));
}

uint Scan64(uint value)
{
    uint lane = gl_LocalInvocationIndex;
    g_Scan[lane] = value;
    barrier();
    for (uint stride = 1u; stride < 64u; stride <<= 1u)
    {
        uint addend = lane >= stride ? g_Scan[lane - stride] : 0u;
        barrier();
        g_Scan[lane] += addend;
        barrier();
    }
    return g_Scan[lane] - value;
}

void PrepareGridDispatch()
{
    uint groups = (u_TouchedCount + 63u) / 64u;
    u_GridArgs = uvec4(groups, 1, 1, 0);
    u_GridBlockArgs = uvec4((groups + 63u) / 64u, 1, 1, 0);
}

void ScanGridCells(uint index)
{
    uint cell = index < u_TouchedCount ? u_TouchedCells[index] : SURFEL_GRID_CELLS;
    uint count = cell < SURFEL_GRID_CELLS ? u_CellCounts[cell] : 0u;
    uint offset = Scan64(count);
    if (cell < SURFEL_GRID_CELLS)
        u_CellStarts[cell] = offset;
    if (gl_LocalInvocationIndex == 63u)
        u_GridBlocks[gl_WorkGroupID.x] = offset + count;
}

void ScanGridBlocks(uint index)
{
    uint count = index < u_GridArgs.x ? u_GridBlocks[index] : 0u;
    uint offset = Scan64(count);
    if (index < u_GridArgs.x)
        u_GridBlocks[index] = offset;
    if (gl_LocalInvocationIndex == 63u)
        u_GridSuperblocks[gl_WorkGroupID.x] = offset + count;
}

void ScanGridSuperblocks()
{
    uint lane = gl_LocalInvocationIndex;
    uint count = u_GridBlockArgs.x;
    uint perLane = (count + 63u) / 64u;
    uint first = lane * perLane, end = min(first + perLane, count);
    uint total = 0u;
    for (uint i = first; i < end; ++i)
        total += u_GridSuperblocks[i];
    uint offset = Scan64(total);
    for (uint i = first; i < end; ++i)
    {
        uint previous = u_GridSuperblocks[i];
        u_GridSuperblocks[i] = offset;
        offset += previous;
    }
}

void FinalizeGridRanges(uint index)
{
    if (index >= u_TouchedCount)
        return;
    uint cell = u_TouchedCells[index];
    uint start = u_CellStarts[cell] + u_GridBlocks[index / 64u] + u_GridSuperblocks[index / 4096u];
    u_CellStarts[cell] = start;
    u_CellCounts[cell] = start;
}

void ScatterGridSurfel(uint id)
{
    uint count = u_RegistrationCount[id];
    for (uint i = 0u; i < count; ++i)
    {
        uint cell = u_Registrations[id * GRID_LINKS + i];
        u_CellIds[atomicAdd(u_CellCounts[cell], 1u)] = id;
    }
}

void ScanBins(uint index)
{
    uint count = u_BinCounts[index];
    uint offset = Scan64(count);
    u_BinOffsets[index] = offset;
    if (gl_LocalInvocationIndex == 63u)
        u_BinBlocks[gl_WorkGroupID.x] = offset + count;
}

void ScanBinBlocks()
{
    const uint blocksPerLane = SURFEL_BIN_BLOCKS / 64u;
    uint first = gl_LocalInvocationIndex * blocksPerLane;
    uint total = 0u;
    for (uint i = 0u; i < blocksPerLane; ++i)
        total += u_BinBlocks[first + i];
    uint offset = Scan64(total);
    for (uint i = 0u; i < blocksPerLane; ++i)
    {
        uint count = u_BinBlocks[first + i];
        u_BinBlocks[first + i] = offset;
        offset += count;
    }
}

void ScatterRay(uint index)
{
    uvec2 rank = u_RayRanks[index];
    uint offset = u_BinBlocks[rank.x / 64u] + u_BinOffsets[rank.x];
    u_SortedRays[offset + rank.y] = index;
}

#ifdef TS_SURFEL_TRACE
void TraceSortedRay(uint sortedIndex)
{
    uint index = u_SortedRays[sortedIndex];
    uint id = u_RayOwners[index];
    uint rng = PT_InitRng(id, (index - u_Requests[id].x) ^ 0x92b1u, u_Frame.x);
    vec3 origin = u_Surfels[id].positionRadius.xyz + u_RayOffset[index].xyz;
    float distance;
    vec3 radiance = TraceBounce(origin, u_RayDirection[index].xyz, rng, distance);
    u_RayResults[index] = vec4(radiance, distance);
}

#endif

// GIBS pp. 89–108. Relative RGB is quantized to eight bits per channel
// under a shared half-precision scale, and converted to a directional CDF.
// Rows use cos(theta) and columns azimuth, so bins have equal solid angle.
void TrainGuide(uint id)
{
    uvec2 rays = u_Requests[id];
    if (rays.y == 0u)
        return;
    vec3 n = u_Surfels[id].normal.xyz, t, b;
    PT_Basis(n, t, b);
    uint first = id * GUIDE_SIZE;
    float previousScale = u_GuideScale[id];
    vec3 radiance[GUIDE_SIZE];
    for (uint k = 0u; k < GUIDE_SIZE; ++k)
        radiance[k] = previousScale > 0.0 ? unpackUnorm4x8(u_GuideRgb[first + k]).rgb * previousScale : vec3(0);

    for (uint i = rays.x; i < rays.x + rays.y; ++i)
    {
        vec4 ray = u_RayDirection[i];
        uint bin = GuideBin(ray.xyz, n, t, b);
        float update = clamp(0.22 / (2.0 * PI * ray.w), 0.04, 0.35);
        radiance[bin] = mix(radiance[bin], u_RayResults[i].rgb, update);
    }

    float scale = 0.0;
    for (uint k = 0u; k < GUIDE_SIZE; ++k)
        scale = max(scale, max(radiance[k].x, max(radiance[k].y, radiance[k].z)));
    scale = unpackHalf2x16(packHalf2x16(vec2(min(scale, 65504.0), 0))).x;
    u_GuideScale[id] = scale;
    if (scale <= 0.0)
        return;
    float sum = 0.0;
    float cumulative[GUIDE_SIZE];
    for (uint k = 0u; k < GUIDE_SIZE; ++k)
    {
        uint packed = packUnorm4x8(vec4(radiance[k] / scale, 0));
        u_GuideRgb[first + k] = packed;
        // A small uniform floor keeps the distribution finite even when
        // a single direction has dominated the relative radiance.
        sum += 0.003 + PT_Luminance(unpackUnorm4x8(packed).rgb);
        cumulative[k] = sum;
    }
    for (uint k = 0u; k < GUIDE_SIZE; ++k)
        u_GuideCdf[first + k] = cumulative[k] / sum;
}

#ifndef TS_SURFEL_SCREEN
void Integrate(uint id)
{
    uvec2 rays = u_Requests[id];
    if (rays.y == 0u)
        return;
    Surfel s = u_Surfels[id];
    vec3 sum = vec3(0), sumSquares = vec3(0);
    for (uint i = rays.x; i < rays.x + rays.y; ++i)
    {
        vec4 result = u_RayResults[i];
        vec4 ray = u_RayDirection[i];
        vec3 contribution = result.rgb * (max(dot(ray.xyz, s.normal.xyz), 0.0) / (PI * ray.w));
        sum += contribution;
        sumSquares += contribution * contribution;
        if (result.w < 2.1 * s.positionRadius.w || s.variance.w != 0.0)
        {
            vec3 delta = u_RayOffset[i].xyz + ray.xyz * result.w;
            // A miss is effectively infinite. Avoid overflow in length().
            float distance = result.w < 1e10 ? length(delta) : PT_INF;
            vec3 direction = distance < 1e10 && distance > 1e-6 ? delta / distance : ray.xyz;
            if (RecordDepth(id, s, direction, distance))
                s.variance.w = 1.0;
        }
    }
    u_BatchMean[id] = vec4(sum / float(rays.y), s.variance.w);
    u_BatchSecond[id] = vec4(sumSquares / float(rays.y), float(u_Frame.x - u_LastScreen[id] <= 1u));
    u_Surfels[id].variance.w = s.variance.w;
}

// GIBS pp. 116–122, 179. Share this frame's observations before the
// temporal estimator. Grid membership is broad-phase; geometric normal,
// separation and radial visibility prevent sharing across surfaces.
void FilterAndAccumulate(uint id)
{
    uint count = u_Requests[id].y;
    if (count == 0u)
        return;
    Surfel s = u_Surfels[id];
    vec3 center = s.positionRadius.xyz;
    float radius = s.positionRadius.w;
    vec3 local = u_BatchMean[id].rgb;
    vec3 second = u_BatchSecond[id].rgb;
    vec3 variance = max(second - local * local, max(s.variance.rgb, vec3(0)));
    float noise = sqrt(PT_Luminance(variance)) / max(PT_Luminance(local), 0.025);
    float share = max(smoothstep(0.25, 1.25, noise), 1.0 - min(float(count) / 4.0, 1.0));
    float mass = float(count), squaresOfWeights = mass;
    vec3 weightedMean = local * mass, weightedSecond = second * mass;

    if (share > 0.0 && s.state.y < SURFEL_GRID_CELLS)
    {
        uvec2 span = CellSpan(s.state.y);
        uint donors = 0u;
        for (uint entry = span.x; entry < span.y && donors < QUERY_SURFELS; ++entry)
        {
            uint other = u_CellIds[entry];
            uint otherCount = u_Requests[other].y;
            if (other == id || otherCount == 0u)
                continue;
            vec4 neighborPosition = u_Surfels[other].positionRadius;
            vec3 neighborNormal = u_Surfels[other].normal.xyz;
            float alignment = dot(s.normal.xyz, neighborNormal);
            if (alignment <= 0.9)
                continue;
            vec3 delta = center - neighborPosition.xyz;
            float reach = radius + neighborPosition.w;
            float dist = length(delta);
            float thickness = 0.12 * min(radius, neighborPosition.w);
            float plane = max(abs(dot(delta, s.normal.xyz)), abs(dot(delta, neighborNormal)));
            if (dist >= reach || plane >= thickness)
                continue;
            vec4 neighborBatch = u_BatchMean[other];
            Surfel donor = Surfel(neighborPosition, vec4(neighborNormal, 0), vec4(0), vec4(0),
                                  vec4(0, 0, 0, neighborBatch.w), uvec4(0));
            float visible = min(Visibility(other, donor, delta, dist), Visibility(id, s, -delta, dist));
            float kernel = share * smoothstep(0.90, 0.99, alignment) *
                (1.0 - smoothstep(0.0, reach, dist)) * (1.0 - smoothstep(0.0, thickness, plane)) * visible;
            if (kernel <= 0.0)
                continue;
            ++donors;
            if (u_BatchSecond[id].w > 0.0 && kernel >= 0.02)
                atomicMax(u_LastUsed[other], u_Frame.x);
            float weight = kernel * float(otherCount);
            mass += weight;
            squaresOfWeights += weight * kernel;
            weightedMean += weight * neighborBatch.rgb;
            weightedSecond += weight * u_BatchSecond[other].rgb;
        }
    }

    vec3 mean = weightedMean / mass;
    vec3 batchVariance = max(weightedSecond / mass - mean * mean, vec3(0));
    uint confidence = uint(clamp(round(mass * mass / squaresOfWeights), float(count), 65535.0));
    UpdateSurfelMean(mean, batchVariance, s.state.z, confidence, u_Environment.z,
                     s.mean, s.shortMean, s.variance.rgb);
    // Only fields owned by this invocation are written. Other lanes read
    // immutable position/normal and the completed RayBatches buffer.
    u_Surfels[id].mean = s.mean;
    u_Surfels[id].shortMean = s.shortMean;
    u_Surfels[id].variance.xyz = s.variance.xyz;
    u_Surfels[id].state.zw = uvec2(min(s.state.z + count, 65535u), u_Frame.x);
}

#endif

// GIBS p. 179 applies GI at quarter area before upsampling it. A low-res
// texel represents the bottom-right full-res pixel in its 2×2 footprint.
ivec2 ResolveSourcePixel(ivec2 pixel)
{
    return min(2 * pixel + 1, ivec2(u_Config.yz) - 1);
}

vec4 Upsample(ivec2 pixel)
{
    ivec2 own = pixel / 2;
    if (ResolveSourcePixel(own) == pixel)
        return imageLoad(u_LowAccum, own);
    vec3 p, n;
    if (!ReadSurface(uvec2(pixel), p, n))
        return vec4(0);
    vec2 uv = (vec2(pixel) - 1.0) * 0.5;
    ivec2 base = ivec2(floor(uv));
    vec2 fraction = fract(uv);
    ivec2 maxCoord = imageSize(u_LowAccum) - 1;
    float total = 0.0;
    vec4 lighting = vec4(0);
    float planeTolerance = max(0.001, 1.5 * WorldPixelSize(p));
    for (int y = 0; y < 2; ++y)
        for (int x = 0; x < 2; ++x)
        {
            float bilinear = (x == 0 ? 1.0 - fraction.x : fraction.x) *
                             (y == 0 ? 1.0 - fraction.y : fraction.y);
            if (bilinear == 0.0)
                continue;
            ivec2 samplePixel = clamp(base + ivec2(x, y), ivec2(0), maxCoord);
            ivec2 source = ResolveSourcePixel(samplePixel);
            vec3 q, direction;
            if (!ReadSurface(uvec2(source), q, direction))
                continue;
            float separation = max(abs(dot(q - p, n)), abs(dot(q - p, direction)));
            float weight = bilinear * smoothstep(0.90, 0.99, dot(n, direction)) *
                           (1.0 - smoothstep(0.25 * planeTolerance, planeTolerance, separation));
            vec4 sampleLighting = imageLoad(u_LowAccum, samplePixel);
            // Interpolate premultiplied irradiance wherever the surfaces agree.
            lighting += vec4(sampleLighting.rgb * sampleLighting.a, sampleLighting.a) * weight;
            total += weight;
        }
    if (total <= 1e-4 || lighting.a <= 1e-4)
        return ResolveAt(p, n);
    return vec4(lighting.rgb / lighting.a, lighting.a / total);
}

// Display the actual oriented disk footprint on the visible scene geometry.
vec4 VisualizeSurfels(uvec2 pixel)
{
    vec3 p, n;
    if (!ReadSurface(pixel, p, n))
        return vec4(0.025, 0.03, 0.04, 1.0);
    vec3 background = vec3(0.065, 0.075, 0.09) * (0.75 + 0.25 * abs(n.z));
    uint cell = SurfelGridLookup(p - u_GridOrigin.xyz);
    if (cell == SURFEL_GRID_CELLS)
        return vec4(background, 1);
    uint selected = EMPTY;
    float best = 1.0;
    uvec2 span = CellSpan(cell);
    for (uint entry = span.x; entry < span.y; ++entry)
    {
        uint id = u_CellIds[entry];
        if (PT_Pcg(id) % max(1u, pc.stage.y) != 0u)
            continue;
        Surfel s = u_Surfels[id];
        if (s.state.x == 0u || dot(n, s.normal.xyz) < 0.9)
            continue;
        vec3 delta = p - s.positionRadius.xyz;
        float distanceToPlane = dot(delta, s.normal.xyz);
        if (abs(distanceToPlane) > max(0.04 * s.positionRadius.w, 0.35 * WorldPixelSize(p)))
            continue;
        float diskDistance = length(delta - s.normal.xyz * distanceToPlane) / s.positionRadius.w;
        if (diskDistance < best || (diskDistance == best && id < selected))
        {
            selected = id;
            best = diskDistance;
        }
    }
    if (selected == EMPTY)
        return vec4(background, 1);
    uint hash = PT_Pcg(selected ^ 0x72435u);
    vec3 color = 0.25 + 0.6 * vec3(hash & 255u, (hash >> 8u) & 255u, (hash >> 16u) & 255u) / 255.0;
    float line = clamp(WorldPixelSize(p) / u_Surfels[selected].positionRadius.w, 0.035, 0.20);
    color *= 1.0 - 0.55 * smoothstep(1.0 - line, 1.0, best);
    color = mix(color, vec3(0.95), 1.0 - smoothstep(0.65 * line, 1.35 * line, best));
    return vec4(color, 1);
}

void main()
{
    uint index = gl_WorkGroupID.x * 64u + gl_LocalInvocationIndex;
    uint stage = pc.stage.x;
#ifdef TS_SURFEL_TRACE
    if (stage == 3u)
    {
        if (index < u_Frame.z * u_Frame.w)
            SpawnSurfel(index);
    }
    else if (index < u_Config.w)
        TraceSortedRay(index);
#elif defined(TS_SURFEL_SCREEN)
    if (stage == 27u)
        BuildCellMean(index);
    else if (stage == 18u)
    {
        ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
        if (all(lessThan(pixel, ivec2(u_Config.yz))))
            imageStore(u_SurfaceData, pixel, ReconstructSurface(pixel));
    }
    else if (stage == 12u)
    {
        ClearUsedInGroup();
        ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
        uint candidate = EMPTY;
        float coverage = 1.0;
        if (all(lessThan(pixel, imageSize(u_LowAccum))))
        {
            ivec2 source = ResolveSourcePixel(pixel);
            vec3 p, n;
            vec4 result = vec4(0);
            if (ReadSurface(uvec2(source), p, n))
            {
                result = Gather(p, n, coverage);
                candidate = uint(source.y) * u_Config.y + uint(source.x);
            }
            else
            {
                // A thin feature can miss the representative pixel.
                // Its own full-resolution lighting is handled by upsampling.
                for (uint i = 0u; i < 3u && candidate == EMPTY; ++i)
                {
                    uvec2 samplePixel = uvec2(pixel) * 2u + uvec2(i & 1u, i >> 1u);
                    if (all(lessThan(samplePixel, u_Config.yz)) && ReadSurface(samplePixel, p, n))
                    {
                        Gather(p, n, coverage);
                        candidate = samplePixel.y * u_Config.y + samplePixel.x;
                    }
                }
            }
            imageStore(u_LowAccum, pixel, result);
        }
        StoreGap(candidate, coverage);
    }
    else if (stage == 19u || stage == 20u)
    {
        uvec2 pixel = gl_GlobalInvocationID.xy;
        if (all(lessThan(pixel, u_Config.yz)))
            imageStore(u_SurfelView, ivec2(pixel), stage == 19u ? VisualizeSurfels(pixel) : vec4(0));
    }
    else if (stage == 13u || stage == 16u)
    {
        if (stage == 16u)
            ClearUsedInGroup();
        uvec2 pixel = gl_GlobalInvocationID.xy;
        if (all(lessThan(pixel, u_Config.yz)))
            imageStore(u_Accum, ivec2(pixel), stage == 16u ? Upsample(ivec2(pixel)) : vec4(0));
    }
#else
    if (stage == 0u)
    {
        if (index < SURFEL_GRID_CELLS)
            u_CellCounts[index] = 0u;
        if (index < SURFEL_BIN_COUNT)
            u_BinCounts[index] = 0u;
        if (index == 0u)
        {
            u_FreeCount = 0u;
            u_SpawnCount = 0u;
            u_TotalRequested = 0u;
            u_TouchedCount = 0u;
        }
    }
    else if (stage == 1u)
    {
        u_RegistrationCount[index] = 0u;
        Surfel s = u_Surfels[index];
        if (u_Frame.y != 0u || s.state.x == 0u || u_Frame.x - u_LastUsed[index] > RECYCLE_AGE || !RemapSurfel(index, s))
        {
            u_Surfels[index].state.x = 0u;
            u_Free[atomicAdd(u_FreeCount, 1u)] = index;
        }
        else
        {
            s.positionRadius.w = SurfelRadius(s.positionRadius.xyz);
            float diameter = 2.0 * s.positionRadius.w;
            float scale = u_DepthScale[index];
            if (diameter > scale || diameter < 0.25 * scale)
            {
                ResetDepth(index, s.positionRadius.w);
                s.variance.w = 0.0;
            }
            s.normal.w = min(s.normal.w, s.positionRadius.w);
            s.state.y = SurfelGridLookup(s.positionRadius.xyz - u_GridOrigin.xyz);
            u_Surfels[index] = s;
            InsertSurfel(index, s);
        }
    }
    else if (stage == 14u)
        RecycleSurfel(index);
    else if (stage == 21u)
    {
        if (index == 0u)
            PrepareGridDispatch();
    }
    else if (stage == 22u)
        ScanGridCells(index);
    else if (stage == 23u)
        ScanGridBlocks(index);
    else if (stage == 24u)
        ScanGridSuperblocks();
    else if (stage == 25u)
        FinalizeGridRanges(index);
    else if (stage == 26u)
        ScatterGridSurfel(index);
    else if (stage == 28u)
        TrainGuide(index);
    else if (stage == 29u)
    {
        if (index == 0u)
            u_RayArgs = uvec4(u_TotalRequested == 0u ? 0u : (u_Config.w + 63u) / 64u, 1, 1, 0);
    }
    else if (stage == 4u)
        Request(index);
    else if (stage == 5u)
        AllocateRays(index);
    else if (stage == 7u)
        ScanBins(index);
    else if (stage == 8u)
        ScanBinBlocks();
    else if (stage == 11u)
        Integrate(index);
    else if (stage == 17u)
        FilterAndAccumulate(index);
    else if (index < u_Config.w)
    {
        if (stage == 6u)
            CountBin(index);
        else if (stage == 9u)
            ScatterRay(index);
    }
#endif
}

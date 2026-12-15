#shader compute
#version 460
#extension GL_EXT_ray_query : require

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
    mat4 u_View;
    vec4 u_Camera; // xyz: world-space center of the grid
    vec4 u_Environment; // world units per pixel at unit view depth, perspective flag, light edit blend floor, sky intensity
    uvec4 u_Config;      // light count, viewport width, height, ray budget
    uvec4 u_Frame;       // frame, reset, tile columns, tile rows
};

#define PT_CUSTOM_FRAME
#define PT_RAY_INSTANCE_MASK 0x01u
#include "include/PathTraceTraceRayQuery.glsl"
#include "include/PathTraceMaterial.glsl"
#include "include/GBuffer.glsl"
#include "include/PBR.glsl"
#include "include/SurfelMean.glsl"
#include "include/SurfelFilters.glsl"
#include "include/SurfelGrid.glsl"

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
layout(std430, binding = 7) buffer Grid
{
    uint u_Heads[SURFEL_GRID_CELLS];
    uint u_Links[CAPACITY * GRID_LINKS];
};
layout(std430, binding = 8) buffer Work
{
    uint u_FreeCount, u_SpawnCount, u_TotalRequested, u_WorkPadding;
    uint u_Free[CAPACITY];
    uint u_LastUsed[CAPACITY];
    uvec2 u_Requests[CAPACITY]; // exclusive prefix and requested rays
};
struct DepthMoment
{
    vec2 moments;
    float farthest;
    uint samples;
};
layout(std430, binding = 15) buffer DepthMoments { DepthMoment u_Moments[CAPACITY * DEPTH_TEXELS]; };
layout(std430, binding = 16) buffer TileCandidates { uint u_TileCandidates[]; };
layout(std430, binding = 17) buffer Rays
{
    uint u_RayOwners[MAX_RAYS];
    uvec2 u_RayRanks[MAX_RAYS]; // bin and rank within that bin
    uint u_SortedRays[MAX_RAYS]; // source ray indices in bin order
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
        atomicMax(u_LastUsed[id], u_Frame.x);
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
               SurfelGridRadiusLimit(p - u_Camera.xyz));
}

// The .45-cell radius bound limits a disk to 8 center cells and, on each
// of at most 3 signed faces, 3×3 angular cells in at most 2 radial slices.
void InsertGridCell(uint id, uint cell, inout uint count)
{
    uint node = id * GRID_LINKS + count++;
    u_Links[node] = atomicExchange(u_Heads[cell], node);
}

void InsertSurfel(uint id, Surfel s)
{
    vec3 p = s.positionRadius.xyz - u_Camera.xyz;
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
}

vec2 DepthUV(vec3 direction, vec3 normal)
{
    vec3 tangent, bitangent;
    PT_Basis(normal, tangent, bitangent);
    vec3 local = vec3(dot(direction, tangent), dot(direction, bitangent), max(dot(direction, normal), 0.0));
    vec2 diamond = local.xy / max(dot(abs(local), vec3(1)), 1e-5);
    return 0.5 + 0.5 * vec2(diamond.x + diamond.y, diamond.x - diamond.y);
}

uint DepthIndex(uint id, ivec2 texel)
{
    return id * DEPTH_TEXELS + uint(texel.y * 4 + texel.x);
}

// GIBS pp. 47–57. Store the moments in world units so that a moving
// camera does not rescale previously observed distances.
void RecordDepth(uint id, Surfel s, vec3 direction, float hitDistance)
{
    float diameter = 2.0 * s.positionRadius.w;
    if (hitDistance > diameter)
        return;
    ivec2 texel = clamp(ivec2(4.0 * DepthUV(direction, s.normal.xyz)), ivec2(0), ivec2(3));
    uint index = DepthIndex(id, texel);
    DepthMoment depth = u_Moments[index];
    if (depth.farthest > diameter)
        depth = DepthMoment(vec2(0), 0.0, 0u);
    depth.samples = min(depth.samples + 1u, 16777216u);
    depth.moments += (vec2(hitDistance, hitDistance * hitDistance) - depth.moments) / float(depth.samples);
    depth.farthest = max(depth.farthest, hitDistance);
    u_Moments[index] = depth;
}

vec2 ReadDepthMoment(uint id, ivec2 texel, float diameter)
{
    DepthMoment depth = u_Moments[DepthIndex(id, texel)];
    return depth.samples == 0u || depth.farthest > diameter ? vec2(diameter, diameter * diameter) : depth.moments;
}

float Visibility(uint id, Surfel s, vec3 delta, float len)
{
    if (len <= 1e-5)
        return 1.0;
    float radius = s.positionRadius.w;
    if (dot(delta, s.normal.xyz) < -0.025 * radius)
        return 0.0;
    if (s.variance.w == 0.0)
        return 1.0;

    vec2 uv = clamp(4.0 * DepthUV(delta / len, s.normal.xyz) - 0.5, 0.0, 3.0);
    ivec2 lo = ivec2(uv), hi = min(lo + 1, ivec2(3));
    vec2 t = fract(uv);
    float diameter = 2.0 * radius;
    vec2 moments = mix(mix(ReadDepthMoment(id, lo, diameter),
                           ReadDepthMoment(id, ivec2(hi.x, lo.y), diameter), t.x),
                       mix(ReadDepthMoment(id, ivec2(lo.x, hi.y), diameter),
                           ReadDepthMoment(id, hi, diameter), t.x), t.y);
    return SurfelVisibility(moments, min(len, diameter));
}

bool DensityCandidate(uint id, Surfel s)
{
    return s.positionRadius.w > 1.20 * s.normal.w && (PT_Pcg(id) & 3u) != 0u;
}

float RetainedCoverage(vec3 p, vec3 n, uint self)
{
    uint cell = SurfelGridLookup(p - u_Camera.xyz);
    if (cell == SURFEL_GRID_CELLS)
        return 0.0;
    float coverage = 0.0;
    uint node = u_Heads[cell];
    for (uint i = 0u; node != EMPTY && i < QUERY_SURFELS; ++i)
    {
        uint id = node / GRID_LINKS;
        Surfel s = u_Surfels[id];
        node = u_Links[node];
        if (id == self || s.state.z < 8u || DensityCandidate(id, s))
            continue;
        float alignment = smoothstep(0.75, 0.99, dot(n, s.normal.xyz));
        vec3 delta = p - s.positionRadius.xyz;
        float distance = length(delta);
        float r = s.positionRadius.w;
        if (alignment <= 0.0 || distance >= r)
            continue;
        coverage += alignment * (1.0 - smoothstep(0.35 * r, r, distance)) * Visibility(id, s, delta, distance);
        if (coverage >= 1.0)
            break;
    }
    return coverage;
}

// Close/far rescaling (p. 24) can leave redundant surfels. Only retire a
// grown disk when retained neighbors already cover its center and rim.
// Pool pressure also biases the recycling of noncontributing records (p. 29).
void MarkRetiredSurfel(uint id)
{
    u_Requests[id].x = 0u;
    Surfel s = u_Surfels[id];
    if (s.state.x == 0u)
        return;
    uint unused = u_Frame.x - u_LastUsed[id];
    // The free list has been counted and new surfels have yet to consume it.
    float pressure = 1.0 - min(1.0, float(u_FreeCount) / float(CAPACITY / 16u));
    float distance = length(s.positionRadius.xyz - u_Camera.xyz);
    uint rng = PT_InitRng(id, unused, u_Frame.x);
    float probability = pressure * smoothstep(8.0, 32.0, float(unused)) * mix(0.25, 1.0, distance / (distance + 8.0));
    if (PT_Rand(rng) < probability)
    {
        u_Requests[id].x = 1u;
        return;
    }
    if (!DensityCandidate(id, s) || RetainedCoverage(s.positionRadius.xyz, s.normal.xyz, id) < 1.0)
        return;
    vec3 t, b;
    PT_Basis(s.normal.xyz, t, b);
    for (int i = 0; i < 8; ++i)
    {
        float angle = 0.25 * PI * float(i);
        vec3 q = s.positionRadius.xyz + 0.8 * s.positionRadius.w * (t * cos(angle) + b * sin(angle));
        if (RetainedCoverage(q, s.normal.xyz, id) < 1.0)
            return;
    }
    u_Requests[id].x = 1u;
}

// GIBS p. 40. Resolve the containing cell, blend its first N surfels by
// distance and orientation, then use its mean for any remaining weight.
// Use the same visibility test for the mean, so it cannot reintroduce an
// occluded contribution discarded by the local reconstruction.
vec4 Gather(vec3 p, vec3 n, bool resolve, float coverageLimit)
{
    uint cell = SurfelGridLookup(p - u_Camera.xyz);
    if (cell == SURFEL_GRID_CELLS)
        return vec4(0);
    vec3 light = vec3(0), cellLight = vec3(0);
    float total = 0.0, cellTotal = 0.0;
    uint node = u_Heads[cell], visited = 0u;
    while (node != EMPTY && (visited < QUERY_SURFELS || (resolve && total < 1.0)))
    {
        uint id = node / GRID_LINKS;
        Surfel s = u_Surfels[id];
        node = u_Links[node];
        if (s.state.x == 0u)
            continue;
        vec3 delta = p - s.positionRadius.xyz;
        float distanceSquared = dot(delta, delta);
        float radius = s.positionRadius.w;
        bool local = visited < QUERY_SURFELS && distanceSquared < radius * radius;
        if ((!resolve && !local) || dot(delta, s.normal.xyz) < -0.025 * radius)
            continue;
        float support = smoothstep(0.75, 0.99, dot(n, s.normal.xyz));
        if (resolve)
            support *= min(1.0, float(s.state.z) / 8.0);
        if (support <= 0.0)
            continue;
        float len = sqrt(distanceSquared);
        float weight = support * Visibility(id, s, delta, len);
        float localWeight = local ? weight * (1.0 - smoothstep(0.35 * radius, radius, len)) : 0.0;
        visited += localWeight > 0.0 ? 1u : 0u;
        total += localWeight;
        if (!resolve)
        {
            // Weights are nonnegative, so this point cannot beat the
            // current tile candidate once its partial sum exceeds the limit.
            if (total > coverageLimit)
                return vec4(0, 0, 0, 1);
            continue;
        }
        light += s.mean.rgb * localWeight;
        float relativeDistance = len / radius;
        float cellWeight = 1.0 / (1.0 + relativeDistance * relativeDistance);
        cellLight += s.mean.rgb * (cellWeight * weight);
        cellTotal += cellWeight * support;
        if (weight > 0.0)
            MarkUsed(id);
    }
    if (resolve && total < 1.0 && cellTotal > 0.0)
    {
        light += (1.0 - total) * cellLight / cellTotal;
        total = 1.0;
    }
    return vec4(light / max(total, 1e-5), clamp(total, 0.0, 1.0));
}

bool BetterGap(float coverage, uint pixel, float bestCoverage, uint bestPixel)
{
    uint seed = PT_Pcg(u_Frame.x);
    return coverage < bestCoverage || (coverage == bestCoverage && PT_Pcg(pixel ^ seed) < PT_Pcg(bestPixel ^ seed));
}

void FindGap()
{
    uint lane = gl_LocalInvocationIndex;
    uvec2 tile = gl_WorkGroupID.xy;
    uint tileIndex = tile.y * u_Frame.z + tile.x;
    uint rng = PT_InitRng(tileIndex, 0u, u_Frame.x);
    float threshold = mix(0.55, 0.80, PT_Rand(rng));
    float least = threshold;
    uint candidate = EMPTY;
    for (uint i = 0u; i < 4u; ++i)
    {
        uvec2 pixel = tile * 16u + 2u * gl_LocalInvocationID.xy + uvec2(i & 1u, i >> 1u);
        vec3 p, n;
        if (all(lessThan(pixel, u_Config.yz)) && ReadSurface(pixel, p, n))
        {
            float coverage = Gather(p, n, false, least).a;
            uint index = pixel.y * u_Config.y + pixel.x;
            if (coverage < threshold && BetterGap(coverage, index, least, candidate))
            {
                least = coverage;
                candidate = index;
            }
        }
    }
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

    u_TileCandidates[tileIndex] = EMPTY;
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
        u_TileCandidates[tileIndex] = candidate;
}

void SpawnSurfel(uint tileIndex)
{
    uint candidate = u_TileCandidates[tileIndex];
    if (candidate == EMPTY)
        return;
    uint nextFree = atomicAdd(u_SpawnCount, 1u);
    if (nextFree >= u_FreeCount)
        return;
    uvec2 pixel = uvec2(candidate % u_Config.y, candidate / u_Config.y);
    vec3 p, n;
    if (!ReadSurface(pixel, p, n))
        return;

    uint id = u_Free[nextFree];
    float radius = SurfelRadius(p);
    uint cell = SurfelGridLookup(p - u_Camera.xyz);
    Surfel s = Surfel(vec4(p, radius), vec4(n, radius),
        vec4(0, 0, 0, 1), vec4(0), vec4(0), uvec4(u_Frame.x, cell, 0, 0));
    u_Surfels[id] = s;
    u_LastUsed[id] = u_Frame.x;
    for (uint bin = 0u; bin < DEPTH_TEXELS; ++bin)
        u_Moments[id * DEPTH_TEXELS + bin] = DepthMoment(vec2(0), 0.0, 0u);
    InsertSurfel(id, s);
}

vec3 TraceBounce(Surfel s, vec3 direction, inout uint rng, out float hitDistance)
{
    vec3 position = s.positionRadius.xyz;
    PTRay ray = PTRay(PT_OffsetOrigin(position, s.normal.xyz, direction), 0.0, direction, PT_INF);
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
    if (sinceSpawn < 8u)
        request = 12u;
    else if (u_Environment.z > 0.0 && sinceUsed <= 8u)
        request = 12u;
    else if (sinceUsed > 8u)
        request = sinceTrace > 12u ? 1u : 0u;
    else
    {
        float brightness = max(PT_Luminance(s.shortMean.rgb), 0.04);
        float noise = PT_Luminance(sqrt(max(s.variance.rgb, vec3(0.0)))) / brightness;
        float change = max(s.shortMean.a, noise);
        request = 2u + uint(6.0 * clamp(change, 0.0, 1.0));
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

vec3 RayDirection(uint id, uint index, Surfel s, out uint rng)
{
    rng = PT_InitRng(id, index - u_Requests[id].x, u_Frame.x);
    float u = PT_Rand(rng);
    float v = PT_Rand(rng);
    return PT_CosineSample(s.normal.xyz, u, v);
}

// GIBS pp. 123–126. Count, scan, and scatter before issuing any ray queries.
void CountBin(uint index)
{
    uint id = u_RayOwners[index], rng;
    Surfel s = u_Surfels[id];
    vec3 direction = RayDirection(id, index, s, rng);
    uint bin = SurfelRayBin(s.state.y, direction);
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

void TraceSortedRay(uint sortedIndex)
{
    uint index = u_SortedRays[sortedIndex];
    uint id = u_RayOwners[index], rng;
    Surfel s = u_Surfels[id];
    vec3 direction = RayDirection(id, index, s, rng);
    float distance;
    vec3 radiance = TraceBounce(s, direction, rng, distance);
    u_RayResults[index] = vec4(radiance, distance);
}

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
        sum += result.rgb;
        sumSquares += result.rgb * result.rgb;
        if (result.w <= 2.0 * s.positionRadius.w)
        {
            uint rng;
            RecordDepth(id, s, RayDirection(id, i, s, rng), result.w);
            s.variance.w = 1.0;
        }
    }
    u_BatchMean[id] = vec4(sum / float(rays.y), s.variance.w);
    u_BatchSecond[id] = vec4(sumSquares / float(rays.y), 0);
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
        uint node = u_Heads[s.state.y], donors = 0u;
        while (node != EMPTY && donors < QUERY_SURFELS)
        {
            uint other = node / GRID_LINKS;
            node = u_Links[node];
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
        return Gather(p, n, true, 1.0);
    return vec4(lighting.rgb / lighting.a, lighting.a / total);
}

// Display the actual oriented disk footprint on the visible scene geometry.
vec4 VisualizeSurfels(uvec2 pixel)
{
    vec3 p, n;
    if (!ReadSurface(pixel, p, n))
        return vec4(0.025, 0.03, 0.04, 1.0);
    vec3 background = vec3(0.065, 0.075, 0.09) * (0.75 + 0.25 * abs(n.z));
    uint cell = SurfelGridLookup(p - u_Camera.xyz);
    if (cell == SURFEL_GRID_CELLS)
        return vec4(background, 1);
    uint selected = EMPTY;
    float best = 1.0;
    uint node = u_Heads[cell];
    while (node != EMPTY)
    {
        uint id = node / GRID_LINKS;
        node = u_Links[node];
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
    if (stage == 0u)
    {
        if (index < SURFEL_GRID_CELLS)
            u_Heads[index] = EMPTY;
        if (index < SURFEL_BIN_COUNT)
            u_BinCounts[index] = 0u;
        if (index == 0u)
        {
            u_FreeCount = 0u;
            u_SpawnCount = 0u;
            u_TotalRequested = 0u;
        }
    }
    else if (stage == 1u)
    {
        Surfel s = u_Surfels[index];
        if (u_Frame.y != 0u || s.state.x == 0u || u_Frame.x - u_LastUsed[index] > RECYCLE_AGE)
        {
            u_Surfels[index].state.x = 0u;
            u_Free[atomicAdd(u_FreeCount, 1u)] = index;
        }
        else
        {
            s.positionRadius.w = SurfelRadius(s.positionRadius.xyz);
            s.normal.w = min(s.normal.w, s.positionRadius.w);
            s.state.y = SurfelGridLookup(s.positionRadius.xyz - u_Camera.xyz);
            u_Surfels[index] = s;
            InsertSurfel(index, s);
        }
    }
    else if (stage == 14u)
        MarkRetiredSurfel(index);
    else if (stage == 15u)
    {
        // Delay reuse until the next rebuild, when the retired links are gone.
        if (u_Requests[index].x != 0u)
            u_Surfels[index].state.x = 0u;
    }
    else if (stage == 2u)
        FindGap();
    else if (stage == 3u)
    {
        if (index < u_Frame.z * u_Frame.w)
            SpawnSurfel(index);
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
        if (any(greaterThanEqual(pixel, imageSize(u_LowAccum))))
            return;
        vec3 p, n;
        vec4 result = vec4(0);
        if (ReadSurface(uvec2(ResolveSourcePixel(pixel)), p, n))
            result = Gather(p, n, true, 1.0);
        imageStore(u_LowAccum, pixel, result);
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
    else if (u_TotalRequested != 0u && index < u_Config.w)
    {
        if (stage == 6u)
            CountBin(index);
        else if (stage == 9u)
            ScatterRay(index);
        else
            TraceSortedRay(index);
    }
}

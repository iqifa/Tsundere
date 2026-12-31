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
    uvec4 u_Geometry;    // remap, previous/current counts, flags: bounce/cutout/probe reset/relight/edit/cosine-only, lightcut size << 6
    uvec4 u_Frame;       // frame, reset, tile columns, tile rows
    vec4 u_Disk;         // target pixel radius, minimum world radius, max unused frames, reserved
};

#define PT_CUSTOM_FRAME
#define PT_RAY_INSTANCE_MASK 0x01u
#ifdef TS_SURFEL_TRACE
#include "PathTraceTraceRayQuery.glsl"
#else
#define BVH_NO_NODE_BUFFERS
#include "PathTraceCommon.glsl"
#ifndef TS_SURFEL_SCREEN
#include "SurfelCoverage.glsl"
#endif
#endif
#include "GBuffer.glsl"
#include "PBR.glsl"
#include "SurfelMean.glsl"
#include "SurfelFilters.glsl"
#include "SurfelGrid.glsl"

layout(local_size_x = 8, local_size_y = 8) in;
layout(push_constant) uniform SurfelStage { uvec4 stage; } pc;

const uint CAPACITY = 32768u;
const uint BOUNCE_SEEDS = 256u;
const uint SCREEN_RESERVE = CAPACITY / 5u;
const uint EMPTY = 0xffffffffu;
const uint GRID_LINKS = 64u;
const uint QUERY_SURFELS = 48u;
const uint DENSE_CELLS = 1024u;
const uint DEPTH_TEXELS = 16u;
const uint MAX_RAYS = 131072u;

struct Surfel
{
    vec4 positionRadius;
    vec4 normal;       // xyz: geometric disk normal, w: smallest radius since spawn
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
    vec4 u_BuiltGridOrigin; // remains valid until the next grid build, even when the camera crosses a cell
};
layout(std430, binding = 23) buffer GridBuild
{
    uint u_TouchedCells[SURFEL_GRID_CELLS];
    uint u_Registrations[CAPACITY * GRID_LINKS];
    uint u_RegistrationCount[CAPACITY];
    uint u_GridBlocks[GRID_BLOCKS];
    uint u_GridSuperblocks[GRID_SUPERBLOCKS];
    uint u_DenseSlots[CAPACITY * GRID_LINKS / QUERY_SURFELS + 1u];
    uint u_DenseCells[DENSE_CELLS];
};
layout(std430, binding = 25) buffer CellMeans { uvec2 u_CellMean[SURFEL_GRID_CELLS]; };
layout(std430, binding = 24) buffer Indirect
{
    uvec4 u_GridArgs, u_GridBlockArgs, u_RayArgs, u_DenseArgs, u_ActiveArgs;
};
layout(std430, binding = 34) writeonly buffer DiskStats { uvec4 u_DiskStats; uvec4 u_RayStats; };

uint SurfelThreadIndex()
{
    return gl_WorkGroupID.x * 64u + gl_LocalInvocationIndex;
}

uvec2 CellSpan(uint cell)
{
    uint end = u_CellCounts[cell];
    return end == 0u ? uvec2(0) : uvec2(u_CellStarts[cell], end);
}

layout(std430, binding = 8) buffer Work
{
    uint u_FreeCount, u_SpawnCount, u_TotalRequested, u_TouchedCount;
    uint u_Slots[CAPACITY]; // free list until Spawn, then compact active IDs after Scatter
    uint u_LastUsed[CAPACITY];
    uint u_LastScreen[CAPACITY];
    uvec2 u_Requests[CAPACITY]; // exclusive prefix and requested rays
    // Propagate the original screen timestamp, never refresh it in a bounce cycle.
    uint u_Reach[2 * CAPACITY];
};

uint ActiveRayBudget()
{
    return min(u_TotalRequested, u_Config.w);
}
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
    vec4 u_RayResults[MAX_RAYS]; // RGB radiance, hit distance (-1 for directions clipped by the face)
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
    // Low half: binary16 RGB scale. High half: training rays, independent
    // of the irradiance confidence reduced during smooth deformation.
    uint u_GuideState[CAPACITY];
};

struct Anchor
{
    uint instance;
    uint triangleAndSide;
    vec2 bary;
};
layout(std430, binding = 30) buffer Anchors
{
    Anchor u_Anchors[CAPACITY];
    vec4 u_LightingNormal[CAPACITY]; // interpolated vertex normal and its cosine with the face
    Anchor u_BounceSeeds[BOUNCE_SEEDS]; // sparse uncovered diffuse hits, consumed next frame
    Anchor u_Ahead[]; // bounded same-frame scratch for the leading edge
};
layout(std430, binding = 31) readonly buffer InstanceRemap { uint u_InstanceRemap[]; };

bool AnchorSurface(Anchor anchor, out vec3 p, out vec3 n, out vec4 lighting)
{
    BVHInstance instance = u_BVHInstances[anchor.instance];
    uint tri = instance.triangleOffset + (anchor.triangleAndSide & 0x7fffffffu);
    BVHTriangle triangle = u_BVHTriangles[tri];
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

    // Follow the deformed mesh at this exact anchor, including off-screen.
    // Normal maps belong to the material, never to the geometric disk.
    BVHTriangleAttrib v = u_BVHTriangleAttribs[tri];
    vec3 ns = transpose(mat3(instance.worldToObject)) *
        (v.n0.xyz * (1.0 - anchor.bary.x - anchor.bary.y) + v.n1.xyz * anchor.bary.x + v.n2.xyz * anchor.bary.y);
    float len2 = dot(ns, ns);
    ns = len2 > 1e-16 ? ns * inversesqrt(len2) : n;
    if (dot(ns, n) < 0.0)
        ns = -ns;
    float cosine = dot(ns, n);
    // Fade grazing or inconsistent vertex normals back to the face. Keep
    // exactly flat faces in their original tangent frame.
    if (cosine < 0.9)
        ns = normalize(mix(n, ns, smoothstep(0.5, 0.9, cosine)));
    lighting = cosine < 0.9999999 ? vec4(ns, dot(ns, n)) : vec4(n, 1);
    return true;
}

#ifndef TS_SURFEL_SCREEN
void ResetDepth(uint id, float radius);

// Both live disks and pending bounce hits refer to the previous instance table.
bool RefreshAnchor(inout Anchor anchor)
{
    if (u_Geometry.x != 0u)
    {
        if (anchor.instance >= u_Geometry.y)
            return false;
        anchor.instance = u_InstanceRemap[anchor.instance];
    }
    return anchor.instance < u_Geometry.z && ((u_Geometry.w & 2u) == 0u ||
        PT_Covered(anchor.instance, anchor.triangleAndSide & 0x7fffffffu, anchor.bary));
}

bool RemapSurfel(uint id, inout Surfel s)
{
    bool remap = u_Geometry.x != 0u;
    bool retest = (u_Geometry.w & 2u) != 0u && (u_Geometry.w & 16u) != 0u;
    if (!remap && !retest)
        return true;
    Anchor anchor = u_Anchors[id];
    if (!RefreshAnchor(anchor))
        return false;
    if (!remap)
        return true;
    vec3 p, n;
    vec4 lighting;
    if (!AnchorSurface(anchor, p, n, lighting))
        return false;
    u_Anchors[id] = anchor;
    vec3 previous = u_LightingNormal[id].xyz;
    float alignment = min(dot(n, s.normal.xyz), dot(lighting.xyz, previous));
    if (distance(p, s.positionRadius.xyz) > 1e-4 || alignment < 0.99999)
    {
        bool discontinuity = distance(p, s.positionRadius.xyz) > 4.0 * s.positionRadius.w || alignment < 0.9;
        // Duff's tangent frame changes hemisphere at z=0. Do not reuse
        // its azimuth bins in the new basis, even for a small rotation.
        if (discontinuity || (lighting.z < 0.0) != (previous.z < 0.0))
            u_GuideState[id] = 0u;
        u_LightingNormal[id] = lighting;
        s.positionRadius.xyz = p;
        s.normal.xyz = n;
        if (discontinuity)
        {
            s.normal.w = s.positionRadius.w;
            s.state.z = 0u;
            s.variance = vec4(0);
            s.shortMean = vec4(0);
            s.mean = vec4(0, 0, 0, 1);
        }
        else
        {
            // Keep the lighting estimate on smoothly deforming triangles, but
            // give new samples a substantial vote as the surface moves.
            s.state.z = min(s.state.z, 12u);
            s.variance.w = 0.0;
        }
        ResetDepth(id, s.positionRadius.w);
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
    vec2 xy = (vec2(pixel) + 0.5) / vec2(u_Config.yz) * 2.0 - 1.0;
    // At far depths the Z and translation terms nearly cancel in W.
    // Fuse them before adding XY so rounding cannot cost another depth step.
    precise vec4 h = fma(u_InvViewProj[2], vec4(DeviceDepthToClipZ(depth)), u_InvViewProj[3]);
    h += u_InvViewProj[0] * xy.x + u_InvViewProj[1] * xy.y;
    return h.xyz / max(h.w, 1e-6);
}

float WorldPixelSize(vec3 p)
{
    float z = -(u_View * vec4(p, 1)).z;
    return u_Environment.x * mix(1.0, max(z, 0.001), u_Environment.y);
}

// Differentiate the homogeneous divide at fixed screen XY. One D24 step
// (also one FP32 ULP near 1) spans twice as much clip Z on OpenGL.
vec3 DepthStepVector(vec3 worldPos, float depth)
{
    float clipZ = DeviceDepthToClipZ(depth);
    float w = max(fma(u_InvViewProj[2].w, clipZ, u_InvViewProj[3].w), 1e-6);
    vec3 dPdClipZ = (u_InvViewProj[2].xyz - worldPos * u_InvViewProj[2].w) / w;
#ifdef TS_VULKAN
    return dPdClipZ * (1.0 / 16777216.0);
#else
    return dPdClipZ * (2.0 / 16777216.0);
#endif
}

float DepthPositionError(vec3 worldPos, float depth)
{
    return length(DepthStepVector(worldPos, depth));
}

float DepthPlaneError(vec3 worldPos, vec3 normal, float depth)
{
    return abs(dot(normal, DepthStepVector(worldPos, depth)));
}

vec3 SurfaceDerivative(ivec2 pixel, ivec2 axis, float depth, vec3 position)
{
    ivec2 lo = max(ivec2(0), pixel - axis);
    ivec2 hi = min(ivec2(u_Config.yz) - 1, pixel + axis);
    float nearDepth = texelFetch(u_Depth, lo, 0).r;
    float farDepth = texelFetch(u_Depth, hi, 0).r;
    float left = depth - nearDepth;
    float right = farDepth - depth;
    bool backward = hi == pixel || (lo != pixel && abs(left) < abs(right));
    // At an inside corner the closer sample in depth can be on the
    // other face. Projected depth is affine on each planar triangle.
    if (abs(left - right) > 1e-6 && max(nearDepth, farDepth) < 1.0 &&
        all(greaterThanEqual(lo - axis, ivec2(0))) && all(lessThan(hi + axis, ivec2(u_Config.yz))))
    {
        float leftError = abs(left - (nearDepth - texelFetch(u_Depth, lo - axis, 0).r));
        float rightError = abs(right - (texelFetch(u_Depth, hi + axis, 0).r - farDepth));
        if (min(leftError, rightError) < 1e-6)
            backward = leftError < rightError;
    }
    return backward ? position - ReconstructPosition(lo, nearDepth) : ReconstructPosition(hi, farDepth) - position;
}

vec4 ReconstructSurface(ivec2 p)
{
    float depth = texelFetch(u_Depth, p, 0).r;
    vec4 n = texelFetch(u_Normal, p, 0);
    if (depth >= 1.0 || dot(n.xyz, n.xyz) < 0.25 || int(round(n.w)) == TS_UNLIT)
        return vec4(0, 0, 0, 1);
    vec3 shadingNormal = normalize(n.xyz);
    vec3 position = ReconstructPosition(p, depth);
    vec3 dx = SurfaceDerivative(p, ivec2(1, 0), depth, position);
    vec3 dy = SurfaceDerivative(p, ivec2(0, 1), depth, position);
    vec3 geometric = cross(dx, dy);
    float areaSquared = dot(geometric, geometric);
    vec3 normal = areaSquared > 1e-24 ? geometric * inversesqrt(areaSquared) : shadingNormal;
    float pixelSize = WorldPixelSize(position);
    // A one-pixel silhouette has no same-surface neighbor on one axis.
    // Its finite difference can point straight down the depth discontinuity.
    if (abs(dot(normal, shadingNormal)) < 0.5 &&
        max(abs(dot(dx, shadingNormal)), abs(dot(dy, shadingNormal))) > 1.5 * pixelSize)
        normal = shadingNormal;
    if (dot(normal, shadingNormal) < 0.0)
        normal = -normal;

    // Keep geometric normals until depth plateaus distort pixel derivatives.
    float depthStep = DepthPositionError(position, depth);
    float quantRatio = depthStep / max(pixelSize, 1e-6);
    float fallbackBlend = smoothstep(0.02, 0.10, quantRatio);
    if (fallbackBlend > 0.0)
        normal = normalize(mix(normal, shadingNormal, fallbackBlend));
    return vec4(normal, depth);
}

bool ReadSurface(uvec2 pixel, out vec3 position, out vec3 normal, out float depth)
{
    vec4 surface = imageLoad(u_SurfaceData, ivec2(pixel));
    depth = surface.w;
    if (depth >= 1.0)
        return false;
    normal = surface.xyz;
    position = ReconstructPosition(ivec2(pixel), depth);
    return true;
}

bool ReadSurface(uvec2 pixel, out vec3 position, out vec3 normal)
{
    float depth;
    return ReadSurface(pixel, position, normal, depth);
}

float SurfelRadius(vec3 p, vec3 n, float pixelSize)
{
    // All spawn paths and existing disks share the same resolution-adjusted target.
    float pixels = u_Disk.x;
    // Perspective projects a surface patch by |N.(P-eye)| / viewDepth.
    // Budget equal projected areas on sloped walls, floors and ceilings.
    // Limit the area increase to 2x to keep grazing silhouettes local.
    if (u_Environment.y > 0.5)
    {
        float depth = pixelSize / u_Environment.x;
        float projected = abs(dot(p - u_Camera.xyz, n)) / depth;
        pixels *= inversesqrt(clamp(projected, 0.5, 1.0));
    }
    return min(max(pixelSize * pixels, u_Disk.y),
               SurfelGridRadiusLimit(p - u_GridOrigin.xyz));
}

float SurfelRadius(vec3 p, vec3 n)
{
    return SurfelRadius(p, n, WorldPixelSize(p));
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
    float scale = exp2(ceil(log2(2.0 * radius)));
    if (scale < 2.0 * radius)
        scale *= 2.0;
    u_DepthScale[id] = scale;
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

float RadialVisibility(uint id, Surfel s, vec3 delta, float len)
{
    if (len <= 1e-5)
        return 1.0;
    float radius = s.positionRadius.w;
    if (s.variance.w == 0.0)
        return 1.0;

    // Clamp before the lookup so bilinear taps never leave the 4x4 tile.
    vec2 texel = vec2(DepthOrigin(id)) + clamp(4.0 * DepthUV(delta / len, s.normal.xyz), 0.5, 3.5);
    vec2 moments = textureLod(u_DepthSample, texel / vec2(textureSize(u_DepthSample, 0)), 0.0).rg;
    return SurfelVisibility(moments, min(len, 2.0 * radius) / u_DepthScale[id]);
}

#include "SurfelDenseGrid.glsl"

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
    float probability = inactive;
    // A new view can request thousands of disks when barely any slots
    // are free. Reuse cold off-screen records in proportion to the unmet
    // demand. Recent bounce, probe and filter contributors stay protected.
    if (u_SpawnCount > u_FreeCount && unused > 1u)
    {
        float unmet = float(u_SpawnCount - u_FreeCount) / float(CAPACITY);
        float offscreen = smoothstep(2.0, 10.0, float(u_Frame.x - u_LastScreen[id]));
        float cold = smoothstep(1.0, 5.0, float(unused));
        probability = max(probability, min(0.15, 2.0 * unmet) * cold * offscreen);
    }
    uint rng = PT_InitRng(id, unused, u_Frame.x);
    // Bounces can keep almost every disk in an enclosed room active.
    // When slots are scarce, also thin off-screen patches with at least
    // two close, coplanar peers. A stable priority protects local minima
    // from this extra retirement path. The tighter duplicate test still
    // applies to visible surfaces.
    float shortage = 1.0 - min(1.0, float(u_FreeCount) / float(CAPACITY / 4u));
    float thin = shortage * smoothstep(0.0, 128.0, float(u_SpawnCount)) *
        smoothstep(4.0, 16.0, float(u_Frame.x - max(u_LastScreen[id], s.state.x)));
    if (density > float(QUERY_SURFELS) || (growth > 1.5 && density > 12.0) || (thin > 0.0 && density >= 3.0))
    {
        uvec2 query = SurfelQuery(s.state.y, s.positionRadius.xyz);
        uint start = uint(PT_Rand(rng) * float(query.y));
        uint neighbors = 0u, support = 0u;
        bool hasHigherPriorityPeer = false;
        uint taps = min(thin > 0.0 ? 32u : 12u, query.y);
        for (uint i = 0u; i < taps; ++i)
        {
            uint other = QueryMember(query, (start + i) % query.y);
            if (other == id)
                continue;
            // Other lanes write the birth field. Read only immutable geometry.
            vec4 disk = u_Surfels[other].positionRadius;
            vec3 delta = disk.xyz - s.positionRadius.xyz;
            float r = min(disk.w, s.positionRadius.w);
            float dist2 = dot(delta, delta);
            if (disk.w < 0.9 * s.positionRadius.w || dist2 > 1.44 * r * r ||
                abs(dot(s.normal.xyz, delta)) > 0.025 * r || dot(s.normal.xyz, u_Surfels[other].normal.xyz) < 0.99)
                continue;
            if (thin > 0.0)
            {
                hasHigherPriorityPeer = hasHigherPriorityPeer || PT_Pcg(other) < PT_Pcg(id);
                if (++support >= 2u && hasHigherPriorityPeer)
                    probability = max(probability, 0.30 * thin);
            }
            if (dist2 > 0.36 * r * r)
                continue;
            if (++neighbors >= 2u)
            {
                float redundant = mix(0.045, 0.18, max(pressure, smoothstep(1.5, 3.0, growth)));
                probability = max(probability, redundant);
                break;
            }
        }
    }
    if (PT_Rand(rng) < probability)
    {
        u_Surfels[id].state.x = 0u;
        // PrepareGridDispatch clears this spare word before retirement each frame.
        atomicAdd(u_GridBlockArgs.w, 1u);
    }
}

#include "SurfelCellMeans.glsl"

// x is local coverage. y is the weight for the optional cell fallback.
// Spawn validation must use the same plane, normal and visibility tests.
vec2 GatherWeights(uint id, Surfel s, vec3 p, vec3 n, float depthError, bool fallback)
{
    vec3 delta = p - s.positionRadius.xyz;
    float distanceSquared = dot(delta, delta);
    float radius = s.positionRadius.w;
    bool local = distanceSquared < radius * radius;
    float cosine = dot(n, s.normal.xyz);
    float alignment = smoothstep(0.75, 0.99, cosine);
    if (s.state.x == 0u || (!local && !fallback) || alignment <= 0.0)
        return vec2(0);
    float plane = dot(delta, s.normal.xyz);
    float planeTolerance = max(0.025 * radius, min(0.25 * radius, 2.0 * depthError));
    if ((plane < -planeTolerance || (cosine >= 0.995 && plane > planeTolerance)) &&
        !SurfelSmoothNeighbor(u_LightingNormal[id], delta, radius, plane, n, cosine))
        return vec2(0);
    float len = sqrt(distanceSquared);
    float support = alignment * RadialVisibility(id, s, delta, len);
    float weight = local ? support * (1.0 - smoothstep(0.35 * radius, radius, len)) : 0.0;
    return vec2(weight, fallback ? support / (1.0 + distanceSquared / (radius * radius)) : 0.0);
}

// GIBS p. 40. Resolve the containing cell, blend its first N surfels by
// distance and orientation, then use its mean for any remaining weight.
// Use the same visibility test for the mean, so it cannot reintroduce an
// occluded contribution discarded by the local reconstruction.
vec4 Gather(vec3 p, vec3 n, float depthError, out float coverage)
{
    coverage = 0.0;
    uint cell = SurfelGridLookup(p - u_GridOrigin.xyz);
    if (cell == SURFEL_GRID_CELLS || u_CellCounts[cell] == 0u)
        return vec4(0);
    vec3 cachedLight;
    uint representative = MatchCellMean(cell, p, n, depthError, cachedLight);
    vec3 light = vec3(0), cellLight = vec3(0);
    float total = 0.0, cellTotal = 0.0;
    uvec2 query = SurfelQuery(cell, p);
    for (uint entry = 0u; entry < query.y; ++entry)
    {
        uint id = QueryMember(query, entry);
        Surfel s = u_Surfels[id];
        vec2 weights = GatherWeights(id, s, p, n, depthError, representative == EMPTY && s.state.z != 0u);
        coverage += weights.x;
        if (s.state.z == 0u || weights == vec2(0))
            continue;
        float confidence = min(1.0, float(s.state.z) / 8.0);
        // The smooth radial kernel integrates to 0.47675 of the disk area.
        // Normalize radiance weights by this area; coverage stays geometric.
        float radianceWeight = weights.x * confidence / 0.47675;
        light += s.mean.rgb * radianceWeight;
        total += radianceWeight;
        cellLight += s.mean.rgb * (weights.y * confidence);
        cellTotal += weights.y * confidence;
        MarkUsed(id);
    }
    if (total < 1.0 && (representative != EMPTY || cellTotal > 0.0))
    {
        light += (1.0 - total) * (representative != EMPTY ? cachedLight : cellLight / cellTotal);
        if (representative != EMPTY)
            MarkUsed(representative);
        total = 1.0;
    }
    return vec4(light / max(total, 1e-5), clamp(total, 0.0, 1.0));
}

vec4 ResolveAt(vec3 p, vec3 n, float depthError)
{
    float coverage;
    return Gather(p, n, depthError, coverage);
}

bool BetterGap(float coverage, uint pixel, float bestCoverage, uint bestPixel)
{
    uint seed = PT_Pcg(u_Frame.x);
    return coverage < bestCoverage || (coverage == bestCoverage && PT_Pcg(pixel ^ seed) < PT_Pcg(bestPixel ^ seed));
}

// A full leaf can still be truncated. Ordinary screen gaps only need
// the overflow recheck, without changing recency. Lookahead queries
// the previous grid from scratch and can wake a cold contributor.
bool AlreadyCovered(vec3 p, vec3 n, float depthError, float threshold, bool recheckOnly)
{
    uint cell = SurfelGridLookup(p - u_BuiltGridOrigin.xyz);
    if (cell == SURFEL_GRID_CELLS)
        return false;
    uvec2 query = SurfelQuery(cell, p);
    if (query.y >= QUERY_SURFELS)
    {
        uvec2 span = CellSpan(cell);
        query = uvec2(span.x, span.y - span.x);
    }
    else if (recheckOnly)
        return false;
    float coverage = 0.0;
    for (uint i = 0u; i < query.y; ++i)
    {
        uint id = QueryMember(query, i);
        float weight = GatherWeights(id, u_Surfels[id], p, n, depthError, false).x;
        // A predicted hit requests lighting, never screen or bounce feedback.
        if (!recheckOnly && weight > 0.02 && u_Frame.x - u_Surfels[id].state.w > 4u)
            atomicMax(u_LastUsed[id], u_Frame.x);
        coverage += weight;
        if (coverage >= threshold)
            return true;
    }
    return false;
}

// The same quarter-area dispatch applies lighting and reduces the 64
// candidate gaps in each 16x16 full-resolution tile.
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
    float depth;
    if (!ReadSurface(pixel, p, n, depth))
        return;
    vec3 viewNormal = mat3(u_View) * n;
    vec3 viewPoint = (u_View * vec4(p, 1)).xyz;
    vec3 toCamera = u_Environment.y > 0.5 ? normalize(-viewPoint) : vec3(0, 0, 1);
    float pixelSize = WorldPixelSize(p);
    float radius = SurfelRadius(p, n, pixelSize);
    float projectedTileArea = 256.0 * pixelSize * pixelSize / max(abs(dot(viewNormal, toCamera)), 0.2);
    // A disk at the minimum world radius can cover dozens of tiles.
    // Keep their combined spawn rate proportional to uncovered area.
    float probability = min(0.9 * projectedTileArea / (PI * radius * radius), 0.85);
    if (PT_Rand(rng) < probability && !AlreadyCovered(p, n, DepthPlaneError(p, n, depth), threshold, true))
    {
        u_TileCandidates[tileIndex * 2u] = vec4(p, 1);
        u_TileCandidates[tileIndex * 2u + 1u] = vec4(n, 0);
    }
}

#ifdef TS_SURFEL_TRACE
void StartDisk(Anchor anchor, vec3 p, vec3 n, vec4 lighting, float radius, bool visible)
{
    uint nextFree = atomicAdd(u_SpawnCount, 1u);
    if (nextFree >= u_FreeCount)
        return;
    uint id = u_Slots[nextFree];
    uint cell = SurfelGridLookup(p - u_GridOrigin.xyz);
    Surfel s = Surfel(vec4(p, radius), vec4(n, radius),
        vec4(0, 0, 0, 1), vec4(0), vec4(0), uvec4(u_Frame.x, cell, 0, 0));
    u_Surfels[id] = s;
    u_Anchors[id] = anchor;
    u_LightingNormal[id] = lighting;
    u_LastUsed[id] = u_Frame.x;
    u_LastScreen[id] = visible ? u_Frame.x : 0u;
    ResetDepth(id, radius);
    u_GuideState[id] = 0u;
    InsertSurfel(id, s);
}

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
    float currentDepth;
    if (!ReadSurface(uvec2(uv * vec2(u_Config.yz)), projected, currentNormal, currentDepth) ||
        dot(n, currentNormal) < 0.95)
        return;
    float pixelSize = WorldPixelSize(p);
    float depthStep = DepthPositionError(projected, currentDepth);
    if (length(projected - p) > 2.0 * pixelSize + 2.0 * depthStep)
        return;

    // Match the G-buffer sample with the exact triangle that generated
    // it. Limit extra reach along the normal to one pixel.
    float planeError = DepthPlaneError(projected, currentNormal, currentDepth);
    float baseReach = max(0.0002, min(0.01, pixelSize * 0.75));
    float reach = max(baseReach, min(pixelSize, 2.5 * planeError));
    PTHit hit;
    if (!PT_IntersectScene(PTRay(p + n * reach, 0.0, -n, 2.0 * reach), hit))
        return;
    Anchor anchor = Anchor(hit.instance, hit.primitive, hit.bary);
    vec3 hitPosition, hitNormal;
    vec4 lighting;
    if (!AnchorSurface(anchor, hitPosition, hitNormal, lighting) || abs(dot(n, hitNormal)) < 0.95)
        return;
    if (dot(n, hitNormal) < 0.0)
    {
        anchor.triangleAndSide |= 0x80000000u;
        hitNormal = -hitNormal;
        lighting.xyz = -lighting.xyz;
    }
    StartDisk(anchor, hitPosition, hitNormal, lighting, SurfelRadius(hitPosition, hitNormal), true);
}

#include "SurfelLookahead.glsl"

void SpawnBounceSeed(uint index)
{
    // Clear even when the trace dispatch is empty, or the pool is under pressure.
    if (u_Frame.y != 0u || u_FreeCount < SCREEN_RESERVE)
    {
        u_BounceSeeds[index].instance = EMPTY;
        return;
    }
    Anchor anchor = u_BounceSeeds[index];
    u_BounceSeeds[index].instance = EMPTY;
    if (anchor.instance == EMPTY || !RefreshAnchor(anchor))
        return;
    vec3 p, n;
    vec4 lighting;
    if (!AnchorSurface(anchor, p, n, lighting))
        return;
    // Only seed the side that can face the eye. Orthographic rays are
    // parallel, so a point behind the camera must not reverse this test.
    float facing = u_Environment.y > 0.5 ? dot(n, u_Camera.xyz - p) : (mat3(u_View) * n).z;
    if (facing <= 0.0)
        return;
    // Use eye distance until the disk has an actual projected footprint.
    float depth = mix(1.0, length(p - u_Camera.xyz), u_Environment.y);
    StartDisk(anchor, p, n, lighting, SurfelRadius(p, n, depth * u_Environment.x), false);
}

// Take at most one candidate from each interval of sorted diffuse rays.
// The full 8x8 local index gives each slot exactly one possible writer.
// Probes have their own dispatch and must never overwrite these hits.
void SaveBounceSeed(PTHit hit, vec3 n)
{
    if (pc.stage.x != 10u || u_ActiveArgs.w >= CAPACITY - SCREEN_RESERVE)
        return;
    uint ray = SurfelThreadIndex();
    uint stride = max(64u, (max(ActiveRayBudget(), 1u) + BOUNCE_SEEDS - 1u) / BOUNCE_SEEDS);
    uint slot = ray / stride;
    if (ray % stride != PT_Pcg(slot ^ u_Frame.x) % stride)
        return;
    Anchor anchor = Anchor(hit.instance, hit.primitive, hit.bary);
    vec3 p, geometric;
    vec4 lighting;
    if (!AnchorSurface(anchor, p, geometric, lighting))
        return;
    // The world-space winding can be reversed by a mirrored instance.
    if (dot(n, geometric) < 0.0)
        anchor.triangleAndSide |= 0x80000000u;
    u_BounceSeeds[slot] = anchor;
}

void MarkBounce(uint id, uint sourceFrame)
{
    atomicMax(u_LastUsed[id], u_Frame.x);
    atomicMax(u_Reach[(u_Frame.x & 1u) * CAPACITY + id], sourceFrame);
}

// Only read the completed previous estimate. Cell means belong to the later
// screen pass, and may refer to recycled slots when the camera grid moves.
vec3 HitIrradiance(PTHit hit, vec3 p, vec3 n, uint sourceFrame)
{
    uint cell = SurfelGridLookup(p - u_GridOrigin.xyz);
    if (cell == SURFEL_GRID_CELLS)
        return vec3(0);
    uvec2 query = SurfelQuery(cell, p);
    vec3 sum = vec3(0);
    vec4 planeSum = vec4(0);
    bool feedback = sourceFrame != 0u && u_Frame.x - sourceFrame <= 8u;
    uint representative = EMPTY;
    float strongest = 0.02;
    float total = 0.0;
    for (uint i = 0u; i < query.y; ++i)
    {
        uint id = QueryMember(query, i);
        Surfel s = u_Surfels[id];
        vec3 delta = p - s.positionRadius.xyz;
        float radius = s.positionRadius.w;
        float dist2 = dot(delta, delta);
        float alignment = dot(s.normal.xyz, n);
        float plane = dot(delta, s.normal.xyz);
        float separation = abs(plane);
        bool coplanar = alignment >= 0.995 && separation <= 0.025 * radius;
        if (s.state.x == 0u || s.state.z == 0u || alignment <= 0.8)
            continue;
        if (!coplanar && (dist2 >= radius * radius || alignment >= 0.995 ||
                          plane > 0.1 * radius || plane < -0.025 * radius) &&
            !SurfelSmoothNeighbor(u_LightingNormal[id], delta, radius, plane, n, alignment))
            continue;
        float d = sqrt(dist2);
        float support = RadialVisibility(id, s, delta, d) * min(1.0, float(s.state.z) / 8.0);
        float w = smoothstep(0.8, 0.99, alignment) * (1.0 - smoothstep(0.35, 1.0, d / radius)) * support;
        float fallback = coplanar ? support / (1.0 + dist2 / (radius * radius)) : 0.0;
        planeSum += fallback * vec4(s.mean.rgb, 1);
        sum += w * s.mean.rgb;
        total += w;
        if (feedback && w > 0.02)
            MarkBounce(id, sourceFrame);
        else if (fallback > strongest)
        {
            strongest = fallback;
            representative = id;
        }
    }
    // A missing relay attenuates every subsequent bounce, even when the
    // receiver has full screen coverage. Seed only real, recently connected
    // paths without local support or a usable coplanar fallback.
    if (feedback && total < 0.02 && planeSum.w < 0.05)
        SaveBounceSeed(hit, n);

    // Sparse disks otherwise absorb energy again on every bounce. Fill only
    // the uncovered fraction, using visible, coplanar history from this cell.
    if (total < 0.47675 && planeSum.w > 0.0)
    {
        sum += (0.47675 - total) * planeSum.rgb / max(planeSum.w, 0.05);
        if (feedback && representative != EMPTY)
            MarkBounce(representative, sourceFrame);
    }
    return sum / max(total, 0.47675);
}

#ifdef TS_SURFEL_LIGHTCUTS
#include "SurfelLightcuts.glsl"
#endif

vec3 TraceBounce(vec3 position, vec3 direction, uint sourceFrame, inout uint rng, out float hitDistance)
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
    if (material.metallic >= 1.0)
        return radiance;
    vec3 color = material.baseColor.rgb *
        PT_SampleBaseColor(material.baseColorTexture, MaterialUV(bounce.uv, material.tilingOffset)).rgb;
    vec3 diffuse = color * (1.0 - material.metallic);
    // The cache already contains E/pi. Apply the receiver albedo exactly once,
    // even with emissive-only lighting or a fully shadowed direct sample.
    if ((u_Geometry.w & 1u) != 0u && any(greaterThan(diffuse, vec3(0))))
        radiance += clamp(diffuse, 0.0, 1.0) * HitIrradiance(hit, bounce.position, bounce.geometricNormal, sourceFrame);
    if (u_Config.x == 0u)
        return radiance;
    Surface surface = Surface(bounce.position, bounce.shadingNormal, -direction, vec3(0), vec3(0), 0.0, 0.0);
#ifdef TS_SURFEL_LIGHTCUTS
    return radiance + TraceLightcut(bounce, surface, rng) * diffuse / PI;
#else
    // GIBS pp. 141–145. Evaluate unshadowed candidates, trace one winner.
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
        float normalizer = weightSum * float(u_Config.x) / (selectedWeight * float(candidateCount));
        radiance += chosen.radiance * chosen.diffuseTerm * diffuse * (normalizer / PI);
    }
    return radiance;
#endif
}

#endif

float RelativeNoise(Surfel s)
{
    float brightness = max(PT_Luminance(s.shortMean.rgb), 0.04);
    return PT_Luminance(sqrt(max(s.variance.rgb, vec3(0.0)))) / brightness;
}

// Signed distance from the disk center to the side planes. Keep the
// extra lookahead weight outside the viewport, including the disk rim.
float OffscreenWeight(vec4 positionRadius)
{
    vec4 clip = u_ViewProj * vec4(positionRadius.xyz, 1);
    vec2 scale = 0.5 * u_Environment.x * vec2(u_Config.yz);
    vec2 planeDistance = (abs(clip.xy) - clip.w) * scale *
                         inversesqrt(1.0 + scale * scale * u_Environment.y);
    float radius = positionRadius.w;
    return smoothstep(radius, 2.0 * radius, max(planeDistance.x, planeDistance.y));
}

void Request(uint id)
{
    u_Requests[id] = uvec2(0);
    Surfel s = u_Surfels[id];
    if (s.state.x == 0u)
        return;
    uint sinceSpawn = u_Frame.x - s.state.x;
    uint sinceUsed = u_Frame.x - u_LastUsed[id];
    // A disk that has never traced a ray has a zero timestamp.
    uint sinceTrace = u_Frame.x - max(s.state.w, s.state.x);
    uint sinceScreen = u_Frame.x - u_LastScreen[id];

    // Requested ray counts are capped to the global budget in AllocateRays.
    // Converged surfels drop to 0/1 heartbeat rays so GPU trace work scales down.
    uint request = 1u;
    if ((u_Geometry.w & 8u) != 0u)
        request = sinceUsed <= 32u ? 24u : 4u;
    else if (sinceUsed > 32u)
    {
        if (s.shortMean.a < 0.25 && sinceTrace <= 12u)
            return;
    }
    else
    {
        // Measure remaining Monte Carlo error of the accumulated mean rather
        // than single-ray hemisphere variance, while keeping temporal MSME
        // inconsistency responsive to dynamic lighting or occluder changes.
        float samples = max(1.0, float(s.state.z));
        float standardError = RelativeNoise(s) * inversesqrt(samples);
        float inconsistency = max(0.0, s.shortMean.a - 0.25);
        float change = max(inconsistency, standardError);
        float adaptive = 1.0 + floor(23.0 * smoothstep(0.05, 0.75, change));
        float confidence = smoothstep(4.0, 32.0, samples);
        const float initial = 16.0;
        float demand = mix(initial, adaptive, confidence);

        // Resolve records screen use after Request. A disk can already be
        // visible on its first frame without a recent u_LastScreen stamp.
        bool refresh = sinceUsed == 0u && sinceTrace > 4u;
        bool prewarm = u_LastScreen[id] == 0u && sinceSpawn < 8u && s.state.z < 32u;
        if (refresh || prewarm)
        {
            float remaining = refresh ? 1.0 : 1.0 - smoothstep(8.0, 32.0, float(s.state.z));
            demand = mix(demand, refresh ? 96.0 : 72.0, OffscreenWeight(s.positionRadius) * remaining);
        }

        // Well-converged, stationary surfels rest on alternating frames and send
        // a staggered single-ray heartbeat to detect dynamic shadows/bounces.
        bool converged = s.state.w != 0u && s.state.z >= 64u &&
                         standardError < 0.06 && s.shortMean.a < 0.25 &&
                         !refresh && !prewarm;
        if (converged)
        {
            const uint heartbeatInterval = 2u;
            if (sinceTrace < heartbeatInterval &&
                (sinceTrace == 0u || ((u_Frame.x + id) & (heartbeatInterval - 1u)) != 0u))
                return;
            request = sinceTrace >= 6u ? min(16u, sinceTrace - 4u) : 1u;
        }
        else
        {
            // At low budgets a disk without any samples cannot earn screen
            // feedback in Gather. Increase its priority until the first trace.
            if (s.state.w == 0u)
                demand = max(demand, min(72.0, initial * float(sinceTrace + 1u)));
            else if (sinceScreen <= 2u && sinceTrace > 3u)
                demand = max(demand, min(72.0, 12.0 * float(sinceTrace - 3u)));
            request = max(1u, uint(round(demand)));
        }
    }
    u_Requests[id] = uvec2(atomicAdd(u_TotalRequested, request), request);
}

// Convert request intervals into ray intervals in either direction (GIBS p. 78).
void AllocateRays(uint id)
{
    uvec2 request = u_Requests[id];
    if (request.y == 0u)
        return;
    uint budget = ActiveRayBudget();
    uint first = SurfelRayPrefix(request.x, u_TotalRequested, budget);
    uint end = SurfelRayPrefix(request.x + request.y, u_TotalRequested, budget);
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

float GuideWeight(uint id)
{
    uint guide = u_GuideState[id];
    return (u_Geometry.w & (8u | 32u)) == 0u && (guide & 0xffffu) != 0u ?
        0.5 * smoothstep(24.0, 128.0, float(guide >> 16u)) : 0.0;
}

vec4 SampleDirection(uint id, inout uint rng)
{
    vec3 n = u_LightingNormal[id].xyz;
    vec3 t, b;
    PT_Basis(n, t, b);
    uint first = id * GUIDE_SIZE;
    float mixture = GuideWeight(id);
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
    vec4 ray = SampleDirection(id, rng);
    u_RayDirection[index] = ray;
    vec3 t, b;
    PT_Basis(s.normal.xyz, t, b);
    float phi = 2.0 * PI * PT_Rand(rng);
    float radius = min(0.25 * s.positionRadius.w, 0.01) * sqrt(PT_Rand(rng));
    vec3 position = s.positionRadius.xyz + radius * (t * cos(phi) + b * sin(phi));
    u_RayOffset[index] = vec4(PT_OffsetOrigin(position, s.normal.xyz, s.normal.xyz) - s.positionRadius.xyz, 0);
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
    u_BuiltGridOrigin = u_GridOrigin;
    u_GridArgs = uvec4(groups, 1, 1, u_TouchedCount);
    u_GridBlockArgs = uvec4((groups + 63u) / 64u, 1, 1, 0);
    u_DenseArgs = uvec4(0, 1, 1, 0);
    u_ActiveArgs = uvec4(0, 1, 1, 0);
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
    if (u_CellCounts[cell] > QUERY_SURFELS)
    {
        // Two disjoint spans longer than QUERY_SURFELS cannot share a slot.
        uint slot = atomicAdd(u_DenseArgs.x, 1u);
        u_DenseSlots[start / QUERY_SURFELS] = slot;
        if (slot < DENSE_CELLS)
            u_DenseCells[slot] = cell;
    }
    u_CellStarts[cell] = start;
    u_CellCounts[cell] = start;
}

void ScatterGridSurfel(uint id)
{
    uint count = u_RegistrationCount[id];
    if (count == 0u)
        return;
    uint slot = atomicAdd(u_ActiveArgs.w, 1u);
    u_Slots[slot] = id;
    if ((slot & 63u) == 0u)
        atomicAdd(u_ActiveArgs.x, 1u);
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
#include "SurfelProbes.glsl"

void TraceSortedRay(uint sortedIndex)
{
    uint index = u_SortedRays[sortedIndex];
    uint id = u_RayOwners[index];
    uint rng = PT_InitRng(id, (index - u_Requests[id].x) ^ 0x92b1u, u_Frame.x);
    // A direction above the interpolated normal may be below the triangle.
    // Never start a bounce behind the surface or train on the opposite side.
    if (dot(u_Surfels[id].normal.xyz, u_RayDirection[index].xyz) <= 0.0)
    {
        u_RayResults[index] = vec4(0, 0, 0, -1);
        return;
    }
    vec3 origin = u_Surfels[id].positionRadius.xyz + u_RayOffset[index].xyz;
    float distance;
    uint sourceFrame = max(u_LastScreen[id], u_Reach[((u_Frame.x & 1u) ^ 1u) * CAPACITY + id]);
    vec3 radiance = TraceBounce(origin, u_RayDirection[index].xyz, sourceFrame, rng, distance);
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
    vec3 n = u_LightingNormal[id].xyz, t, b;
    PT_Basis(n, t, b);
    uint first = id * GUIDE_SIZE;
    uint guide = u_GuideState[id];
    float previousScale = unpackHalf2x16(guide & 0xffffu).x;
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
    uint packedScale = packHalf2x16(vec2(min(scale, 65504.0), 0));
    scale = unpackHalf2x16(packedScale).x;
    uint trained = min((guide >> 16u) + rays.y, 65535u);
    u_GuideState[id] = packedScale | (trained << 16u);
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
    // The integral of a constant under the normalized cosine kernel is
    // exactly that constant. Use the previous, low-variance mean as a
    // control variate. This removes the guide's grazing-angle noise in a
    // nearly uniform enclosure without normalizing by a random PDF sum.
    vec4 lighting = u_LightingNormal[id];
    vec3 baseline = vec3(0);
    if ((u_Geometry.w & 9u) == 1u && s.state.z >= 16u)
    {
        float relative = dot(s.variance.rgb, vec3(1)) / max(1e-5, dot(s.mean.rgb, s.mean.rgb));
        baseline = s.mean.rgb * (1.0 - smoothstep(0.10, 0.35, relative));
    }
    for (uint i = rays.x; i < rays.x + rays.y; ++i)
    {
        vec4 result = u_RayResults[i];
        vec4 ray = u_RayDirection[i];
        // The projected area above both hemispheres is pi * (1 + Ng.Ns) / 2.
        // A clipped direction carries no light or depth sample.
        float weight = result.w < 0.0 ? 0.0 :
            max(dot(ray.xyz, lighting.xyz), 0.0) * 2.0 / (PI * (1.0 + lighting.w) * ray.w);
        vec3 contribution = baseline + (result.rgb - baseline) * weight;
        sum += contribution;
        sumSquares += contribution * contribution;
        if (result.w >= 0.0 && (result.w < 2.1 * s.positionRadius.w || s.variance.w != 0.0))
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
    // A young disk has little temporal support. Share current batches on
    // a flat, unobstructed patch, fading back to the usual local kernel.
    float bootstrap = 1.0 - smoothstep(0.0, 48.0, float(s.state.z));
    share = max(share, bootstrap);
    float mass = float(count), squaresOfWeights = mass;
    vec3 weightedMean = local * mass, weightedSecond = second * mass;

    if (share > 0.0 && s.state.y < SURFEL_GRID_CELLS)
    {
        uvec2 query = SurfelQuery(s.state.y, center);
        for (uint entry = 0u; entry < query.y; ++entry)
        {
            uint other = QueryMember(query, entry);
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
            float a = dot(delta, neighborNormal), b = dot(-delta, s.normal.xyz);
            float plane = max(abs(a), abs(b));
            if (alignment >= 0.995 && plane < 0.025 * min(radius, neighborPosition.w) &&
                s.variance.w == 0.0 && u_BatchMean[other].w == 0.0)
                reach *= 1.0 + bootstrap;
            if (dist >= reach || plane >= thickness)
                continue;
            if (a < -0.025 * neighborPosition.w &&
                !SurfelSmoothNeighbor(u_LightingNormal[other], delta, neighborPosition.w, a, s.normal.xyz, alignment))
                continue;
            if (b < -0.025 * radius &&
                !SurfelSmoothNeighbor(u_LightingNormal[id], -delta, radius, b, neighborNormal, alignment))
                continue;
            vec4 neighborBatch = u_BatchMean[other];
            Surfel donor = Surfel(neighborPosition, vec4(neighborNormal, 0), vec4(0), vec4(0),
                                  vec4(0, 0, 0, neighborBatch.w), uvec4(0));
            float visible = min(RadialVisibility(other, donor, delta, dist), RadialVisibility(id, s, -delta, dist));
            float kernel = share * smoothstep(0.90, 0.99, alignment) *
                (1.0 - smoothstep(0.0, reach, dist)) * (1.0 - smoothstep(0.0, thickness, plane)) * visible;
            if (kernel <= 0.0)
                continue;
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
    // The bootstrap compares the current batch to a history measured in
    // local rays. Mixing a neighborhood count with it would disproportionately
    // favor the most recent batch. Use the effective count for the EMA only.
    uint confidence = s.state.z < 16u ? count :
        uint(clamp(round(mass * mass / squaresOfWeights), float(count), 65535.0));
    // The mature EMA can lock in the first few noisy observations. Keep
    // the new independent sample fraction as a lower bound on the gain.
    // Spatially shared rays influence confidence but do not age the disk.
    float gainFloor = float(count) / float(s.state.z + count);
    // A slow EMA is applied at each step of a diffuse feedback loop. Give
    // low-noise batches enough weight to converge in high-albedo interiors.
    // Use the previous moments to avoid selecting for bright new samples.
    if ((u_Geometry.w & 1u) != 0u)
    {
        float power = max(1e-5, dot(s.mean.rgb, s.mean.rgb));
        float relativeVariance = dot(s.variance.rgb, vec3(1)) / power;
        gainFloor = max(gainFloor, 0.25 * (1.0 - smoothstep(0.0025, 0.08, relativeVariance)));
    }
    UpdateSurfelMean(mean, batchVariance, s.state.z, confidence, u_Environment.z,
                     s.mean, s.shortMean, s.variance.rgb, gainFloor);
    // Only fields owned by this invocation are written. Other lanes read
    // immutable position/normal and the completed RayBatches buffer.
    u_Surfels[id].mean = max(s.mean, vec4(0));
    u_Surfels[id].shortMean = max(s.shortMean, vec4(0));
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
    float depth;
    if (!ReadSurface(uvec2(pixel), p, n, depth))
        return vec4(0);
    float pDepthError = DepthPlaneError(p, n, depth);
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
            float qDepth;
            if (!ReadSurface(uvec2(source), q, direction, qDepth))
                continue;
            float qDepthError = DepthPlaneError(q, direction, qDepth);
            float sampleTolerance = max(planeTolerance, 4.0 * max(pDepthError, qDepthError));
            float separation = max(abs(dot(q - p, n)), abs(dot(q - p, direction)));
            float weight = bilinear * smoothstep(0.90, 0.99, dot(n, direction)) *
                           (1.0 - smoothstep(0.25 * sampleTolerance, sampleTolerance, separation));
            vec4 sampleLighting = imageLoad(u_LowAccum, samplePixel);
            // Interpolate premultiplied irradiance wherever the surfaces agree.
            lighting += vec4(sampleLighting.rgb * sampleLighting.a, sampleLighting.a) * weight;
            total += weight;
        }
    if (total <= 1e-4 || lighting.a <= 1e-4)
        return ResolveAt(p, n, pDepthError);
    return vec4(lighting.rgb / lighting.a, lighting.a / total);
}

// GIBS pp. 39, 77-79. The ranges match the editor's heatmap legends.
vec4 SurfelHeat(float value, vec3 stops)
{
    vec3 c = mix(vec3(0.045, 0.085, 0.32), vec3(0.015, 0.71, 0.68), clamp(value / stops.x, 0.0, 1.0));
    c = mix(c, vec3(1.0, 0.78, 0.12), clamp((value - stops.x) / (stops.y - stops.x), 0.0, 1.0));
    c = mix(c, vec3(0.96, 0.08, 0.04), clamp((value - stops.y) / (stops.z - stops.y), 0.0, 1.0));
    return vec4(c, 1);
}

// Display the actual oriented disk footprint on the visible scene geometry.
vec4 VisualizeSurfels(uvec2 pixel)
{
    vec3 p, n;
    float depth;
    if (!ReadSurface(pixel, p, n, depth))
        return vec4(0.025, 0.03, 0.04, 1.0);
    vec3 background = vec3(0.065, 0.075, 0.09) * (0.75 + 0.25 * abs(n.z));
    uint cell = SurfelGridLookup(p - u_GridOrigin.xyz);
    if (cell == SURFEL_GRID_CELLS)
        return vec4(background, 1);
    uint selected = EMPTY;
    float best = 1.0;
    uvec2 span = CellSpan(cell);
    if (pc.stage.z == 1u)
        return SurfelHeat(float(span.y - span.x), vec3(16, 48, 128));
    float pixelSize = WorldPixelSize(p);
    float planeTolerance = max(0.35 * pixelSize, 2.0 * DepthPlaneError(p, n, depth));
    for (uint entry = span.x; entry < span.y; ++entry)
    {
        uint id = u_CellIds[entry];
        if (pc.stage.z == 0u && PT_Pcg(id) % max(1u, pc.stage.y) != 0u)
            continue;
        Surfel s = u_Surfels[id];
        if (s.state.x == 0u || dot(n, s.normal.xyz) < 0.9)
            continue;
        vec3 delta = p - s.positionRadius.xyz;
        float distanceToPlane = dot(delta, s.normal.xyz);
        if (abs(distanceToPlane) > max(0.04 * s.positionRadius.w, planeTolerance))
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
    if (pc.stage.z == 2u)
        return SurfelHeat(float(u_Requests[selected].y), vec3(1, 2, 8));
    if (pc.stage.z == 3u)
        return SurfelHeat(GuideWeight(selected), vec3(0.125, 0.25, 0.5));
    if (pc.stage.z == 4u)
        return SurfelHeat(RelativeNoise(u_Surfels[selected]), vec3(0.25, 0.75, 1.8));
    uint hash = PT_Pcg(selected ^ 0x72435u);
    vec3 color = 0.25 + 0.6 * vec3(hash & 255u, (hash >> 8u) & 255u, (hash >> 16u) & 255u) / 255.0;
    float line = clamp(pixelSize / u_Surfels[selected].positionRadius.w, 0.035, 0.20);
    color *= 1.0 - 0.55 * smoothstep(1.0 - line, 1.0, best);
    color = mix(color, vec3(0.95), 1.0 - smoothstep(0.65 * line, 1.35 * line, best));
    return vec4(color, 1);
}

void main()
{
    uint index = SurfelThreadIndex();
    uint stage = pc.stage.x;
#ifdef TS_SURFEL_TRACE
    if (stage == 3u)
    {
        uint tiles = u_Frame.z * u_Frame.w;
        if (index < tiles)
        {
            uint start = u_FreeCount < CAPACITY / 8u ? PT_Pcg(u_Frame.x) % tiles : 0u;
            uint tile = (index + start) % tiles;
            // At severe shortage adjacent invocations must not spend the
            // entire free list on one scanline. Two cyclic shears scatter
            // early allocations while visiting each tile exactly once.
            if (u_FreeCount < CAPACITY / 16u)
            {
                uint x = tile % u_Frame.z;
                uint y = (tile / u_Frame.z + PT_Pcg(x ^ start) % u_Frame.w) % u_Frame.w;
                x = (x + PT_Pcg(y + start) % u_Frame.z) % u_Frame.z;
                tile = y * u_Frame.z + x;
            }
            SpawnSurfel(tile);
        }
    }
    else if (stage == 32u)
        FindAhead(index);
    else if (stage == 33u)
        SpawnAhead(index);
    else if (stage == 34u)
        SpawnBounceSeed(index);
    else if (stage == 30u)
        TraceProbe(index);
    else if (index < ActiveRayBudget())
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
            float depth;
            vec4 result = vec4(0);
            uint phase = u_Frame.x % 3u;
            if (ReadSurface(uvec2(source), p, n, depth))
            {
                float pDepthError = DepthPlaneError(p, n, depth);
                result = Gather(p, n, pDepthError, coverage);
                candidate = uint(source.y) * u_Config.y + uint(source.x);
                // Keep reconstruction fixed. Rotate just the gap test so a
                // covered background cannot starve a sub-2x2 foreground.
                uvec2 other = uvec2(pixel) * 2u + uvec2(phase & 1u, phase >> 1u);
                vec3 q, m;
                float qDepth;
                if (coverage > 0.0 && all(lessThan(other, u_Config.yz)) && ReadSurface(other, q, m, qDepth))
                {
                    float qDepthError = DepthPlaneError(q, m, qDepth);
                    float planeTolerance = max(max(0.001, 1.5 * WorldPixelSize(p)), 3.0 * max(pDepthError, qDepthError));
                    if (dot(n, m) < 0.90 || abs(dot(q - p, n)) > planeTolerance)
                    {
                        float extra;
                        Gather(q, m, qDepthError, extra);
                        if (extra < coverage)
                        {
                            candidate = other.y * u_Config.y + other.x;
                            coverage = extra;
                        }
                    }
                }
            }
            else
            {
                // A thin feature can miss the representative pixel.
                // Its own full-resolution lighting is handled by upsampling.
                for (uint offset = 0u; offset < 3u && candidate == EMPTY; ++offset)
                {
                    uint i = (phase + offset) % 3u;
                    uvec2 samplePixel = uvec2(pixel) * 2u + uvec2(i & 1u, i >> 1u);
                    if (all(lessThan(samplePixel, u_Config.yz)) && ReadSurface(samplePixel, p, n, depth))
                    {
                        Gather(p, n, DepthPlaneError(p, n, depth), coverage);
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
    if (stage == 14u || stage == 4u || stage == 5u || stage == 28u || stage == 11u || stage == 17u)
    {
        if (index >= u_ActiveArgs.w)
            return;
        index = u_Slots[index];
    }
    if (stage == 0u)
    {
        // PrepareGrid preserved the previous list length in the indirect
        // command's unused fourth word. The first frame clears all cells.
        bool reset = u_Frame.y != 0u;
        uint count = reset ? SURFEL_GRID_CELLS : u_GridArgs.w;
        for (uint i = index; i < count; i += SURFEL_BIN_COUNT)
            u_CellCounts[reset ? i : u_TouchedCells[i]] = 0u;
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
        u_Reach[(u_Frame.x & 1u) * CAPACITY + index] = 0u;
        Surfel s = u_Surfels[index];
        if (u_Frame.y != 0u || s.state.x == 0u || u_Frame.x - u_LastUsed[index] > uint(u_Disk.z) || !RemapSurfel(index, s))
        {
            u_Surfels[index].state.x = 0u;
            u_Reach[((u_Frame.x & 1u) ^ 1u) * CAPACITY + index] = 0u;
            u_Slots[atomicAdd(u_FreeCount, 1u)] = index;
        }
        else
        {
            // Behind the eye, signed view depth collapses to zero. Preserve
            // the last useful footprint while still respecting grid bounds.
            vec4 clip = u_ViewProj * vec4(s.positionRadius.xyz, 1);
            if (clip.w > 0.0 && clip.z >= 0.0 && all(lessThanEqual(abs(clip.xy), vec2(clip.w))))
                s.positionRadius.w = SurfelRadius(s.positionRadius.xyz, s.normal.xyz);
            else
                s.positionRadius.w = min(s.positionRadius.w, SurfelGridRadiusLimit(s.positionRadius.xyz - u_GridOrigin.xyz));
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
    else if (stage == 31u)
        BuildDenseCell(gl_WorkGroupID.x, gl_LocalInvocationIndex);
    else if (stage == 28u)
        TrainGuide(index);
    else if (stage == 29u)
    {
        if (index == 0u)
        {
            // Indirect dispatch only consumes xyz. Carry the previous live count in w.
            // RebuildGrid already freed stale anchors. MarkRetired protects newborns,
            // so every subsequent retirement also comes from the previous population.
            uint previous = u_Frame.y != 0u ? 0u : u_RayArgs.w;
            uint kept = CAPACITY - u_FreeCount - u_GridBlockArgs.w;
            uint created = min(u_SpawnCount, u_FreeCount);
            uint activeRays = ActiveRayBudget();
            u_DiskStats = uvec4(created, previous - kept, kept, u_SpawnCount - created);
            u_RayStats = uvec4(activeRays, u_TotalRequested, u_Config.w, 0u);
            u_RayArgs = uvec4((activeRays + 63u) / 64u, 1, 1, kept + created);
        }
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
    else if (index < ActiveRayBudget())
    {
        if (stage == 6u)
            CountBin(index);
        else if (stage == 9u)
            ScatterRay(index);
    }
#endif
}

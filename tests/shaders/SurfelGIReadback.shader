#shader compute
#version 450 core
#include "../../res/shaders/include/SurfelFilters.glsl"
#include "../../res/shaders/include/SurfelGrid.glsl"

layout(local_size_x = 64) in;
layout(push_constant) uniform Diagnostic { uvec4 u_Check; }; // budget (0 disables), probes, sphere, region (full/right/left/pitch)
layout(binding = 0) uniform sampler2D u_Deferred;
layout(binding = 1) uniform sampler2D u_Surfel;
layout(binding = 2) uniform sampler2D u_Normal;
struct Record
{
    vec4 positionRed, normalSamples;
    uvec4 identity; // instance, birth, rays, rays with mixed PDF
    uvec4 usage;    // last screen, last contribution, newest screen origin, last trace
    vec4 shortMean, variance, lightingNormal;
};
layout(std430, binding = 3) writeonly buffer Readback { vec4 values[16]; Record records[]; };

const uint TestCapacity = 32768u;
const uint TestRayCapacity = 131072u;
layout(std430, binding = 4) readonly buffer Work
{
    uint freeCount, spawned, requested, touched;
    uint freeSlots[TestCapacity], lastUsed[TestCapacity], lastScreen[TestCapacity];
    uvec2 requests[TestCapacity];
    uint reach[2 * TestCapacity];
};
layout(std430, binding = 5) readonly buffer Rays
{
    uint owners[TestRayCapacity];
    uvec2 ranks[TestRayCapacity];
    uint sorted[TestRayCapacity];
    vec4 directions[TestRayCapacity];
    vec4 offsetsFromDisk[TestRayCapacity];
    vec4 radiance[TestRayCapacity];
};
layout(std430, binding = 6) readonly buffer Bins
{
    uint counts[SURFEL_BIN_COUNT];
    uint offsets[SURFEL_BIN_COUNT];
    uint blocks[SURFEL_BIN_BLOCKS];
};
layout(std430, binding = 7) readonly buffer Depth { float depthScales[]; };
layout(std430, binding = 10) readonly buffer Anchors
{
    uvec4 anchors[TestCapacity];
    vec4 lightingNormals[TestCapacity];
};
layout(std430, binding = 11) readonly buffer CellMeans { uvec2 cellMeans[]; };
layout(binding = 12) uniform sampler2D u_Atlas;
layout(binding = 13) uniform sampler2D u_CameraDepth;
layout(binding = 14) uniform sampler2D u_Probes;
layout(std430, binding = 15) readonly buffer Indirect
{
    uvec4 gridArgs, gridBlocks, rayArgs, denseArgs, activeArgs;
};
struct Surfel { vec4 positionRadius, normal, mean, shortMean, variance; uvec4 state; };
layout(std430, binding = 8) readonly buffer Pool { Surfel surfels[]; };
layout(std430, binding = 9) readonly buffer Grid
{
    uint cellEnds[SURFEL_GRID_CELLS];
    uint cellStarts[SURFEL_GRID_CELLS];
    uint members[];
};
shared vec2 edgeEnergy[64];
shared uvec4 checks[64], surfaceChecks[64];
shared uvec4 transport[64];
shared uvec4 occupancy[64];
shared uvec4 validKeys[64], primed[64];
shared vec4 rawObservations[64];
shared vec2 greenBlue[64];

void CheckLiveDispatch(uint lane)
{
    uvec4 result = uvec4(0);
    uvec4 grid = uvec4(0), surface = uvec4(0);
    uvec4 keys = uvec4(0), seeded = uvec4(0);
    vec4 moments = vec4(0);
    vec2 gb = vec2(0);
    if (u_Check.y != 0u)
    {
        vec4 header = texelFetch(u_Probes, ivec2(0), 0);
        int bank = (int(header.w)-1) & 1;
        for (int k = 0; k < 4; ++k)
        {
            int row = 1 + (bank * 4 + k) * 14 + 11;
            ivec3 first = ivec3(floor(header.xyz / (0.5 * exp2(float(2*k))))) - 3;
            for (int i = int(lane); i < 512; i += 64)
            {
                ivec3 cell = first + (ivec3(i, i>>3, i>>6) & ivec3(7));
                ivec3 v = cell & ivec3(7);
                vec4 key = texelFetch(u_Probes, ivec2(v.x + 8*v.y + 64*v.z, row), 0);
                if (key.w > 0.0 && all(equal(key.xyz, vec3(cell)))) ++keys[k];
                if (key.w == 8.0) ++seeded[k];
            }
        }
    }
    uvec4 evidence = uvec4(0u, 0xffffffffu, 0u, 0u);
    if (u_Check.x != 0u)
    {
        uint activeRays = min(requested, u_Check.x);
        if (lane == 0u && (gridArgs.w != touched || gridArgs.x != (touched + 63u) / 64u ||
            activeArgs.w > TestCapacity || activeArgs.x != (activeArgs.w + 63u) / 64u ||
            rayArgs.x != (activeRays + 63u) / 64u)) ++result.z;
        for (uint i = lane; i < min(activeArgs.w, TestCapacity); i += 64u)
        {
            uint id = freeSlots[i]; // free list is reused for active IDs
            if (id >= TestCapacity || (surfels[id].state.x == 0u && requests[id].y != 0u))
                ++result.z;
        }
        for (uint bin = lane; bin < SURFEL_BIN_COUNT; bin += 64u)
            if (counts[bin] != 0u) ++grid.w;
        for (uint i = lane; i < activeRays; i += 64u)
        {
            uint source = sorted[i];
            if (source >= activeRays || owners[source] >= TestCapacity)
                continue;
            uvec2 rank = ranks[source];
            Surfel owner = surfels[owners[source]];
            vec4 ray = directions[source];
            if (rank.x == SurfelRayBin(SurfelSpatialBin(owner.state.y), ray.xyz) &&
                rank.x < SURFEL_BIN_COUNT && rank.y < counts[rank.x] &&
                blocks[rank.x / 64u] + offsets[rank.x] + rank.y == i &&
                abs(dot(ray.xyz, ray.xyz) - 1.0) < 1e-4 && ray.w > 0.0)
                ++result.x;
            vec4 lighting = lightingNormals[owners[source]];
            float cosinePdf = max(dot(ray.xyz, lighting.xyz), 0.0) / 3.141592654;
            bool clipped = radiance[source].w < 0.0;
            float faceCosine = dot(ray.xyz, owner.normal.xyz);
            if (clipped)
                ++surface.w;
            if ((clipped && (faceCosine > 1e-5 || any(notEqual(radiance[source].rgb, vec3(0))))) ||
                (!clipped && faceCosine < -1e-5) || dot(ray.xyz, lighting.xyz) < -1e-5 ||
                dot(offsetsFromDisk[source].xyz, owner.normal.xyz) <= 0.0)
                ++result.z;
            // Single-bounce estimator before any spatial or temporal filter.
            vec3 estimate = radiance[source].rgb * cosinePdf / ray.w * (2.0 / (1.0 + lighting.w));
            moments += vec4(estimate.r, estimate.r * estimate.r, float(estimate.r > 0.0), 1);
            gb += estimate.gb;
            if (abs(cosinePdf - ray.w) > 1e-4)
                ++evidence.x;
        }
        for (uint id = lane; id < TestCapacity; id += 64u)
        {
            Surfel s = surfels[id];
            if (s.state.x == 0u)
            {
                records[id].identity.y = 0u;
                continue;
            }
            uvec2 rays = requests[id];
            uint mixed = 0u;
            for (uint i = rays.x; i < rays.x + rays.y && i < u_Check.x; ++i)
            {
                vec4 ray = directions[i];
                float pdf = max(dot(ray.xyz, lightingNormals[id].xyz), 0.0) / 3.141592654;
                if (abs(pdf - ray.w) > 1e-4)
                    ++mixed;
            }
            records[id] = Record(vec4(s.positionRadius.xyz, s.mean.r), vec4(s.normal.xyz, float(s.state.z)),
                uvec4(anchors[id].x, s.state.x, rays.y, mixed),
                uvec4(lastScreen[id], lastUsed[id], max(reach[id], reach[id + TestCapacity]), s.state.w),
                s.shortMean, s.variance, lightingNormals[id]);
            evidence.y = min(evidence.y, s.state.x);
            if (abs(s.positionRadius.z + 0.15) < 0.002)
                ++evidence.z;
            ++evidence.w;
            bool found = false;
            if (s.state.y < SURFEL_GRID_CELLS)
            {
                uint first = cellStarts[s.state.y];
                uint end = cellEnds[s.state.y];
                if (end > first && end - first > 48u)
                    ++grid.x;
                if ((cellMeans[s.state.y].y >> 16u) == 65535u)
                    ++grid.y;
                if (first < end && end - first <= TestCapacity && end <= TestCapacity * 64u)
                    for (uint entry = first; entry < end; ++entry)
                        if (members[entry] == id)
                        {
                            found = true;
                            break;
                        }
            }
            if (!found)
                ++result.z;
            for (uint bin = 0u; bin < 16u; ++bin)
            {
                ivec2 texel = 4 * ivec2(id & 255u, id >> 8u) + ivec2(bin & 3u, bin >> 2u);
                vec2 moments = texelFetch(u_Atlas, texel, 0).rg;
                if (moments.x < 0.995)
                    ++result.y;
                if (moments.x <= 0.0 || moments.x > 1.0 || moments.y < moments.x * moments.x - 0.001 ||
                    float(depthScales[id]) < 2.0 * s.positionRadius.w)
                    ++result.w;
            }
        }
    }
    edgeEnergy[lane] = vec2(0);
    if (u_Check.w == 4u)
    {
        // Top and bottom 16 rows, ignoring the background outside the box.
        // Match the deferred pass by applying the GI coverage exactly once.
        ivec2 size = textureSize(u_Surfel, 0);
        surface = uvec4(0);
        for (int i = int(lane); i < 16 * size.x; i += 64)
        for (int edge = 0; edge < 2; ++edge)
        {
            int y = i / size.x;
            ivec2 pixel = ivec2(i % size.x, edge == 0 ? size.y - 1 - y : y);
            if (all(equal(texelFetch(u_Normal, pixel, 0).xyz, vec3(0)))) continue;
            vec4 gi = texelFetch(u_Surfel, pixel, 0);
            ++surface[edge];
            if (!(gi.a >= 0.99)) ++surface[edge + 2];
            edgeEnergy[lane][edge] += gi.a * dot(gi.rgb, vec3(0.2126, 0.7152, 0.0722));
        }
    }
    else if (u_Check.z != 0u || u_Check.w != 0u)
    {
        ivec2 size = textureSize(u_Surfel, 0);
        int width = u_Check.w >= 2u ? 16 : size.x;
        int offset = u_Check.w == 2u ? size.x - width : 0;
        for (uint i = lane; i < uint(width * size.y); i += 64u)
        {
            ivec2 pixel = ivec2(offset + int(i) % width, int(i) / width);
            if (u_Check.z != 0u && texelFetch(u_Normal, pixel, 0).z < 0.35)
                continue;
            vec4 gi = texelFetch(u_Surfel, pixel, 0);
            ++surface.x;
            if (!(gi.a >= 0.99)) ++surface.y;
            if (!(gi.r > 0.01 && gi.r < 1.2) ||
                (u_Check.w >= 2u && !(texelFetch(u_Deferred, pixel, 0).r > 0.005))) ++surface.z;
        }
    }
    surfaceChecks[lane] = surface;
    checks[lane] = result;
    transport[lane] = evidence;
    occupancy[lane] = grid;
    validKeys[lane] = keys;
    primed[lane] = seeded;
    rawObservations[lane] = moments;
    greenBlue[lane] = gb;
    barrier();
    for (uint step = 32u; step > 0u; step >>= 1u)
    {
        if (lane < step)
        {
            checks[lane] += checks[lane + step];
            surfaceChecks[lane] += surfaceChecks[lane + step];
            edgeEnergy[lane] += edgeEnergy[lane + step];
            occupancy[lane] += occupancy[lane + step];
            validKeys[lane] += validKeys[lane + step];
            primed[lane] += primed[lane + step];
            rawObservations[lane] += rawObservations[lane + step];
            greenBlue[lane] += greenBlue[lane + step];
            uint oldest = min(transport[lane].y, transport[lane + step].y);
            transport[lane] += transport[lane + step];
            transport[lane].y = oldest;
        }
        barrier();
    }
}

// At a shallow edge, only normals bending toward the adjacent face
// may share light. Parallel sheets and flat-shaded creases stay separate.
bool CheckSmoothEdge()
{
    vec3 face = vec3(0, 0, 1);
    vec3 neighbor = normalize(vec3(0.13, 0, 1));
    vec3 smoothN = normalize(face + neighbor);
    vec4 lighting = vec4(smoothN, smoothN.z);
    vec3 chord = vec3(0.8, 0, -0.05);
    vec3 offset = vec3(0.1, 0, -0.08);
    return SurfelSmoothNeighbor(lighting, chord, 1, chord.z, neighbor, neighbor.z) &&
          !SurfelSmoothNeighbor(vec4(face, 1), chord, 1, chord.z, neighbor, neighbor.z) &&
          !SurfelSmoothNeighbor(lighting, chord, 1, chord.z, face, 1) &&
          !SurfelSmoothNeighbor(lighting, offset, 1, offset.z, neighbor, neighbor.z) &&
          !SurfelSmoothNeighbor(lighting, chord, 0.6, chord.z, neighbor, neighbor.z);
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
    float depth = 0.0;
    ivec2 center = textureSize(u_Deferred, 0) / 2;
    for (int y = -4; y < 4; ++y)
    for (int x = -4; x < 4; ++x)
    {
        ivec2 pixel = center + ivec2(x, y);
        deferred += texelFetch(u_Deferred, pixel, 0);
        surfel += texelFetch(u_Surfel, pixel, 0);
        normal += texelFetch(u_Normal, pixel, 0);
        depth += texelFetch(u_CameraDepth, pixel, 0).r;
    }
    values[0] = deferred / 64.0;
    values[1] = surfel / 64.0;
    values[2] = normal / 64.0;
    vec2 moments = vec2(0.4, 0.17); // Mean 0.4 and variance 0.01.
    values[3] = vec4(SurfelVisibility(moments, 0.35), SurfelVisibility(moments, 0.80),
                     SurfelVisibility(vec2(0.4, 0.16), 0.80), texelFetch(u_CameraDepth, center, 0).r);
    uint first = SurfelRayPrefix(12u, 16u, 8u);
    uint second = SurfelRayPrefix(14u, 16u, 8u);
    uint end = SurfelRayPrefix(16u, 16u, 8u);
    values[4] = vec4(first, second - first, end - second, SurfelRayPrefix(16u, 16u, 32u));
    first = SurfelRayPrefix(12u, 16u, 32u);
    second = SurfelRayPrefix(14u, 16u, 32u);
    end = SurfelRayPrefix(16u, 16u, 32u);
    values[5] = vec4(first, second - first, end - second, SurfelRayPrefix(30014u, 30014u, 30001u));
    values[6] = CheckGridGeometry();
    values[8] = vec4(transport[0]);
    values[9] = vec4(occupancy[0]);
    values[9].z = depth / 64.0;
    values[10] = vec4(validKeys[0]);
    values[11] = u_Check.y != 0u ? vec4(primed[0]) : texelFetch(u_Surfel, center, 0);
    values[12] = rawObservations[0];
    values[13] = vec4(rawObservations[0].x, greenBlue[0], rawObservations[0].w);
    values[14] = vec4(surfaceChecks[0]);
    values[15] = u_Check.w == 4u ? vec4(edgeEnergy[0], freeCount, spawned) :
                 u_Check.w != 0u ? vec4(min(spawned, freeCount), denseArgs.x, denseArgs.w, activeArgs.w) : vec4(0);
    uint errors = checks[0].z + checks[0].w;
    if (u_Check.z != 0u && !CheckSmoothEdge()) ++errors;
    if (u_Check.x != 0u && transport[0].w > activeArgs.w) ++errors;
    values[7] = vec4(u_Check.x != 0u ? requested : 0u, checks[0].x, checks[0].y, errors);
}

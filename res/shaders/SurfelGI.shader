#shader compute
#version 460
#extension GL_EXT_ray_query : require

layout(binding = 1, rgba16f) uniform writeonly image2D u_Accum;
layout(binding = 4) uniform samplerCube u_Sky;
layout(binding = 10) uniform sampler2D u_Normal;
layout(binding = 14) uniform sampler2D u_Depth;

layout(std140, binding = 0) uniform SurfelFrame
{
    mat4 u_InvViewProj;
    mat4 u_View;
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

layout(local_size_x = 8, local_size_y = 8) in;
layout(push_constant) uniform SurfelStage { uvec4 stage; } pc;

const uint CAPACITY = 32768u;
const uint GRID_CAPACITY = 131072u;
const uint EMPTY = 0xffffffffu;
const uint LEVELS = 5u;
const uint MAX_LINKS = 48u;
const uint RECYCLE_AGE = 180u;
const float BASE_CELL = 0.08;
const float TARGET_RADIUS_PIXELS = 12.0;

struct Surfel
{
    vec4 positionRadius;
    vec4 normal;
    vec4 mean;         // irradiance / pi, variance-based blend reduction
    vec4 shortMean;    // short-term estimate, inconsistency
    vec4 variance;
    uvec4 state;       // birth frame, level, radiance sample count, last ray frame
};
layout(std430, binding = 6) buffer Pool { Surfel u_Surfels[CAPACITY]; };
layout(std430, binding = 7) buffer Grid
{
    uint u_Heads[GRID_CAPACITY];
    uint u_Links[CAPACITY * 8u];
};
layout(std430, binding = 8) buffer Work
{
    uint u_FreeCount, u_SpawnCount, u_TotalRequested, u_WorkPadding;
    uint u_Free[CAPACITY];
    uint u_LastUsed[CAPACITY];
    uvec2 u_Requests[CAPACITY]; // exclusive prefix and requested rays
};
layout(std430, binding = 15) buffer DepthMoments { vec2 u_Moments[CAPACITY * 32u]; };
layout(std430, binding = 16) buffer TileCandidates { uint u_TileCandidates[]; };

shared float g_Coverage[64];
shared uint g_Candidate[64];

bool ReadSurface(uvec2 pixel, out vec3 position, out vec3 normal)
{
    float depth = texelFetch(u_Depth, ivec2(pixel), 0).r;
    vec4 n = texelFetch(u_Normal, ivec2(pixel), 0);
    if (depth >= 1.0 || dot(n.xyz, n.xyz) < 0.25 || int(round(n.w)) == TS_UNLIT)
        return false;
    position = GBufferWorldPosition((vec2(pixel) + 0.5) / vec2(u_Config.yz), depth, u_InvViewProj);
    normal = normalize(n.xyz);
    return true;
}

float WorldPixelSize(vec3 p)
{
    float z = -(u_View * vec4(p, 1)).z;
    return u_Environment.x * mix(1.0, max(z, 0.001), u_Environment.y);
}

float CellSize(uint level) { return BASE_CELL * float(1u << level); }

uint GridLevel(float radius)
{
    return uint(clamp(ceil(log2((2.01 * radius) / BASE_CELL)), 0.0, float(LEVELS - 1u)));
}

float SurfelRadius(vec3 p)
{
    return clamp(WorldPixelSize(p) * TARGET_RADIUS_PIXELS, 0.0125, CellSize(LEVELS - 1u) / 2.01);
}

uint HashCell(ivec3 cell, uint level)
{
    uvec3 c = uvec3(cell);
    return PT_Pcg(c.x * 73856093u ^ c.y * 19349663u ^ c.z * 83492791u ^
                  level * 2654435761u) & (GRID_CAPACITY - 1u);
}

ivec3 CellCorner(uint corner)
{
    return ivec3(corner & 1u, (corner >> 1u) & 1u, corner >> 2u);
}

ivec3 FirstCell(vec4 posRadius, float cellSize)
{
    return ivec3(floor((posRadius.xyz - posRadius.w) / cellSize));
}

// Rebuild lists each frame from persistent records. The sphere bounds are a
// conservative proxy for the surfel disk. A diameter smaller than the cell
// guarantees at most eight insertions per surfel.
void InsertSurfel(uint id)
{
    vec4 posRadius = u_Surfels[id].positionRadius;
    uint level = u_Surfels[id].state.y;
    float cellSize = CellSize(level);
    ivec3 lo = FirstCell(posRadius, cellSize);
    ivec3 hi = ivec3(floor((posRadius.xyz + posRadius.w) / cellSize));
    for (uint corner = 0u; corner < 8u; ++corner)
    {
        ivec3 cell = lo + CellCorner(corner);
        if (any(greaterThan(cell, hi)))
            continue;
        uint node = id * 8u + corner;
        uint head = HashCell(cell, level);
        u_Links[node] = atomicExchange(u_Heads[head], node);
    }
}

vec2 DepthUV(vec3 direction, vec3 normal, out uint hemisphere)
{
    vec3 tangent, bitangent;
    PT_Basis(normal, tangent, bitangent);
    vec3 local = vec3(dot(direction, tangent), dot(direction, bitangent), dot(direction, normal));
    hemisphere = local.z < 0.0 ? 1u : 0u;
    vec2 diamond = local.xy / max(dot(abs(local), vec3(1)), 1e-5);
    return 0.5 + 0.5 * vec2(diamond.x + diamond.y, diamond.x - diamond.y);
}

uint DepthIndex(uint id, uint hemisphere, ivec2 texel)
{
    return id * 32u + hemisphere * 16u + uint(texel.y * 4 + texel.x);
}

void RecordDepth(uint id, Surfel s, vec3 direction, float hitDistance)
{
    uint hemisphere;
    ivec2 texel = clamp(ivec2(4.0 * DepthUV(direction, s.normal.xyz, hemisphere)), ivec2(0), ivec2(3));
    float z = min(2.0, hitDistance / s.positionRadius.w);
    uint index = DepthIndex(id, hemisphere, texel);
    u_Moments[index] = mix(u_Moments[index], vec2(z, z * z), 0.22);
}

float Visibility(uint id, Surfel s, vec3 delta, float len)
{
    if (len <= 1e-5)
        return 1.0;
    uint hemisphere;
    vec2 uv = clamp(4.0 * DepthUV(delta / len, s.normal.xyz, hemisphere) - 0.5, 0.0, 3.0);
    ivec2 lo = ivec2(uv), hi = min(lo + 1, ivec2(3));
    vec2 t = fract(uv);
    vec2 depth = mix(mix(u_Moments[DepthIndex(id, hemisphere, lo)],
                         u_Moments[DepthIndex(id, hemisphere, ivec2(hi.x, lo.y))], t.x),
                     mix(u_Moments[DepthIndex(id, hemisphere, ivec2(lo.x, hi.y))],
                         u_Moments[DepthIndex(id, hemisphere, hi)], t.x), t.y);
    return SurfelVisibility(depth, len / s.positionRadius.w);
}

float SurfaceWeight(Surfel s, vec3 p, vec3 n, out vec3 delta, out float len)
{
    delta = p - s.positionRadius.xyz;
    len = length(delta);
    float radius = s.positionRadius.w;
    float alignment = smoothstep(0.75, 0.99, dot(n, s.normal.xyz));
    float planeDistance = max(abs(dot(delta, n)), abs(dot(delta, s.normal.xyz)));
    return alignment * (1.0 - smoothstep(0.35 * radius, radius, len)) *
        (1.0 - smoothstep(0.06 * radius, 0.35 * radius, planeDistance));
}

// At each scale inspect the cell that contains the receiver. Surfel disks that
// cross a cell boundary were inserted on both sides. Validate the original
// integer coordinates because different cells can hash to the same bucket.
vec4 Gather(vec3 p, vec3 n, bool resolve, bool markUsed)
{
    vec3 light = vec3(0);
    float total = 0;
    for (uint level = 0u; level < LEVELS; ++level)
    {
        float cellSize = CellSize(level);
        ivec3 cell = ivec3(floor(p / cellSize));
        uint node = u_Heads[HashCell(cell, level)];
        for (uint i = 0u; node != EMPTY && i < MAX_LINKS; ++i)
        {
            uint id = node / 8u;
            Surfel s = u_Surfels[id];
            uint next = u_Links[node];
            if (s.state.y == level &&
                all(equal(cell, FirstCell(s.positionRadius, cellSize) + CellCorner(node & 7u))))
            {
                vec3 delta;
                float len;
                float weight = SurfaceWeight(s, p, n, delta, len);
                if (weight > 0.0)
                {
                    weight *= Visibility(id, s, delta, len);
                    if (resolve)
                    {
                        weight *= min(1.0, float(s.state.z) / 8.0);
                        light += s.mean.rgb * weight;
                        if (markUsed && weight > 0.02)
                            atomicMax(u_LastUsed[id], u_Frame.x);
                    }
                    total += weight;
                    if (!resolve && total >= 1.0)
                        return vec4(0, 0, 0, 1);
                }
            }
            node = next;
        }
    }
    return vec4(light / max(total, 1e-5), clamp(total, 0.0, 1.0));
}

void FindGap()
{
    uint lane = gl_LocalInvocationIndex;
    uvec2 tile = gl_WorkGroupID.xy;
    float least = 2.0;
    uint candidate = EMPTY;
    for (uint i = 0u; i < 4u; ++i)
    {
        uvec2 pixel = tile * 16u + 2u * gl_LocalInvocationID.xy + uvec2(i & 1u, i >> 1u);
        vec3 p, n;
        if (all(lessThan(pixel, u_Config.yz)) && ReadSurface(pixel, p, n))
        {
            float coverage = Gather(p, n, false, false).a;
            if (coverage < least)
            {
                least = coverage;
                candidate = pixel.y * u_Config.y + pixel.x;
            }
        }
    }
    g_Coverage[lane] = least;
    g_Candidate[lane] = candidate;
    barrier();
    for (uint stride = 32u; stride > 0u; stride >>= 1u)
    {
        if (lane < stride && g_Coverage[lane + stride] < g_Coverage[lane])
        {
            g_Coverage[lane] = g_Coverage[lane + stride];
            g_Candidate[lane] = g_Candidate[lane + stride];
        }
        barrier();
    }
    if (lane != 0u)
        return;

    uint tileIndex = tile.y * u_Frame.z + tile.x;
    u_TileCandidates[tileIndex] = EMPTY;
    candidate = g_Candidate[0];
    uint rng = PT_InitRng(tileIndex, 0u, u_Frame.x);
    if (candidate == EMPTY || g_Coverage[0] >= mix(0.55, 0.80, PT_Rand(rng)))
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
    u_Surfels[id] = Surfel(vec4(p, radius), vec4(n, 0),
        vec4(0, 0, 0, 1), vec4(0), vec4(0), uvec4(u_Frame.x, GridLevel(radius), 0, 0));
    u_LastUsed[id] = u_Frame.x;
    for (uint bin = 0u; bin < 32u; ++bin)
        u_Moments[id * 32u + bin] = vec2(2, 4);
    InsertSurfel(id);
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
    uint lightIndex = min(uint(PT_Rand(rng) * float(u_Config.x)), u_Config.x - 1u);
    Surface surface = Surface(bounce.position, bounce.shadingNormal, -direction, vec3(0), vec3(0), 0.0);
    LightSample light;
    float distance;
    vec2 lightXi = vec2(PT_Rand(rng), PT_Rand(rng));
    if (!PBRSampleLight(u_Lights[lightIndex], surface, lightXi, light, distance) ||
        dot(bounce.geometricNormal, light.L) <= 0.0)
        return radiance;
    PTRay shadow = PTRay(PT_OffsetOrigin(bounce.position, bounce.geometricNormal, light.L),
                          0.0, light.L, distance * 0.999);
    if (!PT_Occluded(shadow))
    {
        vec3 color = material.baseColor.rgb *
            PT_SampleBaseColor(material.baseColorTexture, MaterialUV(bounce.uv, material.tilingOffset)).rgb;
        radiance += light.radiance * light.diffuseTerm * color *
            ((1.0 - material.metallic) * float(u_Config.x) / PI);
    }
    return radiance;
}

void Request(uint id)
{
    u_Requests[id] = uvec2(0);
    Surfel s = u_Surfels[id];
    if (s.state.x == 0u)
        return;
    uint sinceUsed = u_Frame.x - u_LastUsed[id];
    uint sinceTrace = u_Frame.x - s.state.w;
    uint request;
    if (s.state.z < 12u)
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

void Trace(uint id)
{
    uvec2 request = u_Requests[id];
    if (request.y == 0u)
        return;
    uint count = SurfelRayPrefix(request.x + request.y, u_TotalRequested, u_Config.w) -
                 SurfelRayPrefix(request.x, u_TotalRequested, u_Config.w);
    if (count == 0u)
        return;

    Surfel s = u_Surfels[id];
    uint rng = PT_InitRng(id, s.state.z, u_Frame.x);
    uint samples = 0u;
    vec3 sum = vec3(0);
    for (uint i = 0u; i < count; ++i)
    {
        vec3 direction;
        float distance;
        // A budgeted radial ray gives the depth function samples around the
        // disk, including its back hemisphere and grazing directions.
        if (i > 0u && ((i + u_Frame.x + id) & 3u) == 0u)
        {
            float z = 2.0 * PT_Rand(rng) - 1.0;
            float phi = 2.0 * PI * PT_Rand(rng);
            float r = sqrt(max(0.0, 1.0 - z * z));
            direction = vec3(r * cos(phi), r * sin(phi), z);
            PTHit hit;
            PTRay ray = PTRay(PT_OffsetOrigin(s.positionRadius.xyz, s.normal.xyz, direction),
                              0.0, direction, 2.0 * s.positionRadius.w);
            distance = PT_IntersectScene(ray, hit) ? hit.t : ray.tMax;
        }
        else
        {
            vec2 xi = vec2(PT_Rand(rng), PT_Rand(rng));
            direction = PT_CosineSample(s.normal.xyz, xi.x, xi.y);
            sum += TraceBounce(s, direction, rng, distance);
            ++samples;
        }
        RecordDepth(id, s, direction, distance);
    }
    UpdateSurfelMean(sum / float(samples), s.state.z, samples, u_Environment.z,
                     s.mean, s.shortMean, s.variance.rgb);
    s.state.z = min(s.state.z + samples, 65535u);
    s.state.w = u_Frame.x;
    u_Surfels[id] = s;
}

void main()
{
    uint index = gl_WorkGroupID.x * 64u + gl_LocalInvocationIndex;
    if (pc.stage.x == 0u)
    {
        u_Heads[index] = EMPTY;
        if (index == 0u)
        {
            u_FreeCount = 0u;
            u_SpawnCount = 0u;
            u_TotalRequested = 0u;
        }
    }
    else if (pc.stage.x == 1u)
    {
        if (u_Frame.y != 0u || u_Surfels[index].state.x == 0u ||
            u_Frame.x - u_LastUsed[index] > RECYCLE_AGE)
        {
            u_Surfels[index].state.x = 0u;
            u_Free[atomicAdd(u_FreeCount, 1u)] = index;
        }
        else
            InsertSurfel(index);
    }
    else if (pc.stage.x == 2u)
        FindGap();
    else if (pc.stage.x == 3u)
    {
        if (index < u_Frame.z * u_Frame.w)
            SpawnSurfel(index);
    }
    else if (pc.stage.x == 4u)
        Request(index);
    else if (pc.stage.x == 5u)
        Trace(index);
    else
    {
        uvec2 pixel = gl_GlobalInvocationID.xy;
        if (any(greaterThanEqual(pixel, u_Config.yz)))
            return;
        vec3 p, n;
        vec4 result = vec4(0);
        if (pc.stage.x == 6u && ReadSurface(pixel, p, n))
        {
            uint phase = (pixel.x & 3u) | ((pixel.y & 3u) << 2u);
            result = Gather(p, n, true, phase == (u_Frame.x & 15u));
        }
        imageStore(u_Accum, ivec2(pixel), result);
    }
}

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
    uvec4 u_Frame;      // frame, update offset, reset flag, update count
    uvec4 u_Config;     // light count, cache capacity, viewport width, height
    vec4 u_Environment;
    uvec4 u_Relight;   // lighting epoch, first frame of the new epoch
};

#define PT_CUSTOM_FRAME
#define PT_RAY_INSTANCE_MASK 0x01u
#include "include/PathTraceTraceRayQuery.glsl"
#include "include/PathTraceMaterial.glsl"
#include "include/GBuffer.glsl"
#include "include/PBR.glsl"

layout(local_size_x = 8, local_size_y = 8) in;
layout(push_constant) uniform SurfelStage { uvec4 stage; } pc;

const float CELL_SIZE = 0.35;
const float PLANE_SLICE = CELL_SIZE / 20.0;
const uint RELIGHT_GRACE = 8u;
const uint LIFETIME = 240u;
const uint RAYS_PER_UPDATE = 4u;
const uint EMPTY = 0xffffffffu;

// rgb stores irradiance divided by pi, so the receiver's diffuse reflectance
// can be applied at shading time. w is the accumulated sample count.
struct Surfel
{
    vec4 positionConfidence; // xyz: position, w: geometric coverage accumulated on this surface
    vec3 normal;
    uint lightingEpoch;
    vec4 lighting;
    ivec4 cellAndFrame;
};
layout(std430, binding = 6) buffer Cache { Surfel u_Surfels[]; };
layout(std430, binding = 7) buffer Candidates { uint u_Candidates[]; };

uint NormalBin(vec3 n)
{
    vec3 a = abs(n);
    uint axis = a.x >= max(a.y, a.z) ? 0u : (a.y >= a.z ? 1u : 2u);
    return 2u * axis + (n[axis] < 0.0 ? 1u : 0u);
}

// Index the tangent cell and a finer slice along the dominant normal axis.
// Project the local plane to the centre of the tangent cell so sloped
// surfaces can share a key across the cell without merging parallel sheets.
float PlaneLayer(vec3 p, vec3 n, ivec3 cell, int axis)
{
    vec3 delta = (vec3(cell) + 0.5) * CELL_SIZE - p;
    delta[axis] = 0.0;
    return (p[axis] - dot(n, delta) / n[axis]) / PLANE_SLICE;
}

ivec3 Cell(vec3 p, vec3 n, uint normalBin)
{
    ivec3 cell = ivec3(floor(p / CELL_SIZE));
    int axis = int(normalBin >> 1u);
    cell[axis] = int(floor(PlaneLayer(p, n, cell, axis)));
    return cell;
}

uint Slot(ivec3 cell, uint normalBin)
{
    uvec3 c = uvec3(cell);
    return PT_Pcg(c.x * 73856093u ^ c.y * 19349663u ^ c.z * 83492791u ^
                  normalBin * 2654435761u) & (u_Config.y - 1u);
}

bool ReadSurface(uvec2 pixel, out vec3 position, out vec3 normal)
{
    float depth = texelFetch(u_Depth, ivec2(pixel), 0).r;
    vec4 n = texelFetch(u_Normal, ivec2(pixel), 0);
    if (depth >= 1.0 || dot(n.xyz, n.xyz) < 0.25 || int(round(n.w)) == TS_UNLIT)
        return false;
    position = GBufferWorldPosition((vec2(pixel) + 0.5) / vec2(u_Config.zw), depth, u_InvViewProj);
    normal = normalize(n.xyz);
    return true;
}

vec3 TraceBounce(vec3 position, vec3 normal, inout uint rng)
{
    vec2 xi = vec2(PT_Rand(rng), PT_Rand(rng));
    vec3 direction = PT_CosineSample(normal, xi.x, xi.y);
    PTRay ray = PTRay(PT_OffsetOrigin(position, normal, direction), 0.0, direction, PT_INF);
    PTHit hit;
    if (!PT_IntersectScene(ray, hit))
        return u_Environment.a > 0.0 ? SampleSkyboxLinear(u_Sky, direction) * u_Environment.a : vec3(0);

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

void UpdateSurfel(uint slot)
{
    Surfel surfel = u_Surfels[slot];
    int seen = surfel.cellAndFrame.w;
    uint age = u_Frame.x - uint(seen);
    uint candidate = u_Candidates[slot];
    if (candidate == EMPTY)
        return;

    uvec2 pixel = uvec2(candidate % u_Config.z, candidate / u_Config.z);
    vec3 p, n;
    if (!ReadSurface(pixel, p, n))
        return;
    ivec3 cell = Cell(p, n, NormalBin(n));
    bool sameCell = seen != 0 && all(equal(surfel.cellAndFrame.xyz, cell));
    bool sameSurface = sameCell && dot(n, surfel.normal.xyz) > 0.9 &&
        abs(dot(p - surfel.positionConfidence.xyz, surfel.normal)) < PLANE_SLICE;
    if (seen != 0 && !sameSurface && age < 12u)
        return;
    if (!sameSurface || age > LIFETIME)
    {
        surfel.positionConfidence = vec4(p, 0);
        surfel.normal = n;
        surfel.lighting = vec4(0);
    }
    surfel.cellAndFrame = ivec4(cell, int(u_Frame.x));

    // Retain support for an existing surface after a light edit. The next
    // update replaces its old lighting, then integrates samples of the new epoch.
    float previousCount = surfel.lightingEpoch == u_Relight.x ? surfel.lighting.w : 0.0;
    uint rng = PT_InitRng(slot, uint(previousCount), u_Frame.x);
    vec3 estimate = vec3(0);
    for (uint i = 0u; i < RAYS_PER_UPDATE; ++i)
        estimate += TraceBounce(surfel.positionConfidence.xyz, surfel.normal, rng);
    float count = min(previousCount + float(RAYS_PER_UPDATE), 64.0);
    surfel.lighting = vec4(mix(surfel.lighting.rgb, estimate / float(RAYS_PER_UPDATE),
                              float(RAYS_PER_UPDATE) / count), count);
    surfel.positionConfidence.w = min(1.0, surfel.positionConfidence.w + float(RAYS_PER_UPDATE) / 16.0);
    surfel.lightingEpoch = u_Relight.x;
    u_Surfels[slot] = surfel;
}

vec4 Resolve(vec3 p, vec3 n)
{
    ivec3 first = ivec3(floor(p / CELL_SIZE - 0.5));
    uint normalBin = NormalBin(n);
    int axis = int(normalBin >> 1u);
    int tangentX = (axis + 1) % 3;
    int tangentY = (axis + 2) % 3;
    vec3 color = vec3(0);
    float total = 0.0;
    float confidence = 0.0;
    for (int y = 0; y <= 1; ++y)
    for (int x = 0; x <= 1; ++x)
    {
        ivec3 cell = first;
        cell[tangentX] += x;
        cell[tangentY] += y;
        int layer = int(floor(PlaneLayer(p, n, cell, axis) - 0.5));
        for (int z = 0; z <= 1; ++z)
        {
            cell[axis] = layer + z;
            Surfel s = u_Surfels[Slot(cell, normalBin)];
            if (s.cellAndFrame.w == 0 || !all(equal(s.cellAndFrame.xyz, cell)) ||
                u_Frame.x - uint(s.cellAndFrame.w) > LIFETIME ||
                (s.lightingEpoch != u_Relight.x && u_Frame.x - u_Relight.y >= RELIGHT_GRACE))
                continue;
            vec3 delta = p - s.positionConfidence.xyz;
            float alignment = smoothstep(0.85, 0.99, dot(n, s.normal));
            float planeDistance = max(abs(dot(delta, s.normal)), abs(dot(delta, n)));
            float separation = 1.0 - smoothstep(PLANE_SLICE * 0.3, PLANE_SLICE, planeDistance);
            float weight = alignment * separation * (1.0 - smoothstep(0.1, 1.6, length(delta) / CELL_SIZE));
            color += s.lighting.rgb * weight;
            total += weight;
            confidence = max(confidence, weight * s.positionConfidence.w);
        }
    }
    return vec4(color / max(1e-5, total), confidence);
}

void main()
{
    uint index = gl_WorkGroupID.x * 64u + gl_LocalInvocationIndex;
    uvec2 pixel = gl_GlobalInvocationID.xy;
    if (pc.stage.x == 0u)
    {
        u_Candidates[index] = EMPTY;
        if (u_Frame.z != 0u)
            u_Surfels[index] = Surfel(vec4(0), vec3(0), 0u, vec4(0), ivec4(0));
    }
    else if (pc.stage.x == 1u)
    {
        // Cycle the sample within each 4x4 pixel tile over sixteen cache frames.
        // The per-tile hash gives neighbouring tiles different phases.
        uint phase = (PT_Pcg(pixel.x + pixel.y * u_Config.z) + u_Frame.x) & 15u;
        pixel = pixel * 4u + uvec2(phase & 3u, phase >> 2u);
        vec3 p, n;
        if (all(lessThan(pixel, u_Config.zw)) && ReadSurface(pixel, p, n))
        {
            uint normalBin = NormalBin(n);
            uint slot = Slot(Cell(p, n, normalBin), normalBin);
            atomicMin(u_Candidates[slot], pixel.y * u_Config.z + pixel.x);
        }
    }
    else if (pc.stage.x == 2u)
    {
        if (index < u_Frame.w)
            UpdateSurfel((index + u_Frame.y) & (u_Config.y - 1u));
    }
    else if (all(lessThan(pixel, u_Config.zw)))
    {
        vec3 p, n;
        vec4 result = vec4(0);
        if (pc.stage.x == 3u && ReadSurface(pixel, p, n))
            result = Resolve(p, n);
        imageStore(u_Accum, ivec2(pixel), result);
    }
}

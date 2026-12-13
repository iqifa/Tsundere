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
const uint LIFETIME = 240u;
const uint RAYS_PER_UPDATE = 4u;
const uint EMPTY = 0xffffffffu;

// rgb stores irradiance divided by pi, so the receiver's diffuse reflectance
// can be applied at shading time. w is the accumulated sample count.
struct Surfel
{
    vec4 positionRadius;
    vec4 normal;
    vec4 lighting;
    ivec4 cellAndFrame;
};
layout(std430, binding = 6) buffer Cache { Surfel u_Surfels[]; };
layout(std430, binding = 7) buffer Candidates { uint u_Candidates[]; };

ivec3 Cell(vec3 p) { return ivec3(floor(p / CELL_SIZE)); }

uint NormalBin(vec3 n)
{
    vec3 a = abs(n);
    uint axis = a.x >= max(a.y, a.z) ? 0u : (a.y >= a.z ? 1u : 2u);
    return 2u * axis + (n[axis] < 0.0 ? 1u : 0u);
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
    ivec3 cell = Cell(p);
    bool sameCell = seen != 0 && all(equal(surfel.cellAndFrame.xyz, cell));
    bool sameSurface = sameCell && dot(n, surfel.normal.xyz) > 0.9 &&
        abs(dot(p - surfel.positionRadius.xyz, surfel.normal.xyz)) < CELL_SIZE * 0.12;
    if (seen != 0 && !sameSurface && age < 12u)
        return;
    if (!sameSurface || age > LIFETIME)
    {
        surfel.positionRadius = vec4(p, CELL_SIZE);
        surfel.normal = vec4(n, 0);
        surfel.lighting = vec4(0);
    }
    surfel.cellAndFrame = ivec4(cell, int(u_Frame.x));

    uint rng = PT_InitRng(slot, uint(surfel.lighting.w), u_Frame.x);
    vec3 estimate = vec3(0);
    for (uint i = 0u; i < RAYS_PER_UPDATE; ++i)
        estimate += TraceBounce(surfel.positionRadius.xyz, surfel.normal.xyz, rng);
    float count = min(surfel.lighting.w + float(RAYS_PER_UPDATE), 64.0);
    surfel.lighting = vec4(mix(surfel.lighting.rgb, estimate / float(RAYS_PER_UPDATE),
                              float(RAYS_PER_UPDATE) / count), count);
    u_Surfels[slot] = surfel;
}

vec4 Resolve(vec3 p, vec3 n)
{
    ivec3 first = ivec3(floor(p / CELL_SIZE - 0.5));
    uint normalBin = NormalBin(n);
    vec3 color = vec3(0);
    float total = 0.0;
    float confidence = 0.0;
    for (int z = 0; z <= 1; ++z)
    for (int y = 0; y <= 1; ++y)
    for (int x = 0; x <= 1; ++x)
    {
        ivec3 cell = first + ivec3(x, y, z);
        Surfel s = u_Surfels[Slot(cell, normalBin)];
        if (s.cellAndFrame.w == 0 || !all(equal(s.cellAndFrame.xyz, cell)) ||
            u_Frame.x - uint(s.cellAndFrame.w) > LIFETIME)
            continue;
        vec3 delta = p - s.positionRadius.xyz;
        float alignment = smoothstep(0.85, 0.99, dot(n, s.normal.xyz));
        float separation = 1.0 - smoothstep(0.04, 0.18, abs(dot(delta, s.normal.xyz)) / s.positionRadius.w);
        float weight = alignment * separation * (1.0 - smoothstep(0.1, 1.6, length(delta) / s.positionRadius.w));
        color += s.lighting.rgb * weight;
        total += weight;
        confidence = max(confidence, weight * min(s.lighting.w / 16.0, 1.0));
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
            u_Surfels[index] = Surfel(vec4(0), vec4(0), vec4(0), ivec4(0));
    }
    else if (pc.stage.x == 1u)
    {
        // Cycle the sample within each 4x4 pixel tile over sixteen cache frames.
        // The per-tile hash gives neighbouring tiles different phases.
        uint phase = (PT_Pcg(pixel.x + pixel.y * u_Config.z) + u_Frame.x) & 15u;
        pixel = pixel * 4u + uvec2(phase & 3u, phase >> 2u);
        vec3 p, n;
        if (all(lessThan(pixel, u_Config.zw)) && ReadSurface(pixel, p, n))
            atomicMin(u_Candidates[Slot(Cell(p), NormalBin(n))], pixel.y * u_Config.z + pixel.x);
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

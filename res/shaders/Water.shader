#render_pass forward
#render_queue water
#shader vertex
#version 430 core

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;

layout(push_constant) uniform DrawPush
{
    mat4 model;
    mat4 prevModel;
} pc;

layout(std140, binding = 2) uniform PerFrame_Camera
{
    mat4 jitteredViewProj;
    mat4 viewProj;
    mat4 prevViewProj;
};

layout(location = 0) out vec3 v_Normal;
layout(location = 1) out vec3 v_Position;

layout(location = 2) flat out mat4 invViewProj;

void main()
{
    invViewProj = inverse(jitteredViewProj);
    gl_Position = jitteredViewProj * pc.model * vec4(aPos, 1.0);
    v_Position = (pc.model * vec4(aPos, 1.0)).xyz;
    v_Normal = mat3(transpose(inverse(pc.model))) * aNormal;
}

#shader fragment
#version 430 core

#include "include/SceneTextures.glsl"
#include "include/ScreenSpaceCommon.glsl"
layout(location = 2) flat in mat4 invViewProj;
layout(std140, binding = 2) uniform PerFrame_Camera
{
    mat4 jitteredViewProj;
    mat4 viewProj;
    mat4 prevViewProj;
};

layout(location = 0) in vec3 v_Normal;
layout(location = 1) in vec3 v_Position;
layout(location = 0) out vec4 FragColor;

layout(std140, binding = 1) uniform PerFrame_Water
{
    vec4 viewPos;
    vec4 waterEnvironment;
    float timeSeconds;
    int hasSky;
    vec2 _padFrame;
};

layout(std140, binding = 3) uniform PerMaterial
{
    vec3 u_Absorption;
    float u_IOR;
    vec3 u_Scattering;
    float u_WaveStrength;
    vec3 u_WaterColor;
    float _padWater;
};

#include "include/WaterWaves.glsl"
layout(binding = 27) uniform samplerCube u_SceneSky;
#include "include/RasterWater.glsl"

// Clip the positive ray against a homogeneous half-space a + b*t >= 0.
void clipWaterRay(float a, float b, inout float extent)
{
    if (b < 0.0) extent = min(extent, a / -b);
}

const int WATER_DEPTH_STEP = 0;
const int WATER_DEPTH_REFINE = 1;
const int WATER_DEPTH_RESOLVE = 2;

// Water and the two opaque textures share the current frame's jittered grid.
vec3 sampleWaterDepth(vec2 uv, int mode)
{
    vec2 size = vec2(textureSize(u_OpaqueDepth, 0));
    vec2 texel = uv * size - 0.5;
    vec2 f = fract(texel);
    // Center the gather on exactly the four texels used for f. Near a texel
    // boundary sampler coordinate rounding can otherwise pick the next quad.
    vec2 centerUV = (floor(texel) + 1.0) / size;
    vec4 z = textureGather(u_OpaqueDepth, centerUV);
    if (mode == WATER_DEPTH_STEP)
    {
        // Nearest alone loses the subpixel shift. Reject a large jump in
        // reciprocal depth (approximately 1 - z) before interpolating.
        vec2 lo = min(z.xy, z.zw), hi = max(z.xy, z.zw);
        float nearest = min(lo.x, lo.y), farthest = max(hi.x, hi.y);
        if (farthest - nearest > 0.10 * (1.0 - nearest))
            f = step(vec2(0.5), f);
        vec2 rows = mix(z.wx, z.zy, f.x);
        return vec3(uv, mix(rows.x, rows.y, f.y));
    }

    // A steep surface can span several ray steps inside one depth texel.
    // Filter the refined hit without including clear depth or unrelated layers.
    vec2 pairZ = mix(z.wx, z.zy, step(0.5, f.x));
    float center = mix(pairZ.x, pairZ.y, step(0.5, f.y));
    if (center >= 1.0 || abs(invViewProj[2][3]) < 1e-6) return vec3(uv, center);

    // Clip W is linear view depth here. Reject a 6-15% jump in its reciprocal.
    float invW = (invViewProj * vec4(uv * 2.0 - 1.0, DeviceDepthToClipZ(center), 1.0)).w;
    float dz = invViewProj[2][3] * (DeviceDepthToClipZ(1.0) - DeviceDepthToClipZ(0.0));
    float scale = abs(dz) / max(invW, 1e-6);
    vec4 jump = (center - z) * scale;
    vec4 w = vec4(1.0 - f.x, f.x, f.x, 1.0 - f.x) * vec4(f.y, f.y, 1.0 - f.y, 1.0 - f.y);
    w *= (1.0 - smoothstep(0.06, 0.15, abs(jump))) * (1.0 - step(1.0, z));
    float depth = dot(w, z) / max(dot(w, vec4(1.0)), 1e-6);
    if (mode != WATER_DEPTH_RESOLVE) return vec3(uv, depth);

    // Bilinear color sampling can pull foreground across a depth edge.
    // Only inspect the final footprint, never the individual ray steps.
    vec2 lo = max(uv - 1.6 / size, 0.5 / size);
    vec2 hi = min(uv + 1.6 / size, 1.0 - 0.5 / size);
    vec4 adjacent = vec4(textureLod(u_OpaqueDepth, vec2(lo.x, uv.y), 0.0).r,
                         textureLod(u_OpaqueDepth, vec2(uv.x, lo.y), 0.0).r,
                         textureLod(u_OpaqueDepth, vec2(hi.x, uv.y), 0.0).r,
                         textureLod(u_OpaqueDepth, vec2(uv.x, hi.y), 0.0).r);
    // Opposing slopes cancel on a plane, even at a grazing angle. Shift the
    // color lookup away from a nearer silhouette by at most two texels.
    vec4 slope = (center - adjacent) * scale;
    vec2 edge = smoothstep(0.07, 0.16, slope.xy + slope.zw);
    vec4 nearer = smoothstep(0.07, 0.16, slope);
    vec2 away = (nearer.xy - nearer.zw) * edge;
    vec2 colorUV = uv + 1.9 * away / (max(1.0, length(away)) * size);
    return vec3(clamp(colorUV, 0.5 / size, 1.0 - 0.5 / size), depth);
}

// xy = color UV, z = ray depth, w = opaque depth (both in device space).
vec4 sampleRay(vec3 start, vec3 delta, float t, bool refine)
{
    vec2 uv = start.xy + delta.xy * t;
    vec2 halfTexel = 0.5 / vec2(textureSize(u_OpaqueDepth, 0));
    uv = clamp(uv, halfTexel, 1.0 - halfTexel);
    float depth = sampleWaterDepth(uv, refine ? WATER_DEPTH_REFINE : WATER_DEPTH_STEP).z;
    return vec4(uv, start.z + delta.z * t, depth);
}

// Perspective-correct distance along the original world ray.
float waterRayDistance(float t, float startW, float endW, float extent)
{
    return extent * t * startW / mix(endW, startW, t);
}

struct WaterHit
{
    vec2 uv;
    vec3 position;        // Opaque scene point, also for the last visible fallback.
    float thickness;       // World distance perpendicular to the water plane.
    float visibleFraction; // Fraction of the water path visible before an occluder.
};

// Traverse the same straight projected segment for reflection and refraction.
bool traceWaterRay(vec3 origin, vec3 ray, vec3 sideNormal, bool transmission, out WaterHit hit)
{
    hit = WaterHit(vec2(0.0), vec3(0.0), 0.0, 0.0);
    if (dot(ray, sideNormal) <= 0.0) return false;
    vec4 a = jitteredViewProj * vec4(origin, 1.0);
    vec4 d = jitteredViewProj * vec4(ray, 0.0);
    float extent = 3.0;
    float nearZ = DeviceDepthToClipZ(0.0);
    clipWaterRay(a.z - nearZ * a.w, d.z - nearZ * d.w, extent);
    clipWaterRay(a.w - a.z, d.w - d.z, extent);
    clipWaterRay(a.w + a.x, d.w + d.x, extent);
    clipWaterRay(a.w - a.x, d.w - d.x, extent);
    clipWaterRay(a.w + a.y, d.w + d.y, extent);
    clipWaterRay(a.w - a.y, d.w - d.y, extent);
    vec4 b = a + extent * d;
    if (extent <= 0.0 || min(a.w,b.w) <= 0.0) return false;

    vec3 start = vec3(a.xy / a.w * 0.5 + 0.5, ClipZToDeviceDepth(a.z / a.w));
    vec3 end = vec3(b.xy / b.w * 0.5 + 0.5, ClipZToDeviceDepth(b.z / b.w));
    vec3 delta = end - start;
    vec2 size = vec2(textureSize(u_OpaqueDepth, 0));
    vec2 span = abs(delta.xy * size);
    // One sample per major-axis pixel within budget. Retain depth samples
    // even when the projected segment is shorter than one pixel.
    int steps = int(clamp(ceil(max(span.x, span.y)), 8.0, 48.0));
    float lo = 0.0;
    bool occluded = false;
    vec4 lastVisible = vec4(start, 1.0);
    for (int i = 1; i <= steps; ++i)
    {
        float hi = float(i) / float(steps);
        vec4 probe = sampleRay(start, delta, hi, false);
        if (probe.z < probe.w || probe.w >= 1.0)
        {
            lastVisible = probe;
            lo = hi;
            occluded = false;
            continue;
        }
        if (occluded) continue;

        // Refine in world distance so grazing rays retain
        // precision even when the last pixel covers a long depth interval.
        float left = waterRayDistance(lo, a.w, b.w, extent);
        float right = waterRayDistance(hi, a.w, b.w, extent);
        for (int j = 0; j < 7; ++j)
        {
            float mid = (left + right) * 0.5;
            float t = (mid / extent) * b.w / (a.w + mid * d.w);
            vec4 candidate = sampleRay(start, delta, t, transmission);
            if (candidate.z < candidate.w || candidate.w >= 1.0)
            {
                left = mid;
                lastVisible = candidate;
            }
            else
            {
                right = mid;
                probe = candidate;
            }
        }

        vec3 scene = ReconstructWorldPosition(probe.xy, probe.w, invViewProj);
        float thickness = dot(scene - origin, sideNormal);
        // Allow for the footprint of a sloping surface, but never bridge a large gap.
        float tolerance = transmission ? clamp(0.04 * (a.w + right * d.w), 0.01, 0.06) : 0.01;
        if (thickness > 0.0 && distance(scene, origin + ray * right) <= tolerance + 2.0 * (right - left))
        {
            hit = WaterHit(probe.xy, scene, thickness, 1.0);
            return true;
        }
        // A foreground edge may hide the true bottom. Keep the last visible
        // background sample, but continue searching for a real intersection.
        // At a subpixel contact the first step may already be occluded.
        if (transmission && left == 0.0)
            lastVisible = sampleRay(start, delta, 0.0, false);
        if (transmission && hit.thickness == 0.0 && lastVisible.w < 1.0)
        {
            vec3 background = ReconstructWorldPosition(lastVisible.xy, lastVisible.w, invViewProj);
            float column = dot(background - origin, sideNormal);
            if (column > 0.0)
            {
                // Reduce the offset as more of the expected water column is hidden.
                float portion = clamp(left * dot(ray, sideNormal) / column, 0.0, 1.0);
                hit = WaterHit(lastVisible.xy, background, column, portion);
            }
        }
        // Reject silhouettes until the ray emerges in front of depth again.
        occluded = true;
    }
    return hit.thickness > 0.0;
}

bool sampleRefraction(vec3 p, vec3 normal, vec3 ray, out WaterHit hit)
{
    // First depth: reuse the candidate sampled during ray traversal. Suppress
    // distortion near contact without reducing the Snell offset in deeper water.
    if (!traceWaterRay(p, ray, -normal, true, hit)) return false;
    const float contactDepth = 0.04;
    float weight = smoothstep(0.0, contactDepth, hit.thickness) * hit.visibleFraction;

    // Second depth: validate the new UV and integrate absorption/scattering
    // over its water path. A foreground sample must not bleed through the water.
    vec2 uv = mix(SceneTextureUV(), hit.uv, weight);
    vec3 samplePoint = sampleWaterDepth(uv, WATER_DEPTH_RESOLVE);
    if (samplePoint.z < 1.0)
    {
        vec3 receiver = ReconstructWorldPosition(uv, samplePoint.z, invViewProj);
        float thickness = dot(p - receiver, normal);
        if (thickness >= 0.0)
            hit = WaterHit(samplePoint.xy, receiver, thickness, hit.visibleFraction);
    }
    return true;
}

void main()
{
    vec3 p = v_Position;
    vec3 incident = normalize(p - viewPos.xyz);
    vec3 surfaceNormal = normalize(v_Normal);
    if (dot(surfaceNormal, incident) > 0.0) surfaceNormal = -surfaceNormal;
    vec3 normal = WaterWaveNormal(surfaceNormal, p.xz, u_WaveStrength, timeSeconds);
    float ior = max(u_IOR, 1.001);
    float eta = 1.0 / ior;
    WaterInterface surface = EvaluateWaterInterface(incident, normal, surfaceNormal, eta);
    WaterHit hit;
    vec3 scattering = max(u_Scattering, vec3(0.0));
    vec3 extinction = max(u_Absorption, vec3(0.0)) + scattering;
    vec3 inscatter = WaterSource(max(u_WaterColor, vec3(0.0)), scattering, extinction);
    // With no visible bottom, use the deep-water limit. Falling back to
    // the camera UV here would draw an unrefracted copy of submerged objects.
    vec3 underwater;
    if (sampleRefraction(p, surfaceNormal, surface.transmitted, hit))
    {
        vec3 background = textureLod(u_OpaqueColor, hit.uv, 0.0).rgb;
        background *= WaterLightTransmission(hit.position, surfaceNormal, hit.thickness, extinction, eta);
        float pathLength = hit.thickness / max(0.01, -dot(surface.transmitted, surfaceNormal));
        underwater = mix(inscatter, background, WaterTransmission(extinction, pathLength));
    }
    else
        underwater = mix(inscatter, WaterEnvironment(surface.transmitted), WaterTransmission(extinction, 1e30));

    WaterHit reflected;
    vec3 reflection = traceWaterRay(p, surface.reflected, surfaceNormal, false, reflected)
        ? textureLod(u_OpaqueColor, reflected.uv, 0.0).rgb : WaterEnvironment(surface.reflected);
    // PT samples one branch. Raster sums their expected radiance, including
    // the eta-squared weight on both background and in-scattered light.
    FragColor = vec4(mix(underwater * WaterRadianceWeight(eta), reflection, surface.fresnel), 1.0);
}

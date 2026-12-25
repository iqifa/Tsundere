#ifndef TS_RASTER_SHADOW_GLSL
#define TS_RASTER_SHADOW_GLSL

// Keep the existing unoccluded quadrature. In ray mode, resample two
// disjoint strata by contribution luminance, then test one direction per
// non-empty stratum. A delta light only contributes to the first stratum.
struct RasterLighting
{
    vec3 sum;
#ifdef TS_RAY_SHADOWS
    vec3 second;
    vec2 weights;
    vec4 firstRay;
    vec4 secondRay;
    uint rng;
#endif
};

#ifdef TS_RAY_SHADOWS
layout(binding = 22) uniform accelerationStructureEXT u_ShadowTLAS;

#ifdef TS_DENOISE_SHADOWS
#include "ShadowSampling.glsl"
#endif

float ShadowRandom(inout uint state)
{
    state = state * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    float u = float(((word >> 22u) ^ word) >> 8u) * (1.0 / 16777216.0);
#ifdef TS_DENOISE_SHADOWS
    return fract(u + shadowPhase);
#else
    return u;
#endif
}

float RayVisibility(Surface s, vec4 ray)
{
    float scale = max(1.0, max(abs(s.P.x), max(abs(s.P.y), abs(s.P.z))));
    float bias = max(1e-4, scale * 2e-6);
    vec3 offset = (dot(s.N, ray.xyz) >= 0.0 ? s.N : -s.N) * (bias + s.shadowDepthError);
    vec3 direction = ray.xyz;
    float limit = ray.w;
    if (limit < 1e29)
    {
        // Preserve the sampled endpoint after moving the ray origin.
        vec3 delta = direction * limit - offset;
        float dist = length(delta);
        if (dist <= bias) return 1.0;
        direction = delta / dist;
        limit = dist - bias;
    }
    rayQueryEXT q;
    rayQueryInitializeEXT(q, u_ShadowTLAS,
        gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT,
        0x01u, s.P + offset, 0.0, direction, limit);
    while (rayQueryProceedEXT(q)) {}
    return rayQueryGetIntersectionTypeEXT(q, true) == gl_RayQueryCommittedIntersectionNoneEXT ? 1.0 : 0.0;
}
#endif

RasterLighting BeginRasterLighting(Surface s)
{
    RasterLighting a;
    a.sum = vec3(0);
#ifdef TS_RAY_SHADOWS
    a.second = vec3(0);
    a.weights = vec2(0);
    a.firstRay = a.secondRay = vec4(0);
    a.rng = s.shadowSeed;
#endif
    return a;
}

void AddRasterSample(inout RasterLighting a, uint i, vec3 value, vec3 direction, float dist)
{
#ifdef TS_RAY_SHADOWS
    float w = dot(value, vec3(0.2126, 0.7152, 0.0722));
    if (w <= 0.0) return;
    uint k = i & 1u;
    a.weights[k] += w;
    bool replace = ShadowRandom(a.rng) * a.weights[k] < w;
    if (k == 1u)
    {
        a.second += value;
        if (replace) a.secondRay = vec4(direction, dist);
        return;
    }
    if (replace) a.firstRay = vec4(direction, dist);
#endif
    a.sum += value;
}

vec3 ResolveRasterLighting(RasterLighting a, Surface s, uint count)
{
#ifdef TS_RAY_SHADOWS
#ifdef TS_DENOISE_SHADOWS
    if (count > 1u) softFull += (a.sum + a.second) / float(count);
#endif
    if (a.weights.x > 0.0) a.sum *= RayVisibility(s, a.firstRay);
    if (a.weights.y > 0.0) a.sum += a.second * RayVisibility(s, a.secondRay);
#ifdef TS_DENOISE_SHADOWS
    if (count > 1u) softVisible += a.sum / float(count);
#endif
#endif
    return a.sum / float(count);
}
#endif

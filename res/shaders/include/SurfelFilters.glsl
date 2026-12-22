#ifndef TS_SURFEL_FILTERS_GLSL
#define TS_SURFEL_FILTERS_GLSL

// SIGGRAPH 2021 GIBS, pp. 53–56. A near receiver is on the visible side
// of the mean, and the one-sided Chebyshev bound applies beyond it.
float SurfelVisibility(vec2 moments, float distance)
{
    if (distance <= moments.x)
        return 1.0;
    float beyond = distance - moments.x;
    float variance = max(moments.y - moments.x * moments.x, 0.0);
    return variance / (variance + beyond * beyond);
}

// On a continuous curved patch the chord falls between the two face
// planes. Parallel layers fail that test. A flat-shaded donor cannot
// cross a crease just because the angle happens to be small.
bool SurfelSmoothNeighbor(vec4 lighting, vec3 delta, float radius, float plane, vec3 n, float cosine)
{
    if (cosine < 0.97 || abs(plane) > 0.15 * radius || dot(delta, delta) > radius * radius)
        return false;
    float other = dot(delta, n);
    if (plane * other > 0.0 && abs(other) > 0.025 * radius)
        return false;
    return lighting.w < 0.99999 && dot(lighting.xyz, n) > cosine;
}

bool SurfelProductGreater(uint a, uint b, uint c, uint d)
{
    uint abHigh, abLow, cdHigh, cdLow;
    umulExtended(a, b, abHigh, abLow);
    umulExtended(c, d, cdHigh, cdLow);
    return abHigh > cdHigh || (abHigh == cdHigh && abLow > cdLow);
}

// Find floor(prefix * budget / total) exactly. The FP32 estimate is within
// one integer for the supported counts; compare full products to correct it.
// No shaderInt64 device feature is needed.
uint SurfelRayPrefix(uint prefix, uint total, uint budget)
{
    if (total == 0u)
        return 0u;
    uint estimate = uint(float(prefix) * float(budget) / float(total));
    if (estimate > 0u && SurfelProductGreater(estimate, total, prefix, budget))
        return estimate - 1u;
    if (estimate < budget && !SurfelProductGreater(estimate + 1u, total, prefix, budget))
        return estimate + 1u;
    return estimate;
}

const uint SURFEL_BIN_COUNT = 65536u;
const uint SURFEL_BIN_BLOCKS = SURFEL_BIN_COUNT / 64u;

// GIBS pp. 123–126. A 4×4 octahedral map supplies four direction bits.
uint SurfelRayBin(uint spatial, vec3 direction)
{
    vec2 oct = direction.xy / dot(abs(direction), vec3(1));
    if (direction.z < 0.0)
        oct = (1.0 - abs(oct.yx)) * mix(vec2(-1), vec2(1), greaterThanEqual(oct, vec2(0)));
    uvec2 texel = uvec2(clamp(floor((oct + 1.0) * 2.0), vec2(0), vec2(3)));
    return (spatial << 4u) | (texel.y * 4u + texel.x);
}

#endif

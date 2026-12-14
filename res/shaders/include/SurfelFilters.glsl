#ifndef TS_SURFEL_FILTERS_GLSL
#define TS_SURFEL_FILTERS_GLSL

float SurfelVisibility(vec2 moments, float normalizedDistance)
{
    float beyond = max(normalizedDistance - moments.x, 0.0);
    float variance = max(moments.y - moments.x * moments.x, 1e-4);
    float visibility = variance / (variance + beyond * beyond);
    return visibility * visibility * visibility;
}

uint SurfelRayPrefix(uint prefix, uint total, uint budget)
{
    if (total <= budget)
        return prefix;
    return min(budget, uint(float(prefix) * float(budget) / float(total)));
}

#endif

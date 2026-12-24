#ifndef TS_WATER_WAVES_GLSL
#define TS_WATER_WAVES_GLSL
vec3 WaterWaveNormal(vec3 n, vec2 p, float strength, float timeSeconds)
{
    vec2 slope = vec2(0.0);
    slope += vec2(0.043, 0.017) * cos(dot(p, vec2(18, 7)) + timeSeconds * 1.6);
    slope += vec2(-0.023, 0.038) * cos(dot(p, vec2(-15, 25)) - timeSeconds * 2.1);
    slope += vec2(0.012, 0.019) * cos(dot(p, vec2(32, 51)) + timeSeconds * 2.7);
    return normalize(n - strength * vec3(slope.x, 0.0, slope.y));
}

#endif

#ifndef TS_WATER_OPTICS_GLSL
#define TS_WATER_OPTICS_GLSL

// Unpolarized dielectric Fresnel. eta = incident IOR / transmitted IOR.
float WaterFresnel(float cosI, float eta)
{
    float sinT2 = eta * eta * max(0.0, 1.0 - cosI * cosI);
    if (sinT2 >= 1.0) return 1.0;
    float cosT = sqrt(1.0 - sinT2);
    float rs = (eta * cosI - cosT) / (eta * cosI + cosT);
    float rp = (cosI - eta * cosT) / (cosI + eta * cosT);
    return 0.5 * (rs * rs + rp * rp);
}

struct WaterInterface
{
    vec3 reflected;
    vec3 transmitted;
    float fresnel;
};

// Both normals face the incident medium. Fall back to the geometric normal
// if a steep wave would send either ray into the wrong half-space.
WaterInterface EvaluateWaterInterface(vec3 incident, vec3 normal, vec3 geometric, float eta)
{
    vec3 R = reflect(incident, normal);
    vec3 T = refract(incident, normal, eta);
    if (dot(incident, normal) >= 0.0 || dot(R, geometric) <= 0.0 || dot(T, geometric) > 0.0)
    {
        normal = geometric;
        R = reflect(incident, normal);
        T = refract(incident, normal, eta);
    }
    float F = WaterFresnel(clamp(dot(normal, -incident), 0.0, 1.0), eta);
    return WaterInterface(R, T, F);
}

float WaterRadianceWeight(float eta)
{
    return eta * eta;
}

vec3 WaterTransmission(vec3 extinction, float distanceInWater)
{
    return exp(-extinction * distanceInWater);
}

vec3 WaterSource(vec3 color, vec3 scattering, vec3 extinction)
{
    return color * scattering / max(extinction, vec3(1e-5));
}

#endif

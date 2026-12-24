#ifndef TS_PT_WATER_GLSL
#define TS_PT_WATER_GLSL
#include "WaterWaves.glsl"
#include "WaterOptics.glsl"

const uint PT_AIR = 0xffffffffu;

vec3 PT_WaterTransmission(PTMaterial m, float distanceInWater)
{
    return WaterTransmission(m.absorptionIOR.rgb + m.scatteringWave.rgb, distanceInWater);
}

// Same homogeneous source approximation as raster water, integrated per segment.
void PT_ApplyWater(PTMaterial m, float t, inout vec3 throughput, inout vec3 radiance)
{
    vec3 T = PT_WaterTransmission(m, t);
    vec3 extinction = m.absorptionIOR.rgb + m.scatteringWave.rgb;
    vec3 source = WaterSource(m.baseColor.rgb, m.scatteringWave.rgb, extinction);
    radiance += throughput * source * (1.0 - T);
    throughput *= T;
}

bool PT_SampleWater(PTMaterial m, PTSurface s, vec3 V, inout uint rng,
                    out vec3 L, out vec3 weight)
{
    float eta = s.frontFace ? 1.0 / m.absorptionIOR.w : m.absorptionIOR.w;
    // Freeze the raster wave field for progressive accumulation. Orient the
    // same perturbed normal toward the incident side on both crossings.
    float side = s.frontFace ? 1.0 : -1.0;
    vec3 N = side * WaterWaveNormal(side * s.shadingNormal, s.position.xz, m.scatteringWave.w, 0.0);
    WaterInterface surface = EvaluateWaterInterface(-V, N, s.geometricNormal, eta);
    // The selection probability cancels the Fresnel factor in the estimator.
    bool reflection = dot(surface.transmitted, surface.transmitted) < 0.5 || PT_Rand(rng) < surface.fresnel;
    L = normalize(reflection ? surface.reflected : surface.transmitted);
    weight = vec3(reflection ? 1.0 : WaterRadianceWeight(eta));
    return true;
}
#endif

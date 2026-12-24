#ifndef TS_RASTER_WATER_GLSL
#define TS_RASTER_WATER_GLSL
#include "WaterOptics.glsl"
#include "SkyboxSampling.glsl"
#include "PBR.glsl"

layout(std430, binding = 4) readonly buffer ForwardLocalLights
{
    Light sceneLights[];
};

vec3 WaterEnvironment(vec3 direction)
{
    vec3 sky = hasSky != 0 ? SampleSkyboxLinear(u_SceneSky, direction) : waterEnvironment.rgb;
    return sky * waterEnvironment.a;
}

// Opaque color already contains the combined lighting. Estimate the fraction
// transmitted per channel using the incident radiance at the refracted hit.
// Individual shadow visibility and BRDF weights are unavailable here.
vec3 WaterLightTransmission(vec3 position, vec3 normal, float depth, vec3 extinction, float eta)
{
    vec3 incident = vec3(0.0), transmitted = vec3(0.0);
    Surface receiver;
    receiver.P = position;
    for (int i = 0; i < sceneLights.length(); ++i)
    {
        Light light = sceneLights[i];
        // Measure incident radiance before the receiver cosine. Use the
        // emitter center for both rectangular and disk area lights.
        receiver.N = LightType(light) == LIGHT_DIRECTIONAL
            ? -light.directionAmbient.xyz : light.positionType.xyz - position;
        bool disk = LightType(light) == LIGHT_AREA && int(light.params.z + 0.5) == AREA_SHAPE_DISK;
        vec2 center = disk ? vec2(0.0) : vec2(0.5);
        LightSample ls;
        float distanceToLight;
        if (!PBRSampleLight(light, receiver, center, ls, distanceToLight)) continue;

        // A submerged emitter needs only the segment to the light. Apply
        // interface loss once if the segment actually leaves the medium.
        float cosine = dot(normal, ls.L);
        float exitDistance = cosine > 0.0 ? depth / cosine : 1e30;
        vec3 T = WaterTransmission(extinction, min(exitDistance, distanceToLight));
        if (exitDistance < distanceToLight)
            T *= 1.0 - WaterFresnel(min(cosine, 1.0), eta);
        vec3 weight = max(ls.radiance, vec3(0.0));
        incident += weight;
        transmitted += weight * T;
    }
    // No light in this channel, including the empty-scene sentinel.
    const vec3 epsilon = vec3(1e-8);
    return mix(vec3(1.0), transmitted / max(incident, epsilon), greaterThan(incident, epsilon));
}
#endif

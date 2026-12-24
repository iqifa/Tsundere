#ifndef TS_PATH_TRACE_DIRECT_GLSL
#define TS_PATH_TRACE_DIRECT_GLSL
#include "PathTraceBSDF.glsl"
// Straight connections to sampled lights approximate transmission through water.
// Keep the any-hit fast path for scenes without water.
vec3 PT_ShadowTransmission(PTRay shadow, uint medium)
{
    if (u_Params.w == 0.0)
        return PT_Occluded(shadow) ? vec3(0.0) : vec3(1.0);
    vec3 visibility = vec3(1.0);
    float previous = 0.0;
    for (int i = 0; i < 8; ++i)
    {
        PTHit hit;
        bool blocked = PT_IntersectScene(shadow, hit);
        float end = blocked ? hit.t : shadow.tMax;
        if (medium != PT_AIR)
            visibility *= PT_WaterTransmission(u_Materials[medium], end - previous);
        if (!blocked) return visibility;
        uint index = u_BVHInstances[hit.instance].materialIndex;
        PTMaterial boundary = u_Materials[index];
        if (boundary.type != PT_MATERIAL_WATER) return vec3(0.0);
        PTSurface surface = PT_ReconstructSurface(hit, shadow.direction);
        float cosine = clamp(dot(surface.geometricNormal, -shadow.direction), 0.0, 1.0);
        visibility *= 1.0 - WaterFresnel(cosine, 1.0 / boundary.absorptionIOR.w);
        medium = surface.frontFace ? index : PT_AIR;
        previous = hit.t;
        shadow.tMin = hit.t + 1e-4;
        if (shadow.tMin >= shadow.tMax) return visibility;
    }
    return vec3(0.0);
}

vec3 PT_DirectLighting(PTSurface s, PTMaterial m, vec3 V, inout uint rng, bool traceShadows, uint medium) {
    if (m.type == PT_MATERIAL_WATER) return vec3(0.0); // delta interface
    Surface surf = PT_PBRSurface(s,m,V);
    vec3 result = vec3(0);
    for (uint i=0u;i<u_Config.x;++i) {
        Light light = u_Lights[i];
        uint strategies = PBRLightHasSolidAngle(light) ? 2u : 1u;
        for (uint strategy=0u;strategy<strategies;++strategy) {
            vec2 xi = vec2(0.5);
            if (strategies == 2u) xi = vec2(PT_Rand(rng),PT_Rand(rng));
            LightSample lightSample; float distance;
            if (!PBRSampleDirectLight(light,surf,m.roughness,xi,strategy == 1u,lightSample,distance) || dot(lightSample.L,s.geometricNormal) <= 0.0) continue;
            vec3 contribution = PBRShadeLightSample(surf,lightSample,m.roughness);
            if (max(contribution.r,max(contribution.g,contribution.b)) <= 0.0) continue;
            if (traceShadows) {
                PTRay shadow;
                shadow.origin = PT_OffsetOrigin(s.position,s.geometricNormal,lightSample.L);
                shadow.direction = lightSample.L;
                shadow.tMin = 0.0;
                shadow.tMax = distance >= PT_INF ? PT_INF : distance*(1.0-1e-3);
                contribution *= PT_ShadowTransmission(shadow, medium);
            }
            result += contribution;
        }
    }
    return result;
}
#endif

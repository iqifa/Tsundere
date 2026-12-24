#ifndef TS_PATH_TRACE_BSDF_GLSL
#define TS_PATH_TRACE_BSDF_GLSL
#include "PBR.glsl"
#include "PathTraceWater.glsl"

Surface PT_PBRSurface(PTSurface s, PTMaterial m, vec3 V) {
    return MakePBRSurface(s.position,s.shadingNormal,V,m.baseColor.rgb,m.metallic);
}
vec3 PT_EvalBsdfCos(PTMaterial m, vec3 N, vec3 V, vec3 L) {
    return PBRBsdfCos(MakePBRSurface(vec3(0),N,V,m.baseColor.rgb,m.metallic),L,m.roughness);
}
float PT_SpecularProbability(PTMaterial m, Surface s) {
    // Allocate VNDF vs cosine-hemisphere probability by approximate lobe energy:
    // VNDF covers single-scattering specular; cosine covers diffuse + wide-angle multiscatter.
    float nv = max(dot(s.N,s.V),0.0);
    float e = PBRGGXDirectionalAlbedo(nv, m.roughness);
    vec3 F = PBRFresnel(s.specularColor, nv);
    float wSpec = PT_Luminance(F) * e;
    float wCos = PT_Luminance((1.0 - F) * s.diffuseColor)
               + PT_Luminance(s.specularColor) * (1.0 - e);
    float total = wSpec + wCos;
    if (total <= 1e-6) return 0.5;
    return wCos <= 1e-6 ? 1.0 : clamp(wSpec / total, 0.05, 0.95);
}
float PT_BsdfPdf(PTMaterial m, Surface s, vec3 L) {
    float nl = max(dot(s.N,L),0.0);
    if (nl <= 0.0 || dot(s.N,s.V) <= 0.0) return 0.0;
    float specPdf = PBRGGXPdf(s,L,m.roughness);
    return mix(nl/PI,specPdf,PT_SpecularProbability(m,s));
}
// Sample the diffuse/multiscatter + GGX VNDF mixture and divide the COMPLETE BSDF
// by its mixture PDF. Metallic is continuous; dielectrics retain their 4% specular lobe.
// No delta shortcut: raster and PT use the same minimum GGX roughness.
bool PT_SampleStandard(PTMaterial m, PTSurface s, vec3 V, inout uint rng, out vec3 L, out vec3 weight) {
    Surface surf = PT_PBRSurface(s,m,V);
    weight = vec3(0); L = surf.N;
    if (dot(surf.N,surf.V) <= 0.0) return false;
    float choose = PT_Rand(rng), u1 = PT_Rand(rng), u2 = PT_Rand(rng);
    if (choose < PT_SpecularProbability(m,surf)) {
        if (!PBRSampleGGX(surf,m.roughness,vec2(u1,u2),L)) return false;
    } else {
        L = PT_CosineSample(surf.N,u1,u2);
    }
    if (dot(L,s.geometricNormal) <= 0.0) return false;
    float pdf = PT_BsdfPdf(m,surf,L);
    if (pdf <= 0.0) return false;
    weight = PBRBsdfCos(surf,L,m.roughness)/pdf;
    return true;
}

bool PT_SampleBsdf(PTMaterial m, PTSurface s, vec3 V, inout uint rng, out vec3 L, out vec3 weight) {
    if (m.type == PT_MATERIAL_WATER)
        return PT_SampleWater(m, s, V, rng, L, weight);
    return PT_SampleStandard(m, s, V, rng, L, weight);
}
#endif

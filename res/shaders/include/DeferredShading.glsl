#ifndef TS_DEFERRED_SHADING_GLSL
#define TS_DEFERRED_SHADING_GLSL

#include "GBuffer.glsl"
#include "PBR.glsl"

Surface MakeDeferredSurface(vec3 world, GBufferSurface g, vec3 eye, float depth, mat4 invVP)
{
    Surface s = MakePBRSurface(world, g.normal, eye - world, g.baseColor, g.metallic);
    // Perspective inverse VP has homogeneous W independent of screen XY.
    // Differentiate xyz/w with respect to clip Z and project the
    // uncertainty onto N. Allow four D24 steps for raster and FP32 roundoff.
    float clipZ = DeviceDepthToClipZ(depth);
    float w = max(fma(invVP[2].w, clipZ, invVP[3].w), 1e-6);
    vec3 derivative = (invVP[2].xyz - world * invVP[2].w) / w;
#ifdef TS_VULKAN
    const float depthUlp = 1.0 / 16777215.0;
#else
    const float depthUlp = 2.0 / 16777215.0;
#endif
    s.shadowDepthError = abs(dot(s.N, derivative)) * (4.0 * depthUlp);
    return s;
}

// Simple tier: DefaultLit metallic-roughness only, zero shading-model switch.
vec3 EvaluateSimpleLight(Light light, Surface s, float roughness)
{
    return PBREvaluateLight(light, s, roughness);
}

// ClearCoat dual-lobe BRDF * NdotL for a single sampled light direction.
vec3 PBRClearCoatBsdfCos(Surface s, vec3 L, float baseRoughness)
{
    float nv = max(dot(s.N, s.V), 0.0);
    float nl = max(dot(s.N, L), 0.0);
    if (nv <= 0.0 || nl <= 0.0)
        return vec3(0.0);

    vec3 base = PBRBsdfCos(s, L, baseRoughness);

    vec3 H = PBRNormalize(s.V + L, s.N);
    float nh = max(dot(s.N, H), 0.0);
    float vh = max(dot(s.V, H), 0.0);

    const float coatRoughness = 0.08;
    float coatAlpha = PBRAlpha(coatRoughness);
    float coatA2 = coatAlpha * coatAlpha;
    vec3 coatF = PBRFresnel(vec3(0.04), vh);
    vec3 coatSpec = PBRDistribution(nh, coatA2) * PBRMasking(nv, coatA2) * PBRMasking(nl, coatA2) * coatF
                  / max(4.0 * nv, 1e-8);

    return base * (1.0 - coatF) + coatSpec;
}

// Subsurface scattering approximation: standard PBR + wrapped diffuse + back-scatter transmission.
vec3 PBRSubsurfaceContribution(Light light, Surface s, float roughness)
{
    vec3 direct = PBREvaluateLight(light, s, roughness);

    // Compute representative direction & attenuated radiance for wrap/transmission.
    int type = LightType(light);
    vec3 L = vec3(0.0);
    vec3 rad = vec3(0.0);
    if (type == LIGHT_DIRECTIONAL)
    {
        if (dot(light.directionAmbient.xyz, light.directionAmbient.xyz) <= 1e-16)
            return direct;
        L = normalize(-light.directionAmbient.xyz);
        rad = LightRadiance(light);
    }
    else if (type == LIGHT_POINT || type == LIGHT_SPOT)
    {
        vec3 toLight = light.positionType.xyz - s.P;
        float dist = length(toLight);
        if (dist <= 1e-5)
            return direct;
        float atten = DistanceAttenuation(dist, light.params.x, light.params.y);
        if (atten <= 0.0)
            return direct;
        L = toLight / dist;
        rad = LightRadiance(light) * atten;
        if (type == LIGHT_SPOT)
        {
            if (dot(light.directionAmbient.xyz, light.directionAmbient.xyz) <= 1e-16)
                return direct;
            float inner = clamp(light.params.z, 0.0, 89.0);
            float outer = clamp(light.params.w, inner, 89.0);
            float cosInner = cos(radians(inner));
            float cosOuter = cos(radians(outer));
            float theta = dot(-L, normalize(light.directionAmbient.xyz));
            float cone = cosInner - cosOuter > 1e-6 ? smoothstep(cosOuter, cosInner, theta) : step(cosOuter, theta);
            rad *= cone;
        }
    }
    else
    {
        // Area light center approximation for subsurface wrap term.
        vec3 toLight = light.positionType.xyz - s.P;
        float dist = max(length(toLight), 1e-4);
        L = toLight / dist;
        float area = max(light.params.x * max(light.params.y, light.params.x), 1e-4);
        rad = LightRadiance(light) * (area / (dist * dist + area));
    }

    const float wrap = 0.45;
    float ndl = dot(s.N, L);
    float wrapped = max((ndl + wrap) / ((1.0 + wrap) * (1.0 + wrap)), 0.0);
    float extraWrap = max(wrapped - max(ndl, 0.0), 0.0);

    vec3 backDir = normalize(L + s.N * 0.35);
    float backScatter = pow(clamp(dot(s.V, -backDir), 0.0, 1.0), 3.0) * 0.35;

    vec3 sssTint = s.diffuseColor * vec3(1.0, 0.45, 0.30);
    vec3 transmission = sssTint * ((extraWrap + backScatter) / PI) * rad;
#ifdef TS_RAY_SHADOWS
    // The wrap term can be nonzero even when every front-side sample was rejected.
    if (any(greaterThan(transmission, vec3(0))))
    {
        float dist = type == LIGHT_DIRECTIONAL ? 1e30 : length(light.positionType.xyz - s.P);
        if (dist > 1e-5) transmission *= RayVisibility(s, vec4(L, dist));
    }
#endif
    return direct + transmission;
}

vec3 EvaluateClearCoatLight(Light light, Surface s, float roughness)
{
    bool extended = PBRLightHasSolidAngle(light);
    uint count = extended ? PBR_AREA_SAMPLES : 1u;
    RasterLighting result = BeginRasterLighting(s);
    for (uint i = 0u; i < count; ++i)
    {
        LightSample ls;
        float dist;
        if (PBRSampleRasterLight(light, s, roughness, i, false, ls, dist))
            AddRasterSample(result, i, PBRClearCoatBsdfCos(s, ls.L, roughness) * ls.radiance, ls.L, dist);
        if (extended &&
            PBRSampleRasterLight(light, s, roughness, i, true, ls, dist))
            AddRasterSample(result, i, PBRClearCoatBsdfCos(s, ls.L, roughness) * ls.radiance, ls.L, dist);
    }
    return ResolveRasterLighting(result, s, count);
}

// Complex tier / Uber shader: dispatches across all supported shading models.
vec3 EvaluateComplexLight(Light light, GBufferSurface g, Surface s)
{
    switch (g.shadingModel)
    {
    case TS_CLEAR_COAT:
        return EvaluateClearCoatLight(light, s, g.roughness);
    case TS_SUBSURFACE:
        return PBRSubsurfaceContribution(light, s, g.roughness);
    default:
        return PBREvaluateLight(light, s, g.roughness);
    }
}

vec3 PBRFresnelRoughness(vec3 F0, float cosTheta, float roughness)
{
    return F0 + (max(vec3(1.0 - roughness), F0) - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

#if defined(TS_VULKAN) && defined(TS_DEFERRED_SURFEL_GI)
layout(binding = 26) uniform sampler2D u_SurfelIrradiance;
#endif

vec4 DeferredSurfelIrradiance(ivec2 pixel, bool enabled)
{
#if defined(TS_VULKAN) && defined(TS_DEFERRED_SURFEL_GI)
    if (enabled)
        return texelFetch(u_SurfelIrradiance, pixel, 0);
#endif
    return vec4(0);
}

// Multiscatter Split-Sum IBL (Fdez-Aguera 2019): diffuse irradiance + GGX prefiltered specular
// + VNDF BRDF LUT with multiple-scattering energy compensation (reusing LUT .rg with zero extra taps).
// iblParams: x = intensity (>0 enables), y = maxPrefilterLod, z = diffuseWeight, w = specularWeight.
vec3 EvaluateIBL(Surface s, float roughness,
                 samplerCube prefilteredMap, samplerCube irradianceMap, sampler2D brdfLUT,
                 vec4 iblParams, vec3 aoFactor, float combinedAO, vec4 surfel)
{
    float NdotV = max(dot(s.N, s.V), 0.001);
    float r = clamp(roughness, 0.0, 1.0);
    vec3 R = reflect(-s.V, s.N);

    vec3 irradiance = textureLod(irradianceMap, s.N, 0.0).rgb;
    vec3 prefiltered = textureLod(prefilteredMap, R, r * iblParams.y).rgb;
    vec2 brdf = textureLod(brdfLUT, vec2(NdotV, r), 0.0).rg;

    vec3 FssEss = s.specularColor * brdf.x + brdf.y;
    float Ess = brdf.x + brdf.y;
    float Ems = max(1.0 - Ess, 0.0);
    vec3 Favg = s.specularColor + (1.0 - s.specularColor) * (1.0 / 21.0);
    vec3 Fms = FssEss * Favg / max(vec3(1.0) - Favg * Ems, vec3(1e-6));
    vec3 FmsEms = Fms * Ems;

    vec3 kD = s.diffuseColor * max(vec3(1.0) - FssEss - FmsEms, vec3(0.0));
    vec3 diffuse = kD * irradiance * iblParams.z * aoFactor;

    float specAO = clamp(pow(NdotV + combinedAO, exp2(-16.0 * r - 1.0)) - 1.0 + combinedAO, 0.0, 1.0);
    vec3 specular = (prefiltered * FssEss + irradiance * FmsEms) * iblParams.w * specAO;

    if (surfel.a > 0.0)
        return mix(diffuse * iblParams.x, kD * surfel.rgb * aoFactor, surfel.a) + specular * iblParams.x;
    return (diffuse + specular) * iblParams.x;
}

#endif // TS_DEFERRED_SHADING_GLSL

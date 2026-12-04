#ifndef TS_PBR_GLSL
#define TS_PBR_GLSL
#include "Lighting.glsl"

vec3 PBRNormalize(vec3 v, vec3 fallback) {
    float len2 = dot(v,v);
    return len2 > 1e-16 ? v * inversesqrt(len2) : fallback;
}
Surface MakePBRSurface(vec3 P, vec3 N, vec3 V, vec3 baseColor, float metallic) {
    Surface s;
    s.P = P;
    s.N = PBRNormalize(N, vec3(0,0,1));
    s.V = PBRNormalize(V, s.N);
    metallic = clamp(metallic, 0.0, 1.0);
    baseColor = clamp(baseColor, 0.0, 1.0);
    s.diffuseColor = baseColor * (1.0-metallic);
    s.specularColor = mix(vec3(0.04), baseColor, metallic);
    s.shininess = 1.0; // unused by GGX; retained for legacy Surface ABI
    return s;
}
float PBRAlpha(float roughness) {
    float r = clamp(roughness, 0.0, 1.0);
    return max(r*r, 0.0025); // same finite highlight at roughness zero in all paths
}
float PBRDistribution(float nh, float a2) {
    float nh2 = clamp(nh*nh, 0.0, 1.0);
    float d = (1.0-nh2) + nh2*a2;
    return a2 / max(PI*d*d, 1e-20);
}
float PBRMasking(float nx, float a2) {
    return 2.0*nx / max(nx + sqrt(a2 + (1.0-a2)*nx*nx), 1e-8);
}
vec3 PBRFresnel(vec3 f0, float vh) {
    return f0 + (1.0-f0)*pow(1.0-clamp(vh,0.0,1.0),5.0);
}
// BRDF * NdotL, in linear radiometric units. Also used for PT sample weights.
vec3 PBRBsdfCos(Surface s, vec3 L, float roughness) {
    float nv = max(dot(s.N,s.V),0.0), nl = max(dot(s.N,L),0.0);
    if (nv <= 0.0 || nl <= 0.0) return vec3(0);
    vec3 H = PBRNormalize(s.V+L,s.N);
    float nh = max(dot(s.N,H),0.0), vh = max(dot(s.V,H),0.0);
    float alpha = PBRAlpha(roughness), a2 = alpha*alpha;
    vec3 F = PBRFresnel(s.specularColor,vh);
    vec3 diffuse = (1.0-F)*s.diffuseColor*(nl/PI);
    vec3 specular = PBRDistribution(nh,a2)*PBRMasking(nv,a2)*PBRMasking(nl,a2)*F / max(4.0*nv,1e-8);
    return diffuse+specular;
}
float PBRGGXPdf(Surface s, vec3 L, float roughness) {
    if (dot(s.N,L) <= 0.0 || dot(s.N,s.V) <= 0.0) return 0.0;
    vec3 H = PBRNormalize(s.V+L,s.N);
    float nh = max(dot(s.N,H),0.0), vh = max(dot(s.V,H),0.0);
    float a = PBRAlpha(roughness);
    return vh > 0.0 ? PBRDistribution(nh,a*a)*nh/(4.0*vh) : 0.0;
}
bool PBRSampleGGX(Surface s, float roughness, vec2 xi, out vec3 L) {
    float a = PBRAlpha(roughness), a2 = a*a;
    float cosTheta = sqrt((1.0-xi.x)/(1.0+(a2-1.0)*xi.x));
    float sinTheta = sqrt(max(0.0,1.0-cosTheta*cosTheta)), phi = 2.0*PI*xi.y;
    vec3 t,b; BuildLightBasis(s.N,t,b);
    vec3 H = normalize(t*(sinTheta*cos(phi))+b*(sinTheta*sin(phi))+s.N*cosTheta);
    L = reflect(-s.V,H);
    return dot(s.V,H) > 0.0 && dot(s.N,L) > 0.0 && dot(s.N,s.V) > 0.0;
}

// One sample of an actual emitter. Area lights use uniform area sampling;
// radiance includes cos(emitter)*area/distance^2 (inverse sampling PDF).
// Punctual lights use the same radius/falloff/spot convention in every path.
bool PBRSampleLight(Light light, Surface s, vec2 xi, out LightSample lightSample, out float distance) {
    distance = 1e30;
    if (light.colorIntensity.a <= 0.0) return false;
    int type = LightType(light);
    if (type == LIGHT_DIRECTIONAL) return SampleDirectional(light,s,lightSample);
    if (type == LIGHT_POINT || type == LIGHT_SPOT) {
        distance = length(light.positionType.xyz-s.P);
        return type == LIGHT_POINT ? SamplePoint(light,s,lightSample) : SampleSpot(light,s,lightSample);
    }
    if (type != LIGHT_AREA || dot(light.directionAmbient.xyz,light.directionAmbient.xyz) <= 1e-16 || light.params.x <= 0.0)
        return false;
    bool disk = int(light.params.z+0.5) == AREA_SHAPE_DISK;
    if (!disk && light.params.y <= 0.0) return false;
    vec3 normal = normalize(light.directionAmbient.xyz), R,U;
    BuildLightBasis(normal,R,U);
    vec3 point = light.positionType.xyz;
    float area;
    if (disk) {
        float radius = light.params.x*0.5;
        float r = radius*sqrt(xi.x), phi = 2.0*PI*xi.y;
        point += R*(r*cos(phi)) + U*(r*sin(phi));
        area = PI*radius*radius;
    } else {
        point += R*((xi.x-0.5)*light.params.x) + U*((xi.y-0.5)*light.params.y);
        area = light.params.x*light.params.y;
    }
    vec3 delta = point-s.P;
    distance = length(delta);
    if (distance <= 1e-5) return false;
    lightSample.L = delta/distance;
    float cosine = max(dot(normal,-lightSample.L),0.0);
    if (cosine <= 0.0) return false;
    lightSample.specL = lightSample.L;
    lightSample.diffuseTerm = max(dot(s.N,lightSample.L),0.0);
    lightSample.specularTerm = 1.0;
    lightSample.radiance = LightRadiance(light)*(cosine*area/(distance*distance));
    return lightSample.diffuseTerm > 0.0;
}
vec3 PBRShadeLightSample(Surface s, LightSample lightSample, float roughness) {
    return PBRBsdfCos(s,lightSample.L,roughness)*lightSample.radiance;
}

float PBRLightSourceRadius(Light light) {
    int type = LightType(light);
    if (type == LIGHT_DIRECTIONAL) return max(light.params.x, 0.0);
    if (type == LIGHT_POINT || type == LIGHT_SPOT) return max(light.directionAmbient.w, 0.0);
    return 0.0;
}
bool PBRLightHasSolidAngle(Light light) {
    int type = LightType(light);
    if (type == LIGHT_AREA) return true;
    return PBRLightSourceRadius(light) > 0.0;
}
vec3 PBRSampleCone(vec3 axis, float oneMinusCosMax, vec2 xi) {
    float oneMinusCos = xi.x * oneMinusCosMax;
    float cosTheta = 1.0 - oneMinusCos;
    float sinTheta = sqrt(max(0.0, oneMinusCos * (2.0 - oneMinusCos)));
    float phi = 2.0 * PI * xi.y;
    vec3 t, b;
    BuildLightBasis(axis, t, b);
    return normalize(t * (sinTheta * cos(phi)) + b * (sinTheta * sin(phi)) + axis * cosTheta);
}

// Extended lights combine emitter solid-angle / area sampling and GGX sampling
// with the balance heuristic (one sample of each). Narrow highlights therefore
// converge without requiring the raster quadrature to land on the specular peak.
bool PBRSampleDirectLight(Light light, Surface s, float roughness, vec2 xi, bool specularStrategy,
                         out LightSample lightSample, out float distance) {
    int type = LightType(light);
    if (type == LIGHT_DIRECTIONAL) {
        float deg = clamp(PBRLightSourceRadius(light), 0.0, 45.0);
        if (deg <= 0.0) return specularStrategy ? false : PBRSampleLight(light, s, xi, lightSample, distance);
        if (light.colorIntensity.a <= 0.0 || dot(light.directionAmbient.xyz, light.directionAmbient.xyz) <= 1e-16)
            return false;
        vec3 axis = normalize(-light.directionAmbient.xyz);
        float halfRad = radians(deg);
        float sinHalf = sin(0.5 * halfRad);
        float oneMinusCosMax = 2.0 * sinHalf * sinHalf;
        float solidAngle = 2.0 * PI * oneMinusCosMax;
        if (solidAngle <= 1e-20)
            return specularStrategy ? false : PBRSampleLight(light, s, xi, lightSample, distance);
        distance = 1e30;
        if (specularStrategy) {
            if (!PBRSampleGGX(s, roughness, xi, lightSample.L)) return false;
            vec3 diff = lightSample.L - axis;
            if (dot(diff, diff) > 2.0 * oneMinusCosMax) return false;
        } else {
            lightSample.L = PBRSampleCone(axis, oneMinusCosMax, xi);
        }
        lightSample.diffuseTerm = max(dot(s.N, lightSample.L), 0.0);
        if (lightSample.diffuseTerm <= 0.0) return false;
        lightSample.specL = lightSample.L;
        lightSample.specularTerm = 1.0;
        float specPdf = PBRGGXPdf(s, lightSample.L, roughness);
        // Le = LightRadiance / solidAngle; Le / (1/solidAngle + specPdf) = LightRadiance / (1 + solidAngle * specPdf).
        lightSample.radiance = LightRadiance(light) / max(1.0 + solidAngle * specPdf, 1e-20);
        return true;
    }
    if (type == LIGHT_POINT || type == LIGHT_SPOT) {
        float sourceRadius = PBRLightSourceRadius(light);
        if (sourceRadius <= 0.0) return specularStrategy ? false : PBRSampleLight(light, s, xi, lightSample, distance);
        if (light.colorIntensity.a <= 0.0) return false;
        vec3 toCenter = light.positionType.xyz - s.P;
        float dist2 = dot(toCenter, toCenter);
        float centerDist = sqrt(dist2);
        if (centerDist <= 1e-5) return false;
        float atten = DistanceAttenuation(centerDist, light.params.x, light.params.y);
        if (atten <= 0.0) return false;
        vec3 spotDir = vec3(0.0);
        float cosInner = 0.0, cosOuter = 0.0;
        if (type == LIGHT_SPOT) {
            if (dot(light.directionAmbient.xyz, light.directionAmbient.xyz) <= 1e-16) return false;
            spotDir = normalize(light.directionAmbient.xyz);
            float inner = clamp(light.params.z, 0.0, 89.0);
            float outer = clamp(light.params.w, inner, 89.0);
            cosInner = cos(radians(inner));
            cosOuter = cos(radians(outer));
        }
        vec3 axis = toCenter / centerDist;
        float rEff = min(sourceRadius, centerDist * 0.999);
        float r2 = rEff * rEff;
        float sin2Max = min(r2 / dist2, 0.999999);
        float cosMax = sqrt(max(0.0, 1.0 - sin2Max));
        float oneMinusCosMax = sin2Max / (1.0 + cosMax);
        float solidAngle = 2.0 * PI * oneMinusCosMax;
        if (solidAngle <= 1e-20)
            return specularStrategy ? false : PBRSampleLight(light, s, xi, lightSample, distance);
        if (specularStrategy) {
            if (!PBRSampleGGX(s, roughness, xi, lightSample.L)) return false;
            vec3 diff = lightSample.L - axis;
            if (dot(diff, diff) > 2.0 * oneMinusCosMax) return false;
        } else {
            lightSample.L = PBRSampleCone(axis, oneMinusCosMax, xi);
        }
        lightSample.diffuseTerm = max(dot(s.N, lightSample.L), 0.0);
        if (lightSample.diffuseTerm <= 0.0) return false;
        float coneFactor = 1.0;
        if (type == LIGHT_SPOT) {
            float theta = dot(-lightSample.L, spotDir);
            coneFactor = cosInner - cosOuter > 1e-6 ? smoothstep(cosOuter, cosInner, theta) : step(cosOuter, theta);
            if (coneFactor <= 0.0) return false;
        }
        float b = dot(toCenter, lightSample.L);
        float disc = max(0.0, b * b - (dist2 - r2));
        distance = max(b - sqrt(disc), 1e-5);
        lightSample.specL = lightSample.L;
        lightSample.specularTerm = 1.0;
        float specPdf = PBRGGXPdf(s, lightSample.L, roughness);
        lightSample.radiance = LightRadiance(light) * (atten * coneFactor) / max(1.0 + solidAngle * specPdf, 1e-20);
        return true;
    }
    if (type != LIGHT_AREA) return specularStrategy ? false : PBRSampleLight(light,s,xi,lightSample,distance);
    bool disk = int(light.params.z+0.5) == AREA_SHAPE_DISK;
    if (light.colorIntensity.a <= 0.0 || light.params.x <= 0.0 || (!disk && light.params.y <= 0.0) ||
        dot(light.directionAmbient.xyz,light.directionAmbient.xyz) <= 1e-16) return false;
    vec3 normal = normalize(light.directionAmbient.xyz);
    float area = disk ? PI*light.params.x*light.params.x*0.25 : light.params.x*light.params.y;
    if (specularStrategy) {
        if (!PBRSampleGGX(s,roughness,xi,lightSample.L)) return false;
        float cosine = dot(normal,-lightSample.L);
        if (cosine <= 1e-8) return false;
        distance = dot(light.positionType.xyz-s.P,normal)/dot(lightSample.L,normal);
        if (distance <= 1e-5) return false;
        vec3 R,U; BuildLightBasis(normal,R,U);
        vec3 delta = s.P+distance*lightSample.L-light.positionType.xyz;
        vec2 uv = vec2(dot(delta,R),dot(delta,U));
        if (disk ? dot(uv,uv) > light.params.x*light.params.x*0.25 :
            any(greaterThan(abs(uv),light.params.xy*0.5))) return false;
        lightSample.specL = lightSample.L;
        lightSample.diffuseTerm = max(dot(s.N,lightSample.L),0.0);
        lightSample.specularTerm = 1.0;
    } else if (!PBRSampleLight(light,s,xi,lightSample,distance)) return false;
    float lightPdf = distance*distance / max(dot(normal,-lightSample.L)*area,1e-20);
    float specPdf = PBRGGXPdf(s,lightSample.L,roughness);
    // For either strategy: Li / pdf * pdf/(lightPdf+specPdf).
    lightSample.radiance = LightRadiance(light)/max(lightPdf+specPdf,1e-20);
    return true;
}

// Deterministic Hammersley quadrature for rasterization. PT uses the same
// integrand with random samples; no representative-point or extra /PI factor.
const uint PBR_AREA_SAMPLES = 64u;
vec2 PBRAreaSample(uint index) {
    return vec2((float(index)+0.5)/float(PBR_AREA_SAMPLES),
                float(bitfieldReverse(index))*2.3283064365386963e-10);
}
vec3 PBREvaluateLight(Light light, Surface s, float roughness) {
    bool extended = PBRLightHasSolidAngle(light);
    uint count = extended ? PBR_AREA_SAMPLES : 1u;
    vec3 result = vec3(0);
    for (uint i=0u;i<count;++i) {
        LightSample lightSample; float distance;
        if (PBRSampleDirectLight(light,s,roughness,PBRAreaSample(i),false,lightSample,distance))
            result += PBRShadeLightSample(s,lightSample,roughness);
        if (extended && PBRSampleDirectLight(light,s,roughness,PBRAreaSample(i),true,lightSample,distance))
            result += PBRShadeLightSample(s,lightSample,roughness);
    }
    return result/float(count);
}
#endif

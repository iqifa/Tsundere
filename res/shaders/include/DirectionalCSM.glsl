#ifndef TS_DIRECTIONAL_CSM_GLSL
#define TS_DIRECTIONAL_CSM_GLSL

#ifdef TS_CSM_FORWARD
layout(std140, binding = 0) uniform PerPass_DirectionalCSM
#else
layout(std140, binding = 6) uniform PerPass_DirectionalCSM
#endif
{
    mat4 u_CascadeVP[4];
    vec4 u_CascadeAtlas[4];
    vec4 u_CascadeFar;
    vec4 u_CascadeBlendStart;
    vec4 u_ViewDepthRow;
};
float SampleDirectionalCascade(int cascade, vec3 position, vec3 normal, vec3 lightDirection, float depthError)
{
    mat4 vp = u_CascadeVP[cascade];
    vec4 tile = u_CascadeAtlas[cascade];
    ivec2 size = textureSize(u_ShadowMap, 0);
    ivec2 origin = ivec2(round(tile.zw * vec2(size)));
    ivec2 extent = ivec2(round(tile.xy * vec2(size)));
    if (extent.x <= 0 || extent.y <= 0)
        return 1.0;

    float nLen2 = dot(normal, normal);
    float lLen2 = dot(lightDirection, lightDirection);
    vec3 N = nLen2 > 1e-12 ? normal * inversesqrt(nLen2) : vec3(0.0);
    vec3 L = lLen2 > 1e-12 ? lightDirection * inversesqrt(lLen2) : vec3(0.0);
    float ndl = clamp(dot(N, L), 0.0, 1.0);

    // Derive this cascade's world-space texel size and depth span from the orthographic VP rows.
    vec3 rowX = vec3(vp[0][0], vp[1][0], vp[2][0]);
    vec3 rowY = vec3(vp[0][1], vp[1][1], vp[2][1]);
    float scaleX = length(rowX);
    float scaleY = length(rowY);
    float invDepthRange = length(vec3(vp[0][2], vp[1][2], vp[2][2]));
    float texelWorld = max(
        2.0 / max(scaleX * float(extent.x), 1e-6),
        2.0 / max(scaleY * float(extent.y), 1e-6));

    // Project the receiver plane to each tap's texel center. Light-space depth
    // increases along -L, so moving across the plane adds dot(N, deltaXY)/N.L.
    vec2 slope = vec2(dot(N, rowX), dot(N, rowY)) /
        max(vec2(scaleX * scaleX, scaleY * scaleY), vec2(1e-12));
    slope *= (2.0 * invDepthRange / max(ndl, 0.05)) / vec2(extent);
    vec3 biasedPosition = position + N * depthError;
    vec3 ndc = (vp * vec4(biasedPosition, 1.0)).xyz; // orthographic W = 1
    if (any(greaterThan(abs(ndc.xy), vec2(1.0))) || ndc.z <= 0.0 || ndc.z >= 1.0)
        return 1.0;

    vec2 coord = vec2(origin) + (ndc.xy * 0.5 + 0.5) * vec2(extent);
    ivec2 center = ivec2(floor(coord));
    float bias = max(4e-6, 0.25 * texelWorld * invDepthRange);
    float visibility = 0.0;
    float totalWeight = 0.0;
    for (int y = -1; y <= 1; ++y)
    for (int x = -1; x <= 1; ++x)
    {
        ivec2 tap = center + ivec2(x, y);
        ivec2 pixel = clamp(tap, origin, origin + extent - 1);
        vec2 tent = max(vec2(0.0), 1.5 - abs(vec2(tap) + 0.5 - coord));
        float weight = tent.x * tent.y;
        float receiver = ndc.z + dot(slope, vec2(pixel) + 0.5 - coord);
        visibility += weight * step(min(receiver, 1.0) - bias, texelFetch(u_ShadowMap, pixel, 0).r);
        totalWeight += weight;
    }
    return visibility / totalWeight;
}

float DirectionalVisibility(vec3 position, vec3 normal, vec3 lightDirection, float depthError)
{
    float depth = dot(u_ViewDepthRow, vec4(position, 1.0));
    if (depth <= 0.0 || depth >= u_CascadeFar.w)
        return 1.0;
    int cascade = depth > u_CascadeFar.z ? 3 : depth > u_CascadeFar.y ? 2 : depth > u_CascadeFar.x ? 1 : 0;
    float visibility = SampleDirectionalCascade(cascade, position, normal, lightDirection, depthError);
    if (depth <= u_CascadeBlendStart[cascade])
        return visibility;
    float next = 1.0;
    if (cascade < 3)
        next = SampleDirectionalCascade(cascade + 1, position, normal, lightDirection, depthError);
    float fade = smoothstep(u_CascadeBlendStart[cascade], u_CascadeFar[cascade], depth);
    return mix(visibility, next, fade);
}

float DirectionalVisibility(vec3 position, vec3 normal, vec3 lightDirection)
{
    return DirectionalVisibility(position, normal, lightDirection, 0.0);
}

#ifdef TS_LIGHTING_GLSL
float DirectLightVisibility(Light light, Surface surface)
{
    return LightType(light) == LIGHT_DIRECTIONAL && light.params.w > 0.5
        ? DirectionalVisibility(surface.P, surface.N, -light.directionAmbient.xyz, surface.shadowDepthError) : 1.0;
}
#endif
#endif

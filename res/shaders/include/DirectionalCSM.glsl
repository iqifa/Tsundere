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
float SampleDirectionalCascade(int cascade, vec3 position, vec3 normal, vec3 lightDirection)
{
    vec3 ndc = (u_CascadeVP[cascade] * vec4(position, 1.0)).xyz; // orthographic W = 1
    if (any(greaterThan(abs(ndc.xy), vec2(1.0))) || ndc.z <= 0.0 || ndc.z >= 1.0)
        return 1.0;

    vec4 tile = u_CascadeAtlas[cascade];
    ivec2 size = textureSize(u_ShadowMap, 0);
    ivec2 origin = ivec2(round(tile.zw * vec2(size)));
    ivec2 extent = ivec2(round(tile.xy * vec2(size)));
    ivec2 center = origin + ivec2((ndc.xy * 0.5 + 0.5) * vec2(extent));
    float bias = 0.00012 + 0.0008 * (1.0 - clamp(dot(normal, lightDirection), 0.0, 1.0));
    float visibility = 0.0;
    for (int y = -1; y <= 1; ++y)
    for (int x = -1; x <= 1; ++x)
    {
        ivec2 pixel = clamp(center + ivec2(x,y), origin, origin + extent - 1);
        visibility += step(ndc.z - bias, texelFetch(u_ShadowMap, pixel, 0).r);
    }
    return visibility / 9.0;
}

float DirectionalVisibility(vec3 position, vec3 normal, vec3 lightDirection)
{
    float depth = dot(u_ViewDepthRow, vec4(position, 1.0));
    if (depth <= 0.0 || depth >= u_CascadeFar.w)
        return 1.0;
    int cascade = depth > u_CascadeFar.z ? 3 : depth > u_CascadeFar.y ? 2 : depth > u_CascadeFar.x ? 1 : 0;
    float visibility = SampleDirectionalCascade(cascade, position, normal, lightDirection);
    if (depth <= u_CascadeBlendStart[cascade])
        return visibility;
    float next = 1.0;
    if (cascade < 3)
        next = SampleDirectionalCascade(cascade + 1, position, normal, lightDirection);
    float fade = smoothstep(u_CascadeBlendStart[cascade], u_CascadeFar[cascade], depth);
    return mix(visibility, next, fade);
}

#ifdef TS_LIGHTING_GLSL
float DirectLightVisibility(Light light, Surface surface)
{
    return LightType(light) == LIGHT_DIRECTIONAL && light.params.w > 0.5
        ? DirectionalVisibility(surface.P, surface.N, -light.directionAmbient.xyz) : 1.0;
}
#endif
#endif

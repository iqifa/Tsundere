#ifndef TS_LOCAL_SHADOW_GLSL
#define TS_LOCAL_SHADOW_GLSL

layout(std140, binding = 7) uniform PerPass_LocalShadows
{
    mat4  u_LocalShadowVP[16];
    vec4  u_LocalShadowAtlas[16];
    ivec4 u_LocalShadowCount;    // x = active slot count (0 disables)
    ivec4 u_LightShadowSlot[32]; // packed 128 lightIndex -> starting slot (-1 if unshadowed)
};

int LocalLightShadowSlot(int lightIndex)
{
    if (u_LocalShadowCount.x <= 0 || lightIndex < 0 || lightIndex >= 128)
        return -1;
    return u_LightShadowSlot[lightIndex >> 2][lightIndex & 3];
}

int PointShadowFace(vec3 lightToPos)
{
    vec3 a = abs(lightToPos);
    if (a.x >= a.y && a.x >= a.z)
        return lightToPos.x >= 0.0 ? 0 : 1;
    if (a.y >= a.x && a.y >= a.z)
        return lightToPos.y >= 0.0 ? 2 : 3;
    return lightToPos.z >= 0.0 ? 4 : 5;
}

float SampleLocalShadowSlot(int slot, vec3 position, vec3 normal, vec3 toLight, float depthError)
{
    if (slot < 0 || slot >= u_LocalShadowCount.x || slot >= 16)
        return 1.0;

    mat4 vp = u_LocalShadowVP[slot];
    vec4 clip0 = vp * vec4(position, 1.0);
    if (clip0.w <= 0.0)
        return 1.0;

    vec4 tile = u_LocalShadowAtlas[slot];
    ivec2 size = textureSize(u_LocalShadowMap, 0);
    ivec2 origin = ivec2(round(tile.zw * vec2(size)));
    ivec2 extent = ivec2(round(tile.xy * vec2(size)));
    if (extent.x <= 0 || extent.y <= 0)
        return 1.0;

    float nLen2 = dot(normal, normal);
    float lLen2 = dot(toLight, toLight);
    vec3 N = nLen2 > 1e-12 ? normal * inversesqrt(nLen2) : vec3(0.0);
    vec3 L = lLen2 > 1e-12 ? toLight * inversesqrt(lLen2) : vec3(0.0);
    float ndl = clamp(dot(N, L), 0.0, 1.0);
    float sinTheta = sqrt(max(0.0, 1.0 - ndl * ndl));

    // Derive world-space texel size at this receiver's perspective depth clip0.w.
    float scaleX = length(vec3(vp[0][0], vp[1][0], vp[2][0]));
    float scaleY = length(vec3(vp[0][1], vp[1][1], vp[2][1]));
    float texelWorld = max(
        (2.0 * clip0.w) / max(scaleX * float(extent.x), 1e-6),
        (2.0 * clip0.w) / max(scaleY * float(extent.y), 1e-6));

    // World-space normal offset + small along-light offset match perspective depth nonlinearity.
    vec3 biasedPosition = position + N * (texelWorld * 2.25 * sinTheta + depthError) + L * (texelWorld * 0.35);
    vec4 clip = vp * vec4(biasedPosition, 1.0);
    if (clip.w <= 0.0)
        return 1.0;
    vec3 ndc = clip.xyz / clip.w;
    if (any(greaterThan(abs(ndc.xy), vec2(1.0))) || ndc.z <= 0.0 || ndc.z >= 1.0)
        return 1.0;

    ivec2 center = origin + ivec2((ndc.xy * 0.5 + 0.5) * vec2(extent));
    const float bias = 0.00005;
    float visibility = 0.0;
    for (int y = -1; y <= 1; ++y)
    for (int x = -1; x <= 1; ++x)
    {
        ivec2 pixel = clamp(center + ivec2(x, y), origin, origin + extent - 1);
        visibility += step(ndc.z - bias, texelFetch(u_LocalShadowMap, pixel, 0).r);
    }
    return visibility / 9.0;
}

float SamplePointShadow(int baseSlot, vec3 lightPos, vec3 position, vec3 normal, float depthError)
{
    if (baseSlot < 0 || baseSlot + 6 > u_LocalShadowCount.x || baseSlot + 6 > 16)
        return 1.0;

    vec3 lightToPos = position - lightPos;
    float dist2 = dot(lightToPos, lightToPos);
    if (dist2 <= 1e-10)
        return 1.0;

    int face = PointShadowFace(lightToPos);
    int slot = baseSlot + face;
    mat4 vp = u_LocalShadowVP[slot];
    vec4 clip0 = vp * vec4(position, 1.0);
    if (clip0.w <= 0.0)
        return 1.0;

    vec4 tile = u_LocalShadowAtlas[slot];
    ivec2 size = textureSize(u_LocalShadowMap, 0);
    ivec2 extent = ivec2(round(tile.xy * vec2(size)));
    if (extent.x <= 0 || extent.y <= 0)
        return 1.0;

    float nLen2 = dot(normal, normal);
    vec3 N = nLen2 > 1e-12 ? normal * inversesqrt(nLen2) : vec3(0.0);
    vec3 L = -lightToPos * inversesqrt(dist2);
    float ndl = clamp(dot(N, L), 0.0, 1.0);
    float sinTheta = sqrt(max(0.0, 1.0 - ndl * ndl));

    float scaleX = length(vec3(vp[0][0], vp[1][0], vp[2][0]));
    float scaleY = length(vec3(vp[0][1], vp[1][1], vp[2][1]));
    float texelWorld = max(
        (2.0 * clip0.w) / max(scaleX * float(extent.x), 1e-6),
        (2.0 * clip0.w) / max(scaleY * float(extent.y), 1e-6));

    vec3 biasedPosition = position + N * (texelWorld * 2.25 * sinTheta + depthError) + L * (texelWorld * 0.35);
    int biasedFace = PointShadowFace(biasedPosition - lightPos);
    int biasedSlot = baseSlot + biasedFace;
    mat4 biasedVP = u_LocalShadowVP[biasedSlot];
    vec4 clip = biasedVP * vec4(biasedPosition, 1.0);
    if (clip.w <= 0.0)
        return 1.0;
    vec3 ndc = clip.xyz / clip.w;
    if (any(greaterThan(abs(ndc.xy), vec2(1.0))) || ndc.z <= 0.0 || ndc.z >= 1.0)
        return 1.0;

    vec4 biasedTile = u_LocalShadowAtlas[biasedSlot];
    ivec2 origin = ivec2(round(biasedTile.zw * vec2(size)));
    ivec2 biasedExtent = ivec2(round(biasedTile.xy * vec2(size)));
    if (biasedExtent.x <= 0 || biasedExtent.y <= 0)
        return 1.0;

    ivec2 center = origin + ivec2((ndc.xy * 0.5 + 0.5) * vec2(biasedExtent));
    const float bias = 0.00005;
    float visibility = 0.0;
    for (int y = -1; y <= 1; ++y)
    for (int x = -1; x <= 1; ++x)
    {
        ivec2 pixel = clamp(center + ivec2(x, y), origin, origin + biasedExtent - 1);
        visibility += step(ndc.z - bias, texelFetch(u_LocalShadowMap, pixel, 0).r);
    }
    return visibility / 9.0;
}

#ifdef TS_LIGHTING_GLSL
float LocalLightVisibility(int lightIndex, Light light, Surface surface)
{
    int baseSlot = LocalLightShadowSlot(lightIndex);
    if (baseSlot < 0)
        return 1.0;
    int type = LightType(light);
    if (type == LIGHT_SPOT)
        return SampleLocalShadowSlot(baseSlot, surface.P, surface.N, light.positionType.xyz - surface.P,
                                     surface.shadowDepthError);
    if (type == LIGHT_POINT || type == LIGHT_AREA)
        return SamplePointShadow(baseSlot, light.positionType.xyz, surface.P, surface.N, surface.shadowDepthError);
    return 1.0;
}

// In ray mode, visibility is evaluated inside the BRDF integral, after
// choosing actual emitter samples. Raw previews keep a stable seed.
float RasterShadowVisibility(int index, Light light, inout Surface s, ivec2 pixel)
{
#ifdef TS_RAY_SHADOWS
#ifdef TS_DENOISE_SHADOWS
    s.shadowSeed = ShadowSeed(pixel, uint(index));
#else
    s.shadowSeed = uint(pixel.x) * 1973u ^ uint(pixel.y) * 9277u ^ uint(index) * 26699u;
#endif
    return 1.0;
#else
    float visibility = LocalLightVisibility(index, light, s);
#ifdef TS_DIRECTIONAL_CSM_GLSL
    visibility *= DirectLightVisibility(light, s);
#endif
    return visibility;
#endif
}
#endif
#endif

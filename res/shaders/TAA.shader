#shader vertex
#version 420 core

layout(location = 0) in vec2 a_Position;
layout(location = 1) in vec2 a_TexCoord;

layout(location = 0) out vec2 v_TexCoord;

void main()
{
    v_TexCoord = a_TexCoord;
    gl_Position = vec4(a_Position, 0.0, 1.0);
}

#shader fragment
#version 420 core

layout(location = 0) in vec2 v_TexCoord;
layout(location = 0) out vec4 o_Color;

// --- bindings (descriptor set 0) ---
// Textures: bindings 10..13
// PerPass UBO: binding 0

layout(binding = 10) uniform sampler2D u_CurrentColor;
layout(binding = 11) uniform sampler2D u_HistoryColor;
layout(binding = 12) uniform sampler2D u_VelocityTex;
layout(binding = 13) uniform sampler2D u_DepthTex;

layout(std140, binding = 0) uniform PerPass_TAA {
    mat4 u_InverseViewProj;
    mat4 u_PrevViewProj;
    vec2 u_CurrentJitter;
    int  u_HistoryValid;
    int  _pad0;
};

ivec2 GetClosestSurfacePixel(ivec2 pixel, ivec2 size, out float closestDepth)
{
    closestDepth = texelFetch(u_DepthTex, pixel, 0).r;
    ivec2 closestPixel = pixel;
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            if (x == 0 && y == 0)
                continue;
            ivec2 neighbor = clamp(pixel + ivec2(x, y), ivec2(0), size - 1);
            float depth = texelFetch(u_DepthTex, neighbor, 0).r;
            if (depth < closestDepth)
            {
                closestDepth = depth;
                closestPixel = neighbor;
            }
        }
    }
    return closestPixel;
}

vec3 RGBToYCoCg(vec3 rgb)
{
    float Y  =  0.25 * rgb.r + 0.5 * rgb.g + 0.25 * rgb.b;
    float Co =  0.5  * rgb.r               - 0.5  * rgb.b;
    float Cg = -0.25 * rgb.r + 0.5 * rgb.g - 0.25 * rgb.b;
    return vec3(Y, Co, Cg);
}

vec3 YCoCgToRGB(vec3 ycocg)
{
    float tmp = ycocg.x - ycocg.z;
    float r = tmp + ycocg.y;
    float g = ycocg.x + ycocg.z;
    float b = tmp - ycocg.y;
    return max(vec3(r, g, b), vec3(0.0));
}

// Karis reversible tonemap to prevent high-contrast HDR edges from shimmering.
vec3 TonemapHDR(vec3 c)
{
    float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
    return c / (1.0 + max(luma, 0.0));
}

vec3 UntonemapHDR(vec3 c)
{
    float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
    return c / max(1.0 - luma, 1e-4);
}

vec3 ClipAABB3(vec3 aabbMin, vec3 aabbMax, vec3 history)
{
    vec3 center  = 0.5 * (aabbMax + aabbMin);
    vec3 extents = 0.5 * (aabbMax - aabbMin) + vec3(1e-5);

    vec3 rayDir  = history - center;
    vec3 absUnit = abs(rayDir / extents);
    float maxUnit = max(absUnit.x, max(absUnit.y, absUnit.z));

    if (maxUnit > 1.0)
        return center + rayDir / maxUnit;
    return history;
}

// 5-tap Catmull-Rom history filter: exact at texel centers (zero blur when static),
// sharper than bilinear when moving.
vec4 SampleHistoryCatmullRom(sampler2D tex, vec2 uv, vec2 texSize)
{
    vec2 samplePos = uv * texSize;
    vec2 texPos1 = floor(samplePos - 0.5) + 0.5;
    vec2 f = samplePos - texPos1;

    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);

    vec2 w12 = w1 + w2;
    vec2 offset12 = w2 / max(w12, vec2(1e-5));

    vec2 invSize = 1.0 / texSize;
    vec2 texPos0  = clamp((texPos1 - 1.0) * invSize, vec2(0.0), vec2(1.0));
    vec2 texPos3  = clamp((texPos1 + 2.0) * invSize, vec2(0.0), vec2(1.0));
    vec2 texPos12 = clamp((texPos1 + offset12) * invSize, vec2(0.0), vec2(1.0));

    vec4 result = vec4(0.0);
    result += texture(tex, vec2(texPos12.x, texPos0.y))  * (w12.x * w0.y);
    result += texture(tex, vec2(texPos0.x,  texPos12.y)) * (w0.x  * w12.y);
    result += texture(tex, vec2(texPos12.x, texPos12.y)) * (w12.x * w12.y);
    result += texture(tex, vec2(texPos3.x,  texPos12.y)) * (w3.x  * w12.y);
    result += texture(tex, vec2(texPos12.x, texPos3.y))  * (w12.x * w3.y);

    float weightSum = (w12.x * w0.y) + (w0.x * w12.y) + (w12.x * w12.y) + (w3.x * w12.y) + (w12.x * w3.y);
    return max(result / max(weightSum, 1e-5), vec4(0.0));
}

void main()
{
    ivec2 size = textureSize(u_DepthTex, 0);
    // Keep ordinary subpixel jitter on the output grid. If the input shifts
    // by a whole texel, move color, depth and velocity together so post-TAA
    // transparency tests the same silhouette as the resolved color.
    ivec2 offset = ivec2(floor(u_CurrentJitter * vec2(size) + 0.5));
    ivec2 pixel = clamp(ivec2(gl_FragCoord.xy) + offset, ivec2(0), size - 1);
    gl_FragDepth = texelFetch(u_DepthTex, pixel, 0).r;

    float closestDepth;
    ivec2 closestPixel = GetClosestSurfacePixel(pixel, size, closestDepth);
    vec4 currentColor = texelFetch(u_CurrentColor, pixel, 0);

    // Water contributes coverage without writing opaque depth. Resolve it
    // even over an empty background, leaving uncovered sky for SkyboxPass.
    if (u_HistoryValid == 0 || (closestDepth >= 1.0 && currentColor.a <= 0.0))
    {
        o_Color = currentColor;
        return;
    }

    // Use the exact unjittered motion vector written by Geometry/GBuffer pass.
    // Avoid depth-reprojection fallback when velocity is zero, which introduces
    // subpixel jitter mismatch on static silhouettes.
    vec2 velocity = closestDepth < 1.0 ? texelFetch(u_VelocityTex, closestPixel, 0).rg : vec2(0.0);
    vec2 historyUV = v_TexCoord - velocity;

    if (historyUV.x < 0.0 || historyUV.x > 1.0 || historyUV.y < 0.0 || historyUV.y > 1.0)
    {
        o_Color = currentColor;
        return;
    }

    vec4 historyRaw = SampleHistoryCatmullRom(u_HistoryColor, historyUV, vec2(size));

    // 3x3 neighborhood variance clipping in tonemapped YCoCg space.
    vec3 m1 = vec3(0.0);
    vec3 m2 = vec3(0.0);
    vec3 minYCoCg = vec3( 1e9);
    vec3 maxYCoCg = vec3(-1e9);
    float minAlpha = 1.0;
    float maxAlpha = 0.0;

    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            ivec2 samplePixel = clamp(pixel + ivec2(x, y), ivec2(0), size - 1);
            vec4 sampleVal = texelFetch(u_CurrentColor, samplePixel, 0);
            vec3 ycocg = RGBToYCoCg(TonemapHDR(max(sampleVal.rgb, vec3(0.0))));

            m1 += ycocg;
            m2 += ycocg * ycocg;
            minYCoCg = min(minYCoCg, ycocg);
            maxYCoCg = max(maxYCoCg, ycocg);
            minAlpha = min(minAlpha, sampleVal.a);
            maxAlpha = max(maxAlpha, sampleVal.a);
        }
    }

    m1 /= 9.0;
    m2 /= 9.0;
    vec3 sigma = sqrt(max(m2 - m1 * m1, vec3(0.0)));
    const float gamma = 1.25;
    vec3 aabbMin = max(minYCoCg, m1 - gamma * sigma);
    vec3 aabbMax = min(maxYCoCg, m1 + gamma * sigma);

    vec3 currentYCoCg = RGBToYCoCg(TonemapHDR(max(currentColor.rgb, vec3(0.0))));
    vec3 historyYCoCg = RGBToYCoCg(TonemapHDR(max(historyRaw.rgb, vec3(0.0))));
    historyYCoCg = ClipAABB3(aabbMin, aabbMax, historyYCoCg);

    float speed = length(velocity * vec2(size));
    float blendFactor = mix(0.08, 0.22, clamp(speed * 0.15, 0.0, 1.0));

    vec3 resolvedYCoCg = mix(historyYCoCg, currentYCoCg, blendFactor);
    vec3 resolvedRGB = UntonemapHDR(YCoCgToRGB(resolvedYCoCg));
    float resolvedAlpha = mix(clamp(historyRaw.a, minAlpha, maxAlpha), currentColor.a, blendFactor);

    o_Color = vec4(resolvedRGB, resolvedAlpha);
}

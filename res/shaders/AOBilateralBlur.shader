#shader compute
#version 430 core

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#include "include/ScreenSpaceCommon.glsl"

layout(std140, binding = 0) uniform PerPass_AOBlur
{
    mat4  u_InvProjection;
    vec4  u_ViewportSize; // xy = size, zw = 1 / size
    ivec4 u_BlurConfig;   // xy = direction, z = blurRadius
    vec4  u_BlurWeights;  // x = depthSharpness, y = normalPower
};

layout(r16f, binding = 4) readonly uniform image2D u_InAO;
layout(r16f, binding = 5) writeonly uniform image2D u_OutAO;
layout(binding = 10) uniform sampler2D u_NormalTex;
layout(binding = 13) uniform sampler2D u_DepthTex;

void main()
{
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 size = ivec2(u_ViewportSize.xy + 0.5);
    if (pixel.x >= size.x || pixel.y >= size.y)
        return;

    float centerDepth = texelFetch(u_DepthTex, pixel, 0).r;
    if (centerDepth >= 1.0)
    {
        imageStore(u_OutAO, pixel, vec4(1.0, 0.0, 0.0, 1.0));
        return;
    }

    vec2 centerUV = (vec2(pixel) + 0.5) * u_ViewportSize.zw;
    float centerLinearDepth = ReconstructLinearDepth(centerUV, centerDepth, u_InvProjection);
    vec3 centerNormalRaw = texelFetch(u_NormalTex, pixel, 0).xyz;
    vec3 centerNormal = dot(centerNormalRaw, centerNormalRaw) > 1e-6 ? normalize(centerNormalRaw) : vec3(0.0, 0.0, 1.0);

    ivec2 direction = u_BlurConfig.xy;
    int radius = clamp(u_BlurConfig.z, 1, 6);
    float depthSharpness = u_BlurWeights.x;
    float normalPower = u_BlurWeights.y;
    float sigma = max(float(radius) * 0.5, 1.0);
    float invTwoSigma2 = 1.0 / (2.0 * sigma * sigma);

    float aoSum = imageLoad(u_InAO, pixel).r;
    float weightSum = 1.0;

    for (int i = -radius; i <= radius; ++i)
    {
        if (i == 0)
            continue;

        ivec2 samplePixel = clamp(pixel + direction * i, ivec2(0), size - 1);
        float sampleDepth = texelFetch(u_DepthTex, samplePixel, 0).r;
        if (sampleDepth >= 1.0)
            continue;

        vec2 sampleUV = (vec2(samplePixel) + 0.5) * u_ViewportSize.zw;
        float sampleLinearDepth = ReconstructLinearDepth(sampleUV, sampleDepth, u_InvProjection);
        vec3 sampleNormalRaw = texelFetch(u_NormalTex, samplePixel, 0).xyz;
        vec3 sampleNormal = dot(sampleNormalRaw, sampleNormalRaw) > 1e-6 ? normalize(sampleNormalRaw) : centerNormal;

        float spatialWeight = exp(-float(i * i) * invTwoSigma2);
        float bilateralWeight = ComputeBilateralWeight(
            centerLinearDepth, sampleLinearDepth,
            centerNormal, sampleNormal,
            depthSharpness, normalPower);

        float w = spatialWeight * bilateralWeight;
        aoSum += imageLoad(u_InAO, samplePixel).r * w;
        weightSum += w;
    }

    imageStore(u_OutAO, pixel, vec4(aoSum / max(weightSum, 1e-5), 0.0, 0.0, 1.0));
}

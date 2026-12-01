#shader compute
#version 430 core

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#include "include/ScreenSpaceCommon.glsl"

layout(std140, binding = 0) uniform PerPass_GTAO
{
    mat4  u_Projection;
    mat4  u_InvProjection;
    mat4  u_View;
    vec4  u_ViewportSize; // xy = size, zw = 1 / size
    vec4  u_Params0;      // x = radius, y = bias, z = intensity, w = power
    vec4  u_Params1;      // x = falloffStart, y = distributionPower, z = thinOccluder, w = maxScreenRadius
    ivec4 u_Config;       // x = sliceCount (1..8), y = stepsPerDir (1..16), z = frameIndex, w = temporalNoise (0/1)
};

layout(r16f, binding = 5) writeonly uniform image2D u_OutAO;
layout(binding = 10) uniform sampler2D u_NormalTex;
layout(binding = 13) uniform sampler2D u_DepthTex;

float UpdateHorizon(
    ivec2 samplePixel,
    ivec2 centerPixel,
    ivec2 viewportSize,
    vec3 shadedPos,
    vec3 viewDir,
    vec3 viewNormal,
    float radius,
    float invFalloffRange,
    float lowHorizonCos,
    float thinOccluder,
    float currentMaxCos)
{
    if (samplePixel.x < 0 || samplePixel.x >= viewportSize.x ||
        samplePixel.y < 0 || samplePixel.y >= viewportSize.y ||
        samplePixel == centerPixel)
    {
        return currentMaxCos;
    }

    float sampleDepth = texelFetch(u_DepthTex, samplePixel, 0).r;
    if (sampleDepth >= 1.0)
        return currentMaxCos;

    vec2 sampleUV = (vec2(samplePixel) + 0.5) * u_ViewportSize.zw;
    vec3 samplePos = ReconstructViewPosition(sampleUV, sampleDepth, u_InvProjection);
    vec3 horizonVec = samplePos - shadedPos;

    // Points below the 3D surface tangent plane cannot occlude the upper hemisphere.
    // Checking this in 3D prevents texel-snapping angle jitter on grazing surfaces from
    // causing false self-occlusion.
    float sampleCos = lowHorizonCos;
    if (dot(horizonVec, viewNormal) > 0.0)
    {
        float dist2 = dot(horizonVec, horizonVec);
        float invDist = inversesqrt(max(dist2, 1e-8));
        float dist = dist2 * invDist;

        float falloff = clamp((radius - dist) * invFalloffRange, 0.0, 1.0);
        sampleCos = dot(horizonVec, viewDir) * invDist;
        sampleCos = mix(lowHorizonCos, sampleCos, falloff);
    }

    return sampleCos > currentMaxCos
        ? sampleCos
        : mix(currentMaxCos, sampleCos, thinOccluder);
}

void main()
{
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 size = ivec2(u_ViewportSize.xy + 0.5);
    if (pixel.x >= size.x || pixel.y >= size.y)
        return;

    float depth = texelFetch(u_DepthTex, pixel, 0).r;
    if (depth >= 1.0)
    {
        imageStore(u_OutAO, pixel, vec4(1.0, 0.0, 0.0, 1.0));
        return;
    }

    vec3 worldNormal = texelFetch(u_NormalTex, pixel, 0).xyz;
    if (dot(worldNormal, worldNormal) < 1e-6)
    {
        imageStore(u_OutAO, pixel, vec4(1.0, 0.0, 0.0, 1.0));
        return;
    }

    vec2 uv = (vec2(pixel) + 0.5) * u_ViewportSize.zw;
    vec3 viewPos = ReconstructViewPosition(uv, depth, u_InvProjection);
    float linearDepth = max(-viewPos.z, 1e-4);
    vec3 viewDir = normalize(-viewPos);
    vec3 viewNormal = normalize(mat3(u_View) * normalize(worldNormal));

    float radius            = max(u_Params0.x, 1e-3);
    float bias              = max(u_Params0.y, 0.0);
    float intensity         = max(u_Params0.z, 0.0);
    float power             = max(u_Params0.w, 1e-3);
    float falloffStartRatio = clamp(u_Params1.x, 0.0, 0.95);
    float distributionPower = clamp(u_Params1.y, 1.0, 4.0);
    float thinOccluder      = clamp(u_Params1.z, 0.0, 0.5);
    float maxScreenRadius   = clamp(u_Params1.w, 8.0, 512.0);

    int sliceCount  = clamp(u_Config.x, 1, 8);
    int stepsPerDir = clamp(u_Config.y, 1, 16);

    float projScale = 0.5 * abs(u_Projection[1][1]) * u_ViewportSize.y;
    float screenRadius = (radius * projScale) / linearDepth;
    if (screenRadius < 0.75)
    {
        imageStore(u_OutAO, pixel, vec4(1.0, 0.0, 0.0, 1.0));
        return;
    }
    float radiusFade = smoothstep(0.75, 2.0, screenRadius);
    screenRadius = min(screenRadius, maxScreenRadius);

    // Scale-invariant camera nudge + normal bias eliminates flat-surface self-occlusion.
    vec3 shadedPos = viewPos + viewDir * (linearDepth * 0.0008) + viewNormal * bias;

    float falloffRange = max(radius * (1.0 - falloffStartRatio), 1e-4);
    float invFalloffRange = 1.0 / falloffRange;

    float noiseSlice  = InterleavedGradientNoise(vec2(pixel));
    float noiseSample = InterleavedGradientNoise(vec2(pixel) + vec2(5.588238, 11.176476));
    if (u_Config.w != 0)
    {
        float temporalOffset = float(u_Config.z & 63) * 0.61803398875;
        noiseSlice  = fract(noiseSlice + temporalOffset);
        noiseSample = fract(noiseSample + temporalOffset * 1.32471795724);
    }

    float visibilitySum = 0.0;
    float unoccludedSum = 0.0;
    float invSliceCount = 1.0 / float(sliceCount);
    float invSteps = 1.0 / float(stepsPerDir);

    for (int s = 0; s < sliceCount; ++s)
    {
        float phi = (float(s) + noiseSlice) * (TS_SS_PI * invSliceCount);
        vec2 omega = vec2(cos(phi), sin(phi));

        vec3 directionVec = vec3(omega.x, omega.y, 0.0);
        vec3 orthoDir = directionVec - dot(directionVec, viewDir) * viewDir;
        float orthoLen2 = dot(orthoDir, orthoDir);
        if (orthoLen2 < 1e-8)
            continue;
        orthoDir *= inversesqrt(orthoLen2);

        vec3 axisVec = normalize(cross(orthoDir, viewDir));
        vec3 projNormal = viewNormal - axisVec * dot(viewNormal, axisVec);
        float projNormalLen = length(projNormal);
        if (projNormalLen < 1e-5)
            continue;

        // Signed angle of projected normal from V in the slice plane, in [-pi/2, +pi/2].
        float n = atan(dot(projNormal, orthoDir), max(dot(projNormal, viewDir), 1e-6));
        float sinN = sin(n);
        float cosN = cos(n);

        // Tangent-plane lower horizon bounds for -omega (h1) and +omega (h2).
        float lowHorizonCos1 =  sinN;
        float lowHorizonCos2 = -sinN;
        float maxCos1 = lowHorizonCos1;
        float maxCos2 = lowHorizonCos2;

        float sliceStepNoise = fract(noiseSample + float(s) * 0.61803398875);

        for (int stepIdx = 0; stepIdx < stepsPerDir; ++stepIdx)
        {
            float t = (float(stepIdx) + sliceStepNoise) * invSteps;
            t = pow(t, distributionPower);
            float pixelOffset = 1.0 + t * max(screenRadius - 1.0, 0.0);
            vec2 stepOffset = omega * pixelOffset;

            ivec2 samplePixelNeg = ivec2(round(vec2(pixel) - stepOffset));
            ivec2 samplePixelPos = ivec2(round(vec2(pixel) + stepOffset));

            maxCos1 = UpdateHorizon(
                samplePixelNeg, pixel, size, shadedPos, viewDir, viewNormal,
                radius, invFalloffRange, lowHorizonCos1, thinOccluder, maxCos1);

            maxCos2 = UpdateHorizon(
                samplePixelPos, pixel, size, shadedPos, viewDir, viewNormal,
                radius, invFalloffRange, lowHorizonCos2, thinOccluder, maxCos2);
        }

        float h1 = -acos(clamp(maxCos1, -1.0, 1.0));
        float h2 =  acos(clamp(maxCos2, -1.0, 1.0));
        h1 = n + max(h1 - n, -TS_SS_HALF_PI);
        h2 = n + min(h2 - n,  TS_SS_HALF_PI);

        float arc1 = -cos(2.0 * h1 - n) + cosN + 2.0 * h1 * sinN;
        float arc2 = -cos(2.0 * h2 - n) + cosN + 2.0 * h2 * sinN;
        float sliceVisibility = 0.25 * (arc1 + arc2);
        float sliceUnoccluded = cosN + n * sinN;

        visibilitySum += projNormalLen * sliceVisibility;
        unoccludedSum += projNormalLen * sliceUnoccluded;
    }

    float visibility = unoccludedSum > 1e-5
        ? clamp(visibilitySum / unoccludedSum, 0.0, 1.0)
        : 1.0;

    float occlusion = (1.0 - visibility) * radiusFade * intensity;
    float ao = pow(clamp(1.0 - occlusion, 0.0, 1.0), power);
    imageStore(u_OutAO, pixel, vec4(ao, 0.0, 0.0, 1.0));
}

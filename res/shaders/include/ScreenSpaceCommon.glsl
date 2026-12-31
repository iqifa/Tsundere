#ifndef TS_SCREEN_SPACE_COMMON_GLSL
#define TS_SCREEN_SPACE_COMMON_GLSL

// Shared screen-space reconstruction, projection, noise, basis, and bilateral
// filtering utilities reusable across SSAO, GTAO, SSR, TAA, and deferred passes.

const float TS_SS_PI      = 3.14159265359;
const float TS_SS_HALF_PI = 1.57079632679;
const float TS_SS_TWO_PI  = 6.28318530718;

// Both backends use [0, 1] clip Z. Camera depth is 1 at near and 0 at far.
float DeviceDepthToClipZ(float deviceDepth)
{
    return deviceDepth;
}

float ClipZToDeviceDepth(float clipZ)
{
    return clipZ;
}

// Reconstructs world-space position from screen UV [0, 1], device depth [0, 1],
// and inverse (jittered) view-projection matrix.
vec3 ReconstructWorldPosition(vec2 uv, float deviceDepth, mat4 invViewProj)
{
    vec2 xy = uv * 2.0 - 1.0;
    precise vec4 worldPos = fma(invViewProj[2], vec4(DeviceDepthToClipZ(deviceDepth)), invViewProj[3]);
    worldPos += invViewProj[0] * xy.x + invViewProj[1] * xy.y;
    return worldPos.xyz / max(worldPos.w, 1e-6);
}

// Differentiate the homogeneous divide at fixed screen XY. Camera inverse VP
// has W independent of XY. Bound one D32F step by the relative FP32 spacing.
vec3 CameraDepthStepVector(vec3 worldPos, float depth, mat4 invVP)
{
    float w = max(fma(invVP[2].w, DeviceDepthToClipZ(depth), invVP[3].w), 1e-6);
    vec3 derivative = (invVP[2].xyz - worldPos * invVP[2].w) / w;
    return derivative * (max(depth, 1e-6) * exp2(-23.0));
}

// Reconstructs view-space position (right-handed, -Z forward) from screen UV [0, 1],
// device depth [0, 1], and inverse (jittered) projection matrix.
vec3 ReconstructViewPosition(vec2 uv, float deviceDepth, mat4 invProj)
{
    vec4 clipPos = vec4(uv * 2.0 - 1.0, DeviceDepthToClipZ(deviceDepth), 1.0);
    vec4 viewPos = invProj * clipPos;
    return viewPos.xyz / max(viewPos.w, 1e-6);
}

// Reconstructs positive linear view-space depth (distance along -Z) from device depth.
float ReconstructLinearDepth(vec2 uv, float deviceDepth, mat4 invProj)
{
    return -ReconstructViewPosition(uv, deviceDepth, invProj).z;
}

// Projects a view-space position back to screen UV [0, 1] (xy) and device depth (z).
vec3 ProjectViewPositionToUV(vec3 viewPos, mat4 proj)
{
    vec4 clipPos = proj * vec4(viewPos, 1.0);
    vec3 ndc = clipPos.xyz / max(clipPos.w, 1e-6);
    return vec3(ndc.xy * 0.5 + 0.5, ClipZToDeviceDepth(ndc.z));
}

// Interleaved Gradient Noise (Jorge Jimenez, Next Generation Post Processing in Call of Duty).
// Produces well-distributed high-frequency per-pixel noise in [0, 1) with no texture fetch.
float InterleavedGradientNoise(vec2 pixelPos)
{
    vec3 magic = vec3(0.06711056, 0.00583715, 52.9829189);
    return fract(magic.z * fract(dot(pixelPos, magic.xy)));
}

// Builds an orthonormal tangent-space basis (T, B, N) around a unit normal,
// rotated around N by `angle` radians.
mat3 BuildRotatedTBN(vec3 normal, float angle)
{
    vec3 up = abs(normal.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
    vec3 baseT = normalize(cross(up, normal));
    vec3 baseB = cross(normal, baseT);

    float c = cos(angle);
    float s = sin(angle);
    vec3 T = baseT * c + baseB * s;
    vec3 B = cross(normal, T);
    return mat3(T, B, normal);
}

// Edge-preserving bilateral weight based on linear depth difference and world/view normal similarity.
// Quadratic Gaussian depth falloff keeps slopes smooth while rejecting real depth discontinuities.
float ComputeBilateralWeight(float centerDepth, float sampleDepth, vec3 centerNormal, vec3 sampleNormal,
                             float depthSharpness, float normalPower)
{
    float relDepthDiff = abs(centerDepth - sampleDepth) / max(centerDepth, 1e-3);
    float d = relDepthDiff * depthSharpness;
    float depthWeight = exp(-0.5 * d * d);
    float normalWeight = pow(max(dot(centerNormal, sampleNormal), 0.0), normalPower);
    return depthWeight * normalWeight;
}

// Jimenez et al. (SIGGRAPH 2016) multi-bounce ambient occlusion approximation.
// Approximates multi-bounce indirect radiance on colored/bright surfaces from scalar visibility.
vec3 GTAOMultiBounce(float visibility, vec3 albedo)
{
    vec3 a =  2.0404 * albedo - 0.3324;
    vec3 b = -4.7951 * albedo + 0.6417;
    vec3 c =  2.7552 * albedo + 0.6903;
    vec3 mb = ((visibility * a + b) * visibility + c) * visibility;
    return clamp(max(vec3(visibility), mb), vec3(0.0), vec3(1.0));
}

#endif // TS_SCREEN_SPACE_COMMON_GLSL

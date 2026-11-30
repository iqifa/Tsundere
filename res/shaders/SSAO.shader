#shader compute
#version 430 core

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#include "include/ScreenSpaceCommon.glsl"

layout(std140, binding = 0) uniform PerPass_SSAO
{
    mat4  u_Projection;
    mat4  u_InvProjection;
    mat4  u_View;
    vec4  u_ViewportSize; // xy = size, zw = 1 / size
    vec4  u_Params;       // x = radius, y = bias, z = intensity, w = power
    ivec4 u_Config;       // x = kernelSize (1..64), y = frameIndex
    vec4  u_Samples[64];
};

layout(r16f, binding = 5) writeonly uniform image2D u_OutAO;
layout(binding = 10) uniform sampler2D u_NormalTex;
layout(binding = 13) uniform sampler2D u_DepthTex;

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
    vec3 viewNormal = normalize(mat3(u_View) * normalize(worldNormal));

    float angle = InterleavedGradientNoise(vec2(pixel)) * TS_SS_TWO_PI;
    mat3 TBN = BuildRotatedTBN(viewNormal, angle);

    float radius    = max(u_Params.x, 1e-3);
    float bias      = u_Params.y;
    float intensity = u_Params.z;
    float power     = max(u_Params.w, 1e-3);
    int   kernelSize = clamp(u_Config.x, 1, 64);

    float occlusion = 0.0;
    for (int i = 0; i < kernelSize; ++i)
    {
        vec3 sampleOffset = TBN * u_Samples[i].xyz;
        vec3 sampleViewPos = viewPos + sampleOffset * radius;

        vec3 projected = ProjectViewPositionToUV(sampleViewPos, u_Projection);
        if (projected.x < 0.0 || projected.x > 1.0 || projected.y < 0.0 || projected.y > 1.0)
            continue;

        float sampleDepth = texture(u_DepthTex, projected.xy).r;
        if (sampleDepth >= 1.0)
            continue;

        float sceneViewZ = ReconstructViewPosition(projected.xy, sampleDepth, u_InvProjection).z;
        float rangeCheck = smoothstep(0.0, 1.0, radius / max(abs(viewPos.z - sceneViewZ), 1e-5));
        occlusion += (sceneViewZ >= sampleViewPos.z + bias ? 1.0 : 0.0) * rangeCheck;
    }

    float ao = 1.0 - (occlusion / float(kernelSize)) * intensity;
    ao = pow(clamp(ao, 0.0, 1.0), power);
    imageStore(u_OutAO, pixel, vec4(ao, 0.0, 0.0, 1.0));
}

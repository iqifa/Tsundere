#shader compute
#version 450

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0) uniform samplerCube u_EnvironmentMap;
layout(rgba16f, binding = 1) writeonly uniform imageCube u_IrradianceMap;

layout(push_constant) uniform IrradiancePush
{
    // x: outputSize, y: sampleDelta (radians)
    vec4 params;
} pc;

#include "include/SkyboxSampling.glsl"

const float PI = 3.14159265359;

vec3 CubeTexelDirection(uint face, vec2 uv)
{
    switch (face)
    {
    case 0u: return normalize(vec3( 1.0, -uv.y, -uv.x)); // +X
    case 1u: return normalize(vec3(-1.0, -uv.y,  uv.x)); // -X
    case 2u: return normalize(vec3( uv.x,  1.0,  uv.y)); // +Y
    case 3u: return normalize(vec3( uv.x, -1.0, -uv.y)); // -Y
    case 4u: return normalize(vec3( uv.x, -uv.y,  1.0)); // +Z
    default: return normalize(vec3(-uv.x, -uv.y, -1.0)); // -Z
    }
}

void main()
{
    uint outSize = uint(pc.params.x + 0.5);
    uvec3 gid = gl_GlobalInvocationID;
    if (gid.x >= outSize || gid.y >= outSize || gid.z >= 6u)
        return;

    vec2 uv = ((vec2(gid.xy) + 0.5) / float(outSize)) * 2.0 - 1.0;
    vec3 N = CubeTexelDirection(gid.z, uv);

    vec3 up = abs(N.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
    vec3 right = normalize(cross(up, N));
    up = cross(N, right);

    float sampleDelta = max(pc.params.y, 0.01);
    vec3 irradiance = vec3(0.0);
    float nrSamples = 0.0;

    for (float phi = 0.0; phi < 2.0 * PI; phi += sampleDelta)
    {
        float cosPhi = cos(phi);
        float sinPhi = sin(phi);
        for (float theta = 0.0; theta < 0.5 * PI; theta += sampleDelta)
        {
            float sinTheta = sin(theta);
            float cosTheta = cos(theta);

            vec3 tangentSample = vec3(sinTheta * cosPhi, sinTheta * sinPhi, cosTheta);
            vec3 sampleDir = tangentSample.x * right + tangentSample.y * up + tangentSample.z * N;

            irradiance += SampleSkyboxLinear(u_EnvironmentMap, sampleDir) * cosTheta * sinTheta;
            nrSamples += 1.0;
        }
    }

    irradiance = nrSamples > 0.0 ? (PI * irradiance / nrSamples) : vec3(0.0);
    imageStore(u_IrradianceMap, ivec3(gid), vec4(irradiance, 1.0));
}

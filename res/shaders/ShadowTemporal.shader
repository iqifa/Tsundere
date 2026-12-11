#shader compute
#version 460 core
#include "include/ScreenSpaceCommon.glsl"
#include "include/ShadowFilter.glsl"

layout(local_size_x=8, local_size_y=8) in;
layout(std140, binding=9) uniform PerPass_ShadowTemporal
{
    mat4 invVP;
    mat4 prevVP;
    vec4 jitterDeltaValid;
};
layout(binding=0) uniform sampler2D fullLight;
layout(binding=1) uniform sampler2D visibleLight;
layout(binding=2) uniform sampler2D depthMap;
layout(binding=3) uniform sampler2D velocityMap;
layout(binding=4) uniform sampler2D history;
layout(binding=5) uniform sampler2D prevGuide;
layout(rgba16f, binding=6) writeonly uniform image2D temporal;
layout(rgba16f, binding=7) writeonly uniform image2D guide;

void main()
{
    ivec2 p = ivec2(gl_GlobalInvocationID.xy), size = textureSize(depthMap, 0);
    if (any(greaterThanEqual(p, size))) return;
    float z = texelFetch(depthMap, p, 0).r;
    vec4 full = texelFetch(fullLight, p, 0);
    vec4 lit = texelFetch(visibleLight, p, 0);
    if (z >= 1.0 || max(full.r, max(full.g, full.b)) < 1e-5)
    {
        imageStore(temporal, p, vec4(0));
        imageStore(guide, p, vec4(0));
        return;
    }
    // Demodulate before filtering so material detail and highlights stay sharp.
    vec3 v = clamp(lit.rgb / max(full.rgb, vec3(1e-5)), 0.0, 1.0);
    float moment = MeanVisibility(v);
    moment *= moment;
    vec2 oct = vec2(full.a, lit.a);
    vec3 N = DecodeNormal(oct);
    vec2 uv = (vec2(p) + 0.5) / vec2(size);
    vec4 world = invVP * vec4(uv * 2.0 - 1.0, DeviceDepthToClipZ(z), 1);
    float depth = 1.0 / max(world.w, 1e-6);
    float expected = (prevVP * vec4(world.xyz * depth, 1)).w;
    vec2 velocity = texelFetch(velocityMap, p, 0).xy;
    vec2 old = (uv - velocity + jitterDeltaValid.xy) * vec2(size) - 0.5;
    float frames = 1.0;
    if (jitterDeltaValid.z > 0.0 && expected > 0.0 &&
        all(greaterThan(old, vec2(-1))) && all(lessThan(old, vec2(size))))
    {
        // Validate each bilinear tap before interpolation, including at silhouettes.
        vec2 f = fract(old);
        vec4 h = vec4(0);
        float w = 0.0, m = 0.0;
        for (int j=0; j<2; ++j)
        for (int i=0; i<2; ++i)
        {
            ivec2 q = ivec2(floor(old)) + ivec2(i,j);
            if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q,size))) continue;
            vec4 g = texelFetch(prevGuide, q, 0);
            if (g.z <= 0.0 || abs(g.z-expected) > 0.012 * expected || dot(N, DecodeNormal(g.xy)) < 0.95) continue;
            float b = (i==0 ? 1.0-f.x : f.x) * (j==0 ? 1.0-f.y : f.y);
            h += b * texelFetch(history,q,0);
            m += b * g.w;
            w += b;
        }
        if (w > 0.2)
        {
            h /= w;
            frames = min(h.a + 1.0, mix(24.0, 5.0, clamp(length(velocity * vec2(size))/8.0, 0.0, 1.0)));
            v = mix(h.rgb, v, 1.0 / frames);
            moment = mix(m/w, moment, 1.0 / frames);
        }
    }
    imageStore(temporal, p, vec4(v,frames));
    imageStore(guide, p, vec4(oct,depth,moment));
}

#shader compute
#version 460 core
#include "include/ShadowFilter.glsl"

layout(local_size_x=8, local_size_y=8) in;
layout(binding=1) uniform sampler2D source;
layout(binding=2) uniform sampler2D guide;
layout(binding=3) uniform sampler2D fullLight;
layout(binding=4) uniform sampler2D visibleLight;
layout(binding=5) uniform sampler2D sceneColor;
layout(rgba16f, binding=6) writeonly uniform image2D result;
layout(push_constant) uniform FilterStep { int stride; } pc;

void main()
{
    ivec2 p = ivec2(gl_GlobalInvocationID.xy), size = textureSize(source,0);
    if (any(greaterThanEqual(p,size))) return;
    vec4 center = texelFetch(source,p,0);
    bool composite = pc.stride == 4;
    if (center.a <= 0.0)
    {
        imageStore(result,p,composite ? texelFetch(sceneColor,p,0) : vec4(0));
        return;
    }
    vec4 g = texelFetch(guide,p,0);
    vec3 N = DecodeNormal(g.xy);
    float mean = MeanVisibility(center.rgb);
    float variance = max(0.0, g.w - mean*mean);
    float sigma = max(0.04, 2.0 * sqrt((variance + 0.25/center.a) / center.a));
    vec3 sum = center.rgb;
    float total = 1.0;
    // Separable [1 2 1] kernel evaluated in 2D at strides 1, 2 and 4.
    for (int j=-1; j<=1; ++j)
    for (int i=-1; i<=1; ++i)
    {
        if (i==0 && j==0) continue;
        ivec2 q = p + ivec2(i,j)*pc.stride;
        if (any(lessThan(q,ivec2(0))) || any(greaterThanEqual(q,size))) continue;
        vec4 other = texelFetch(guide,q,0);
        if (other.z <= 0.0) continue;
        float nd = dot(N,DecodeNormal(other.xy));
        if (nd < 0.9) continue;
        vec3 v = texelFetch(source,q,0).rgb;
        float dz = abs(other.z-g.z) / max(1e-5, g.z * 0.008 * float(pc.stride));
        // A single binary sample has no reliable contrast information yet.
        float dv = (center.a <= 1.0 && pc.stride == 1) ? 0.0 : abs(MeanVisibility(v)-mean) / sigma;
        float weight = (i*j==0 ? 0.5 : 0.25) * exp(-dz - 32.0*(1.0-nd) - 0.5*dv*dv);
        sum += weight * v;
        total += weight;
    }
    vec4 filtered = vec4(sum/total,center.a);
    if (composite)
    {
        vec4 scene = texelFetch(sceneColor,p,0);
        vec3 base = max(scene.rgb - texelFetch(visibleLight,p,0).rgb, vec3(0));
        filtered = vec4(base + filtered.rgb * texelFetch(fullLight,p,0).rgb,scene.a);
    }
    imageStore(result,p,filtered);
}

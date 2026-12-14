#shader compute
#version 450 core
#include "../../res/shaders/include/SurfelFilters.glsl"

layout(local_size_x = 1) in;
layout(binding = 0) uniform sampler2D u_Deferred;
layout(binding = 1) uniform sampler2D u_Surfel;
layout(binding = 2) uniform sampler2D u_Normal;
layout(std430, binding = 3) writeonly buffer Readback { vec4 values[5]; };

void main()
{
    vec4 deferred = vec4(0), surfel = vec4(0), normal = vec4(0);
    ivec2 center = textureSize(u_Deferred, 0) / 2;
    for (int y = -4; y < 4; ++y)
    for (int x = -4; x < 4; ++x)
    {
        ivec2 pixel = center + ivec2(x, y);
        deferred += texelFetch(u_Deferred, pixel, 0);
        surfel += texelFetch(u_Surfel, pixel, 0);
        normal += texelFetch(u_Normal, pixel, 0);
    }
    values[0] = deferred / 64.0;
    values[1] = surfel / 64.0;
    values[2] = normal / 64.0;
    vec2 moments = vec2(0.4, 0.17); // Mean 0.4 and variance 0.01.
    values[3] = vec4(SurfelVisibility(moments, 0.35),
                     SurfelVisibility(moments, 0.80), 0, 0);
    uint first = SurfelRayPrefix(12u, 16u, 8u);
    uint second = SurfelRayPrefix(14u, 16u, 8u);
    uint end = SurfelRayPrefix(16u, 16u, 8u);
    values[4] = vec4(first, second - first, end - second, SurfelRayPrefix(16u, 16u, 32u));
}

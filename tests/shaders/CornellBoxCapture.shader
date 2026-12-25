#shader compute
#version 450 core
layout(local_size_x = 8, local_size_y = 8) in;

layout(binding = 0) uniform sampler2D u_Color;
layout(binding = 1) uniform sampler2D u_Normal;
layout(binding = 2) uniform sampler2D u_GI;

layout(std430, binding = 3) writeonly buffer OutColor  { vec4 colorPixels[]; };
layout(std430, binding = 4) writeonly buffer OutNormal { vec4 normalPixels[]; };
layout(std430, binding = 5) writeonly buffer OutGI     { vec4 giPixels[]; };

void main()
{
    ivec2 size = textureSize(u_Color, 0);
    ivec2 xy = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(xy, size)))
        return;
    uint idx = uint(xy.y * size.x + xy.x);
    colorPixels[idx]  = texelFetch(u_Color, xy, 0);
    normalPixels[idx] = texelFetch(u_Normal, xy, 0);
    giPixels[idx]     = texelFetch(u_GI, xy, 0);
}

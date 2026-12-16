#shader compute
#version 450 core
layout(local_size_x = 8, local_size_y = 8) in;
layout(binding = 0) uniform sampler2D u_Irradiance;
layout(binding = 1) uniform sampler2D u_Disks;
layout(std430, binding = 2) writeonly buffer Output { uint pixels[]; };

void main()
{
    ivec2 size = textureSize(u_Irradiance, 0) / 2;
    ivec2 xy = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(xy, size)))
        return;
    uint index = uint(xy.y * size.x + xy.x);
    ivec2 samplePixel = 2 * xy + 1;
    vec4 gi = texelFetch(u_Irradiance, samplePixel, 0);
    vec3 linearLight = max(vec3(0), gi.rgb * gi.a);
    vec3 lighting = sqrt(linearLight / (1.0 + linearLight));
    vec4 disks = texelFetch(u_Disks, samplePixel, 0);
    pixels[index] = packUnorm4x8(vec4(lighting, 1));
    pixels[index + uint(size.x * size.y)] = packUnorm4x8(disks);
}

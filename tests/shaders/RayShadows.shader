#shader compute
#version 460
#extension GL_EXT_ray_query : require
#include "../../res/shaders/include/PBR.glsl"

layout(local_size_x = 1) in;
layout(std430, binding = 0) writeonly buffer Results { float values[]; };

void main()
{
    uint id = gl_GlobalInvocationID.x;
    int type = min(int(id), LIGHT_AREA);
    Light light;
    light.directionAmbient = vec4(0, 0, -1, 0);
    light.colorIntensity = vec4(1);
    light.positionType = vec4(0, 0, 2, type);
    light.params = type == LIGHT_AREA ? vec4(1, 1, id == 4u ? 1 : 0, 0)
                 : type == LIGHT_DIRECTIONAL ? vec4(0) : vec4(8, 1, 20, 35);
    Surface s = MakePBRSurface(vec3(0), vec3(0,0,1), vec3(0,0,1), vec3(1), 0.0);
    s.shadowSeed = gl_GlobalInvocationID.y * 9277u + id;
    values[id + 5u * gl_GlobalInvocationID.y] = PBREvaluateLight(light, s, 0.5).r;
}

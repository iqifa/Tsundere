#shader compute
#version 460
#extension GL_EXT_ray_query : require
#include "../../res/shaders/include/DeferredShading.glsl"

layout(local_size_x = 1) in;
layout(std430, binding = 0) writeonly buffer Results { float values[]; };

void main()
{
    uint id = gl_GlobalInvocationID.x;
    if (id == 5u)
    {
        // Infinite reversed perspective, near 0.1, eye 32 units above a flat receiver.
        mat4 invVP = mat4(1);
        invVP[2] = vec4(0, 0, 320, 10);
        invVP[3] = vec4(0, 0, -1, 0);
        float depth = uintBitsToFloat(floatBitsToUint(0.1 / 32.0) - gl_GlobalInvocationID.y % 3u);
        vec3 world = GBufferWorldPosition(vec2(0.5), depth, invVP);
        GBufferSurface g = DefaultGBufferSurface();
        g.normal = vec3(0,0,1);
        Surface receiver = MakeDeferredSurface(world, g, vec3(0,0,32), depth, invVP);
        values[320u + gl_GlobalInvocationID.y] = RayVisibility(receiver, vec4(0,0,1,1e30));
        return;
    }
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

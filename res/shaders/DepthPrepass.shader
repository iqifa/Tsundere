#shader vertex
#version 430 core

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;

layout(push_constant) uniform DrawPush
{
    mat4 model;
    mat4 prevModel;
} pc;

layout(std140, binding = 2) uniform PerFrame_Camera
{
    mat4 jitteredViewProj;
    mat4 viewProj;
    mat4 prevViewProj;
};

layout(location = 0) out vec3 v_Normal;
invariant gl_Position;

void main()
{
    vec4 worldPos = pc.model * vec4(aPos, 1.0);
    gl_Position = jitteredViewProj * worldPos;
    v_Normal = normalize(mat3(transpose(inverse(pc.model))) * aNormal);
}

#shader fragment
#version 430 core

layout(location = 0) in vec3 v_Normal;
layout(location = 0) out vec4 o_Normal;

void main()
{
    vec3 n = dot(v_Normal, v_Normal) > 1e-6 ? normalize(v_Normal) : vec3(0.0, 0.0, 1.0);
    o_Normal = vec4(n, 1.0);
}

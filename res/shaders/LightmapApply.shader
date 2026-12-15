#shader vertex
#version 450 core
layout(location=0) in vec3 aPosition;
layout(location=1) in vec2 aAtlasUV;
layout(location=2) in vec2 aMaterialUV;
layout(location=0) out vec2 atlasUV;
layout(location=1) out vec2 materialUV;
layout(push_constant) uniform Draw { mat4 model; mat4 viewProjection; } pc;
invariant gl_Position;
void main()
{
    vec4 worldPos = pc.model * vec4(aPosition, 1.0);
    gl_Position = pc.viewProjection * worldPos;
    atlasUV = aAtlasUV;
    materialUV = aMaterialUV;
}

#shader fragment
#version 450 core
#include "include/MaterialSampling.glsl"
layout(location=0) in vec2 atlasUV;
layout(location=1) in vec2 materialUV;
layout(binding=0) uniform sampler2D u_Atlas;
layout(binding=1) uniform sampler2D u_BaseColor;
layout(std140,binding=2) uniform Receiver { vec4 diffuseScale; vec4 tilingOffset; uvec4 flags; };
layout(location=0) out vec4 addedColor;
layout(location=1) out vec2 addedVelocity;
#ifdef TS_OPENGL
layout(location=2) out vec4 addedSoftFull;
layout(location=3) out vec4 addedSoftVisible;
#endif
void main()
{
    vec3 albedo = MaterialSampleBaseColor(u_BaseColor, MaterialUV(materialUV, tilingOffset), flags.x).rgb;
    addedColor = vec4(texture(u_Atlas, atlasUV).rgb * diffuseScale.rgb * albedo, 0);
    addedVelocity = vec2(0);
#ifdef TS_OPENGL
    // OpenGL leaves unwritten draw buffer values undefined.
    addedSoftFull = vec4(0);
    addedSoftVisible = vec4(0);
#endif
}

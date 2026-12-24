#shader compute
#version 450
#define PT_ACCUM_DECLARED
#include "../../res/shaders/include/PathTraceCommon.glsl"
layout(local_size_x=64) in;
layout(std140,binding=6) uniform TestSurface {
    vec4 baseMetal;
    vec4 positionRough;
    vec4 normal;
    vec4 viewDirection;
    uvec4 testConfig; // sample count, sample-BSDF mode, blocker, shadow testing
};
layout(std430,binding=7) writeonly buffer TestResults { vec4 results[]; };
bool PT_Occluded(PTRay ray) { return testConfig.z != 0u; }
bool PT_IntersectScene(PTRay ray, out PTHit hit) { return false; }
#include "../../res/shaders/include/PathTraceDirect.glsl"
void main() {
    uint index = gl_GlobalInvocationID.x;
    if (index >= testConfig.x) return;
    PTSurface s;
    s.position=positionRough.xyz; s.shadingNormal=normal.xyz; s.geometricNormal=normal.xyz;
    PTMaterial m;
    m.type=PT_MATERIAL_DIFFUSE;
    m.baseColor=vec4(baseMetal.rgb,1); m.metallic=baseMetal.w; m.roughness=positionRough.w;
    uint rng=PT_InitRng(index,0u,123u);
    vec3 color;
    if (testConfig.y == 0u) color=PT_DirectLighting(s,m,viewDirection.xyz,rng,testConfig.w != 0u,PT_AIR);
    else if (testConfig.y == 1u) {
        vec3 L,weight;
        color=PT_SampleBsdf(m,s,viewDirection.xyz,rng,L,weight) ? weight : vec3(0);
    }
    else {
        m.type=PT_MATERIAL_WATER;
        m.absorptionIOR=vec4(0.5,0.25,0.0,1.333);
        m.scatteringWave=vec4(0.0,0.25,0.5,0.0);
        m.baseColor=vec4(1);
        s.frontFace=testConfig.y!=3u;
        vec3 V=s.frontFace ? vec3(0,0,1) : vec3(0.8660254,0,0.5);
        vec3 L,weight;
        PT_SampleBsdf(m,s,V,rng,L,weight);
        color=vec3(float(L.z>0.0),weight.x,abs(L.z));
        if (testConfig.y==4u) {
            vec3 throughput=vec3(1), radiance=vec3(0);
            PT_ApplyWater(m,2.0,throughput,radiance);
            color=throughput+radiance;
        }
    }
    results[index]=vec4(color,1);
}

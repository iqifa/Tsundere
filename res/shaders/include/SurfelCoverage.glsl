#ifndef TS_SURFEL_COVERAGE
#define TS_SURFEL_COVERAGE
#include "PathTraceMaterial.glsl"

// The ray query and persistent anchors must apply the same mask when
// tiling, UVs, texture, tint or cutoff change on an off-screen mesh.
bool PT_Covered(uint instanceIndex, uint primitive, vec2 bary)
{
    BVHInstance inst = u_BVHInstances[instanceIndex];
    PTMaterial mat = u_Materials[inst.materialIndex];
    if (mat.flags == 0u)
        return true;
    BVHTriangleAttrib a = u_BVHTriangleAttribs[inst.triangleOffset + primitive];
    vec2 uv = a.uv0 * (1.0 - bary.x - bary.y) + a.uv1 * bary.x + a.uv2 * bary.y;
    return mat.baseColor.a * PT_SampleBaseColor(mat.baseColorTexture,
        MaterialUV(uv, mat.tilingOffset)).a >= uintBitsToFloat(mat.flags);
}
#endif

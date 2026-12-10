// 16x16 periodic void-and-cluster ranks, sigma 1.5, packed low byte first.
// Rotate the threshold for each reservoir decision. Adjacent pixels share
// the rotation, but start at different blue-noise ranks.
layout(std140, binding = 23) uniform PerPass_ShadowSampling { uvec4 u_ShadowFrame; };
const uint shadowRanks[64] = uint[64](
    0x935fa9dfu, 0xee1046e7u, 0x34f1bc53u, 0x02ae89d7u,
    0xb6187241u, 0x75cba22eu, 0x98650092u, 0x582f6a0fu,
    0x54ec8bfeu, 0xac206edcu, 0x487ed63cu, 0x9ccdeab3u,
    0xc53923b1u, 0x56fc8804u, 0xf9c12ce5u, 0x127f3d21u,
    0x9d7bd468u, 0x0bbf325eu, 0xa3118a69u, 0x52c29562u,
    0xf5470ce6u, 0x9949d8adu, 0x7650d0b7u, 0x2df407deu,
    0x1d91b983u, 0xf37d176bu, 0x37e91a3fu, 0xa8744cb8u,
    0x30cf5a3au, 0x2a94c3e2u, 0x9f85ab60u, 0xc91ed227u,
    0xa171f701u, 0xd9095743u, 0x5b03ef73u, 0x9a648efdu,
    0x14af25dbu, 0xb59bff84u, 0xbe45ca33u, 0x4fe80e79u,
    0xeb4b907au, 0x4d226cccu, 0xda961581u, 0xbb40aa31u,
    0x61c435d3u, 0xf0bd3b0au, 0x1c67e4a6u, 0x166ff255u,
    0x871bfa5cu, 0x0577e0a4u, 0xb08d2b5du, 0xa72882ceu,
    0xb470a00du, 0xd58f5129u, 0x42fbc844u, 0xe3c69706u,
    0x3eed4e8cu, 0xb219f8c7u, 0x7813866du, 0x38634ae1u,
    0x08d126c0u, 0x369e6680u, 0x59a524ddu, 0x7cf61fbau
);
float shadowPhase;
vec3 softFull = vec3(0);
vec3 softVisible = vec3(0);

uint ShadowSeed(ivec2 pixel, uint index)
{
    uvec2 p = uvec2(pixel);
    uint k = (p.x & 15u) + 16u * (p.y & 15u);
    uint rank = (shadowRanks[k >> 2u] >> (8u * (k & 3u))) & 255u;
    shadowPhase = (float(rank) + 0.5) / 256.0;
    return (p.x >> 4u)*1973u ^ (p.y >> 4u)*9277u ^ index*26699u ^ u_ShadowFrame.x*0x9e3779b9u;
}

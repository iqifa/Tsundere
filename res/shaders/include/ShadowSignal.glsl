// RGB stores only the extended-light integral. The alpha pair stores the
// world-space octahedral normal. Additive local light passes preserve it.
#ifdef TS_DENOISE_SHADOWS
vec2 ShadowNormal(vec3 N)
{
    N /= max(dot(abs(N), vec3(1)), 1e-6);
    return N.z >= 0.0 ? N.xy : (1.0 - abs(N.yx)) * mix(vec2(-1), vec2(1), greaterThanEqual(N.xy, vec2(0)));
}
#ifdef TS_SHADOW_COMPUTE
layout(rgba16f, binding = 24) uniform image2D u_SoftFull;
layout(rgba16f, binding = 25) uniform image2D u_SoftVisible;
void StoreShadow(ivec2 p, vec3 N)
{
    vec2 n = ShadowNormal(N);
    imageStore(u_SoftFull, p, vec4(softFull, n.x));
    imageStore(u_SoftVisible, p, vec4(softVisible, n.y));
}
#else
layout(location = TS_SHADOW_SLOT) out vec4 o_SoftFull;
layout(location = TS_SHADOW_SLOT + 1) out vec4 o_SoftVisible;
void StoreShadow(vec3 N)
{
    vec2 n = ShadowNormal(N);
    o_SoftFull = vec4(softFull, n.x);
    o_SoftVisible = vec4(softVisible, n.y);
}
#endif
#endif

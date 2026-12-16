#ifndef TS_SURFEL_LIGHTCUTS_GLSL
#define TS_SURFEL_LIGHTCUTS_GLSL

// GIBS pp. 135-140, Yuksel (HPG 2019) section 3.2.
// The light list keeps its original order. Each leaf points into u_Lights.
struct LightTreeNode
{
    vec4 loPower;
    vec4 hiRange;
    uvec4 links; // left, right, 0 local / 1 distant / 2 mixed, leaf ID or EMPTY
};

layout(std430, binding = 33) readonly buffer LightTree
{
    mat4 u_BuildFrame;
    LightTreeNode u_Tree[];
};

// Return a power times cosine bound and the squared distance and extent.
// Only reject branches that cannot illuminate this side of the surface.
// Check falloff, spot cones, emitter orientation and shadows on the leaf.
float LightBound(LightTreeNode node, vec3 p, vec3 n, out float d2, out float extent2)
{
    bool distant = node.links.z == 1u;
    vec3 offset = distant ? vec3(0) : p;
    vec3 lo = node.loPower.xyz - offset, hi = node.hiRange.xyz - offset;
    vec3 closest = clamp(vec3(0), lo, hi);
    d2 = distant ? 1.0 : dot(closest, closest);
    extent2 = dot(hi - lo, hi - lo);
    float range = node.hiRange.w;
    if (range >= 0.0 && d2 > range * range + 1e-5 * max(1.0, d2))
        return 0.0;
    float proj = dot(mix(lo, hi, greaterThan(n, vec3(0))), n);
    float cosBound = clamp(proj * inversesqrt(max(1e-12, d2)) + 1e-5, 0.0, 1.0);
    return node.loPower.w * cosBound;
}

// Refine high-power nearby groups first. Negative keys distinguish leaves
// (-1) from zero bounds (-2). The mixed root splits before all other nodes.
float LightSplitPriority(uint id, vec3 p, vec3 n)
{
    LightTreeNode node = u_Tree[id];
    if (node.links.z == 2u)
        return 1e30;
    float d2, extent2;
    float bound = LightBound(node, p, n, d2, extent2);
    if (bound <= 0.0)
        return -2.0;
    return node.links.w == EMPTY ? bound / max(d2, 1e-4) : -1.0;
}

uint SampleLightSubtree(uint id, vec3 p, vec3 n, inout uint rng, out float pdf)
{
    pdf = 1.0;
    LightTreeNode node = u_Tree[id];
    while (node.links.w == EMPTY)
    {
        LightTreeNode a = u_Tree[node.links.x], b = u_Tree[node.links.y];
        float da, db, ea, eb;
        float wa = LightBound(a, p, n, da, ea);
        float wb = LightBound(b, p, n, db, eb);
        if (wa + wb <= 0.0)
            return EMPTY;
        // Distance is reliable only when BOTH boxes are far compared to
        // their diagonals. Never attenuate the directional subtree.
        if (node.links.z == 0u && da > ea && db > eb)
        {
            wa /= max(da, 1e-6);
            wb /= max(db, 1e-6);
        }
        float left = wa <= 0.0 ? 0.0 : (wb <= 0.0 ? 1.0 : clamp(wa / (wa + wb), 1e-5, 1.0 - 1e-5));
        bool chooseA = PT_Rand(rng) < left;
        pdf *= chooseA ? left : 1.0 - left;
        node = chooseA ? a : b;
    }
    return node.links.w;
}

vec3 TraceLightcut(PTSurface bounce, Surface surface, inout uint rng)
{
    mat3 axes = mat3(u_BuildFrame);
    vec3 p = axes * (bounce.position - u_BuildFrame[3].xyz);
    vec3 n = axes * bounce.shadingNormal;
    uint cut[8];
    float priority[8];
    cut[0] = 0u;
    priority[0] = LightSplitPriority(0u, p, n);
    uint count = 1u, limit = clamp(u_Geometry.w >> 6u, 2u, 8u);
    while (count != 0u && count < limit)
    {
        uint worst = 0u;
        for (uint i = 1u; i < count; ++i)
            if (priority[i] > priority[worst]) worst = i;
        if (priority[worst] == -2.0)
            return vec3(0);
        if (priority[worst] < 0.0)
            break;
        uvec2 children = u_Tree[cut[worst]].links.xy;
        float a = LightSplitPriority(children.x, p, n);
        float b = LightSplitPriority(children.y, p, n);
        // An empty half-space or an out-of-range cluster consumes no
        // sample. Prune before drawing, never retry a stochastic miss.
        --count;
        cut[worst] = cut[count];
        priority[worst] = priority[count];
        if (a >= -1.0)
        {
            cut[count] = children.x;
            priority[count++] = a;
        }
        if (b >= -1.0)
        {
            cut[count] = children.y;
            priority[count++] = b;
        }
    }

    // Each root covers a different set of lights. Sum their independent
    // inverse-probability estimates without averaging across roots.
    vec3 sum = vec3(0);
    for (uint i = 0u; i < count; ++i)
    {
        float pdf;
        uint light = SampleLightSubtree(cut[i], p, n, rng, pdf);
        if (light == EMPTY || pdf <= 0.0)
            continue;
        LightSample sampleLight;
        float distance;
        float u = PT_Rand(rng), v = PT_Rand(rng);
        if (!PBRSampleLight(u_Lights[light], surface, vec2(u, v), sampleLight, distance) ||
            dot(bounce.geometricNormal, sampleLight.L) <= 0.0)
            continue;
        PTRay shadow = PTRay(PT_OffsetOrigin(bounce.position, bounce.geometricNormal, sampleLight.L),
                             0.0, sampleLight.L, distance * 0.999);
        if (!PT_Occluded(shadow))
            sum += sampleLight.radiance * (sampleLight.diffuseTerm / pdf);
    }
    return sum;
}

#endif

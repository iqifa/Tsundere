#ifndef TS_LIGHTMAP_BAKE_CORE_GLSL
#define TS_LIGHTMAP_BAKE_CORE_GLSL

// Shared 1-bounce diffuse lightmap baker compute shader core.
// Included by LightmapBakeBVH.shader (software 2-level BVH) and
// LightmapBakeRayQuery.shader (Vulkan VK_KHR_ray_query).
// Matches CPU reference math in T_Core/src/Scene/LightmapBake.cpp.

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

const float LM_PI = 3.14159265359;
const float LM_INF = 1e30;

// 96 bytes (std430). World-space receiver triangle positions and vertex normals.
struct LMWorkTriangle
{
    vec4 p0;
    vec4 p1;
    vec4 p2;
    vec4 n0;
    vec4 n1;
    vec4 n2;
};

// 112 bytes (std430). Matches PathTracing::GPUMaterial.
struct LMMaterial
{
    vec4  baseColor;
    vec4  emission;
    float roughness;
    float metallic;
    uint  type;
    uint  flags;
    vec4  tilingOffset;
    uvec4 baseColorTexture;
    vec4 absorptionIOR;
    vec4 scatteringWave;
};

// 64 bytes (std430). Matches LocalLightData / Lighting.glsl Light.
struct LMLight
{
    vec4 directionAmbient;
    vec4 colorIntensity;
    vec4 positionType;
    vec4 params;
};

layout(std430, binding = 0) readonly buffer LMWorkTriBuffer
{
    LMWorkTriangle u_WorkTris[];
};

layout(std430, binding = 1) writeonly buffer LMOutRadianceBuffer
{
    vec4 u_OutRadiance[];
};

layout(std430, binding = 2) readonly buffer LMMaterialBuffer
{
    LMMaterial u_Materials[];
};

layout(std430, binding = 3) readonly buffer LMLightBuffer
{
    LMLight u_Lights[];
};

layout(push_constant) uniform LightmapBakePush
{
    uvec4 info0; // x = totalPoints, y = samplesPerTri, z = intervals, w = raysPerTexel
    uvec4 info1; // x = lightCount, yzw = reserved
} pc;

struct LMHit
{
    float t;
    uint  instance;
    uint  primitive;
    vec2  bary;
};

#ifdef LM_USE_RAY_QUERY

layout(binding = 13) uniform accelerationStructureEXT u_TLAS;

bool LM_IntersectScene(vec3 origin, vec3 dir, float tMax, out LMHit hit)
{
    hit.t = tMax;
    hit.instance = 0u;
    hit.primitive = 0u;
    hit.bary = vec2(0.0);

    rayQueryEXT q;
    rayQueryInitializeEXT(q, u_TLAS, gl_RayFlagsOpaqueEXT, 0xFFu, origin, 0.0, dir, tMax);
    while (rayQueryProceedEXT(q))
    {
    }
    if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionTriangleEXT)
        return false;

    hit.t = rayQueryGetIntersectionTEXT(q, true);
    hit.instance = uint(rayQueryGetIntersectionInstanceIdEXT(q, true));
    hit.primitive = uint(rayQueryGetIntersectionPrimitiveIndexEXT(q, true));
    hit.bary = rayQueryGetIntersectionBarycentricsEXT(q, true);
    return true;
}

bool LM_Occluded(vec3 origin, vec3 dir, float tMax)
{
    rayQueryEXT q;
    rayQueryInitializeEXT(q, u_TLAS,
        gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT,
        0xFFu, origin, 0.0, dir, tMax);
    while (rayQueryProceedEXT(q))
    {
    }
    return rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionNoneEXT;
}

#else

bool LM_IntersectAABB(vec3 o, vec3 invD, vec3 bmin, vec3 bmax, float tMax, out float tEntry)
{
    vec3 t0 = (bmin - o) * invD;
    vec3 t1 = (bmax - o) * invD;
    vec3 lo = min(t0, t1);
    vec3 hi = max(t0, t1);
    float tNear = max(max(lo.x, lo.y), max(lo.z, 0.0));
    float tFar  = min(min(hi.x, hi.y), min(hi.z, tMax));
    tEntry = tNear;
    return tNear <= tFar;
}

bool LM_IntersectTriangle(vec3 o, vec3 d, BVHTriangle tri, float tMax, out float t, out vec2 bary)
{
    vec3 e1 = tri.v1 - tri.v0;
    vec3 e2 = tri.v2 - tri.v0;
    vec3 p = cross(d, e2);
    float det = dot(e1, p);
    t = 0.0;
    bary = vec2(0.0);
    if (!(abs(det) > 1e-20))
        return false;
    float invDet = 1.0 / det;
    vec3 s = o - tri.v0;
    float u = dot(s, p) * invDet;
    if (u < 0.0 || u > 1.0)
        return false;
    vec3 q = cross(s, e1);
    float v = dot(d, q) * invDet;
    if (v < 0.0 || u + v > 1.0)
        return false;
    t = dot(e2, q) * invDet;
    bary = vec2(u, v);
    return t > 0.0 && t < tMax;
}

bool LM_TraverseBLAS(uint instanceIndex, vec3 worldO, vec3 worldD, inout float tMax, inout LMHit hit, bool anyHit)
{
    BVHInstance inst = u_BVHInstances[instanceIndex];
    vec3 o = (inst.worldToObject * vec4(worldO, 1.0)).xyz;
    vec3 d = (inst.worldToObject * vec4(worldD, 0.0)).xyz;
    vec3 invD = 1.0 / d;

    uint base = inst.blasNodeOffset;
    uint stack[BVH_BLAS_STACK_SIZE];
    uint sp = 0u;
    uint node = 0u;
    bool found = false;

    float entry;
    BVHNode root = u_BLASNodes[base];
    if (!LM_IntersectAABB(o, invD, root.aabbMin, root.aabbMax, tMax, entry))
        return false;

    for (;;)
    {
        BVHNode n = u_BLASNodes[base + node];
        if (n.count > 0u)
        {
            for (uint i = 0u; i < n.count; ++i)
            {
                uint prim = n.leftFirst + i;
                float t;
                vec2 bary;
                if (LM_IntersectTriangle(o, d, u_BVHTriangles[inst.triangleOffset + prim], tMax, t, bary))
                {
                    tMax = t;
                    hit.t = t;
                    hit.instance = instanceIndex;
                    hit.primitive = prim;
                    hit.bary = bary;
                    found = true;
                    if (anyHit)
                        return true;
                }
            }
        }
        else
        {
            uint left = n.leftFirst;
            uint right = left + 1u;
            BVHNode ln = u_BLASNodes[base + left];
            BVHNode rn = u_BLASNodes[base + right];
            float tl, tr;
            bool hl = LM_IntersectAABB(o, invD, ln.aabbMin, ln.aabbMax, tMax, tl);
            bool hr = LM_IntersectAABB(o, invD, rn.aabbMin, rn.aabbMax, tMax, tr);
            if (hl && hr)
            {
                if (sp < uint(BVH_BLAS_STACK_SIZE))
                {
                    bool leftNear = tl <= tr;
                    stack[sp++] = leftNear ? right : left;
                    node = leftNear ? left : right;
                    continue;
                }
                return found;
            }
            if (hl) { node = left; continue; }
            if (hr) { node = right; continue; }
        }

        if (sp == 0u)
            break;
        node = stack[--sp];
    }
    return found;
}

bool LM_TraverseScene(vec3 origin, vec3 dir, float tMax, out LMHit hit, bool anyHit)
{
    hit.t = tMax;
    hit.instance = 0u;
    hit.primitive = 0u;
    hit.bary = vec2(0.0);

    vec3 invD = 1.0 / dir;
    uint stack[BVH_TLAS_STACK_SIZE];
    uint sp = 0u;
    uint node = 0u;
    bool found = false;

    float entry;
    BVHNode root = u_TLASNodes[0];
    if (!LM_IntersectAABB(origin, invD, root.aabbMin, root.aabbMax, tMax, entry))
        return false;

    for (;;)
    {
        BVHNode n = u_TLASNodes[node];
        if (n.count > 0u)
        {
            for (uint i = 0u; i < n.count; ++i)
            {
                if (LM_TraverseBLAS(n.leftFirst + i, origin, dir, tMax, hit, anyHit))
                {
                    found = true;
                    if (anyHit)
                        return true;
                }
            }
        }
        else
        {
            uint left = n.leftFirst;
            uint right = left + 1u;
            BVHNode ln = u_TLASNodes[left];
            BVHNode rn = u_TLASNodes[right];
            float tl, tr;
            bool hl = LM_IntersectAABB(origin, invD, ln.aabbMin, ln.aabbMax, tMax, tl);
            bool hr = LM_IntersectAABB(origin, invD, rn.aabbMin, rn.aabbMax, tMax, tr);
            if (hl && hr)
            {
                if (sp < uint(BVH_TLAS_STACK_SIZE))
                {
                    bool leftNear = tl <= tr;
                    stack[sp++] = leftNear ? right : left;
                    node = leftNear ? left : right;
                    continue;
                }
                return found;
            }
            if (hl) { node = left; continue; }
            if (hr) { node = right; continue; }
        }

        if (sp == 0u)
            break;
        node = stack[--sp];
    }
    return found;
}

bool LM_IntersectScene(vec3 origin, vec3 dir, float tMax, out LMHit hit)
{
    return LM_TraverseScene(origin, dir, tMax, hit, false);
}

bool LM_Occluded(vec3 origin, vec3 dir, float tMax)
{
    LMHit hit;
    return LM_TraverseScene(origin, dir, tMax, hit, true);
}

#endif

float LM_OriginBias(vec3 p)
{
    return 0.0001 + 0.000002 * max(max(abs(p.x), abs(p.y)), abs(p.z));
}

vec3 LM_Incident(LMLight light, vec3 p, vec3 n)
{
    int type = int(light.positionType.w);
    vec3 l = -light.directionAmbient.xyz;
    float dist = LM_INF;
    float factor = 1.0;

    if (type != 0)
    {
        vec3 delta = light.positionType.xyz - p;
        dist = length(delta);
        if (dist <= LM_OriginBias(p))
            return vec3(0.0);
        l = delta / dist;
        if (type == 3)
        {
            float area = light.params.z > 0.5
                ? (LM_PI * 0.25 * light.params.x * light.params.x)
                : (light.params.x * light.params.y);
            factor = max(0.0, dot(-l, light.directionAmbient.xyz)) * max(0.0, area) / (dist * dist);
        }
        else
        {
            if (!(dist < light.params.x))
                return vec3(0.0);
            float ratio = dist / light.params.x;
            float r2 = ratio * ratio;
            float f = 1.0 - r2 * r2;
            factor = pow(f * f / (dist * dist + 1.0), max(0.1, light.params.y));
            if (type == 2)
            {
                float inner = clamp(light.params.z, 0.0, 89.0);
                float ci = cos(radians(inner));
                float co = cos(radians(clamp(light.params.w, inner, 89.0)));
                float cone = dot(-l, light.directionAmbient.xyz);
                factor *= (ci - co > 1e-6) ? smoothstep(co, ci, cone) : float(cone >= co);
            }
        }
    }

    factor *= max(0.0, dot(n, l));
    if (!(factor > 0.0))
        return vec3(0.0);

    float bias = LM_OriginBias(p);
    if (LM_Occluded(p + n * bias, l, dist - bias))
        return vec3(0.0);

    return light.colorIntensity.xyz * (factor * light.colorIntensity.w);
}

vec3 LM_Bounce(vec3 p, vec3 n, uint samples, uint lightCount)
{
    vec3 axis = abs(n.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    vec3 tangent = normalize(cross(axis, n));
    vec3 bitangent = cross(n, tangent);
    vec3 sum = vec3(0.0);

    for (uint i = 0u; i < samples; ++i)
    {
        float r2 = (float(i) + 0.5) / float(samples);
        float phi = float(i) * 2.39996323;
        vec3 rayDir = sqrt(r2) * (cos(phi) * tangent + sin(phi) * bitangent)
                    + sqrt(1.0 - r2) * n;
        vec3 origin = p + LM_OriginBias(p) * n;

        LMHit hit;
        if (!LM_IntersectScene(origin, rayDir, LM_INF, hit))
            continue;

        BVHInstance inst = u_BVHInstances[hit.instance];
        uint globalTri = inst.triangleOffset + hit.primitive;
        BVHTriangle tri = u_BVHTriangles[globalTri];
        BVHTriangleAttrib attr = u_BVHTriangleAttribs[globalTri];
        mat3 normalMatrix = transpose(mat3(inst.worldToObject));
        vec3 faceRaw = normalMatrix * cross(tri.v1 - tri.v0, tri.v2 - tri.v0);
        if (!(dot(faceRaw, faceRaw) > 1e-20))
            continue;
        vec3 face = normalize(faceRaw);
        if (dot(face, -rayDir) <= 0.0)
            continue;

        float w0 = 1.0 - hit.bary.x - hit.bary.y;
        vec3 normal = normalMatrix * (attr.n0.xyz * w0 + attr.n1.xyz * hit.bary.x + attr.n2.xyz * hit.bary.y);
        normal = dot(normal, normal) > 1e-12 ? normalize(normal) : face;

        vec3 q = origin + rayDir * hit.t;
        LMMaterial mat = u_Materials[inst.materialIndex];
        vec3 direct = vec3(0.0);
        for (uint li = 0u; li < lightCount; ++li)
            direct += LM_Incident(u_Lights[li], q, normal);

        sum += mat.emission.xyz + direct * mat.baseColor.xyz * ((1.0 - mat.metallic) / LM_PI);
    }

    return sum / float(samples);
}

void main()
{
    uint idx = gl_GlobalInvocationID.x;
    uint totalPoints = pc.info0.x;
    if (idx >= totalPoints)
        return;

    uint samplesPerTri = pc.info0.y;
    uint intervals = pc.info0.z;
    uint raysPerTexel = pc.info0.w;
    uint lightCount = pc.info1.x;

    uint triIdx = idx / samplesPerTri;
    uint pointIdx = idx - triIdx * samplesPerTri;

    uint y = 0u;
    uint rem = pointIdx;
    for (;;)
    {
        uint rowLen = (intervals + 1u) - y;
        if (rem < rowLen)
            break;
        rem -= rowLen;
        y++;
    }
    uint x = rem;

    LMWorkTriangle wt = u_WorkTris[triIdx];
    float u = (float(x) + 0.003) / (float(intervals) + 0.009);
    float v = (float(y) + 0.003) / (float(intervals) + 0.009);
    float w = 1.0 - u - v;

    vec3 pos = wt.p0.xyz * w + wt.p1.xyz * u + wt.p2.xyz * v;
    vec3 normal = wt.n0.xyz * w + wt.n1.xyz * u + wt.n2.xyz * v;
    vec3 face = cross(wt.p1.xyz - wt.p0.xyz, wt.p2.xyz - wt.p0.xyz);
    if (!(dot(normal, normal) > 1e-14))
        normal = face;
    normal = normalize(normal);

    vec3 color = LM_Bounce(pos, normal, raysPerTexel, lightCount);
    u_OutRadiance[idx] = vec4(max(color, vec3(0.0)), 0.0);
}

#endif

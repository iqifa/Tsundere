#ifndef TS_PATH_TRACE_TRACE_RAY_QUERY_GLSL
#define TS_PATH_TRACE_TRACE_RAY_QUERY_GLSL

// 硬件求交适配层：VK_KHR_ray_query 查询 Vulkan TLAS / BLAS。
// 只能从 Vulkan 入口 shader 包含（入口负责 #extension GL_EXT_ray_query）；
// OpenGL 走 SPIRV-Cross 转译，绝不会编译到这里。
#ifndef TS_VULKAN
#error PathTraceTraceRayQuery.glsl is Vulkan-only
#endif

#define BVH_NO_NODE_BUFFERS
#include "PathTraceCommon.glsl"

#ifndef PT_RAY_INSTANCE_MASK
#define PT_RAY_INSTANCE_MASK 0xFFu
#endif

#define PT_BINDING_TLAS 13
layout(binding = PT_BINDING_TLAS) uniform accelerationStructureEXT u_TLAS;

// Ray flags take precedence over the TLAS opaque flag. Only request candidates
// when the GI scene actually has masked materials.
uint PT_QueryFlags()
{
#ifdef TS_SURFEL_TRACE
    if ((u_Geometry.w & 2u) != 0u)
        return gl_RayFlagsNoOpaqueEXT;
#endif
    return gl_RayFlagsOpaqueEXT;
}

#ifdef TS_SURFEL_TRACE
#include "SurfelCoverage.glsl"
#endif
bool PT_IntersectScene(PTRay ray, out PTHit hit)
{
    hit.t = ray.tMax;
    hit.instance = 0u;
    hit.geometry = 0u;
    hit.primitive = 0u;
    hit.bary = vec2(0.0);

    rayQueryEXT q;
    rayQueryInitializeEXT(q, u_TLAS, PT_QueryFlags(), PT_RAY_INSTANCE_MASK,
                          ray.origin, ray.tMin, ray.direction, ray.tMax);
    while (rayQueryProceedEXT(q))
    {
#ifdef TS_SURFEL_TRACE
        if (rayQueryGetIntersectionTypeEXT(q, false) == gl_RayQueryCandidateIntersectionTriangleEXT &&
            PT_Covered(uint(rayQueryGetIntersectionInstanceIdEXT(q, false)),
                uint(rayQueryGetIntersectionPrimitiveIndexEXT(q, false)), rayQueryGetIntersectionBarycentricsEXT(q, false)))
            rayQueryConfirmIntersectionEXT(q);
#endif
    }

    if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionTriangleEXT)
        return false;

    hit.t = rayQueryGetIntersectionTEXT(q, true);
    // instanceIndex = TLAS 实例数组下标 = u_BVHInstances 下标（平铺几何按输入顺序排列）
    hit.instance = uint(rayQueryGetIntersectionInstanceIdEXT(q, true));
    hit.geometry = uint(rayQueryGetIntersectionGeometryIndexEXT(q, true));
    hit.primitive = uint(rayQueryGetIntersectionPrimitiveIndexEXT(q, true));
    hit.bary = rayQueryGetIntersectionBarycentricsEXT(q, true);
    return true;
}

bool PT_Occluded(PTRay ray)
{
    rayQueryEXT q;
    rayQueryInitializeEXT(q, u_TLAS,
        PT_QueryFlags() | gl_RayFlagsTerminateOnFirstHitEXT,
        PT_RAY_INSTANCE_MASK, ray.origin, ray.tMin, ray.direction, ray.tMax);
    while (rayQueryProceedEXT(q))
    {
#ifdef TS_SURFEL_TRACE
        if (rayQueryGetIntersectionTypeEXT(q, false) == gl_RayQueryCandidateIntersectionTriangleEXT &&
            PT_Covered(uint(rayQueryGetIntersectionInstanceIdEXT(q, false)),
                uint(rayQueryGetIntersectionPrimitiveIndexEXT(q, false)), rayQueryGetIntersectionBarycentricsEXT(q, false)))
            rayQueryConfirmIntersectionEXT(q);
#endif
    }
    return rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionNoneEXT;
}

#endif

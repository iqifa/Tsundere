#shader compute
#version 460
#extension GL_EXT_ray_query : require

// GPU Lightmap Baker — Vulkan Hardware Ray Query (VK_KHR_ray_query)
#define LM_USE_RAY_QUERY
#define BVH_NO_NODE_BUFFERS
#include "include/BVH.glsl"
#include "include/LightmapBakeCore.glsl"

#shader compute
#version 460
#extension GL_EXT_ray_query : require
#define TS_SURFEL_TRACE
#define TS_SURFEL_LIGHTCUTS
#include "include/SurfelGIImpl.glsl"

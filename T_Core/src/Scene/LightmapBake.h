#pragma once
#include "Scene/LightmapData.h"
#include <future>

class Scene;
class Mesh;
namespace Lightmap
{
    // Copies ECS inputs on the calling thread. The worker owns CPU data only.
    T_API std::future<std::shared_ptr<Data>> StartBake(Scene& scene, int raysPerTexel, uint32_t cellSize = DefaultCell);
    T_API MemoryStats EstimateBakeMemory(Scene& scene, uint32_t cellSize = DefaultCell);
    T_API uint64_t GeometryHash(const Mesh& mesh);
}

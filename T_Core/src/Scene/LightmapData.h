#pragma once
#include "Core/Core.h"
#include <glm/glm.hpp>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <memory>
#include <vector>

namespace Lightmap
{
    // A right triangle spans (Cell - 3) texel intervals. Its square cell has a
    // one-texel gutter on every side, including the extrapolated hypotenuse.
    constexpr uint32_t MinCell = 4;
    constexpr uint32_t MaxCell = 16;
    constexpr uint32_t Cell = 6;
    constexpr uint32_t DefaultCell = Cell;
    constexpr uint32_t Intervals = Cell - 3;
    constexpr uint64_t MaxTexels = 4 * 1024 * 1024;

    struct Atlas
    {
        uint32_t triangles = 0;
        uint32_t cell = DefaultCell;
        uint64_t geometry = 0;
        glm::mat4 model{1.0f};
        float range = 1.0f;
        std::vector<uint8_t> rgba;
    };

    struct MemoryStats
    {
        uint64_t totalTexels = 0;
        uint64_t cpuBytes = 0;
        uint64_t gpuTextureBytes = 0;
        uint64_t gpuGeometryBytes = 0;
        uint32_t atlasCount = 0;
    };

    using Key = std::pair<uint64_t, uint32_t>; // serialized entity UID, import submesh index
    struct Data
    {
        std::map<Key, Atlas> atlases;
        bool applied = false;
    };

    T_API uint32_t Side(uint32_t triangles, uint32_t cell = DefaultCell);
    T_API glm::vec2 CornerUV(uint32_t triangle, uint32_t corner, uint32_t side, uint32_t cell = DefaultCell);
    T_API MemoryStats ComputeMemoryStats(const Data* data);
    T_API void Write(std::ostream& out, const Data* data);
    T_API std::shared_ptr<Data> Read(std::istream& in);
}

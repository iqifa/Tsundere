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
    // A right triangle spans three texel intervals. Its square cell has a
    // one-texel gutter on every side, including the extrapolated hypotenuse.
    constexpr uint32_t Cell = 6;
    constexpr uint32_t Intervals = Cell - 3;
    constexpr uint64_t MaxTexels = 4 * 1024 * 1024;

    struct Atlas
    {
        uint32_t triangles = 0;
        uint64_t geometry = 0;
        glm::mat4 model{1.0f};
        float range = 1.0f;
        std::vector<uint8_t> rgba;
    };

    using Key = std::pair<uint64_t, uint32_t>; // serialized entity UID, import submesh index
    struct Data
    {
        std::map<Key, Atlas> atlases;
        bool applied = false;
    };

    T_API uint32_t Side(uint32_t triangles);
    T_API glm::vec2 CornerUV(uint32_t triangle, uint32_t corner, uint32_t side);
    T_API void Write(std::ostream& out, const Data* data);
    T_API std::shared_ptr<Data> Read(std::istream& in);
}

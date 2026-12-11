#include "Scene/LightmapData.h"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <istream>
#include <ostream>
#include <stdexcept>
#include <string>

namespace Lightmap
{
    uint32_t Side(uint32_t triangles, uint32_t cell)
    {
        const uint32_t c = std::clamp(cell, MinCell, MaxCell);
        return c * static_cast<uint32_t>(std::ceil(std::sqrt(static_cast<double>(triangles))));
    }

    glm::vec2 CornerUV(uint32_t triangle, uint32_t corner, uint32_t side, uint32_t cell)
    {
        const uint32_t c = std::clamp(cell, MinCell, MaxCell);
        const uint32_t intervals = c - 3;
        const uint32_t columns = side / c;
        const glm::vec2 origin(triangle % columns * c, triangle / columns * c);
        return (origin + glm::vec2(1.5f) +
            glm::vec2(corner == 1 ? intervals : 0, corner == 2 ? intervals : 0)) / float(side);
    }

    MemoryStats ComputeMemoryStats(const Data* data)
    {
        MemoryStats stats{};
        if (!data) return stats;
        // Expanded per-triangle vertex (vec3 pos + vec2 atlasUV + vec2 matUV = 28B) + uint32 index (4B) = 32B/vert.
        constexpr uint64_t kGpuBytesPerTriangle = 3ull * (sizeof(glm::vec3) + 2 * sizeof(glm::vec2) + sizeof(uint32_t));
        stats.atlasCount = static_cast<uint32_t>(data->atlases.size());
        for (const auto& [key, a] : data->atlases)
        {
            const uint32_t c = std::clamp(a.cell ? a.cell : DefaultCell, MinCell, MaxCell);
            const uint64_t side = Side(a.triangles, c);
            const uint64_t texels = side * side;
            stats.totalTexels += texels;
            stats.cpuBytes += a.rgba.size();
            stats.gpuTextureBytes += texels * 4ull;
            stats.gpuGeometryBytes += static_cast<uint64_t>(a.triangles) * kGpuBytesPerTriangle;
        }
        return stats;
    }

    void Write(std::ostream& out, const Data* data)
    {
        static constexpr char hex[] = "0123456789abcdef";
        out << "Lightmap: " << (data && data->applied) << ' ' << (data ? data->atlases.size() : 0) << '\n';
        if (!data) return;
        for (const auto& [key, a] : data->atlases)
        {
            const uint32_t c = std::clamp(a.cell ? a.cell : DefaultCell, MinCell, MaxCell);
            if (c == DefaultCell)
                out << "Atlas: " << key.first << ' ' << key.second << ' ' << a.triangles
                    << ' ' << a.geometry << ' ' << a.range;
            else
                out << "Atlas2: " << key.first << ' ' << key.second << ' ' << a.triangles
                    << ' ' << c << ' ' << a.geometry << ' ' << a.range;
            for (int col = 0; col < 4; ++col)
                for (int row = 0; row < 4; ++row) out << ' ' << a.model[col][row];
            out << '\n';
            for (auto byte : a.rgba) { out.put(hex[byte >> 4]); out.put(hex[byte & 15]); }
            out << '\n';
        }
    }

    std::shared_ptr<Data> Read(std::istream& in)
    {
        auto data = std::make_shared<Data>();
        std::string field;
        uint64_t count = 0, total = 0;
        if (!(in >> field >> data->applied >> count) || field != "Lightmap:" || count > MaxTexels / (MinCell * MinCell))
            throw std::runtime_error("Invalid scene lightmap header");
        auto nibble = [&]() {
            int ch = in.get();
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
            throw std::runtime_error("Invalid scene lightmap pixels");
        };
        for (uint64_t i = 0; i < count; ++i)
        {
            Key key;
            Atlas a;
            if (!(in >> field) || (field != "Atlas:" && field != "Atlas2:"))
                throw std::runtime_error("Invalid scene lightmap atlas");
            if (field == "Atlas2:")
            {
                if (!(in >> key.first >> key.second >> a.triangles >> a.cell >> a.geometry >> a.range) ||
                    a.cell < MinCell || a.cell > MaxCell)
                    throw std::runtime_error("Invalid scene lightmap atlas");
            }
            else
            {
                a.cell = DefaultCell;
                if (!(in >> key.first >> key.second >> a.triangles >> a.geometry >> a.range))
                    throw std::runtime_error("Invalid scene lightmap atlas");
            }
            if (!a.triangles || !(a.range > 0) || !std::isfinite(a.range))
                throw std::runtime_error("Invalid scene lightmap atlas");
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r)
                    if (!(in >> a.model[c][r]) || !std::isfinite(a.model[c][r]))
                        throw std::runtime_error("Invalid lightmap transform");
            const uint64_t side = Side(a.triangles, a.cell);
            total += side * side;
            if (total > MaxTexels) throw std::runtime_error("Scene lightmap exceeds texel budget");
            a.rgba.resize(static_cast<size_t>(side * side * 4));
            in >> std::ws;
            for (auto& byte : a.rgba)
            {
                const int high = nibble();
                byte = static_cast<uint8_t>(high * 16 + nibble());
            }
            if (!data->atlases.emplace(key, std::move(a)).second)
                throw std::runtime_error("Duplicate scene lightmap atlas");
        }
        return count ? data : nullptr;
    }
}

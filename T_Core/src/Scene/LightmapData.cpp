#include "Scene/LightmapData.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <istream>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace Lightmap
{
    namespace
    {
        // Two hexadecimal characters per serialized RGBA byte.
        constexpr size_t HexBlockSize = 32 * 1024;
        // Guard against corrupt/malicious headers without capping legitimate scenes.
        constexpr uint64_t MaxSerializedAtlases = 1ull << 20;

        constexpr char kBinaryMagic[4] = { 'T', 'L', 'M', '1' };
        constexpr uint32_t kBinaryVersion = 1u;

        struct BinaryHeader
        {
            char magic[4];
            uint32_t version;
            uint32_t applied;
            uint32_t atlasCount;
        };
        static_assert(sizeof(BinaryHeader) == 16 && offsetof(BinaryHeader, applied) == 8);

        struct BinaryAtlasHeader
        {
            uint64_t entityUID;
            uint32_t submeshIndex;
            uint32_t triangles;
            uint32_t cell;
            uint32_t reserved;
            uint64_t geometry;
            float range;
            float model[16];
            uint32_t pad;
        };
        static_assert(sizeof(BinaryAtlasHeader) == 104);

        StreamingConfig g_StreamingConfig{};
        StreamingStats g_StreamingStats{};

        bool SaveBinaryInternal(
            const std::string& path,
            const Data* data,
            std::vector<std::pair<Key, std::pair<uint64_t, uint64_t>>>* outOffsets,
            std::string& error)
        {
            try
            {
                if (path.empty())
                    throw std::runtime_error("Lightmap file path is empty");
                if (!data || data->atlases.empty())
                    throw std::runtime_error("No baked lightmap data to save");

                const std::filesystem::path target = std::filesystem::absolute(path);
                if (target.has_parent_path())
                {
                    std::error_code ec;
                    std::filesystem::create_directories(target.parent_path(), ec);
                }

                // If any atlas is currently paged out to disk, stream its raw pixels from data->filePath.
                std::ifstream sourceStream;
                const auto ensureSourceOpen = [&]() -> std::ifstream& {
                    if (!sourceStream.is_open())
                    {
                        if (data->filePath.empty())
                            throw std::runtime_error("Paged-out lightmap atlas has no source file");
                        sourceStream.open(data->filePath, std::ios::binary);
                        if (!sourceStream)
                            throw std::runtime_error("Cannot open source lightmap file: " + data->filePath);
                    }
                    return sourceStream;
                };

                static std::atomic<uint64_t> s_TempCounter{ 0 };
                const uint64_t suffix = static_cast<uint64_t>(
                    std::chrono::steady_clock::now().time_since_epoch().count()) ^
                    (s_TempCounter.fetch_add(1, std::memory_order_relaxed) << 16);
                std::filesystem::path temporary = target;
                temporary += "." + std::to_string(suffix) + ".tmp";

                std::vector<std::pair<Key, std::pair<uint64_t, uint64_t>>> recorded;
                if (outOffsets)
                    recorded.reserve(data->atlases.size());

                try
                {
                    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
                    if (!out)
                        throw std::runtime_error("Cannot open lightmap file for writing");

                    BinaryHeader header{};
                    std::memcpy(header.magic, kBinaryMagic, sizeof(kBinaryMagic));
                    header.version = kBinaryVersion;
                    header.applied = data->applied ? 1u : 0u;
                    header.atlasCount = static_cast<uint32_t>(data->atlases.size());
                    out.write(reinterpret_cast<const char*>(&header), sizeof(header));
                    uint64_t cursor = sizeof(header);

                    std::vector<char> copyBuf;
                    for (const auto& [key, a] : data->atlases)
                    {
                        const uint32_t c = std::clamp(a.cell ? a.cell : DefaultCell, MinCell, MaxCell);
                        const uint64_t side = Side(a.triangles, c);
                        const uint64_t expectedBytes = side * side * 4ull;
                        if (side == 0 || side > MaxAtlasSide)
                            throw std::runtime_error("Invalid lightmap atlas dimensions");

                        BinaryAtlasHeader ah{};
                        ah.entityUID = key.first;
                        ah.submeshIndex = key.second;
                        ah.triangles = a.triangles;
                        ah.cell = c;
                        ah.reserved = 0;
                        ah.geometry = a.geometry;
                        ah.range = a.range;
                        for (int col = 0; col < 4; ++col)
                            for (int row = 0; row < 4; ++row)
                                ah.model[col * 4 + row] = a.model[col][row];
                        ah.pad = 0;

                        out.write(reinterpret_cast<const char*>(&ah), sizeof(ah));
                        cursor += sizeof(ah);
                        const uint64_t pixelOffset = cursor;

                        if (a.rgba.size() == expectedBytes)
                        {
                            if (expectedBytes > 0)
                                out.write(reinterpret_cast<const char*>(a.rgba.data()), static_cast<std::streamsize>(expectedBytes));
                        }
                        else if (a.IsDiskBacked() && a.pixelBytes == expectedBytes)
                        {
                            auto& src = ensureSourceOpen();
                            src.clear();
                            src.seekg(static_cast<std::streamoff>(a.fileOffset), std::ios::beg);
                            if (copyBuf.empty())
                                copyBuf.resize(256 * 1024);
                            uint64_t remaining = expectedBytes;
                            while (remaining > 0)
                            {
                                const size_t chunk = static_cast<size_t>(std::min<uint64_t>(remaining, copyBuf.size()));
                                if (!src.read(copyBuf.data(), static_cast<std::streamsize>(chunk)))
                                    throw std::runtime_error("Cannot read paged-out lightmap pixels from source file");
                                out.write(copyBuf.data(), static_cast<std::streamsize>(chunk));
                                remaining -= chunk;
                            }
                        }
                        else
                        {
                            throw std::runtime_error("Invalid lightmap atlas pixel size");
                        }

                        if (!out)
                            throw std::runtime_error("Cannot write lightmap pixels");
                        cursor += expectedBytes;
                        if (outOffsets)
                            recorded.push_back({ key, { pixelOffset, expectedBytes } });
                    }

                    out.close();
                    if (!out)
                        throw std::runtime_error("Cannot flush lightmap file");
                    if (sourceStream.is_open())
                        sourceStream.close();

#ifdef _WIN32
                    if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                        throw std::runtime_error("Cannot replace lightmap file");
#else
                    std::filesystem::rename(temporary, target);
#endif
                }
                catch (...)
                {
                    if (sourceStream.is_open())
                        sourceStream.close();
                    std::error_code ignored;
                    std::filesystem::remove(temporary, ignored);
                    throw;
                }

                if (outOffsets)
                    *outOffsets = std::move(recorded);
                error.clear();
                return true;
            }
            catch (const std::exception& e)
            {
                error = e.what();
                return false;
            }
        }

        int HexDigit(char ch)
        {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
            throw std::runtime_error("Invalid scene lightmap pixels");
        }
    }

    uint32_t Side(uint32_t triangles, uint32_t cell)
    {
        const uint32_t c = std::clamp(cell, MinCell, MaxCell);
        const uint64_t grid = static_cast<uint64_t>(std::ceil(std::sqrt(static_cast<double>(triangles))));
        const uint64_t side = static_cast<uint64_t>(c) * grid;
        return side > std::numeric_limits<uint32_t>::max() ? 0u : static_cast<uint32_t>(side);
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
            const uint64_t fullPixelBytes = texels * 4ull;
            stats.totalTexels += texels;
            stats.cpuBytes += a.rgba.size();
            if (!a.rgba.empty())
                stats.residentCpuAtlases += 1;
            stats.gpuTextureBytes += fullPixelBytes;
            stats.gpuGeometryBytes += static_cast<uint64_t>(a.triangles) * kGpuBytesPerTriangle;
            stats.diskBytes += sizeof(BinaryAtlasHeader) + fullPixelBytes;
            stats.totalTriangles += a.triangles;
            stats.maxAtlasSide = std::max(stats.maxAtlasSide, static_cast<uint32_t>(side));
        }
        if (stats.atlasCount > 0)
            stats.diskBytes += sizeof(BinaryHeader);
        return stats;
    }

    void Write(std::ostream& out, const Data* data)
    {
        static constexpr char hex[] = "0123456789abcdef";
        char block[HexBlockSize];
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
            for (size_t offset = 0; offset < a.rgba.size();)
            {
                const size_t bytes = std::min(a.rgba.size() - offset, sizeof(block) / 2);
                for (size_t i = 0; i < bytes; ++i)
                {
                    const uint8_t value = a.rgba[offset + i];
                    block[i * 2] = hex[value >> 4];
                    block[i * 2 + 1] = hex[value & 15];
                }
                if (!out.write(block, static_cast<std::streamsize>(bytes * 2)))
                    throw std::runtime_error("Cannot write scene lightmap pixels");
                offset += bytes;
            }
            out << '\n';
        }
    }

    std::shared_ptr<Data> Read(std::istream& in)
    {
        auto data = std::make_shared<Data>();
        std::string field;
        uint64_t count = 0;
        if (!(in >> field >> data->applied >> count) || field != "Lightmap:" || count > MaxSerializedAtlases)
            throw std::runtime_error("Invalid scene lightmap header");
        char block[HexBlockSize];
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
            if (side == 0 || side > MaxAtlasSide)
                throw std::runtime_error("Invalid scene lightmap atlas dimensions");
            const uint64_t byteCount = side * side * 4ull;
            if (byteCount > std::numeric_limits<size_t>::max())
                throw std::runtime_error("Scene lightmap atlas exceeds addressable memory");
            a.pixelBytes = byteCount;
            a.rgba.resize(static_cast<size_t>(byteCount));
            in >> std::ws;
            for (size_t offset = 0; offset < a.rgba.size();)
            {
                const size_t bytes = std::min(a.rgba.size() - offset, sizeof(block) / 2);
                if (!in.read(block, static_cast<std::streamsize>(bytes * 2)))
                    throw std::runtime_error("Invalid scene lightmap pixels");
                for (size_t i = 0; i < bytes; ++i)
                    a.rgba[offset + i] = static_cast<uint8_t>(HexDigit(block[i * 2]) * 16 + HexDigit(block[i * 2 + 1]));
                offset += bytes;
            }
            if (!data->atlases.emplace(key, std::move(a)).second)
                throw std::runtime_error("Duplicate scene lightmap atlas");
        }
        return count ? data : nullptr;
    }

    std::string DefaultSidecarPath(const std::string& scenePath)
    {
        if (scenePath.empty())
            return {};
        std::filesystem::path p(scenePath);
        p.replace_extension(".tlightmap");
        return p.string();
    }

    bool SaveToFile(const std::string& path, const Data* data, std::string& error)
    {
        return SaveBinaryInternal(path, data, nullptr, error);
    }

    bool SaveAndBindFile(const std::string& path, Data& data, std::string& error)
    {
        std::vector<std::pair<Key, std::pair<uint64_t, uint64_t>>> offsets;
        if (!SaveBinaryInternal(path, &data, &offsets, error))
            return false;
        data.filePath = std::filesystem::absolute(path).string();
        for (const auto& [key, span] : offsets)
        {
            auto it = data.atlases.find(key);
            if (it != data.atlases.end())
            {
                it->second.fileOffset = span.first;
                it->second.pixelBytes = span.second;
            }
        }
        if (g_StreamingConfig.enabled)
        {
            const uint64_t cpuBudgetBytes = static_cast<uint64_t>(std::max(g_StreamingConfig.cpuBudgetMB, 1u)) * 1024ull * 1024ull;
            TrimCpuCache(data, cpuBudgetBytes);
        }
        return true;
    }

    std::shared_ptr<Data> LoadFromFile(const std::string& path, std::string& error, bool forceLazy)
    {
        try
        {
            if (path.empty())
                throw std::runtime_error("Lightmap file path is empty");
            const std::filesystem::path absPath = std::filesystem::absolute(path);
            std::error_code sizeEc;
            const uint64_t fileSize = std::filesystem::file_size(absPath, sizeEc);

            std::ifstream in(absPath, std::ios::binary);
            if (!in)
                throw std::runtime_error("Cannot open lightmap file: " + path);

            BinaryHeader header{};
            if (!in.read(reinterpret_cast<char*>(&header), sizeof(header)))
                throw std::runtime_error("Truncated lightmap file header");
            if (std::memcmp(header.magic, kBinaryMagic, sizeof(kBinaryMagic)) != 0)
                throw std::runtime_error("Unrecognized lightmap file format");
            if (header.version != kBinaryVersion)
                throw std::runtime_error("Unsupported lightmap file version: " + std::to_string(header.version));
            if (header.atlasCount > MaxSerializedAtlases)
                throw std::runtime_error("Invalid lightmap atlas count");

            // Automatically open in lazy metadata-only mode when streaming is enabled and the file
            // exceeds the CPU RAM budget, avoiding multi-hundred-MB spikes on scene load.
            const uint64_t cpuBudgetBytes = static_cast<uint64_t>(std::max(g_StreamingConfig.cpuBudgetMB, 1u)) * 1024ull * 1024ull;
            const bool lazyPixels = forceLazy ||
                (g_StreamingConfig.enabled && !sizeEc && fileSize > cpuBudgetBytes);

            auto data = std::make_shared<Data>();
            data->applied = (header.applied != 0);
            data->filePath = absPath.string();

            uint64_t cursor = sizeof(header);
            for (uint32_t i = 0; i < header.atlasCount; ++i)
            {
                BinaryAtlasHeader ah{};
                if (!in.read(reinterpret_cast<char*>(&ah), sizeof(ah)))
                    throw std::runtime_error("Truncated lightmap atlas header");
                cursor += sizeof(ah);
                if (ah.cell < MinCell || ah.cell > MaxCell || ah.triangles == 0 ||
                    !(ah.range > 0.0f) || !std::isfinite(ah.range))
                    throw std::runtime_error("Invalid lightmap atlas metadata");

                Atlas a;
                a.triangles = ah.triangles;
                a.cell = ah.cell;
                a.geometry = ah.geometry;
                a.range = ah.range;
                for (int col = 0; col < 4; ++col)
                {
                    for (int row = 0; row < 4; ++row)
                    {
                        const float v = ah.model[col * 4 + row];
                        if (!std::isfinite(v))
                            throw std::runtime_error("Invalid lightmap atlas transform");
                        a.model[col][row] = v;
                    }
                }

                const uint64_t side = Side(a.triangles, a.cell);
                if (side == 0 || side > MaxAtlasSide)
                    throw std::runtime_error("Invalid lightmap atlas dimensions");
                const uint64_t byteCount = side * side * 4ull;
                if (byteCount > std::numeric_limits<size_t>::max())
                    throw std::runtime_error("Lightmap atlas exceeds addressable memory");

                a.fileOffset = cursor;
                a.pixelBytes = byteCount;
                if (!sizeEc && cursor + byteCount > fileSize)
                    throw std::runtime_error("Truncated lightmap atlas pixels");

                if (lazyPixels)
                {
                    in.seekg(static_cast<std::streamoff>(byteCount), std::ios::cur);
                    if (!in)
                        throw std::runtime_error("Truncated lightmap atlas pixels");
                }
                else
                {
                    a.rgba.resize(static_cast<size_t>(byteCount));
                    if (!in.read(reinterpret_cast<char*>(a.rgba.data()), static_cast<std::streamsize>(byteCount)))
                        throw std::runtime_error("Truncated lightmap atlas pixels");
                    a.cpuLastUsedTick = ++data->cpuAccessTick;
                }
                cursor += byteCount;

                const Key key{ ah.entityUID, ah.submeshIndex };
                if (!data->atlases.emplace(key, std::move(a)).second)
                    throw std::runtime_error("Duplicate lightmap atlas entry");
            }

            error.clear();
            return header.atlasCount ? data : nullptr;
        }
        catch (const std::exception& e)
        {
            error = e.what();
            return nullptr;
        }
    }

    StreamingConfig& GetStreamingConfig() { return g_StreamingConfig; }
    StreamingStats& GetStreamingStats() { return g_StreamingStats; }
    void ResetStreamingStats() { g_StreamingStats = StreamingStats{}; }

    bool EnsurePixelsLoaded(Data& data, const Key& key)
    {
        auto it = data.atlases.find(key);
        if (it == data.atlases.end())
            return false;
        Atlas& a = it->second;
        a.cpuLastUsedTick = ++data.cpuAccessTick;
        if (a.IsPixelsResident())
            return true;
        if (!a.IsDiskBacked() || data.filePath.empty())
            return false;

        std::ifstream in(data.filePath, std::ios::binary);
        if (!in)
            return false;
        in.seekg(static_cast<std::streamoff>(a.fileOffset), std::ios::beg);
        if (!in)
            return false;
        std::vector<uint8_t> pixels(static_cast<size_t>(a.pixelBytes));
        if (!in.read(reinterpret_cast<char*>(pixels.data()), static_cast<std::streamsize>(a.pixelBytes)))
            return false;
        a.rgba = std::move(pixels);
        g_StreamingStats.cpuDiskReads += 1;
        g_StreamingStats.cpuDiskBytesRead += a.pixelBytes;
        return true;
    }

    uint32_t TrimCpuCache(Data& data, uint64_t maxBytes, const Key* pinnedKey)
    {
        uint64_t resident = 0;
        for (const auto& [k, a] : data.atlases)
            resident += a.rgba.size();
        if (resident <= maxBytes)
            return 0;

        uint32_t evicted = 0;
        while (resident > maxBytes)
        {
            auto victim = data.atlases.end();
            uint64_t oldestTick = std::numeric_limits<uint64_t>::max();
            for (auto it = data.atlases.begin(); it != data.atlases.end(); ++it)
            {
                if (pinnedKey && it->first == *pinnedKey)
                    continue;
                if (it->second.rgba.empty() || !it->second.IsDiskBacked())
                    continue;
                if (it->second.cpuLastUsedTick < oldestTick)
                {
                    oldestTick = it->second.cpuLastUsedTick;
                    victim = it;
                }
            }
            if (victim == data.atlases.end())
                break;
            resident -= victim->second.rgba.size();
            std::vector<uint8_t>().swap(victim->second.rgba);
            ++evicted;
            g_StreamingStats.cpuEvictions += 1;
        }
        return evicted;
    }

    bool UpdateAppliedFlagInFile(const std::string& path, bool applied)
    {
        if (path.empty())
            return false;
        std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
        if (!file)
            return false;
        BinaryHeader header{};
        if (!file.read(reinterpret_cast<char*>(&header), sizeof(header)))
            return false;
        if (std::memcmp(header.magic, kBinaryMagic, sizeof(kBinaryMagic)) != 0 || header.version != kBinaryVersion)
            return false;
        const uint32_t flag = applied ? 1u : 0u;
        file.seekp(static_cast<std::streamoff>(offsetof(BinaryHeader, applied)), std::ios::beg);
        file.write(reinterpret_cast<const char*>(&flag), sizeof(flag));
        file.flush();
        return bool(file);
    }
}

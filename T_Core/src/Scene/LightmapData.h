#pragma once
#include "Core/Core.h"
#include <glm/glm.hpp>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <memory>
#include <string>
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
    constexpr uint32_t MaxAtlasSide = 32768;
    constexpr uint64_t DefaultTexelBudget = 64ull * 1000 * 1000;
    constexpr uint64_t MaxTexels = 4 * 1024 * 1024; // legacy soft reference (no longer hard-enforced)

    struct Atlas
    {
        uint32_t triangles = 0;
        uint32_t cell = DefaultCell;
        uint64_t geometry = 0;
        glm::mat4 model{1.0f};
        float range = 1.0f;
        std::vector<uint8_t> rgba;
        uint64_t fileOffset = 0;      // raw RGBA byte offset in Data::filePath (0 = not disk-backed)
        uint64_t pixelBytes = 0;      // expected RGBA byte size (side * side * 4)
        uint64_t cpuLastUsedTick = 0; // monotonic access tick for CPU LRU eviction

        bool IsPixelsResident() const
        {
            const uint64_t expected = pixelBytes ? pixelBytes : static_cast<uint64_t>(rgba.size());
            return expected > 0 && rgba.size() == expected;
        }
        bool IsDiskBacked() const { return fileOffset > 0 && pixelBytes > 0; }
    };

    struct MemoryStats
    {
        uint64_t totalTexels = 0;
        uint64_t cpuBytes = 0;
        uint64_t gpuTextureBytes = 0;
        uint64_t gpuGeometryBytes = 0;
        uint64_t diskBytes = 0;
        uint64_t totalTriangles = 0;
        uint32_t maxAtlasSide = 0;
        uint32_t atlasCount = 0;
        uint32_t residentCpuAtlases = 0;
    };

    struct StreamingConfig
    {
        bool enabled = true;
        bool frustumCulling = true;
        uint32_t gpuBudgetMB = 64;
        uint32_t cpuBudgetMB = 64;
        uint32_t maxResidentAtlases = 256; // keeps descriptor count safely within pool limits
        uint32_t maxUploadsPerFrame = 8;
        uint32_t maxUploadMBPerFrame = 16;
    };

    struct StreamingPassStats
    {
        uint32_t visibleAtlases = 0;
        uint32_t culledAtlases = 0;
        uint32_t residentGpuAtlases = 0;
        uint32_t retiredGpuAtlases = 0;
        uint32_t uploadsLastFrame = 0;
        uint32_t pendingUploads = 0;
        uint64_t residentGpuBytes = 0;
        uint64_t gpuEvictions = 0;
    };

    struct StreamingStats
    {
        StreamingPassStats passes[2]{}; // 0 = GBuffer/Deferred, 1 = Forward
        uint64_t cpuDiskReads = 0;
        uint64_t cpuDiskBytesRead = 0;
        uint64_t cpuEvictions = 0;

        uint32_t TotalVisible() const { return passes[0].visibleAtlases + passes[1].visibleAtlases; }
        uint32_t TotalCulled() const { return passes[0].culledAtlases + passes[1].culledAtlases; }
        uint32_t TotalResidentGpuAtlases() const { return passes[0].residentGpuAtlases + passes[1].residentGpuAtlases; }
        uint32_t TotalRetiredGpuAtlases() const { return passes[0].retiredGpuAtlases + passes[1].retiredGpuAtlases; }
        uint32_t TotalUploadsLastFrame() const { return passes[0].uploadsLastFrame + passes[1].uploadsLastFrame; }
        uint32_t TotalPendingUploads() const { return passes[0].pendingUploads + passes[1].pendingUploads; }
        uint64_t TotalResidentGpuBytes() const { return passes[0].residentGpuBytes + passes[1].residentGpuBytes; }
        uint64_t TotalGpuEvictions() const { return passes[0].gpuEvictions + passes[1].gpuEvictions; }
    };

    using Key = std::pair<uint64_t, uint32_t>; // serialized entity UID, import submesh index
    struct Data
    {
        std::map<Key, Atlas> atlases;
        bool applied = false;
        std::string filePath; // local .tlightmap path when saved/loaded on disk
        uint64_t cpuAccessTick = 0;
    };

    T_API uint32_t Side(uint32_t triangles, uint32_t cell = DefaultCell);
    T_API glm::vec2 CornerUV(uint32_t triangle, uint32_t corner, uint32_t side, uint32_t cell = DefaultCell);
    T_API MemoryStats ComputeMemoryStats(const Data* data);
    // Legacy text/hex stream serialization (used by scene format v8).
    T_API void Write(std::ostream& out, const Data* data);
    T_API std::shared_ptr<Data> Read(std::istream& in);

    // Compact binary .tlightmap file persistence (TLM1 format).
    T_API std::string DefaultSidecarPath(const std::string& scenePath);
    T_API bool SaveToFile(const std::string& path, const Data* data, std::string& error);
    // Saves to disk and updates data.filePath + each atlas's disk offset so CPU LRU can evict/reload pixels.
    T_API bool SaveAndBindFile(const std::string& path, Data& data, std::string& error);
    // If lazyPixels is true (or file exceeds CPU streaming budget when streaming is enabled),
    // reads only headers and streams raw pixels on demand via EnsurePixelsLoaded().
    T_API std::shared_ptr<Data> LoadFromFile(const std::string& path, std::string& error, bool forceLazy = false);
    // Patches only the 4-byte applied flag in an existing .tlightmap header without rewriting pixels.
    T_API bool UpdateAppliedFlagInFile(const std::string& path, bool applied);

    // Dual-tier LRU streaming API (CPU RAM cache + shared GPU streaming config/telemetry).
    T_API StreamingConfig& GetStreamingConfig();
    T_API StreamingStats& GetStreamingStats();
    T_API void ResetStreamingStats();
    // Ensures the atlas's RGBA pixels are resident in CPU RAM (loads from .tlightmap if paged out).
    T_API bool EnsurePixelsLoaded(Data& data, const Key& key);
    // Evicts least-recently-used disk-backed atlases from CPU RAM until resident CPU bytes <= maxBytes.
    T_API uint32_t TrimCpuCache(Data& data, uint64_t maxBytes, const Key* pinnedKey = nullptr);
}

#pragma once
#include "Scene/LightmapData.h"
#include <algorithm>
#include <atomic>
#include <future>
#include <memory>
#include <string>

class Scene;
class Mesh;
class RHICommandBuffer;
namespace Lightmap
{
    enum class BakeStage : uint32_t
    {
        Idle = 0,
        BuildingBVH,
        Baking,
        Finished,
        Cancelled,
        Failed
    };

    struct BakeProgress
    {
        std::atomic<uint32_t> stage{ static_cast<uint32_t>(BakeStage::Idle) };
        std::atomic<uint32_t> completedAtlases{ 0 };
        std::atomic<uint32_t> totalAtlases{ 0 };
        std::atomic<uint64_t> completedTriangles{ 0 };
        std::atomic<uint64_t> totalTriangles{ 0 };
        std::atomic<bool> cancelRequested{ false };

        void RequestCancel() { cancelRequested.store(true, std::memory_order_relaxed); }
        bool IsCancelRequested() const { return cancelRequested.load(std::memory_order_relaxed); }
        BakeStage GetStage() const { return static_cast<BakeStage>(stage.load(std::memory_order_acquire)); }

        float Fraction() const
        {
            const uint64_t total = totalTriangles.load(std::memory_order_relaxed);
            if (total == 0) return 0.0f;
            const uint64_t done = completedTriangles.load(std::memory_order_relaxed);
            return std::clamp(static_cast<float>(static_cast<double>(done) / static_cast<double>(total)), 0.0f, 1.0f);
        }
    };

    // Copies ECS inputs on the calling thread. The worker owns CPU data only.
    // maxTexels == 0 disables the hard texel limit.
    T_API std::future<std::shared_ptr<Data>> StartBake(
        Scene& scene,
        int raysPerTexel,
        uint32_t cellSize = DefaultCell,
        uint64_t maxTexels = 0,
        std::shared_ptr<BakeProgress> progress = nullptr);

    // Chunked GPU lightmap baker (Vulkan VK_KHR_ray_query with automatic
    // Software Compute BVH fallback on OpenGL / non-RT GPUs).
    // Call Create() and Step() on the render thread outside an active render pass.
    class GpuBakeSession
    {
    public:
        T_API static std::unique_ptr<GpuBakeSession> Create(
            Scene& scene,
            int raysPerTexel,
            uint32_t cellSize = DefaultCell,
            uint64_t maxTexels = 0,
            std::shared_ptr<BakeProgress> progress = nullptr);

        T_API ~GpuBakeSession();
        GpuBakeSession(const GpuBakeSession&) = delete;
        GpuBakeSession& operator=(const GpuBakeSession&) = delete;

        // Dispatches one bounded GPU chunk (and reads back the previous chunk).
        // Returns true while more GPU work remains; returns false when finished, cancelled, or failed.
        T_API bool Step(RHICommandBuffer& cmd);
        T_API void Cancel();

        T_API bool IsDone() const;
        T_API bool IsCancelled() const;
        T_API bool UsingHardwareRayQuery() const;
        T_API const std::string& GetBackendName() const;
        T_API const std::string& GetError() const;
        T_API std::shared_ptr<Data> TakeResult();

    private:
        struct Impl;
        std::unique_ptr<Impl> m_Impl;
        explicit GpuBakeSession(std::unique_ptr<Impl> impl);
    };

    T_API MemoryStats EstimateBakeMemory(Scene& scene, uint32_t cellSize = DefaultCell);
    T_API uint64_t GeometryHash(const Mesh& mesh);
}

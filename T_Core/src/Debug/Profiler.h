#pragma once

#include "Core/Core.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Engine {

	struct T_API ProfileScopeSample
	{
		std::string name;
		double startOffsetMs = 0.0;
		double durationMs = 0.0;
		double selfMs = 0.0;
		uint32_t depth = 0;
		int32_t parentIndex = -1;
	};

	struct T_API GpuPassSample
	{
		std::string name;
		std::string group;
		bool freshGpu = false;
		double gpuMs = -1.0; // -1.0 when query result is not yet available or unsupported
		double cpuMs = 0.0;
		uint32_t drawCalls = 0;
		uint32_t dispatchCalls = 0;
		uint64_t triangles = 0;
	};

	struct T_API RenderStats
	{
		uint32_t drawCalls = 0;
		uint32_t indexedDrawCalls = 0;
		uint32_t dispatchCalls = 0;
		uint64_t vertices = 0;
		uint64_t triangles = 0;
	};

	struct T_API MemoryStats
	{
		// Process CPU memory (Windows Working Set)
		uint64_t processWorkingSetBytes = 0;

		// VulkanMemoryPool sub-allocator stats (Vulkan backend)
		bool vramPoolAvailable = false;
		uint32_t poolBlockCount = 0;
		uint32_t poolDedicatedBlockCount = 0;
		uint32_t poolAllocationCount = 0;
		uint64_t poolAllocatedBytes = 0;
		uint64_t poolUsedBytes = 0;

		// Driver-reported VRAM stats (e.g. GL_NVX_gpu_memory_info)
		bool gpuMemoryInfoAvailable = false;
		uint64_t gpuTotalBytes = 0;
		uint64_t gpuAvailableBytes = 0;
	};

	struct T_API ProfileFrameData
	{
		uint64_t frameIndex = 0;
		double frameTimeMs = 0.0;
		double fps = 0.0;
		double totalGpuPassMs = 0.0;
		std::vector<ProfileScopeSample> cpuScopes;
		std::vector<GpuPassSample> gpuPasses;
		RenderStats renderStats;
		MemoryStats memoryStats;
	};

	class T_API Profiler
	{
	public:
		static constexpr size_t kHistoryCapacity = 240;

		static void BeginFrame();
		static void EndFrame();

		static void SetEnabled(bool enabled);
		static bool IsEnabled();

		static void SetPaused(bool paused);
		static bool IsPaused();

		static void ClearHistory();

		// Hierarchical CPU scope timing (main-thread scoped)
		static void BeginScope(const char* name);
		static void EndScope();

		// Per-pass GPU + CPU timing & draw deltas (called from RenderGraph::Execute)
		static void RecordGpuPass(
			const std::string& name,
			const std::string& group,
			double gpuMs,
			double cpuMs,
			uint32_t drawCalls,
			uint32_t dispatchCalls,
			uint64_t triangles, bool freshGpu = false);

		// Render command counters (called from GLCommandBuffer / VulkanCommandBuffer)
		static void RecordDraw(uint32_t vertexCount, uint32_t triangleCount);
		static void RecordDrawIndexed(uint32_t indexCount, uint32_t triangleCount);
		static void RecordDispatch();

		// Current in-flight frame render stats (for computing per-pass deltas)
		static RenderStats GetCurrentRenderStats();

		// Snapshot of the most recently completed (or frozen when paused) frame
		static const ProfileFrameData& GetLastFrame();

		// Rolling frame history (index 0 = oldest, GetHistoryCount() - 1 = newest)
		static size_t GetHistoryCount();
		static float GetFrameTimeHistory(size_t index);
		static float GetGpuTimeHistory(size_t index);

		static double GetAverageFps();
		static double GetAverageFrameTimeMs();
		static double GetMinFrameTimeMs();
		static double GetMaxFrameTimeMs();

		static const char* GetBackendName();
	};

	class T_API ProfileScope
	{
	public:
		explicit ProfileScope(const char* name)
		{
			Profiler::BeginScope(name);
		}
		~ProfileScope()
		{
			Profiler::EndScope();
		}
		ProfileScope(const ProfileScope&) = delete;
		ProfileScope& operator=(const ProfileScope&) = delete;
	};

} // namespace Engine

#define TS_PROFILE_CONCAT_IMPL(a, b) a##b
#define TS_PROFILE_CONCAT(a, b) TS_PROFILE_CONCAT_IMPL(a, b)

#define TS_PROFILE_SCOPE(name) ::Engine::ProfileScope TS_PROFILE_CONCAT(_ts_profile_scope_, __LINE__)(name)
#define TS_PROFILE_FUNCTION() TS_PROFILE_SCOPE(__FUNCTION__)

#ifndef PROFILE_SCOPE
#define PROFILE_SCOPE(name) TS_PROFILE_SCOPE(name)
#endif

#ifndef PROFILE_FUNCTION
#define PROFILE_FUNCTION() TS_PROFILE_FUNCTION()
#endif

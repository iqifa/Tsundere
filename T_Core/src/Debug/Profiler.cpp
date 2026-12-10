#include "Debug/Profiler.h"
#include "Platform/RenderAPIConfig.h"

#ifdef RenderAPI_Vulkan
#include "Platform/Vulkan/VulkanMemoryPool.h"
#endif

#ifdef RenderAPI_OpenGL
#include <GL/glew.h>
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <psapi.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cfloat>
#include <limits>
#include <thread>

namespace Engine {

	namespace {

		using Clock = std::chrono::steady_clock;
		using TimePoint = Clock::time_point;

		struct ActiveScope
		{
			size_t sampleIndex = 0;
			TimePoint startTime{};
		};

		struct ProfilerState
		{
			bool enabled = true;
			bool paused = false;
			bool inFrame = false;

			uint64_t frameCounter = 0;
			TimePoint frameStartTime{};
			std::thread::id mainThreadId{};

			ProfileFrameData currentFrame{};
			ProfileFrameData displayFrame{};

			std::vector<ActiveScope> scopeStack;

			std::array<float, Profiler::kHistoryCapacity> frameTimeHistory{};
			std::array<float, Profiler::kHistoryCapacity> gpuTimeHistory{};
			size_t historyHead = 0;  // next write index
			size_t historyCount = 0;
		};

		ProfilerState& State()
		{
			static ProfilerState s;
			return s;
		}

		double ToMs(Clock::duration d)
		{
			return std::chrono::duration<double, std::milli>(d).count();
		}

		void SampleMemoryStats(MemoryStats& out)
		{
			out = MemoryStats{};

#ifdef _WIN32
			PROCESS_MEMORY_COUNTERS pmc{};
			pmc.cb = sizeof(pmc);
			if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
			{
				out.processWorkingSetBytes = static_cast<uint64_t>(pmc.WorkingSetSize);
			}
#endif

#ifdef RenderAPI_Vulkan
			const VulkanMemoryPoolStats poolStats = VulkanMemoryPool::GetStats();
			out.vramPoolAvailable = true;
			out.poolBlockCount = poolStats.blockCount;
			out.poolDedicatedBlockCount = poolStats.dedicatedBlockCount;
			out.poolAllocationCount = poolStats.allocationCount;
			out.poolAllocatedBytes = static_cast<uint64_t>(poolStats.totalAllocatedBytes);
			out.poolUsedBytes = static_cast<uint64_t>(poolStats.totalUsedBytes);
#endif

#ifdef RenderAPI_OpenGL
			// GL_NVX_gpu_memory_info reports KB values without causing GL errors on unsupported drivers
			// when guarded by glewIsSupported.
			if (glewIsSupported("GL_NVX_gpu_memory_info"))
			{
				constexpr GLenum kGpuMemoryInfoTotalAvailableMemoryNVX = 0x9048;
				constexpr GLenum kGpuMemoryInfoCurrentAvailableVidmemNVX = 0x9049;
				GLint totalKb = 0;
				GLint availKb = 0;
				glGetIntegerv(kGpuMemoryInfoTotalAvailableMemoryNVX, &totalKb);
				glGetIntegerv(kGpuMemoryInfoCurrentAvailableVidmemNVX, &availKb);
				if (totalKb > 0)
				{
					out.gpuMemoryInfoAvailable = true;
					out.gpuTotalBytes = static_cast<uint64_t>(totalKb) * 1024ull;
					out.gpuAvailableBytes = availKb > 0 ? static_cast<uint64_t>(availKb) * 1024ull : 0ull;
				}
			}
#endif
		}

	} // namespace

	void Profiler::BeginFrame()
	{
		auto& s = State();
		s.mainThreadId = std::this_thread::get_id();
		s.inFrame = true;
		s.frameStartTime = Clock::now();
		s.scopeStack.clear();

		s.currentFrame.frameIndex = ++s.frameCounter;
		s.currentFrame.frameTimeMs = 0.0;
		s.currentFrame.fps = 0.0;
		s.currentFrame.totalGpuPassMs = 0.0;
		s.currentFrame.cpuScopes.clear();
		s.currentFrame.gpuPasses.clear();
		s.currentFrame.renderStats = RenderStats{};
		s.currentFrame.memoryStats = MemoryStats{};
	}

	void Profiler::EndFrame()
	{
		auto& s = State();
		if (!s.inFrame)
			return;

		const TimePoint now = Clock::now();

		// Close any unclosed scopes defensively
		while (!s.scopeStack.empty())
		{
			const ActiveScope top = s.scopeStack.back();
			s.scopeStack.pop_back();
			if (top.sampleIndex < s.currentFrame.cpuScopes.size())
			{
				s.currentFrame.cpuScopes[top.sampleIndex].durationMs = ToMs(now - top.startTime);
			}
		}

		// Compute exclusive (self) time for every scope: duration - sum(direct children)
		auto& scopes = s.currentFrame.cpuScopes;
		for (auto& sc : scopes)
			sc.selfMs = sc.durationMs;
		for (const auto& sc : scopes)
		{
			if (sc.parentIndex >= 0 && static_cast<size_t>(sc.parentIndex) < scopes.size())
			{
				scopes[sc.parentIndex].selfMs -= sc.durationMs;
			}
		}
		for (auto& sc : scopes)
		{
			if (sc.selfMs < 0.0)
				sc.selfMs = 0.0;
		}

		const double frameMs = ToMs(now - s.frameStartTime);
		s.currentFrame.frameTimeMs = frameMs;
		s.currentFrame.fps = (frameMs > 0.0001) ? (1000.0 / frameMs) : 0.0;

		double totalGpuMs = 0.0;
		bool anyGpu = false;
		for (const auto& pass : s.currentFrame.gpuPasses)
		{
			if (pass.gpuMs >= 0.0)
			{
				totalGpuMs += pass.gpuMs;
				anyGpu = true;
			}
		}
		s.currentFrame.totalGpuPassMs = anyGpu ? totalGpuMs : -1.0;

		if (s.enabled && !s.paused)
		{
			SampleMemoryStats(s.currentFrame.memoryStats);
			s.displayFrame = s.currentFrame;

			s.frameTimeHistory[s.historyHead] = static_cast<float>(frameMs);
			s.gpuTimeHistory[s.historyHead] = anyGpu ? static_cast<float>(totalGpuMs) : 0.0f;
			s.historyHead = (s.historyHead + 1) % kHistoryCapacity;
			if (s.historyCount < kHistoryCapacity)
				++s.historyCount;
		}

		s.inFrame = false;
	}

	void Profiler::SetEnabled(bool enabled)
	{
		State().enabled = enabled;
	}

	bool Profiler::IsEnabled()
	{
		return State().enabled;
	}

	void Profiler::SetPaused(bool paused)
	{
		State().paused = paused;
	}

	bool Profiler::IsPaused()
	{
		return State().paused;
	}

	void Profiler::ClearHistory()
	{
		auto& s = State();
		s.frameTimeHistory.fill(0.0f);
		s.gpuTimeHistory.fill(0.0f);
		s.historyHead = 0;
		s.historyCount = 0;
	}

	void Profiler::BeginScope(const char* name)
	{
		auto& s = State();
		if (!s.enabled || s.paused || !s.inFrame)
			return;
		if (std::this_thread::get_id() != s.mainThreadId)
			return;

		const TimePoint now = Clock::now();
		ProfileScopeSample sample;
		sample.name = name ? name : "<unnamed>";
		sample.startOffsetMs = ToMs(now - s.frameStartTime);
		sample.durationMs = 0.0;
		sample.selfMs = 0.0;
		sample.depth = static_cast<uint32_t>(s.scopeStack.size());
		sample.parentIndex = s.scopeStack.empty()
			? -1
			: static_cast<int32_t>(s.scopeStack.back().sampleIndex);

		const size_t idx = s.currentFrame.cpuScopes.size();
		s.currentFrame.cpuScopes.push_back(std::move(sample));
		s.scopeStack.push_back({ idx, now });
	}

	void Profiler::EndScope()
	{
		auto& s = State();
		if (!s.enabled || s.paused || !s.inFrame || s.scopeStack.empty())
			return;
		if (std::this_thread::get_id() != s.mainThreadId)
			return;

		const TimePoint now = Clock::now();
		const ActiveScope top = s.scopeStack.back();
		s.scopeStack.pop_back();
		if (top.sampleIndex < s.currentFrame.cpuScopes.size())
		{
			s.currentFrame.cpuScopes[top.sampleIndex].durationMs = ToMs(now - top.startTime);
		}
	}

	void Profiler::RecordGpuPass(
		const std::string& name,
		const std::string& group,
		double gpuMs,
		double cpuMs,
		uint32_t drawCalls,
		uint32_t dispatchCalls,
		uint64_t triangles, bool freshGpu)
	{
		auto& s = State();
		if (!s.enabled || s.paused || !s.inFrame)
			return;

		GpuPassSample sample;
		sample.name = name;
		sample.group = group;
		sample.gpuMs = gpuMs;
		sample.freshGpu = freshGpu;
		sample.cpuMs = cpuMs;
		sample.drawCalls = drawCalls;
		sample.dispatchCalls = dispatchCalls;
		sample.triangles = triangles;
		s.currentFrame.gpuPasses.push_back(std::move(sample));
	}

	void Profiler::RecordDraw(uint32_t vertexCount, uint32_t triangleCount)
	{
		auto& s = State();
		if (!s.enabled || !s.inFrame)
			return;

		s.currentFrame.renderStats.drawCalls += 1;
		s.currentFrame.renderStats.vertices += vertexCount;
		s.currentFrame.renderStats.triangles += triangleCount;
	}

	void Profiler::RecordDrawIndexed(uint32_t indexCount, uint32_t triangleCount)
	{
		auto& s = State();
		if (!s.enabled || !s.inFrame)
			return;

		s.currentFrame.renderStats.drawCalls += 1;
		s.currentFrame.renderStats.indexedDrawCalls += 1;
		s.currentFrame.renderStats.vertices += indexCount;
		s.currentFrame.renderStats.triangles += triangleCount;
	}

	void Profiler::RecordDispatch()
	{
		auto& s = State();
		if (!s.enabled || !s.inFrame)
			return;

		s.currentFrame.renderStats.dispatchCalls += 1;
	}

	RenderStats Profiler::GetCurrentRenderStats()
	{
		return State().currentFrame.renderStats;
	}

	const ProfileFrameData& Profiler::GetLastFrame()
	{
		return State().displayFrame;
	}

	size_t Profiler::GetHistoryCount()
	{
		return State().historyCount;
	}

	float Profiler::GetFrameTimeHistory(size_t index)
	{
		const auto& s = State();
		if (index >= s.historyCount)
			return 0.0f;
		const size_t oldest = (s.historyHead + kHistoryCapacity - s.historyCount) % kHistoryCapacity;
		return s.frameTimeHistory[(oldest + index) % kHistoryCapacity];
	}

	float Profiler::GetGpuTimeHistory(size_t index)
	{
		const auto& s = State();
		if (index >= s.historyCount)
			return 0.0f;
		const size_t oldest = (s.historyHead + kHistoryCapacity - s.historyCount) % kHistoryCapacity;
		return s.gpuTimeHistory[(oldest + index) % kHistoryCapacity];
	}

	double Profiler::GetAverageFrameTimeMs()
	{
		const auto& s = State();
		if (s.historyCount == 0)
			return 0.0;
		double sum = 0.0;
		for (size_t i = 0; i < s.historyCount; ++i)
			sum += static_cast<double>(GetFrameTimeHistory(i));
		return sum / static_cast<double>(s.historyCount);
	}

	double Profiler::GetAverageFps()
	{
		const double avgMs = GetAverageFrameTimeMs();
		return avgMs > 0.0001 ? (1000.0 / avgMs) : 0.0;
	}

	double Profiler::GetMinFrameTimeMs()
	{
		const auto& s = State();
		if (s.historyCount == 0)
			return 0.0;
		double minVal = (std::numeric_limits<double>::max)();
		for (size_t i = 0; i < s.historyCount; ++i)
			minVal = (std::min)(minVal, static_cast<double>(GetFrameTimeHistory(i)));
		return minVal;
	}

	double Profiler::GetMaxFrameTimeMs()
	{
		const auto& s = State();
		if (s.historyCount == 0)
			return 0.0;
		double maxVal = 0.0;
		for (size_t i = 0; i < s.historyCount; ++i)
			maxVal = (std::max)(maxVal, static_cast<double>(GetFrameTimeHistory(i)));
		return maxVal;
	}

	const char* Profiler::GetBackendName()
	{
#ifdef RenderAPI_Vulkan
		return "Vulkan";
#else
		return "OpenGL";
#endif
	}

} // namespace Engine

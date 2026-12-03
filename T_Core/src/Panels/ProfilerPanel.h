#pragma once

#include "Core/Core.h"
#include "Core/Layer/Layer.h"

namespace Engine {

	class T_API ProfilerPanel : public Layer
	{
	public:
		explicit ProfilerPanel(const std::string& name = "Profiler");
		~ProfilerPanel() override = default;

		void OnImGuiRender() override;

	private:
		void Draw();
		void DrawFrameGraph();
		void DrawGpuPassesTab();
		void DrawCpuScopesTab();
		void DrawRenderAndMemoryTab();

		// GPU tab state
		int m_GpuSortMode = 0;      // 0: Execution Order, 1: GPU ms desc, 2: CPU ms desc, 3: Draws desc
		bool m_GpuGroupTree = true; // Group passes into collapsible hierarchy by RGPass::group
		int m_GpuTreeExpandCmd = 0; // 0: none, 1: expand all, -1: collapse all
		char m_PassFilter[64] = {};

		// CPU tab state
		int m_CpuViewMode = 0;      // 0: Call Tree (Merged), 1: Call Tree (Raw), 2: Flat Aggregated
		int m_CpuSortMode = 0;      // 0: Execution Order, 1: Total ms desc, 2: Self ms desc
		int m_CpuTreeExpandCmd = 0; // 0: none, 1: expand all, -1: collapse all
		char m_ScopeFilter[64] = {};
	};

} // namespace Engine

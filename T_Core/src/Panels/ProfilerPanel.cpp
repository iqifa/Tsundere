#include "Panels/ProfilerPanel.h"
#include "Panels/EditorWindows.h"
#include "Debug/Profiler.h"
#include "ExternalFiles.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cstdio>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Engine {

	namespace {

		bool ContainsCaseInsensitive(const std::string& haystack, const char* needle)
		{
			if (!needle || needle[0] == '\0')
				return true;

			std::string h = haystack;
			std::string n = needle;
			std::transform(h.begin(), h.end(), h.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			std::transform(n.begin(), n.end(), n.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return h.find(n) != std::string::npos;
		}

		std::string FormatCount(uint64_t value)
		{
			char buf[32];
			if (value >= 1000000ull)
				std::snprintf(buf, sizeof(buf), "%.2fM", static_cast<double>(value) / 1000000.0);
			else if (value >= 1000ull)
				std::snprintf(buf, sizeof(buf), "%.1fK", static_cast<double>(value) / 1000.0);
			else
				std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(value));
			return buf;
		}

		std::string FormatBytes(uint64_t bytes)
		{
			char buf[32];
			constexpr double kKB = 1024.0;
			constexpr double kMB = 1024.0 * 1024.0;
			constexpr double kGB = 1024.0 * 1024.0 * 1024.0;
			if (bytes >= static_cast<uint64_t>(kGB))
				std::snprintf(buf, sizeof(buf), "%.2f GB", static_cast<double>(bytes) / kGB);
			else if (bytes >= static_cast<uint64_t>(kMB))
				std::snprintf(buf, sizeof(buf), "%.2f MB", static_cast<double>(bytes) / kMB);
			else if (bytes >= static_cast<uint64_t>(kKB))
				std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / kKB);
			else
				std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
			return buf;
		}

		ImVec4 FrameTimeColor(double ms)
		{
			if (ms <= 16.7)
				return ImVec4(0.35f, 0.88f, 0.48f, 1.0f);
			if (ms <= 33.4)
				return ImVec4(0.96f, 0.78f, 0.28f, 1.0f);
			return ImVec4(0.95f, 0.36f, 0.36f, 1.0f);
		}

		ImU32 PassPaletteColor(size_t index)
		{
			static constexpr ImU32 kPalette[] = {
				IM_COL32(76, 175, 240, 235),
				IM_COL32(102, 204, 138, 235),
				IM_COL32(245, 180, 65, 235),
				IM_COL32(235, 105, 105, 235),
				IM_COL32(178, 128, 245, 235),
				IM_COL32(82, 208, 198, 235),
				IM_COL32(242, 138, 76, 235),
				IM_COL32(224, 118, 192, 235)
			};
			return kPalette[index % (sizeof(kPalette) / sizeof(kPalette[0]))];
		}

		std::vector<std::string> SplitPath(const std::string& path, char delim = '/')
		{
			std::vector<std::string> parts;
			size_t start = 0;
			while (start < path.size())
			{
				const size_t pos = path.find(delim, start);
				if (pos == std::string::npos)
				{
					if (start < path.size())
						parts.push_back(path.substr(start));
					break;
				}
				if (pos > start)
					parts.push_back(path.substr(start, pos - start));
				start = pos + 1;
			}
			return parts;
		}

		struct GpuTreeNode
		{
			bool isGroup = false;
			std::string name;
			std::string pathKey;
			double gpuMs = -1.0;
			double cpuMs = 0.0;
			uint32_t drawCalls = 0;
			uint32_t dispatchCalls = 0;
			uint64_t triangles = 0;
			uint32_t passCount = 0;
			size_t firstOrder = 0;
			bool visible = true;
			std::vector<int> children;
		};

		struct CpuTreeNode
		{
			std::string name;
			std::string pathKey;
			double totalMs = 0.0;
			double selfMs = 0.0;
			double minStartMs = DBL_MAX;
			double maxEndMs = 0.0;
			uint32_t calls = 0;
			uint32_t depth = 0;
			size_t firstOrder = 0;
			bool visible = true;
			std::vector<int> children;
		};

	} // namespace

	ProfilerPanel::ProfilerPanel(const std::string& name)
		: Layer(name)
	{
	}

	void ProfilerPanel::OnImGuiRender()
	{
		if (EditorWindows::Profiler())
			Draw();
	}

	void ProfilerPanel::Draw()
	{
		ImGui::SetNextWindowSize(ImVec2(820.0f, 580.0f), ImGuiCond_FirstUseEver);
		if (!ImGui::Begin("Profiler", &EditorWindows::Profiler()))
		{
			ImGui::End();
			return;
		}

		const ProfileFrameData& frame = Profiler::GetLastFrame();

		// --- Toolbar ---
		const bool paused = Profiler::IsPaused();
		if (paused)
			ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.45f, 0.12f, 1.0f));
		if (ImGui::Button(paused ? "Resume" : "Pause"))
			Profiler::SetPaused(!paused);
		if (paused)
			ImGui::PopStyleColor();

		ImGui::SameLine();
		if (ImGui::Button("Clear"))
			Profiler::ClearHistory();

		ImGui::SameLine();
		bool enabled = Profiler::IsEnabled();
		if (ImGui::Checkbox("Enabled", &enabled))
			Profiler::SetEnabled(enabled);

		ImGui::SameLine();
		ImGui::TextDisabled("|  Backend: %s  |  Frame #%llu%s",
			Profiler::GetBackendName(),
			static_cast<unsigned long long>(frame.frameIndex),
			paused ? "  [PAUSED]" : "");

		ImGui::Separator();

		// --- KPI Summary Row ---
		if (ImGui::BeginTable("ProfilerSummary", 4,
			ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame))
		{
			ImGui::TableNextRow();

			ImGui::TableSetColumnIndex(0);
			ImGui::TextDisabled("FPS");
			ImGui::TextColored(FrameTimeColor(frame.frameTimeMs), "%.1f", frame.fps);
			ImGui::SameLine();
			ImGui::TextDisabled("(avg %.1f)", Profiler::GetAverageFps());

			ImGui::TableSetColumnIndex(1);
			ImGui::TextDisabled("CPU Frame Time");
			ImGui::TextColored(FrameTimeColor(frame.frameTimeMs), "%.2f ms", frame.frameTimeMs);
			ImGui::TextDisabled("min %.2f / avg %.2f / max %.2f",
				Profiler::GetMinFrameTimeMs(),
				Profiler::GetAverageFrameTimeMs(),
				Profiler::GetMaxFrameTimeMs());

			ImGui::TableSetColumnIndex(2);
			ImGui::TextDisabled("GPU Passes Total");
			if (frame.totalGpuPassMs >= 0.0)
				ImGui::TextColored(ImVec4(0.96f, 0.72f, 0.28f, 1.0f), "%.2f ms", frame.totalGpuPassMs);
			else
				ImGui::TextDisabled("N/A");
			ImGui::TextDisabled("%zu active passes", frame.gpuPasses.size());

			ImGui::TableSetColumnIndex(3);
			ImGui::TextDisabled("Draw / Dispatch / Tris");
			ImGui::Text("%u / %u / %s",
				frame.renderStats.drawCalls,
				frame.renderStats.dispatchCalls,
				FormatCount(frame.renderStats.triangles).c_str());
			ImGui::TextDisabled("RAM: %s", FormatBytes(frame.memoryStats.processWorkingSetBytes).c_str());

			ImGui::EndTable();
		}

		ImGui::Spacing();
		DrawFrameGraph();
		ImGui::Spacing();

		// --- Detail Tabs ---
		if (ImGui::BeginTabBar("ProfilerTabs"))
		{
			if (ImGui::BeginTabItem("GPU Passes"))
			{
				DrawGpuPassesTab();
				ImGui::EndTabItem();
			}
			if (ImGui::BeginTabItem("CPU Scopes"))
			{
				DrawCpuScopesTab();
				ImGui::EndTabItem();
			}
			if (ImGui::BeginTabItem("Render & Memory"))
			{
				DrawRenderAndMemoryTab();
				ImGui::EndTabItem();
			}
			ImGui::EndTabBar();
		}

		ImGui::End();
	}

	void ProfilerPanel::DrawFrameGraph()
	{
		const size_t count = Profiler::GetHistoryCount();
		const ImVec2 avail = ImGui::GetContentRegionAvail();
		const float graphW = (std::max)(avail.x, 120.0f);
		const float graphH = 104.0f;

		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 p1(p0.x + graphW, p0.y + graphH);
		ImDrawList* draw = ImGui::GetWindowDrawList();

		// Background & border
		draw->AddRectFilled(p0, p1, IM_COL32(22, 24, 29, 255), 4.0f);
		draw->AddRect(p0, p1, IM_COL32(62, 68, 80, 255), 4.0f);

		// Determine Y scale (at least 35ms so 30/60 FPS guide lines always fit cleanly)
		float maxMs = 35.0f;
		for (size_t i = 0; i < count; ++i)
		{
			maxMs = (std::max)(maxMs, Profiler::GetFrameTimeHistory(i));
			maxMs = (std::max)(maxMs, Profiler::GetGpuTimeHistory(i));
		}
		maxMs = (std::min)(maxMs * 1.15f, 200.0f);

		auto toY = [&](float ms) -> float
		{
			const float t = std::clamp(ms / maxMs, 0.0f, 1.0f);
			return p1.y - 4.0f - t * (graphH - 8.0f);
		};

		// Reference lines: 16.67 ms (60 FPS) and 33.33 ms (30 FPS)
		auto drawGuide = [&](float ms, const char* label, ImU32 col)
		{
			if (ms > maxMs)
				return;
			const float y = toY(ms);
			draw->AddLine(ImVec2(p0.x + 1.0f, y), ImVec2(p1.x - 1.0f, y), col, 1.0f);
			draw->AddText(ImVec2(p0.x + 6.0f, y - 13.0f), col, label);
		};
		drawGuide(16.67f, "16.7ms (60 FPS)", IM_COL32(80, 190, 110, 110));
		drawGuide(33.33f, "33.3ms (30 FPS)", IM_COL32(230, 175, 65, 110));

		// Plot CPU & GPU curves
		if (count >= 2)
		{
			const float stepX = (graphW - 8.0f) / static_cast<float>(Profiler::kHistoryCapacity - 1);
			const float startX = p1.x - 4.0f - stepX * static_cast<float>(count - 1);

			for (size_t i = 1; i < count; ++i)
			{
				const float xA = startX + stepX * static_cast<float>(i - 1);
				const float xB = startX + stepX * static_cast<float>(i);

				const float cpuA = toY(Profiler::GetFrameTimeHistory(i - 1));
				const float cpuB = toY(Profiler::GetFrameTimeHistory(i));
				draw->AddLine(ImVec2(xA, cpuA), ImVec2(xB, cpuB), IM_COL32(76, 185, 248, 255), 1.75f);

				const float gpuValA = Profiler::GetGpuTimeHistory(i - 1);
				const float gpuValB = Profiler::GetGpuTimeHistory(i);
				if (gpuValA > 0.0f || gpuValB > 0.0f)
				{
					const float gpuA = toY(gpuValA);
					const float gpuB = toY(gpuValB);
					draw->AddLine(ImVec2(xA, gpuA), ImVec2(xB, gpuB), IM_COL32(248, 178, 68, 230), 1.5f);
				}
			}

			// Legend (top-right)
			draw->AddText(ImVec2(p1.x - 140.0f, p0.y + 4.0f), IM_COL32(76, 185, 248, 255), "CPU");
			draw->AddText(ImVec2(p1.x - 102.0f, p0.y + 4.0f), IM_COL32(248, 178, 68, 255), "GPU");
			char scaleBuf[32];
			std::snprintf(scaleBuf, sizeof(scaleBuf), "max %.0fms", maxMs);
			draw->AddText(ImVec2(p1.x - 66.0f, p0.y + 4.0f), IM_COL32(150, 156, 168, 220), scaleBuf);

			// Interactive hover cursor
			ImGui::InvisibleButton("##ProfilerGraphCanvas", ImVec2(graphW, graphH));
			if (ImGui::IsItemHovered())
			{
				const float mx = ImGui::GetIO().MousePos.x;
				const float rel = (mx - startX) / stepX;
				const int idx = std::clamp(static_cast<int>(rel + 0.5f), 0, static_cast<int>(count) - 1);
				const float hx = startX + stepX * static_cast<float>(idx);
				const float cpuMs = Profiler::GetFrameTimeHistory(static_cast<size_t>(idx));
				const float gpuMs = Profiler::GetGpuTimeHistory(static_cast<size_t>(idx));

				draw->AddLine(ImVec2(hx, p0.y + 2.0f), ImVec2(hx, p1.y - 2.0f), IM_COL32(220, 225, 235, 160), 1.0f);
				draw->AddCircleFilled(ImVec2(hx, toY(cpuMs)), 3.5f, IM_COL32(76, 185, 248, 255));
				if (gpuMs > 0.0f)
					draw->AddCircleFilled(ImVec2(hx, toY(gpuMs)), 3.5f, IM_COL32(248, 178, 68, 255));

				ImGui::BeginTooltip();
				ImGui::Text("CPU: %.2f ms (%.1f FPS)", cpuMs, cpuMs > 0.01f ? (1000.0f / cpuMs) : 0.0f);
				if (gpuMs > 0.0f)
					ImGui::Text("GPU: %.2f ms", gpuMs);
				ImGui::EndTooltip();
			}
		}
		else
		{
			ImGui::Dummy(ImVec2(graphW, graphH));
			draw->AddText(ImVec2(p0.x + 12.0f, p0.y + graphH * 0.5f - 7.0f),
				IM_COL32(150, 156, 168, 220), "Collecting frame samples...");
		}
	}

	void ProfilerPanel::DrawGpuPassesTab()
	{
		const ProfileFrameData& frame = Profiler::GetLastFrame();
		const auto& passes = frame.gpuPasses;

		ImGui::SetNextItemWidth(160.0f);
		ImGui::InputTextWithHint("##PassFilter", "Filter passes...", m_PassFilter, sizeof(m_PassFilter));
		ImGui::SameLine();
		ImGui::SetNextItemWidth(155.0f);
		const char* sortLabels[] = { "Execution Order", "GPU Time (Desc)", "CPU Time (Desc)", "Draw Calls (Desc)" };
		ImGui::Combo("##GpuSort", &m_GpuSortMode, sortLabels, IM_ARRAYSIZE(sortLabels));
		ImGui::SameLine();
		ImGui::Checkbox("Group Tree", &m_GpuGroupTree);
		if (m_GpuGroupTree)
		{
			ImGui::SameLine();
			if (ImGui::SmallButton("Expand All##Gpu"))
				m_GpuTreeExpandCmd = 1;
			ImGui::SameLine();
			if (ImGui::SmallButton("Collapse All##Gpu"))
				m_GpuTreeExpandCmd = -1;
		}

		// Stacked horizontal GPU time bar
		if (frame.totalGpuPassMs > 0.0001 && !passes.empty())
		{
			const float barW = (std::max)(ImGui::GetContentRegionAvail().x, 100.0f);
			const float barH = 18.0f;
			const ImVec2 p0 = ImGui::GetCursorScreenPos();
			ImDrawList* draw = ImGui::GetWindowDrawList();
			draw->AddRectFilled(p0, ImVec2(p0.x + barW, p0.y + barH), IM_COL32(30, 33, 40, 255), 3.0f);

			float cursorX = p0.x;
			const ImVec2 mouse = ImGui::GetIO().MousePos;
			for (size_t i = 0; i < passes.size(); ++i)
			{
				const auto& p = passes[i];
				if (p.gpuMs <= 0.0)
					continue;
				const float frac = static_cast<float>(p.gpuMs / frame.totalGpuPassMs);
				const float segW = frac * barW;
				if (segW < 0.5f)
					continue;
				const ImVec2 s0(cursorX, p0.y);
				const ImVec2 s1((std::min)(cursorX + segW, p0.x + barW), p0.y + barH);
				draw->AddRectFilled(s0, s1, PassPaletteColor(i));
				if (segW > 46.0f)
				{
					draw->PushClipRect(s0, s1, true);
					draw->AddText(ImVec2(s0.x + 4.0f, s0.y + 2.0f), IM_COL32(18, 20, 24, 255), p.name.c_str());
					draw->PopClipRect();
				}
				if (mouse.x >= s0.x && mouse.x <= s1.x && mouse.y >= s0.y && mouse.y <= s1.y)
				{
					ImGui::BeginTooltip();
					ImGui::Text("%s", p.name.c_str());
					if (!p.group.empty())
						ImGui::TextDisabled("Group: %s", p.group.c_str());
					ImGui::Text("GPU: %.3f ms (%.1f%%)", p.gpuMs, frac * 100.0f);
					ImGui::Text("CPU: %.3f ms | Draws: %u | Dispatches: %u", p.cpuMs, p.drawCalls, p.dispatchCalls);
					ImGui::EndTooltip();
				}
				cursorX += segW;
			}
			ImGui::Dummy(ImVec2(barW, barH + 4.0f));
		}

		const ImGuiTableFlags flags =
			ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
			ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp;

		if (!m_GpuGroupTree)
		{
			// Flat list view
			std::vector<size_t> indices;
			indices.reserve(passes.size());
			for (size_t i = 0; i < passes.size(); ++i)
			{
				if (ContainsCaseInsensitive(passes[i].name, m_PassFilter) ||
					ContainsCaseInsensitive(passes[i].group, m_PassFilter))
				{
					indices.push_back(i);
				}
			}

			if (m_GpuSortMode == 1)
				std::stable_sort(indices.begin(), indices.end(), [&](size_t a, size_t b) { return passes[a].gpuMs > passes[b].gpuMs; });
			else if (m_GpuSortMode == 2)
				std::stable_sort(indices.begin(), indices.end(), [&](size_t a, size_t b) { return passes[a].cpuMs > passes[b].cpuMs; });
			else if (m_GpuSortMode == 3)
				std::stable_sort(indices.begin(), indices.end(), [&](size_t a, size_t b) { return passes[a].drawCalls > passes[b].drawCalls; });

			if (ImGui::BeginTable("GpuPassFlatTable", 7, flags, ImVec2(0.0f, 0.0f)))
			{
				ImGui::TableSetupScrollFreeze(0, 1);
				ImGui::TableSetupColumn("Pass", ImGuiTableColumnFlags_WidthStretch, 1.5f);
				ImGui::TableSetupColumn("Group", ImGuiTableColumnFlags_WidthStretch, 1.0f);
				ImGui::TableSetupColumn("GPU (ms)", ImGuiTableColumnFlags_WidthFixed, 76.0f);
				ImGui::TableSetupColumn("GPU %", ImGuiTableColumnFlags_WidthFixed, 62.0f);
				ImGui::TableSetupColumn("CPU (ms)", ImGuiTableColumnFlags_WidthFixed, 76.0f);
				ImGui::TableSetupColumn("Draws / Disp", ImGuiTableColumnFlags_WidthFixed, 88.0f);
				ImGui::TableSetupColumn("Triangles", ImGuiTableColumnFlags_WidthFixed, 78.0f);
				ImGui::TableHeadersRow();

				for (size_t idx : indices)
				{
					const auto& p = passes[idx];
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0);
					ImGui::TextUnformatted(p.name.c_str());
					ImGui::TableSetColumnIndex(1);
					ImGui::TextDisabled("%s", p.group.empty() ? "-" : p.group.c_str());
					ImGui::TableSetColumnIndex(2);
					if (p.gpuMs >= 0.0) ImGui::Text("%.3f", p.gpuMs); else ImGui::TextDisabled("pending");
					ImGui::TableSetColumnIndex(3);
					if (p.gpuMs >= 0.0 && frame.totalGpuPassMs > 0.0001) ImGui::Text("%.1f%%", (p.gpuMs / frame.totalGpuPassMs) * 100.0); else ImGui::TextDisabled("-");
					ImGui::TableSetColumnIndex(4);
					ImGui::Text("%.3f", p.cpuMs);
					ImGui::TableSetColumnIndex(5);
					ImGui::Text("%u / %u", p.drawCalls, p.dispatchCalls);
					ImGui::TableSetColumnIndex(6);
					ImGui::TextUnformatted(FormatCount(p.triangles).c_str());
				}
				ImGui::EndTable();
			}
			return;
		}

		// --- Hierarchical Group Tree View ---
		std::vector<GpuTreeNode> nodes;
		nodes.reserve(passes.size() + 16);
		nodes.push_back(GpuTreeNode{}); // index 0 = virtual root
		nodes[0].isGroup = true;
		nodes[0].name = "Root";

		std::unordered_map<std::string, int> groupLookup;

		auto ensureGroup = [&](const std::string& groupPath, size_t order) -> int
		{
			if (groupPath.empty())
				return 0;

			int parentIdx = 0;
			std::string accum;
			for (const std::string& seg : SplitPath(groupPath, '/'))
			{
				if (!accum.empty())
					accum += '/';
				accum += seg;

				auto it = groupLookup.find(accum);
				if (it != groupLookup.end())
				{
					parentIdx = it->second;
				}
				else
				{
					const int newIdx = static_cast<int>(nodes.size());
					GpuTreeNode grp;
					grp.isGroup = true;
					grp.name = seg;
					grp.pathKey = "grp:" + accum;
					grp.firstOrder = order;
					nodes.push_back(std::move(grp));
					nodes[parentIdx].children.push_back(newIdx);
					groupLookup[accum] = newIdx;
					parentIdx = newIdx;
				}
			}
			return parentIdx;
		};

		for (size_t i = 0; i < passes.size(); ++i)
		{
			const auto& p = passes[i];
			const int parentIdx = ensureGroup(p.group, i);
			const int leafIdx = static_cast<int>(nodes.size());
			GpuTreeNode leaf;
			leaf.isGroup = false;
			leaf.name = p.name;
			leaf.pathKey = "pass:" + p.group + "/" + p.name + "#" + std::to_string(i);
			leaf.gpuMs = p.gpuMs;
			leaf.cpuMs = p.cpuMs;
			leaf.drawCalls = p.drawCalls;
			leaf.dispatchCalls = p.dispatchCalls;
			leaf.triangles = p.triangles;
			leaf.passCount = 1;
			leaf.firstOrder = i;
			nodes.push_back(std::move(leaf));
			nodes[parentIdx].children.push_back(leafIdx);
		}

		// Bottom-up aggregate, filter & sort
		const bool hasFilter = m_PassFilter[0] != '\0';
		std::function<void(int)> finalizeNode = [&](int idx)
		{
			auto& n = nodes[idx];
			if (!n.isGroup)
			{
				n.visible = ContainsCaseInsensitive(n.name, m_PassFilter);
				return;
			}

			double gpuSum = 0.0;
			bool anyGpu = false;
			double cpuSum = 0.0;
			uint32_t drawSum = 0;
			uint32_t dispSum = 0;
			uint64_t triSum = 0;
			uint32_t pCount = 0;
			bool anyChildVisible = false;
			const bool selfMatches = (idx != 0) && ContainsCaseInsensitive(n.name, m_PassFilter);

			for (int childIdx : n.children)
			{
				finalizeNode(childIdx);
				const auto& c = nodes[childIdx];
				if (c.gpuMs >= 0.0)
				{
					gpuSum += c.gpuMs;
					anyGpu = true;
				}
				cpuSum += c.cpuMs;
				drawSum += c.drawCalls;
				dispSum += c.dispatchCalls;
				triSum += c.triangles;
				pCount += c.passCount;
				if (c.visible)
					anyChildVisible = true;
			}

			// If the group name itself matched the filter, reveal all its direct children too
			if (hasFilter && selfMatches)
			{
				for (int childIdx : n.children)
					nodes[childIdx].visible = true;
				anyChildVisible = true;
			}

			n.gpuMs = anyGpu ? gpuSum : -1.0;
			n.cpuMs = cpuSum;
			n.drawCalls = drawSum;
			n.dispatchCalls = dispSum;
			n.triangles = triSum;
			n.passCount = pCount;
			n.visible = (idx == 0) || selfMatches || anyChildVisible;

			if (m_GpuSortMode == 1)
				std::stable_sort(n.children.begin(), n.children.end(), [&](int a, int b) { return nodes[a].gpuMs > nodes[b].gpuMs; });
			else if (m_GpuSortMode == 2)
				std::stable_sort(n.children.begin(), n.children.end(), [&](int a, int b) { return nodes[a].cpuMs > nodes[b].cpuMs; });
			else if (m_GpuSortMode == 3)
				std::stable_sort(n.children.begin(), n.children.end(), [&](int a, int b) { return nodes[a].drawCalls > nodes[b].drawCalls; });
			else
				std::stable_sort(n.children.begin(), n.children.end(), [&](int a, int b) { return nodes[a].firstOrder < nodes[b].firstOrder; });
		};
		finalizeNode(0);

		const int expandCmd = m_GpuTreeExpandCmd;
		m_GpuTreeExpandCmd = 0;

		if (ImGui::BeginTable("GpuPassTreeTable", 6, flags, ImVec2(0.0f, 0.0f)))
		{
			ImGui::TableSetupScrollFreeze(0, 1);
			ImGui::TableSetupColumn("Pass / Group", ImGuiTableColumnFlags_WidthStretch, 2.2f);
			ImGui::TableSetupColumn("GPU (ms)", ImGuiTableColumnFlags_WidthFixed, 78.0f);
			ImGui::TableSetupColumn("GPU %", ImGuiTableColumnFlags_WidthFixed, 92.0f);
			ImGui::TableSetupColumn("CPU (ms)", ImGuiTableColumnFlags_WidthFixed, 78.0f);
			ImGui::TableSetupColumn("Draws / Disp", ImGuiTableColumnFlags_WidthFixed, 90.0f);
			ImGui::TableSetupColumn("Triangles", ImGuiTableColumnFlags_WidthFixed, 80.0f);
			ImGui::TableHeadersRow();

			std::function<void(int)> drawNode = [&](int idx)
			{
				const auto& n = nodes[idx];
				if (!n.visible)
					return;

				ImGui::TableNextRow();
				if (n.isGroup)
					ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, IM_COL32(44, 52, 68, 90));

				ImGui::TableSetColumnIndex(0);
				ImGui::PushID(n.pathKey.c_str());

				bool open = false;
				if (n.isGroup && !n.children.empty())
				{
					if (expandCmd != 0)
						ImGui::SetNextItemOpen(expandCmd > 0, ImGuiCond_Always);
					else if (hasFilter)
						ImGui::SetNextItemOpen(true, ImGuiCond_Always);

					const ImGuiTreeNodeFlags nodeFlags =
						ImGuiTreeNodeFlags_OpenOnArrow |
						ImGuiTreeNodeFlags_OpenOnDoubleClick |
						ImGuiTreeNodeFlags_SpanFullWidth |
						ImGuiTreeNodeFlags_DefaultOpen;
					open = ImGui::TreeNodeEx("##grp", nodeFlags, "%s (%u)", n.name.c_str(), n.passCount);
				}
				else
				{
					const ImGuiTreeNodeFlags leafFlags =
						ImGuiTreeNodeFlags_Leaf |
						ImGuiTreeNodeFlags_NoTreePushOnOpen |
						ImGuiTreeNodeFlags_SpanFullWidth;
					ImGui::TreeNodeEx("##leaf", leafFlags, "%s", n.name.c_str());
				}

				ImGui::TableSetColumnIndex(1);
				if (n.gpuMs >= 0.0)
					ImGui::Text("%.3f", n.gpuMs);
				else
					ImGui::TextDisabled("pending");

				ImGui::TableSetColumnIndex(2);
				if (n.gpuMs >= 0.0 && frame.totalGpuPassMs > 0.0001)
				{
					const float pct = static_cast<float>(n.gpuMs / frame.totalGpuPassMs);
					const float cellW = (std::max)(ImGui::GetContentRegionAvail().x, 36.0f);
					const float cellH = ImGui::GetTextLineHeight();
					const ImVec2 p0 = ImGui::GetCursorScreenPos();
					ImDrawList* dl = ImGui::GetWindowDrawList();
					dl->AddRectFilled(p0, ImVec2(p0.x + cellW, p0.y + cellH), IM_COL32(30, 34, 42, 180), 2.0f);
					dl->AddRectFilled(p0, ImVec2(p0.x + cellW * std::clamp(pct, 0.0f, 1.0f), p0.y + cellH),
						n.isGroup ? IM_COL32(235, 165, 55, 160) : IM_COL32(76, 175, 240, 165), 2.0f);
					char pctBuf[16];
					std::snprintf(pctBuf, sizeof(pctBuf), "%.1f%%", pct * 100.0f);
					dl->AddText(ImVec2(p0.x + 4.0f, p0.y), IM_COL32(235, 240, 248, 255), pctBuf);
					ImGui::Dummy(ImVec2(cellW, cellH));
				}
				else
				{
					ImGui::TextDisabled("-");
				}

				ImGui::TableSetColumnIndex(3);
				ImGui::Text("%.3f", n.cpuMs);

				ImGui::TableSetColumnIndex(4);
				ImGui::Text("%u / %u", n.drawCalls, n.dispatchCalls);

				ImGui::TableSetColumnIndex(5);
				ImGui::TextUnformatted(FormatCount(n.triangles).c_str());

				if (open)
				{
					for (int childIdx : n.children)
						drawNode(childIdx);
					ImGui::TreePop();
				}

				ImGui::PopID();
			};

			for (int childIdx : nodes[0].children)
				drawNode(childIdx);

			ImGui::EndTable();
		}
	}

	void ProfilerPanel::DrawCpuScopesTab()
	{
		const ProfileFrameData& frame = Profiler::GetLastFrame();
		const auto& scopes = frame.cpuScopes;

		ImGui::SetNextItemWidth(160.0f);
		ImGui::InputTextWithHint("##ScopeFilter", "Filter scopes...", m_ScopeFilter, sizeof(m_ScopeFilter));
		ImGui::SameLine();
		ImGui::SetNextItemWidth(155.0f);
		const char* viewLabels[] = { "Call Tree (Merged)", "Call Tree (Raw)", "Flat Aggregated" };
		ImGui::Combo("##CpuView", &m_CpuViewMode, viewLabels, IM_ARRAYSIZE(viewLabels));

		if (m_CpuViewMode != 2)
		{
			ImGui::SameLine();
			ImGui::SetNextItemWidth(145.0f);
			const char* sortLabels[] = { "Execution Order", "Total Time (Desc)", "Self Time (Desc)" };
			ImGui::Combo("##CpuSort", &m_CpuSortMode, sortLabels, IM_ARRAYSIZE(sortLabels));
			ImGui::SameLine();
			if (ImGui::SmallButton("Expand All##Cpu"))
				m_CpuTreeExpandCmd = 1;
			ImGui::SameLine();
			if (ImGui::SmallButton("Collapse All##Cpu"))
				m_CpuTreeExpandCmd = -1;
		}

		const ImGuiTableFlags flags =
			ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
			ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp;

		if (m_CpuViewMode == 2)
		{
			// Flat Aggregated View
			struct AggRow
			{
				std::string name;
				uint32_t calls = 0;
				double totalMs = 0.0;
				double selfMs = 0.0;
				double maxMs = 0.0;
			};
			std::unordered_map<std::string, AggRow> map;
			for (const auto& sc : scopes)
			{
				if (!ContainsCaseInsensitive(sc.name, m_ScopeFilter))
					continue;
				auto& row = map[sc.name];
				row.name = sc.name;
				row.calls += 1;
				row.totalMs += sc.durationMs;
				row.selfMs += sc.selfMs;
				row.maxMs = (std::max)(row.maxMs, sc.durationMs);
			}
			std::vector<AggRow> rows;
			rows.reserve(map.size());
			for (auto& kv : map)
				rows.push_back(std::move(kv.second));
			std::sort(rows.begin(), rows.end(), [](const AggRow& a, const AggRow& b) {
				return a.totalMs > b.totalMs;
			});

			if (ImGui::BeginTable("CpuScopeAggTable", 6, flags, ImVec2(0.0f, 0.0f)))
			{
				ImGui::TableSetupScrollFreeze(0, 1);
				ImGui::TableSetupColumn("Scope", ImGuiTableColumnFlags_WidthStretch, 2.0f);
				ImGui::TableSetupColumn("Calls", ImGuiTableColumnFlags_WidthFixed, 54.0f);
				ImGui::TableSetupColumn("Total (ms)", ImGuiTableColumnFlags_WidthFixed, 84.0f);
				ImGui::TableSetupColumn("Self (ms)", ImGuiTableColumnFlags_WidthFixed, 80.0f);
				ImGui::TableSetupColumn("Avg (ms)", ImGuiTableColumnFlags_WidthFixed, 78.0f);
				ImGui::TableSetupColumn("Max (ms)", ImGuiTableColumnFlags_WidthFixed, 78.0f);
				ImGui::TableHeadersRow();

				for (const auto& r : rows)
				{
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0);
					ImGui::TextUnformatted(r.name.c_str());
					ImGui::TableSetColumnIndex(1);
					ImGui::Text("%u", r.calls);
					ImGui::TableSetColumnIndex(2);
					ImGui::Text("%.3f", r.totalMs);
					ImGui::TableSetColumnIndex(3);
					ImGui::Text("%.3f", r.selfMs);
					ImGui::TableSetColumnIndex(4);
					ImGui::Text("%.3f", r.calls > 0 ? (r.totalMs / r.calls) : 0.0);
					ImGui::TableSetColumnIndex(5);
					ImGui::Text("%.3f", r.maxMs);
				}

				ImGui::EndTable();
			}
			return;
		}

		// --- Collapsible Call Tree View (Merged or Raw) ---
		std::vector<CpuTreeNode> nodes;
		nodes.reserve(scopes.size() + 1);
		nodes.push_back(CpuTreeNode{}); // index 0 = virtual root
		nodes[0].name = "Frame";

		const bool mergeSiblings = (m_CpuViewMode == 0);
		std::vector<int> sampleToNode(scopes.size(), 0);

		for (size_t i = 0; i < scopes.size(); ++i)
		{
			const auto& sc = scopes[i];
			int parentNodeIdx = 0;
			if (sc.parentIndex >= 0 && static_cast<size_t>(sc.parentIndex) < i)
				parentNodeIdx = sampleToNode[static_cast<size_t>(sc.parentIndex)];

			int targetIdx = -1;
			if (mergeSiblings)
			{
				for (int childIdx : nodes[parentNodeIdx].children)
				{
					if (nodes[childIdx].name == sc.name)
					{
						targetIdx = childIdx;
						break;
					}
				}
			}

			if (targetIdx < 0)
			{
				targetIdx = static_cast<int>(nodes.size());
				CpuTreeNode node;
				node.name = sc.name;
				node.depth = sc.depth;
				node.firstOrder = i;
				node.pathKey = nodes[parentNodeIdx].pathKey + "/" + sc.name;
				if (!mergeSiblings)
					node.pathKey += "#" + std::to_string(i);
				nodes.push_back(std::move(node));
				nodes[parentNodeIdx].children.push_back(targetIdx);
			}

			auto& n = nodes[targetIdx];
			n.totalMs += sc.durationMs;
			n.selfMs += sc.selfMs;
			n.calls += 1;
			n.minStartMs = (std::min)(n.minStartMs, sc.startOffsetMs);
			n.maxEndMs = (std::max)(n.maxEndMs, sc.startOffsetMs + sc.durationMs);
			sampleToNode[i] = targetIdx;
		}

		const bool hasFilter = m_ScopeFilter[0] != '\0';
		std::function<void(int)> finalizeCpuNode = [&](int idx)
		{
			auto& n = nodes[idx];
			const bool selfMatches = (idx != 0) && ContainsCaseInsensitive(n.name, m_ScopeFilter);
			bool anyChildVisible = false;
			for (int childIdx : n.children)
			{
				finalizeCpuNode(childIdx);
				if (nodes[childIdx].visible)
					anyChildVisible = true;
			}
			n.visible = (idx == 0) || selfMatches || anyChildVisible;

			if (m_CpuSortMode == 1)
				std::stable_sort(n.children.begin(), n.children.end(), [&](int a, int b) { return nodes[a].totalMs > nodes[b].totalMs; });
			else if (m_CpuSortMode == 2)
				std::stable_sort(n.children.begin(), n.children.end(), [&](int a, int b) { return nodes[a].selfMs > nodes[b].selfMs; });
			else
				std::stable_sort(n.children.begin(), n.children.end(), [&](int a, int b) { return nodes[a].firstOrder < nodes[b].firstOrder; });
		};
		finalizeCpuNode(0);

		const int expandCmd = m_CpuTreeExpandCmd;
		m_CpuTreeExpandCmd = 0;

		if (ImGui::BeginTable("CpuScopeTreeTable", 6, flags, ImVec2(0.0f, 0.0f)))
		{
			ImGui::TableSetupScrollFreeze(0, 1);
			ImGui::TableSetupColumn("Scope", ImGuiTableColumnFlags_WidthStretch, 2.2f);
			ImGui::TableSetupColumn("Calls", ImGuiTableColumnFlags_WidthFixed, 48.0f);
			ImGui::TableSetupColumn("Total (ms)", ImGuiTableColumnFlags_WidthFixed, 82.0f);
			ImGui::TableSetupColumn("Self (ms)", ImGuiTableColumnFlags_WidthFixed, 76.0f);
			ImGui::TableSetupColumn("Frame %", ImGuiTableColumnFlags_WidthFixed, 64.0f);
			ImGui::TableSetupColumn("Timeline", ImGuiTableColumnFlags_WidthStretch, 1.5f);
			ImGui::TableHeadersRow();

			const double frameMs = (std::max)(frame.frameTimeMs, 0.001);

			std::function<void(int)> drawCpuNode = [&](int idx)
			{
				const auto& n = nodes[idx];
				if (!n.visible)
					return;

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::PushID(n.pathKey.c_str());

				bool open = false;
				if (!n.children.empty())
				{
					if (expandCmd != 0)
						ImGui::SetNextItemOpen(expandCmd > 0, ImGuiCond_Always);
					else if (hasFilter)
						ImGui::SetNextItemOpen(true, ImGuiCond_Always);

					const ImGuiTreeNodeFlags nodeFlags =
						ImGuiTreeNodeFlags_OpenOnArrow |
						ImGuiTreeNodeFlags_OpenOnDoubleClick |
						ImGuiTreeNodeFlags_SpanFullWidth |
						ImGuiTreeNodeFlags_DefaultOpen;
					open = ImGui::TreeNodeEx("##scope", nodeFlags, "%s", n.name.c_str());
				}
				else
				{
					const ImGuiTreeNodeFlags leafFlags =
						ImGuiTreeNodeFlags_Leaf |
						ImGuiTreeNodeFlags_NoTreePushOnOpen |
						ImGuiTreeNodeFlags_SpanFullWidth;
					ImGui::TreeNodeEx("##leaf", leafFlags, "%s", n.name.c_str());
				}

				ImGui::TableSetColumnIndex(1);
				ImGui::Text("%u", n.calls);

				ImGui::TableSetColumnIndex(2);
				ImGui::Text("%.3f", n.totalMs);

				ImGui::TableSetColumnIndex(3);
				if (n.selfMs > 0.0005)
					ImGui::Text("%.3f", n.selfMs);
				else
					ImGui::TextDisabled("0.000");

				ImGui::TableSetColumnIndex(4);
				ImGui::Text("%.1f%%", (n.totalMs / frameMs) * 100.0);

				ImGui::TableSetColumnIndex(5);
				const float cellW = (std::max)(ImGui::GetContentRegionAvail().x, 40.0f);
				const float cellH = ImGui::GetTextLineHeight();
				const ImVec2 p0 = ImGui::GetCursorScreenPos();
				ImDrawList* draw = ImGui::GetWindowDrawList();
				draw->AddRectFilled(p0, ImVec2(p0.x + cellW, p0.y + cellH), IM_COL32(30, 34, 42, 200), 2.0f);

				if (n.minStartMs < DBL_MAX)
				{
					const float startFrac = std::clamp(static_cast<float>(n.minStartMs / frameMs), 0.0f, 1.0f);
					const double spanMs = (n.calls == 1) ? n.totalMs : (std::max)(n.maxEndMs - n.minStartMs, n.totalMs);
					const float durFrac = std::clamp(static_cast<float>(spanMs / frameMs), 0.0f, 1.0f - startFrac);
					const float x0 = p0.x + startFrac * cellW;
					const float x1 = (std::max)(x0 + durFrac * cellW, x0 + 2.0f);
					draw->AddRectFilled(
						ImVec2(x0, p0.y + 1.0f),
						ImVec2((std::min)(x1, p0.x + cellW), p0.y + cellH - 1.0f),
						PassPaletteColor(n.depth),
						2.0f);
				}
				ImGui::Dummy(ImVec2(cellW, cellH));

				if (open)
				{
					for (int childIdx : n.children)
						drawCpuNode(childIdx);
					ImGui::TreePop();
				}

				ImGui::PopID();
			};

			for (int childIdx : nodes[0].children)
				drawCpuNode(childIdx);

			ImGui::EndTable();
		}
	}

	void ProfilerPanel::DrawRenderAndMemoryTab()
	{
		const ProfileFrameData& frame = Profiler::GetLastFrame();
		const RenderStats& rs = frame.renderStats;
		const MemoryStats& ms = frame.memoryStats;

		ImGui::TextUnformatted("Render Statistics (Per Frame)");
		ImGui::Separator();
		if (ImGui::BeginTable("RenderStatsTable", 2, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp))
		{
			auto row = [](const char* label, const std::string& value)
			{
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::TextDisabled("%s", label);
				ImGui::TableSetColumnIndex(1);
				ImGui::TextUnformatted(value.c_str());
			};

			row("Total Draw Calls", std::to_string(rs.drawCalls));
			row("Indexed Draw Calls", std::to_string(rs.indexedDrawCalls));
			row("Non-Indexed Draw Calls", std::to_string(rs.drawCalls - rs.indexedDrawCalls));
			row("Compute Dispatches", std::to_string(rs.dispatchCalls));
			row("Vertices Processed", FormatCount(rs.vertices) + " (" + std::to_string(rs.vertices) + ")");
			row("Triangles Rendered", FormatCount(rs.triangles) + " (" + std::to_string(rs.triangles) + ")");

			ImGui::EndTable();
		}

		ImGui::Spacing();
		ImGui::TextUnformatted("Memory & VRAM");
		ImGui::Separator();

		ImGui::Text("Process Working Set (RAM): %s", FormatBytes(ms.processWorkingSetBytes).c_str());

		if (ms.vramPoolAvailable)
		{
			ImGui::Spacing();
			ImGui::TextUnformatted("Vulkan Memory Pool (Sub-Allocator)");
			const float ratio = ms.poolAllocatedBytes > 0
				? static_cast<float>(static_cast<double>(ms.poolUsedBytes) / static_cast<double>(ms.poolAllocatedBytes))
				: 0.0f;
			char overlay[64];
			std::snprintf(overlay, sizeof(overlay), "%s / %s (%.1f%%)",
				FormatBytes(ms.poolUsedBytes).c_str(),
				FormatBytes(ms.poolAllocatedBytes).c_str(),
				ratio * 100.0f);
			ImGui::ProgressBar(ratio, ImVec2(-1.0f, 0.0f), overlay);

			ImGui::Text("Blocks: %u  (Dedicated: %u)  |  Active Allocations: %u",
				ms.poolBlockCount,
				ms.poolDedicatedBlockCount,
				ms.poolAllocationCount);
		}

		if (ms.gpuMemoryInfoAvailable)
		{
			ImGui::Spacing();
			ImGui::TextUnformatted("Driver GPU VRAM (GL_NVX_gpu_memory_info)");
			const uint64_t usedBytes = ms.gpuTotalBytes > ms.gpuAvailableBytes
				? (ms.gpuTotalBytes - ms.gpuAvailableBytes)
				: 0ull;
			const float ratio = ms.gpuTotalBytes > 0
				? static_cast<float>(static_cast<double>(usedBytes) / static_cast<double>(ms.gpuTotalBytes))
				: 0.0f;
			char overlay[64];
			std::snprintf(overlay, sizeof(overlay), "%s / %s (%.1f%%)",
				FormatBytes(usedBytes).c_str(),
				FormatBytes(ms.gpuTotalBytes).c_str(),
				ratio * 100.0f);
			ImGui::ProgressBar(ratio, ImVec2(-1.0f, 0.0f), overlay);
			ImGui::Text("Available VRAM: %s", FormatBytes(ms.gpuAvailableBytes).c_str());
		}
		else if (!ms.vramPoolAvailable)
		{
			ImGui::TextDisabled("Driver VRAM query extension (GL_NVX_gpu_memory_info) not available on this GPU.");
		}
	}

} // namespace Engine

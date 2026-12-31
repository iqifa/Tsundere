#include"VulkanExample.h"
#include "SkyboxSettings.h"
#include<Core/Application.h>
#include<Pipeline/Passes/DepthPrepass.h>
#include<Pipeline/Passes/GbufferPass.h>
#include<Pipeline/Passes/SSAOPass.h>
#include<Pipeline/Passes/GTAOPass.h>
#include<Pipeline/Passes/DeferredLight.h>
#include <Pipeline/Passes/ClusteredLocalLightPass.h>
#include <string_view>
#include <Pipeline/Passes/TAAPass.h>
#include <Pipeline/Passes/ShadowDenoisePass.h>
#include <Pipeline/Passes/SkyboxPass.h>
#include <Pipeline/Passes/WaterPass.h>
#include <Pipeline/Passes/PathTracingPass.h>
#include <Platform/RHI/RHIGpuTimer.h>
#include <Pipeline/RenderPassRegistry.h>
#include <Platform/RHI/RHIImGuiRenderer.h>
#include <Panels/EditorWindows.h>
#include <Core/Assets/AssetDatabase.h>
#include <Platform/FileDialog.h>
#include <algorithm>
#include <filesystem>


namespace
{
    constexpr int DepthPreview = 7;
    constexpr int SurfelDiskPreview = 11;
    constexpr const char* PreviewLabels[] = {"Final color", "Scene color (before post)", "World normal + model",
        "Base color + AO", "Metallic / roughness", "Velocity", "Emissive", "Depth", "SSAO", "GTAO",
        "Surfel GI (irradiance)", "Surfel disks", "Surfel cell occupancy", "Surfel ray count", "Surfel guide weight",
        "Surfel relative noise"};
    constexpr const char* HeatmapLegends[] = {
        "Blue 0 / teal 16 / gold 48 / red 128+ entries per cell",
        "Blue 0 / teal 1 / gold 2 / red 8+ rays allocated per disk",
        "Blue 0% / teal 12.5% / gold 25% / red 50% guide weight",
        "Blue 0 / teal 0.25 / gold 0.75 / red 1.8+ relative standard deviation for next frame"};
    static_assert(IM_ARRAYSIZE(PreviewLabels) == SurfelDiskPreview + 1 + IM_ARRAYSIZE(HeatmapLegends));
    static_assert(IM_ARRAYSIZE(HeatmapLegends) == static_cast<int>(SurfelGIPass::DebugView::Noise));
    constexpr const char* PreviewFormats[] = {"RGBA8 UNORM", "R8 UNORM", "R16F", "RG16F", "RGBA16F", "RGBA32F"};
    constexpr Format PreviewFormatValues[] = {Format::RGBA8_UNORM, Format::R8_UNORM, Format::R16F,
        Format::RG16F, Format::RGBA16F, Format::RGBA32F};

    const char* PreviewFormatName(Format f)
    {
        for (int i = 0; i < IM_ARRAYSIZE(PreviewFormatValues); ++i)
            if (f == PreviewFormatValues[i]) return PreviewFormats[i];
        switch (f) {
        case Format::D24_UNORM_S8_UINT: return "D24S8";
        case Format::D32_SFLOAT: return "D32F";
        case Format::D32_SFLOAT_S8_UINT: return "D32FS8";
        case Format::RGBA8_SRGB: return "RGBA8 sRGB";
        default: return "Unavailable";
        }
    }
}

VulkanExampleLayer::VulkanExampleLayer(Ref<Scene> scene, std::string name)
{
	this->m_Context = scene;
	m_SelectedContext = null;

	m_GraphFrameData = CreateRef<RGFrameData>();

	// 初始化 Pass 管理器
	PassCreationContext ctx;
	ctx.scene = m_Context;
	ctx.frameData = m_GraphFrameData;
	ctx.width = 1920;
	ctx.height = 1080;
	m_PassManager.RebuildPasses(ctx);
	try
	{
		m_SkyboxConfigPath = SkyboxSettings::ConfigPath().string();
		if (currentcamera)
		{
			currentcamera->SkyboxAssetUid = SkyboxSettings::Load(m_SkyboxConfigPath);
			m_AttemptedSkyboxAsset = currentcamera->SkyboxAssetUid;
		}
	}
	catch (const std::exception& error)
	{
		m_SkyboxSaveStatus = error.what();
		Warn_Core("[SkyBox settings]: {}", error.what());
	}
}

void VulkanExampleLayer::OnUpdate()
{
	StepLightmapBake();
	if (m_ViewPortSize.x <= 0.0f || m_ViewPortSize.y <= 0.0f)
		return;

	ExecuteRenderGraph();
}

void VulkanExampleLayer::DrawWindowMenu()
{
	ImGui::MenuItem("Post Processing", nullptr, &m_ShowPostProcessPanel);
	ImGui::MenuItem("Surfel GI", nullptr, &m_SurfelPanel.open);
}

void VulkanExampleLayer::DrawPostProcessPanel()
{
    if (!m_ShowPostProcessPanel) return;
    ImGui::SetNextWindowSize(ImVec2(520, 360), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Post Processing", &m_ShowPostProcessPanel))
    {
        const char* effects[] = {"Bloom", "Blur", "Depth of Field", "Motion Blur", "Tone Mapping",
            "Color Grading", "Sharpen", "Chromatic Aberration", "Vignette", "FXAA"};
        auto& s = m_PostProcess;
        bool* enabled[] = {&s.bloom, &s.blur, &s.depthOfField, &s.motionBlur, &s.toneMapping,
            &s.colorGrading, &s.sharpen, &s.chromaticAberration, &s.vignette, &s.fxaa};
        bool changed = false;
        if (ImGui::BeginTable("EffectsAndParameters", 2,
            ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerV))
        {
            ImGui::TableSetupColumn("Effects", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("Parameters", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            for (int effect = 0; effect < IM_ARRAYSIZE(effects); ++effect)
            {
                ImGui::PushID(effect);
                changed |= ImGui::Checkbox("##Enabled", enabled[effect]);
                ImGui::SetItemTooltip("Toggle %s", effects[effect]);
                ImGui::SameLine();
                if (ImGui::Selectable(effects[effect], m_PostProcessSelection == effect))
                    m_PostProcessSelection = effect;
                ImGui::PopID();
            }

            ImGui::TableNextColumn();
            ImGui::TextUnformatted(effects[m_PostProcessSelection]);
            ImGui::Separator();
            ImGui::PushID(m_PostProcessSelection);
            const auto slider = [&](const char* label, float& value, float lo, float hi)
            {
                ImGui::TextUnformatted(label);
                ImGui::PushID(label);
                ImGui::SetNextItemWidth(-FLT_MIN);
                changed |= ImGui::SliderFloat("##Value", &value, lo, hi);
                ImGui::PopID();
            };
            switch (m_PostProcessSelection)
            {
            case 0:
                slider("Threshold", s.bloomThreshold, 0, 10); slider("Soft knee", s.bloomKnee, 0, 2);
                slider("Intensity", s.bloomStrength, 0, 3); slider("Radius (half-res pixels)", s.bloomRadius, 0, 8); break;
            case 1: slider("Radius (pixels)", s.blurRadius, 0, 8); break;
            case 2:
                slider("Focus distance", s.focusDistance, 0.01f, 100); slider("Focus range", s.focusRange, 0.01f, 2);
                slider("Max radius (pixels)", s.dofRadius, 0, 32); break;
            case 3:
                slider("Shutter strength", s.motionStrength, 0, 2); slider("Max trail (pixels)", s.motionMaxPixels, 0, 64); break;
            case 4: slider("Exposure (EV)", s.exposure, -8, 8); slider("Display gamma", s.gamma, 0.1f, 4); break;
            case 5:
                slider("Saturation", s.saturation, 0, 2);
                ImGui::TextUnformatted("Tint");
                ImGui::SetNextItemWidth(-FLT_MIN);
                changed |= ImGui::ColorEdit3("##Tint", &s.colorTint.x, ImGuiColorEditFlags_Float); break;
            case 6: slider("Strength", s.sharpenStrength, 0, 2); break;
            case 7: slider("Offset (pixels)", s.aberrationPixels, 0, 10); break;
            case 8:
                slider("Strength", s.vignetteStrength, 0, 1); slider("Inner radius", s.vignetteInner, 0, 1.4f);
                slider("Outer radius", s.vignetteOuter, 0.01f, 2);
                s.vignetteOuter = std::max(s.vignetteOuter, s.vignetteInner + 0.001f); break;
            case 9:
                slider("Relative threshold", s.fxaaThreshold, 0, 0.5f);
                slider("Minimum threshold", s.fxaaMinThreshold, 0, 0.25f); slider("Max span (pixels)", s.fxaaSpan, 1, 16); break;
            }
            ImGui::PopID();
            ImGui::EndTable();
        }
        ImGui::Separator();
        if (ImGui::Button("Reset all parameters")) { s = PostProcess::Settings{}; changed = true; }
        if (changed) m_GraphDirty = true;
    }
    ImGui::End();
}

void VulkanExampleLayer::DrawPathTracingPanel()
{
    ImGui::SetNextWindowSize(ImVec2(440, 520), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Path Tracing"))
    {
        auto& s = GPUPathTracePass::GetSettings();
        const auto& st = GPUPathTracePass::GetStats();
        ImGui::TextWrapped("Backend: %s", st.backend.c_str());
        ImGui::TextWrapped("%s", st.status.c_str());
        ImGui::Separator();

        ImGui::SliderInt("Max bounces", &s.maxBounces, 0, 16);
        ImGui::SliderInt("Samples / frame", &s.samplesPerFrame, 1, 16);
        ImGui::DragInt("Target samples (0 = inf)", &s.maxSamples, 16.0f, 0, 1 << 20);
        ImGui::SliderInt("Russian roulette from", &s.russianRouletteStart, 0, 16);
        ImGui::DragFloat("Firefly clamp (0 = off)", &s.fireflyClamp, 0.1f, 0.0f, 1000.0f);
        ImGui::ColorEdit3("Environment", &s.environmentColor.x, ImGuiColorEditFlags_Float);
        ImGui::SetItemTooltip("Used when no skybox is set. With a skybox only the intensity applies.");
        ImGui::DragFloat("Environment intensity", &s.environmentIntensity, 0.01f, 0.0f, 100.0f);
        const char* views[] = { "Shading", "Shading normal", "Facing (green = front)", "Albedo", "UV", "Instance ID", "Hit distance", "Direct lighting (unoccluded)", "Direct lighting (shadowed)" };
        ImGui::Combo("Debug view", &s.debugView, views, IM_ARRAYSIZE(views));
        if (s.debugView == 6)
            ImGui::DragFloat("Distance range", &s.debugDepthRange, 0.5f, 0.1f, 10000.0f);
        ImGui::Checkbox("Pause", &s.paused);
        ImGui::SameLine();
        if (ImGui::Button("Reset accumulation"))
            s.resetRequested = true;
        ImGui::BeginDisabled(!RHIRayTracingScene::IsSupported());
        ImGui::Checkbox("Force software BVH", &s.forceSoftwareBVH);
        ImGui::EndDisabled();
        {
            // 硬件 Ray Query 的 TLAS 由驱动构建，这个选项只影响软件 BVH
            const bool softwareBVH = st.backend.rfind("Software", 0) == 0;
            const char* builders[] = { "LBVH (fast build)", "SAH (better tree)" };
            ImGui::BeginDisabled(!softwareBVH);
            ImGui::Combo("TLAS builder", &s.tlasBuilder, builders, IM_ARRAYSIZE(builders));
            ImGui::EndDisabled();
            ImGui::SetItemTooltip(softwareBVH
                ? "Rebuilt whenever instances move or change. LBVH builds several times faster; SAH gives a slightly cheaper tree."
                : "Hardware ray query: the driver builds the TLAS; this option applies to the software BVH only.");
        }
        ImGui::Checkbox("BLAS refit", &s.blasRefit);
        ImGui::SetItemTooltip("When a mesh deforms without changing topology, refit its BLAS (keep the tree, recompute bounds) "
            "instead of rebuilding. Hardware ray query uses an in-place UPDATE build.");
        ImGui::BeginDisabled(!s.blasRefit);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5.0f);
        ImGui::DragInt("max refits", &s.maxBLASRefits, 0.2f, 1, 1000);
        ImGui::SetItemTooltip("Rebuild after this many consecutive refits of the same mesh.");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5.0f);
        ImGui::DragFloat("cost ratio", &s.blasRefitCostRatio, 0.01f, 1.0f, 10.0f, "%.2fx");
        ImGui::SetItemTooltip("Rebuild when the refitted tree's cost exceeds the freshly built cost by this factor "
            "(software BVH: normalized SAH cost; hardware: mesh bounds surface area).");
        ImGui::EndDisabled();

        ImGui::Separator();
        ImGui::Text("Samples: %u   (%u x %u)", st.samples, st.width, st.height);
        if (st.dispatchGpuMs >= 0.0)
            ImGui::Text("PT dispatch GPU: %.3f ms", st.dispatchGpuMs);
        else
            ImGui::TextDisabled("PT dispatch GPU: n/a");
        if (st.graphGpuMs >= 0.0)
            ImGui::Text("Whole render graph GPU: %.3f ms", st.graphGpuMs);
        ImGui::Text("Last scene update CPU: %.2f ms (BVH build %.2f ms, upload %.2f ms)",
            st.geometryCpuMs, st.bvhBuildCpuMs, st.uploadCpuMs);
        {
            const auto& u = st.lastUpdate;
            const char* kind = u.geometry.geometryPatched ? "BLAS refit in place + TLAS"
                : u.geometry.geometryChanged ? "BLAS set + TLAS"
                : u.geometry.instancesChanged ? "TLAS only"
                : u.geometry.materialsPatched ? "material indices only"
                : "no geometry work";
            ImGui::TextWrapped("Last change: %s -> %s | BLAS built %u, refitted %u, reused %u, released %u%s%s",
                SceneChanges::DescribeMask(u.dirtyMask).c_str(), kind,
                u.geometry.blasBuilt, u.geometry.blasRefitted, u.geometry.blasReused, u.geometry.blasReleased,
                u.materialsUploaded ? " | materials" : "", u.lightsUploaded ? " | lights" : "");
        }
        if (PathTraceScene::ValidationCompiled)
        {
            ImGui::Checkbox("Validate dirty notifications", &s.validateDirtyFlags);
            ImGui::SetItemTooltip("Development build only: hashes scene content (including vertices) and reports "
                "changes that were not announced through SceneChanges.");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5.0f);
            ImGui::DragInt("every N frames", &s.validationInterval, 0.2f, 1, 600);
            if (st.missedNotifications > 0)
            {
                ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "Missed notifications: %llu (see log)",
                    static_cast<unsigned long long>(st.missedNotifications));
                ImGui::TextWrapped("%s", st.lastValidationReport.c_str());
            }
        }
        if (st.accel.blasCount > 0 || st.accel.instanceCount > 0)
            ImGui::Text("BLAS x%u (built %u, refit %u) %.2f ms, TLAS %.2f ms (GPU) | %.2f ms CPU incl. wait",
                st.accel.blasCount, st.accel.blasBuilt, st.accel.blasRefitted, st.accel.gpuBlasMilliseconds, st.accel.gpuTlasMilliseconds, st.accel.cpuMilliseconds);
        else
            ImGui::Text("BVH depth: TLAS %u, BLAS %u", st.tlasDepth, st.blasDepth);
        if (!m_PostProcess.toneMapping)
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                "Output is linear HDR. Enable Post Processing > Tone Mapping for display.");
    }
    ImGui::End();
}

void VulkanExampleLayer::DrawSSAOPanel()
{
    ImGui::SetNextWindowSize(ImVec2(360, 290), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Ambient Occlusion (SSAO)"))
    {
        if (m_PassManager.IsPassEnabled("GTAO"))
        {
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                "GTAO is active and overrides SSAO in DeferredLight.");
            ImGui::Separator();
        }
        auto& s = SSAOPass::GetSettings();
        ImGui::SliderFloat("Radius", &s.radius, 0.05f, 3.0f, "%.3f");
        ImGui::SliderFloat("Bias", &s.bias, 0.0f, 0.2f, "%.4f");
        ImGui::SliderFloat("Intensity", &s.intensity, 0.0f, 3.0f, "%.2f");
        ImGui::SliderFloat("Power", &s.power, 0.25f, 4.0f, "%.2f");
        ImGui::SliderInt("Kernel Size", &s.kernelSize, 8, 64);

        ImGui::Separator();
        ImGui::Checkbox("Bilateral Blur", &s.blurEnabled);
        if (s.blurEnabled)
        {
            ImGui::SliderInt("Blur Radius", &s.blurRadius, 1, 6);
            ImGui::SliderFloat("Depth Sharpness", &s.blurDepthSharpness, 1.0f, 200.0f, "%.1f");
            ImGui::SliderFloat("Normal Power", &s.blurNormalPower, 0.5f, 32.0f, "%.1f");
        }

        ImGui::Separator();
        if (ImGui::Button("Reset SSAO"))
            s = SSAOPass::Settings{};
    }
    ImGui::End();
}

void VulkanExampleLayer::DrawGTAOPanel()
{
    ImGui::SetNextWindowSize(ImVec2(380, 400), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Ambient Occlusion (GTAO)"))
    {
        auto& s = GTAOPass::GetSettings();
        ImGui::SliderFloat("Radius", &s.radius, 0.05f, 5.0f, "%.3f");
        ImGui::SliderFloat("Bias", &s.bias, 0.0f, 0.1f, "%.4f");
        ImGui::SliderFloat("Intensity", &s.intensity, 0.0f, 3.0f, "%.2f");
        ImGui::SliderFloat("Power", &s.power, 0.25f, 4.0f, "%.2f");
        ImGui::SliderInt("Slices", &s.sliceCount, 1, 8);
        ImGui::SliderInt("Steps / Direction", &s.stepsPerDir, 1, 16);
        ImGui::SliderFloat("Falloff Start", &s.falloffStart, 0.0f, 0.95f, "%.2f");
        ImGui::SliderFloat("Distribution Power", &s.distributionPower, 1.0f, 3.0f, "%.2f");
        ImGui::SliderFloat("Thin Occluder", &s.thinOccluder, 0.0f, 0.5f, "%.2f");
        ImGui::SliderFloat("Max Screen Radius (px)", &s.maxScreenRadius, 16.0f, 512.0f, "%.0f");
        ImGui::Checkbox("Multi-Bounce", &s.multiBounce);
        ImGui::SameLine();
        ImGui::Checkbox("Temporal Noise (TAA)", &s.temporalNoise);

        ImGui::Separator();
        ImGui::Checkbox("Bilateral Blur", &s.blurEnabled);
        if (s.blurEnabled)
        {
            ImGui::SliderInt("Blur Radius", &s.blurRadius, 1, 6);
            ImGui::SliderFloat("Depth Sharpness", &s.blurDepthSharpness, 1.0f, 200.0f, "%.1f");
            ImGui::SliderFloat("Normal Power", &s.blurNormalPower, 0.5f, 32.0f, "%.1f");
        }

        ImGui::Separator();
        if (ImGui::Button("Reset GTAO"))
            s = GTAOPass::Settings{};
    }
    ImGui::End();
}

void VulkanExampleLayer::DrawViewportPreviewControls()
{
	const auto previewLabel = std::string("Preview: ") + PreviewLabels[m_ViewportOutput] + "###PreviewSettings";
	if (ImGui::Button(previewLabel.c_str()))
		ImGui::OpenPopup("Viewport Preview");

	const bool fallback = m_ViewportConvertPass && m_ViewportOutput != 0 &&
		m_ViewportConvertPass->SourceName() != m_ViewportRequestedSource;
	if (fallback)
		ImGui::SetItemTooltip("Selected output unavailable. Showing final color.");

	if (m_SurfelGIEnabled && m_SurfelGI && m_GraphFrameData->SurfelGIActive)
	{
		// Reserve the widest count so changing digits cannot resize the render target.
		const float rowWidth = ImGui::GetItemRectSize().x + ImGui::GetStyle().ItemSpacing.x
			+ ImGui::CalcTextSize("Disks 00000 / 00000").x;
		if (ImGui::GetContentRegionAvail().x >= rowWidth)
			ImGui::SameLine();
		m_SurfelPanel.DrawCount(*m_SurfelGI);
	}

	ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 27.0f, 0.0f), ImGuiCond_Always);
	if (!ImGui::BeginPopup("Viewport Preview"))
		return;

	bool changed = false;
	if (ImGui::BeginTable("PreviewFields", 2, ImGuiTableFlags_SizingFixedFit))
	{
		ImGui::TableSetupColumn("Label", ImGuiTableColumnFlags_WidthFixed);
		ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
		const auto field = [](const char* label)
		{
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(label);
			ImGui::TableNextColumn();
			ImGui::SetNextItemWidth(-FLT_MIN);
		};

		field("Output");
		const int prevOutput = m_ViewportOutput;
		if (ImGui::Combo("##Output", &m_ViewportOutput, PreviewLabels, IM_ARRAYSIZE(PreviewLabels)))
		{
			changed = true;
			const auto isSingleChannel = [](int output) { return output == DepthPreview || output == 8 || output == 9; };
			if (isSingleChannel(m_ViewportOutput) && !isSingleChannel(prevOutput))
				m_ViewportChannel = 2; // R channel as grayscale
			else if (!isSingleChannel(m_ViewportOutput) && isSingleChannel(prevOutput) && m_ViewportChannel == 2)
				m_ViewportChannel = 0; // RGB
		}
		field("Format");
		changed |= ImGui::Combo("##Format", &m_ViewportFormat, PreviewFormats, IM_ARRAYSIZE(PreviewFormats));
		if (m_ViewportFormat <= 1)
			ImGui::SetItemTooltip("UNORM clamps to [0, 1] and stores 8 bits per channel.");
		field("Channel");
		changed |= ImGui::Combo("##Channel", &m_ViewportChannel, "RGB\0RGBA\0R\0G\0B\0A\0");
		if (m_ViewportFormat == 1 || m_ViewportFormat == 2)
			ImGui::SetItemTooltip("This format stores R only. Select R for grayscale.");
		if (m_ViewportOutput == SurfelDiskPreview)
		{
			field("Disk display stride");
			ImGui::SliderInt("##DiskDisplayStride", &m_SurfelPanel.settings.stride, 1, 32, "%d", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SetItemTooltip("1 shows every visible disk. Higher values reveal overlapping disks by showing a stable subset.");
		}
		else if (m_ViewportOutput > SurfelDiskPreview)
		{
			field("Heatmap");
			ImGui::TextWrapped("%s", HeatmapLegends[m_ViewportOutput - SurfelDiskPreview - 1]);
		}
		field("Display range");
		const bool depth = m_ViewportOutput == DepthPreview && !fallback;
		changed |= ImGui::DragFloat2("##DisplayRange", &m_ViewportRange.x, depth ? 0.0001f : 0.01f,
			0.0f, 0.0f, depth ? "%.6f" : "%.3f");
		ImGui::SetItemTooltip(depth
			? "Raw reversed depth. Near is 1, far and sky are 0. Lower the white point to inspect distant surfaces."
			: "Maps these values to black and white. Use -1 to 1 for signed data.");
		ImGui::EndTable();
	}

	if (m_ViewportRange.y <= m_ViewportRange.x)
		m_ViewportRange.y = m_ViewportRange.x + 0.001f;
	if (changed)
		m_GraphDirty = true;

	if (m_ViewportConvertPass)
	{
		ImGui::Separator();
		ImGui::TextDisabled("Source");
		ImGui::TextWrapped("%s (%s) -> %s", m_ViewportConvertPass->SourceName().c_str(),
			PreviewFormatName(m_ViewportConvertPass->SourceFormat()), PreviewFormats[m_ViewportFormat]);
		if (fallback)
			ImGui::TextWrapped("Selected output unavailable. Showing final color.");
	}
	ImGui::EndPopup();
}

void VulkanExampleLayer::DrawSceneViewport()
{
	// The window stays empty until the graph is built, so ImGui would auto-fit it to 0 height
	// (and imgui.ini would persist that), leaving OnUpdate to bail out forever.
	ImGui::SetNextWindowSize(ImVec2(1280.0f, 720.0f), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSizeConstraints(ImVec2(320.0f, 180.0f), ImVec2(FLT_MAX, FLT_MAX));
	if (!ImGui::Begin("ViewPort"))
	{
		m_ViewportCameraControl = false;
		m_TransformDrag.entity = entt::null;
		ImGui::End();
		return;
	}

	const auto toolButton = [this](const char* label, ViewportTool tool)
	{
		if (ImGui::Selectable(label, m_ViewportTool == tool, 0, ImGui::CalcTextSize(label)))
			m_ViewportTool = tool;
	};
	toolButton("Select (Q)", ViewportTool::Select);
	ImGui::SameLine();
	toolButton("Move (W)", ViewportTool::Move);
	ImGui::SameLine();
	toolButton("Rotate (E)", ViewportTool::Rotate);
	ImGui::SameLine();
	toolButton("Scale (R)", ViewportTool::Scale);
	ImGui::SameLine(0.0f, ImGui::GetFontSize());
	ImGui::Checkbox("Light icons", &m_ShowLightIcons);
	ImGui::SameLine();
	ImGui::Checkbox("All light ranges", &m_ShowAllLightRanges);
	ImGui::SetItemTooltip("Point: attenuation radius. Spot: cone (outer solid, inner faint).\n"
		"The selected light always shows its range.");

	DrawViewportPreviewControls();

	const ImVec2 viewportPanelSize = ImGui::GetContentRegionAvail();
	const glm::vec2 newViewportSize = {
		viewportPanelSize.x,
		viewportPanelSize.y
	};
	if (m_ViewPortSize != newViewportSize)
	{
		m_ViewPortSize = newViewportSize;
		m_GraphDirty = true;

		if (currentcamera && m_ViewPortSize.x > 0.0f && m_ViewPortSize.y > 0.0f)
			currentcamera->SetAspect(m_ViewPortSize.x, m_ViewPortSize.y);
	}

	if (m_FinalColorImGuiID != ImTextureID_Invalid &&
		m_ViewPortSize.x > 0.0f && m_ViewPortSize.y > 0.0f)
	{
		ImGui::InvisibleButton("##SceneImage", viewportPanelSize);
		const ImVec2 min = ImGui::GetItemRectMin();
		const ImVec2 max = ImGui::GetItemRectMax();
		ImGui::GetWindowDrawList()->AddImage(m_FinalColorImGuiID, min, max,
			ImVec2(0.0f, 1.0f), ImVec2(1.0f, 0.0f));

		const bool hovered = ImGui::IsItemHovered();
		const bool rightDown = ImGui::IsMouseDown(ImGuiMouseButton_Right);
		if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
			ImGui::SetWindowFocus();
		m_ViewportCameraControl = currentcamera && ImGui::IsWindowFocused() && rightDown &&
			(m_ViewportCameraControl || hovered) &&
			m_TransformDrag.entity == entt::null;
		if (currentcamera)
		{
			DrawViewportTools(min, max, hovered);
			const ImGuiIO& io = ImGui::GetIO();
			if (m_ViewportCameraControl)
			{
				currentcamera->ProcessMouseLook(io.MouseDelta.x, -io.MouseDelta.y);
				auto* window = static_cast<GLFWwindow*>(ImGui::GetWindowViewport()->PlatformHandle);
				if (window)
					currentcamera->ProcessKeyboard(window, 0.5f);
			}
			if (hovered && m_TransformDrag.entity == entt::null && io.MouseWheel != 0.0f)
				currentcamera->ProcessScroll(io.MouseWheel);
		}
	}
	else
	{
		m_ViewportCameraControl = false;
		m_TransformDrag.entity = entt::null;
	}

	ImGui::End();
}

void VulkanExampleLayer::OnImGuiRender()
{
	DrawSceneViewport();
	DrawPostProcessPanel();
	if (m_PassManager.IsPassEnabled("PathTrace"))
		DrawPathTracingPanel();
	const bool aoHasInputs = (m_PassManager.IsPassEnabled("Gbuffer") &&
		m_PassManager.IsPassEnabled("DeferredLight")) ||
		m_PassManager.IsPassEnabled("DepthPrepass");
	if (aoHasInputs)
	{
		if (m_PassManager.IsPassEnabled("SSAO"))
			DrawSSAOPanel();
		if (m_PassManager.IsPassEnabled("GTAO"))
			DrawGTAOPanel();
	}

	DrawSkyboxSettings();
	DrawLightmapPanel();

	if (EditorWindows::ShadowMap())
	{
		ImGui::SetNextWindowSize(ImVec2(512.0f, 560.0f), ImGuiCond_FirstUseEver);
		if (ImGui::Begin("Shadow Map (CSM)", &EditorWindows::ShadowMap()))
		{
			if (m_ShadowMapImGuiID != ImTextureID_Invalid)
			{
				const ImVec2 avail = ImGui::GetContentRegionAvail();
				const float side = avail.x > 1.0f ? avail.x : 256.0f;
				ImGui::Image(
					m_ShadowMapImGuiID,
					ImVec2(side, side),
					ImVec2(0.0f, 1.0f),
					ImVec2(1.0f, 0.0f));

				if (m_ShadowMapTexture)
				{
					ImGui::Text("%u x %u  ShadowMap.ShadowVis",
						m_ShadowMapTexture->GetWidth(),
						m_ShadowMapTexture->GetHeight());
				}
			}
			else
			{
				ImGui::TextUnformatted(m_GraphFrameData->ShadowTLAS ? "Ray Query shadows are active." : "CSM shadow map is not ready.");
			}
		}
		ImGui::End();
	}

	if (EditorWindows::LocalShadowMap())
	{
		ImGui::SetNextWindowSize(ImVec2(512.0f, 560.0f), ImGuiCond_FirstUseEver);
		if (ImGui::Begin("Local Shadow Map", &EditorWindows::LocalShadowMap()))
		{
			if (m_LocalShadowMapImGuiID != ImTextureID_Invalid)
			{
				const ImVec2 avail = ImGui::GetContentRegionAvail();
				const float side = avail.x > 1.0f ? avail.x : 256.0f;
				ImGui::Image(
					m_LocalShadowMapImGuiID,
					ImVec2(side, side),
					ImVec2(0.0f, 1.0f),
					ImVec2(1.0f, 0.0f));

				if (m_LocalShadowMapTexture)
				{
					const size_t activeSlots = m_GraphFrameData ? m_GraphFrameData->ShadowSlots.size() : 0;
					ImGui::Text("%u x %u  LocalShadowMap.ShadowVis (%zu slots)",
						m_LocalShadowMapTexture->GetWidth(),
						m_LocalShadowMapTexture->GetHeight(),
						activeSlots);
				}
			}
			else
			{
				ImGui::TextUnformatted(m_GraphFrameData->ShadowTLAS ? "Ray Query shadows are active." : "Local shadow map is not ready.");
			}
		}
		ImGui::End();
	}

	if (EditorWindows::RenderGraph())
		m_GraphViewer.Draw(m_RenderGraph, &EditorWindows::RenderGraph());

	// 渲染 Pass 管理面板
	const bool supported = RHIRayTracingScene::IsSupported();
	const bool deferred = m_PassManager.IsPassEnabled("Gbuffer") && m_PassManager.IsPassEnabled("DeferredLight");
	const bool pathTracing = m_PassManager.IsPassEnabled("PathTrace");
	auto* activeGI = m_GraphFrameData->SurfelGIActive ? m_SurfelGI.get() : nullptr;
	const bool hasLights = m_GraphFrameData->HardwareScene && m_GraphFrameData->HardwareScene->GetLightCount();
	if (m_ShowPassManager)
	{
		if (ImGui::Begin("Render Pass Manager"))
		{
			ImGui::BeginDisabled(!supported);
			ImGui::Checkbox("Ray Query Shadows", &m_RayShadows);
			ImGui::BeginDisabled(!m_RayShadows);
			ImGui::Checkbox("Denoise Soft Shadows", &m_DenoiseShadows);
			ImGui::EndDisabled();
			ImGui::EndDisabled();
			ImGui::Text("Raster shadows: %s", m_GraphFrameData->ShadowTLAS ? "Ray Query" : "Shadow Maps");
			ImGui::Checkbox("Raster direct lighting only", &m_GraphFrameData->RasterDirectOnly);
			ImGui::SetItemTooltip("Exclude ambient, IBL, Surfel GI and baked lightmaps. Other lights and emission remain visible.");
			if (!m_GraphFrameData->ShadowTLAS && currentcamera)
			{
				ImGui::DragFloat("CSM max distance", &m_GraphFrameData->CSMMaxDistance,
					1.f, 0.f, currentcamera->getFar(), "%.1f", ImGuiSliderFlags_AlwaysClamp);
				ImGui::SetItemTooltip("Zero follows the camera far plane. Shorter ranges improve nearby shadow detail.");
				const auto& splits = m_GraphFrameData->DirectionalCascades.farDepth;
				ImGui::Text("CSM splits: %.1f / %.1f / %.1f / %.1f", splits.x, splits.y, splits.z, splits.w);
			}
			ImGui::BeginDisabled(!m_SurfelGIEnabled && (!supported || !deferred || pathTracing));
			ImGui::Checkbox("Surfel GI", &m_SurfelGIEnabled);
			ImGui::SetItemTooltip("Diffuse GI using Vulkan Ray Query, independent of raster shadows.");
			ImGui::EndDisabled();
			ImGui::SameLine();
			if (ImGui::Button("Surfel GI settings..."))
				m_SurfelPanel.open = true;
			if (m_SurfelGIEnabled)
			{
				m_SurfelPanel.DrawSampling(activeGI, hasLights);
				if (activeGI)
					m_SurfelPanel.DrawCount(*activeGI);
				ImGui::TextDisabled("%s", m_GraphFrameData->SurfelGIActive
					? "Surfel GI active. Baked lightmap application paused."
					: "Surfel GI requires an active deferred view and a valid Vulkan ray scene.");
			}
			if (!supported)
				ImGui::TextWrapped("%s", RHIRayTracingScene::GetUnsupportedReason().c_str());
			else if ((m_RayShadows || m_SurfelGIEnabled) && m_GraphFrameData->HardwareScene && m_GraphFrameData->HardwareScene->HasFailed())
				ImGui::TextWrapped("%s", m_GraphFrameData->HardwareScene->GetStatus().c_str());
			m_PassManager.DrawControls(m_GraphFrameData->ShadowTLAS != nullptr);
#if TS_DEFERRED_LIGHT_MODE == TS_DEFERRED_LIGHT_MODE_UE_TIERED
			if (ImGui::Button("Lighting Benchmark...")) m_Benchmark.open = true;
			ImGui::BeginDisabled(m_Benchmark.running || !m_PassManager.IsPassEnabled("Gbuffer") ||
				!m_PassManager.IsPassEnabled("DeferredLight"));
			if (ImGui::Checkbox("Clustered local lights", &m_ClusteredLights))
				m_GraphDirty = true;
			ImGui::SetItemTooltip("Point and spot lights use GPU clusters when enabled, stencil light volumes when disabled.");
			ImGui::EndDisabled();
#endif
			ImGui::Separator();
			ImGui::BeginDisabled(!m_PassManager.IsPassEnabled("Geometry"));
			if (ImGui::Checkbox("Geometry MSAA (4x)", &m_GeometryMSAAEnabled))
				m_GraphDirty = true;
			ImGui::EndDisabled();
		}
		ImGui::End();

		// 如果 Pass 管理器状态改变，标记需要重建
		if (m_PassManager.NeedsRebuild())
		{
			m_GraphDirty = true;
			m_PassManager.ClearRebuildFlag();
		}
	}
	if (m_SurfelPanel.open)
	{
		std::string unavailable;
		if (!supported)
			unavailable = RHIRayTracingScene::GetUnsupportedReason();
		else if (pathTracing || !deferred)
			unavailable = "Enable Gbuffer and DeferredLight and disable PathTrace to use Surfel GI.";
		else if (m_SurfelGIEnabled && m_GraphFrameData->HardwareScene && m_GraphFrameData->HardwareScene->HasFailed())
			unavailable = m_GraphFrameData->HardwareScene->GetStatus();
		m_SurfelPanel.Draw(m_SurfelGIEnabled, unavailable.empty() ? nullptr : unavailable.c_str(), activeGI,
			hasLights, m_GraphBuiltWidth, m_GraphBuiltHeight);
	}
#if TS_DEFERRED_LIGHT_MODE == TS_DEFERRED_LIGHT_MODE_UE_TIERED
	if (m_Benchmark.open || m_Benchmark.running)
	{
		const bool ready = currentcamera && m_ViewPortSize.x > 0 && m_ViewPortSize.y > 0 &&
			m_GraphBuiltWidth && m_GraphBuiltHeight &&
			m_PassManager.IsPassEnabled("Gbuffer") && m_PassManager.IsPassEnabled("DeferredLight");
		m_Benchmark.graphMs = m_GraphTimer ? m_GraphTimer->GetMilliseconds() : -1;
		m_Benchmark.Draw(m_ClusteredLights, m_GraphDirty, ready, {m_GraphBuiltWidth, m_GraphBuiltHeight},
			currentcamera ? currentcamera->GetViewFront() : glm::mat4(1),
			currentcamera ? m_OverscanProjection * currentcamera->GetProj() : glm::mat4(1));
	}
#endif
}
void VulkanExampleLayer::OnEvent(Eventing::Event<>& event)
{
	event.Invoke();
}

void VulkanExampleLayer::ExecuteRenderGraph()
{
	if (m_SceneRevision != m_Context->Revision)
	{
		m_SceneRevision = m_Context->Revision;
		m_GraphDirty = true;
	}
	const uint32_t width = static_cast<uint32_t>(m_ViewPortSize.x);
	const uint32_t height = static_cast<uint32_t>(m_ViewPortSize.y);

	if (width == 0 || height == 0)
		return;

	Ref<RHIContext> context = RHIRenderer::GetContext();
	if (!context)
	{
		Error_Core("[Vulkan Example RenderGraph]: RHI context is null");
		return;
	}

	// Reload on a new selection, an explicit Reload, or when the selected
	// cubemap asset was rewritten (e.g. faces saved in the Cubemap panel).
	const uint64_t skyboxContentRevision = currentcamera
		? Engine::AssetDatabase::ContentRevision(currentcamera->SkyboxAssetUid) : 0;
	if (currentcamera && (!m_SkyboxChecked || currentcamera->SkyboxAssetUid != m_AttemptedSkyboxAsset ||
		currentcamera->SkyboxAssetRevision != m_SkyboxAssetRevision ||
		skyboxContentRevision != m_SkyboxContentRevision))
	{
		const bool selectionChanged = currentcamera->SkyboxAssetUid != m_AttemptedSkyboxAsset;
		m_SkyboxChecked = true;
		m_AttemptedSkyboxAsset = currentcamera->SkyboxAssetUid;
		m_SkyboxAssetRevision = currentcamera->SkyboxAssetRevision;
		m_SkyboxContentRevision = skyboxContentRevision;
		if (selectionChanged)
			SaveSkyboxSettings();
		m_SkyboxStatus.clear();
		try
		{
			Ref<SkyBox> replacement;
			std::error_code fileError;
			const auto resolved = Engine::AssetDatabase::Resolve(m_AttemptedSkyboxAsset, Engine::AssetKind::Cubemap);
			if (m_AttemptedSkyboxAsset == 0)
			{
				m_SkyboxStatus = "No skybox selected.";
				Warn_Core("[SkyBox]: no cubemap selected");
			}
			else if (!std::filesystem::is_regular_file(resolved, fileError))
			{
				m_SkyboxStatus = "Cubemap UUID not found or inaccessible: " + std::to_string(m_AttemptedSkyboxAsset);
				Warn_Core("[SkyBox]: {} ({})", m_SkyboxStatus,
					fileError ? fileError.message() : "file not found");
			}
			else
				replacement = CreateRef<SkyBox>(resolved);
			if (replacement || m_AttemptedSkyboxAsset == 0)
			{
				currentcamera->skybox = std::move(replacement);
				m_LoadedSkyboxAsset = resolved;
				m_GraphDirty = true;
			}
		}
		catch (const std::exception& error)
		{
			m_SkyboxStatus = error.what();
			if (dynamic_cast<const std::filesystem::filesystem_error*>(&error))
			{
				Warn_Core("[SkyBox]: {}", error.what());
			}
			else
			{
				Error_Core("[SkyBox]: failed to load {}: {}", m_AttemptedSkyboxAsset, error.what());
			}
		}
	}

	// Prepare the shared acceleration structure before selecting graph resources
	// and pipeline layouts. Never submit a ray shader with a missing/stale TLAS.
	auto& frame = *m_GraphFrameData;
	Ref<RHIRayTracingScene> shadowTLAS;
	const bool pathTracing = m_PassManager.IsPassEnabled("PathTrace");
	const bool wantsSurfelGI = m_SurfelGIEnabled && !pathTracing &&
		m_PassManager.IsPassEnabled("Gbuffer") && m_PassManager.IsPassEnabled("DeferredLight");
	const bool rayQuery = RHIRayTracingScene::IsSupported();
	if ((m_RayShadows || wantsSurfelGI) && rayQuery)
	{
		if (!frame.HardwareScene)
			frame.HardwareScene = CreateRef<PathTraceScene>(PathTracing::Backend::RayQuery);
		auto& scene = *frame.HardwareScene;
		const auto& settings = GPUPathTracePass::GetSettings();
		scene.SetValidation(settings.validateDirtyFlags, static_cast<uint32_t>(std::max(settings.validationInterval, 1)));
		scene.SetBLASRefit(settings.blasRefit, static_cast<uint32_t>(std::max(settings.maxBLASRefits, 1)),
			std::max(settings.blasRefitCostRatio, 1.0f));
		const bool hardwarePT = pathTracing && !settings.forceSoftwareBVH;
		scene.Update(*m_Context, !hardwarePT && !wantsSurfelGI);
		auto tlas = scene.GetRayTracingScene();
		if (m_RayShadows && !scene.HasFailed() && tlas && tlas->IsValid())
			shadowTLAS = tlas;
	}
	bool surfelActive = false;
	if (wantsSurfelGI && rayQuery && SurfelGIPass::HasScene(frame.HardwareScene))
	{
		if (!m_SurfelGI)
			m_SurfelGI = CreateRef<SurfelGIPass>(m_GraphFrameData);
		surfelActive = m_SurfelGI->Prepare();
		if (surfelActive)
		{
			m_SurfelPanel.settings.Apply(*m_SurfelGI);
			m_SurfelGI->SetSky(frame.IBLEnabled && currentcamera->skybox ? currentcamera->skybox->m_Cmp : nullptr,
				frame.IBLIntensity * frame.IBLDiffuseWeight);
		}
	}
	if (frame.SurfelGIActive != surfelActive)
	{
		frame.SurfelGIActive = surfelActive;
		if (m_SurfelGI)
			m_SurfelGI->Reset();
		m_GraphDirty = true;
	}
	const bool denoise = shadowTLAS && m_DenoiseShadows && !pathTracing;
	if (frame.ShadowTLAS != shadowTLAS || frame.DenoiseShadows() != denoise)
	{
		frame.ShadowSampling = denoise
			? RHIBuffer::Create({sizeof(glm::uvec4), BufferUsage::Uniform, true, nullptr}) : nullptr;
		m_PassManager.InvalidatePass("Geometry");
		frame.ShadowTLAS = shadowTLAS;
		frame.HasShadowMap = frame.HasDirectionalShadowMap = frame.HasLocalShadowMap = false;
		frame.ShadowedDirectional = entt::null;
		frame.ShadowSlots.clear();
		frame.LightShadowSlot.clear();
		m_PassManager.InvalidatePass("DeferredLight");
		m_GraphDirty = true;
	}

	if (frame.ShadowSampling)
	{
		const glm::uvec4 sequence(frame.ShadowSequence++, 0, 0, 0);
		frame.ShadowSampling->Upload(&sequence, sizeof(sequence));
	}

	const bool renderWater = !pathTracing && m_ViewportOutput <= 1 && WaterPass::HasWater(*m_Context);
	const auto viewport = WaterPass::GetViewport(width, height, renderWater);
	if (m_GraphDirty || renderWater != m_RenderWater || viewport.crop != m_ViewportCrop
		|| viewport.width != m_GraphBuiltWidth || viewport.height != m_GraphBuiltHeight)
	{
		m_RenderWater = renderWater;
		m_ViewportCrop = viewport.crop;
		m_OverscanProjection = viewport.projection;
		BuildRenderGraph(viewport.width, viewport.height);
	}

	// Only jitter the camera when displaying TAA-resolved output; pre-TAA debug
	// previews (GBuffer / Depth / SSAO / GTAO) stay rock-steady for inspection.
	m_GraphFrameData->CameraJitterEnabled = m_TAAOutputAvailable && (m_ViewportOutput <= 1);
	m_GraphFrameData->BeginCameraFrame(currentcamera->GetViewFront(),
		m_OverscanProjection * currentcamera->GetProj(), viewport.width, viewport.height, currentcamera);
	m_GraphFrameData->BeginModelFrame(*m_Context);
	// 整个 RDG 的 GPU 时间（异步时间戳，几帧后可读），用来和 PT dispatch 时间对照
	if (!m_GraphTimer)
		m_GraphTimer = RHIGpuTimer::Create();
	if (m_GraphTimer && context->GetCommandBuffer())
		m_GraphTimer->Begin(*context->GetCommandBuffer());
	m_RenderGraph.Execute(*context);
	if (m_GraphTimer && context->GetCommandBuffer())
		m_GraphTimer->End(*context->GetCommandBuffer());
	GPUPathTracePass::GetStats().graphGpuMs = m_GraphTimer ? m_GraphTimer->GetMilliseconds() : -1.0;
	m_GraphFrameData->EndModelFrame();
	m_GraphFrameData->EndCameraFrame();

	RHITexture2D* finalColor = m_GraphFinalColor.id != InvalidResourceId
		? m_RenderGraph.GetExportedTexture(m_GraphFinalColor)
		: nullptr;
	if (finalColor != m_FinalColorTexture)
	{
		if (m_FinalColorTexture)
			RHIImGUIRenderer::ReleaseTexture(m_FinalColorTexture);

		m_FinalColorTexture = finalColor;
		m_FinalColorImGuiID = finalColor
			? RHIImGUIRenderer::GetTextureID(finalColor)
			: ImTextureID_Invalid;
	}

	if (finalColor && m_FinalColorImGuiID == ImTextureID_Invalid)
		m_FinalColorImGuiID = RHIImGUIRenderer::GetTextureID(finalColor);

	RHITexture2D* shadowMap = nullptr;
	if (m_ShadowMap.id != InvalidResourceId)
		shadowMap = m_RenderGraph.GetExportedTexture(m_ShadowMap);

	if (shadowMap != m_ShadowMapTexture)
	{
		if (m_ShadowMapTexture)
			RHIImGUIRenderer::ReleaseTexture(m_ShadowMapTexture);

		m_ShadowMapTexture = shadowMap;
		m_ShadowMapImGuiID = shadowMap
			? RHIImGUIRenderer::GetTextureID(shadowMap)
			: ImTextureID_Invalid;
	}

	if (shadowMap && m_ShadowMapImGuiID == ImTextureID_Invalid)
		m_ShadowMapImGuiID = RHIImGUIRenderer::GetTextureID(shadowMap);

	RHITexture2D* localShadowMap = nullptr;
	if (m_LocalShadowMap.id != InvalidResourceId)
		localShadowMap = m_RenderGraph.GetExportedTexture(m_LocalShadowMap);

	if (localShadowMap != m_LocalShadowMapTexture)
	{
		if (m_LocalShadowMapTexture)
			RHIImGUIRenderer::ReleaseTexture(m_LocalShadowMapTexture);

		m_LocalShadowMapTexture = localShadowMap;
		m_LocalShadowMapImGuiID = localShadowMap
			? RHIImGUIRenderer::GetTextureID(localShadowMap)
			: ImTextureID_Invalid;
	}

	if (localShadowMap && m_LocalShadowMapImGuiID == ImTextureID_Invalid)
		m_LocalShadowMapImGuiID = RHIImGUIRenderer::GetTextureID(localShadowMap);
}

void VulkanExampleLayer::SaveSkyboxSettings()
{
	try
	{
		if (!currentcamera || m_SkyboxConfigPath.empty())
			throw std::runtime_error("Skybox settings are unavailable");
		SkyboxSettings::Save(m_SkyboxConfigPath, currentcamera->SkyboxAssetUid);
		m_SkyboxSaveStatus = "Settings saved.";
	}
	catch (const std::exception& error)
	{
		m_SkyboxSaveStatus = error.what();
		Error_Core("[SkyBox settings]: {}", error.what());
	}
}

void VulkanExampleLayer::DrawSkyboxSettings()
{
	if (!EditorWindows::Skybox())
		return;
	ImGui::SetNextWindowSize(ImVec2(440, 240), ImGuiCond_FirstUseEver);
	if (ImGui::Begin("Skybox", &EditorWindows::Skybox()))
	{
		if (currentcamera)
		{
			const auto select = [](uint64_t uid)
			{
				currentcamera->SkyboxAssetUid = uid;
				++currentcamera->SkyboxAssetRevision;
			};
			const auto selected = currentcamera->SkyboxAssetUid;
		const auto selectedPath = Engine::AssetDatabase::Resolve(selected, Engine::AssetKind::Cubemap);
			if (ImGui::BeginCombo("Cubemap", selected == 0 ? "None" : std::filesystem::path(selectedPath).filename().string().c_str()))
			{
				if (ImGui::Selectable("None", selected == 0))
					select(0);
				for (const auto& asset : Engine::AssetDatabase::GetByKind(Engine::AssetKind::Cubemap))
				{
					ImGui::PushID(asset.path.c_str());
					if (ImGui::Selectable(std::filesystem::path(asset.path).filename().string().c_str(), selected == asset.uid))
						select(asset.uid);
					ImGui::PopID();
				}
				ImGui::EndCombo();
			}
			if (ImGui::Button("Reload"))
				++currentcamera->SkyboxAssetRevision;
			ImGui::SameLine();
			if (ImGui::Button("Clear"))
				select(0);
			if (ImGui::Button("Save Settings"))
				SaveSkyboxSettings();
			if (!m_SkyboxSaveStatus.empty())
				ImGui::TextWrapped("%s", m_SkyboxSaveStatus.c_str());
			ImGui::Separator();
			ImGui::TextWrapped("Active: %s", m_LoadedSkyboxAsset.empty() ? "None" : std::filesystem::path(m_LoadedSkyboxAsset).filename().string().c_str());
			if (!m_SkyboxStatus.empty())
				ImGui::TextWrapped("%s", m_SkyboxStatus.c_str());
			ImGui::TextWrapped("Create reference cubemaps using Assets > Import Cubemap.");

			if (m_GraphFrameData)
			{
				ImGui::Separator();
				ImGui::TextUnformatted("IBL Prefilter Preview");
				const bool iblBaked = m_GraphFrameData->IBL.IsBaked();
				const auto& iblMaps = m_GraphFrameData->IBL.GetMaps();
				if (iblBaked)
				{
					ImGui::TextDisabled("Baked: Prefilter %ux%u (%u mips), Irradiance %ux%u, BRDF LUT %ux%u",
						iblMaps.prefilteredMap->GetSize(), iblMaps.prefilteredMap->GetSize(), iblMaps.prefilteredMipLevels,
						iblMaps.irradianceMap->GetSize(), iblMaps.irradianceMap->GetSize(),
						iblMaps.brdfLUT->GetWidth(), iblMaps.brdfLUT->GetHeight());
				}
				else
				{
					ImGui::TextDisabled("IBL maps not baked yet (select a skybox cubemap).");
				}

				const char* previewModes[] = { "Original Skybox", "Prefiltered EnvMap", "Irradiance Map" };
				ImGui::Combo("Background", &m_GraphFrameData->SkyboxPreviewMode, previewModes, IM_ARRAYSIZE(previewModes));
				if (m_GraphFrameData->SkyboxPreviewMode == 1)
				{
					const float maxLod = iblBaked && iblMaps.prefilteredMipLevels > 0
						? static_cast<float>(iblMaps.prefilteredMipLevels - 1u)
						: 4.0f;
					ImGui::SliderFloat("Prefilter Mip LOD", &m_GraphFrameData->SkyboxPreviewLod, 0.0f, maxLod, "%.2f");
				}
				const char* outputColorSpaces[] = { "Linear", "sRGB" };
				ImGui::Combo("Output Color Space", &m_GraphFrameData->SkyboxOutputColorSpace,
					outputColorSpaces, IM_ARRAYSIZE(outputColorSpaces));
				ImGui::SetItemTooltip("Linear: physically based scene radiance (use with Tone Mapping).\nsRGB: gamma-encoded display output (for viewing without Tone Mapping).");

				ImGui::Checkbox("Enable IBL Lighting", &m_GraphFrameData->IBLEnabled);
				if (m_GraphFrameData->IBLEnabled)
				{
					ImGui::SliderFloat("IBL Intensity", &m_GraphFrameData->IBLIntensity, 0.0f, 3.0f, "%.2f");
					ImGui::SliderFloat("Diffuse Weight", &m_GraphFrameData->IBLDiffuseWeight, 0.0f, 2.0f, "%.2f");
					ImGui::SliderFloat("Specular Weight", &m_GraphFrameData->IBLSpecularWeight, 0.0f, 2.0f, "%.2f");
				}

				const auto clearDemoSpheres = [&]()
				{
					if (!m_Context)
						return;
					std::vector<entt::entity> toDestroy;
					for (auto [e, tag] : m_Context->m_Registry.view<Component::Tag>().each())
					{
						if (tag.tag.rfind("IBL_Demo_Sphere_", 0) == 0)
							toDestroy.push_back(e);
					}
					for (entt::entity e : toDestroy)
						m_Context->m_Registry.destroy(e);
					if (!toDestroy.empty())
						++m_Context->Revision;
				};

				if (ImGui::Button("Spawn IBL Sphere Grid (5x5)"))
				{
					clearDemoSpheres();
					std::filesystem::path spherePath;
					try
					{
						spherePath = SkyboxSettings::ConfigPath().parent_path().parent_path() / "Assets" / "Models" / "IBL_Sphere.obj";
					}
					catch (...)
					{
						spherePath = "Assets/Models/IBL_Sphere.obj";
					}
					if (!std::filesystem::exists(spherePath))
					{
						Warn_Core("[IBL Demo]: sphere asset not found at {}", spherePath.string());
					}
					else if (m_Context)
					{
						const std::string modelPathStr = spherePath.string();
						My_map::GetModel(modelPathStr);
						Ref<RHIShader> sphereShader = RHIShader::Create("res/shaders/MaterialTest.shader");

						constexpr int rows = 5;
						constexpr int cols = 5;
						constexpr float spacing = 2.2f;
						for (int r = 0; r < rows; ++r)
						{
							const float metallic = static_cast<float>(r) / static_cast<float>(rows - 1);
							for (int c = 0; c < cols; ++c)
							{
								const float roughness = 0.05f + 0.95f * (static_cast<float>(c) / static_cast<float>(cols - 1));
								const std::string name = "IBL_Demo_Sphere_M" + std::to_string(r) + "_R" + std::to_string(c);
								Entity entity = m_Context->CreateEntity(name);
								auto& tr = entity.GetComponent<Component::Transform>();
								tr.Position = glm::vec3(
									(static_cast<float>(c) - 0.5f * static_cast<float>(cols - 1)) * spacing,
									(static_cast<float>(r) - 0.5f * static_cast<float>(rows - 1)) * spacing,
									0.0f);
								tr.Scale = glm::vec3(1.0f);

								auto mat = CreateRef<Engine::Material>(name + "_Mat", sphereShader);
								mat->SetVec4("u_BaseColor", glm::vec4(0.95f, 0.95f, 0.95f, 1.0f));
								mat->SetFloat("u_Metallic", metallic);
								mat->SetFloat("u_Roughness", roughness);
								mat->SetFloat("u_EmissiveStrength", 0.0f);
								mat->SetVec2("u_Tiling", glm::vec2(1.0f, 1.0f));

								auto& mr = entity.AddComponent<Component::MeshRender>();
								mr.ModelPath = modelPathStr;
								mr.materials.push_back(mat);
							}
						}
						m_GraphFrameData->IBLEnabled = true;
						++m_Context->Revision;
						Info_Core("[IBL Demo]: spawned 5x5 PBR sphere grid (Metallic 0..1 x Roughness 0.05..1)");
					}
				}
				ImGui::SameLine();
				if (ImGui::Button("Clear Demo Spheres"))
					clearDemoSpheres();
			}
		}
		else
			ImGui::TextUnformatted("No active camera.");
	}
	ImGui::End();
}

void VulkanExampleLayer::BuildRenderGraph(uint32_t width, uint32_t height)
{
	const uint32_t visibleWidth = m_ViewportCrop.z, visibleHeight = m_ViewportCrop.w;
	if (m_FinalColorTexture)
	{
		RHIImGUIRenderer::ReleaseTexture(m_FinalColorTexture);
		m_FinalColorTexture = nullptr;
		m_FinalColorImGuiID = ImTextureID_Invalid;
	}

	if (m_ShadowMapTexture)
	{
		RHIImGUIRenderer::ReleaseTexture(m_ShadowMapTexture);
		m_ShadowMapTexture = nullptr;
		m_ShadowMapImGuiID = ImTextureID_Invalid;
	}

	if (m_LocalShadowMapTexture)
	{
		RHIImGUIRenderer::ReleaseTexture(m_LocalShadowMapTexture);
		m_LocalShadowMapTexture = nullptr;
		m_LocalShadowMapImGuiID = ImTextureID_Invalid;
	}

	m_RenderGraph.Reset();

	if (!m_GraphFrameData)
		m_GraphFrameData = CreateRef<RGFrameData>();

	// 更新 Pass 管理器的上下文
	PassCreationContext ctx;
	ctx.scene = m_Context;
	ctx.frameData = m_GraphFrameData;
	ctx.width = width;
	ctx.height = height;
	m_PassManager.UpdateContext(ctx);

	// 从 Pass 管理器获取启用的 Pass
	auto passes = m_PassManager.GetEnabledPasses(m_GraphFrameData->ShadowTLAS != nullptr);
	const bool deferred = m_PassManager.IsPassEnabled("Gbuffer") &&
		m_PassManager.IsPassEnabled("DeferredLight");
	const char* background = "Skybox.SceneColor";
	bool skyInserted = false;
	for (auto& pass : passes)
	{
		const std::string_view name = pass->GetName();
		if ((deferred && name == "Geometry") ||
			(!deferred && (name == "Gbuffer" || name == "DeferredLight")))
			continue;
		if (auto prepass = std::dynamic_pointer_cast<DepthPrepass>(pass))
		{
			prepass->SetDeferredMode(deferred);
			prepass->SetSampleCount(deferred ? 1 : (m_GeometryMSAAEnabled ? 4 : 1));
		}
		if (auto geometry = std::dynamic_pointer_cast<GeometryPass>(pass))
			geometry->SetSampleCount(m_GeometryMSAAEnabled ? 4 : 1);
		if (name == "Transparent") {
			m_RenderGraph.AddPass(CreateRef<SkyboxPass>(m_GraphFrameData), "Base");
			skyInserted = true;
		}
		if (name == "DeferredLight" && m_GraphFrameData->SurfelGIActive)
		{
			m_SurfelGI->SetViewportSize(width, height);
			m_SurfelGI->SetShowSurfels(m_ViewportOutput >= SurfelDiskPreview);
			if (m_ViewportOutput >= SurfelDiskPreview)
				m_SurfelGI->SetDebugView(static_cast<SurfelGIPass::DebugView>(m_ViewportOutput - SurfelDiskPreview));
			m_RenderGraph.AddPass(m_SurfelGI, "Base");
		}
		m_RenderGraph.AddPass(pass, m_PassManager.GetPassCategory(name));
		if (name == "DeferredLight")
		{
#if TS_DEFERRED_LIGHT_MODE == TS_DEFERRED_LIGHT_MODE_UE_TIERED
			if (m_ClusteredLights)
				m_RenderGraph.AddPass(CreateRef<ClusteredLocalLightPass>(m_Context, m_GraphFrameData, m_Benchmark.settings), "Base");
			else
			{
				auto localLight = CreateRef<DeferredLocalLightPass>(m_Context, m_GraphFrameData, m_Benchmark.settings);
				localLight->SetViewportSize(width, height);
				m_RenderGraph.AddPass(localLight, "Base");
			}
#endif
			auto forward = CreateRef<ForwardOpaquePass>(m_Context, m_GraphFrameData);
			forward->SetViewportSize(width, height);
			m_RenderGraph.AddPass(forward, "Base");
		}
		if (name == "Geometry" || name == "DeferredLight")
		{
			if (m_GraphFrameData->DenoiseShadows())
				m_RenderGraph.AddPass(CreateRef<ShadowDenoisePass>(m_GraphFrameData), "Base");
			// Trace against the current jittered opaque frame. TAA resolves
			// the composite before the sky and ordinary transparency.
			if (m_RenderWater)
			{
				auto water = CreateRef<WaterPass>(m_Context, m_GraphFrameData);
				water->SetViewportSize(width, height);
				m_RenderGraph.AddPass(water, "Base");
			}
		}
	}

	if (!skyInserted) m_RenderGraph.AddPass(CreateRef<SkyboxPass>(m_GraphFrameData), "Base");

	if (!m_PostProcessShader)
		m_PostProcessShader = RHIShader::Create("res/shaders/PostProcess.shader");
	const char* postSource = background;
	if (m_PassManager.IsPassEnabled("Transparent"))
		postSource = "Transparent.SceneColor";
	// GPU 路径追踪替换光栅结果作为后处理输入（线性 HDR，需要 Tone Mapping 显示）
	const bool pathTracing = m_PassManager.IsPassEnabled("PathTrace");
	if (pathTracing)
		postSource = "PathTrace.SceneColor";
	std::string postProcessColor;
	if (m_PostProcessShader && !m_PostProcessShader->GetReflection().PushConstants.empty())
		postProcessColor = PostProcess::AddPasses(m_RenderGraph, m_PostProcessShader,
			width, height, m_PostProcess, deferred,
			m_OverscanProjection * currentcamera->GetProj(), postSource);

    if (!m_ViewportPreviewShader) m_ViewportPreviewShader = RHIShader::Create("res/shaders/ViewportPreview.shader");
    const char* previewSources[] = {"", pathTracing ? "PathTrace.SceneColor" : background,
        "Gbuffer.Normal", "Gbuffer.SceneColor", "Gbuffer.MetallicRoughness",
        deferred ? "ForwardOpaque.Velocity" : "Geometry.Velocity", "Gbuffer.Emissive",
        deferred ? "ForwardOpaque.Depth" : "Geometry.Depth", "SSAO.AO", "GTAO.AO", "SurfelGI.Irradiance",
        "SurfelGI.Disks", "SurfelGI.Disks", "SurfelGI.Disks", "SurfelGI.Disks", "SurfelGI.Disks"};
    static_assert(IM_ARRAYSIZE(previewSources) == IM_ARRAYSIZE(PreviewLabels));
    m_ViewportRequestedSource = previewSources[m_ViewportOutput];
    {
        RenderGraph::Scope viewportScope(m_RenderGraph, "Viewport", false);
        m_ViewportConvertPass = CreateRef<ViewportPreviewPass>("ViewportStorage", m_ViewportPreviewShader,
            std::vector<std::string>{m_ViewportRequestedSource, postProcessColor,
                pathTracing ? "PathTrace.SceneColor" : "", "Transparent.SceneColor",
                background, "TAA.SceneColor", "ForwardOpaque.SceneColor", "Geometry.SceneColor"},
            PreviewFormatValues[m_ViewportFormat], glm::vec4(-1, float(m_ViewportCrop.x), float(m_ViewportCrop.y), 0), visibleWidth, visibleHeight);
        m_RenderGraph.AddPass(m_ViewportConvertPass);
        m_RenderGraph.AddPass(CreateRef<ViewportPreviewPass>("ViewportDisplay", m_ViewportPreviewShader,
            std::vector<std::string>{"ViewportStorage.Color"}, Format::RGBA16F,
            glm::vec4(static_cast<float>(m_ViewportChannel), m_ViewportRange.x, m_ViewportRange.y, 0), visibleWidth, visibleHeight));
    }

	m_RenderGraph.Compile();

	const auto taaColor = m_RenderGraph.GetTextureByName("TAA.SceneColor");
	m_TAAOutputAvailable = taaColor.id != InvalidResourceId;
	m_GraphFinalColor = postProcessColor.empty()
		? RGTextureHandle{} : m_RenderGraph.GetTextureByName(postProcessColor);
	if (m_GraphFinalColor.id == InvalidResourceId && pathTracing)
		m_GraphFinalColor = m_RenderGraph.GetTextureByName("PathTrace.SceneColor");
	if (m_GraphFinalColor.id == InvalidResourceId)
		m_GraphFinalColor = m_RenderGraph.GetTextureByName("Transparent.SceneColor");
	if (m_GraphFinalColor.id == InvalidResourceId)
		m_GraphFinalColor = m_RenderGraph.GetTextureByName(background);
	if (m_GraphFinalColor.id == InvalidResourceId)
		m_GraphFinalColor = taaColor;
	if (m_GraphFinalColor.id == InvalidResourceId)
		m_GraphFinalColor = m_RenderGraph.GetTextureByName("ForwardOpaque.SceneColor");
	if (m_GraphFinalColor.id == InvalidResourceId)
		m_GraphFinalColor = m_RenderGraph.GetTextureByName("Geometry.SceneColor");
    const auto previewColor = m_RenderGraph.GetTextureByName("ViewportDisplay.Color");
    if (previewColor.id != InvalidResourceId) m_GraphFinalColor = previewColor;
	m_GraphVelocity = m_RenderGraph.GetTextureByName(deferred ? "ForwardOpaque.Velocity" : "Geometry.Velocity");
	m_ShadowMap = m_RenderGraph.GetTextureByName("ShadowMap.ShadowVis");
	m_LocalShadowMap = m_RenderGraph.GetTextureByName("LocalShadowMap.ShadowVis");

	m_GraphBuiltWidth = width;
	m_GraphBuiltHeight = height;
	m_GraphDirty = false;

	// 打印已注册和启用的 Pass 信息
	auto registeredPasses = RenderPassRegistry::Get().GetRegisteredPassNames();
	Info_Core("[RenderGraph]: Built graph with {} passes (Total registered: {})",
		passes.size(), registeredPasses.size());
}

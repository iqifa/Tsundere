#pragma once
#include<Panels/Panel.h>
#include<Scene/Scene.h>
#include<Pipeline/RenderPass.h>
#include<Pipeline/RenderGraph.h>
#include<Pipeline/RenderPassManager.h>
#include <Pipeline/Passes/PostProcessPass.h>
#include <Pipeline/Passes/ViewportPreviewPass.h>
#include <Platform/RHI/RHIGpuTimer.h>
#include <Panels/RenderGraphViewer.h>
#include "LightingBenchmark.h"
#include <Scene/LightmapBake.h>
#include <chrono>

class SurfelGIPass;

class VulkanExampleLayer :public BasePanel {
public:
	VulkanExampleLayer(Ref<Scene>scene, std::string name = "Example");
	~VulkanExampleLayer() override
	{
		m_PendingGpuBake = false;
		if (m_GpuBakeJob) m_GpuBakeJob->Cancel();
		if (m_BakeProgress) m_BakeProgress->RequestCancel();
	}
	void DrawPostProcessMenu();

private:
	Ref<Scene>m_Context;


	void OnUpdate() override;
	void OnImGuiRender()override;
	void OnEvent(Eventing::Event<>& event) override;


	void ExecuteRenderGraph();
	void BuildRenderGraph(uint32_t width, uint32_t height);
	void DrawSceneViewport();
	void DrawViewportPreviewControls();
	void DrawPostProcessPanel();
	void DrawPathTracingPanel();
	void DrawSSAOPanel();
	void DrawGTAOPanel();
	void DrawViewportTools(const ImVec2& min, const ImVec2& max, bool hovered);
	void DrawSkyboxSettings();
	void SaveSkyboxSettings();
	void DrawLightmapPanel();
	void StepLightmapBake();
	void ReleaseLightmapPreview();
	std::unique_ptr<Lightmap::GpuBakeSession> m_GpuBakeJob;
	std::shared_ptr<Lightmap::BakeProgress> m_BakeProgress;
	std::chrono::steady_clock::time_point m_BakeStartTime{};
	bool m_PendingGpuBake = false;
	std::string m_BakeBackendName;
	uint64_t m_BakeSceneRevision = 0;
	SceneChanges::Versions m_BakeVersions{};
	int m_BakeRays = 16;
	int m_BakeCellSize = static_cast<int>(Lightmap::DefaultCell);
	int m_BakeTexelBudgetM = static_cast<int>(Lightmap::DefaultTexelBudget / 1000000ull);
	bool m_EnforceTexelLimit = false;
	bool m_AutoSaveLightmap = true;
	std::string m_BakeStatus;
	std::weak_ptr<const Lightmap::Data> m_LightmapPreviewOwner;
	Lightmap::Key m_LightmapPreviewKey{ 0, 0 };
	bool m_HasLightmapPreviewKey = false;
	int m_LightmapPreviewFilter = 0; // 0 = Nearest, 1 = Linear
	Ref<RHITexture2D> m_LightmapPreviewTex;
	ImTextureID m_LightmapPreviewImGuiID = ImTextureID_Invalid;

	enum class ViewportTool { Select, Move, Rotate, Scale };
	ViewportTool m_ViewportTool = ViewportTool::Move;
	// Light overlay: type icons (also the pick target for lights) and range wireframes.
	// Ranges are always drawn for the selected light; "All ranges" shows every light.
	bool m_ShowLightIcons = true;
	bool m_ShowAllLightRanges = false;
	struct TransformDrag
	{
		entt::entity entity = entt::null;
		uint64_t sceneRevision = 0;
		int axis = 0;
		Component::Transform start;
		glm::vec2 mouseStart{ 0.0f };
		glm::vec2 direction{ 0.0f };
		float unitsPerPixel = 0.0f;
	};
	TransformDrag m_TransformDrag;

	glm::vec2 m_ViewPortSize{ 0.0f };


	uint32_t m_GraphBuiltWidth = 0;
	uint32_t m_GraphBuiltHeight = 0;
	bool m_GraphDirty = true;
	bool m_RayShadows = true;
	bool m_SurfelGIEnabled = false;
	bool m_SurfelMultiBounce = true;
	bool m_SurfelRayGuiding = true;
	bool m_SurfelLightcuts = false;
	int m_SurfelLightcutSize = 4;
	int m_SurfelRayBudget = 32768;
	Ref<SurfelGIPass> m_SurfelGI;
	bool m_DenoiseShadows = true;
	uint64_t m_SceneRevision = 0;
	uint64_t m_AttemptedSkyboxAsset = 0;
	std::string m_LoadedSkyboxAsset;
	std::string m_SkyboxStatus;
	std::string m_SkyboxConfigPath;
	std::string m_SkyboxSaveStatus;
	bool m_SkyboxChecked = false;
	uint64_t m_SkyboxAssetRevision = 0;
	uint64_t m_SkyboxContentRevision = 0; // AssetDatabase::ContentRevision of the loaded cubemap
	PostProcess::Settings m_PostProcess;
	bool m_ShowPostProcessPanel = false;
	int m_PostProcessSelection = 0;
	Ref<RHIShader> m_PostProcessShader;
    Ref<RHIShader> m_ViewportPreviewShader;
    Ref<ViewportPreviewPass> m_ViewportConvertPass;
    int m_SurfelDiskStride = 8;
    int m_ViewportOutput = 0, m_ViewportFormat = 4, m_ViewportChannel = 0;
    glm::vec2 m_ViewportRange{0.0f, 1.0f};
    std::string m_ViewportRequestedSource;


	Ref<RGFrameData> m_GraphFrameData;
	RGTextureHandle m_GraphFinalColor;
	RGTextureHandle m_GraphVelocity;
	RGTextureHandle m_ShadowMap;
	RGTextureHandle m_LocalShadowMap;

	RHITexture2D* m_FinalColorTexture = nullptr;
	ImTextureID m_FinalColorImGuiID = ImTextureID_Invalid;
	RHITexture2D* m_ShadowMapTexture = nullptr;
	ImTextureID m_ShadowMapImGuiID = ImTextureID_Invalid;
	RHITexture2D* m_LocalShadowMapTexture = nullptr;
	ImTextureID m_LocalShadowMapImGuiID = ImTextureID_Invalid;
	

	Ref<RHIGpuTimer> m_GraphTimer;
	RenderGraph m_RenderGraph;
	RenderPassManager m_PassManager;  // Pass 管理器
	RenderGraphViewer m_GraphViewer;  // Window -> Render Graph
	bool m_GeometryMSAAEnabled = true;
	LightingBenchmark m_Benchmark;
	bool m_ClusteredLights = true;
	bool m_TAAOutputAvailable = false;


	bool m_ViewportCameraControl = false;
	bool m_ShowPassManager = true;  // 是否显示 Pass 管理面板

};

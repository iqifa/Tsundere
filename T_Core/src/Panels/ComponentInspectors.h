#pragma once

#include "Core/Assets/AssetDatabase.h"
#include "ExternalFiles.h"
#include "GLHead.h"
#include "Platform/RHI/RHITextureLibrary.h"
#include "Panels/MaterialInspectorPanel.h"
#include "Panels/MeshFilePath.h"
#include "Platform/FileDialog.h"
#include "Input/Input.h"
#include "Widget.h"
#include "Scene/Scene.h"
#include "Scene/SceneChanges.h"
#include "Core/Threading/ResourceLoader.h"
#include <cstdio>
#include <unordered_set>

// ============================================================================
// Inspector free functions
// ============================================================================

inline void RenderTagInspector(Entity& entity)
{
	if (ImGui::CollapsingHeader("Tag", ImGuiTreeNodeFlags_AllowItemOverlap))
	{
		auto& tag = entity.GetComponent<Tag>();
		if (ImGui::Checkbox("Active##Tag", &tag.Active))
			SceneChanges::NotifyActivation();
		ImGui::SameLine();
		if (ImGui::Checkbox("Static##Tag", &tag.Static))
			SceneChanges::Notify(SceneChanges::Category::InstanceSet);
		ImGui::SetItemTooltip("Include this mesh in the static lightmap bake.");
		char buffer[256];
		memset(buffer, 0, sizeof(buffer));
		strcpy_s(buffer, sizeof(buffer), tag.tag.c_str());
		if (ImGui::InputText("##Tag", buffer, sizeof(buffer)))
			tag.tag = std::string(buffer);
	}
}

inline void RenderTransformInspector(Entity& entity)
{
	if (ImGui::CollapsingHeader("Transform", ImGuiTreeNodeFlags_AllowItemOverlap))
	{
		auto& t = entity.GetComponent<Transform>();
		const Transform before = t;
		ImGui::PushID("##Transform");

		ImGui::Columns(2);
		ImGui::SetColumnWidth(0, 100.0f);
		ImGui::Text("Position");
		ImGui::NextColumn();
		ImGui::DragFloat3("##Pos", &t.Position[0], 0.05f);
		ImGui::NextColumn();

		ImGui::Text("Rotation");
		ImGui::NextColumn();
		ImGui::DragFloat3("##Rot", &t.Rotation[0], 0.05f);
		ImGui::NextColumn();

		ImGui::Text("Scale");
		ImGui::NextColumn();
		ImGui::DragFloat3("##Scale", &t.Scale[0], 0.05f);
		ImGui::Columns(1);
		ImGui::PopID();
		if (before.Position != t.Position || before.Rotation != t.Rotation || before.Scale != t.Scale)
			SceneChanges::NotifyTransform(entity.m_Scene->m_Registry, entity.m_EntityHandle);
	}
}

inline void RenderLightInspector(Entity& entity)
{
	ImGui::PushID("##Light");

	bool open = ImGui::CollapsingHeader("Light",
		ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_AllowItemOverlap);

	float btnW = ImGui::CalcTextSize("-").x + ImGui::GetStyle().FramePadding.x * 2;
	ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - btnW);
	if (ImGui::SmallButton("-"))
	{
		entity.RemoveComponent<Light>();
		ImGui::PopID();
		return;
	}

	if (open)
	{
		using LightType = Light::LightType;
		auto& light = entity.GetComponent<Light>();
		// 控件很多：整体比较前后内容，任何字段变了都通知（不必逐个控件记得标脏）
		const Light before = light;
		struct NotifyOnChange
		{
			const Light& before;
			const Light& after;
			~NotifyOnChange()
			{
				if (before.type != after.type || before.Color != after.Color || before.Intensity != after.Intensity ||
					before.Ambient != after.Ambient || before.SourceRadius != after.SourceRadius ||
					std::memcmp(before.Params.Data, after.Params.Data, sizeof(before.Params.Data)) != 0)
					SceneChanges::Notify(SceneChanges::Category::Lights);
			}
		} notifyOnChange{ before, light };

		ImGui::Columns(2);
		ImGui::SetColumnWidth(0, 100.0f);

		static const char* s_TypeNames[] = { "Directional", "Point", "Spot", "Area" };
		int typeIdx = static_cast<int>(light.type);
		ImGui::Text("Type");
		ImGui::NextColumn();
		if (ImGui::Combo("##lType", &typeIdx, s_TypeNames, IM_ARRAYSIZE(s_TypeNames)))
		{
			light.type = static_cast<LightType>(typeIdx);
			light.ResetParams();
		}
		ImGui::NextColumn();

		ImGui::Text("Color");
		ImGui::NextColumn();
		ImGui::ColorEdit3("##lColor", &light.Color[0]);
		ImGui::NextColumn();

		ImGui::Text("Intensity");
		ImGui::NextColumn();
		ImGui::DragFloat("##lIntensity", &light.Intensity, 0.05f, 0.0f, 200.0f);
		ImGui::NextColumn();

		if (light.type != LightType::Point)
		{
			// 方向由 Transform 的 Rotation 控制，这里只显示结果。
			const glm::vec3 dir = LightDirection(entity.GetComponent<Transform>());
			ImGui::Text("Direction");
			ImGui::NextColumn();
			ImGui::TextDisabled("%.2f, %.2f, %.2f", dir.x, dir.y, dir.z);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Driven by Transform rotation (local -Y axis)");
			ImGui::NextColumn();
		}

		switch (light.type)
		{
		case LightType::Directional:
			ImGui::Text("Ambient");
			ImGui::NextColumn();
			ImGui::DragFloat("##lAmbient", &light.Ambient, 0.01f, 0.0f, 1.0f);
			ImGui::NextColumn();

			ImGui::Text("Angular Radius");
			ImGui::NextColumn();
			ImGui::DragFloat("##lSourceRadius", &light.SourceRadius, 0.05f, 0.0f, 45.0f, "%.2f deg");
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Sun disk half-angle for solid-angle soft shadows (0 = sharp, real sun ~0.265 deg)");
			ImGui::NextColumn();
			break;

		case LightType::Point:
			ImGui::Text("Radius");
			ImGui::NextColumn();
			ImGui::DragFloat("##lRadius", &light.Params.Attenuation.Radius, 0.05f, 0.0f, 100.0f);
			ImGui::NextColumn();

			ImGui::Text("Falloff");
			ImGui::NextColumn();
			ImGui::DragFloat("##lFalloff", &light.Params.Attenuation.Falloff, 0.05f, 0.1f, 8.0f);
			ImGui::NextColumn();

			ImGui::Text("Source Radius");
			ImGui::NextColumn();
			ImGui::DragFloat("##lSourceRadius", &light.SourceRadius, 0.02f, 0.0f, 20.0f);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Physical sphere bulb radius for solid-angle soft shadows (0 = punctual)");
			ImGui::NextColumn();
			break;

		case LightType::Spot:
		{
			auto& spot = light.Params.Spot;
			ImGui::Text("Radius");
			ImGui::NextColumn();
			ImGui::DragFloat("##lRadius", &spot.Radius, 0.05f, 0.0f, 100.0f);
			ImGui::NextColumn();

			ImGui::Text("Falloff");
			ImGui::NextColumn();
			ImGui::DragFloat("##lFalloff", &spot.Falloff, 0.05f, 0.1f, 8.0f);
			ImGui::NextColumn();

			ImGui::Text("Inner Angle");
			ImGui::NextColumn();
			ImGui::DragFloat("##lInner", &spot.InnerAngle, 0.1f, 0.0f, spot.OuterAngle);
			ImGui::NextColumn();

			ImGui::Text("Outer Angle");
			ImGui::NextColumn();
			ImGui::DragFloat("##lOuter", &spot.OuterAngle, 0.1f, spot.InnerAngle, 89.0f);
			ImGui::NextColumn();

			ImGui::Text("Source Radius");
			ImGui::NextColumn();
			ImGui::DragFloat("##lSourceRadius", &light.SourceRadius, 0.02f, 0.0f, 20.0f);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Physical sphere bulb radius for solid-angle soft shadows (0 = punctual)");
			ImGui::NextColumn();
			break;
		}

		case LightType::Area:
		{
			auto& area = light.Params.Area;
			static const char* s_ShapeNames[] = { "Rectangle", "Disk" };
			int shape = static_cast<int>(area.Shape);
			ImGui::Text("Shape");
			ImGui::NextColumn();
			if (ImGui::Combo("##lShape", &shape, s_ShapeNames, IM_ARRAYSIZE(s_ShapeNames)))
				area.Shape = static_cast<uint32_t>(shape);
			ImGui::NextColumn();

			const bool isDisk = area.Shape == 1;
			ImGui::Text(isDisk ? "Diameter" : "Width");
			ImGui::NextColumn();
			ImGui::DragFloat("##lWidth", &area.Width, 0.05f, 0.01f, 100.0f);
			ImGui::NextColumn();

			if (!isDisk)
			{
				ImGui::Text("Height");
				ImGui::NextColumn();
				ImGui::DragFloat("##lHeight", &area.Height, 0.05f, 0.01f, 100.0f);
				ImGui::NextColumn();
			}
			break;
		}
		}

		ImGui::Columns(1);
	}

	ImGui::PopID();
}

// --- MeshRender inspector: model selection + material list -------------------

inline void RenderMeshRenderInspector(Entity& entity)
{
	if (!entity.HasComponent<MeshRender>())
		return;

	auto& meshrender = entity.GetComponent<MeshRender>();

	ImGui::PushID("##MeshRender");

	bool open = ImGui::CollapsingHeader("MeshRender",
		ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_AllowItemOverlap);

	float btnW_minus = ImGui::CalcTextSize("-").x + ImGui::GetStyle().FramePadding.x * 2;
	float btnW_plus = ImGui::CalcTextSize("+").x + ImGui::GetStyle().FramePadding.x * 2;
	ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - btnW_minus - btnW_plus - 4);
	if (ImGui::SmallButton("+"))
	{
		meshrender.materials.push_back(Engine::MaterialLibrary::CreateModelDefault());
		SceneChanges::NotifyMaterialAssignment();
	}
	ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - btnW_minus);
	if (ImGui::SmallButton("-"))
	{
		entity.RemoveComponent<MeshRender>();
		// 组件移除由 EnTT 信号自动通知
		ImGui::PopID();
		return;
	}

	if (open)
	{
		// --- Model file selector ---
		ImGui::Columns(2);
		ImGui::SetColumnWidth(0, 100.0f);

		ImGui::Text("Model");
		ImGui::NextColumn();

		std::string preview = meshrender.ModelPath.empty()
			? "<none>"
			: meshrender.ModelPath.substr(meshrender.ModelPath.find_last_of("/\\") + 1);

		if (ImGui::BeginCombo("##ModelPath", preview.c_str()))
		{
			std::unordered_set<std::string> seen;
			auto addModel = [&](const std::string& path, const char* id)
			{
				const std::string key = Engine::AssetDatabase::NormalizePath(path);
				if (!seen.insert(key).second)
					return;
				ImGui::PushID(id);
				const bool selected = !meshrender.ModelPath.empty()
					&& key == Engine::AssetDatabase::NormalizePath(meshrender.ModelPath);
				const std::string display = path.substr(path.find_last_of("/\\") + 1);
				if (ImGui::Selectable(display.c_str(), selected))
				{
					meshrender.ModelPath = path;
					SceneChanges::NotifyModelBinding();
				}
				if (selected)
					ImGui::SetItemDefaultFocus();
				ImGui::PopID();
			};

			for (const auto& record : Engine::AssetDatabase::GetByKind(Engine::AssetKind::Model))
			{
				char uidLabel[32];
				std::snprintf(uidLabel, sizeof(uidLabel), "%llu",
					static_cast<unsigned long long>(record.uid));
				addModel(record.path, uidLabel);
			}
			for (const auto& path : My_map::GetModelPaths())
				addModel(path, path.c_str());
			ImGui::EndCombo();
		}
		ImGui::SameLine();
		if (ImGui::SmallButton("..."))
		{
			std::string importPath = OpenModelFileDialog();
			if (!importPath.empty())
			{
				My_map::AddModelPath(importPath);
				Engine::ResourceLoader::RequestModelLoad(importPath);
				meshrender.ModelPath = importPath;
				SceneChanges::NotifyModelBinding();
			}
		}
		ImGui::Columns(1);

		// --- Material slots per mesh ---
		Ref<Model> model = meshrender.ModelPath.empty()
			? nullptr
			: My_map::GetModel(meshrender.ModelPath);

		if (model && meshrender.materials.size() != model->meshes.size())
		{
			size_t meshCount = model->meshes.size();
			meshrender.materials.resize(meshCount);
			for (size_t i = 0; i < meshCount; i++)
			{
				if (!meshrender.materials[i])
					meshrender.materials[i] = Engine::MaterialLibrary::CreateModelDefault(static_cast<int>(i));
			}
			SceneChanges::NotifyMaterialAssignment();
		}

		if (!meshrender.materials.empty())
		{
			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Text("Materials:");

			size_t count = model
				? (::std::min)(model->meshes.size(), meshrender.materials.size())
				: meshrender.materials.size();
			for (size_t i = 0; i < count; i++)
			{
				std::string shaderName = "none";
				if (meshrender.materials[i] && meshrender.materials[i]->GetShader())
				{
					shaderName = meshrender.materials[i]->GetShader()->GetPath();
					shaderName = shaderName.substr(shaderName.find_last_of("/\\") + 1);
				}

				std::string matName = meshrender.materials[i] ? meshrender.materials[i]->GetName() : "<null>";
				std::string label = "Mesh[" + std::to_string(i) + "]: " + matName + " (" + shaderName + ")";
				ImGui::TextUnformatted(label.c_str());
			}
		}
	}

	ImGui::PopID();
}

// Material parameter editing lives in MaterialInspectorPanel.h
// (RenderMaterialInspector), driven by shader reflection.

// ============================================================================
// Add component functions
// ============================================================================

inline void AddLightComponent(Entity& entity)
{
	if (!entity.HasComponent<Light>())
		entity.AddComponent<Light>().ResetParams();
	else
		Warn_Core("Component Light already exists");
}

inline void AddMeshRenderComponent(Entity& entity)
{
	if (!entity.HasComponent<MeshRender>())
	{
		auto& mr = entity.AddComponent<MeshRender>();
		mr.materials.push_back(Engine::MaterialLibrary::CreateModelDefault());
		Info_Core("AddComponent: MeshRender with default material");
		SceneChanges::NotifyMaterialAssignment();   // emplace 已由信号通知；之后又填了材质槽
	}
}

inline void AddMaterialToMeshRender(Entity& entity)
{
	if (entity.HasComponent<MeshRender>())
	{
		auto& mr = entity.GetComponent<MeshRender>();
		mr.materials.push_back(Engine::MaterialLibrary::CreateModelDefault());
		Info_Core("AddComponent: Material added to MeshRender");
		SceneChanges::NotifyMaterialAssignment();
	}
	else
	{
		Warn_Core("Add MeshRender first before adding Material");
	}
}

// ============================================================================
// Registry — maps keyed by type_hash, populated by static initializers
// ============================================================================

inline std::unordered_map<entt::id_type, std::function<void(Entity&)>> s_RenderFns;
inline std::unordered_map<entt::id_type, std::function<void(Entity&)>> s_AddFns;
inline std::vector<std::string> s_AddableNames;

struct ComponentRegistrar
{
	template<typename T>
	static void Register(const char* name,
		std::function<void(Entity&)> renderFn = nullptr,
		std::function<void(Entity&)> addFn = nullptr)
	{
		auto typeId = entt::type_hash<T>::value();
		entt::meta<T>().type(entt::hashed_string{ name });

		if (renderFn)
			s_RenderFns[typeId] = std::move(renderFn);

		if (addFn)
		{
			s_AddFns[entt::hashed_string{ name }] = std::move(addFn);
			s_AddableNames.push_back(name);
		}
	}
};

inline const auto s_RegMeta_Tag = []() {
	ComponentRegistrar::Register<Tag>("Tag", RenderTagInspector);
	return 0;
}();

inline const auto s_RegMeta_Transform = []() {
	ComponentRegistrar::Register<Transform>("Transform", RenderTransformInspector);
	return 0;
}();

inline const auto s_RegMeta_Light = []() {
	ComponentRegistrar::Register<Light>("Light",
		RenderLightInspector, AddLightComponent);
	return 0;
}();

inline const auto s_RegMeta_MeshRender = []() {
	ComponentRegistrar::Register<MeshRender>("MeshRender",
		RenderMeshRenderInspector, AddMeshRenderComponent);
	s_AddableNames.push_back("Material");
	return 0;
}();

// ============================================================================
// Runtime discovery helpers — called from Inspect panel
// ============================================================================

inline void DiscoverAndRenderComponents(Entity& entity)
{
	auto h = entt::handle{ entity.m_Scene->m_Registry, static_cast<entt::entity>(entity) };
	for (auto&& [type_id, storage] : h.storage())
	{
		auto it = s_RenderFns.find(type_id);
		if (it != s_RenderFns.end())
			it->second(entity);
	}
}

inline std::vector<std::string> GetAddableComponentNames()
{
	return s_AddableNames;
}

inline void DispatchAddComponent(const std::string& name, Entity& entity)
{
	if (name == "Material")
	{
		AddMaterialToMeshRender(entity);
		return;
	}

	auto id = entt::hashed_string{ name.c_str() };
	auto it = s_AddFns.find(id);
	if (it != s_AddFns.end())
		it->second(entity);
}

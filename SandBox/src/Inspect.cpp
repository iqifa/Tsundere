#include "Inspect.h"
#include "Platform/FileDialog.h"
#include "Scene/SceneSerializer.h"
#include "Panels/AssetPicker.h"
#include <algorithm>

Inspect::Inspect(Ref<Scene> scene, std::string name) : BasePanel(name)
{
	m_Context = scene;
}

void Inspect::RememberSceneAsset()
{
 m_SceneAssetUid = 0;
 if (!m_Assets) return;
 m_Assets->Refresh();
 for (const auto& asset : Engine::AssetDatabase::GetByKind(Engine::AssetKind::Scene))
  if (asset.path == Engine::AssetDatabase::NormalizePath(m_SceneFile))
   m_SceneAssetUid = asset.uid;
}

void Inspect::LoadScene(const std::string& path)
{
 if (m_Assets) Engine::AssetDatabase::Sync(m_Assets->GetRootDirectory());
 if (path.empty() || !SceneSerializer::Load(*m_Context, path, m_SceneFileError)) return;
 m_SelectedContext = null;
 m_SceneFile = path;
 RememberSceneAsset();
}

void Inspect::SaveScene(bool saveAs)
{
 // Follow the stable asset UID when the scene or its directory is renamed.
 if (m_SceneAssetUid && m_Assets)
 {
  Engine::AssetDatabase::Sync(m_Assets->GetRootDirectory());
  bool found = false;
  for (const auto& asset : Engine::AssetDatabase::GetByKind(Engine::AssetKind::Scene))
   if (asset.uid == m_SceneAssetUid) { m_SceneFile = asset.path; found = true; break; }
  if (!found) saveAs = true;
 }
 std::string path = m_SceneFile;
 if (saveAs || path.empty())
 {
  const std::string directory = m_Assets ? m_Assets->GetRootDirectory().string() : "";
  path = SaveFileDialog("Tsundere Scene\0*.tscene\0", "tscene", directory.c_str());
 }
 if (path.empty() || !SceneSerializer::Save(*m_Context, path, m_SceneFileError)) return;
 m_SceneFile = path;
 RememberSceneAsset();
}

void Inspect::UnloadScene()
{
	if (m_Context)
		m_Context->Clear();
	m_SelectedContext = null;
	m_SceneFile.clear();
	m_SceneAssetUid = 0;
	m_SceneFileError.clear();
}

void Inspect::OnUpdate()
{
}

void Inspect::OnImGuiRender()
{
	ImGui::Begin(m_HeadTitle.c_str());

	if (m_Context->m_Registry.valid(m_SelectedContext))
	{
		Entity entity{ m_Context.get(), m_SelectedContext };

		DiscoverAndRenderComponents(entity);
		RenderMaterialInspector(entity);

		if (ImGui::Button("Add Component"))
			ImGui::OpenPopup("AddComponentPopup");

		if (ImGui::BeginPopup("AddComponentPopup"))
		{
			for (const auto& name : GetAddableComponentNames())
			{
				if (ImGui::MenuItem(name.c_str()))
				{
					DispatchAddComponent(name, entity);
					ImGui::CloseCurrentPopup();
				}
			}
			ImGui::EndPopup();
		}
	}

	ImGui::End();

	ImGui::Begin("Hire");
	if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S, false))
		SaveScene(ImGui::GetIO().KeyShift);
	const bool hasEntities = m_Context && !m_Context->m_Registry.view<Component::ID>().empty();
	const bool canUnload = !m_SceneFile.empty() || hasEntities;
	{
		std::string sceneLabel = "Untitled Scene";
		if (!m_SceneFile.empty())
		{
			const auto registeredPath = Engine::AssetDatabase::Resolve(m_SceneAssetUid, Engine::AssetKind::Scene);
			sceneLabel = AssetPicker::Name(registeredPath.empty() ? m_SceneFile : registeredPath);
		}
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(sceneLabel.c_str());
		if (ImGui::BeginDragDropTarget())
		{
			const ImGuiPayload* peek = ImGui::GetDragDropPayload();
			if (peek && peek->IsDataType("SCENE_ENTITY") && peek->DataSize == sizeof(entt::entity))
			{
				const entt::entity dragged = *static_cast<const entt::entity*>(peek->Data);
				if (m_Context->m_Registry.valid(dragged) &&
					Entity{ m_Context.get(), dragged }.GetComponent<Parent>().parent != entt::null)
				{
					if (ImGui::AcceptDragDropPayload("SCENE_ENTITY"))
					{
						m_PendingReparentChild = dragged;
						m_PendingReparentNewParent = entt::null;
						m_HasPendingReparent = true;
					}
				}
			}
			ImGui::EndDragDropTarget();
		}
		ImGui::SameLine();
		const float btnW = ImGui::CalcTextSize("Unload").x + ImGui::GetStyle().FramePadding.x * 2.0f;
		const float rightX = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - btnW;
		if (rightX > ImGui::GetCursorPosX())
			ImGui::SetCursorPosX(rightX);
		ImGui::BeginDisabled(!canUnload);
		if (ImGui::Button("Unload"))
			UnloadScene();
		ImGui::EndDisabled();
	}
	if (!m_SceneFileError.empty()) ImGui::TextWrapped("%s", m_SceneFileError.c_str());
	ImGui::Separator();

	for (auto entityID : m_Context->m_Registry.view<Top>())
	{
		Entity entity = Entity{ m_Context.get(),entityID };

		DrawEntityNode(entity);
	}

	const ImVec2 avail = ImGui::GetContentRegionAvail();
	ImGui::Dummy(ImVec2(std::max(avail.x, 1.0f), std::max(avail.y, 48.0f)));
	const bool emptyAreaHovered = ImGui::IsItemHovered();
	if (ImGui::BeginDragDropTarget())
	{
		const ImGuiPayload* peek = ImGui::GetDragDropPayload();
		if (peek && peek->IsDataType("SCENE_ENTITY") && peek->DataSize == sizeof(entt::entity))
		{
			const entt::entity dragged = *static_cast<const entt::entity*>(peek->Data);
			if (m_Context->m_Registry.valid(dragged) &&
				Entity{ m_Context.get(), dragged }.GetComponent<Parent>().parent != entt::null)
			{
				if (ImGui::AcceptDragDropPayload("SCENE_ENTITY"))
				{
					m_PendingReparentChild = dragged;
					m_PendingReparentNewParent = entt::null;
					m_HasPendingReparent = true;
				}
			}
		}
		ImGui::EndDragDropTarget();
	}

	if (m_HasPendingReparent)
	{
		if (m_Context->m_Registry.valid(m_PendingReparentChild))
		{
			Entity child{ m_Context.get(), m_PendingReparentChild };
			if (child.SetParent(m_PendingReparentNewParent) && m_PendingReparentNewParent != entt::null)
				m_ExpandEntityNextFrame = m_PendingReparentNewParent;
		}
		m_HasPendingReparent = false;
		m_PendingReparentChild = entt::null;
		m_PendingReparentNewParent = entt::null;
	}

	if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsWindowHovered() &&
		(!ImGui::IsAnyItemHovered() || emptyAreaHovered))
		m_SelectedContext = null;

	if (ImGui::BeginPopupContextWindow(0, 1))
	{
		if (ImGui::MenuItem("Create Empty Entity"))
		{
			Entity entity = m_Context->CreateEntity("Empty Entity");
			if (m_SelectedContext != null)
			{
				Entity{ m_Context.get(),m_SelectedContext }.addchildwithchangeparent(entity);
			}

		}
		if (m_SelectedContext != null && m_Context->m_Registry.valid(m_SelectedContext)) {
			if (Entity{ m_Context.get(), m_SelectedContext }.GetComponent<Parent>().parent != entt::null)
			{
				if (ImGui::MenuItem("Unparent (Move to Root)"))
					Entity{ m_Context.get(), m_SelectedContext }.SetParent(entt::null);
			}
			if (ImGui::MenuItem("Delete"))
			{
				for (auto entityID : m_Context->m_Registry.view<ID>())
				{
					Info_Core((int)entityID);
				}
				m_Context->DestoryEntity(Entity{ m_Context.get(),m_SelectedContext });
				m_SelectedContext = null;
				// MeshRender / Light 的销毁由 EnTT 信号自动通知 SceneChanges
			}
		}
		ImGui::Separator();
		if (ImGui::MenuItem("Save Scene", "Ctrl+S"))
			SaveScene(false);
		if (ImGui::MenuItem("Save Scene As...", "Ctrl+Shift+S"))
			SaveScene(true);
		if (ImGui::MenuItem("Unload Scene", nullptr, false, canUnload))
			UnloadScene();

		ImGui::EndPopup();
	}
	ImGui::End();
}

void Inspect::OnEvent(Eventing::Event<>& event)
{
}

void Inspect::DrawEntityNode(Entity entity)
{
	auto& tag = entity.GetComponent<Tag>();
	const bool hasChildren = !entity.GetComponent<Child>().children.empty();

	if (m_ExpandEntityNextFrame == entity.m_EntityHandle)
	{
		ImGui::SetNextItemOpen(true, ImGuiCond_Always);
		m_ExpandEntityNextFrame = entt::null;
	}

	ImGuiTreeNodeFlags flags =
		(m_SelectedContext == entity ? ImGuiTreeNodeFlags_Selected : 0) |
		ImGuiTreeNodeFlags_OpenOnArrow |
		ImGuiTreeNodeFlags_OpenOnDoubleClick |
		ImGuiTreeNodeFlags_SpanAvailWidth;
	if (!hasChildren)
		flags |= ImGuiTreeNodeFlags_Leaf;

	bool opened = ImGui::TreeNodeEx(
		(void*)(intptr_t)(uint32_t)(entt::entity)entity,
		flags,
		"%s",
		tag.tag.c_str());

	if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen())
	{
		m_SelectedContext = entity;
		Info_Core("Switch Select" + Entity{ m_Context.get(),m_SelectedContext }.GetComponent<Tag>().tag);
	}

	if (ImGui::BeginDragDropSource())
	{
		entt::entity payloadEntity = entity.m_EntityHandle;
		ImGui::SetDragDropPayload("SCENE_ENTITY", &payloadEntity, sizeof(entt::entity));
		ImGui::TextUnformatted(tag.tag.c_str());
		ImGui::EndDragDropSource();
	}

	if (ImGui::BeginDragDropTarget())
	{
		const ImGuiPayload* peek = ImGui::GetDragDropPayload();
		if (peek && peek->IsDataType("SCENE_ENTITY") && peek->DataSize == sizeof(entt::entity))
		{
			const entt::entity dragged = *static_cast<const entt::entity*>(peek->Data);
			if (m_Context->m_Registry.valid(dragged))
			{
				Entity draggedEntity{ m_Context.get(), dragged };
				if (draggedEntity.CanReparentTo(entity.m_EntityHandle) &&
					draggedEntity.GetComponent<Parent>().parent != entity.m_EntityHandle)
				{
					if (ImGui::AcceptDragDropPayload("SCENE_ENTITY"))
					{
						m_PendingReparentChild = dragged;
						m_PendingReparentNewParent = entity.m_EntityHandle;
						m_HasPendingReparent = true;
					}
				}
			}
		}
		ImGui::EndDragDropTarget();
	}

	if (opened)
	{
		for (auto childID : entity.GetComponent<Child>().children)
		{
			if (!m_Context->m_Registry.valid(childID))
				continue;
			Entity child = Entity{ m_Context.get(), childID };
			DrawEntityNode(child);
		}
		ImGui::TreePop();
	}
}

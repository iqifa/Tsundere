#pragma once

#include"entt/entt.hpp"
#include"Entity.h"
#include"Debug/Debug.h"
#include"Scene/SceneChanges.h"
#include "Scene/LightmapData.h"
class Entity;
class Scene {
private:
	//unordered_map<UID, entity>m_EntityMap;

public:
	entt::registry m_Registry;
	uint64_t Revision = 0;
	std::shared_ptr<Lightmap::Data> lightmap;
	std::string FilePath;

	// MeshRender / Light 的增删和 patch 自动发出 SceneChanges 通知。
	// SceneSerializer 用 registry.swap 换入新场景：两边都挂了信号，换完照样有效。
	Scene() { SceneChanges::Attach(m_Registry); }

	bool IsActive(entt::entity entity) const
	{
		// Bound the walk so malformed parent cycles cannot hang rendering.
		size_t remaining = m_Registry.storage<entt::entity>()->size();
		while (entity != entt::null && remaining-- > 0)
		{
			if (!m_Registry.valid(entity)) return false;
			const auto* tag = m_Registry.try_get<Component::Tag>(entity);
			if (tag && !tag->Active) return false;
			const auto* parent = m_Registry.try_get<Component::Parent>(entity);
			entity = parent ? parent->parent : entt::null;
		}
		return entity == entt::null;
	}
	template<typename T>
	void OnaddComponent(Entity& entity, T& Component) {}
	void DestoryEntity(Entity Destory)
	{
		Destory.setparenwithdelself(null);

		DestoryChild(Destory);
		Info_Core("Delete {}", Destory.GetComponent<Tag>().tag);
		m_Registry.destroy(Destory);
	}
	void DestoryChild(Entity parent)
	{
		auto& child_componrnt = parent.GetComponent<Child>();
		for (auto childID : child_componrnt.children)
		{
			Entity child_entity{ this,childID };
			DestoryChild(child_entity);
			Info_Core("Delete {}", child_entity.GetComponent<Tag>().tag);
			m_Registry.destroy(child_entity);
		}
	}
	Entity CreateEntity(const std::string& name)
	{
		return CreateEntityWithUID(UID(), name);
	}
	Entity CreateEntityWithUID(UID UID, const std::string& name)
	{
		Entity entity = { this,m_Registry.create() };
		entity.AddComponent<ID>(UID);
		entity.AddComponent<Top>();
		entity.AddComponent<Child>();
		entity.AddComponent<Parent>();
		entity.AddComponent<Transform>();
		auto& tag = entity.AddComponent<Tag>();
		tag.tag = name.empty() ? "Entity" : name;

		//m_EntityMap[UID] = entity; 

		return entity;
	}
	void Clear()
	{
		m_Registry.clear();
		lightmap.reset();
		FilePath.clear();
		++Revision;
	}
	void Render()
	{
		
	}
	friend class Entity;

};

inline bool Entity::IsDescendantOf(entt::entity potentialAncestor) const
{
	if (!m_Scene || potentialAncestor == entt::null)
		return false;
	const auto& registry = m_Scene->m_Registry;
	entt::entity current = m_EntityHandle;
	size_t remaining = registry.storage<entt::entity>()->size();
	while (current != entt::null && remaining-- > 0)
	{
		if (!registry.valid(current))
			return false;
		if (current == potentialAncestor)
			return true;
		const auto* parent = registry.try_get<Component::Parent>(current);
		current = parent ? parent->parent : entt::null;
	}
	return false;
}

inline bool Entity::CanReparentTo(entt::entity newParent) const
{
	if (!m_Scene || !m_Scene->m_Registry.valid(m_EntityHandle))
		return false;
	if (newParent == entt::null)
		return true;
	if (!m_Scene->m_Registry.valid(newParent))
		return false;
	if (newParent == m_EntityHandle)
		return false;
	return !Entity{ m_Scene, newParent }.IsDescendantOf(m_EntityHandle);
}

inline bool Entity::SetParent(entt::entity parentID)
{
	if (!CanReparentTo(parentID))
		return false;

	auto& prepar = GetComponent<Parent>();
	if (parentID == prepar.parent)
		return false;

	if (prepar.parent == entt::null)
	{
		RemoveComponent<Top>();
	}
	else if (m_Scene->m_Registry.valid(prepar.parent))
	{
		Entity{ m_Scene, prepar.parent }.GetComponent<Child>().removeChild(m_EntityHandle);
	}

	if (parentID == entt::null)
	{
		if (!HasComponent<Top>())
			AddComponent<Top>();
	}
	else
	{
		Entity{ m_Scene, parentID }.GetComponent<Child>().addChild(m_EntityHandle);
	}

	prepar.ChangeParent(parentID);
	SceneChanges::NotifyActivation();
	return true;
}

inline void Entity::addchildwithchangeparent(entt::entity childID)
{
	if (!m_Scene || !m_Scene->m_Registry.valid(childID))
		return;
	Entity{ m_Scene, childID }.SetParent(m_EntityHandle);
}

inline void Entity::setparenwithdelself(entt::entity parentID)
{
	SetParent(parentID);
}

#pragma once
#include"entt/entt.hpp"
#include"Scene/Component.h"
#include"Core/Material.h"
#include"Scene/SceneChanges.h"
using namespace Component;
using namespace entt;

class Scene;

class  Entity
{
	friend class Scene;
public:
	Scene* m_Scene = nullptr;
	entity m_EntityHandle{ null };
public:
	Entity() = default;
	Entity(Scene* sence, entity handle) :m_Scene(sence), m_EntityHandle(handle) {}
	Entity(const Entity& other) = default;
	~Entity() = default;

	void addchild(entt::entity childID)
	{
		GetComponent<Child>().addChild(childID);
	}
	void delchild(entt::entity childID)
	{
		GetComponent<Child>().removeChild(childID);
	}
	void changeparent(entt::entity parentID)
	{
		GetComponent<Parent>().ChangeParent(parentID);
	}

	bool IsDescendantOf(entt::entity potentialAncestor) const;
	bool CanReparentTo(entt::entity newParent) const;
	bool SetParent(entt::entity parentID);

	void addchildwithchangeparent(entt::entity childID);
	void setparenwithdelself(entt::entity parentID);

	void Draw() {}

	template<typename T, typename...Args>
	T& AddComponent(Args&&...args)
	{
		if (HasComponent<T>())
		{

			//TODO:
			Error_Core("Component Has Exist!!!");
			T& component = m_Scene->m_Registry.get<T>(m_EntityHandle);
			return component;
		}
		T& component = m_Scene->m_Registry.emplace<T>(m_EntityHandle, std::forward<Args>(args)...);
		m_Scene->OnaddComponent(*this, component);
		return component;
	}
	template<typename T>
	T& GetComponent()
	{
		return m_Scene->m_Registry.get<T>(m_EntityHandle);
	}
	template<typename T>
	bool HasComponent()
	{
		return m_Scene->m_Registry.any_of<T>(m_EntityHandle);
	}

	template<typename T>
	void RemoveComponent()
	{
		if (HasComponent<T>())
			m_Scene->m_Registry.remove<T>(m_EntityHandle);
	}


	UID& GetUID() { return GetComponent<ID>().id; }
	bool operator== (const Entity& other)const { return m_EntityHandle == other.m_EntityHandle && m_Scene == other.m_Scene; }
	bool operator!=(const Entity& other)const { return !(*this == other); }
	operator bool() { return m_EntityHandle != entt::null; }
	operator entity() { return m_EntityHandle; }
	operator uint32_t()const { return (uint32_t)m_EntityHandle; }
};


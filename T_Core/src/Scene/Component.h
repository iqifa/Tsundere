#pragma once
#ifndef COMPONENT
#define COMPONENT

#include"Trans/SceneCamera.h"
#include"GLHead.h"
#include"Core/Material.h"
#include<random>
#include "Modle.h"
#include "Skinning.h"
#include <entt/entt.hpp>

static std::random_device s_RandomDevice;
static std::mt19937_64 s_Engine(s_RandomDevice());
static std::uniform_int_distribution<uint64_t> s_UniformDistribution;

class Entity;
class BVHBuilder;
class UID {
public:
	UID() : m_UID(s_UniformDistribution(s_Engine)) {}
	UID(uint64_t UID) :m_UID(UID) {}
	UID(const UID&) = default;

	operator uint64_t() { return m_UID; }

private:
	uint64_t m_UID;
};
namespace Component
{
	struct  ID
	{
	public :
		ID() = default;
		ID(const ID&) = default;

		UID id;
	};

	struct Transform
	{
		glm::vec3 Position = { 0.0f,0.0f,0.0f };
		glm::vec3 Rotation = { 0.0f,0.0f,0.0f };
		glm::vec3 Scale = { 1.0f,1.0f,1.0f };

		Transform() = default;
		Transform(const Transform&) = default;
		Transform(const glm::vec3& Position) :Position(Position) {}

		// Euler angles (radians) applied as Rx * Ry * Rz.
		glm::mat4 GetRotation() const
		{
			glm::mat4 rotation = glm::identity<glm::mat4>();
			rotation = rotate(rotation, Rotation.x, glm::vec3(1.0f, 0.0f, 0.0f));
			rotation = rotate(rotation, Rotation.y, glm::vec3(0.0f, 1.0f, 0.0f));
			rotation = rotate(rotation, Rotation.z, glm::vec3(0.0f, 0.0f, 1.0f));
			return rotation;
		}

		glm::mat4 GetTransform() const
		{
			return translate(glm::mat4(1.0f), Position) * GetRotation() * scale(glm::mat4(1.0f), Scale);
		}

		glm::mat4 GetMVP()const
		{
			glm::mat4 view = currentcamera->GetViewFront();
			glm::mat4 proj = currentcamera->GetProj();
			return proj * view * GetTransform();
		}
	};

	struct Top {
		std::string tag;

		Top() = default;
		Top(const Top&) = default;
		Top(const std::string& tag) :tag(tag) {}
	};
	struct Tag {
		std::string tag;
		bool Active = true;
		// 静态实体：编辑器标记，表示运行时不会移动 / 变化（供后续优化使用，如 TLAS 静态 / 动态分离）。
		bool Static = false;

		Tag() = default;
		Tag(const Tag&) = default;
		Tag(const std::string& tag) :tag(tag) {}
	};

	struct Child {
		std::set<entt::entity>children;
		Child() = default;
		Child(const Child&) = default;
		Child(std::set<entt::entity>handles) { children = handles; }
		void addChild(entt::entity child)
		{
			children.insert(child);
		}
		void removeChild(entt::entity child)
		{
			children.erase(child);
		}
	};
	struct Parent {
		entt::entity parent = entt::null;
		Parent() = default;
		Parent(const Parent&) = default;
		Parent(entt::entity parent) { this->parent = parent; };

		void ChangeParent(entt::entity parent)
		{
			this->parent = parent;
		}
	};
	struct Camera
	{
		glm::vec3 Target;
	};

	struct MeshRender {
		std::string ModelPath;
		std::vector<Ref<Engine::Material>> materials;

		// Call on the render thread before scene update. Empty restores bind pose.
		void SetSkinningPalette(const std::vector<glm::mat4>& matrices)
		{
			if (!m_Pose ? matrices.empty() : m_Pose->matrices == matrices)
				return;
			if (matrices.size() > UINT32_MAX / sizeof(glm::mat4))
				throw std::length_error("Skinning palette exceeds buffer size");
			for (const auto& m : matrices)
				for (int c = 0; c < 4; ++c)
					for (int r = 0; r < 4; ++r)
						if (!std::isfinite(m[c][r]))
							throw std::invalid_argument("Non-finite skinning matrix");
			if (matrices.empty())
				m_Pose.reset();
			else
			{
				if (!m_Pose || m_Pose.use_count() > 1)
					m_Pose = CreateRef<SkinPose>();
				m_Pose->matrices = matrices;
				++m_Pose->revision;
			}
			SceneChanges::Notify(SceneChanges::Category::MeshGeometry);
		}

		Ref<RHIMesh> DrawMesh(size_t index, const Mesh& mesh) const
		{
			if (!m_Pose)
				return mesh.gpuMesh;
			auto part = m_Pose->Resolve(index, mesh);
			if (part->drawnRevision != m_Pose->revision)
			{
				part->output = Mesh::CreateGPU(m_Pose->Deform(mesh), mesh.indices);
				part->drawnRevision = m_Pose->revision;
			}
			return part->output;
		}
	private:
		friend class ::BVHBuilder;
		SkinPose* GetSkinPose() const { return m_Pose.get(); }
		Ref<SkinPose> m_Pose;
	};

	struct Light {
		enum class LightType : uint8_t {
			Directional = 0,
			Point = 1,
			Spot = 2,
			Area = 3
		};

		LightType type = LightType::Directional;
		uint8_t pad[3] = { 0, 0, 0 }; // Padding to align the struct to 16 bytes

		glm::vec3 Color = { 1.0f, 1.0f, 1.0f };
		float Intensity = 1.0f;

		// 方向不存在组件里，由 Transform.Rotation 决定，见 LightDirection()。
		float Ambient = 0.1f;
		// 光源物理尺寸（立体角采样，0 = 理想点光/平行光硬阴影）：
		//   Point / Spot : 球形灯头半径（世界单位）
		//   Directional  : 圆盘太阳角半径（角度，如真实太阳约 0.265°）
		float SourceRadius = 0.0f;


		// Only one union member may carry a default initializer; otherwise the
		// union's default constructor is deleted and AddComponent<Light>() fails.
		union {
			struct {
				float Radius;
				float Falloff;
				float _unpad[2];
			} Attenuation;

			struct {
				float Radius;
				float Falloff;
				float InnerAngle;   // degrees
				float OuterAngle;   // degrees
			}Spot;
			struct {
				float Width;
				float Height;
				uint32_t Shape; // 0: Rectangle, 1: Disk
				float _unpad;
			}Area;

			float Data[4] = { 5.0f, 1.0f, 15.0f, 30.0f };
		}Params;

		void ResetParams()
		{
			switch (type)
			{
			case LightType::Point:
				Params.Attenuation = { 5.0f, 1.0f, { 0.0f, 0.0f } };
				SourceRadius = 0.2f;
				break;
			case LightType::Spot:
				Params.Spot = { 5.0f, 1.0f, 15.0f, 30.0f };
				SourceRadius = 0.2f;
				break;
			case LightType::Area:
				Params.Area = { 1.0f, 1.0f, 0u, 0.0f };
				SourceRadius = 0.0f;
				break;
			default:
				Params.Data[0] = Params.Data[1] = Params.Data[2] = Params.Data[3] = 0.0f;
				SourceRadius = 0.5f;
				break;
			}
		}
	};

	// 光的传播方向 = 实体局部 -Y 轴经 Transform 旋转后的方向（Rotation 全 0 时竖直向下）。
	inline glm::vec3 LightDirection(const Transform& transform)
	{
		return glm::normalize(glm::vec3(transform.GetRotation() * glm::vec4(0.0f, -1.0f, 0.0f, 0.0f)));
	}

	// LightDirection 的反函数：返回让局部 -Y 指向 direction 的 Euler 角（取 Rotation.y = 0）。
	// 用于把旧场景文件里存的方向迁移成 Transform 旋转。
	inline glm::vec3 LightRotationFromDirection(const glm::vec3& direction)
	{
		const float length = glm::length(direction);
		if (!(length > 1e-6f))
			return glm::vec3(0.0f);
		const glm::vec3 d = direction / length;
		// Rx(x) * Rz(z) * (0,-1,0) = (sin z, -cos z cos x, -cos z sin x)
		const float z = std::asin(glm::clamp(d.x, -1.0f, 1.0f));
		const float x = std::abs(d.y) + std::abs(d.z) > 1e-6f ? std::atan2(-d.z, -d.y) : 0.0f;
		return glm::vec3(x, 0.0f, z);
	}
}

#endif // !COMPONENT

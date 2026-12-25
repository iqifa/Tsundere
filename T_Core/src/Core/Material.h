#pragma once

#include "Core/Core.h"
#include "Platform/RHI/RHIShader.h"
#include "Platform/RHI/RHITexture.h"
#include <glm/glm.hpp>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace Engine {

// Material parameter types supported by the engine
struct MaterialParameter
{
	enum class Type
	{
		Float,
		Vec2,
		Vec3,
		Vec4,
		Int,
		Texture2D,
		TextureCube
	};

	Type type;
	std::variant<float, glm::vec2, glm::vec3, glm::vec4, int, Ref<RHITexture2D>> value;

	MaterialParameter() : type(Type::Float), value(0.0f) {}
	MaterialParameter(float v) : type(Type::Float), value(v) {}
	MaterialParameter(const glm::vec2& v) : type(Type::Vec2), value(v) {}
	MaterialParameter(const glm::vec3& v) : type(Type::Vec3), value(v) {}
	MaterialParameter(const glm::vec4& v) : type(Type::Vec4), value(v) {}
	MaterialParameter(int v) : type(Type::Int), value(v) {}
	MaterialParameter(Ref<RHITexture2D> v) : type(Type::Texture2D), value(v) {}

	template<typename T>
	T* Get()
	{
		return std::get_if<T>(&value);
	}

	template<typename T>
	const T* Get() const
	{
		return std::get_if<T>(&value);
	}
};

class T_API Material
{
public:
	Material();
	Material(const std::string& name, Ref<RHIShader> shader);
	Material(const Material& other);
	Material& operator=(const Material& other);
	~Material();

	// Main thread. Points every live material's texture parameters that use
	// oldTexture at newTexture (e.g. after a texture is reimported).
	static void ReplaceTexture(const RHITexture2D* oldTexture, const Ref<RHITexture2D>& newTexture);

	// Updates m_AssetPath (and m_Name + on-disk Name: header when renaming a .tmat file)
	// on every live Material whose asset path matches oldPath or lies inside oldPath.
	// Returns the number of live Material instances updated.
	static size_t OnAssetRenamed(const std::string& oldPath, const std::string& newPath, bool isDirectory);

	// Shader management
	void SetShader(Ref<RHIShader> shader);
	Ref<RHIShader> GetShader() const { return m_Shader; }

	// Parameter management
	// 所有 setter 都会自动 MarkChanged()。通过非 const GetParameter() 直接改值的代码
	// 必须自己调用 MarkChanged()，否则 Path Tracing 等派生数据看不到这次修改。
	void SetParameter(const std::string& name, const MaterialParameter& param);
	MaterialParameter* GetParameter(const std::string& name);
	const MaterialParameter* GetParameter(const std::string& name) const;
	const std::unordered_map<std::string, MaterialParameter>& GetParameters() const { return m_Parameters; }

	// Convenience setters
	void SetFloat(const std::string& name, float value);
	void SetVec2(const std::string& name, const glm::vec2& value);
	void SetVec3(const std::string& name, const glm::vec3& value);
	void SetVec4(const std::string& name, const glm::vec4& value);
	void SetInt(const std::string& name, int value);
	void SetTexture(const std::string& name, Ref<RHITexture2D> texture);

	// Convenience getters
	float GetFloat(const std::string& name, float defaultValue = 0.0f) const;
	glm::vec2 GetVec2(const std::string& name, const glm::vec2& defaultValue = glm::vec2(0.0f)) const;
	glm::vec3 GetVec3(const std::string& name, const glm::vec3& defaultValue = glm::vec3(0.0f)) const;
	glm::vec4 GetVec4(const std::string& name, const glm::vec4& defaultValue = glm::vec4(0.0f)) const;
	int GetInt(const std::string& name, int defaultValue = 0) const;
	Ref<RHITexture2D> GetTexture(const std::string& name) const;
	// Shared base-color semantic for forward, GBuffer and PT.
	Ref<RHITexture2D> GetBaseColorTexture() const;
	static uint32_t BaseColorTextureFlags(const RHITexture2D* texture);

	// 修改通知：本材质版本 +1，并通知 SceneChanges::MaterialParameters。
	void MarkChanged();
	uint64_t GetRevision() const { return m_Revision; }

	// Metadata
	const std::string& GetName() const { return m_Name; }
	void SetName(const std::string& name) { m_Name = name; }
	const std::string& GetAssetPath() const { return m_AssetPath; }
	void SetAssetPath(const std::string& path) { m_AssetPath = path; }

	// Serialization
	bool Serialize(const std::string& filepath);
	bool Deserialize(const std::string& filepath);

	// Initialize parameters from shader reflection
	void InitializeParametersFromShader();

	// Upload all scalar/vector parameters to the shader's uniforms by name.
	// Texture parameters are skipped — passes bind those through descriptor sets.
	void ApplyToShader(Ref<RHIShader> shader) const;

	// Pack scalar/vector parameters into the shader's material-parameter UBO
	// layout (selected binding, or first binding >= 3 by default; std140). The
	// buffer is resized to the block's declared size; returns that size, or
	// 0 when the shader has no material block. Passes upload the packed
	// bytes through a descriptor set on the block's binding.
	size_t PackMaterialBlock(const ShaderReflection& refl, std::vector<char>& out,
		uint32_t binding = UINT32_MAX) const;

private:
	std::string m_Name;
	std::string m_AssetPath; // .tmat file path
	Ref<RHIShader> m_Shader;
	std::unordered_map<std::string, MaterialParameter> m_Parameters;
	uint64_t m_Revision = 0;

	// Helper to convert type string from shader reflection to MaterialParameter::Type
	static MaterialParameter::Type TypeFromString(const std::string& typeStr);
	static std::string TypeToString(MaterialParameter::Type type);
};

} // namespace Engine

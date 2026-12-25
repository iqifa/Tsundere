#include "MaterialLibrary.h"
#include "Core/Assets/AssetDatabase.h"
#include "Debug/Debug.h"
#include "Platform/RHI/RHIShader.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace Engine {

std::unordered_map<std::string, Ref<Material>> MaterialLibrary::s_Materials;
std::shared_mutex MaterialLibrary::s_Mutex;

Ref<Material> MaterialLibrary::Load(const std::string& filepath)
{
	Ref<Material> material = CreateRef<Material>();
	if (material->Deserialize(filepath))
	{
		std::unique_lock lock(s_Mutex);
		s_Materials[filepath] = material;
		return material;
	}
	return nullptr;
}

bool MaterialLibrary::Save(Ref<Material> material, const std::string& filepath)
{
	if (!material)
		return false;

	if (material->Serialize(filepath))
	{
		std::unique_lock lock(s_Mutex);
		s_Materials[filepath] = material;
		return true;
	}
	return false;
}

Ref<Material> MaterialLibrary::Get(const std::string& filepath)
{
	{
		std::shared_lock lock(s_Mutex);
		auto it = s_Materials.find(filepath);
		if (it != s_Materials.end())
			return it->second;
	}

	// Not in cache, try to load
	return Load(filepath);
}

Ref<Material> MaterialLibrary::CreateDefault(const std::string& name, Ref<RHIShader> shader)
{
	Ref<Material> material = CreateRef<Material>(name, shader);
	return material;
}

glm::vec3 MaterialLibrary::DefaultMeshColor(int index)
{
	const float h = std::fmod(static_cast<float>(index) * 0.61803398875f, 1.0f);
	const float s = 0.55f;
	const float v = 0.86f;
	const float c = v * s;
	const float x = c * (1.0f - std::fabs(std::fmod(h * 6.0f, 2.0f) - 1.0f));
	const float m = v - c;
	glm::vec3 rgb(0.0f);
	switch (static_cast<int>(h * 6.0f) % 6)
	{
	case 0: rgb = glm::vec3(c, x, 0.0f); break;
	case 1: rgb = glm::vec3(x, c, 0.0f); break;
	case 2: rgb = glm::vec3(0.0f, c, x); break;
	case 3: rgb = glm::vec3(0.0f, x, c); break;
	case 4: rgb = glm::vec3(x, 0.0f, c); break;
	default: rgb = glm::vec3(c, 0.0f, x); break;
	}
	return rgb + glm::vec3(m);
}

Ref<Material> MaterialLibrary::CreateModelDefault(int meshIndex)
{
	auto material = CreateDefault("ModelPreview", ShaderLibiray::Get("res/shaders/SceneModelPreview.shader"));
	material->SetVec4("u_BaseColor", glm::vec4(DefaultMeshColor(meshIndex), 1.0f));
	return material;
}

void MaterialLibrary::Add(const std::string& filepath, Ref<Material> material)
{
	std::unique_lock lock(s_Mutex);
	s_Materials[filepath] = material;
}

void MaterialLibrary::Remove(const std::string& filepath)
{
	std::unique_lock lock(s_Mutex);
	s_Materials.erase(filepath);
}

namespace {

std::string TrimWhitespace(std::string s)
{
	const auto begin = s.find_first_not_of(" \t\r\n");
	if (begin == std::string::npos)
		return {};
	const auto end = s.find_last_not_of(" \t\r\n");
	return s.substr(begin, end - begin + 1);
}

bool EndsWithCaseInsensitive(const std::string& value, const std::string& suffix)
{
	if (suffix.size() > value.size())
		return false;
	const size_t offset = value.size() - suffix.size();
	for (size_t i = 0; i < suffix.size(); ++i)
	{
		if (std::tolower(static_cast<unsigned char>(value[offset + i])) !=
			std::tolower(static_cast<unsigned char>(suffix[i])))
			return false;
	}
	return true;
}

bool HasIllegalFilenameChars(const std::string& name)
{
	for (unsigned char c : name)
	{
		if (c < 32 || c == '/' || c == '\\' || c == ':' || c == '*' ||
			c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
			return true;
	}
	return false;
}

void RewriteMaterialHeaderNameOnDisk(const std::filesystem::path& filepath, const std::string& newName)
{
	std::ifstream in(filepath);
	if (!in.is_open())
		return;

	std::ostringstream out;
	std::string line;
	bool replaced = false;
	while (std::getline(in, line))
	{
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (!replaced && line.rfind("Name:", 0) == 0)
		{
			out << "Name: " << newName << "\n";
			replaced = true;
		}
		else
		{
			out << line << "\n";
		}
	}
	in.close();

	if (!replaced)
		return;

	std::ofstream writer(filepath, std::ios::trunc);
	if (writer.is_open())
		writer << out.str();
}

} // namespace

bool MaterialLibrary::RenameAsset(const Ref<Material>& material, const std::string& newName, std::string& error)
{
	error.clear();
	if (!material)
	{
		error = "No material selected.";
		return false;
	}

	std::string stem = TrimWhitespace(newName);
	if (EndsWithCaseInsensitive(stem, ".tmat"))
		stem = TrimWhitespace(stem.substr(0, stem.size() - 5));

	if (stem.empty() || stem == "." || stem == ".." || HasIllegalFilenameChars(stem))
	{
		error = "Invalid material name.";
		return false;
	}

	if (material->GetAssetPath().empty())
	{
		material->SetName(stem);
		return true;
	}

	namespace fs = std::filesystem;
	const fs::path oldPath(material->GetAssetPath());
	const std::string newFileName = stem + ".tmat";
	const fs::path newPath = oldPath.parent_path() / newFileName;

	std::error_code ec;
	const bool oldExists = fs::exists(oldPath, ec);
	if (oldExists && oldPath.filename().string() != newFileName)
	{
		if (fs::exists(newPath, ec) && !fs::equivalent(oldPath, newPath, ec))
		{
			error = "A material file with that name already exists.";
			return false;
		}

		try
		{
			fs::rename(oldPath, newPath);

			const fs::path oldMeta(oldPath.string() + ".meta");
			const fs::path newMeta(newPath.string() + ".meta");
			if (fs::exists(oldMeta, ec))
			{
				if (fs::exists(newMeta, ec) && !fs::equivalent(oldMeta, newMeta, ec))
					fs::remove(newMeta, ec);
				fs::rename(oldMeta, newMeta);
			}
		}
		catch (const std::exception& e)
		{
			error = e.what();
			Error_Core("Failed to rename material asset {0} -> {1}: {2}",
				oldPath.string(), newPath.string(), e.what());
			return false;
		}

		OnAssetRenamed(oldPath.string(), newPath.string(), false);
		AssetDatabase::Resync();
		Info_Core("Renamed material asset: {0} -> {1}", oldPath.string(), newPath.string());
		return true;
	}

	material->SetName(stem);
	if (!Save(material, oldPath.string()))
	{
		error = "Failed to save material.";
		return false;
	}
	return true;
}

void MaterialLibrary::OnAssetRenamed(const std::string& oldPath, const std::string& newPath, bool isDirectory)
{
	{
		std::unique_lock lock(s_Mutex);
		std::vector<std::pair<std::string, Ref<Material>>> remappedEntries;
		for (auto it = s_Materials.begin(); it != s_Materials.end(); )
		{
			std::string key = it->first;
			if (AssetDatabase::RemapPath(key, oldPath, newPath, isDirectory))
			{
				remappedEntries.emplace_back(std::move(key), std::move(it->second));
				it = s_Materials.erase(it);
			}
			else
			{
				++it;
			}
		}
		for (auto& [key, mat] : remappedEntries)
			s_Materials[key] = std::move(mat);
	}

	const size_t updatedLive = Material::OnAssetRenamed(oldPath, newPath, isDirectory);

	if (!isDirectory && updatedLive == 0)
	{
		std::filesystem::path newFs(newPath);
		std::string ext = newFs.extension().string();
		std::transform(ext.begin(), ext.end(), ext.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		if (ext == ".tmat")
			RewriteMaterialHeaderNameOnDisk(newFs, newFs.stem().string());
	}
}

void MaterialLibrary::Clear()
{
	std::unique_lock lock(s_Mutex);
	s_Materials.clear();
}

const std::unordered_map<std::string, Ref<Material>>& MaterialLibrary::GetMaterials()
{
	return s_Materials;
}

} // namespace Engine

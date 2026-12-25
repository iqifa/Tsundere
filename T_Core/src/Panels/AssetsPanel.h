#pragma once

#include "Core/Assets/AssetDatabase.h"
#include "Core/Layer/Layer.h"
#include "Core/Material.h"
#include "Core/MaterialLibrary.h"
#include "Platform/RHI/RHITextureLibrary.h"
#include "Platform/FileDialog.h"
#include "HeadLine.h"
#include <filesystem>
#include <vector>
#include <string>
#include <functional>
#include <array>

namespace fs = std::filesystem;

class T_API AssetsPanel : public Engine::Layer
{
public:
	AssetsPanel(const std::string& name = "Assets");
	~AssetsPanel() override;

	void OnImGuiRender() override;

	std::function<void(const std::string&)> OnOpenScene;
	const fs::path& GetRootDirectory() const { return m_RootDirectory; }
	void Refresh() { RefreshCurrentDirectory(); SyncRegistry(); }
	static void RefreshActive();

	// Set the root directory to browse (default: "Assets/")
	void SetRootDirectory(const std::string& path);

private:
	struct AssetEntry
	{
		enum class Type
		{
			Directory,
			Model,
			Texture,
			Material,
			Shader,
			Scene,
			Cubemap,
			Unknown
		};

		std::string name;
		std::string path;
		Type type;
		bool isDirectory;

		AssetEntry(const std::string& n, const std::string& p, Type t, bool isDir = false)
			: name(n), path(p), type(t), isDirectory(isDir) {}
	};

	void DrawDirectoryTree(const fs::path& directory, bool& nodeOpen);
	void DrawAssetGrid();
	void DrawAssetContextMenu(const AssetEntry& entry);

	AssetEntry::Type GetAssetType(const fs::path& path);
	std::string GetAssetTypeIcon(AssetEntry::Type type);

	void RefreshCurrentDirectory();
	void SyncRegistry();
	void NavigateToDirectory(const fs::path& directory);

	void ImportAsset();
	void DrawCubemapImport();
	std::array<std::string, 6> m_CubemapFaces;
	char m_CubemapName[128] = "Skybox";
	std::string m_CubemapError;

	void BeginRename(const fs::path& targetPath);
	void DrawRenamePopup();
	bool m_OpenRenamePopup = false;
	std::string m_RenameTargetPath;
	std::string m_RenameExtension;
	bool m_RenameIsDirectory = false;
	char m_RenameBuffer[256] = {};
	std::string m_RenameError;

	void BeginNewFolder(const fs::path& parentDir);
	void DrawNewFolderPopup();
	bool CreateFolder(const fs::path& parentDir, const std::string& folderName, std::string& error);
	bool m_OpenNewFolderPopup = false;
	fs::path m_NewFolderParent;
	char m_NewFolderBuffer[256] = {};
	std::string m_NewFolderError;

	std::string m_PendingDeletePath;

	void CreateMaterialAsset();
	void CreateSceneAsset();
	void DeleteAsset(const std::string& path);
	bool RenameAsset(const std::string& oldPath, const std::string& newName, std::string& error);
	void OpenAsset(const AssetEntry& entry);

	static AssetsPanel*& Instance();

	fs::path m_RootDirectory;
	fs::path m_CurrentDirectory;
	std::vector<AssetEntry> m_CurrentAssets;

	float m_ThumbnailSize = 80.0f;
	int m_SelectedIndex = -1;

	bool m_ShowHiddenFiles = false;
};

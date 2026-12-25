#include "AssetsPanel.h"
#include "Core/Application.h"
#include "Core/Threading/ResourceLoader.h"
#include "Debug/Debug.h"
#include "Panels/MeshFilePath.h"
#include "Panels/ModelEditorPanel.h"
#include "Panels/MaterialEditorPanel.h"
#include "Panels/TextureViewerPanel.h"
#include "Panels/CubemapViewerPanel.h"
#include "Panels/AssetPicker.h"
#include "Core/Assets/CubemapAsset.h"
#include <set>
#include "Trans/SceneCamera.h"
#include "Scene/LightmapData.h"
#include "Scene/SceneSerializer.h"
#include <algorithm>
#include <cctype>
#include <cstring>

// Resolve the project root (the directory containing res/) as an absolute path.
// The working directory varies between VS launch, double-click launch and
// working-tree layouts, so relative asset paths break; anchoring on res/ is
// stable because every shader/material path in the engine is res/-relative.
static fs::path FindProjectRoot()
{
	fs::path dir = fs::current_path();
	for (int depth = 0; depth < 6; ++depth)
	{
		if (fs::exists(dir / "res"))
			return dir;
		fs::path parent = dir.parent_path();
		if (parent == dir)
			break;
		dir = parent;
	}
	return fs::current_path();
}

namespace {

std::string TrimAssetName(std::string text)
{
	const auto begin = text.find_first_not_of(" \t\r\n");
	if (begin == std::string::npos)
		return {};
	const auto end = text.find_last_not_of(" \t\r\n");
	return text.substr(begin, end - begin + 1);
}

bool HasIllegalAssetNameChars(const std::string& name)
{
	for (unsigned char c : name)
	{
		if (c < 32 || c == '/' || c == '\\' || c == ':' || c == '*' ||
			c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
			return true;
	}
	return false;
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

} // namespace

AssetsPanel*& AssetsPanel::Instance()
{
	static AssetsPanel* instance = nullptr;
	return instance;
}

void AssetsPanel::RefreshActive()
{
	if (Instance())
		Instance()->Refresh();
}

AssetsPanel::AssetsPanel(const std::string& name)
	: Layer(name)
	, m_RootDirectory(FindProjectRoot() / "Assets")
	, m_CurrentDirectory(m_RootDirectory)
{
	Instance() = this;
	// Create the asset workspace if it does not exist yet, with standard
	// subfolders so imports have an obvious home.
	if (!fs::exists(m_RootDirectory))
	{
		std::error_code ec;
		fs::create_directories(m_RootDirectory, ec);
		for (const char* sub : { "Models", "Textures", "Materials" })
			fs::create_directories(m_RootDirectory / sub, ec);
		if (ec)
			Warn_Core("Could not create Assets directory: {0}", ec.message());
	}
	if (!fs::exists(m_RootDirectory))
	{
		Warn_Core("Root directory does not exist: {0}", m_RootDirectory.string());
		m_RootDirectory = FindProjectRoot();
		m_CurrentDirectory = m_RootDirectory;
	}
	SyncRegistry();
	RefreshCurrentDirectory();
}

AssetsPanel::~AssetsPanel()
{
	if (Instance() == this)
		Instance() = nullptr;
}

void AssetsPanel::SetRootDirectory(const std::string& path)
{
	m_RootDirectory = path;
	m_CurrentDirectory = m_RootDirectory;
	SyncRegistry();
	RefreshCurrentDirectory();
}

void AssetsPanel::OnImGuiRender()
{
	ImGui::Begin("Assets");

	bool openCubemapImport = false;

	if (ImGui::Button("New Folder"))
		BeginNewFolder(m_CurrentDirectory);

	ImGui::SameLine();
	if (ImGui::Button("Refresh"))
	{
		SyncRegistry();
		RefreshCurrentDirectory();
	}

	ImGui::SameLine();
	ImGui::SetNextItemWidth(120.0f);
	ImGui::SliderFloat("Size", &m_ThumbnailSize, 50.0f, 150.0f, "%.0f");

	ImGui::Separator();

	// Split view: left = directory tree, right = asset grid
	ImGui::BeginChild("##dirleft", ImVec2(200, 0), true);
	{
		ImGui::TextUnformatted("Folders");
		ImGui::Separator();

		bool rootOpen = true;
		DrawDirectoryTree(m_RootDirectory, rootOpen);
	}
	ImGui::EndChild();

	ImGui::SameLine();

	ImGui::BeginChild("##assetright", ImVec2(0, 0), true);
	{
		ImGui::Text("Folder: %s", m_CurrentDirectory.filename().string().c_str());

		if (m_CurrentDirectory != m_RootDirectory)
		{
			ImGui::SameLine();
			if (ImGui::Button("< Back"))
				NavigateToDirectory(m_CurrentDirectory.parent_path());
		}

		ImGui::Separator();
		DrawAssetGrid();

		if (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) &&
			!ImGui::IsAnyItemActive() &&
			ImGui::IsKeyPressed(ImGuiKey_F2, false) &&
			m_SelectedIndex >= 0 && m_SelectedIndex < static_cast<int>(m_CurrentAssets.size()))
		{
			BeginRename(m_CurrentAssets[m_SelectedIndex].path);
		}

		if (ImGui::BeginPopupContextWindow("##assetsBlankCtx", ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems))
		{
			if (ImGui::MenuItem("New Folder"))
				BeginNewFolder(m_CurrentDirectory);
			ImGui::Separator();
			if (ImGui::MenuItem("New Empty Scene"))
				CreateSceneAsset();
			if (ImGui::MenuItem("New Material"))
				CreateMaterialAsset();
			if (ImGui::MenuItem("Import Asset..."))
				ImportAsset();
			openCubemapImport = ImGui::MenuItem("Import Cubemap...");

			ImGui::Separator();
			if (ImGui::MenuItem("Refresh"))
			{
				SyncRegistry();
				RefreshCurrentDirectory();
			}
			if (currentcamera && currentcamera->SkyboxAssetUid != 0 && ImGui::MenuItem("Clear Skybox"))
			{
				currentcamera->SkyboxAssetUid = 0;
				++currentcamera->SkyboxAssetRevision;
			}

			ImGui::EndPopup();
		}
	}
	ImGui::EndChild();

	if (!m_PendingDeletePath.empty())
	{
		std::string toDelete = std::move(m_PendingDeletePath);
		m_PendingDeletePath.clear();
		DeleteAsset(toDelete);
	}

	// Open and draw modals from the Assets window's popup scope.
	if (openCubemapImport)
		ImGui::OpenPopup("Import Cubemap");
	DrawCubemapImport();

	if (m_OpenRenamePopup)
	{
		ImGui::OpenPopup("Rename Asset");
		m_OpenRenamePopup = false;
	}
	DrawRenamePopup();

	if (m_OpenNewFolderPopup)
	{
		ImGui::OpenPopup("New Folder");
		m_OpenNewFolderPopup = false;
	}
	DrawNewFolderPopup();

	ImGui::End();
}

void AssetsPanel::DrawDirectoryTree(const fs::path& directory, bool& nodeOpen)
{
	if (!fs::exists(directory) || !fs::is_directory(directory))
		return;

	ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;

	bool isCurrentDir = (directory == m_CurrentDirectory);
	if (isCurrentDir)
		flags |= ImGuiTreeNodeFlags_Selected;

	// Check if directory has subdirectories
	bool hasSubdirs = false;
	for (const auto& entry : fs::directory_iterator(directory))
	{
		if (entry.is_directory())
		{
			hasSubdirs = true;
			break;
		}
	}

	if (!hasSubdirs)
		flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;

	std::string label = directory.filename().string();
	if (label.empty())
		label = directory.string();

	nodeOpen = ImGui::TreeNodeEx(directory.string().c_str(), flags, "%s", label.c_str());

	if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen())
		NavigateToDirectory(directory);

	if (ImGui::BeginPopupContextItem())
	{
		if (ImGui::MenuItem("New Folder"))
			BeginNewFolder(directory);
		if (directory != m_RootDirectory)
		{
			ImGui::Separator();
			if (ImGui::MenuItem("Rename"))
				BeginRename(directory);
			if (ImGui::MenuItem("Delete"))
				m_PendingDeletePath = directory.string();
		}
		ImGui::Separator();
		if (ImGui::MenuItem("Show in Explorer"))
		{
			std::string command = "explorer /select,\"" + fs::absolute(directory).string() + "\"";
			system(command.c_str());
		}
		ImGui::EndPopup();
	}

	if (nodeOpen && hasSubdirs)
	{
		// Recursively draw subdirectories
		std::vector<fs::path> subdirs;
		for (const auto& entry : fs::directory_iterator(directory))
		{
			if (entry.is_directory())
				subdirs.push_back(entry.path());
		}

		std::sort(subdirs.begin(), subdirs.end());

		for (const auto& subdir : subdirs)
		{
			bool subOpen = false;
			DrawDirectoryTree(subdir, subOpen);
		}

		ImGui::TreePop();
	}
}

void AssetsPanel::DrawAssetGrid()
{
	const float cellSize = m_ThumbnailSize + 20.0f;
	const float gap = 8.0f;
	const float panelWidth = ImGui::GetContentRegionAvail().x;
	int columnCount = (int)((panelWidth + gap) / (cellSize + gap));
	if (columnCount < 1)
		columnCount = 1;

	const float nameHeight = ImGui::GetTextLineHeight();
	const float cellHeight = m_ThumbnailSize + nameHeight + 12.0f;
	const float pitchX = cellSize + gap;
	const float pitchY = cellHeight + gap;
	const ImVec2 origin = ImGui::GetCursorScreenPos();

	auto ellipsize = [](const std::string& text, float maxWidth)
	{
		if (ImGui::CalcTextSize(text.c_str()).x <= maxWidth)
			return text;
		const std::string ellipsis = "...";
		const float ellipsisW = ImGui::CalcTextSize(ellipsis.c_str()).x;
		if (ellipsisW >= maxWidth)
			return ellipsis;
		std::string cut = text;
		while (!cut.empty() && ImGui::CalcTextSize(cut.c_str()).x + ellipsisW > maxWidth)
		{
			cut.pop_back();
			while (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80)
				cut.pop_back();
		}
		return cut + ellipsis;
	};

	for (size_t i = 0; i < m_CurrentAssets.size(); ++i)
	{
		// Copy: opening an entry (e.g. double-click on a directory) refreshes
		// m_CurrentAssets and would leave the loop iterating a dangling reference.
		const AssetEntry asset = m_CurrentAssets[i];
		const int column = (int)i % columnCount;
		const int row = (int)i / columnCount;
		const ImVec2 cellTopLeft(origin.x + column * pitchX, origin.y + row * pitchY);
		const ImVec2 thumbTopLeft(cellTopLeft.x + 10.0f, cellTopLeft.y + 4.0f);

		ImGui::PushID((int)i);
		ImGui::SetCursorScreenPos(cellTopLeft);
		ImGui::InvisibleButton("##assetbg", ImVec2(cellSize, cellHeight));
		const bool hovered = ImGui::IsItemHovered();
		const bool isSelected = (m_SelectedIndex == (int)i);
		if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
		{
			m_SelectedIndex = (int)i;
			OpenAsset(asset);
		}
		if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
			m_SelectedIndex = (int)i;

		DrawAssetContextMenu(asset);

		const bool needsReview =
			(asset.type == AssetEntry::Type::Texture || asset.type == AssetEntry::Type::Model) &&
			Engine::AssetDatabase::NeedsImportReview(asset.path);

		if (hovered)
		{
			ImGui::BeginTooltip();
			ImGui::TextUnformatted(asset.name.c_str());
			if (needsReview)
				ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.25f, 1.0f),
					"Import settings not confirmed (open to review)");
			ImGui::EndTooltip();
		}

		if (isSelected || hovered)
		{
			ImDrawList* dl = ImGui::GetWindowDrawList();
			ImU32 bg = ImGui::GetColorU32(
				isSelected ? ImGuiCol_HeaderActive : ImGuiCol_HeaderHovered);
			dl->AddRectFilled(cellTopLeft,
				ImVec2(cellTopLeft.x + cellSize, cellTopLeft.y + cellHeight),
				bg, 4.0f);
		}

		{
			ImDrawList* dl = ImGui::GetWindowDrawList();
			bool drewThumb = false;

			if (asset.type == AssetEntry::Type::Texture)
			{
				Ref<RHITexture2D> tex = TextureLibiary::Get(asset.path);
				if (tex)
				{
					ImTextureID texID = RHIImGUIRenderer::GetTextureID(tex.get());
					if (texID != ImTextureID_Invalid)
					{
						dl->AddImageRounded(texID, thumbTopLeft,
							ImVec2(thumbTopLeft.x + m_ThumbnailSize, thumbTopLeft.y + m_ThumbnailSize),
							ImVec2(0, 1), ImVec2(1, 0), IM_COL32_WHITE, 4.0f);
						drewThumb = true;
					}
				}
			}

			if (!drewThumb)
			{
				ImU32 tile = IM_COL32(60, 60, 68, 200);
				ImU32 fg = IM_COL32(220, 220, 225, 255);
				switch (asset.type)
				{
				case AssetEntry::Type::Directory: tile = IM_COL32(70, 100, 150, 200); break;
				case AssetEntry::Type::Model:     tile = IM_COL32(150, 110, 60, 200); break;
				case AssetEntry::Type::Texture:   tile = IM_COL32(90, 130, 90, 200); break;
				case AssetEntry::Type::Material:  tile = IM_COL32(140, 80, 140, 200); break;
				case AssetEntry::Type::Shader:    tile = IM_COL32(80, 120, 130, 200); break;
				default: break;
				}
				dl->AddRectFilled(thumbTopLeft,
					ImVec2(thumbTopLeft.x + m_ThumbnailSize, thumbTopLeft.y + m_ThumbnailSize),
					tile, 4.0f);

				std::string icon = GetAssetTypeIcon(asset.type);
				ImVec2 iconSize = ImGui::CalcTextSize(icon.c_str());
				dl->AddText(ImVec2(thumbTopLeft.x + (m_ThumbnailSize - iconSize.x) * 0.5f,
					thumbTopLeft.y + (m_ThumbnailSize - iconSize.y) * 0.5f),
					fg, icon.c_str());
			}

			if (needsReview)
			{
				const ImVec2 dot(thumbTopLeft.x + m_ThumbnailSize - 7.0f, thumbTopLeft.y + 7.0f);
				dl->AddCircleFilled(dot, 5.0f, IM_COL32(255, 175, 60, 255));
				dl->AddCircle(dot, 5.0f, IM_COL32(30, 30, 30, 200));
			}

			const float nameMaxWidth = cellSize - 8.0f;
			const std::string displayName = ellipsize(asset.name, nameMaxWidth);
			const ImVec2 nameSize = ImGui::CalcTextSize(displayName.c_str());
			dl->AddText(
				ImVec2(cellTopLeft.x + (cellSize - nameSize.x) * 0.5f,
					thumbTopLeft.y + m_ThumbnailSize + 4.0f),
				IM_COL32(220, 220, 225, 255),
				displayName.c_str());
		}

		ImGui::PopID();
	}

	const int rows = m_CurrentAssets.empty()
		? 0
		: ((int)m_CurrentAssets.size() + columnCount - 1) / columnCount;
	ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + rows * pitchY));
	ImGui::Dummy(ImVec2(0.0f, 0.0f));
}

void AssetsPanel::DrawAssetContextMenu(const AssetEntry& entry)
{
	if (ImGui::BeginPopupContextItem("##assetcontext"))
	{
		if (ImGui::MenuItem(entry.type == AssetEntry::Type::Texture ? "Preview" : "Open"))
			OpenAsset(entry);

		ImGui::Separator();

		if (ImGui::MenuItem("Delete"))
			m_PendingDeletePath = entry.path;

		if (ImGui::MenuItem("Rename", "F2"))
			BeginRename(entry.path);

		if (ImGui::MenuItem("Show in Explorer"))
		{
			std::string command = "explorer /select,\"" + fs::absolute(entry.path).string() + "\"";
			system(command.c_str());
		}

		ImGui::EndPopup();
	}
}

AssetsPanel::AssetEntry::Type AssetsPanel::GetAssetType(const fs::path& path)
{
	if (fs::is_directory(path))
		return AssetEntry::Type::Directory;

	std::string ext = path.extension().string();
	std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

	if (ext == ".obj" || ext == ".fbx" || ext == ".gltf" || ext == ".glb" || ext == ".pmx" || ext == ".pmd")
		return AssetEntry::Type::Model;
	if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".tga" || ext == ".bmp" || ext == ".hdr")
		return AssetEntry::Type::Texture;
	if (ext == ".tscene") return AssetEntry::Type::Scene;
	if (ext == ".tmat")
		return AssetEntry::Type::Material;
	if (ext == ".tcubemap")
		return AssetEntry::Type::Cubemap;
	if (ext == ".shader" || ext == ".glsl" || ext == ".vert" || ext == ".frag")
		return AssetEntry::Type::Shader;

	return AssetEntry::Type::Unknown;
}

std::string AssetsPanel::GetAssetTypeIcon(AssetEntry::Type type)
{
	switch (type)
	{
	case AssetEntry::Type::Directory: return "[DIR]";
	case AssetEntry::Type::Model: return "[3D]";
	case AssetEntry::Type::Texture: return "[IMG]";
	case AssetEntry::Type::Material: return "[MAT]";
	case AssetEntry::Type::Shader: return "[SHD]";
	case AssetEntry::Type::Scene: return "[SCN]";
	case AssetEntry::Type::Cubemap: return "[CUBE]";
	case AssetEntry::Type::Unknown: return "[?]";
	default: return "[?]";
	}
}

void AssetsPanel::SyncRegistry()
{
	Engine::AssetDatabase::Sync(m_RootDirectory);
}

void AssetsPanel::RefreshCurrentDirectory()
{
	m_CurrentAssets.clear();

	if (!fs::exists(m_CurrentDirectory) || !fs::is_directory(m_CurrentDirectory))
		return;

	std::set<fs::path> cubemapFaces;
	for (const auto& asset : fs::recursive_directory_iterator(m_RootDirectory, fs::directory_options::skip_permission_denied))
	{
		if (!asset.is_regular_file() || GetAssetType(asset.path()) != AssetEntry::Type::Cubemap) continue;
		try
		{
			for (const auto& face : Engine::CubemapAsset::References(asset.path().string()))
				if (!face.empty()) cubemapFaces.insert(fs::weakly_canonical(fs::u8path(face)));
		}
		catch (const std::exception&) { /* Invalid manifests must not hide images. */ }
	}
	for (const auto& entry : fs::directory_iterator(m_CurrentDirectory))
	{
		if (!m_ShowHiddenFiles && entry.path().filename().string()[0] == '.')
			continue;

		if (cubemapFaces.count(fs::weakly_canonical(entry.path()))) continue;
		std::string ext = entry.path().extension().string();
		std::transform(ext.begin(), ext.end(), ext.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		if (ext == ".meta")
			continue;

		AssetEntry::Type type = GetAssetType(entry.path());
		bool isDir = fs::is_directory(entry.path());

		m_CurrentAssets.emplace_back(
			entry.path().filename().string(),
			entry.path().string(),
			type,
			isDir
		);
	}

	// Sort: directories first, then by name
	std::sort(m_CurrentAssets.begin(), m_CurrentAssets.end(),
		[](const AssetEntry& a, const AssetEntry& b)
		{
			if (a.isDirectory != b.isDirectory)
				return a.isDirectory > b.isDirectory;
			return a.name < b.name;
		});

	m_SelectedIndex = -1;
}

void AssetsPanel::NavigateToDirectory(const fs::path& directory)
{
	if (fs::exists(directory) && fs::is_directory(directory))
	{
		m_CurrentDirectory = directory;
		RefreshCurrentDirectory();
	}
}

void AssetsPanel::DrawCubemapImport()
{
	if (!ImGui::BeginPopupModal("Import Cubemap", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		return;
	ImGui::InputText("Name", m_CubemapName, sizeof(m_CubemapName));
	const char* labels[] = { "+X Right", "-X Left", "+Y Top", "-Y Bottom", "+Z Front", "-Z Back" };
	for (size_t face = 0; face < m_CubemapFaces.size(); ++face)
	{
		ImGui::PushID(static_cast<int>(face));
		ImGui::SetNextItemWidth(220.0f);
		const auto picked = AssetPicker::Texture(labels[face], m_CubemapFaces[face]);
		if (!picked.empty())
			m_CubemapFaces[face] = picked;
		ImGui::SameLine();
		if (ImGui::Button("Browse..."))
		{
			const std::string selected = OpenFileDialog("Images (RGBA8 import)\0*.png;*.jpg;*.jpeg;*.bmp;*.tga\0");
			if (!selected.empty())
				m_CubemapFaces[face] = selected;
		}
		ImGui::PopID();
	}
	ImGui::TextUnformatted("Six equal square images. Saved as texture UUIDs. Select images already imported into Assets.");
	if (!m_CubemapError.empty())
		ImGui::TextWrapped("%s", m_CubemapError.c_str());
	if (ImGui::Button("Import"))
	{
		try
		{
			const std::string name(m_CubemapName);
			if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != std::string::npos)
				throw std::runtime_error("Enter a valid asset name");
			const auto path = m_CurrentDirectory / (name + ".tcubemap");
			SyncRegistry();
			Engine::CubemapAsset::Import(m_CubemapFaces, path.string());
			m_CubemapError.clear();
			SyncRegistry();
			RefreshCurrentDirectory();
			ImGui::CloseCurrentPopup();
		}
		catch (const std::exception& error)
		{
			m_CubemapError = error.what();
			Error_Core("[Cubemap import]: {}", error.what());
		}
	}
	ImGui::SameLine();
	if (ImGui::Button("Cancel"))
		ImGui::CloseCurrentPopup();
	ImGui::EndPopup();
}

void AssetsPanel::ImportAsset()
{
	// One dialog accepting all supported asset types
	std::string path = OpenFileDialog(
		"Supported Assets\0*.obj;*.fbx;*.gltf;*.glb;*.pmx;*.pmd;*.png;*.jpg;*.jpeg;*.tga;*.bmp;*.hdr;*.tmat;*.tscene;*.tcubemap\0"
		"Model Files\0*.obj;*.fbx;*.gltf;*.glb;*.pmx;*.pmd\0"
		"Image Files\0*.png;*.jpg;*.jpeg;*.tga;*.bmp;*.hdr\0"
		"Material Files\0*.tmat\0"
		"Scene Files\0*.tscene\0"
		"Cubemap Files\0*.tcubemap\0"
		"All Files\0*.*\0");
	if (path.empty())
		return;

	// Copy file to current directory
	fs::path sourcePath(path);
	fs::path destPath = m_CurrentDirectory / sourcePath.filename();

	try
	{
		// Destination folder may have been deleted while browsing
		std::error_code ec;
		fs::create_directories(m_CurrentDirectory, ec);
		if (GetAssetType(sourcePath) == AssetEntry::Type::Cubemap)
		{
			const auto faces = Engine::CubemapAsset::References(sourcePath.string());
			Engine::CubemapAsset::Import(faces, destPath.string());
		}
		else fs::copy_file(sourcePath, destPath, fs::copy_options::overwrite_existing);
		Info_Core("Imported asset: {0}", destPath.string());

		// Load asset based on type
		AssetEntry::Type type = GetAssetType(destPath);
		if (type == AssetEntry::Type::Texture)
			Engine::ResourceLoader::RequestTextureLoad(destPath.string());
		else if (type == AssetEntry::Type::Model)
		{
			My_map::AddModelPath(destPath.string());
			Engine::ResourceLoader::RequestModelLoad(destPath.string());
			ModelEditorPanel::Open(destPath.string());
		}
		else if (type == AssetEntry::Type::Material)
		{
			// Preload into the material library so it is ready to assign
			if (Engine::MaterialLibrary::Load(destPath.string()))
				Info_Core("Loaded material asset: {0}", destPath.string());
		}

		SyncRegistry();

		RefreshCurrentDirectory();
	}
	catch (const std::exception& e)
	{
		Error_Core("Failed to import asset: {0}", e.what());
	}
}

void AssetsPanel::BeginRename(const fs::path& targetPath)
{
	std::error_code ec;
	if (!fs::exists(targetPath, ec))
		return;

	m_RenameTargetPath = targetPath.string();
	m_RenameIsDirectory = fs::is_directory(targetPath, ec);
	std::string initialName;
	if (m_RenameIsDirectory)
	{
		m_RenameExtension.clear();
		initialName = targetPath.filename().string();
	}
	else
	{
		m_RenameExtension = targetPath.extension().string();
		initialName = targetPath.stem().string();
	}

	std::memset(m_RenameBuffer, 0, sizeof(m_RenameBuffer));
	strncpy_s(m_RenameBuffer, sizeof(m_RenameBuffer), initialName.c_str(), _TRUNCATE);
	m_RenameError.clear();
	m_OpenRenamePopup = true;
}

void AssetsPanel::DrawRenamePopup()
{
	if (!ImGui::BeginPopupModal("Rename Asset", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		return;

	ImGui::TextUnformatted(m_RenameIsDirectory ? "New folder name:" : "New name:");
	if (ImGui::IsWindowAppearing())
		ImGui::SetKeyboardFocusHere();

	ImGui::SetNextItemWidth(260.0f);
	const bool enterPressed = ImGui::InputText(
		"##RenameInput",
		m_RenameBuffer,
		sizeof(m_RenameBuffer),
		ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
	if (!m_RenameIsDirectory && !m_RenameExtension.empty())
	{
		ImGui::SameLine();
		ImGui::TextDisabled("%s", m_RenameExtension.c_str());
	}

	if (!m_RenameError.empty())
		ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", m_RenameError.c_str());

	const bool confirm = enterPressed || ImGui::Button("Rename", ImVec2(100.0f, 0.0f));
	ImGui::SameLine();
	const bool cancel = ImGui::Button("Cancel", ImVec2(100.0f, 0.0f)) ||
		ImGui::IsKeyPressed(ImGuiKey_Escape, false);

	if (confirm)
	{
		std::string name = TrimAssetName(m_RenameBuffer);
		if (!m_RenameIsDirectory && !m_RenameExtension.empty())
		{
			if (EndsWithCaseInsensitive(name, m_RenameExtension))
				name = TrimAssetName(name.substr(0, name.size() - m_RenameExtension.size()));
			if (!name.empty())
				name += m_RenameExtension;
		}

		if (RenameAsset(m_RenameTargetPath, name, m_RenameError))
		{
			m_RenameError.clear();
			ImGui::CloseCurrentPopup();
		}
	}
	else if (cancel)
	{
		m_RenameError.clear();
		ImGui::CloseCurrentPopup();
	}

	ImGui::EndPopup();
}

void AssetsPanel::BeginNewFolder(const fs::path& parentDir)
{
	m_NewFolderParent = parentDir.empty() ? m_CurrentDirectory : parentDir;

	std::string defaultName = "NewFolder";
	int suffix = 0;
	std::error_code ec;
	while (fs::exists(m_NewFolderParent / defaultName, ec))
		defaultName = "NewFolder_" + std::to_string(++suffix);

	std::memset(m_NewFolderBuffer, 0, sizeof(m_NewFolderBuffer));
	strncpy_s(m_NewFolderBuffer, sizeof(m_NewFolderBuffer), defaultName.c_str(), _TRUNCATE);
	m_NewFolderError.clear();
	m_OpenNewFolderPopup = true;
}

void AssetsPanel::DrawNewFolderPopup()
{
	if (!ImGui::BeginPopupModal("New Folder", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		return;

	ImGui::TextUnformatted("Folder name:");
	if (ImGui::IsWindowAppearing())
		ImGui::SetKeyboardFocusHere();

	ImGui::SetNextItemWidth(260.0f);
	const bool enterPressed = ImGui::InputText(
		"##NewFolderInput",
		m_NewFolderBuffer,
		sizeof(m_NewFolderBuffer),
		ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);

	if (!m_NewFolderError.empty())
		ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", m_NewFolderError.c_str());

	const bool confirm = enterPressed || ImGui::Button("Create", ImVec2(100.0f, 0.0f));
	ImGui::SameLine();
	const bool cancel = ImGui::Button("Cancel", ImVec2(100.0f, 0.0f)) ||
		ImGui::IsKeyPressed(ImGuiKey_Escape, false);

	if (confirm)
	{
		if (CreateFolder(m_NewFolderParent, m_NewFolderBuffer, m_NewFolderError))
		{
			m_NewFolderError.clear();
			ImGui::CloseCurrentPopup();
		}
	}
	else if (cancel)
	{
		m_NewFolderError.clear();
		ImGui::CloseCurrentPopup();
	}

	ImGui::EndPopup();
}

bool AssetsPanel::CreateFolder(const fs::path& parentDir, const std::string& folderName, std::string& error)
{
	error.clear();
	const std::string trimmed = TrimAssetName(folderName);
	if (trimmed.empty() || trimmed == "." || trimmed == ".." || HasIllegalAssetNameChars(trimmed))
	{
		error = "Invalid folder name.";
		return false;
	}

	std::error_code ec;
	const fs::path baseDir = parentDir.empty() ? m_CurrentDirectory : parentDir;
	fs::create_directories(baseDir, ec);
	if (ec)
	{
		error = "Failed to access parent folder: " + ec.message();
		return false;
	}

	const fs::path target = baseDir / trimmed;
	if (fs::exists(target, ec))
	{
		error = "A folder or file with that name already exists.";
		return false;
	}

	if (!fs::create_directory(target, ec) || ec)
	{
		error = ec ? ec.message() : "Failed to create folder.";
		Error_Core("Failed to create folder {0}: {1}", target.string(), error);
		return false;
	}

	Info_Core("Created folder: {0}", target.string());
	RefreshCurrentDirectory();
	const std::string createdNorm = Engine::AssetDatabase::NormalizePath(target);
	for (size_t i = 0; i < m_CurrentAssets.size(); ++i)
	{
		if (Engine::AssetDatabase::NormalizePath(m_CurrentAssets[i].path) == createdNorm)
		{
			m_SelectedIndex = static_cast<int>(i);
			break;
		}
	}
	return true;
}

void AssetsPanel::CreateSceneAsset()
{
	std::error_code ec;
	fs::create_directories(m_CurrentDirectory, ec);
	if (ec)
	{
		Error_Core("Failed to create scene directory: {0}", ec.message());
		return;
	}
	const fs::path base = m_CurrentDirectory / "NewScene";
	fs::path target = base.string() + ".tscene";
	int suffix = 0;
	while (fs::exists(target))
		target = base.string() + "_" + std::to_string(++suffix) + ".tscene";

	Scene emptyScene;
	std::string error;
	if (!SceneSerializer::Save(emptyScene, target.string(), error))
	{
		Error_Core("Failed to create scene: {0}", error);
		return;
	}
	SyncRegistry();
	RefreshCurrentDirectory();
	Info_Core("Created empty scene: {0}", target.string());
}

void AssetsPanel::CreateMaterialAsset()
{
	// Make sure the target directory exists before writing into it
	std::error_code ec;
	fs::create_directories(m_CurrentDirectory, ec);

	// Find a non-clashing name: NewMaterial.tmat, NewMaterial_1.tmat, ...
	fs::path base = m_CurrentDirectory / "NewMaterial";
	fs::path target = base.string() + ".tmat";
	int suffix = 0;
	while (fs::exists(target))
		target = base.string() + "_" + std::to_string(++suffix) + ".tmat";

	// Create with a shader that actually exists so the inspector has
	// parameters to show (Lamber.shader ships with the engine)
	Ref<RHIShader> shader = ShaderLibiray::Get("res/shaders/Lamber.shader");
	Ref<Engine::Material> mat = Engine::MaterialLibrary::CreateDefault(
		target.stem().string(), shader);

	if (!Engine::MaterialLibrary::Save(mat, target.string()))
	{
		Error_Core("Failed to create material: {0}", target.string());
		return;
	}

	Info_Core("Created material: {0}", target.string());
	SyncRegistry();
	RefreshCurrentDirectory();
}

void AssetsPanel::DeleteAsset(const std::string& path)
{
	try
	{
		const fs::path target(path);
		if (fs::is_directory(target))
			fs::remove_all(target);
		else
		{
			fs::path meta(target.string() + ".meta");
			std::error_code ec;
			fs::remove(meta, ec);
			fs::remove(target);
		}

		std::error_code ec;
		while (!m_CurrentDirectory.empty() && !fs::exists(m_CurrentDirectory, ec))
		{
			if (m_CurrentDirectory == m_RootDirectory || m_CurrentDirectory == m_CurrentDirectory.parent_path())
			{
				m_CurrentDirectory = m_RootDirectory;
				break;
			}
			m_CurrentDirectory = m_CurrentDirectory.parent_path();
		}

		Info_Core("Deleted asset: {0}", path);
		SyncRegistry();
		RefreshCurrentDirectory();
	}
	catch (const std::exception& e)
	{
		Error_Core("Failed to delete asset: {0}", e.what());
	}
}

bool AssetsPanel::RenameAsset(const std::string& oldPath, const std::string& newName, std::string& error)
{
	error.clear();
	const std::string trimmed = TrimAssetName(newName);
	if (trimmed.empty() || trimmed == "." || trimmed == ".." || HasIllegalAssetNameChars(trimmed))
	{
		error = "Invalid name.";
		return false;
	}

	try
	{
		std::error_code ec;
		const fs::path oldFs(oldPath);
		if (!fs::exists(oldFs, ec))
		{
			error = "Asset no longer exists.";
			return false;
		}

		const bool isDir = fs::is_directory(oldFs, ec);
		const fs::path newFs = oldFs.parent_path() / trimmed;

		if (oldFs.filename().string() == trimmed)
			return true;

		if (fs::exists(newFs, ec) && !fs::equivalent(oldFs, newFs, ec))
		{
			error = "An item with that name already exists.";
			return false;
		}

		fs::rename(oldFs, newFs);

		if (!isDir)
		{
			const fs::path oldMeta(oldFs.string() + ".meta");
			const fs::path newMeta(newFs.string() + ".meta");
			if (fs::exists(oldMeta, ec))
			{
				if (fs::exists(newMeta, ec) && !fs::equivalent(oldMeta, newMeta, ec))
					fs::remove(newMeta, ec);
				fs::rename(oldMeta, newMeta);
			}

			if (GetAssetType(newFs) == AssetEntry::Type::Scene)
			{
				const fs::path oldSidecar(Lightmap::DefaultSidecarPath(oldFs.string()));
				const fs::path newSidecar(Lightmap::DefaultSidecarPath(newFs.string()));
				if (!oldSidecar.empty() && fs::exists(oldSidecar, ec) && oldSidecar != newSidecar)
				{
					if (fs::exists(newSidecar, ec) && !fs::equivalent(oldSidecar, newSidecar, ec))
						fs::remove(newSidecar, ec);
					fs::rename(oldSidecar, newSidecar, ec);
				}
			}
		}

		Engine::MaterialLibrary::OnAssetRenamed(oldFs.string(), newFs.string(), isDir);
		TextureLibiary::OnAssetRenamed(oldFs.string(), newFs.string(), isDir);
		My_map::OnAssetRenamed(oldFs.string(), newFs.string(), isDir);
		TextureViewerPanel::OnAssetRenamed(oldFs.string(), newFs.string(), isDir);
		CubemapViewerPanel::OnAssetRenamed(oldFs.string(), newFs.string(), isDir);
		ModelEditorPanel::OnAssetRenamed(oldFs.string(), newFs.string(), isDir);

		if (isDir)
		{
			std::string curDir = m_CurrentDirectory.string();
			if (Engine::AssetDatabase::RemapPath(curDir, oldFs.string(), newFs.string(), true))
				m_CurrentDirectory = curDir;
		}

		Info_Core("Renamed asset: {0} -> {1}", oldPath, newFs.string());
		SyncRegistry();
		RefreshCurrentDirectory();

		const std::string renamedNorm = Engine::AssetDatabase::NormalizePath(newFs);
		for (size_t i = 0; i < m_CurrentAssets.size(); ++i)
		{
			if (Engine::AssetDatabase::NormalizePath(m_CurrentAssets[i].path) == renamedNorm)
			{
				m_SelectedIndex = static_cast<int>(i);
				break;
			}
		}
		return true;
	}
	catch (const std::exception& e)
	{
		error = e.what();
		Error_Core("Failed to rename asset: {0}", e.what());
		return false;
	}
}

void AssetsPanel::OpenAsset(const AssetEntry& entry)
{
	switch (entry.type)
	{
	case AssetEntry::Type::Directory:
		NavigateToDirectory(entry.path);
		break;

	case AssetEntry::Type::Scene:
		if (OnOpenScene) OnOpenScene(entry.path);
		break;

	case AssetEntry::Type::Model:
		ModelEditorPanel::Open(entry.path);
		break;

	case AssetEntry::Type::Texture:
		TextureViewerPanel::Open(entry.path);
		break;
	case AssetEntry::Type::Cubemap:
		// Inspect only; the panel's "Use as Skybox" applies it.
		CubemapViewerPanel::Open(entry.path);
		break;

	case AssetEntry::Type::Material:
		MaterialEditorPanel::Open(entry.path);
		break;

	case AssetEntry::Type::Shader:
		// Open shader in external editor
		{
			std::string command = "start \"\" \"" + entry.path + "\"";
			system(command.c_str());
		}
		break;

	default:
		Warn_Core("Unknown asset type: {0}", entry.path);
		break;
	}
}

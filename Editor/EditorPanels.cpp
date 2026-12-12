#include "Editor/EditorPanels.h"
#include "Editor/LevelEditor.h"

#include "Core/Util.h"
#include "Editor/CommonUI.h"
#include "Scene/Project.h"
#include "Scene/AssetImport.h"
#include "Scene/TextureAsset.h"
#include "Animation/AnimationAsset.h"
#include "Common/Image/Image.h"

#include "Lib/imgui/imgui_internal.h"
#include "Lib/imgui/misc/cpp/imgui_stdlib.h"
#include "Lib/nativefiledialog/src/include/nfd.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <optional>

#ifdef _WIN32
	#define WIN32_LEAN_AND_MEAN
	#define NOMINMAX
	#include <Windows.h>
#endif

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Asset formats

	namespace
	{
		enum class EAssetSourceImportKind
		{
			Level,
			Texture
		};

		struct HAssetBrowserFormat
		{
			const char* Extension;
			EAssetSourceImportKind ImportKind;
			const Reflection::Struct* (*GetAssetType)();
			bool bVisibleInAssetBrowser;
			bool bImportableSource;
		};

		struct ReflectionBinaryObjectHeaderPreview
		{
			unsigned int Magic = 'ROBJ';
			unsigned int FormatVersion = 0;
			unsigned int TypeVersion = 0;
			unsigned int FieldCount = 0;
		};

		static std::string ToLowerCopyEditor(std::string Value)
		{
			std::transform(Value.begin(), Value.end(), Value.begin(), [](unsigned char C) { return (char)tolower(C); });
			return Value;
		}

		static const Reflection::Struct* GetLevelAssetStruct()
		{
			return Reflection::FindStruct<HLevel>();
		}

		static const Reflection::Struct* GetMaterialAssetStruct()
		{
			return Reflection::FindStruct<Material>();
		}

		static const Reflection::Struct* GetParticleAssetStruct()
		{
			return Reflection::FindStruct<HParticleEmitterSettings>();
		}

		static const Reflection::Struct* GetSkeletonAssetStruct()
		{
			return Reflection::FindStruct<Skeleton>();
		}

		static const Reflection::Struct* GetAnimClipAssetStruct()
		{
			return Reflection::FindStruct<AnimClip>();
		}

		static const HAssetBrowserFormat GAssetBrowserFormats[] =
		{
			{ ".clvl", EAssetSourceImportKind::Level,   GetLevelAssetStruct,    true,  true  },
			{ ".gltf", EAssetSourceImportKind::Level,   nullptr,                false, true  },
			{ ".glb",  EAssetSourceImportKind::Level,   nullptr,                false, true  },
			{ ".fbx",  EAssetSourceImportKind::Level,   GetLevelAssetStruct,    false, true  },
			{ ".obj",  EAssetSourceImportKind::Level,   GetLevelAssetStruct,    false, true  },
			{ ".cas",  EAssetSourceImportKind::Texture, nullptr,                true,  false },
			{ ".mat",  EAssetSourceImportKind::Level,   GetMaterialAssetStruct, true,  false },
			{ ".par",  EAssetSourceImportKind::Level,   GetParticleAssetStruct, true,  false },
			{ ".cskel", EAssetSourceImportKind::Level,  GetSkeletonAssetStruct, true,  false },
			{ ".canim", EAssetSourceImportKind::Level,  GetAnimClipAssetStruct, true,  false },
			{ ".dds",  EAssetSourceImportKind::Texture, nullptr,                false, true  },
			{ ".png",  EAssetSourceImportKind::Texture, nullptr,                false, true  },
			{ ".jpg",  EAssetSourceImportKind::Texture, nullptr,                false, true  },
			{ ".jpeg", EAssetSourceImportKind::Texture, nullptr,                false, true  },
			{ ".exr",  EAssetSourceImportKind::Texture, nullptr,                false, true  },
			{ ".hdr",  EAssetSourceImportKind::Texture, nullptr,                false, true  },
			{ ".tiff", EAssetSourceImportKind::Texture, nullptr,                false, true  },
			{ ".tga",  EAssetSourceImportKind::Texture, nullptr,                false, true  },
			{ ".bmp",  EAssetSourceImportKind::Texture, nullptr,                false, true  },
		};

		static const HAssetBrowserFormat* FindAssetBrowserFormat(const std::string& Extension)
		{
			const std::string LowerExt = ToLowerCopyEditor(Extension);
			for (const HAssetBrowserFormat& Format : GAssetBrowserFormats)
			{
				if (LowerExt == Format.Extension)
					return &Format;
			}
			return nullptr;
		}

		static std::string BuildAssetImportDialogFilter()
		{
			std::string Filter;
			for (const HAssetBrowserFormat& Format : GAssetBrowserFormats)
			{
				if (!Format.bImportableSource)
					continue;

				if (!Filter.empty())
					Filter += ",";

				const char* Extension = Format.Extension;
				Filter += Extension[0] == '.' ? Extension + 1 : Extension;
			}
			return Filter;
		}

		static const Reflection::Struct* GetBinaryAssetStructType(const std::string& AbsolutePath)
		{
			DataStream Stream = DataStream::CreateFromFile(AbsolutePath.c_str(), "rb");
			if (!Stream.IsValid())
				return nullptr;

			ReflectionBinaryObjectHeaderPreview Header;
			if (!Stream.Read(Header) || Header.Magic != 'ROBJ')
				return nullptr;

			unsigned int GuidLength = 0;
			if (!Stream.Read(GuidLength))
				return nullptr;

			std::string Guid(GuidLength, '\0');
			if (GuidLength > 0 && !Stream.ReadBytes(Guid.data(), GuidLength))
				return nullptr;

			return Reflection::FindStructByGuid(Guid.c_str());
		}

		static const Reflection::Struct* GetAssetStructTypeFromPath(const std::string& AbsolutePath)
		{
			const std::string Extension = ToLowerCopyEditor(std::filesystem::path(AbsolutePath).extension().string());
			if (Extension == ".cas")
				return GetBinaryAssetStructType(AbsolutePath);

			const HAssetBrowserFormat* Format = FindAssetBrowserFormat(Extension);
			if (Format != nullptr && Format->GetAssetType != nullptr)
				return Format->GetAssetType();

			return nullptr;
		}

		static bool IsAssetBrowserExtension(const std::string& Extension)
		{
			const HAssetBrowserFormat* Format = FindAssetBrowserFormat(Extension);
			return Format != nullptr && Format->bVisibleInAssetBrowser;
		}
	}

	const Reflection::Struct* GetAssetTypeFromPath(const std::string& AbsolutePath)
	{
		return GetAssetStructTypeFromPath(AbsolutePath);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Asset browser

	// Asset browser implementation
	struct AssetEntry
	{
		std::string DisplayName; // relative to DataPath or folder name
		std::string FullPath;    // absolute path
		bool bIsDirectory = false;
		std::string Extension;   // e.g. ".clvl" or ".cas"
		const Reflection::Struct* AssetType = nullptr;
	};

	static std::string s_CurrentRelPath = ""; // relative to GCurrentProject->DataPath
	static std::vector<AssetEntry> s_CurrentEntries;
	static std::vector<AssetEntry> s_CurrentEntriesFull;
	static std::string s_RevealedAssetRelPath;


	// path::string() throws for a name with no narrow (ANSI code page) representation; the browser skips those entries.
	static std::optional<std::string> NarrowPathString(const std::filesystem::path& Path, bool bGeneric = false)
	{
#ifdef _WIN32
		const std::wstring Wide = bGeneric ? Path.generic_wstring() : Path.wstring();
		if (Wide.empty())
			return std::string();

		BOOL bUsedDefaultChar = FALSE;
		const int Length = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, Wide.data(), int(Wide.size()), nullptr, 0, nullptr, &bUsedDefaultChar);
		if (Length <= 0 || bUsedDefaultChar)
			return std::nullopt;

		std::string Narrow(size_t(Length), '\0');
		WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, Wide.data(), int(Wide.size()), Narrow.data(), Length, nullptr, nullptr);
		return Narrow;
#else
		return bGeneric ? Path.generic_string() : Path.string();
#endif
	}

	// Fills an asset entry for a directory or a browsable asset file; false skips the entry.
	static bool MakeAssetEntry(const std::filesystem::directory_entry& Entry, const std::filesystem::path& DisplayPath, bool bAllowDirectories, AssetEntry& Out)
	{
		std::error_code Error;
		const bool bIsDirectory = bAllowDirectories && Entry.is_directory(Error);
		if (!bIsDirectory && !Entry.is_regular_file(Error))
			return false;

		const std::filesystem::path FullPath = std::filesystem::absolute(Entry.path(), Error);
		if (Error)
			return false;

		std::optional<std::string> FullName = NarrowPathString(FullPath);
		std::optional<std::string> DisplayName = NarrowPathString(DisplayPath, true);
		std::optional<std::string> Extension = NarrowPathString(Entry.path().extension());
		if (!FullName || !DisplayName || !Extension)
			return false;

		std::transform(Extension->begin(), Extension->end(), Extension->begin(), ::tolower);
		if (!bIsDirectory && !IsAssetBrowserExtension(*Extension))
			return false;

		Out = AssetEntry();
		Out.FullPath = std::move(*FullName);
		Out.DisplayName = std::move(*DisplayName);
		Out.bIsDirectory = bIsDirectory;
		if (!bIsDirectory)
		{
			Out.Extension = std::move(*Extension);
			Out.AssetType = GetAssetStructTypeFromPath(Out.FullPath);
		}
		return true;
	}

	static void ScanAllLevels(const std::filesystem::path& DataPath, std::vector<AssetEntry>& OutAll)
	{
		OutAll.clear();

		std::error_code Error;
		std::filesystem::recursive_directory_iterator It(DataPath, std::filesystem::directory_options::skip_permission_denied, Error);
		for (; !Error && It != std::filesystem::recursive_directory_iterator(); It.increment(Error))
		{
			std::error_code RelativeError;
			const std::filesystem::path RelativePath = std::filesystem::relative(It->path(), DataPath, RelativeError); // full relative path
			AssetEntry Entry;
			if (!RelativeError && MakeAssetEntry(*It, RelativePath, false, Entry))
				OutAll.push_back(std::move(Entry));
		}

		// sort by relative path
		std::sort(OutAll.begin(), OutAll.end(), [](const AssetEntry& a, const AssetEntry& b) {
			return a.DisplayName < b.DisplayName;
			});
	}

	static void RefreshCurrentFolder()
	{
		if (!GCurrentProject) return;
		s_CurrentEntries.clear();

		std::filesystem::path base = GCurrentProject->DataPath;
		std::filesystem::path folder = base / s_CurrentRelPath;

		std::error_code Error;
		std::filesystem::directory_iterator It(folder, Error);
		for (; !Error && It != std::filesystem::directory_iterator(); It.increment(Error))
		{
			AssetEntry Entry;
			if (MakeAssetEntry(*It, It->path().filename(), true, Entry))
				s_CurrentEntries.push_back(std::move(Entry));
		}

		// sort: directories first, then files, both alphabetical
		std::sort(s_CurrentEntries.begin(), s_CurrentEntries.end(), [](const AssetEntry& a, const AssetEntry& b) {
			if (a.bIsDirectory != b.bIsDirectory) return a.bIsDirectory > b.bIsDirectory;
			return a.DisplayName < b.DisplayName;
			});
	}

	static void RevealInExplorerPlatform(const std::string& Path)
	{
		if (Path.empty()) return;
		if (std::filesystem::is_regular_file(Path))
		{
			std::string cmd = std::string("explorer /select,\"") + Path + "\"";
			system(cmd.c_str());
		}
		else
		{
			std::string cmd = std::string("explorer \"") + Path + "\"";
			system(cmd.c_str());
		}
	}

	void RevealAssetInBrowser(HEditorState& Editor, const std::string& RelativePath)
	{
		if (RelativePath.empty())
			return;

		std::filesystem::path RelPath(RelativePath);
		const std::filesystem::path Parent = RelPath.parent_path();
		s_CurrentRelPath = Parent.empty() ? std::string() : Parent.generic_string();
		s_RevealedAssetRelPath = RelPath.generic_string();
		RefreshCurrentFolder();
		ScanAllLevels(GCurrentProject->DataPath, s_CurrentEntriesFull);
		FocusAssetBrowser(Editor);
	}

	void DrawAssetBrowser(EngineWorld& World, HEditorState& EditorState, Camera& camera)
	{
		if (!GCurrentProject) return;

		static bool bInitialized = false;
		static std::string SearchText;

		if (!bInitialized)
		{
			RefreshCurrentFolder();
			ScanAllLevels(GCurrentProject->DataPath, s_CurrentEntriesFull);
			bInitialized = true;
		}

		if (ImGui::Begin(EditorUI::AssetsWindow))
		{
			if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
				EditorState.ActiveWorkspace = GetLevelWorkspace();

			const auto GetEntryIcon = [](const AssetEntry& Entry) -> const char*
			{
				if (Entry.bIsDirectory) return ICON_FA_FOLDER;
				if (Entry.AssetType == Reflection::FindStruct<Texture2>()) return ICON_FA_FILE_IMAGE;
				if (Entry.AssetType == Reflection::FindStruct<Mesh2>()) return ICON_FA_CUBE;
				if (Entry.AssetType == Reflection::FindStruct<Skeleton>()) return ICON_FA_BONE;
				if (Entry.AssetType == Reflection::FindStruct<AnimClip>()) return ICON_FA_PROJECT_DIAGRAM;
				if (Entry.AssetType == Reflection::FindStruct<Material>()) return ICON_FA_CIRCLE;
				if (Entry.AssetType == Reflection::FindStruct<HParticleEmitterSettings>()) return ICON_FA_BRAILLE;
				if (Entry.AssetType == Reflection::FindStruct<HLevel>()) return ICON_FA_LAYER_GROUP;
				return ICON_FA_FILE;
			};

			const auto OpenEntryAsset = [&](const AssetEntry& Entry)
			{
				if (Entry.bIsDirectory || Entry.AssetType == nullptr)
					return false;
				const std::string RelativePath = AssetSystem::Get().MakePathRelativeToBakedFolder(Entry.FullPath);
				return OpenAssetInEditor(EditorState, World, RelativePath, Entry.AssetType);
			};

			const auto SpawnEntryAsset = [&](const AssetEntry& Entry)
			{
				if (Entry.bIsDirectory)
					return;
				SpawnLevelInstanceInFrontOfCamera(World, camera, Entry.FullPath);
			};

			// Current path display (relative) and search box
			std::string shown = s_CurrentRelPath.empty() ? std::string("/") : s_CurrentRelPath;
			ImGui::Text("%s %s", ICON_FA_FOLDER_OPEN, shown.c_str());
			ImGui::SetNextItemWidth(-90.0f);
			ImGui::InputTextWithHint("##asset_search", "Search (global)", &SearchText);
			ImGui::SameLine();
			if (ImGui::Button("Clear")) { SearchText.clear(); }

			ImGui::Spacing();

			// Controls: Up, Refresh, Import
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
			if (SearchText.empty())
			{
				if (!s_CurrentRelPath.empty())
				{
					if (ImGui::Button(ICON_FA_ARROW_UP " Up"))
					{
						std::filesystem::path p(s_CurrentRelPath);
						p = p.parent_path();
						if (p == std::filesystem::path(".") || p.string() == ".")
							s_CurrentRelPath.clear();
						else
							s_CurrentRelPath = p.generic_string();
						RefreshCurrentFolder();
					}
					ImGui::SameLine();
				}

				if (ImGui::Button(ICON_FA_SYNC " Refresh"))
				{
					RefreshCurrentFolder();
					ScanAllLevels(GCurrentProject->DataPath, s_CurrentEntriesFull);
				}
				ImGui::SameLine();
			}
			else
			{
				// When searching, provide a button to refresh global list only
				if (ImGui::Button(ICON_FA_SEARCH " Refresh Search"))
				{
					ScanAllLevels(GCurrentProject->DataPath, s_CurrentEntriesFull);
				}
				ImGui::SameLine();
			}

			if (ImGui::Button(ICON_FA_PLUS " Import"))
			{
				char* Path = nullptr;
				const std::string ImportFilter = BuildAssetImportDialogFilter();
				nfdresult_t result = NFD_OpenDialog(ImportFilter.c_str(), nullptr, &Path);
				if (result == NFD_OKAY)
				{
					std::string SourcePath = Path;
					free(Path);
					const std::string Extension = ToLowerCopyEditor(std::filesystem::path(SourcePath).extension().string());
					const HAssetBrowserFormat* Format = FindAssetBrowserFormat(Extension);

					std::filesystem::path ImportPath;
					if (AssetSystem::Get().IsPathInSourceFolder(SourcePath))
					{
						const std::string SourcePathRel = AssetSystem::Get().MakePathRelativeToSourceFolder(SourcePath);
						ImportPath = std::filesystem::path(AssetSystem::Get().DataPath) / SourcePathRel;
					}
					else
					{
						ImportPath = std::filesystem::path(AssetSystem::Get().DataPath) / std::filesystem::path(SourcePath).filename();
					}

					std::filesystem::create_directories(ImportPath.parent_path());

					if (Format != nullptr && Format->ImportKind == EAssetSourceImportKind::Texture)
					{
						ImportPath.replace_extension(".cas");
						Image SourceImage;
						if (SourceImage.LoadFromFile(SourcePath.c_str()))
						{
							UPtr<Texture2> ImportedTexture(ImportTextureAssetFromImage(SourceImage, SourcePath.c_str()));
							if (ImportedTexture != nullptr)
							{
								SaveTextureAssetToFile(*ImportedTexture, ImportPath.string().c_str());
							}
						}
					}
					else if (Format != nullptr && Format->ImportKind == EAssetSourceImportKind::Level)
					{
						Columbus::Assets::ImportLevel(SourcePath.c_str(), ImportPath.string().c_str());
					}

					// after import, refresh both current folder and global list
					RefreshCurrentFolder();
					ScanAllLevels(GCurrentProject->DataPath, s_CurrentEntriesFull);
				}
			}
			ImGui::PopStyleVar();

			ImGui::Separator();

			ImGui::BeginChild("assets_list", ImVec2(0, 0), true);

			if (SearchText.empty())
			{
				// Show current folder contents
				for (size_t i = 0; i < s_CurrentEntries.size(); ++i)
				{
					const AssetEntry& E = s_CurrentEntries[i];
					ImGui::PushID((int)i);

					if (E.bIsDirectory)
					{
						const std::string RowLabel = std::string(GetEntryIcon(E)) + " " + E.DisplayName;
						const bool bRevealed = !s_RevealedAssetRelPath.empty() && s_RevealedAssetRelPath == ((std::filesystem::path(s_CurrentRelPath) / E.DisplayName).generic_string());
						ImGui::Selectable(RowLabel.c_str(), bRevealed);

						// click to descend
						if (ImGui::IsItemClicked())
						{
							if (s_CurrentRelPath.empty())
								s_CurrentRelPath = E.DisplayName;
							else
								s_CurrentRelPath = (std::filesystem::path(s_CurrentRelPath) / E.DisplayName).generic_string();
							RefreshCurrentFolder();
						}

						// context menu
						if (ImGui::BeginPopupContextItem("asset_context"))
						{
							if (ImGui::MenuItem("Open"))
							{
								if (s_CurrentRelPath.empty())
									s_CurrentRelPath = E.DisplayName;
								else
									s_CurrentRelPath = (std::filesystem::path(s_CurrentRelPath) / E.DisplayName).generic_string();
								RefreshCurrentFolder();
							}
							if (ImGui::MenuItem("Spawn"))
							{
								SpawnLevelInstanceInFrontOfCamera(World, camera, E.FullPath);
							}
							if (ImGui::MenuItem("Reveal in Explorer"))
							{
								RevealInExplorerPlatform(E.FullPath);
							}
							ImGui::EndPopup();
						}
					}
					else
					{
						const std::string RelativePath = AssetSystem::Get().MakePathRelativeToBakedFolder(E.FullPath);
						const bool bRevealed = !s_RevealedAssetRelPath.empty() && s_RevealedAssetRelPath == RelativePath;
						const std::string RowLabel = std::string(GetEntryIcon(E)) + " " + E.DisplayName;
						ImGui::Selectable(RowLabel.c_str(), bRevealed);

						// double-click levels to spawn, other assets to open
						if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0))
						{
							if (E.AssetType == Reflection::FindStruct<HLevel>())
								SpawnEntryAsset(E);
							else
								OpenEntryAsset(E);
						}

						// context menu
						if (ImGui::BeginPopupContextItem("asset_context"))
						{
							if (ImGui::MenuItem("Open"))
							{
								OpenEntryAsset(E);
							}
							if (E.AssetType == Reflection::FindStruct<HLevel>() && ImGui::MenuItem("Spawn"))
							{
								SpawnEntryAsset(E);
							}
							if (ImGui::MenuItem("Reveal in Browser"))
							{
								RevealAssetInBrowser(EditorState, RelativePath);
							}
							if (ImGui::MenuItem("Reveal in Explorer"))
							{
								RevealInExplorerPlatform(E.FullPath);
							}
							ImGui::EndPopup();
						}
					}

					ImGui::PopID();
				}
			}
			else
			{
				// Show flat filtered list from global index
				std::string lowSearch = SearchText;
				std::transform(lowSearch.begin(), lowSearch.end(), lowSearch.begin(), ::tolower);

				for (size_t i = 0; i < s_CurrentEntriesFull.size(); ++i)
				{
					const AssetEntry& E = s_CurrentEntriesFull[i];
					std::string lowRel = E.DisplayName;
					std::transform(lowRel.begin(), lowRel.end(), lowRel.begin(), ::tolower);

					if (lowRel.find(lowSearch) == std::string::npos)
						continue;

					ImGui::PushID((int)i);
					const bool bRevealed = !s_RevealedAssetRelPath.empty() && s_RevealedAssetRelPath == E.DisplayName;
					const std::string RowLabel = std::string(GetEntryIcon(E)) + " " + E.DisplayName;
					ImGui::Selectable(RowLabel.c_str(), bRevealed);

					// double-click levels to spawn, others open
					if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0))
					{
						if (E.AssetType == Reflection::FindStruct<HLevel>())
							SpawnEntryAsset(E);
						else
							OpenEntryAsset(E);
					}

					// click to open folder containing the file in the folder view
					if (ImGui::IsItemClicked(0))
					{
						// compute relative folder and set current path to it
						std::filesystem::path rel(E.DisplayName);
						std::filesystem::path parent = rel.parent_path();
						if (parent == std::filesystem::path("."))
							s_CurrentRelPath.clear();
						else
							s_CurrentRelPath = parent.generic_string();
						RefreshCurrentFolder();
					}

					// context menu for search results
					if (ImGui::BeginPopupContextItem("asset_context"))
					{
						if (ImGui::MenuItem("Open"))
						{
							OpenEntryAsset(E);
						}
						if (E.AssetType == Reflection::FindStruct<HLevel>() && ImGui::MenuItem("Spawn"))
						{
							SpawnEntryAsset(E);
						}
						if (ImGui::MenuItem("Reveal in Browser"))
						{
							RevealAssetInBrowser(EditorState, E.DisplayName);
						}
						if (ImGui::MenuItem("Reveal in Explorer"))
						{
							RevealInExplorerPlatform(E.FullPath);
						}
						ImGui::EndPopup();
					}

					ImGui::PopID();
				}
			}

			ImGui::EndChild();
		}
		ImGui::End();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Log

	static const char* GetLogTypeLabel(Log::Type Type)
	{
		switch (Type)
		{
			case Log::Type_Initialization: return "Init";
			case Log::Type_Success:        return "Success";
			case Log::Type_Message:        return "Info";
			case Log::Type_Warning:        return "Warning";
			case Log::Type_Error:          return "Error";
			case Log::Type_Fatal:          return "Fatal";
			default:                       return "Other";
		}
	}

	static const char* GetLogTypeIcon(Log::Type Type)
	{
		switch (Type)
		{
			case Log::Type_Initialization: return ICON_FA_COG;
			case Log::Type_Success:        return ICON_FA_CHECK;
			case Log::Type_Message:        return ICON_FA_INFO_CIRCLE;
			case Log::Type_Warning:        return ICON_FA_EXCLAMATION_TRIANGLE;
			case Log::Type_Error:          return ICON_FA_TIMES_CIRCLE;
			case Log::Type_Fatal:          return ICON_FA_SKULL_CROSSBONES;
			default:                       return ICON_FA_CIRCLE;
		}
	}

	static ImVec4 GetLogTypeColour(Log::Type Type)
	{
		switch (Type)
		{
			case Log::Type_Initialization: return ImVec4(0.45f, 0.82f, 1.0f, 1.0f);
			case Log::Type_Success:        return ImVec4(0.45f, 0.88f, 0.53f, 1.0f);
			case Log::Type_Message:        return ImVec4(0.82f, 0.84f, 0.87f, 1.0f);
			case Log::Type_Warning:        return ImVec4(1.0f, 0.76f, 0.36f, 1.0f);
			case Log::Type_Error:          return ImVec4(1.0f, 0.43f, 0.40f, 1.0f);
			case Log::Type_Fatal:          return ImVec4(0.86f, 0.49f, 1.0f, 1.0f);
			default:                       return ImVec4(0.75f, 0.75f, 0.75f, 1.0f);
		}
	}

	static int GetLogTypeIndex(Log::Type Type)
	{
		switch (Type)
		{
			case Log::Type_Initialization: return 0;
			case Log::Type_Success:        return 1;
			case Log::Type_Message:        return 2;
			case Log::Type_Warning:        return 3;
			case Log::Type_Error:          return 4;
			case Log::Type_Fatal:          return 5;
			default:                       return -1;
		}
	}

	void DrawLogWindow(HEditorState& EditorState)
	{
		if (ImGui::Begin(EditorUI::LogWindow))
		{
			if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
				EditorState.ActiveWorkspace = GetLevelWorkspace();

			static std::array<bool, 6> EnabledFilters = {};

			const auto DrawFilterButton = [&](Log::Type Type)
			{
				const int Index = GetLogTypeIndex(Type);
				const bool bEnabled = EnabledFilters[Index];
				const ImVec4 Colour = GetLogTypeColour(Type);

				ImGui::PushStyleColor(ImGuiCol_Button, bEnabled ? ImVec4(Colour.x * 0.32f, Colour.y * 0.32f, Colour.z * 0.32f, 1.0f) : ImVec4(0.12f, 0.125f, 0.125f, 1.0f));
				ImGui::PushStyleColor(ImGuiCol_ButtonHovered, bEnabled ? ImVec4(Colour.x * 0.45f, Colour.y * 0.45f, Colour.z * 0.45f, 1.0f) : ImVec4(0.17f, 0.175f, 0.175f, 1.0f));
				ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(Colour.x * 0.55f, Colour.y * 0.55f, Colour.z * 0.55f, 1.0f));
				ImGui::PushStyleColor(ImGuiCol_Text, bEnabled ? Colour : ImVec4(0.78f, 0.80f, 0.83f, 1.0f));
				if (ImGui::Button(GetLogTypeLabel(Type)))
					EnabledFilters[Index] = !EnabledFilters[Index];
				ImGui::PopStyleColor(4);
			};

			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, 5.0f));
			DrawFilterButton(Log::Type_Initialization); ImGui::SameLine();
			DrawFilterButton(Log::Type_Success); ImGui::SameLine();
			DrawFilterButton(Log::Type_Message); ImGui::SameLine();
			DrawFilterButton(Log::Type_Warning); ImGui::SameLine();
			DrawFilterButton(Log::Type_Error); ImGui::SameLine();
			DrawFilterButton(Log::Type_Fatal);
			ImGui::PopStyleVar();

			bool bAnyFilterEnabled = false;
			for (bool bEnabled : EnabledFilters)
				bAnyFilterEnabled |= bEnabled;

			ImGui::Spacing();
			ImGui::Separator();

			if (ImGui::BeginChild("log_scroll", ImVec2(0, 0), false, ImGuiWindowFlags_HorizontalScrollbar))
			{
				static std::vector<int> SelectedEntries;
				static int SelectionAnchor = -1;

				const auto IsSelected = [&](int EntryIndex)
				{
					return std::find(SelectedEntries.begin(), SelectedEntries.end(), EntryIndex) != SelectedEntries.end();
				};

				const auto SelectSingle = [&](int EntryIndex)
				{
					SelectedEntries.clear();
					SelectedEntries.push_back(EntryIndex);
					SelectionAnchor = EntryIndex;
				};

				const auto GetEntryDisplayText = [](const Log::Msg& Entry) -> std::string
				{
					return std::string(Entry.text.c_str());
				};

				const auto CopySelectionToClipboard = [&]()
				{
					if (SelectedEntries.empty())
						return;

					std::vector<int> Sorted = SelectedEntries;
					std::sort(Sorted.begin(), Sorted.end());

					const auto& AllEntries = Log::GetData();
					std::string ClipboardText;

					for (int EntryIndex : Sorted)
					{
						if (EntryIndex < 0 || EntryIndex >= (int)AllEntries.size())
							continue;

						const Log::Msg& Entry = AllEntries[EntryIndex];
						const std::string EntryText = GetEntryDisplayText(Entry);
						ClipboardText += "[";
						ClipboardText += GetLogTypeLabel(Entry.type);
						ClipboardText += "] ";
						ClipboardText += EntryText;
						ClipboardText += '\n';
					}

					if (!ClipboardText.empty())
						ImGui::SetClipboardText(ClipboardText.c_str());
				};

				const ImGuiIO& Io = ImGui::GetIO();
				const auto& Entries = Log::GetData();
				std::vector<int> VisibleEntries;
				VisibleEntries.reserve(Entries.size());

				for (int i = 0; i < (int)Entries.size(); ++i)
				{
					const int TypeIndex = GetLogTypeIndex(Entries[i].type);
					if (bAnyFilterEnabled && (TypeIndex < 0 || !EnabledFilters[TypeIndex]))
						continue;

					VisibleEntries.push_back(i);
				}

				ImGuiListClipper Clipper;
				Clipper.Begin((int)VisibleEntries.size());
				while (Clipper.Step())
				{
					for (int VisibleIndex = Clipper.DisplayStart; VisibleIndex < Clipper.DisplayEnd; ++VisibleIndex)
					{
						const int EntryIndex = VisibleEntries[VisibleIndex];
						const Log::Msg& Entry = Entries[EntryIndex];
						const std::string EntryText = GetEntryDisplayText(Entry);
						const ImVec4 TypeColour = GetLogTypeColour(Entry.type);
						const bool bSelected = IsSelected(EntryIndex);
						std::string RowText = std::string(GetLogTypeIcon(Entry.type)) + " [" + GetLogTypeLabel(Entry.type) + "] " + EntryText;

						ImGui::PushID(EntryIndex);
						ImGui::PushStyleColor(ImGuiCol_Text, TypeColour);
						if (ImGui::Selectable(RowText.c_str(), bSelected, 0, ImVec2(0.0f, 0.0f)))
						{
							if (Io.KeyShift && SelectionAnchor != -1)
							{
								if (!Io.KeyCtrl)
									SelectedEntries.clear();

								auto AnchorIt = std::find(VisibleEntries.begin(), VisibleEntries.end(), SelectionAnchor);
								int AnchorVisibleIndex = AnchorIt != VisibleEntries.end() ? (int)std::distance(VisibleEntries.begin(), AnchorIt) : VisibleIndex;
								const int RangeStart = Math::Min(AnchorVisibleIndex, VisibleIndex);
								const int RangeEnd = Math::Max(AnchorVisibleIndex, VisibleIndex);

								for (int RangeIndex = RangeStart; RangeIndex <= RangeEnd; ++RangeIndex)
								{
									const int RangeEntry = VisibleEntries[RangeIndex];
									if (!IsSelected(RangeEntry))
										SelectedEntries.push_back(RangeEntry);
								}
							}
							else
							if (Io.KeyCtrl)
							{
								auto It = std::find(SelectedEntries.begin(), SelectedEntries.end(), EntryIndex);
								if (It != SelectedEntries.end())
									SelectedEntries.erase(It);
								else
									SelectedEntries.push_back(EntryIndex);
								SelectionAnchor = EntryIndex;
							}
							else
							{
								SelectSingle(EntryIndex);
							}
						}

						if (ImGui::BeginPopupContextItem())
						{
							if (!bSelected)
								SelectSingle(EntryIndex);

							if (ImGui::MenuItem("Copy Selected", "Ctrl+C", false, !SelectedEntries.empty()))
								CopySelectionToClipboard();
							if (ImGui::MenuItem("Clear Selection", nullptr, false, !SelectedEntries.empty()))
								SelectedEntries.clear();
							ImGui::EndPopup();
						}

						ImGui::PopStyleColor();
						ImGui::PopID();
					}
				}
				Clipper.End();

				if (ImGui::BeginPopupContextWindow("log_window_context", ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems))
				{
					if (ImGui::MenuItem("Copy Selected", "Ctrl+C", false, !SelectedEntries.empty()))
						CopySelectionToClipboard();
					if (ImGui::MenuItem("Clear Selection", nullptr, false, !SelectedEntries.empty()))
						SelectedEntries.clear();
					ImGui::EndPopup();
				}

				if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !SelectedEntries.empty() && Io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_C, false))
					CopySelectionToClipboard();

				if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 2.0f)
					ImGui::SetScrollHereY(1.0f);
			}
			ImGui::EndChild();
		}
		ImGui::End();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Types

	static const char* GetReflectionFieldIcon(const Reflection::Field& Field)
	{
		switch (Field.Type)
		{
			case Reflection::FieldType::Bool:     return ICON_FA_CHECK;
			case Reflection::FieldType::Int:      return ICON_FA_HASHTAG;
			case Reflection::FieldType::Float:    return ICON_FA_DOT_CIRCLE;
			case Reflection::FieldType::Array:    return ICON_FA_LIST;
			case Reflection::FieldType::String:   return ICON_FA_FONT;
			case Reflection::FieldType::Enum:     return ICON_FA_LIST_ALT;
			case Reflection::FieldType::Struct:   return ICON_FA_CUBES;
			case Reflection::FieldType::AssetRef: return ICON_FA_FOLDER_OPEN;
			case Reflection::FieldType::ThingRef: return ICON_FA_LINK;
			default:                              return ICON_FA_CIRCLE;
		}
	}

	static ImVec4 GetReflectionFieldColor(const Reflection::Field& Field)
	{
		switch (Field.Type)
		{
			case Reflection::FieldType::Bool:     return ImVec4(0.47f, 0.80f, 0.53f, 1.0f);
			case Reflection::FieldType::Int:      return ImVec4(0.48f, 0.73f, 1.0f, 1.0f);
			case Reflection::FieldType::Float:    return ImVec4(0.42f, 0.86f, 0.96f, 1.0f);
			case Reflection::FieldType::Array:    return ImVec4(0.92f, 0.74f, 0.38f, 1.0f);
			case Reflection::FieldType::String:   return ImVec4(0.97f, 0.58f, 0.40f, 1.0f);
			case Reflection::FieldType::Enum:     return ImVec4(0.77f, 0.60f, 0.96f, 1.0f);
			case Reflection::FieldType::Struct:   return ImVec4(0.61f, 0.78f, 1.0f, 1.0f);
			case Reflection::FieldType::AssetRef: return ImVec4(0.94f, 0.77f, 0.35f, 1.0f);
			case Reflection::FieldType::ThingRef: return ImVec4(0.93f, 0.51f, 0.64f, 1.0f);
			default:                              return ImVec4(0.75f, 0.75f, 0.75f, 1.0f);
		}
	}

	static std::string GetReflectionFieldTypeLabel(const Reflection::Field& Field)
	{
		switch (Field.Type)
		{
			case Reflection::FieldType::Bool:
			case Reflection::FieldType::Int:
			case Reflection::FieldType::Float:
			case Reflection::FieldType::String:
				return Field.Typename ? Field.Typename : "Unknown";
			case Reflection::FieldType::Array:
			{
				const Reflection::Field& ElementField = Field.Array->ElementField;
				return std::string("Array<") + (ElementField.Typename ? ElementField.Typename : "Unknown") + ">";
			}
			case Reflection::FieldType::Enum:
				return Field.Enum ? std::string("Enum<") + Field.Enum->Name + ">" : "Enum";
			case Reflection::FieldType::Struct:
				return Field.Struct ? std::string("Struct<") + Field.Struct->Name + ">" : "Struct";
			case Reflection::FieldType::AssetRef:
			{
				const Reflection::Struct* TypeStruct = Field.Typeguid ? Reflection::FindStructByGuid(Field.Typeguid) : nullptr;
				return TypeStruct ? std::string("AssetRef<") + TypeStruct->Name + ">" : "AssetRef";
			}
			case Reflection::FieldType::ThingRef:
			{
				const Reflection::Struct* TypeStruct = Field.Typeguid ? Reflection::FindStructByGuid(Field.Typeguid) : nullptr;
				return TypeStruct ? std::string("ThingRef<") + TypeStruct->Name + ">" : "ThingRef";
			}
			default:
				return Field.Typename ? Field.Typename : "Unknown";
		}
	}

	static void DrawReflectionFieldTable(const char* Id, const std::vector<Reflection::Field>& Fields)
	{
		if (Fields.empty())
		{
			ImGui::TextDisabled("No reflected fields.");
			return;
		}

		if (ImGui::BeginTable(Id, 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
		{
			ImGui::TableSetupColumn("Field", ImGuiTableColumnFlags_WidthStretch, 0.50f);
			ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthStretch, 0.35f);
			ImGui::TableSetupColumn("Meta", ImGuiTableColumnFlags_WidthStretch, 0.15f);
			ImGui::TableHeadersRow();

			for (const Reflection::Field& Field : Fields)
			{
				const ImVec4 Accent = GetReflectionFieldColor(Field);
				const std::string TypeLabel = GetReflectionFieldTypeLabel(Field);

				ImGui::TableNextRow();

				ImGui::TableSetColumnIndex(0);
				ImGui::TextColored(Accent, "%s", GetReflectionFieldIcon(Field));
				ImGui::SameLine();
				ImGui::TextColored(Accent, "%s", Field.Name);

				ImGui::TableSetColumnIndex(1);
				ImGui::TextColored(ImVec4(0.78f, 0.82f, 0.88f, 1.0f), "%s", TypeLabel.c_str());

				ImGui::TableSetColumnIndex(2);
				if (Field.Meta && Field.Meta[0] != '\0')
					ImGui::TextWrapped("%s", Field.Meta);
				else
					ImGui::TextDisabled("-");
			}

			ImGui::EndTable();
		}
	}

	static void DrawReflectionFieldSection(const char* Title, const ImVec4& Accent, const char* SourceLabel, const char* TableId, const std::vector<Reflection::Field>& Fields)
	{
		ImGui::Spacing();
		ImGui::PushStyleColor(ImGuiCol_Text, Accent);
		ImGui::Text("%s", Title);
		ImGui::PopStyleColor();

		if (SourceLabel && SourceLabel[0] != '\0')
		{
			ImGui::SameLine();
			ImGui::TextDisabled("%s", SourceLabel);
		}

		DrawReflectionFieldTable(TableId, Fields);
	}

	static void DrawInheritedReflectionFieldSections(const Reflection::Struct* Struct)
	{
		if (!Struct || !Struct->Parent)
			return;

		DrawInheritedReflectionFieldSections(Struct->Parent);

		if (!Struct->Parent->LocalFields.empty())
		{
			std::string Title = std::string(ICON_FA_CODE_BRANCH) + " Inherited Fields";
			std::string Source = std::string("from ") + Struct->Parent->Name;
			std::string TableId = std::string("InheritedFields##") + Struct->Name + "::" + Struct->Parent->Name;
			DrawReflectionFieldSection(Title.c_str(), ImVec4(0.85f, 0.67f, 0.96f, 1.0f), Source.c_str(), TableId.c_str(), Struct->Parent->LocalFields);
		}
	}

	static bool DrawTintedCollapsingHeader(const char* Label, const ImVec4& BaseColor, const ImVec4& TextColor)
	{
		const ImVec4 HoverColor = ImVec4(
			std::min(BaseColor.x + 0.05f, 1.0f),
			std::min(BaseColor.y + 0.05f, 1.0f),
			std::min(BaseColor.z + 0.05f, 1.0f),
			BaseColor.w);
		const ImVec4 ActiveColor = ImVec4(
			std::min(BaseColor.x + 0.09f, 1.0f),
			std::min(BaseColor.y + 0.09f, 1.0f),
			std::min(BaseColor.z + 0.09f, 1.0f),
			BaseColor.w);

		ImGui::PushStyleColor(ImGuiCol_Header, BaseColor);
		ImGui::PushStyleColor(ImGuiCol_HeaderHovered, HoverColor);
		ImGui::PushStyleColor(ImGuiCol_HeaderActive, ActiveColor);
		ImGui::PushStyleColor(ImGuiCol_Text, TextColor);
		const bool bOpen = ImGui::CollapsingHeader(Label, ImGuiTreeNodeFlags_DefaultOpen);
		ImGui::PopStyleColor(4);
		return bOpen;
	}

	static void DrawReflectedEnumNode(const Reflection::Enum* Enum)
	{
		ImGui::PushID(Enum);
		ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.20f, 0.15f, 0.31f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.25f, 0.19f, 0.38f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0.31f, 0.24f, 0.47f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.88f, 0.80f, 1.0f, 1.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 9.0f));
		const bool bOpen = ImGui::TreeNodeEx("EnumNode", ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick, "%s %s", ICON_FA_LIST_ALT, Enum->Name);
		ImGui::PopStyleVar();
		ImGui::PopStyleColor(4);

		ImGui::SameLine(0.0f, 14.0f);
		ImGui::TextDisabled("| %zu values", Enum->Fields.size());

		if (bOpen)
		{
			if (Enum->Fields.empty())
			{
				ImGui::TextDisabled("No enum values registered.");
			}
			else if (ImGui::BeginTable("EnumValues", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
			{
				ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.50f);
				ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.25f);
				ImGui::TableSetupColumn("Index", ImGuiTableColumnFlags_WidthStretch, 0.25f);
				ImGui::TableHeadersRow();

				for (const Reflection::EnumField& Field : Enum->Fields)
				{
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0);
					ImGui::TextColored(ImVec4(0.74f, 0.64f, 0.98f, 1.0f), "%s", Field.Name);
					ImGui::TableSetColumnIndex(1);
					ImGui::Text("%d", Field.Value);
					ImGui::TableSetColumnIndex(2);
					ImGui::Text("%d", Field.Index);
				}

				ImGui::EndTable();
			}

			ImGui::TreePop();
		}

		ImGui::PopID();
	}

	static void DrawReflectedStructNode(const Reflection::Struct* Struct)
	{
		ImGui::PushID(Struct);

		ImGuiTreeNodeFlags NodeFlags = ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick;

		const ImVec4 StructHeader = Struct->Parent ? ImVec4(0.13f, 0.20f, 0.29f, 1.0f) : ImVec4(0.15f, 0.25f, 0.36f, 1.0f);
		const ImVec4 StructHover = Struct->Parent ? ImVec4(0.17f, 0.25f, 0.35f, 1.0f) : ImVec4(0.20f, 0.31f, 0.43f, 1.0f);
		const ImVec4 StructActive = Struct->Parent ? ImVec4(0.22f, 0.31f, 0.42f, 1.0f) : ImVec4(0.25f, 0.36f, 0.50f, 1.0f);
		const ImVec4 StructText = Struct->Parent ? ImVec4(0.84f, 0.90f, 0.98f, 1.0f) : ImVec4(0.88f, 0.95f, 1.0f, 1.0f);
		ImGui::PushStyleColor(ImGuiCol_Header, StructHeader);
		ImGui::PushStyleColor(ImGuiCol_HeaderHovered, StructHover);
		ImGui::PushStyleColor(ImGuiCol_HeaderActive, StructActive);
		ImGui::PushStyleColor(ImGuiCol_Text, StructText);
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 9.0f));
		const bool bOpen = ImGui::TreeNodeEx("StructNode", NodeFlags, "%s %s", Struct->Parent ? ICON_FA_CUBE : ICON_FA_LAYER_GROUP, Struct->Name);
		ImGui::PopStyleVar();
		ImGui::PopStyleColor(4);
		if (Struct->Parent)
		{
			ImGui::SameLine(0.0f, 14.0f);
			ImGui::TextDisabled("%s %s", ICON_FA_CODE_BRANCH, Struct->Parent->Name);
		}

		ImGui::SameLine(0.0f, 14.0f);
		ImGui::TextDisabled("| %zu fields", Struct->Fields.size());

		if (bOpen)
		{
			if (!Struct->LocalFields.empty())
			{
				std::string TableId = std::string("DeclaredFields##") + Struct->Name;
				DrawReflectionFieldSection(
					ICON_FA_TAG " Declared Fields",
					ImVec4(0.58f, 0.83f, 1.0f, 1.0f),
					nullptr,
					TableId.c_str(),
					Struct->LocalFields);
			}
			else
			{
				ImGui::Spacing();
				ImGui::TextDisabled("No fields declared directly on %s.", Struct->Name);
			}

			if (Struct->Parent)
			{
				DrawInheritedReflectionFieldSections(Struct);
			}

			ImGui::Spacing();
			for (const Reflection::Struct* Child : Struct->Children)
			{
				DrawReflectedStructNode(Child);
			}

			ImGui::TreePop();
		}

		ImGui::PopID();
	}

	void DrawTypesWorkspace()
	{
		const auto& Enums = Reflection::GetAllEnums();
		const auto& Structs = Reflection::GetAllStructs();

		if (DrawTintedCollapsingHeader(ICON_FA_LIST_ALT " Enums", ImVec4(0.10f, 0.09f, 0.18f, 1.0f), ImVec4(0.82f, 0.75f, 0.98f, 1.0f)))
		{
			if (Enums.empty())
			{
				ImGui::TextDisabled("No enums registered.");
			}
			else
			{
				for (const Reflection::Enum* Enum : Enums)
					DrawReflectedEnumNode(Enum);
			}
		}

		ImGui::Spacing();
		if (DrawTintedCollapsingHeader(ICON_FA_PROJECT_DIAGRAM " Structs", ImVec4(0.08f, 0.14f, 0.20f, 1.0f), ImVec4(0.78f, 0.88f, 0.98f, 1.0f)))
		{
			for (const Reflection::Struct* Struct : Structs)
			{
				if (Struct->Parent == nullptr)
					DrawReflectedStructNode(Struct);
			}
		}
	}


}

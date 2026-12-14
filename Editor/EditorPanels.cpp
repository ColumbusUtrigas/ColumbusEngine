#include "Editor/EditorPanels.h"
#include "Editor/LevelEditor.h"

#include "Core/Util.h"
#include "Editor/CommonUI.h"
#include "Graphics/DebugUI.h"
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

	// Type filter chips of the asset browser
	enum class EAssetFilter { All, Levels, Meshes, Textures, Materials, Particles, Animation, Count };
	static const char* const GAssetFilterLabels[] = { "All", "Levels", "Meshes", "Textures", "Materials", "Particles", "Animation" };
	static EAssetFilter s_AssetFilter = EAssetFilter::All;

	static EAssetFilter GetAssetFilterGroup(const Reflection::Struct* Type)
	{
		if (Type == Reflection::FindStruct<HLevel>())                    return EAssetFilter::Levels;
		if (Type == Reflection::FindStruct<Mesh2>())                     return EAssetFilter::Meshes;
		if (Type == Reflection::FindStruct<Texture2>())                  return EAssetFilter::Textures;
		if (Type == Reflection::FindStruct<Material>())                  return EAssetFilter::Materials;
		if (Type == Reflection::FindStruct<HParticleEmitterSettings>())  return EAssetFilter::Particles;
		if (Type == Reflection::FindStruct<Skeleton>() || Type == Reflection::FindStruct<AnimClip>()) return EAssetFilter::Animation;
		return EAssetFilter::Count;
	}

	static ImVec4 GetAssetFilterColour(EAssetFilter Filter)
	{
		switch (Filter)
		{
			case EAssetFilter::Levels:    return DebugUI::Srgb(0x4EC9B0);
			case EAssetFilter::Meshes:    return DebugUI::Srgb(0x6CA8FF);
			case EAssetFilter::Textures:  return DebugUI::Srgb(0xE57BB0);
			case EAssetFilter::Materials: return DebugUI::Srgb(0xE0A43A);
			case EAssetFilter::Particles: return DebugUI::Srgb(0xB383F5);
			case EAssetFilter::Animation: return DebugUI::Srgb(0x5DB55F);
			default:                      return DebugUI::GetTheme().TextDim;
		}
	}

	static bool PassesAssetFilter(const AssetEntry& Entry)
	{
		return s_AssetFilter == EAssetFilter::All || Entry.bIsDirectory || GetAssetFilterGroup(Entry.AssetType) == s_AssetFilter;
	}

	// One asset browser row: a selectable with the type icon tinted, the name, and the type faint on the right.
	static void DrawAssetRow(const AssetEntry& Entry, const char* Icon, const std::string& Text, bool bSelected)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		const float Height = ImGui::GetFrameHeight() - 2.0f;
		ImGui::Selectable("##AssetRow", bSelected, ImGuiSelectableFlags_SpanAvailWidth, ImVec2(0.0f, Height));
		const ImVec2 Min = ImGui::GetItemRectMin();
		const ImVec2 Max = ImGui::GetItemRectMax();
		const float Y = IM_TRUNC((Min.y + Max.y - ImGui::GetFontSize()) * 0.5f);
		ImDrawList* Draw = ImGui::GetWindowDrawList();
		const ImVec4 IconColour = Entry.bIsDirectory ? DebugUI::Srgb(0xC9A55A) : GetAssetFilterColour(GetAssetFilterGroup(Entry.AssetType));
		Draw->AddText(ImVec2(Min.x + 4.0f, Y), ImGui::GetColorU32(IconColour), Icon);
		const float TextX = Min.x + 4.0f + ImGui::CalcTextSize(Icon).x + 7.0f;

		float RightX = Max.x - 6.0f;
		if (!Entry.bIsDirectory && Entry.AssetType != nullptr && Entry.AssetType->Name)
		{
			const char* TypeName = Entry.AssetType->Name;
			const float TypeWidth = ImGui::CalcTextSize(TypeName).x;
			if (Max.x - TextX > TypeWidth + 80.0f)
			{
				Draw->AddText(ImVec2(RightX - TypeWidth, Y), ImGui::GetColorU32(Theme.TextFaint), TypeName);
				RightX -= TypeWidth + 12.0f;
			}
		}
		Draw->PushClipRect(ImVec2(TextX, Min.y), ImVec2(RightX, Max.y), true);
		Draw->AddText(ImVec2(TextX, Y), ImGui::GetColorU32(Theme.Text), Text.c_str());
		Draw->PopClipRect();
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
				if (Entry.bIsDirectory) return ICON_FOLDER;
				if (Entry.AssetType == Reflection::FindStruct<Texture2>()) return ICON_IMAGE;
				if (Entry.AssetType == Reflection::FindStruct<Mesh2>()) return ICON_SHAPES;
				if (Entry.AssetType == Reflection::FindStruct<Skeleton>()) return ICON_BONE;
				if (Entry.AssetType == Reflection::FindStruct<AnimClip>()) return ICON_FILM;
				if (Entry.AssetType == Reflection::FindStruct<Material>()) return ICON_PALETTE;
				if (Entry.AssetType == Reflection::FindStruct<HParticleEmitterSettings>()) return ICON_SPARKLES;
				if (Entry.AssetType == Reflection::FindStruct<HLevel>()) return ICON_LAYERS;
				return ICON_FILE;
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

			const auto ImportAsset = [&]()
			{
				char* Path = nullptr;
				const std::string ImportFilter = BuildAssetImportDialogFilter();
				nfdresult_t result = NFD_OpenDialog(ImportFilter.c_str(), nullptr, &Path);
				if (result != NFD_OKAY)
					return;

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
			};

			const ImGuiStyle& Style = ImGui::GetStyle();
			const DebugUI::HTheme& Theme = DebugUI::GetTheme();

			// Breadcrumb of the current folder, then refresh and import
			{
				const float ButtonsWidth = ImGui::GetFrameHeight() * 2.0f + Style.ItemSpacing.x;
				const float CrumbsEndX = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - ButtonsWidth - Style.ItemSpacing.x;
				ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(2.0f, Style.ItemSpacing.y));
				ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5.0f, Style.FramePadding.y));
				ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
				ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Theme.Hover);
				ImGui::PushStyleColor(ImGuiCol_ButtonActive, Theme.Field);

				std::vector<std::string> Parts;
				for (const auto& Part : std::filesystem::path(s_CurrentRelPath))
					if (!Part.empty() && Part.string() != ".")
						Parts.push_back(Part.string());

				int ClickedDepth = -2;
				ImGui::PushStyleColor(ImGuiCol_Text, Parts.empty() ? Theme.Text : Theme.TextDim);
				if (ImGui::Button(ICON_FOLDER " Data"))
					ClickedDepth = -1;
				ImGui::PopStyleColor();
				for (int Depth = 0; Depth < (int)Parts.size(); Depth++)
				{
					ImGui::SameLine();
					ImGui::PushStyleColor(ImGuiCol_Text, Theme.TextFaint);
					ImGui::AlignTextToFramePadding();
					ImGui::TextUnformatted("/");
					ImGui::PopStyleColor();
					ImGui::SameLine();
					ImGui::PushID(Depth);
					ImGui::PushStyleColor(ImGuiCol_Text, Depth + 1 == (int)Parts.size() ? Theme.Text : Theme.TextDim);
					if (ImGui::GetCursorPosX() + ImGui::CalcTextSize(Parts[Depth].c_str()).x < CrumbsEndX && ImGui::Button(Parts[Depth].c_str()))
						ClickedDepth = Depth;
					ImGui::PopStyleColor();
					ImGui::PopID();
				}
				ImGui::PopStyleColor(3);
				ImGui::PopStyleVar(2);

				if (ClickedDepth > -2)
				{
					std::filesystem::path NewPath;
					for (int Depth = 0; Depth <= ClickedDepth; Depth++)
						NewPath /= Parts[Depth];
					s_CurrentRelPath = NewPath.generic_string();
					SearchText.clear();
					RefreshCurrentFolder();
				}

				ImGui::SameLine(CrumbsEndX + Style.ItemSpacing.x);
				if (Editor::IconButton("##RefreshAssets", ICON_REFRESH, "Refresh"))
				{
					RefreshCurrentFolder();
					ScanAllLevels(GCurrentProject->DataPath, s_CurrentEntriesFull);
					EditorState.AssetIndexer.RequestScan();
				}
				ImGui::SameLine();
				if (Editor::IconButton("##ImportAsset", ICON_IMPORT, "Import a texture or level"))
					ImportAsset();
			}

			Editor::SearchField("##asset_search", SearchText, "Search all assets");

			// Type filter chips, wrapping
			{
				const float RightX = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
				ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f, 4.0f));
				for (int Index = 0; Index < (int)EAssetFilter::Count; Index++)
				{
					const EAssetFilter Filter = (EAssetFilter)Index;
					const ImVec4 Colour = GetAssetFilterColour(Filter);
					const float ChipWidth = ImGui::CalcTextSize(GAssetFilterLabels[Index]).x + 18.0f + (Index > 0 ? 11.0f : 0.0f);
					if (Index > 0)
					{
						ImGui::SameLine();
						if (ImGui::GetCursorScreenPos().x + ChipWidth > RightX)
							ImGui::NewLine();
					}
					if (Editor::Chip(GAssetFilterLabels[Index], s_AssetFilter == Filter, Index > 0 ? &Colour : nullptr))
						s_AssetFilter = s_AssetFilter == Filter ? EAssetFilter::All : Filter;
				}
				ImGui::PopStyleVar();
			}

			// Asset index progress, only while it reads files
			{
				const HAssetIndexer::HStatus IndexStatus = EditorState.AssetIndexer.GetStatus();
				if (!IndexStatus.Error.empty())
				{
					ImGui::PushStyleColor(ImGuiCol_Text, Theme.Warning);
					ImGui::TextWrapped("Asset index: %s", IndexStatus.Error.c_str());
					ImGui::PopStyleColor();
				}
				else if (IndexStatus.bScanning && IndexStatus.Total > 0)
					ImGui::TextDisabled("Indexing assets %u / %u", IndexStatus.Done, IndexStatus.Total);
			}

			ImGui::Spacing();
			ImGui::PushStyleColor(ImGuiCol_ChildBg, Theme.Background);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.0f, 4.0f));
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(Style.ItemSpacing.x, 1.0f));
			ImGui::BeginChild("assets_list", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding);
			ImGui::PopStyleVar();
			ImGui::PopStyleColor();

			if (SearchText.empty())
			{
				// Show current folder contents
				for (size_t i = 0; i < s_CurrentEntries.size(); ++i)
				{
					const AssetEntry& E = s_CurrentEntries[i];
					if (!PassesAssetFilter(E))
						continue;
					ImGui::PushID((int)i);

					if (E.bIsDirectory)
					{
						const bool bRevealed = !s_RevealedAssetRelPath.empty() && s_RevealedAssetRelPath == ((std::filesystem::path(s_CurrentRelPath) / E.DisplayName).generic_string());
						DrawAssetRow(E, GetEntryIcon(E), E.DisplayName, bRevealed);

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
							if (Editor::MenuItem(ICON_EXTERNAL, "Open"))
							{
								if (s_CurrentRelPath.empty())
									s_CurrentRelPath = E.DisplayName;
								else
									s_CurrentRelPath = (std::filesystem::path(s_CurrentRelPath) / E.DisplayName).generic_string();
								RefreshCurrentFolder();
							}
							if (Editor::MenuItem(ICON_PLUS, "Place in Level"))
							{
								SpawnLevelInstanceInFrontOfCamera(World, camera, E.FullPath);
							}
							if (Editor::MenuItem(ICON_FOLDER_OPEN, "Reveal in Explorer"))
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
						DrawAssetRow(E, GetEntryIcon(E), E.DisplayName, bRevealed);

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
							if (Editor::MenuItem(ICON_EXTERNAL, "Open"))
							{
								OpenEntryAsset(E);
							}
							if (E.AssetType == Reflection::FindStruct<HLevel>() && Editor::MenuItem(ICON_PLUS, "Place in Level"))
							{
								SpawnEntryAsset(E);
							}
							if (Editor::MenuItem(ICON_SEARCH, "Reveal in Browser"))
							{
								RevealAssetInBrowser(EditorState, RelativePath);
							}
							if (Editor::MenuItem(ICON_FOLDER_OPEN, "Reveal in Explorer"))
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

					if (lowRel.find(lowSearch) == std::string::npos || !PassesAssetFilter(E))
						continue;

					ImGui::PushID((int)i);
					const bool bRevealed = !s_RevealedAssetRelPath.empty() && s_RevealedAssetRelPath == E.DisplayName;
					DrawAssetRow(E, GetEntryIcon(E), E.DisplayName, bRevealed);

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
						if (Editor::MenuItem(ICON_EXTERNAL, "Open"))
						{
							OpenEntryAsset(E);
						}
						if (E.AssetType == Reflection::FindStruct<HLevel>() && Editor::MenuItem(ICON_PLUS, "Place in Level"))
						{
							SpawnEntryAsset(E);
						}
						if (Editor::MenuItem(ICON_SEARCH, "Reveal in Browser"))
						{
							RevealAssetInBrowser(EditorState, E.DisplayName);
						}
						if (Editor::MenuItem(ICON_FOLDER_OPEN, "Reveal in Explorer"))
						{
							RevealInExplorerPlatform(E.FullPath);
						}
						ImGui::EndPopup();
					}

					ImGui::PopID();
				}
			}

			ImGui::EndChild();
			ImGui::PopStyleVar();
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
			case Log::Type_Initialization: return ICON_SETTINGS;
			case Log::Type_Success:        return ICON_CHECK;
			case Log::Type_Message:        return ICON_INFO;
			case Log::Type_Warning:        return ICON_WARNING;
			case Log::Type_Error:          return ICON_ERROR;
			case Log::Type_Fatal:          return ICON_SKULL;
			default:                       return ICON_CIRCLE;
		}
	}

	// Icon colour of an entry
	static ImVec4 GetLogTypeColour(Log::Type Type)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		switch (Type)
		{
			case Log::Type_Initialization: return Theme.TextFaint;
			case Log::Type_Success:        return Theme.Success;
			case Log::Type_Message:        return Theme.TextDim;
			case Log::Type_Warning:        return Theme.Warning;
			case Log::Type_Error:          return Theme.Error;
			case Log::Type_Fatal:          return Theme.Error;
			default:                       return Theme.TextDim;
		}
	}

	// The log's filter chips: errors (and fatal), warnings, and the rest
	enum class ELogFilter { Errors, Warnings, Info, Count };

	static ELogFilter GetLogFilter(Log::Type Type)
	{
		if (Type == Log::Type_Error || Type == Log::Type_Fatal)
			return ELogFilter::Errors;
		if (Type == Log::Type_Warning)
			return ELogFilter::Warnings;
		return ELogFilter::Info;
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

			const DebugUI::HTheme& Theme = DebugUI::GetTheme();
			const ImGuiStyle& Style = ImGui::GetStyle();
			static std::array<bool, (size_t)ELogFilter::Count> EnabledFilters = {};
			static std::string LogSearch;

			std::array<int, (size_t)ELogFilter::Count> Counts = {};
			for (const Log::Msg& Entry : Log::GetData())
				Counts[(size_t)GetLogFilter(Entry.type)]++;

			// Filter chips with counts, search, clear
			{
				const ImVec4 ChipColours[] = { Theme.Error, Theme.Warning, Theme.TextDim };
				const char* const ChipLabels[] = { "Errors", "Warnings", "Info" };
				ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f, Style.ItemSpacing.y));
				for (int Index = 0; Index < (int)ELogFilter::Count; Index++)
				{
					if (Index > 0)
						ImGui::SameLine();
					ImGui::PushID(Index);
					if (Editor::Chip(ChipLabels[Index], EnabledFilters[Index], &ChipColours[Index], Counts[Index]))
						EnabledFilters[Index] = !EnabledFilters[Index];
					ImGui::PopID();
				}
				ImGui::PopStyleVar();
				ImGui::SameLine();
				const float ClearWidth = ImGui::GetFrameHeight();
				const float SearchWidth = ImMin(260.0f, ImGui::GetContentRegionAvail().x - ClearWidth - Style.ItemSpacing.x);
				ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - SearchWidth - ClearWidth - Style.ItemSpacing.x);
				Editor::SearchField("##LogSearch", LogSearch, "Filter log", SearchWidth);
				ImGui::SameLine();
				if (Editor::IconButton("##ClearLog", ICON_TRASH, "Clear the log"))
					Log::GetData().clear();
			}

			bool bAnyFilterEnabled = false;
			for (bool bEnabled : EnabledFilters)
				bAnyFilterEnabled |= bEnabled;

			std::string LowerSearch = LogSearch;
			for (char& C : LowerSearch)
				C = (char)tolower((unsigned char)C);

			ImGui::PushStyleColor(ImGuiCol_ChildBg, Theme.Background);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 4.0f));
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
			ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Mono), 0.0f);
			const bool bLogVisible = ImGui::BeginChild("log_scroll", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_HorizontalScrollbar);
			ImGui::PopStyleVar(2);
			ImGui::PopStyleColor();
			if (bLogVisible)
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
					if (bAnyFilterEnabled && !EnabledFilters[(size_t)GetLogFilter(Entries[i].type)])
						continue;
					if (!LowerSearch.empty())
					{
						std::string Text = Entries[i].text;
						for (char& C : Text)
							C = (char)tolower((unsigned char)C);
						if (Text.find(LowerSearch) == std::string::npos)
							continue;
					}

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
						const bool bSelected = IsSelected(EntryIndex);
						const ELogFilter Filter = GetLogFilter(Entry.type);

						// One line per entry: the first line of its text (the rest in a tooltip)
						const size_t LineEnd = EntryText.find('\n');
						const bool bMultiLine = LineEnd != std::string::npos;
						const char* TextBegin = EntryText.c_str();
						const char* TextEnd = bMultiLine ? TextBegin + LineEnd : TextBegin + EntryText.size();
						const char* Icon = GetLogTypeIcon(Entry.type);
						const float RowHeight = ImGui::GetTextLineHeight() + 6.0f;
						const float IconX = 10.0f;
						const float TextX = IconX + ImGui::CalcTextSize(Icon).x + 8.0f;
						const float TextWidth = ImGui::CalcTextSize(TextBegin, TextEnd).x;
						const float RowWidth = ImMax(ImGui::GetContentRegionAvail().x, TextX + TextWidth + 24.0f);

						ImGui::PushID(EntryIndex);
						const bool bClicked = ImGui::Selectable("##LogRow", bSelected, ImGuiSelectableFlags_None, ImVec2(RowWidth, RowHeight));
						{
							const ImVec2 Min = ImGui::GetItemRectMin();
							const ImVec2 Max = ImGui::GetItemRectMax();
							ImDrawList* Draw = ImGui::GetWindowDrawList();
							if (Filter == ELogFilter::Errors)
							{
								Draw->AddRectFilled(Min, Max, ImGui::GetColorU32(ImVec4(Theme.ErrorBg.x, Theme.ErrorBg.y, Theme.ErrorBg.z, bSelected ? 0.6f : 1.0f)));
								Draw->AddRectFilled(Min, ImVec2(Min.x + 3.0f, Max.y), ImGui::GetColorU32(Theme.Error));
							}
							else if (Filter == ELogFilter::Warnings)
							{
								Draw->AddRectFilled(Min, ImVec2(Min.x + 3.0f, Max.y), ImGui::GetColorU32(ImVec4(Theme.Warning.x, Theme.Warning.y, Theme.Warning.z, 0.8f)));
							}
							const float Y = IM_TRUNC((Min.y + Max.y - ImGui::GetTextLineHeight()) * 0.5f);
							Draw->AddText(ImVec2(Min.x + IconX, Y), ImGui::GetColorU32(GetLogTypeColour(Entry.type)), Icon);
							const ImVec4 TextColour = Filter == ELogFilter::Errors ? Theme.ErrorText
								: Filter == ELogFilter::Warnings ? DebugUI::MixColour(Theme.Warning, Theme.Text, 0.35f)
								: Entry.type == Log::Type_Initialization ? Theme.TextDim : Theme.Text;
							Draw->AddText(ImVec2(Min.x + TextX, Y), ImGui::GetColorU32(TextColour), TextBegin, TextEnd);
							if (bMultiLine)
								Draw->AddText(ImVec2(Min.x + TextX + TextWidth + 6.0f, Y), ImGui::GetColorU32(Theme.TextFaint), "...");
						}
						if (bMultiLine && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
							ImGui::SetTooltip("%s", EntryText.c_str());
						if (bClicked)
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

							ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Regular), 0.0f);
							if (Editor::MenuItem(ICON_COPY, "Copy Selected", "Ctrl+C", false, !SelectedEntries.empty()))
								CopySelectionToClipboard();
							if (Editor::MenuItem(nullptr, "Clear Selection", nullptr, false, !SelectedEntries.empty()))
								SelectedEntries.clear();
							ImGui::PopFont();
							ImGui::EndPopup();
						}

						ImGui::PopID();
					}
				}
				Clipper.End();

				if (ImGui::BeginPopupContextWindow("log_window_context", ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems))
				{
					ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Regular), 0.0f);
					if (Editor::MenuItem(ICON_COPY, "Copy Selected", "Ctrl+C", false, !SelectedEntries.empty()))
						CopySelectionToClipboard();
					if (Editor::MenuItem(nullptr, "Clear Selection", nullptr, false, !SelectedEntries.empty()))
						SelectedEntries.clear();
					ImGui::PopFont();
					ImGui::EndPopup();
				}

				if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !SelectedEntries.empty() && Io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_C, false))
					CopySelectionToClipboard();

				if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 2.0f)
					ImGui::SetScrollHereY(1.0f);
			}
			ImGui::EndChild();
			ImGui::PopFont();
		}
		ImGui::End();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Types

	static const char* GetReflectionFieldIcon(const Reflection::Field& Field)
	{
		switch (Field.Type)
		{
			case Reflection::FieldType::Bool:     return ICON_CHECK;
			case Reflection::FieldType::Int:      return ICON_HASH;
			case Reflection::FieldType::Float:    return ICON_CIRCLE_DOT;
			case Reflection::FieldType::Array:    return ICON_LIST;
			case Reflection::FieldType::String:   return ICON_TYPE;
			case Reflection::FieldType::Enum:     return ICON_CLIPBOARD_LIST;
			case Reflection::FieldType::Struct:   return ICON_BOXES;
			case Reflection::FieldType::AssetRef: return ICON_FOLDER_OPEN;
			case Reflection::FieldType::ThingRef: return ICON_LINK;
			default:                              return ICON_CIRCLE;
		}
	}

	static ImVec4 GetReflectionFieldColor(const Reflection::Field& Field)
	{
		switch (Field.Type)
		{
			case Reflection::FieldType::Bool:     return DebugUI::Srgb(0x78CC87);
			case Reflection::FieldType::Int:      return DebugUI::Srgb(0x7ABAFF);
			case Reflection::FieldType::Float:    return DebugUI::Srgb(0x6BDBF5);
			case Reflection::FieldType::Array:    return DebugUI::Srgb(0xEBBD61);
			case Reflection::FieldType::String:   return DebugUI::Srgb(0xF79466);
			case Reflection::FieldType::Enum:     return DebugUI::Srgb(0xC499F5);
			case Reflection::FieldType::Struct:   return DebugUI::Srgb(0x9CC7FF);
			case Reflection::FieldType::AssetRef: return DebugUI::Srgb(0xF0C459);
			case Reflection::FieldType::ThingRef: return DebugUI::Srgb(0xED82A3);
			default:                              return DebugUI::Srgb(0xBFBFBF);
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
			Editor::TextFaint("No reflected fields.");
			return;
		}

		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, DebugUI::MixColour(Theme.Panel, Theme.Header, 0.6f));
		ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f, 4.0f));
		if (ImGui::BeginTable(Id, 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV))
		{
			ImGui::TableSetupColumn("Field", ImGuiTableColumnFlags_WidthStretch, 0.40f);
			ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthStretch, 0.38f);
			ImGui::TableSetupColumn("Meta", ImGuiTableColumnFlags_WidthStretch, 0.22f);
			ImGui::PushStyleColor(ImGuiCol_Text, Theme.TextFaint);
			ImGui::TableHeadersRow();
			ImGui::PopStyleColor();

			for (const Reflection::Field& Field : Fields)
			{
				const std::string TypeLabel = GetReflectionFieldTypeLabel(Field);

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::TextColored(GetReflectionFieldColor(Field), "%s", GetReflectionFieldIcon(Field));
				ImGui::SameLine(0.0f, 8.0f);
				ImGui::TextUnformatted(Field.Name);

				ImGui::TableSetColumnIndex(1);
				ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Mono), 0.0f);
				ImGui::PushStyleColor(ImGuiCol_Text, Theme.TextDim);
				ImGui::TextUnformatted(TypeLabel.c_str());
				ImGui::PopStyleColor();
				ImGui::PopFont();

				ImGui::TableSetColumnIndex(2);
				if (Field.Meta && Field.Meta[0] != '\0')
				{
					ImGui::PushStyleColor(ImGuiCol_Text, Theme.TextDim);
					ImGui::TextWrapped("%s", Field.Meta);
					ImGui::PopStyleColor();
				}
			}

			ImGui::EndTable();
		}
		ImGui::PopStyleVar();
		ImGui::PopStyleColor();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Types workspace

	enum class ETypesFilter { All, Structs, Enums };

	struct HTypesWorkspaceState
	{
		std::string Filter;
		ETypesFilter Kind = ETypesFilter::All;
		const Reflection::Struct* SelectedStruct = nullptr;
		const Reflection::Enum* SelectedEnum = nullptr;
		bool bRevealSelection = false;
	};

	static HTypesWorkspaceState GTypes;

	static ImVec4 GetStructColour() { return DebugUI::Srgb(0x6CA8FF); }
	static ImVec4 GetEnumColour()   { return DebugUI::Srgb(0xB383F5); }

	static bool TypeNameMatches(const char* Name, const std::string& Filter)
	{
		if (Filter.empty())
			return true;
		const auto Lower = [](std::string Text) { for (char& C : Text) C = (char)tolower((unsigned char)C); return Text; };
		return Lower(Name).find(Lower(Filter)) != std::string::npos;
	}

	static void SelectStruct(const Reflection::Struct* Struct, bool bReveal = false)
	{
		GTypes.SelectedStruct = Struct;
		GTypes.SelectedEnum = nullptr;
		GTypes.bRevealSelection = bReveal;
	}

	static void SelectEnum(const Reflection::Enum* Enum)
	{
		GTypes.SelectedStruct = nullptr;
		GTypes.SelectedEnum = Enum;
	}

	// One row of the type list: tinted icon, then the name; a tree node when it has children.
	static bool DrawTypeRow(const void* Id, const char* Icon, const ImVec4& Colour, const char* Name, bool bSelected, bool bLeaf, const char* Trailing)
	{
		ImGuiTreeNodeFlags Flags = ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick | ImGuiTreeNodeFlags_FramePadding;
		if (bLeaf)
			Flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
		if (bSelected)
			Flags |= ImGuiTreeNodeFlags_Selected;

		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f, 3.0f));
		const bool bOpen = ImGui::TreeNodeEx(Id, Flags, "");
		ImGui::PopStyleVar();

		const ImRect Rect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
		ImDrawList* DrawList = ImGui::GetWindowDrawList();
		const float X = ImGui::GetItemRectMin().x + ImGui::GetTreeNodeToLabelSpacing();
		const float Y = Rect.Min.y + (Rect.GetHeight() - ImGui::GetFontSize()) * 0.5f;
		DrawList->AddText(ImVec2(X, Y), ImGui::GetColorU32(Colour), Icon);
		const float NameX = X + ImGui::GetFontSize() * 1.35f;
		DrawList->AddText(ImVec2(NameX, Y), ImGui::GetColorU32(ImGuiCol_Text), Name);
		if (Trailing)
		{
			const float TrailingWidth = ImGui::CalcTextSize(Trailing).x;
			DrawList->AddText(ImVec2(Rect.Max.x - TrailingWidth - 8.0f, Y), ImGui::GetColorU32(DebugUI::GetTheme().TextFaint), Trailing);
		}
		return bLeaf ? false : bOpen;
	}

	static void DrawStructTreeRow(const Reflection::Struct* Struct)
	{
		if (GTypes.bRevealSelection && GTypes.SelectedStruct)
		{
			for (const Reflection::Struct* Parent = GTypes.SelectedStruct->Parent; Parent; Parent = Parent->Parent)
			{
				if (Parent == Struct)
					ImGui::SetNextItemOpen(true);
			}
		}

		const bool bSelected = GTypes.SelectedStruct == Struct;
		const bool bOpen = DrawTypeRow(Struct, Struct->Parent ? ICON_BOX : ICON_LAYERS, GetStructColour(), Struct->Name, bSelected, Struct->Children.empty(), nullptr);
		if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen())
			SelectStruct(Struct);
		if (bSelected && GTypes.bRevealSelection)
			ImGui::SetScrollHereY(0.3f);

		if (bOpen)
		{
			for (const Reflection::Struct* Child : Struct->Children)
				DrawStructTreeRow(Child);
			ImGui::TreePop();
		}
	}

	static void DrawTypesList()
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		const auto& Enums = Reflection::GetAllEnums();
		const auto& Structs = Reflection::GetAllStructs();

		Editor::SearchField("##TypesSearch", GTypes.Filter, "Search types");

		const ImVec4 StructColour = GetStructColour();
		const ImVec4 EnumColour = GetEnumColour();
		if (Editor::Chip("All", GTypes.Kind == ETypesFilter::All))
			GTypes.Kind = ETypesFilter::All;
		ImGui::SameLine(0.0f, 4.0f);
		if (Editor::Chip("Structs", GTypes.Kind == ETypesFilter::Structs, &StructColour, (int)Structs.size()))
			GTypes.Kind = GTypes.Kind == ETypesFilter::Structs ? ETypesFilter::All : ETypesFilter::Structs;
		ImGui::SameLine(0.0f, 4.0f);
		if (Editor::Chip("Enums", GTypes.Kind == ETypesFilter::Enums, &EnumColour, (int)Enums.size()))
			GTypes.Kind = GTypes.Kind == ETypesFilter::Enums ? ETypesFilter::All : ETypesFilter::Enums;

		ImGui::PushStyleColor(ImGuiCol_ChildBg, Theme.Background);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.0f);
		const bool bVisible = ImGui::BeginChild("TypesList", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding);
		ImGui::PopStyleVar();
		ImGui::PopStyleColor();
		if (bVisible)
		{
			const bool bShowStructs = GTypes.Kind != ETypesFilter::Enums;
			const bool bShowEnums = GTypes.Kind != ETypesFilter::Structs;
			int Shown = 0;

			if (bShowStructs)
			{
				if (GTypes.Kind == ETypesFilter::All)
					Editor::MenuSection("Structs");
				if (GTypes.Filter.empty())
				{
					for (const Reflection::Struct* Struct : Structs)
					{
						if (Struct->Parent == nullptr)
						{
							DrawStructTreeRow(Struct);
							Shown++;
						}
					}
				}
				else
				{
					for (const Reflection::Struct* Struct : Structs)
					{
						if (!TypeNameMatches(Struct->Name, GTypes.Filter))
							continue;
						DrawTypeRow(Struct, Struct->Parent ? ICON_BOX : ICON_LAYERS, StructColour, Struct->Name, GTypes.SelectedStruct == Struct, true, nullptr);
						if (ImGui::IsItemClicked())
							SelectStruct(Struct);
						Shown++;
					}
				}
			}

			if (bShowEnums)
			{
				if (GTypes.Kind == ETypesFilter::All)
				{
					ImGui::Spacing();
					Editor::MenuSection("Enums");
				}
				for (const Reflection::Enum* Enum : Enums)
				{
					if (!TypeNameMatches(Enum->Name, GTypes.Filter))
						continue;
					DrawTypeRow(Enum, ICON_CLIPBOARD_LIST, EnumColour, Enum->Name, GTypes.SelectedEnum == Enum, true, nullptr);
					if (ImGui::IsItemClicked())
						SelectEnum(Enum);
					Shown++;
				}
			}

			if (Shown == 0)
				Editor::EmptyState("No types match", GTypes.Filter.c_str());
			GTypes.bRevealSelection = false;
		}
		ImGui::EndChild();
	}

	// Head of the details pane: tinted icon, bold name, faint kind line.
	static void DrawTypeHeader(const char* Icon, const ImVec4& Colour, const char* Name, const std::string& Subtitle, const char* Guid)
	{
		ImGui::BeginGroup();
		ImGui::PushFont(nullptr, ImGui::GetFontSize() * 1.3f);
		ImGui::TextColored(Colour, "%s", Icon);
		ImGui::PopFont();
		ImGui::SameLine(0.0f, 8.0f);
		ImGui::BeginGroup();
		ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Bold), 0.0f);
		ImGui::TextUnformatted(Name);
		ImGui::PopFont();
		Editor::TextFaint("%s", Subtitle.c_str());
		ImGui::EndGroup();
		ImGui::EndGroup();
		if (Guid && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
			ImGui::SetTooltip("%s", Guid);
	}

	// A struct name that selects the struct when clicked.
	static void StructLink(const Reflection::Struct* Struct)
	{
		ImGui::PushID(Struct);
		ImGui::PushStyleColor(ImGuiCol_Text, GetStructColour());
		const bool bClicked = ImGui::Selectable(Struct->Name, false, ImGuiSelectableFlags_None, ImVec2(ImGui::CalcTextSize(Struct->Name).x, 0.0f));
		ImGui::PopStyleColor();
		if (ImGui::IsItemHovered())
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
		if (bClicked)
			SelectStruct(Struct, true);
		ImGui::PopID();
	}

	static void DrawStructDetails(const Reflection::Struct* Struct)
	{
		char Subtitle[160];
		snprintf(Subtitle, sizeof(Subtitle), "struct  \xC2\xB7  %zu fields  \xC2\xB7  v%d%s", Struct->Fields.size(), Struct->Version, Struct->IsNativeBinary ? "  \xC2\xB7  native binary" : "");
		DrawTypeHeader(Struct->Parent ? ICON_BOX : ICON_LAYERS, GetStructColour(), Struct->Name, Subtitle, Struct->Guid);

		if (Struct->Parent)
		{
			ImGui::Spacing();
			Editor::TextFaint("Inherits");
			for (const Reflection::Struct* Parent = Struct->Parent; Parent; Parent = Parent->Parent)
			{
				ImGui::SameLine(0.0f, 6.0f);
				if (Parent != Struct->Parent)
				{
					Editor::TextFaint(ICON_CHEVRON_RIGHT);
					ImGui::SameLine(0.0f, 6.0f);
				}
				StructLink(Parent);
			}
		}

		Editor::SectionTitle("Fields");
		const std::string DeclaredId = std::string("DeclaredFields##") + Struct->Name;
		if (Struct->LocalFields.empty())
			Editor::TextFaint("No fields declared directly on %s.", Struct->Name);
		else
			DrawReflectionFieldTable(DeclaredId.c_str(), Struct->LocalFields);

		for (const Reflection::Struct* Parent = Struct->Parent; Parent; Parent = Parent->Parent)
		{
			if (Parent->LocalFields.empty())
				continue;
			const std::string Title = std::string("From ") + Parent->Name;
			Editor::SectionTitle(Title.c_str());
			const std::string TableId = std::string("InheritedFields##") + Struct->Name + "::" + Parent->Name;
			DrawReflectionFieldTable(TableId.c_str(), Parent->LocalFields);
		}

		if (!Struct->Children.empty())
		{
			Editor::SectionTitle("Derived types");
			for (size_t Index = 0; Index < Struct->Children.size(); Index++)
			{
				if (Index > 0)
					ImGui::SameLine(0.0f, 12.0f);
				if (Index > 0 && ImGui::GetCursorPosX() + ImGui::CalcTextSize(Struct->Children[Index]->Name).x > ImGui::GetContentRegionMax().x)
					ImGui::NewLine();
				StructLink(Struct->Children[Index]);
			}
		}
	}

	static void DrawEnumDetails(const Reflection::Enum* Enum)
	{
		char Subtitle[96];
		snprintf(Subtitle, sizeof(Subtitle), "enum  \xC2\xB7  %zu values", Enum->Fields.size());
		DrawTypeHeader(ICON_CLIPBOARD_LIST, GetEnumColour(), Enum->Name, Subtitle, Enum->Guid);

		Editor::SectionTitle("Values");
		if (Enum->Fields.empty())
		{
			Editor::TextFaint("No enum values registered.");
			return;
		}

		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, DebugUI::MixColour(Theme.Panel, Theme.Header, 0.6f));
		ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f, 4.0f));
		if (ImGui::BeginTable("EnumValues", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV))
		{
			ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.60f);
			ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.20f);
			ImGui::TableSetupColumn("Index", ImGuiTableColumnFlags_WidthStretch, 0.20f);
			ImGui::PushStyleColor(ImGuiCol_Text, Theme.TextFaint);
			ImGui::TableHeadersRow();
			ImGui::PopStyleColor();

			for (const Reflection::EnumField& Field : Enum->Fields)
			{
				const char* Separator = strrchr(Field.Name, ':');
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::TextUnformatted(Separator ? Separator + 1 : Field.Name);
				ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Mono), 0.0f);
				ImGui::TableSetColumnIndex(1);
				ImGui::Text("%d", Field.Value);
				ImGui::TableSetColumnIndex(2);
				Editor::TextFaint("%d", Field.Index);
				ImGui::PopFont();
			}

			ImGui::EndTable();
		}
		ImGui::PopStyleVar();
		ImGui::PopStyleColor();
	}

	void DrawTypesWorkspace()
	{
		if (ImGui::BeginTable("TypesWorkspaceLayout", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV, ImGui::GetContentRegionAvail()))
		{
			ImGui::TableSetupColumn("TypesListColumn", ImGuiTableColumnFlags_WidthStretch, 0.34f);
			ImGui::TableSetupColumn("TypeDetailsColumn", ImGuiTableColumnFlags_WidthStretch, 0.66f);
			ImGui::TableNextRow();

			ImGui::TableSetColumnIndex(0);
			DrawTypesList();

			ImGui::TableSetColumnIndex(1);
			if (ImGui::BeginChild("TypeDetails", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding))
			{
				if (GTypes.SelectedStruct)
					DrawStructDetails(GTypes.SelectedStruct);
				else if (GTypes.SelectedEnum)
					DrawEnumDetails(GTypes.SelectedEnum);
				else
					Editor::EmptyState("No type selected", "Pick a struct or an enum on the left.");
			}
			ImGui::EndChild();

			ImGui::EndTable();
		}
	}


}

#include "Editor/LevelEditor.h"
#include "Editor/EditorPanels.h"
#include "Editor/EditorViewport.h"
#include "Editor/EditorUndo.h"

#include "Core/CVar.h"
#include "Editor/CommonUI.h"
#include "Scene/Project.h"
#include "Scene/LevelLightingAsset.h"
#include "Scene/LightmapUVs.h"
#include "Scene/ThingsPhysics.h"
#include "Graphics/DebugUI.h"
#include "Graphics/RenderGraph.h"
#include "Graphics/RenderPasses/RenderPasses.h"
#include "Audio/AudioListener.h"

#include <SDL.h>

#include "Lib/imgui/imgui_internal.h"
#include "Lib/ImGuizmo/ImGuizmo.h"
#include "Lib/nativefiledialog/src/include/nfd.h"

#include <algorithm>
#include <cfloat>
#include <filesystem>
#include <memory>

extern ConsoleVariable<int> CVar_LightmapBakeSamplesPerFrame;

namespace Columbus
{

	static int GLevelWorkspace = -1;

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Level editor state

	// Owned by the Level workspace's callbacks; the shell only passes its own HEditorState.
	struct HLevelEditorState
	{
		static constexpr float MinCameraSpeed = 1.0f;
		static constexpr float MaxCameraSpeed = 25.0f;

		Camera  ViewportCamera;
		Vector3 CameraTargetRot;
		float   CameraSpeed = 1.0f;

		bool bPathTracing = false;
		bool bShowDebug = true;
		bool bIsViewportFocused = false;
		ImGuizmo::OPERATION GizmoOperation = ImGuizmo::OPERATION::TRANSLATE;

		// Undo history of the open level document, cleared when another one is opened
		HUndoHistory History;
		HUndoGesture ThingEdit;    // the selected thing, through the gizmo and the Properties window
		HUndoGesture SettingsEdit; // the level's settings, through the Level window

		// Dock layout
		bool   bLevelDockBuilt = false;
		bool   bLevelPropertiesDockSeeded = false;
		ImVec2 LastLevelDockObservedSize = ImVec2(0.0f, 0.0f);
		ImVec2 LastLevelDockBuiltSize = ImVec2(0.0f, 0.0f);
		int    LevelDockStableFrames = 0;

		// World view, rendered into the shell's main graph while the workspace is active
		std::unique_ptr<DeferredRenderContext>    DeferredContext;
		std::unique_ptr<PathTracingRenderContext> PathTracingContext;
		RenderGraphTextureRef FinalTexture = -1;
		Texture2* RenderTexture = nullptr;

		// Kept by stable id: the pointer is refreshed from it, and cleared when the thing is deleted.
		AThing* SelectedThing = nullptr;
		HStableThingId SelectedThingId{};

		void ClearSelectedThing()
		{
			SelectedThing = nullptr;
			SelectedThingId = {};
		}

		void SetSelectedThing(AThing* Thing)
		{
			SelectedThing = Thing;
			SelectedThingId = Thing ? Thing->StableId : HStableThingId{};
		}

		void ValidateSelectedThing(EngineWorld& World)
		{
			if (SelectedThing == nullptr)
			{
				SelectedThingId = {};
				return;
			}

			AThing** ppThing = World.AllThings.IsValid(SelectedThingId) ? World.AllThings.Get(SelectedThingId) : nullptr;
			if (ppThing == nullptr || *ppThing == nullptr)
			{
				ClearSelectedThing();
				return;
			}

			SelectedThing = *ppThing;
		}

		// Moves the camera 5 units back from the thing along its current view direction.
		void FocusOnThing(Camera& camera, const AThing* Thing)
		{
			if (!Thing) return;

			const Vector3 CurrentDir = camera.Direction().Normalized();
			camera.Pos = Thing->Trans.Position - CurrentDir * 5.0f;
			camera.Update();
		}
	};

	// The workspace's state, for entry points without a workspace callback (asset browser placement).
	static HLevelEditorState* GLevelState = nullptr;

	int GetLevelWorkspace()
	{
		return GLevelWorkspace;
	}

	static std::string ToLowerExtension(const std::filesystem::path& Path)
	{
		std::string Extension = Path.extension().string();
		std::transform(Extension.begin(), Extension.end(), Extension.begin(), [](unsigned char C) { return (char)tolower(C); });
		return Extension;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Undo

	// Every change to the level document is a step of Level.History: discrete actions record the
	// things they create or delete, and the gestures turn gizmo and Properties/Level window edits into
	// steps once the interaction ends. Prefab children (transient things) are not saved and not undone.

	static std::optional<std::string> CaptureLevelState(EngineWorld& World, u64 Key)
	{
		if (Key == LevelSettingsUndoKey)
			return CaptureLevelSettingsState(*EnsureCurrentLevelDocument());
		return CaptureThingState(World, Key);
	}

	static HUndoGesture::CaptureFn MakeLevelCapture(EngineWorld& World)
	{
		return [&World](u64 Key) { return CaptureLevelState(World, Key); };
	}

	static bool IsLevelInteractionActive()
	{
		return ImGui::IsAnyItemActive() || ImGuizmo::IsUsing();
	}

	// Pending edits become steps first, so that a following step cannot absorb them.
	static void FlushLevelEdits(HLevelEditorState& Level, EngineWorld& World)
	{
		const HUndoGesture::CaptureFn Capture = MakeLevelCapture(World);
		HUndoTransaction Step;
		if (Level.ThingEdit.Flush(Capture, Step))
			Level.History.Push(std::move(Step));
		if (Level.SettingsEdit.Flush(Capture, Step))
			Level.History.Push(std::move(Step));
	}

	// Before the level windows: the states their edits will undo to.
	static void BeginLevelEdits(HLevelEditorState& Level, EngineWorld& World)
	{
		Level.ValidateSelectedThing(World);
		const bool bEditableThing = Level.SelectedThing != nullptr && !Level.SelectedThing->bTransientThing;
		const HUndoGesture::CaptureFn Capture = MakeLevelCapture(World);
		Level.ThingEdit.Begin(bEditableThing ? std::optional<u64>(Level.SelectedThing->Guid) : std::nullopt, Capture);
		Level.SettingsEdit.Begin(GCurrentLevelPath.empty() ? std::nullopt : std::optional<u64>(LevelSettingsUndoKey), Capture);
	}

	static void EndLevelEdits(HLevelEditorState& Level, EngineWorld& World)
	{
		const bool bInteracting = IsLevelInteractionActive();
		const HUndoGesture::CaptureFn Capture = MakeLevelCapture(World);
		HUndoTransaction Step;
		if (Level.ThingEdit.End(bInteracting, Capture, Step))
			Level.History.Push(std::move(Step));
		if (Level.SettingsEdit.End(bInteracting, Capture, Step))
			Level.History.Push(std::move(Step));
	}

	static void ResetLevelHistory(HLevelEditorState& Level)
	{
		Level.History.Clear();
		Level.ThingEdit.Reset();
		Level.SettingsEdit.Reset();
	}

	// One step for a new thing; call once it is placed and named.
	static void RecordThingCreated(HLevelEditorState& Level, EngineWorld& World, AThing* Thing, const char* Verb)
	{
		if (Thing == nullptr)
			return;

		FlushLevelEdits(Level, World);
		Level.History.Push({ std::string(Verb) + " " + Thing->Name, { { (u64)Thing->Guid, std::nullopt, CaptureThingState(World, Thing->Guid) } } });
	}

	static bool CanDeleteThing(const AThing* Thing)
	{
		return Thing != nullptr && !Thing->bTransientThing;
	}

	static void DeleteSelectedThing(HLevelEditorState& Level, EngineWorld& World)
	{
		AThing* Thing = Level.SelectedThing;
		if (!CanDeleteThing(Thing))
			return;

		FlushLevelEdits(Level, World);
		const u64 Guid = Thing->Guid;
		HUndoTransaction Step{ "Delete " + Thing->Name, { { Guid, CaptureThingState(World, Guid), std::nullopt } } };

		World.DeleteThing(Level.SelectedThingId);
		World.RefreshThingReferences();
		Level.ClearSelectedThing();
		Level.History.Push(std::move(Step));
	}

	static void UndoLevelStep(HLevelEditorState& Level, EngineWorld& World, bool bUndo)
	{
		FlushLevelEdits(Level, World);
		const HUndoTransaction* Step = bUndo ? Level.History.Undo() : Level.History.Redo();
		if (Step == nullptr)
			return;

		ApplyLevelUndoStep(World, *EnsureCurrentLevelDocument(), *Step, bUndo);
		Level.ThingEdit.Reset();
		Level.SettingsEdit.Reset();

		// Select what the step changed while it exists; otherwise keep a selection that survived.
		for (const HUndoChange& Change : Step->Changes)
		{
			AThing* Thing = Change.Key != LevelSettingsUndoKey ? World.FindThingByGuid(Change.Key) : nullptr;
			if (Thing != nullptr)
			{
				Level.SetSelectedThing(Thing);
				return;
			}
		}
		Level.ValidateSelectedThing(World);
	}

	static const char* GetGizmoStepVerb(ImGuizmo::OPERATION Operation)
	{
		switch (Operation)
		{
		case ImGuizmo::OPERATION::ROTATE: return "Rotate";
		case ImGuizmo::OPERATION::SCALE:  return "Scale";
		case ImGuizmo::OPERATION::BOUNDS: return "Resize";
		default:                          return "Move";
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Dock layout

		static void GatherLeafColumnMetrics(ImGuiDockNode* Node, float& LeftMostX, float& LeftWidth, float& RightMostX, float& RightWidth)
		{
			if (!Node)
				return;

			if (!Node->IsSplitNode())
			{
				if (Node->Size.x <= 1.0f || Node->Size.y <= 1.0f)
					return;

				if (Node->Pos.x < LeftMostX - 1.0f)
				{
					LeftMostX = Node->Pos.x;
					LeftWidth = Node->Size.x;
				}
				else if (fabsf(Node->Pos.x - LeftMostX) <= 1.0f)
				{
					LeftWidth = std::max(LeftWidth, Node->Size.x);
				}

				if (Node->Pos.x > RightMostX + 1.0f)
				{
					RightMostX = Node->Pos.x;
					RightWidth = Node->Size.x;
				}
				else if (fabsf(Node->Pos.x - RightMostX) <= 1.0f)
				{
					RightWidth = std::max(RightWidth, Node->Size.x);
				}

				return;
			}

			GatherLeafColumnMetrics(Node->ChildNodes[0], LeftMostX, LeftWidth, RightMostX, RightWidth);
			GatherLeafColumnMetrics(Node->ChildNodes[1], LeftMostX, LeftWidth, RightMostX, RightWidth);
		}

		static bool ShouldRebuildLevelDockLayout(ImGuiDockNode* RootNode, const ImVec2& DockspaceSize)
		{
			if (!RootNode || !RootNode->IsSplitNode() || !RootNode->CentralNode)
				return true;

			const float TotalWidth = DockspaceSize.x > 1.0f ? DockspaceSize.x : RootNode->Size.x;
			if (TotalWidth <= 1.0f)
				return false;

			float LeftMostX = FLT_MAX;
			float RightMostX = -FLT_MAX;
			float LeftWidth = 0.0f;
			float RightWidth = 0.0f;
			GatherLeafColumnMetrics(RootNode, LeftMostX, LeftWidth, RightMostX, RightWidth);

			const float CentralRatio = RootNode->CentralNode->Size.x / TotalWidth;
			const float LeftRatio = LeftWidth / TotalWidth;
			const float RightRatio = RightWidth / TotalWidth;
			const float DesiredLeftRatio = 0.184f;
			const float DesiredRightRatio = 0.20f;
			const float SideTolerance = 0.05f;

			return CentralRatio > 0.72f
				|| LeftRatio < 0.12f
				|| RightRatio < 0.12f
				|| fabsf(LeftRatio - DesiredLeftRatio) > SideTolerance
				|| fabsf(RightRatio - DesiredRightRatio) > SideTolerance;
		}

		static void BuildLevelDockLayout(HLevelEditorState& Level, ImGuiID DockspaceId, const ImVec2& DockspaceSize)
		{
			ImGuiDockNode* RootNode = ImGui::DockContextFindNodeByID(ImGui::GetCurrentContext(), DockspaceId);
			if (!RootNode)
				return;

			ImGuiViewport* MainViewport = ImGui::GetMainViewport();
			const float MinStableWidth = MainViewport ? MainViewport->Size.x * 0.45f : 900.0f;
			const float MinStableHeight = MainViewport ? MainViewport->Size.y * 0.35f : 500.0f;
			const float BuildSizeEpsilon = 2.0f;
			const float RebuildSizeThreshold = 96.0f;

			if (DockspaceSize.x < MinStableWidth || DockspaceSize.y < MinStableHeight)
				return;

			if (fabsf(DockspaceSize.x - Level.LastLevelDockObservedSize.x) <= BuildSizeEpsilon
				&& fabsf(DockspaceSize.y - Level.LastLevelDockObservedSize.y) <= BuildSizeEpsilon)
			{
				Level.LevelDockStableFrames++;
			}
			else
			{
				Level.LastLevelDockObservedSize = DockspaceSize;
				Level.LevelDockStableFrames = 1;
			}

			if (Level.LevelDockStableFrames < 2)
				return;

			const bool bSizeChangedSinceBuild = Level.bLevelDockBuilt
				&& (fabsf(DockspaceSize.x - Level.LastLevelDockBuiltSize.x) > RebuildSizeThreshold
					|| fabsf(DockspaceSize.y - Level.LastLevelDockBuiltSize.y) > RebuildSizeThreshold);

			if (Level.bLevelDockBuilt && !bSizeChangedSinceBuild)
				return;

			if (!bSizeChangedSinceBuild && !ShouldRebuildLevelDockLayout(RootNode, DockspaceSize))
			{
				Level.bLevelDockBuilt = true;
				Level.LastLevelDockBuiltSize = DockspaceSize;
				return;
			}

			ImGui::DockBuilderRemoveNode(DockspaceId);
			ImGui::DockBuilderAddNode(DockspaceId, ImGuiDockNodeFlags_DockSpace);
			ImGui::DockBuilderSetNodeSize(DockspaceId, DockspaceSize);

			ImGuiID RootId = DockspaceId;
			ImGuiID RightId = ImGui::DockBuilderSplitNode(RootId, ImGuiDir_Right, 0.20f, nullptr, &RootId);
			ImGuiID LeftId = ImGui::DockBuilderSplitNode(RootId, ImGuiDir_Left, 0.23f, nullptr, &RootId);
			ImGuiID LeftBottomId = ImGui::DockBuilderSplitNode(LeftId, ImGuiDir_Down, 0.48f, nullptr, &LeftId);
			ImGuiID RightBottomId = ImGui::DockBuilderSplitNode(RightId, ImGuiDir_Down, 0.42f, nullptr, &RightId);

			ImGui::DockBuilderDockWindow(EditorUI::ThingsWindow, LeftId);
			ImGui::DockBuilderDockWindow(EditorUI::PropertiesWindow, LeftBottomId);
			ImGui::DockBuilderDockWindow(EditorUI::LevelPropertiesWindow, LeftBottomId);
			ImGui::DockBuilderDockWindow(EditorUI::ViewportWindow, RootId);
			ImGui::DockBuilderDockWindow(EditorUI::AssetsWindow, RightId);
			ImGui::DockBuilderDockWindow(EditorUI::LogWindow, RightBottomId);

			ImGui::DockBuilderFinish(DockspaceId);
			Level.bLevelDockBuilt = true;
			Level.LastLevelDockBuiltSize = DockspaceSize;
		}

		static void SeedLevelPropertiesDock(HLevelEditorState& Level)
		{
			if (Level.bLevelPropertiesDockSeeded)
				return;

			ImGuiWindow* PropertiesWindowPtr = ImGui::FindWindowByName(EditorUI::PropertiesWindow);
			if (PropertiesWindowPtr == nullptr || PropertiesWindowPtr->DockId == 0)
				return;

			ImGuiWindow* LevelWindowPtr = ImGui::FindWindowByName(EditorUI::LevelPropertiesWindow);
			if (LevelWindowPtr != nullptr && LevelWindowPtr->DockId == PropertiesWindowPtr->DockId)
			{
				Level.bLevelPropertiesDockSeeded = true;
				return;
			}

			ImGui::DockBuilderDockWindow(EditorUI::LevelPropertiesWindow, PropertiesWindowPtr->DockId);
		}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Level documents

	// Replaces the world with the level and makes it the document; its history starts empty.
	static bool OpenLevelForEdit(HLevelEditorState& State, EngineWorld& World, const std::filesystem::path& AbsolutePath)
	{
		if (ToLowerExtension(AbsolutePath) != ".clvl")
		{
			Log::Error("Only .clvl files can be opened as levels: %s", AbsolutePath.string().c_str());
			return false;
		}

		State.ClearSelectedThing();
		ResetLevelHistory(State);
		World.ClearWorld();
		CloseCurrentLevelDocument();
		HLevel* Level = World.LoadLevelCLVL(AbsolutePath.string().c_str());

		if (Level == nullptr)
			return false;

		SetCurrentLevelDocument(Level, AbsolutePath.string());
		World.AddLevel(Level);
		if (Level->InstanceTemplate != nullptr)
		{
			Level->InstanceTemplate->World = &World;
			World.ResolveThingThingReferences(Level->InstanceTemplate);
		}
		return true;
	}

	static void OpenLevelWithDialog(HLevelEditorState& State, EngineWorld& World)
	{
		char* Path = nullptr;
		if (NFD_OpenDialog("clvl", nullptr, &Path) != NFD_OKAY)
			return;

		OpenLevelForEdit(State, World, Path);
		free(Path);
	}

	static void NewLevel(HLevelEditorState& State, EngineWorld& World)
	{
		State.ClearSelectedThing();
		ResetLevelHistory(State);
		World.ClearWorld();
		CloseCurrentLevelDocument();
	}

	// Asks for a path the first time. The saved point of the history is what counts as unmodified.
	static void SaveLevel(HLevelEditorState& State, EngineWorld& World)
	{
		FlushLevelEdits(State, World);

		if (GCurrentLevelPath.empty())
		{
			std::filesystem::path LevelsDefaultPath = std::filesystem::path(GCurrentProject->BasePath + "/Data/Levels/");

			char* Path = nullptr;
			if (NFD_SaveDialog("clvl", LevelsDefaultPath.make_preferred().string().c_str(), &Path) != NFD_OKAY)
				return;

			std::string PathStr = Path;
			free(Path);
			if (!PathStr.ends_with(".clvl"))
				PathStr += ".clvl";
			GCurrentLevelPath = PathStr;
		}

		HLevel* LevelDocument = EnsureCurrentLevelDocument();
		World.SaveWorldLevel(GCurrentLevelPath.c_str(), LevelDocument->LightingData, LevelDocument);
		State.History.MarkSaved();
	}

	void SpawnLevelInstanceInFrontOfCamera(EngineWorld& World, Camera& Cam, const std::string& AbsolutePath)
	{
		// If path is a directory, try to find a .clvl inside.
		std::filesystem::path p = AbsolutePath;
		std::string chosen;

		if (std::filesystem::is_directory(p))
		{
			for (auto& e : std::filesystem::directory_iterator(p))
			{
				if (!e.is_regular_file()) continue;
				auto ext = e.path().extension().string();
				std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
				if (ext == ".clvl")
				{
					chosen = e.path().string();
					break;
				}
			}
		}
		else
		{
			chosen = AbsolutePath;
		}

		if (chosen.empty())
			return;

		const std::string Extension = ToLowerExtension(chosen);
		if (Extension != ".clvl")
		{
			Log::Error("Only .clvl files can be spawned as level instances: %s", chosen.c_str());
			return;
		}

		// Make path relative to baked folder if possible
		std::string RelPath = AssetSystem::Get().MakePathRelativeToBakedFolder(chosen.c_str());

		ALevelThing* LevelInstance = World.AddLevelInstance(AssetRef<HLevel>(RelPath));
		if (LevelInstance == nullptr)
			return;

		// Position in front of camera
		LevelInstance->Trans.Position = Cam.Pos + Cam.Direction() * 5.0f;
		LevelInstance->Trans.Update();
		LevelInstance->OnUpdateRenderState();

		if (GLevelState != nullptr)
			RecordThingCreated(*GLevelState, World, LevelInstance, "Place");
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Things, viewport and level properties

	static void CreateThingInFrontOfCamera(EngineWorld& World, HLevelEditorState& Level, const Reflection::Struct* Type)
	{
		AThing* NewThing = (AThing*)Type->Constructor();
		NewThing->World = &World;

		const Camera& Cam = World.MainView.CameraCur;
		NewThing->Trans.Position = Cam.Pos + Cam.Direction() * 5.0f;

		NewThing->OnLoad();
		World.AddThing(NewThing);
		Level.SetSelectedThing(NewThing);
		RecordThingCreated(Level, World, NewThing, "Create");
	}

	static void DrawCreateThingPopup(EngineWorld& World, HLevelEditorState& Level)
	{
		if (ImGui::BeginPopup("CreateThingPopup"))
		{
			// Helper to recursively draw menu items for a type and its children
			struct MenuDrawer
			{
				static void DrawTypeMenuItem(EngineWorld& World, HLevelEditorState& Level, const Reflection::Struct* Type)
				{
					// Skip abstract base AThing
					if (Type == Reflection::FindStruct<AThing>())
					{
						for (const auto* Child : Type->Children)
						{
							DrawTypeMenuItem(World, Level, Child);
						}
						return;
					}

					// If type has children, create a submenu
					if (!Type->Children.empty())
					{
						// Make the type itself clickable
						if (ImGui::MenuItem(Type->Name))
							CreateThingInFrontOfCamera(World, Level, Type);

						// Add submenu for children
						ImGui::Indent();
						for (const auto* Child : Type->Children)
						{
							DrawTypeMenuItem(World, Level, Child);
						}
						ImGui::Unindent();
					}
					else // Otherwise create a clickable item
					{
						if (ImGui::MenuItem(Type->Name))
							CreateThingInFrontOfCamera(World, Level, Type);
					}
				}
			};

			// Start with AThing base class to show full hierarchy
			const auto* ThingBase = Reflection::FindStruct<AThing>();
			MenuDrawer::DrawTypeMenuItem(World, Level, ThingBase);

			ImGui::EndPopup();
		}
	}

	static void DuplicateThingChild(EngineWorld& World, HLevelEditorState& Level, AThing* ThingToDuplicate)
	{
		// Ensure parent is an ALevelThing
		ALevelThing* LevelThing = Reflection::Cast<ALevelThing>(ThingToDuplicate);
		if (!LevelThing)
		{
			return; // Parent must be an ALevelThing
		}

		// Helper: produce next available numbered duplicate name.
		auto MakeNumberedDuplicateName = [&](const std::string& SrcName) -> std::string
		{
			// Derive base name by stripping a trailing " (Copy)" or " (N)" where N is digits.
			std::string Base = SrcName;
			if (Base.size() >= 7 && Base.substr(Base.size() - 7) == " (Copy)")
			{
				Base.erase(Base.size() - 7);
			}
			else
			{
				size_t pos = Base.rfind(" (");
				if (pos != std::string::npos && Base.back() == ')')
				{
					bool allDigits = true;
					for (size_t i = pos + 2; i + 1 < Base.size(); ++i) // between '(' and ')'
					{
						char c = Base[i];
						if (c < '0' || c > '9') { allDigits = false; break; }
					}
					if (allDigits)
						Base.erase(pos);
				}
			}

			// Find max index used by Base, and whether Base exists as-is.
			int maxIndex = 0;
			bool baseExists = false;
			for (AThing* T : World.AllThings)
			{
				const std::string& name = T->Name;
				if (name == Base)
				{
					baseExists = true;
					continue;
				}
				// match "Base (N)"
				if (name.size() > Base.size() + 3 && name.compare(0, Base.size(), Base) == 0 && name[Base.size()] == ' ' && name[Base.size() + 1] == '(' && name.back() == ')')
				{
					size_t start = Base.size() + 2;
					size_t end = name.size() - 1;
					bool allDigits = start < end;
					for (size_t i = start; i < end; ++i)
					{
						char c = name[i];
						if (c < '0' || c > '9') { allDigits = false; break; }
					}
					if (allDigits)
					{
						int val = std::stoi(name.substr(start, end - start));
						if (val > maxIndex) maxIndex = val;
					}
				}
			}

			int nextIndex = maxIndex + 1;
			// If base does not exist and no numbered duplicates found, still start with 1.
			// Format: "Base (N)"
			std::string Candidate = Base + " (" + std::to_string(nextIndex) + ")";
			// Ensure uniqueness (in case of races / odd names)
			bool collision = true;
			while (collision)
			{
				collision = false;
				for (AThing* T : World.AllThings)
				{
					if (T->Name == Candidate)
					{
						collision = true;
						++nextIndex;
						Candidate = Base + " (" + std::to_string(nextIndex) + ")";
						break;
					}
				}
			}
			return Candidate;
		};

		ALevelThing* DuplicatedThing = World.AddLevelInstance(LevelThing->LevelAsset);
		if (DuplicatedThing == nullptr)
		{
			return;
		}

		DuplicatedThing->Name = MakeNumberedDuplicateName(ThingToDuplicate->Name);
		DuplicatedThing->SetWorldTransform(LevelThing->GetWorldTransform());

		// Select the duplicated thing
		Level.SetSelectedThing(DuplicatedThing);
		RecordThingCreated(Level, World, DuplicatedThing, "Duplicate");
	}

	static bool CanDuplicateThing(AThing* Thing)
	{
		return Thing != nullptr && !Thing->bTransientThing && Reflection::Cast<ALevelThing>(Thing) != nullptr;
	}

	static float LerpAngle(float a, float b, float t)
	{
		float delta = fmodf(b - a + 540.0f, 360.0f) - 180.0f;
		return a + delta * t;
	}

	// Starts a lighting bake into the current level's .clight (applied without saving when no level
	// document is open). The main loop adds its passes to every frame's graph, so the viewport
	// shows it progressing; see LightingBakeSystem.
	static void RequestLightingBake(EngineWorld& World, ELightingBakeContent Content)
	{
		HLightingBakeRequest Request;
		Request.Content = Content;

		if (!GCurrentLevelPath.empty())
		{
			HLevel* LevelDocument = EnsureCurrentLevelDocument();
			LevelDocument->LightingData = EnsureLevelLightingDataAsset(AssetSystem::Get(), GCurrentLevelPath.c_str(), LevelDocument->LightingData);
			Request.LightingData = LevelDocument->LightingData;
			Request.Lightmaps = LevelDocument->Lightmaps;
		}

		std::string Error;
		if (!World.LightingBake.Start(World, Request, &Error))
			Log::Error("Lighting bake failed to start: %s", Error.c_str());
	}

	// Progress, samples per frame and cancel of the bake in progress.
	static void DrawLightingBakeProgress(EngineWorld& World, float Width)
	{
		LightingBakeSystem& Bake = World.LightingBake;
		char Overlay[192];
		snprintf(Overlay, sizeof(Overlay), "%s, %.0f s", Bake.GetStatus().c_str(), Bake.GetElapsedSeconds());
		ImGui::ProgressBar(Bake.GetProgress(), ImVec2(Width, 0.0f), Overlay);
		ImGui::SameLine();
		if (ImGui::Button(ICON_FA_TIMES " Cancel Bake"))
			Bake.Cancel(World);
	}

	static void DrawGameViewportWindow(HEditorState& Editor, HLevelEditorState& Level, EngineWorld& World, Camera& camera, bool& OutWindowHover, bool& OutViewportFocus, Vector2& OutRelativeMousePosition)
	{
		Level.ValidateSelectedThing(World);

		iVector2& InOutViewSize = World.MainView.OutputSize;
		auto FinalTexture = Level.RenderTexture;

		OutWindowHover = false;
		OutViewportFocus = false;
		OutRelativeMousePosition = {};
		bool bBlockViewportSelectionByGizmo = false;

		if (ImGui::Begin(EditorUI::ViewportWindow))
		{
			if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
				Editor.ActiveWorkspace = GLevelWorkspace;

			// Helper macro for spacing
			#define ICON_RADIO(icon, mode) \
				if (ImGui::Button(icon, Level.GizmoOperation == mode)) Level.GizmoOperation = mode; \
				ImGui::SameLine()

			const float ToolbarTop = ImGui::GetCursorPosY();
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 7.0f));
			const float ToolbarHeight = ImGui::GetFrameHeight();
			if (World.LightingBake.IsActive())
			{
				DrawLightingBakeProgress(World, 360.0f);
			}
			else
			{
				if (ImGui::Button("Bake Lighting"))
					RequestLightingBake(World, ELightingBakeContent::All);
				ImGui::SameLine(0.0f, 0.0f);
				if (ImGui::ArrowButton("##BakeLightingMenu", ImGuiDir_Down))
					ImGui::OpenPopup("BakeLightingMenu");
				if (ImGui::BeginPopup("BakeLightingMenu"))
				{
					if (ImGui::MenuItem("All"))                  RequestLightingBake(World, ELightingBakeContent::All);
					if (ImGui::MenuItem("Lightmaps"))            RequestLightingBake(World, ELightingBakeContent::Lightmaps);
					if (ImGui::MenuItem("Irradiance Volumes"))   RequestLightingBake(World, ELightingBakeContent::IrradianceVolumes);
					if (ImGui::MenuItem("Reflection Captures"))  RequestLightingBake(World, ELightingBakeContent::ReflectionCaptures);
					ImGui::EndPopup();
				}
			}
			ImGui::SameLine();
			ICON_RADIO(ICON_FA_ARROWS_ALT, ImGuizmo::OPERATION::TRANSLATE);
			ICON_RADIO(ICON_FA_SYNC, ImGuizmo::OPERATION::ROTATE);
			ICON_RADIO(ICON_FA_EXPAND, ImGuizmo::OPERATION::SCALE);
			ICON_RADIO(ICON_FA_CUBE, ImGuizmo::OPERATION::BOUNDS);
			#undef ICON_RADIO

			if (ImGui::Button(ICON_FA_SAVE " Save"))
				SaveLevel(Level, World);

			ImGui::SameLine();
			if (ImGui::Button(ICON_FA_PLUS " Create Thing"))
			{
				ImGui::OpenPopup("CreateThingPopup");
			}
			DrawCreateThingPopup(World, Level);

			ImGui::SameLine();
			if (ImGui::Button(ICON_FA_FOLDER_OPEN " Load SubLevel"))
			{
				char* Path = nullptr;
				std::filesystem::path LevelsDefaultPath = std::filesystem::path(GCurrentProject->BasePath + "/Data/Levels/");

				nfdresult_t result = NFD_OpenDialog("clvl", LevelsDefaultPath.make_preferred().string().c_str(), &Path);
				if (result == NFD_OKAY)
				{
					std::string PathStr = AssetSystem::Get().MakePathRelativeToBakedFolder(Path);
					free(Path);

					RecordThingCreated(Level, World, World.AddLevelInstance(AssetRef<HLevel>(PathStr)), "Place");
				}
			}

			ImGui::SameLine();
			ImGui::Checkbox("Path Trace", &Level.bPathTracing);

			ImGui::SameLine();
			ImGui::Checkbox("Show Debug", &Level.bShowDebug);

			ImGui::SameLine();
			DrawRenderSettingsPopupButton("MainViewportRenderSettings", World.MainView);

			ImGui::SameLine();
			ImGui::SetNextItemWidth(120);
			ImGui::SliderFloat("Speed", &Level.CameraSpeed, Level.MinCameraSpeed, Level.MaxCameraSpeed, "%.1f");
			ImGui::PopStyleVar();

			// Match the space below the controls to the window padding above them.
			ImGui::SetCursorPosY(ToolbarTop + ToolbarHeight + ImGui::GetStyle().WindowPadding.y);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
			if (ImGui::BeginChild("ViewportSurface", ImVec2(0.0f, 0.0f), true, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
			{
				OutWindowHover = ImGui::IsWindowHovered();
				OutViewportFocus = ImGui::IsWindowFocused();

				ImVec2 ViewportPos = ImGui::GetCursorScreenPos();
				ImVec2 ViewportSize = ImGui::GetContentRegionAvail();
				ImVec2 MousePos = ImGui::GetMousePos();

				OutRelativeMousePosition = iVector2((int)(MousePos.x - ViewportPos.x), (int)(MousePos.y - ViewportPos.y));

				bool InvalidateViewport = InOutViewSize.X != (int)ViewportSize.x || InOutViewSize.Y != (int)ViewportSize.y;
				InOutViewSize = iVector2((int)ViewportSize.x, (int)ViewportSize.y);

				if (ViewportSize.x <= 0 || ViewportSize.y <= 0)
				{
					InOutViewSize = iVector2(800, 600);
					ViewportSize = ImVec2((float)InOutViewSize.X, (float)InOutViewSize.Y);
				}

				DebugUI::TextureWidget(FinalTexture, InOutViewSize, InvalidateViewport);

				// to column-major for ImGuizmo
				Matrix ViewMatrix = camera.GetViewMatrix();
				Matrix ProjectionMatrix = camera.GetProjectionMatrix();

				ViewMatrix.Transpose();
				ProjectionMatrix.Transpose();

				ImGuizmo::SetRect(ViewportPos.x, ViewportPos.y, ViewportSize.x, ViewportSize.y);
				ImGuizmo::SetDrawlist();

				if (Level.SelectedThing)
				{
					const Transform CurrentWorldTransform = Level.SelectedThing->GetWorldTransform();

					Vector3 Bounds[2]{
						-Vector3(0.5f),
						+Vector3(0.5f),
					};
					float* BoundsPtr = nullptr;

					if (Reflection::HasParentType<AVolume>(Level.SelectedThing->GetTypeVirtual()) || Level.GizmoOperation == ImGuizmo::OPERATION::BOUNDS)
					{
						// If it's a volume, we enable the volume bounds editor
						BoundsPtr = (float*)&Bounds;
					}

					Matrix Mat = CurrentWorldTransform.GetMatrix().GetTransposed();
					bool Changed = ImGuizmo::Manipulate(&ViewMatrix.M[0][0], &ProjectionMatrix.M[0][0], Level.GizmoOperation, ImGuizmo::MODE::LOCAL, &Mat.M[0][0],
						nullptr, nullptr, BoundsPtr, nullptr);

					const bool bUsingGizmo = ImGuizmo::IsUsing();
					bBlockViewportSelectionByGizmo |= ImGuizmo::IsOver() || bUsingGizmo;

					Changed |= bUsingGizmo;

					if (Changed)
					{
						Mat.Transpose();
						Transform UpdatedWorldTransform;
						UpdatedWorldTransform.SetFromMatrix(Mat);
						Level.SelectedThing->SetWorldTransform(UpdatedWorldTransform);
						Level.SelectedThing->OnUiPropertyChange();
						Level.ThingEdit.MarkChanged(std::string(GetGizmoStepVerb(Level.GizmoOperation)) + " " + Level.SelectedThing->Name);
					}
				}
			}
			ImGui::EndChild();
			ImGui::PopStyleVar();
		}
		ImGui::End();

		ShowDebugConsole(false);

		// Handle input
		if (OutViewportFocus)
		{
			auto keyboard = SDL_GetKeyboardState(NULL);

			if (SDL_GetMouseState(NULL, NULL) & SDL_BUTTON(SDL_BUTTON_RIGHT))
			{
				if (keyboard[SDL_SCANCODE_W]) camera.Pos += camera.Direction() * Editor.DeltaTime * Level.CameraSpeed;
				if (keyboard[SDL_SCANCODE_S]) camera.Pos -= camera.Direction() * Editor.DeltaTime * Level.CameraSpeed;
				if (keyboard[SDL_SCANCODE_D]) camera.Pos += camera.Right() * Editor.DeltaTime * Level.CameraSpeed;
				if (keyboard[SDL_SCANCODE_A]) camera.Pos -= camera.Right() * Editor.DeltaTime * Level.CameraSpeed;
				if (keyboard[SDL_SCANCODE_E]) camera.Pos += camera.Up() * Editor.DeltaTime * Level.CameraSpeed;
				if (keyboard[SDL_SCANCODE_Q]) camera.Pos -= camera.Up() * Editor.DeltaTime * Level.CameraSpeed;

				Level.CameraTargetRot += Vector3(Editor.MouseMotion.Y / 10.0f, -Editor.MouseMotion.X / 10.0f, 0);
				Level.CameraTargetRot.X = fmodf(Level.CameraTargetRot.X, 360.0f);
				Level.CameraTargetRot.Y = fmodf(Level.CameraTargetRot.Y, 360.0f);

				// Use angle lerp for smooth wrapping
				camera.Rot.X = LerpAngle(camera.Rot.X, Level.CameraTargetRot.X, 0.5f);
				camera.Rot.Y = LerpAngle(camera.Rot.Y, Level.CameraTargetRot.Y, 0.5f);
				camera.Rot.Z = LerpAngle(camera.Rot.Z, Level.CameraTargetRot.Z, 0.5f);
			}

			if (Editor.LeftReleased && Editor.LeftMouseDragPixels < 4.0f && !bBlockViewportSelectionByGizmo)
			{
				Vector2 NDC = OutRelativeMousePosition / Vector2(InOutViewSize);
				if (NDC.X > 0 && NDC.X < 1 && NDC.Y > 0 && NDC.Y < 1)
				{
					HWorldIntersectionResult Hit = World.CastCameraRayClosestHit(NDC, 1000.0f, ~0);
					AThing* ThingToSelect = Hit.HitThing;
					while (ThingToSelect && ThingToSelect->bTransientThing)
					{
						ThingToSelect = ThingToSelect->Parent;
					}
					Level.SetSelectedThing(ThingToSelect);
				}
			}
		}
	}

	static const char* GetThingTypeIcon(AThing* Thing)
	{
		if (Reflection::Cast<AVolume>(Thing))         return ICON_FA_CUBE;
		if (Reflection::Cast<AEffectVolume>(Thing))   return ICON_FA_MAGIC;
		if (Reflection::Cast<ALight>(Thing))          return ICON_FA_LIGHTBULB;
		if (Reflection::Cast<ADecal>(Thing))          return ICON_FA_IMAGE;
		if (Reflection::Cast<AMeshInstance>(Thing))   return ICON_FA_CUBES;
		if (Reflection::Cast<AParticleSystem>(Thing)) return ICON_FA_BRAILLE;
		if (Reflection::Cast<ALevelThing>(Thing))     return ICON_FA_LAYER_GROUP;
		return ICON_FA_CIRCLE;
	}

	// return thing that was clicked
	static AThing* DrawThingRecursiveOutliner(EngineWorld& World, HLevelEditorState& Level, AThing* Thing)
	{
		static ImGuiTreeNodeFlags base_flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick | ImGuiTreeNodeFlags_SpanAvailWidth;

		ImGuiTreeNodeFlags node_flags = base_flags;

		if (Thing == Level.SelectedThing)
			node_flags |= ImGuiTreeNodeFlags_Selected;

		AThing* ClickedThing = nullptr;

		const bool bHasChildren = !Thing->Children.empty();
		if (!bHasChildren)
			node_flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;

		const char* typeIcon = GetThingTypeIcon(Thing);
		bool bOpen = false;

		// Mark transient things with a link icon and dimmed color
		if (Thing->bTransientThing)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.7f, 1.0f, 0.7f)); // Muted blue, semi-transparent
			bOpen = ImGui::TreeNodeEx((void*)Thing, node_flags, "%s %s %s", ICON_FA_LINK, typeIcon, Thing->Name.c_str());
			ImGui::PopStyleColor();
		}
		else
		{
			bOpen = ImGui::TreeNodeEx((void*)Thing, node_flags, "%s %s", typeIcon, Thing->Name.c_str());
		}

		if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen())
			ClickedThing = Thing;

		if (bHasChildren && bOpen)
		{
			for (AThing* Child : Thing->Children)
			{
				AThing* Clicked = DrawThingRecursiveOutliner(World, Level, Child);
				if (Clicked)
					ClickedThing = Clicked;
			}
			ImGui::TreePop();
		}

		/*if (test_drag_and_drop && ImGui::BeginDragDropSource())
		{
			ImGui::SetDragDropPayload("_TREENODE", NULL, 0);
			ImGui::Text("This is a drag and drop source");
			ImGui::EndDragDropSource();
		}*/

		return ClickedThing;
	}

	static void DrawThingsOutliner(EngineWorld& World, HEditorState& EditorState, HLevelEditorState& Level)
	{
		if (ImGui::Begin(EditorUI::ThingsWindow))
		{
			if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
				EditorState.ActiveWorkspace = GLevelWorkspace;

			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
			if (ImGui::Button(ICON_FA_PLUS " Create"))
				ImGui::OpenPopup("CreateThingPopup");
			DrawCreateThingPopup(World, Level);
			ImGui::SameLine();
			ImGui::BeginDisabled(!CanDuplicateThing(Level.SelectedThing));
			if (ImGui::Button(ICON_FA_PROJECT_DIAGRAM " Duplicate"))
				DuplicateThingChild(World, Level, Level.SelectedThing);
			ImGui::EndDisabled();
			ImGui::SameLine();
			ImGui::BeginDisabled(!CanDeleteThing(Level.SelectedThing));
			if (ImGui::Button(ICON_FA_TRASH " Delete"))
				DeleteSelectedThing(Level, World);
			ImGui::EndDisabled();
			ImGui::PopStyleVar();

			ImGui::Separator();
			ImGui::BeginChild("things_list", ImVec2(0, 0), false);

			AThing* ClickedThing = nullptr;
			for (int i = 0; i < World.AllThings.Size(); i++)
			{
				AThing* Thing = World.AllThings.Data()[i];

				// start from parents and go down recursively
				if (Thing->Parent == nullptr)
				{
					AThing* Clicked = DrawThingRecursiveOutliner(World, Level, Thing);
					if (Clicked)
						ClickedThing = Clicked;
				}
			}

			if (ClickedThing)
			{
				Level.SetSelectedThing(ClickedThing);
			}

			ImGui::EndChild();
		}
		ImGui::End();
	}

	static void DrawThingProperties(EngineWorld& World, HEditorState& EditorState, HLevelEditorState& Level)
	{
		if (ImGui::Begin(EditorUI::PropertiesWindow))
		{
			if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
				EditorState.ActiveWorkspace = GLevelWorkspace;

			if (Level.SelectedThing)
			{
				ImGui::Text("%s %s", GetThingTypeIcon(Level.SelectedThing), Level.SelectedThing->Name.c_str());
				ImGui::LabelText("Type", "%s", Level.SelectedThing->GetTypeVirtual()->Name);
				ImGui::LabelText("Thing Guid", "%llu", (u64)Level.SelectedThing->Guid);
				ImGui::Separator();
				// A typed prefab instance only saves its ALevelThing part (placement); its own fields are rebuilt
				// from the prefab's template on load, so they are read-only here and edited on the prefab instead.
				const Reflection::Struct* ThingType = Level.SelectedThing->GetTypeVirtual();
				const Reflection::Struct* LevelThingType = Reflection::FindStruct<ALevelThing>();
				const bool bTypedPrefabInstance = ThingType != LevelThingType && Reflection::HasParentType(ThingType, LevelThingType);
				if (bTypedPrefabInstance)
					ImGui::TextDisabled(ICON_FA_LOCK " Fields of %s come from the prefab template", ThingType->Name);
				if (Level.SelectedThing->bTransientThing)
					ImGui::TextDisabled(ICON_FA_LINK " Part of a prefab instance: edits are not saved or undoable");
				if (Editor::Reflection_EditStruct((char*)Level.SelectedThing, ThingType, bTypedPrefabInstance ? LevelThingType : nullptr))
					Level.ThingEdit.MarkChanged("Edit " + Level.SelectedThing->Name);
				if (AIrradianceVolume* Volume = Reflection::Cast<AIrradianceVolume>(Level.SelectedThing))
				{
					ImGui::Separator();
					ImGui::BeginDisabled(World.LightingBake.IsActive());
					if (ImGui::Button(ICON_FA_MAGIC " Bake Irradiance Volumes"))
						RequestLightingBake(World, ELightingBakeContent::IrradianceVolumes);
					ImGui::EndDisabled();
					ImGui::SameLine();
					GPUIrradianceVolume* RuntimeVolume = World.SceneGPU->IrradianceVolumes.Get(Volume->IrradianceVolumeHandle);
					ImGui::TextDisabled(RuntimeVolume && RuntimeVolume->Probes ? "Baked" : "Not baked");
				}
				if (AReflectionCaptureBox* Capture = Reflection::Cast<AReflectionCaptureBox>(Level.SelectedThing))
				{
					ImGui::Separator();
					ImGui::BeginDisabled(World.LightingBake.IsActive());
					if (ImGui::Button(ICON_FA_MAGIC " Bake Reflection Captures"))
						RequestLightingBake(World, ELightingBakeContent::ReflectionCaptures);
					ImGui::EndDisabled();
					ImGui::SameLine();
					GPUReflectionCapture* RuntimeCapture = World.SceneGPU->ReflectionCaptures.Get(Capture->ReflectionCaptureHandle);
					ImGui::TextDisabled(RuntimeCapture && RuntimeCapture->Radiance ? "Baked" : "Not baked");
				}
			}
			else
			{
				ImGui::TextDisabled("No thing selected.");
			}
		}
		ImGui::End();
	}

	static std::vector<const Reflection::Struct*> GetLevelInstanceTemplateTypes()
	{
		std::vector<const Reflection::Struct*> Types;
		const Reflection::Struct* LevelThingType = Reflection::FindStruct<ALevelThing>();

		for (const Reflection::Struct* Type : Reflection::GetAllStructs())
		{
			if (Type == nullptr || Type->Constructor == nullptr)
				continue;

			if (Reflection::HasParentType(Type, LevelThingType))
			{
				Types.push_back(Type);
			}
		}

		std::sort(Types.begin(), Types.end(), [](const Reflection::Struct* A, const Reflection::Struct* B)
		{
			return std::string_view(A->Name) < std::string_view(B->Name);
		});

		return Types;
	}

	static void ChangeLevelInstanceTemplateType(HLevel& Level, const Reflection::Struct* NewType)
	{
		if (NewType == nullptr || !Reflection::HasParentType(NewType, Reflection::FindStruct<ALevelThing>()))
		{
			Log::Error("[LevelTab] Invalid level root type selection");
			return;
		}

		ALevelThing* OldTemplate = Level.InstanceTemplate;
		ALevelThing* NewTemplate = (ALevelThing*)NewType->Constructor();
		NewTemplate->World = GCurrentProject ? GCurrentProject->World : nullptr;

		if (OldTemplate != nullptr)
		{
			NewTemplate->Name = OldTemplate->Name;
			NewTemplate->Trans = OldTemplate->Trans;
			NewTemplate->LevelAsset = OldTemplate->LevelAsset;
		}
		else
		{
			NewTemplate->Name = "PrefabRoot";
		}

		delete OldTemplate;
		Level.InstanceTemplate = NewTemplate;

		if (NewTemplate->World != nullptr)
		{
			NewTemplate->World->Assets.ResolveStructAssetReferences(NewType, NewTemplate);
		}
	}

	// Lightmap settings are saved in the .clvl. The layout only feeds the density view until
	// lightmaps are baked; it is rebuilt from the current scene on demand.
	static void DrawLevelLightmapSettings(EngineWorld& World, HLevelEditorState& Level, HLevel& LevelDocument)
	{
		ImGui::SeparatorText("Lightmaps");
		if (Editor::Reflection_EditStructContents((char*)&LevelDocument.Lightmaps, Reflection::FindStruct<HLightmapSettings>()))
			Level.SettingsEdit.MarkChanged("Edit Lightmap Settings");

		LightingBakeSystem& Bake = World.LightingBake;
		if (Bake.IsActive())
		{
			DrawLightingBakeProgress(World, -120.0f);
			int SamplesPerFrame = CVar_LightmapBakeSamplesPerFrame.GetValue();
			ImGui::SetNextItemWidth(120.0f);
			if (ImGui::SliderInt("Lightmap Samples/Frame", &SamplesPerFrame, 1, 64))
				CVar_LightmapBakeSamplesPerFrame.SetValue(SamplesPerFrame);
		}
		else
		{
			if (ImGui::Button(ICON_FA_TH " Build Layout"))
				ApplyLightmapLayout(World, BuildLightmapLayout(World, LevelDocument.Lightmaps));
			ImGui::SameLine();
			if (ImGui::Button(ICON_FA_LIGHTBULB " Bake Lightmaps"))
				RequestLightingBake(World, ELightingBakeContent::Lightmaps);
			if (!Bake.GetLastError().empty())
				ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "Last bake failed: %s", Bake.GetLastError().c_str());
		}

		auto& VisMode = World.MainView.DeferredSettings.VisualisationMode;
		bool bShowDensity = VisMode == EDeferredRenderVisualisationMode::LightmapDensity;
		if (ImGui::Checkbox("Density", &bShowDensity))
			VisMode = bShowDensity ? EDeferredRenderVisualisationMode::LightmapDensity : EDeferredRenderVisualisationMode::Final;
		ImGui::SameLine();
		bool bShowDiffuse = VisMode == EDeferredRenderVisualisationMode::LightmapDiffuse;
		if (ImGui::Checkbox("Baked Diffuse", &bShowDiffuse))
			VisMode = bShowDiffuse ? EDeferredRenderVisualisationMode::LightmapDiffuse : EDeferredRenderVisualisationMode::Final;

		const HLightmapLayout& Layout = World.LightingBake.GetLayout();
		if (Layout.AtlasSize == 0)
		{
			ImGui::TextDisabled("No layout built. Mark mesh instances Lightmapped, then build.");
			return;
		}

		ImGui::Text("%d instances in %d atlas%s of %d x %d", (int)Layout.Instances.size(), Layout.GetAtlasCount(), Layout.GetAtlasCount() == 1 ? "" : "es", Layout.AtlasSize, Layout.AtlasSize);
		for (int Atlas = 0; Atlas < Layout.GetAtlasCount(); Atlas++)
			ImGui::BulletText("Atlas %d: %.0f%% used", Atlas, Layout.AtlasOccupancy[Atlas] * 100.0f);

		if (!Layout.Warnings.empty())
		{
			ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.3f, 1.0f), "%d lightmapped instances left out:", (int)Layout.Warnings.size());
			if (ImGui::BeginChild("LightmapLayoutWarnings", ImVec2(0.0f, std::min(160.0f, 20.0f + 18.0f * Layout.Warnings.size())), true))
			{
				for (const std::string& Warning : Layout.Warnings)
					ImGui::TextWrapped("%s", Warning.c_str());
			}
			ImGui::EndChild();
		}
	}
	static void DrawLevelProperties(EngineWorld& World, HEditorState& EditorState, HLevelEditorState& Level)
	{
		if (ImGui::Begin(EditorUI::LevelPropertiesWindow))
		{
			if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
				EditorState.ActiveWorkspace = GLevelWorkspace;

			if (GCurrentLevelPath.empty())
			{
				ImGui::TextDisabled("Open or create a level to edit level metadata.");
				ImGui::End();
				return;
			}

			HLevel* LevelDocument = EnsureCurrentLevelDocument();
			const Reflection::Struct* CurrentType = LevelDocument->InstanceTemplate
				? LevelDocument->InstanceTemplate->GetTypeVirtual()
				: Reflection::FindStruct<ALevelThing>();
			const bool bExplicitTemplate = LevelDocument->InstanceTemplate != nullptr;

			int SavedThingCount = 0;
			int RuntimeTransientCount = 0;
			for (AThing* Thing : World.AllThings)
			{
				if (Thing->bTransientThing)
					RuntimeTransientCount++;
				else
					SavedThingCount++;
			}

			ImGui::LabelText("Path", "%s", GCurrentLevelPath.c_str());
			ImGui::LabelText("Saved Things", "%d", SavedThingCount);
			ImGui::LabelText("Transient Things", "%d", RuntimeTransientCount);
			ImGui::LabelText("Root Source", "%s", bExplicitTemplate ? "InstanceTemplate" : "Implicit fallback");

			const char* PreviewName = bExplicitTemplate ? CurrentType->Name : "Implicit ALevelThing";
			if (ImGui::BeginCombo("Root Type", PreviewName))
			{
				if (ImGui::Selectable("Implicit ALevelThing", !bExplicitTemplate))
				{
					delete LevelDocument->InstanceTemplate;
					LevelDocument->InstanceTemplate = nullptr;
					Level.SettingsEdit.MarkChanged("Change Prefab Root Type");
				}

				ImGui::Separator();
				for (const Reflection::Struct* Type : GetLevelInstanceTemplateTypes())
				{
					const bool bSelected = bExplicitTemplate && CurrentType == Type;
					if (ImGui::Selectable(Type->Name, bSelected))
					{
						ChangeLevelInstanceTemplateType(*LevelDocument, Type);
						Level.SettingsEdit.MarkChanged("Change Prefab Root Type");
					}
				}
				ImGui::EndCombo();
			}

			if (!bExplicitTemplate)
			{
				ImGui::TextDisabled("This level will spawn as a generic ALevelThing until an explicit root template is set.");
				if (ImGui::Button(ICON_FA_PLUS " Create Explicit ALevelThing Template"))
				{
					ChangeLevelInstanceTemplateType(*LevelDocument, Reflection::FindStruct<ALevelThing>());
					Level.SettingsEdit.MarkChanged("Create Prefab Root Template");
				}
			}
			else
			{
				ImGui::SeparatorText("Root Template");
				if (Editor::Reflection_EditStruct((char*)LevelDocument->InstanceTemplate, CurrentType))
				{
					World.Assets.ResolveStructAssetReferences(CurrentType, LevelDocument->InstanceTemplate);
					Level.SettingsEdit.MarkChanged("Edit Prefab Root Template");
				}
			}

			DrawLevelLightmapSettings(World, Level, *LevelDocument);
		}
		ImGui::End();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Debug drawers

	static void DrawConstraintDebug(DebugRender& Debug, AConstraint* Constraint)
	{
		if (Constraint == nullptr)
			return;

		const Vector3 ConstraintOrigin = Constraint->GetWorldTransform().Position;

		Debug.AddSphere(ConstraintOrigin, 0.055f, Vector4(1.0f, 1.0f, 1.0f, 0.85f));

		if (Constraint->BodyA.Thing != nullptr)
		{
			const Vector3 BodyOrigin = Constraint->BodyA.Thing->GetWorldTransform().Position;
			Debug.AddSphere(BodyOrigin, 0.04f, Vector4(0.20f, 0.85f, 1.00f, 0.60f));
			Debug.AddLineFromTo(ConstraintOrigin, BodyOrigin, 0.012f, Vector4(0.20f, 0.85f, 1.00f, 0.50f));
		}

		if (Constraint->BodyB.Thing != nullptr)
		{
			const Vector3 BodyOrigin = Constraint->BodyB.Thing->GetWorldTransform().Position;
			Debug.AddSphere(BodyOrigin, 0.04f, Vector4(1.00f, 0.40f, 0.85f, 0.60f));
			Debug.AddLineFromTo(ConstraintOrigin, BodyOrigin, 0.012f, Vector4(1.00f, 0.40f, 0.85f, 0.50f));
		}

		if (ASliderConstraint* Slider = Reflection::Cast<ASliderConstraint>(Constraint))
		{
			const Vector3 AxisWorld = Slider->GetAxisWorld();
			const Vector3 LowerLimitPosition = ConstraintOrigin + AxisWorld * Slider->LowerLinearLimit;
			const Vector3 UpperLimitPosition = ConstraintOrigin + AxisWorld * Slider->UpperLinearLimit;

			Debug.AddLineFromTo(LowerLimitPosition, UpperLimitPosition, 0.035f, Vector4(1.0f, 0.78f, 0.18f, 0.85f));
			Debug.AddSphere(LowerLimitPosition, 0.055f, Vector4(1.0f, 0.30f, 0.20f, 0.85f));
			Debug.AddSphere(UpperLimitPosition, 0.055f, Vector4(0.35f, 1.0f, 0.35f, 0.85f));
		}

		if (AHingeConstraint* Hinge = Reflection::Cast<AHingeConstraint>(Constraint))
		{
			if (Hinge->BodyA.Thing == nullptr || Hinge->BodyB.Thing == nullptr)
			{
				return;
			}

			const Matrix FrameAWorld = Hinge->GetBodyAFrameWorldForCurrentPose();

			const Vector3 FrameOrigin = FrameAWorld.ExtractTranslate();
			const Vector3 AxisWorld = FrameAWorld.GetColumn(2).XYZ().Normalized();
			Vector3 RefAxis1 = Hinge->BodyB.Thing->GetWorldTransform().Position - FrameOrigin;
			RefAxis1 = RefAxis1 - AxisWorld * Vector3::Dot(RefAxis1, AxisWorld);
			if (RefAxis1.Length() < 0.001f)
			{
				RefAxis1 = FrameAWorld.GetColumn(1).XYZ().Normalized();
			}
			else
			{
				RefAxis1.Normalize();
			}

			const Vector3 RefAxis0 = Vector3::Cross(RefAxis1, AxisWorld).Normalized();
			const Vector4 HingeColour = Vector4(0.78f, 0.62f, 1.0f, 0.85f);

			Debug.AddLineFromTo(FrameOrigin - AxisWorld * 0.24f, FrameOrigin + AxisWorld * 0.24f, 0.01f, HingeColour, false, false);

			if (Hinge->bUseLimits)
			{
				const float LowerRadians = Math::Radians(Hinge->LowerLimitDegrees);
				const float UpperRadians = Math::Radians(Hinge->UpperLimitDegrees);
				const auto GetLimitDirection = [&](float Angle)
				{
					return (RefAxis1 * Math::Cos(Angle) + RefAxis0 * Math::Sin(Angle)).Normalized();
				};

				const Vector3 LowerDirection = GetLimitDirection(LowerRadians);
				const Vector3 UpperDirection = GetLimitDirection(UpperRadians);

				Matrix ArcFrame(1.0f);
				ArcFrame.SetColumn(0, Vector4(RefAxis1, 0));
				ArcFrame.SetColumn(1, Vector4(RefAxis0, 0));
				ArcFrame.SetColumn(2, Vector4(AxisWorld, 0));
				ArcFrame.SetColumn(3, Vector4(FrameOrigin, 1));

				Debug.AddArc(ArcFrame, 0.1f, 0.1f, LowerRadians, UpperRadians, HingeColour, false, false);
				Debug.AddLineFromTo(FrameOrigin, FrameOrigin + LowerDirection * 0.15f, 0.01f, Vector4(1.0f, 0.22f, 0.16f, 0.95f), false, false);
				Debug.AddLineFromTo(FrameOrigin, FrameOrigin + UpperDirection * 0.15f, 0.01f, Vector4(0.28f, 1.0f, 0.36f, 0.95f), false, false);
			}
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Invisible Wall Debug

	static void DrawInvisibleWallDebug(DebugRender& Debug, AInvisibleWall* Wall)
	{
		if (Wall == nullptr || !Wall->bEnabled)
			return;

		const Vector4 FillColour = Vector4(0.15f, 0.95f, 0.95f, 0.18f);
		const Vector4 WireColour = Vector4(0.25f, 1.00f, 1.00f, 0.78f);

		AddMeshCollisionPreview(
			Debug,
			Wall->CollisionShape,
			nullptr,
			FillColour,
			WireColour,
			Wall->GetWorldTransform().GetMatrix());
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// World Debug

	static void DrawSelectedThingMeshHighlights(DebugRender& Debug, AThing* Thing)
	{
		if (Thing == nullptr)
			return;

		if (AMeshInstance* MeshInstance = Reflection::Cast<AMeshInstance>(Thing))
		{
			if (MeshInstance->Mesh.Get())
			{
				const Vector4 HighlightColour = Vector4(1.0f, 0.6f, 0.2f, 0.8f);
				const Matrix WorldTransform = MeshInstance->GetWorldTransform().GetMatrix();
				for (const MeshPrimitive& Primitive : MeshInstance->Mesh->Primitives)
				{
					Debug.AddMesh(WorldTransform, Primitive.GPU.Vertices, Primitive.GPU.Indices, Primitive.GPU.IndicesCount, HighlightColour, true);
				}
			}
		}

		for (AThing* Child : Thing->Children)
		{
			DrawSelectedThingMeshHighlights(Debug, Child);
		}
	}

	static void DrawVolumeDebug(DebugRender& Debug, AVolume* Volume)
	{
		const Matrix WorldMatrix = Volume->GetWorldTransform().GetMatrix();
		Debug.AddBox(WorldMatrix, Volume->DebugColour);
		Debug.AddBox(WorldMatrix, Vector4(Volume->DebugColour.XYZ(), Volume->DebugColour.W * 2), true);
	}

	static void DrawMeshCollisionDebug(DebugRender& Debug, AMeshInstance* MeshInstance)
	{
		if (MeshInstance->Mesh.Get() == nullptr)
			return;

		const Vector4 DynamicColour   = Vector4(0.8f, 0.4f, 0.9f, 0.3f);
		const Vector4 KinematicColour = Vector4(0.95f, 0.7f, 0.25f, 0.3f);
		const Vector4 StaticColour    = Vector4(0.4f, 0.75f, 0.9f, 0.3f);

		const HCollisionSettings& EffectiveCollisionSettings = MeshInstance->Mesh->DefaultCollisionSettings;
		Vector4 Colour = StaticColour;
		if (EffectiveCollisionSettings.MotionType == ECollisionMotionType::Kinematic)
			Colour = KinematicColour;
		else if (EffectiveCollisionSettings.MotionType == ECollisionMotionType::Dynamic)
			Colour = DynamicColour;

		AddMeshCollisionPreview(
			Debug,
			EffectiveCollisionSettings.Shape,
			MeshInstance->Mesh.Get(),
			Colour,
			Vector4(Colour.XYZ(), 0.6f),
			MeshInstance->GetWorldTransform().GetMatrix());
	}

	struct HEditorDebugDrawer
	{
		std::string               Category;
		const Reflection::Struct* Type = nullptr;
		EditorDebugDrawFn         Draw;
	};

	static std::vector<HEditorDebugDrawer> GDebugDrawers;

	void RegisterEditorDebugDrawer(const char* Category, const Reflection::Struct* Type, EditorDebugDrawFn Draw)
	{
		COLUMBUS_ASSERT_MESSAGE(Type != nullptr, "Debug drawer type is not reflected");
		GDebugDrawers.push_back({ Category, Type, std::move(Draw) });
	}

	std::vector<std::string> GetEditorDebugDrawerCategories()
	{
		std::vector<std::string> Categories;
		for (const HEditorDebugDrawer& Drawer : GDebugDrawers)
		{
			if (std::find(Categories.begin(), Categories.end(), Drawer.Category) == Categories.end())
				Categories.push_back(Drawer.Category);
		}
		return Categories;
	}

	// Categories limits drawing to the named categories; null enables all of them.
	static void DrawDebugObjects(EngineWorld& World, HLevelEditorState& Level, const std::vector<std::string>* Categories = nullptr)
	{
		if (Level.bShowDebug)
		{
			std::vector<const HEditorDebugDrawer*> Drawers;
			for (const HEditorDebugDrawer& Drawer : GDebugDrawers)
			{
				if (Categories == nullptr || std::find(Categories->begin(), Categories->end(), Drawer.Category) != Categories->end())
					Drawers.push_back(&Drawer);
			}

			for (AThing* Thing : World.AllThings)
			{
				const Reflection::Struct* Type = Thing->GetTypeVirtual();
				for (const HEditorDebugDrawer* Drawer : Drawers)
				{
					if (Reflection::HasParentType(Type, Drawer->Type))
						Drawer->Draw(World.MainView.DebugRender, Thing);
				}
			}
		}

		// Visualise meshes on the selected thing and all of its descendants.
		DrawSelectedThingMeshHighlights(World.MainView.DebugRender, Level.SelectedThing);
	}

	// Share the editor's actual geometry drawers without exposing its UI state to the CLI.
	bool DrawWorldDebugForCLI(EngineWorld& World, const std::vector<std::string>& Categories, u64 SelectedGuid)
	{
		HLevelEditorState State;
		State.bShowDebug = !Categories.empty();
		if (SelectedGuid != 0)
		{
			const auto Found = World.ThingGuidToId.find(SelectedGuid);
			if (Found == World.ThingGuidToId.end())
				return false;
			State.SetSelectedThing(*World.AllThings.Get(Found->second));
		}
		DrawDebugObjects(World, State, &Categories);
		if (std::find(Categories.begin(), Categories.end(), "wireframe") != Categories.end())
		{
			for (AThing* Thing : World.AllThings)
				if (auto* MeshThing = Reflection::Cast<AMeshInstance>(Thing); MeshThing && MeshThing->Mesh.Get())
					for (const MeshPrimitive& Primitive : MeshThing->Mesh->Primitives)
						World.MainView.DebugRender.AddMesh(Thing->GetWorldTransform().GetMatrix(), Primitive.GPU.Vertices,
							Primitive.GPU.Indices, Primitive.GPU.IndicesCount, Vector4(1, 1, 1, 1), true);
		}
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Workspace callbacks

	// Camera speed from the mouse wheel, while the viewport has focus. Keys are actions (MakeLevelActions).
	static void ProcessLevelEvent(HLevelEditorState& Level, const SDL_Event& Event)
	{
		if (!Level.bIsViewportFocused)
			return;

		if (Event.type == SDL_MOUSEWHEEL)
		{
			Level.CameraSpeed += float(Event.wheel.y);
			Level.CameraSpeed = Math::Clamp(Level.CameraSpeed, Level.MinCameraSpeed, Level.MaxCameraSpeed);
		}
	}

	// Projection from the viewport size of the last frame; the audio listener follows the camera.
	static void UpdateLevelCamera(HLevelEditorState& Level, EngineWorld& World)
	{
		Level.ValidateSelectedThing(World);

		Camera& camera = Level.ViewportCamera;
		const iVector2 ViewportSize = World.MainView.OutputSize;
		camera.Perspective(60, ViewportSize.X / (float)ViewportSize.Y, 0.05f, 1000.0f);
		camera.Update();

		AudioListener Listener;
		Listener.Position = camera.Pos;
		Listener.Forward = camera.Direction();
		Listener.Right = camera.Right();
		Listener.Up = camera.Up();
		World.Audio.MasterMixer.SetListener(Listener);
	}

	// Debug geometry and the world view, into the shell's main graph.
	static void AddLevelRenderPasses(HLevelEditorState& Level, EngineWorld& World, RenderGraph& Graph)
	{
		Level.ValidateSelectedThing(World);
		DrawDebugObjects(World, Level);

		// World.MainView.RenderSize = World.MainView.OutputSize; // TODO: think of this logic
		World.MainView.CameraPrev = World.MainView.CameraCur;
		World.MainView.CameraCur = Level.ViewportCamera;

		if (Level.bPathTracing)
		{
			if (!Level.PathTracingContext)
				Level.PathTracingContext = std::make_unique<PathTracingRenderContext>(World.Device);

			World.MainView.RenderSize = World.MainView.OutputSize;
			UploadGPUSceneRG(Graph, World.MainView);
			World.LightingBake.AddPasses(Graph, World);
			Level.FinalTexture = RenderPathTraced(Graph, World.MainView, *Level.PathTracingContext);
		}
		else
		{
			if (!Level.DeferredContext)
				Level.DeferredContext = std::make_unique<DeferredRenderContext>(World.Device);

			PrepareDeferredView(World.MainView);
			UploadGPUSceneRG(Graph, World.MainView, Level.DeferredContext.get());
			World.LightingBake.AddPasses(Graph, World);
			Level.FinalTexture = RenderDeferred(Graph, World.MainView, *Level.DeferredContext);
		}
	}

	static void FetchLevelRenderTexture(HLevelEditorState& Level, RenderGraph& Graph)
	{
		Level.RenderTexture = Level.FinalTexture != -1 ? Graph.GetTextureAfterExecution(Level.FinalTexture) : nullptr;
		Level.FinalTexture = -1;
	}

	static void DrawLevelWindows(HEditorState& Editor, HLevelEditorState& Level, EngineWorld& World)
	{
		Camera& camera = Level.ViewportCamera;
		BeginLevelEdits(Level, World);

		if (Level.RenderTexture)
		{
			bool hover = false;
			Vector2 relativemouse;
			DrawGameViewportWindow(Editor, Level, World, camera, hover, Level.bIsViewportFocused, relativemouse);
		}

		DrawThingsOutliner(World, Editor, Level);
		DrawThingProperties(World, Editor, Level);
		SeedLevelPropertiesDock(Level);
		DrawLevelProperties(World, Editor, Level);
		DrawAssetBrowser(World, Editor, camera);
		DrawLogWindow(Editor);

		EndLevelEdits(Level, World);
		Editor.bViewportFocused = Level.bIsViewportFocused;
	}

	static std::string GetLevelStatusText(const HLevelEditorState& Level)
	{
		char Speed[64];
		snprintf(Speed, sizeof(Speed), ICON_FA_MOUSE_POINTER " %.1f speed  |  ", Level.CameraSpeed);
		std::string Status = std::string(Speed) + (Level.SelectedThing ? Level.SelectedThing->Name : std::string("Nothing selected"));
		if (Level.History.HasUnsavedChanges())
			Status += "  |  " ICON_FA_PEN " Modified";
		return Status;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Actions

	using LevelStateRef = std::shared_ptr<HLevelEditorState>;

	static HEditorAction MakeLevelAction(const LevelStateRef& State, const char* Menu, const char* Name, std::vector<HEditorShortcut> Shortcuts, std::function<void(HLevelEditorState&, EngineWorld&)> Execute)
	{
		HEditorAction Action;
		Action.Menu = Menu;
		Action.Name = Name;
		Action.Shortcuts = std::move(Shortcuts);
		Action.Execute = [State, Execute = std::move(Execute)](HEditorState&, EngineWorld& World) { Execute(*State, World); };
		return Action;
	}

	// New, Open and Save Level: in the File menu whichever workspace is active.
	static void RegisterLevelFileActions(const LevelStateRef& State)
	{
		HEditorAction New = MakeLevelAction(State, "File", "New Level", {}, NewLevel);
		New.bSeparatorBefore = true;
		HEditorAction Open = MakeLevelAction(State, "File", "Open Level...", {}, OpenLevelWithDialog);
		HEditorAction Save = MakeLevelAction(State, "File", "Save Level", { { SDLK_s, ShortcutCtrl } }, SaveLevel);

		// Opening a level shows it.
		for (HEditorAction* Action : { &New, &Open })
		{
			Action->Execute = [Execute = Action->Execute](HEditorState& Editor, EngineWorld& World)
			{
				Execute(Editor, World);
				QueueWorkspaceFocus(Editor, GLevelWorkspace);
			};
		}

		RegisterEditorAction(std::move(New));
		RegisterEditorAction(std::move(Open));
		RegisterEditorAction(std::move(Save));
	}

	// Edit and View menus and the viewport keys, while the level workspace is active.
	static std::vector<HEditorAction> MakeLevelActions(const LevelStateRef& State)
	{
		std::vector<HEditorAction> Actions;

		HEditorAction Undo = MakeLevelAction(State, "Edit", "Undo", { { SDLK_z, ShortcutCtrl } }, [](HLevelEditorState& Level, EngineWorld& World) { UndoLevelStep(Level, World, true); });
		Undo.bRepeat = true;
		Undo.CanExecute = [State](HEditorState&, EngineWorld&) { return State->History.CanUndo() && !IsLevelInteractionActive(); };
		Undo.Label = [State](HEditorState&, EngineWorld&) { return State->History.CanUndo() ? "Undo " + State->History.GetUndoName() : std::string("Undo"); };
		Actions.push_back(std::move(Undo));

		HEditorAction Redo = MakeLevelAction(State, "Edit", "Redo", { { SDLK_y, ShortcutCtrl }, { SDLK_z, ShortcutCtrl | ShortcutShift } }, [](HLevelEditorState& Level, EngineWorld& World) { UndoLevelStep(Level, World, false); });
		Redo.bRepeat = true;
		Redo.CanExecute = [State](HEditorState&, EngineWorld&) { return State->History.CanRedo() && !IsLevelInteractionActive(); };
		Redo.Label = [State](HEditorState&, EngineWorld&) { return State->History.CanRedo() ? "Redo " + State->History.GetRedoName() : std::string("Redo"); };
		Actions.push_back(std::move(Redo));

		HEditorAction Duplicate = MakeLevelAction(State, "Edit", "Duplicate", { { SDLK_d, ShortcutCtrl } }, [](HLevelEditorState& Level, EngineWorld& World) { DuplicateThingChild(World, Level, Level.SelectedThing); });
		Duplicate.bSeparatorBefore = true;
		Duplicate.CanExecute = [State](HEditorState&, EngineWorld&) { return CanDuplicateThing(State->SelectedThing); };
		Actions.push_back(std::move(Duplicate));

		HEditorAction Delete = MakeLevelAction(State, "Edit", "Delete", { { SDLK_DELETE, 0 } }, DeleteSelectedThing);
		Delete.Scope = EEditorShortcutScope::Viewport;
		Delete.CanExecute = [State](HEditorState&, EngineWorld&) { return CanDeleteThing(State->SelectedThing); };
		Actions.push_back(std::move(Delete));

		HEditorAction Focus = MakeLevelAction(State, "Edit", "Focus Selection", { { SDLK_f, 0 } }, [](HLevelEditorState& Level, EngineWorld&) { Level.FocusOnThing(Level.ViewportCamera, Level.SelectedThing); });
		Focus.Scope = EEditorShortcutScope::Viewport;
		Focus.CanExecute = [State](HEditorState&, EngineWorld&) { return State->SelectedThing != nullptr; };
		Actions.push_back(std::move(Focus));

		HEditorAction Deselect = MakeLevelAction(State, "Edit", "Deselect", { { SDLK_ESCAPE, 0 } }, [](HLevelEditorState& Level, EngineWorld&) { Level.ClearSelectedThing(); });
		Deselect.Scope = EEditorShortcutScope::Viewport;
		Deselect.CanExecute = [State](HEditorState&, EngineWorld&) { return State->SelectedThing != nullptr; };
		Actions.push_back(std::move(Deselect));

		HEditorAction Debug = MakeLevelAction(State, "View", "Toggle Debug Drawing", { { SDLK_g, 0 } }, [](HLevelEditorState& Level, EngineWorld&) { Level.bShowDebug = !Level.bShowDebug; });
		Debug.Scope = EEditorShortcutScope::Viewport;
		Actions.push_back(std::move(Debug));

		// Gizmo modes, shortcut only (the viewport toolbar shows them). Not while flying with the right mouse button.
		const std::pair<i32, ImGuizmo::OPERATION> GizmoKeys[] =
		{
			{ SDLK_q, ImGuizmo::OPERATION::TRANSLATE },
			{ SDLK_w, ImGuizmo::OPERATION::ROTATE },
			{ SDLK_e, ImGuizmo::OPERATION::SCALE },
			{ SDLK_r, ImGuizmo::OPERATION::BOUNDS },
		};
		for (const auto& [Key, Operation] : GizmoKeys)
		{
			HEditorAction Gizmo = MakeLevelAction(State, "", GetGizmoStepVerb(Operation), { { Key, 0 } }, [Operation](HLevelEditorState& Level, EngineWorld&) { Level.GizmoOperation = Operation; });
			Gizmo.Scope = EEditorShortcutScope::Viewport;
			Gizmo.CanExecute = [](HEditorState&, EngineWorld&) { return (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON(SDL_BUTTON_RIGHT)) == 0; };
			Actions.push_back(std::move(Gizmo));
		}

		return Actions;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Registration

	void RegisterLevelEditor()
	{
		auto State = std::make_shared<HLevelEditorState>();
		GLevelState = State.get();
		State->ViewportCamera.Pos = Vector3(5, 1, 0);
		State->ViewportCamera.Rot = Vector3(0, 0, 0);
		State->ViewportCamera.Update();

		HEditorWorkspace Level;
		Level.Label       = ICON_FA_CUBES " Level";
		Level.FocusWindow = EditorUI::ViewportWindow;
		Level.AssetTypes  = { Reflection::FindStruct<HLevel>() };

		Level.BuildDockLayout  = [State](HEditorState&, ImGuiID DockspaceId, const ImVec2& DockspaceSize) { BuildLevelDockLayout(*State, DockspaceId, DockspaceSize); };
		Level.UpdateAlways     = [State](HEditorState&, EngineWorld& World) { State->ValidateSelectedThing(World); };
		Level.Update           = [State](HEditorState&, EngineWorld& World) { UpdateLevelCamera(*State, World); };
		Level.ProcessEvent     = [State](HEditorState&, EngineWorld&, const SDL_Event& Event) { ProcessLevelEvent(*State, Event); };
		Level.AddRenderPasses  = [State](HEditorState&, EngineWorld& World, RenderGraph& Graph) { AddLevelRenderPasses(*State, World, Graph); };
		Level.AfterRenderGraph = [State](HEditorState&, EngineWorld&, RenderGraph& Graph) { FetchLevelRenderTexture(*State, Graph); };
		Level.DrawWindows      = [State](HEditorState& Editor, EngineWorld& World) { DrawLevelWindows(Editor, *State, World); };
		Level.StatusText       = [State](HEditorState&, EngineWorld&) { return GetLevelStatusText(*State); };
		Level.OpenAsset        = [State](HEditorState&, EngineWorld& World, const std::string& RelativePath)
		{
			return OpenLevelForEdit(*State, World, std::filesystem::path(GCurrentProject->DataPath) / RelativePath);
		};
		Level.Actions = MakeLevelActions(State);
		Level.Destroy = [State](HEditorState&, EngineWorld&)
		{
			State->RenderTexture = nullptr;
			State->DeferredContext.reset();
			State->PathTracingContext.reset();
		};
		GLevelWorkspace = RegisterEditorWorkspace(std::move(Level));
		RegisterLevelFileActions(State);

		RegisterEditorDebugDrawer<AVolume>("volumes", DrawVolumeDebug);
		RegisterEditorDebugDrawer<AMeshInstance>("collision", DrawMeshCollisionDebug);
		RegisterEditorDebugDrawer<AConstraint>("constraints", DrawConstraintDebug);
		RegisterEditorDebugDrawer<AInvisibleWall>("invisible-walls", DrawInvisibleWallDebug);
	}

}

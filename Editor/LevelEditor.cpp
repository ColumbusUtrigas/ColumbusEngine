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
#include "Lib/json/single_include/nlohmann/json.hpp"

#include <algorithm>
#include <cfloat>
#include <cstring>
#include <filesystem>
#include <memory>
#include <unordered_map>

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
		bool bIsOutlinerFocused = false;
		ImGuizmo::OPERATION GizmoOperation = ImGuizmo::OPERATION::TRANSLATE;

		// Gizmo snapping, in increments from where a drag starts. Holding Ctrl while dragging inverts bSnap.
		bool  bSnap = false;
		float SnapTranslate = 0.5f; // metres, also for resizing
		float SnapRotate = 15.0f;   // degrees
		float SnapScale = 0.1f;

		// Undo history of the open level document, cleared when another one is opened
		HUndoHistory History;
		HUndoGesture ThingEdit;    // the primary selected thing, through the Properties window
		HUndoGesture GizmoEdit;    // the selected things, through the gizmo
		HUndoGesture SettingsEdit; // the level's settings, through the Level window

		// A gizmo drag moves every selected thing by the primary thing's change since the drag started.
		struct HGizmoDrag
		{
			bool bActive = false;
			Matrix PrimaryStart;
			std::vector<std::pair<HStableThingId, Matrix>> Movers; // world matrices at the start
		};
		HGizmoDrag GizmoDrag;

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

		// Selection, kept by stable id: the pointers are refreshed from the ids, and deleted things drop
		// out. The primary thing, the last one selected, is SelectedThing: Properties edits it and the
		// gizmo is drawn on it.
		std::vector<HStableThingId> SelectionIds;
		std::vector<AThing*> Selection;
		AThing* SelectedThing = nullptr;
		HStableThingId SelectionAnchorId{}; // where an outliner Shift+click range starts

		void ClearSelectedThing()
		{
			SelectionIds.clear();
			Selection.clear();
			SelectedThing = nullptr;
		}

		bool IsThingSelected(const AThing* Thing) const
		{
			return Thing != nullptr && std::find(Selection.begin(), Selection.end(), Thing) != Selection.end();
		}

		void RemoveSelectedThing(const AThing* Thing)
		{
			for (size_t i = 0; i < Selection.size(); i++)
			{
				if (Selection[i] == Thing)
				{
					Selection.erase(Selection.begin() + i);
					SelectionIds.erase(SelectionIds.begin() + i);
					break;
				}
			}
			SelectedThing = Selection.empty() ? nullptr : Selection.back();
		}

		// Adds the thing as the primary one; a selected thing becomes the primary one.
		void AddSelectedThing(AThing* Thing)
		{
			if (Thing == nullptr)
				return;

			RemoveSelectedThing(Thing);
			Selection.push_back(Thing);
			SelectionIds.push_back(Thing->StableId);
			SelectedThing = Thing;
		}

		void ToggleSelectedThing(AThing* Thing)
		{
			if (IsThingSelected(Thing))
				RemoveSelectedThing(Thing);
			else
				AddSelectedThing(Thing);
		}

		// Selects only the thing; null clears the selection.
		void SetSelectedThing(AThing* Thing)
		{
			ClearSelectedThing();
			AddSelectedThing(Thing);
		}

		// The last thing is the primary one.
		void SetSelection(const std::vector<AThing*>& Things)
		{
			ClearSelectedThing();
			for (AThing* Thing : Things)
				AddSelectedThing(Thing);
		}

		void ValidateSelectedThing(EngineWorld& World)
		{
			size_t Kept = 0;
			for (size_t i = 0; i < SelectionIds.size(); i++)
			{
				AThing** ppThing = World.AllThings.IsValid(SelectionIds[i]) ? World.AllThings.Get(SelectionIds[i]) : nullptr;
				if (ppThing != nullptr && *ppThing != nullptr)
				{
					SelectionIds[Kept] = SelectionIds[i];
					Selection[Kept] = *ppThing;
					Kept++;
				}
			}
			SelectionIds.resize(Kept);
			Selection.resize(Kept);
			SelectedThing = Selection.empty() ? nullptr : Selection.back();
		}

		// Moves the camera 5 units back from the selection's centre along its current view direction.
		void FocusOnSelection(Camera& camera)
		{
			if (Selection.empty())
				return;

			Vector3 Centre(0.0f);
			for (AThing* Thing : Selection)
				Centre += Thing->GetWorldTransform().Position;
			Centre = Centre * (1.0f / (float)Selection.size());

			const Vector3 CurrentDir = camera.Direction().Normalized();
			camera.Pos = Centre - CurrentDir * 5.0f;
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
		if (Level.GizmoEdit.Flush(Capture, Step))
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
		if (Level.GizmoEdit.End(bInteracting, Capture, Step))
			Level.History.Push(std::move(Step));
		if (Level.SettingsEdit.End(bInteracting, Capture, Step))
			Level.History.Push(std::move(Step));
	}

	static bool HasUnsavedLevelChanges(const HLevelEditorState& Level)
	{
		return Level.History.HasUnsavedChanges() || Level.ThingEdit.IsPending() || Level.GizmoEdit.IsPending() || Level.SettingsEdit.IsPending();
	}

	static void ResetLevelHistory(HLevelEditorState& Level)
	{
		Level.History.Clear();
		Level.ThingEdit.Reset();
		Level.GizmoEdit.Reset();
		Level.SettingsEdit.Reset();
		Level.GizmoDrag = {};
	}

	// "Delete Lamp", or "Delete 3 Things".
	static std::string MakeThingsStepName(const char* Verb, const std::vector<AThing*>& Things)
	{
		if (Things.size() == 1)
			return std::string(Verb) + " " + Things[0]->Name;
		return std::string(Verb) + " " + std::to_string(Things.size()) + " Things";
	}

	// One step for new things; call once they are placed and named.
	static void RecordThingsCreated(HLevelEditorState& Level, EngineWorld& World, const std::vector<AThing*>& Things, const char* Verb)
	{
		if (Things.empty())
			return;

		FlushLevelEdits(Level, World);
		HUndoTransaction Step{ MakeThingsStepName(Verb, Things), {} };
		for (AThing* Thing : Things)
			Step.Changes.push_back({ (u64)Thing->Guid, std::nullopt, CaptureThingState(World, Thing->Guid) });
		Level.History.Push(std::move(Step));
	}

	static void RecordThingCreated(HLevelEditorState& Level, EngineWorld& World, AThing* Thing, const char* Verb)
	{
		if (Thing != nullptr)
			RecordThingsCreated(Level, World, { Thing }, Verb);
	}

	// The selected things that the level saves. Prefab children are left out: they come and go with
	// their prefab instance, so they are not deleted, copied or duplicated on their own.
	static std::vector<AThing*> GetSavedSelection(const HLevelEditorState& Level)
	{
		std::vector<AThing*> Things;
		for (AThing* Thing : Level.Selection)
		{
			if (!Thing->bTransientThing)
				Things.push_back(Thing);
		}
		return Things;
	}

	static bool HasSavedSelection(const HLevelEditorState& Level)
	{
		return std::any_of(Level.Selection.begin(), Level.Selection.end(), [](const AThing* Thing) { return !Thing->bTransientThing; });
	}

	static void DeleteSelectedThings(HLevelEditorState& Level, EngineWorld& World, const char* Verb = "Delete")
	{
		const std::vector<AThing*> Things = GetSavedSelection(Level);
		if (Things.empty())
			return;

		FlushLevelEdits(Level, World);
		HUndoTransaction Step{ MakeThingsStepName(Verb, Things), {} };
		for (AThing* Thing : Things)
			Step.Changes.push_back({ (u64)Thing->Guid, CaptureThingState(World, Thing->Guid), std::nullopt });

		// By GUID: deleting a thing deletes its children too.
		for (const HUndoChange& Change : Step.Changes)
		{
			if (AThing* Thing = World.FindThingByGuid(Change.Key))
				World.DeleteThing(Thing->StableId);
		}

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
		Level.GizmoEdit.Reset();
		Level.SettingsEdit.Reset();

		// Select the things the step changed that exist now; otherwise keep the selection that survived.
		std::vector<AThing*> Changed;
		for (const HUndoChange& Change : Step->Changes)
		{
			if (AThing* Thing = Change.Key != LevelSettingsUndoKey ? World.FindThingByGuid(Change.Key) : nullptr)
				Changed.push_back(Thing);
		}

		if (!Changed.empty())
			Level.SetSelection(Changed);
		else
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
	// False when it did not save (the file dialog was cancelled).
	static bool SaveLevel(HLevelEditorState& State, EngineWorld& World)
	{
		FlushLevelEdits(State, World);

		if (GCurrentLevelPath.empty())
		{
			std::filesystem::path LevelsDefaultPath = std::filesystem::path(GCurrentProject->BasePath + "/Data/Levels/");

			char* Path = nullptr;
			if (NFD_SaveDialog("clvl", LevelsDefaultPath.make_preferred().string().c_str(), &Path) != NFD_OKAY)
				return false;

			std::string PathStr = Path;
			free(Path);
			if (!PathStr.ends_with(".clvl"))
				PathStr += ".clvl";
			GCurrentLevelPath = PathStr;
		}

		HLevel* LevelDocument = EnsureCurrentLevelDocument();
		World.SaveWorldLevel(GCurrentLevelPath.c_str(), LevelDocument->LightingData, LevelDocument);
		State.History.MarkSaved();
		return true;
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

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Copy, paste and duplicate

	// Copied things on the clipboard: {"ColumbusThings": [...]}, each as the level saves it.
	static constexpr const char* ThingClipboardKey = "ColumbusThings";

	// The name, or "Name (N)" with the next free N when a thing has it: "Lamp (2)" after "Lamp (1)".
	static std::string MakeUniqueThingName(EngineWorld& World, const std::string& Name)
	{
		const auto IsNameUsed = [&World](const std::string& Candidate)
		{
			for (AThing* Thing : World.AllThings)
			{
				if (Thing->Name == Candidate)
					return true;
			}
			return false;
		};

		if (!IsNameUsed(Name))
			return Name;

		// "Name (N)" and "Name (Copy)" number from Name.
		std::string Base = Name;
		if (Base.size() >= 7 && Base.compare(Base.size() - 7, 7, " (Copy)") == 0)
		{
			Base.erase(Base.size() - 7);
		}
		else if (const size_t Open = Base.rfind(" ("); Open != std::string::npos && Base.back() == ')' && Open + 3 < Base.size()
			&& Base.find_first_not_of("0123456789", Open + 2) == Base.size() - 1)
		{
			Base.erase(Open);
		}

		int Index = 1;
		for (AThing* Thing : World.AllThings)
		{
			const std::string& Other = Thing->Name;
			if (Other.size() > Base.size() + 3 && Other.compare(0, Base.size(), Base) == 0 && Other.compare(Base.size(), 2, " (") == 0 && Other.back() == ')'
				&& Other.find_first_not_of("0123456789", Base.size() + 2) == Other.size() - 1)
			{
				Index = std::max(Index, atoi(Other.c_str() + Base.size() + 2) + 1);
			}
		}

		std::string Candidate = Base + " (" + std::to_string(Index) + ")";
		while (IsNameUsed(Candidate))
			Candidate = Base + " (" + std::to_string(++Index) + ")";
		return Candidate;
	}

	// Adds copies of saved things with new GUIDs and unique names. References between the copied
	// things point at the copies; references to other things are kept.
	static std::vector<AThing*> AddThingCopies(EngineWorld& World, const std::vector<std::string>& States)
	{
		std::unordered_map<u64, u64> GuidRemap;
		std::vector<HGuid> NewGuids;
		for (const std::string& State : States)
		{
			const HGuid NewGuid;
			NewGuids.push_back(NewGuid);

			const nlohmann::json Json = nlohmann::json::parse(State, nullptr, false);
			if (Json.is_object() && Json.contains("1_Guid") && Json["1_Guid"].is_number_unsigned())
				GuidRemap[Json["1_Guid"].get<u64>()] = (u64)NewGuid;
		}

		std::vector<AThing*> Copies;
		for (size_t i = 0; i < States.size(); i++)
		{
			AThing* Copy = World.DeserialiseThingCopy(States[i], NewGuids[i], GuidRemap);
			if (Copy == nullptr)
				continue;

			Copy->Name = MakeUniqueThingName(World, Copy->Name);
			const bool bPrefabInstance = Reflection::Cast<ALevelThing>(Copy) != nullptr;
			World.AddThing(Copy, !bPrefabInstance, true);
			Copies.push_back(Copy);
		}

		World.RefreshThingReferences(); // copies referencing copies added after them
		return Copies;
	}

	static void AddThingCopiesAsStep(HLevelEditorState& Level, EngineWorld& World, const std::vector<std::string>& States, const char* Verb)
	{
		if (States.empty())
			return;

		FlushLevelEdits(Level, World);
		const std::vector<AThing*> Copies = AddThingCopies(World, States);
		Level.SetSelection(Copies);
		RecordThingsCreated(Level, World, Copies, Verb);
	}

	static void CopySelectedThings(HLevelEditorState& Level, EngineWorld& World)
	{
		nlohmann::json States = nlohmann::json::array();
		for (AThing* Thing : GetSavedSelection(Level))
		{
			nlohmann::json State = nlohmann::json::parse(World.SerialiseThing(Thing), nullptr, false);
			if (!State.is_discarded())
				States.push_back(std::move(State));
		}

		if (States.empty())
			return;

		nlohmann::json Clipboard;
		Clipboard[ThingClipboardKey] = std::move(States);
		ImGui::SetClipboardText(Clipboard.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace).c_str());
	}

	static void CutSelectedThings(HLevelEditorState& Level, EngineWorld& World)
	{
		CopySelectedThings(Level, World);
		DeleteSelectedThings(Level, World, "Cut");
	}

	// A cheap check for menus; PasteThings reads the clipboard properly.
	static bool ClipboardMayHoldThings()
	{
		const char* Text = ImGui::GetClipboardText();
		return Text != nullptr && strstr(Text, ThingClipboardKey) != nullptr;
	}

	// Pastes where the things were copied from, so that they line up with what they were next to.
	static void PasteThings(HLevelEditorState& Level, EngineWorld& World)
	{
		const char* Text = ImGui::GetClipboardText();
		if (Text == nullptr)
			return;

		const nlohmann::json Clipboard = nlohmann::json::parse(Text, nullptr, false);
		if (Clipboard.is_discarded() || !Clipboard.is_object())
			return;

		const auto Things = Clipboard.find(ThingClipboardKey);
		if (Things == Clipboard.end() || !Things->is_array())
			return;

		std::vector<std::string> States;
		for (const nlohmann::json& State : *Things)
		{
			if (State.is_object())
				States.push_back(State.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
		}

		AddThingCopiesAsStep(Level, World, States, "Paste");
	}

	// Copies in place, selected instead of the originals.
	static void DuplicateSelectedThings(HLevelEditorState& Level, EngineWorld& World)
	{
		std::vector<std::string> States;
		for (AThing* Thing : GetSavedSelection(Level))
			States.push_back(World.SerialiseThing(Thing));

		AddThingCopiesAsStep(Level, World, States, "Duplicate");
	}

	static void SelectAllThings(HLevelEditorState& Level, EngineWorld& World)
	{
		std::vector<AThing*> Things;
		for (AThing* Thing : World.AllThings)
		{
			if (!Thing->bTransientThing)
				Things.push_back(Thing);
		}
		Level.SetSelection(Things);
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

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Gizmo

	// What a gizmo drag moves: the selected things, except those whose parent moves with them.
	static std::vector<AThing*> GetGizmoMovers(const HLevelEditorState& Level)
	{
		std::vector<AThing*> Movers;
		for (AThing* Thing : Level.Selection)
		{
			bool bParentMoves = false;
			for (AThing* Parent = Thing->Parent; Parent != nullptr && !bParentMoves; Parent = Parent->Parent)
				bParentMoves = Level.IsThingSelected(Parent);
			if (!bParentMoves)
				Movers.push_back(Thing);
		}
		return Movers;
	}

	// Before the drag changes anything: the start matrices, and the states its undo step restores.
	static void BeginGizmoDrag(HLevelEditorState& Level, EngineWorld& World, const Matrix& PrimaryStart)
	{
		Level.GizmoDrag = {};
		Level.GizmoDrag.bActive = true;
		Level.GizmoDrag.PrimaryStart = PrimaryStart;

		std::vector<u64> Keys;
		for (AThing* Thing : GetGizmoMovers(Level))
		{
			Level.GizmoDrag.Movers.push_back({ Thing->StableId, Thing->GetWorldTransform().GetMatrix() });
			if (!Thing->bTransientThing)
				Keys.push_back(Thing->Guid);
		}
		Level.GizmoEdit.Begin(Keys, MakeLevelCapture(World));
	}

	// Gives every moving thing the primary thing's change since the start: the primary thing ends at
	// PrimaryWorld, and the others keep their placement relative to it (rotating and scaling about it).
	static void ApplyGizmoDrag(HLevelEditorState& Level, EngineWorld& World, const Matrix& PrimaryWorld)
	{
		const Matrix Delta = PrimaryWorld * Level.GizmoDrag.PrimaryStart.GetInverted();
		for (const auto& [Id, Start] : Level.GizmoDrag.Movers)
		{
			AThing** ppThing = World.AllThings.IsValid(Id) ? World.AllThings.Get(Id) : nullptr;
			if (ppThing == nullptr || *ppThing == nullptr)
				continue;

			Transform WorldTransform;
			WorldTransform.SetFromMatrix(Delta * Start);
			(*ppThing)->SetWorldTransform(WorldTransform);
			(*ppThing)->OnUiPropertyChange();
		}
	}

	static void DrawSnapToolbar(HLevelEditorState& Level)
	{
		if (ImGui::Button(ICON_FA_MAGNET, Level.bSnap))
			Level.bSnap = !Level.bSnap;
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
			ImGui::SetTooltip("Snap gizmo edits (hold Ctrl while dragging to invert)");
		ImGui::SameLine(0.0f, 0.0f);
		if (ImGui::ArrowButton("##SnapSettings", ImGuiDir_Down))
			ImGui::OpenPopup("SnapSettings");
		if (ImGui::BeginPopup("SnapSettings"))
		{
			ImGui::SetNextItemWidth(120.0f);
			ImGui::DragFloat("Move (m)", &Level.SnapTranslate, 0.01f, 0.001f, 100.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SetNextItemWidth(120.0f);
			ImGui::DragFloat("Rotate (degrees)", &Level.SnapRotate, 0.5f, 0.1f, 180.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SetNextItemWidth(120.0f);
			ImGui::DragFloat("Scale", &Level.SnapScale, 0.01f, 0.001f, 10.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
			ImGui::EndPopup();
		}
		ImGui::SameLine();
	}

	// Click: select only the thing (or nothing). Ctrl+click: add or remove it. Shift+click: add it.
	static void ApplyViewportClick(HLevelEditorState& Level, AThing* Clicked)
	{
		const ImGuiIO& IO = ImGui::GetIO();
		if (Clicked == nullptr)
		{
			if (!IO.KeyCtrl && !IO.KeyShift)
				Level.ClearSelectedThing();
		}
		else if (IO.KeyCtrl)
			Level.ToggleSelectedThing(Clicked);
		else if (IO.KeyShift)
			Level.AddSelectedThing(Clicked);
		else
			Level.SetSelectedThing(Clicked);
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
			DrawSnapToolbar(Level);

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
					AThing* Primary = Level.SelectedThing;
					const Transform CurrentWorldTransform = Primary->GetWorldTransform();

					Vector3 Bounds[2]{
						-Vector3(0.5f),
						+Vector3(0.5f),
					};
					float* BoundsPtr = nullptr;

					if (Reflection::HasParentType<AVolume>(Primary->GetTypeVirtual()) || Level.GizmoOperation == ImGuizmo::OPERATION::BOUNDS)
					{
						// If it's a volume, we enable the volume bounds editor
						BoundsPtr = (float*)&Bounds;
					}

					const bool bSnap = Level.bSnap != ImGui::GetIO().KeyCtrl;
					const float SnapStep = Level.GizmoOperation == ImGuizmo::OPERATION::ROTATE ? Level.SnapRotate
						: Level.GizmoOperation == ImGuizmo::OPERATION::SCALE ? Level.SnapScale : Level.SnapTranslate;
					const float Snap[3] = { SnapStep, SnapStep, SnapStep };
					const float BoundsSnap[3] = { Level.SnapTranslate, Level.SnapTranslate, Level.SnapTranslate };

					Matrix Mat = CurrentWorldTransform.GetMatrix().GetTransposed();
					bool Changed = ImGuizmo::Manipulate(&ViewMatrix.M[0][0], &ProjectionMatrix.M[0][0], Level.GizmoOperation, ImGuizmo::MODE::LOCAL, &Mat.M[0][0],
						nullptr, bSnap ? Snap : nullptr, BoundsPtr, bSnap && BoundsPtr ? BoundsSnap : nullptr);

					const bool bUsingGizmo = ImGuizmo::IsUsing();
					bBlockViewportSelectionByGizmo |= ImGuizmo::IsOver() || bUsingGizmo;

					Changed |= bUsingGizmo;

					if (Changed)
					{
						if (!Level.GizmoDrag.bActive)
							BeginGizmoDrag(Level, World, CurrentWorldTransform.GetMatrix());

						Mat.Transpose();
						ApplyGizmoDrag(Level, World, Mat);
						const std::vector<AThing*> Movers = GetGizmoMovers(Level);
						Level.GizmoEdit.MarkChanged(MakeThingsStepName(GetGizmoStepVerb(Level.GizmoOperation), Movers.empty() ? std::vector<AThing*>{ Primary } : Movers));
					}

					if (!bUsingGizmo)
						Level.GizmoDrag.bActive = false;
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
					ApplyViewportClick(Level, ThingToSelect);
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

	// Returns the thing that was clicked. VisibleOrder receives the drawn things, top to bottom.
	static AThing* DrawThingRecursiveOutliner(EngineWorld& World, HLevelEditorState& Level, AThing* Thing, std::vector<AThing*>& VisibleOrder)
	{
		static ImGuiTreeNodeFlags base_flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick | ImGuiTreeNodeFlags_SpanAvailWidth;

		ImGuiTreeNodeFlags node_flags = base_flags;

		if (Level.IsThingSelected(Thing))
			node_flags |= ImGuiTreeNodeFlags_Selected;
		VisibleOrder.push_back(Thing);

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
				AThing* Clicked = DrawThingRecursiveOutliner(World, Level, Child, VisibleOrder);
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

	// Click: select only the thing. Ctrl+click: add or remove it. Shift+click: select the things from the
	// last clicked one to it (Ctrl+Shift+click: add them).
	static void ApplyOutlinerClick(HLevelEditorState& Level, EngineWorld& World, AThing* Clicked, const std::vector<AThing*>& VisibleOrder)
	{
		const ImGuiIO& IO = ImGui::GetIO();
		AThing** ppAnchor = World.AllThings.IsValid(Level.SelectionAnchorId) ? World.AllThings.Get(Level.SelectionAnchorId) : nullptr;
		const auto AnchorIt = ppAnchor != nullptr ? std::find(VisibleOrder.begin(), VisibleOrder.end(), *ppAnchor) : VisibleOrder.end();
		const auto ClickedIt = std::find(VisibleOrder.begin(), VisibleOrder.end(), Clicked);

		if (IO.KeyShift && AnchorIt != VisibleOrder.end() && ClickedIt != VisibleOrder.end())
		{
			std::vector<AThing*> Range(std::min(AnchorIt, ClickedIt), std::max(AnchorIt, ClickedIt) + 1);
			Range.erase(std::find(Range.begin(), Range.end(), Clicked));
			Range.push_back(Clicked); // the primary thing

			if (!IO.KeyCtrl)
				Level.ClearSelectedThing();
			for (AThing* Thing : Range)
				Level.AddSelectedThing(Thing);
			return;
		}

		if (IO.KeyCtrl)
			Level.ToggleSelectedThing(Clicked);
		else
			Level.SetSelectedThing(Clicked);
		Level.SelectionAnchorId = Clicked->StableId;
	}

	static void DrawThingsOutliner(EngineWorld& World, HEditorState& EditorState, HLevelEditorState& Level)
	{
		Level.bIsOutlinerFocused = false;
		if (ImGui::Begin(EditorUI::ThingsWindow))
		{
			Level.bIsOutlinerFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
			if (Level.bIsOutlinerFocused)
				EditorState.ActiveWorkspace = GLevelWorkspace;

			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
			if (ImGui::Button(ICON_FA_PLUS " Create"))
				ImGui::OpenPopup("CreateThingPopup");
			DrawCreateThingPopup(World, Level);
			ImGui::SameLine();
			ImGui::BeginDisabled(!HasSavedSelection(Level));
			if (ImGui::Button(ICON_FA_PROJECT_DIAGRAM " Duplicate"))
				DuplicateSelectedThings(Level, World);
			ImGui::SameLine();
			if (ImGui::Button(ICON_FA_TRASH " Delete"))
				DeleteSelectedThings(Level, World);
			ImGui::EndDisabled();
			ImGui::PopStyleVar();

			ImGui::Separator();
			ImGui::BeginChild("things_list", ImVec2(0, 0), false);

			AThing* ClickedThing = nullptr;
			std::vector<AThing*> VisibleOrder;
			for (int i = 0; i < World.AllThings.Size(); i++)
			{
				AThing* Thing = World.AllThings.Data()[i];

				// start from parents and go down recursively
				if (Thing->Parent == nullptr)
				{
					AThing* Clicked = DrawThingRecursiveOutliner(World, Level, Thing, VisibleOrder);
					if (Clicked)
						ClickedThing = Clicked;
				}
			}

			if (ClickedThing)
			{
				ApplyOutlinerClick(Level, World, ClickedThing, VisibleOrder);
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
				if (Level.Selection.size() > 1)
					ImGui::TextDisabled("%d things selected: editing the last one selected", (int)Level.Selection.size());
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

		// Visualise meshes on the selected things and all of their descendants.
		for (AThing* Thing : Level.Selection)
			DrawSelectedThingMeshHighlights(World.MainView.DebugRender, Thing);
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
		Editor.bViewportFocused = Level.bIsViewportFocused || Level.bIsOutlinerFocused;
	}

	static std::string GetLevelStatusText(const HLevelEditorState& Level)
	{
		char Speed[64];
		snprintf(Speed, sizeof(Speed), ICON_FA_MOUSE_POINTER " %.1f speed  |  ", Level.CameraSpeed);
		std::string Selected = Level.SelectedThing ? Level.SelectedThing->Name : std::string("Nothing selected");
		if (Level.Selection.size() > 1)
			Selected = std::to_string(Level.Selection.size()) + " selected";
		std::string Status = std::string(Speed) + Selected;
		if (HasUnsavedLevelChanges(Level))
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
		Save.bAllowInTextInput = true;

		// After asking about unsaved changes; opening a level shows it.
		for (HEditorAction* Action : { &New, &Open })
		{
			Action->Execute = [Execute = Action->Execute](HEditorState& Editor, EngineWorld& World)
			{
				ConfirmUnsavedChanges(Editor, World, GLevelWorkspace, [Execute](HEditorState& Editor, EngineWorld& World)
				{
					Execute(Editor, World);
					QueueWorkspaceFocus(Editor, GLevelWorkspace);
				});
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

		// Clipboard and selection. Not during a drag or while typing (text fields keep these keys).
		const HEditorAction::Predicate CanEditSelection = [State](HEditorState&, EngineWorld&) { return HasSavedSelection(*State) && !IsLevelInteractionActive(); };

		HEditorAction Cut = MakeLevelAction(State, "Edit", "Cut", { { SDLK_x, ShortcutCtrl } }, CutSelectedThings);
		Cut.bSeparatorBefore = true;
		Cut.CanExecute = CanEditSelection;
		Actions.push_back(std::move(Cut));

		HEditorAction Copy = MakeLevelAction(State, "Edit", "Copy", { { SDLK_c, ShortcutCtrl } }, CopySelectedThings);
		Copy.CanExecute = [State](HEditorState&, EngineWorld&) { return HasSavedSelection(*State); };
		Actions.push_back(std::move(Copy));

		HEditorAction Paste = MakeLevelAction(State, "Edit", "Paste", { { SDLK_v, ShortcutCtrl } }, PasteThings);
		Paste.CanExecute = [](HEditorState&, EngineWorld&) { return ClipboardMayHoldThings() && !IsLevelInteractionActive(); };
		Actions.push_back(std::move(Paste));

		HEditorAction Duplicate = MakeLevelAction(State, "Edit", "Duplicate", { { SDLK_d, ShortcutCtrl } }, DuplicateSelectedThings);
		Duplicate.CanExecute = CanEditSelection;
		Actions.push_back(std::move(Duplicate));

		HEditorAction Delete = MakeLevelAction(State, "Edit", "Delete", { { SDLK_DELETE, 0 } }, [](HLevelEditorState& Level, EngineWorld& World) { DeleteSelectedThings(Level, World); });
		Delete.Scope = EEditorShortcutScope::Viewport;
		Delete.CanExecute = CanEditSelection;
		Actions.push_back(std::move(Delete));

		HEditorAction SelectAll = MakeLevelAction(State, "Edit", "Select All", { { SDLK_a, ShortcutCtrl } }, SelectAllThings);
		SelectAll.bSeparatorBefore = true;
		Actions.push_back(std::move(SelectAll));

		HEditorAction Deselect = MakeLevelAction(State, "Edit", "Deselect", { { SDLK_ESCAPE, 0 } }, [](HLevelEditorState& Level, EngineWorld&) { Level.ClearSelectedThing(); });
		Deselect.Scope = EEditorShortcutScope::Viewport;
		Deselect.CanExecute = [State](HEditorState&, EngineWorld&) { return State->SelectedThing != nullptr; };
		Actions.push_back(std::move(Deselect));

		HEditorAction Focus = MakeLevelAction(State, "Edit", "Focus Selection", { { SDLK_f, 0 } }, [](HLevelEditorState& Level, EngineWorld&) { Level.FocusOnSelection(Level.ViewportCamera); });
		Focus.Scope = EEditorShortcutScope::Viewport;
		Focus.CanExecute = [State](HEditorState&, EngineWorld&) { return State->SelectedThing != nullptr; };
		Actions.push_back(std::move(Focus));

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
		Level.OpenAsset        = [State](HEditorState& Editor, EngineWorld& World, const std::string& RelativePath)
		{
			const std::filesystem::path Path = std::filesystem::path(GCurrentProject->DataPath) / RelativePath;
			ConfirmUnsavedChanges(Editor, World, GLevelWorkspace, [State, Path](HEditorState&, EngineWorld& World) { OpenLevelForEdit(*State, World, Path); });
			return true;
		};
		Level.DocumentName      = [](HEditorState&, EngineWorld&) { return GCurrentLevelPath.empty() ? std::string("Untitled Level") : std::filesystem::path(GCurrentLevelPath).stem().string(); };
		Level.HasUnsavedChanges = [State](HEditorState&, EngineWorld&) { return HasUnsavedLevelChanges(*State); };
		Level.SaveDocument      = [State](HEditorState&, EngineWorld& World) { return SaveLevel(*State, World); };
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

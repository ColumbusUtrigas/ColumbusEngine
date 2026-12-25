#include "Editor/LevelEditor.h"
#include "Audio/SoundEmitter.h"
#include "Editor/EditorPanels.h"
#include "Editor/EditorViewport.h"
#include "Editor/EditorUndo.h"
#include "Editor/WorldTileFiles.h"

#include "Core/CVar.h"
#include "Core/CommandLine.h"
#include "Editor/CommonUI.h"
#include "Scene/Project.h"
#include "Scene/LevelLightingAsset.h"
#include "Scene/LightmapUVs.h"
#include "Scene/MeshAsset.h"
#include "Scene/ThingsPhysics.h"
#include "Scene/WorldTiles.h"
#include "Graphics/DebugUI.h"
#include "Graphics/RenderGraph.h"
#include "Graphics/RenderPasses/RenderPasses.h"

#include "Input/Input.h"
#include <SDL3/SDL.h>

#include "Lib/imgui/imgui_internal.h"
#include "Lib/imgui/misc/cpp/imgui_stdlib.h"
#include "Lib/ImGuizmo/src/ImGuizmo.h"
#include "Lib/nativefiledialog/src/include/nfd.h"
#include "Lib/json/single_include/nlohmann/json.hpp"

#include <algorithm>
#include <cfloat>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

extern ConsoleVariable<int> CVar_LightmapBakeSamplesPerFrame;

namespace Columbus
{

	static int GLevelWorkspace = -1;

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Play In Editor state (see the Play In Editor section)

	// What the game sees of the editor: the viewport is its window.
	class HEditorGameHost : public IGameHost
	{
	public:
		void RequestQuit() override { bQuitRequested = true; }
		void SetMouseCaptured(bool bCaptured) override { bWantsMouse = bCaptured; }
		bool IsMouseCaptured() const override { return bWantsMouse && bHasInput; }
		iVector2 GetViewSize() const override { return ViewSize; }
		bool HasInputFocus() const override { return bHasInput; }

	public:
		bool bQuitRequested = false; // by the game or Stop: play stops at the next world update
		bool bWantsMouse = false;    // what the game asked for
		bool bHasInput = false;      // the view plays with input: clicked into, and not left since
		iVector2 ViewSize = iVector2(1, 1);
	};

	struct HPlaySession
	{
		std::string Snapshot;        // the level being edited as play started: restored when it stops
		HLevel* PlayLevel = nullptr; // what the snapshot loaded as for the game; its things are the world's
		std::unique_ptr<HEditorGameHost> Host;
		std::unique_ptr<Game> TheGame;

		// Engine state the game may change, put back when it stops
		std::vector<std::pair<std::string, CVarData>> ConsoleVariables;
		HDeferredRenderSettings DeferredSettings;

		// The game's UI, drawn over the view: its context, this frame's view, the input it gets
		DebugUI::OverlayContext* UI = nullptr;
		SPtr<Texture2> GameImage;
		ImVec2 ImagePos;     // where the view is in the window, as last drawn
		ImVec2 ImageSize;
		float WheelY = 0.0f; // since the last UI frame

		bool bFocusView = true; // the view takes the keyboard focus when it is next drawn

		bool bDetached = false; // the view shows the running game through the editor's camera and tools
		bool bPaused = false;   // the game's frames wait; StepFrames of them still play
		int StepFrames = 0;
	};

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
		ImGuizmo::MODE GizmoMode = ImGuizmo::MODE::LOCAL; // moves and rotations along world or the thing's own axes
		std::string ThingsFilter; // Things search

		// Things panel folders (see GetThingFolder) and hierarchy: what is being dragged, a drop to apply
		// once the list is drawn, and the folder whose name is being typed
		std::vector<u64> DraggedThings; // GUIDs
		std::string DraggedFolder;
		struct HFolderDrop
		{
			bool bFolder = false; // DraggedFolder, otherwise DraggedThings
			std::string Target;   // the folder to move into, "" for the root
			u64 AttachTo = 0;     // or the thing to attach DraggedThings to
		};
		std::optional<HFolderDrop> PendingDrop;
		// An asset dropped on Things, placed once the list is drawn (PlaceAsset)
		struct HAssetDrop
		{
			const Reflection::Struct* Type = nullptr;
			std::string Path;
			std::string Folder; // at the top level in this folder
			u64 AttachTo = 0;   // or attached to this thing, at its origin
		};
		std::optional<HAssetDrop> PendingAssetDrop;
		std::string CaptureThumbnailPath; // a saved level whose view the next render captures (CaptureView)
		std::string RenameFolderPath;
		std::string RenameFolderText;
		bool bRenameFolderRequested = false;
		std::string PressedRow; // a row pressed whose click waits for the release (IsRowClickReleased)

		// Gizmo snapping, in increments from where a drag starts. Holding Ctrl while dragging inverts bSnap.
		bool  bSnap = false;
		float SnapTranslate = 0.5f; // metres, also for resizing
		float SnapRotate = 15.0f;   // degrees
		float SnapScale = 0.1f;

		// Play In Editor: the session while the game plays, and a Play waiting for the next world update
		// (from the camera when true)
		std::unique_ptr<HPlaySession> Play;
		std::optional<bool> PendingPlay;
		std::unique_ptr<HChildProcess> Standalone; // the game playing in its own process (Play Standalone)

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

		// The tiles of a level that has them, around the camera (Scene/WorldTiles.h; see "World tiles" below)
		std::unique_ptr<HWorldTiles> Tiles;
		std::unordered_map<u64, HWorldTileFile> TileHomes; // the file each thing in a loaded tile is saved in; of a deleted thing too, until that is saved
		std::unordered_set<u64>      LevelThings;          // the things saved in the level itself
		std::unordered_map<u64, int> ChosenLayers;         // where Properties says a thing goes: a layer, -1 the level itself
		int  NewThingsLayer = 0;                           // the same for new things
		u64  TilesGeneration = 0;                          // of the asset index, when the tiles' files were last looked at
		int  TileShown[3] = { -1, 0, 0 };                  // picked on the map: layer, X, Z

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
		// Owned by the graph, so only valid in the frame that rendered it: see DropStaleRenderTexture
		Texture2* RenderTexture = nullptr;
		bool bRenderTextureFresh = false;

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
	// Not while playing: edits then change the game's world, which is not the document.
	static void BeginLevelEdits(HLevelEditorState& Level, EngineWorld& World)
	{
		Level.ValidateSelectedThing(World);
		const bool bRecording = !Level.History.IsSuspended();
		const bool bEditableThing = bRecording && Level.SelectedThing != nullptr && Level.SelectedThing->IsEditable();
		const HUndoGesture::CaptureFn Capture = MakeLevelCapture(World);
		Level.ThingEdit.Begin(bEditableThing ? std::optional<u64>(Level.SelectedThing->Guid) : std::nullopt, Capture);
		Level.SettingsEdit.Begin(!bRecording || GCurrentLevelPath.empty() ? std::nullopt : std::optional<u64>(LevelSettingsUndoKey), Capture);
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

	// The selected things that can be changed. Prefab children are left out: they come and go with
	// their prefab instance, so they are not deleted, copied or duplicated on their own. So is what a
	// script makes, except for copying (bLocked).
	static std::vector<AThing*> GetSavedSelection(const HLevelEditorState& Level, bool bLocked = false)
	{
		std::vector<AThing*> Things;
		for (AThing* Thing : Level.Selection)
		{
			if (Thing->IsEditable() || (bLocked && !Thing->bTransientThing))
				Things.push_back(Thing);
		}
		return Things;
	}

	static bool HasSavedSelection(const HLevelEditorState& Level, bool bLocked = false)
	{
		return !GetSavedSelection(Level, bLocked).empty();
	}

	static void DeleteSelectedThings(HLevelEditorState& Level, EngineWorld& World, const char* Verb = "Delete")
	{
		const std::vector<AThing*> Things = GetHierarchyRoots(GetSavedSelection(Level));
		if (Things.empty())
			return;

		// Deleting a thing deletes the things attached below it, so the step keeps them all.
		FlushLevelEdits(Level, World);
		HUndoTransaction Step{ MakeThingsStepName(Verb, Things), {} };
		for (AThing* Thing : GetSavedSubtrees(Things))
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
	// Play In Editor
	//
	// The game plays in the editor's own world. Play saves the level being edited as text (the
	// snapshot: unsaved edits included) and reloads the world from it as a game world, so that things
	// create their game state anew (physics, constraints); then the game (HEditorConfig::CreateGame)
	// starts in it. Stop destroys the game and reloads the snapshot as an editor world. Nothing done
	// to the world while playing is kept: the undo history is suspended meanwhile. Selection is kept
	// by GUID across both reloads. Play and Stop happen at the next world update (UpdatePlayWorld).
	//
	// The view: the game's camera; its UI drawn over the view in an overlay context. Input: the view
	// plays with input once clicked into (and from the start), until another window takes the focus
	// or Shift+F1; meanwhile editor shortcuts are off and every event goes to the game. Shift+Esc stops.
	//
	// While playing, F8 detaches: the game keeps running and the view is the editor's again (camera,
	// picking, gizmos, debug drawing), starting where the game's camera was; F8 again returns to the
	// player. F9 pauses (the game's frames wait, and the mouse is the editor's), F10 plays one frame.
	// Changes made while detached are to the game's world, and go with it at Stop.
	//
	// Play Standalone runs the game's own program (HEditorConfig::StandaloneGame) on the snapshot
	// instead, in its own window; Stop closes it.

	static bool IsPlaying(const HLevelEditorState& Level)
	{
		return Level.Play != nullptr;
	}

	// The view shows the game: its camera and UI, input to it
	static bool IsViewingGame(const HLevelEditorState& Level)
	{
		return Level.Play != nullptr && !Level.Play->bDetached;
	}

	static std::vector<u64> GetSelectedGuids(const HLevelEditorState& Level)
	{
		std::vector<u64> Guids;
		for (AThing* Thing : Level.Selection)
			Guids.push_back((u64)Thing->Guid);
		return Guids;
	}

	static void SelectGuids(HLevelEditorState& Level, EngineWorld& World, const std::vector<u64>& Guids)
	{
		std::vector<AThing*> Things;
		for (u64 Guid : Guids)
		{
			if (AThing* Thing = World.FindThingByGuid(Guid))
				Things.push_back(Thing);
		}
		Level.SetSelection(Things);
	}

	static void ResetLevelGestures(HLevelEditorState& Level)
	{
		Level.ThingEdit.Reset();
		Level.GizmoEdit.Reset();
		Level.SettingsEdit.Reset();
		Level.GizmoDrag = {};
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// World tiles
	//
	// The things of a level made of tiles are in many files, loaded around the camera. Tiles with changes
	// stay loaded. Saving writes the changed things (those the history touched) to their tiles' files, made
	// by hand, and loads these tiles again, so that the world is what the files say. What a script makes is
	// locked until someone makes it theirs, which moves it to the file made by hand; the script then leaves
	// it alone. To play without saving, the changed tiles are written next to the snapshot of the level
	// instead, and used from there until it is saved.

	// In Intermediate: where a copy of the level is played from
	static std::filesystem::path GetSnapshotPath(const char* Folder)
	{
		if (!GCurrentProject)
			return {};
		const std::string Name = GCurrentLevelPath.empty() ? std::string("Untitled") : std::filesystem::path(GCurrentLevelPath).stem().string();
		return std::filesystem::path(GCurrentProject->BasePath) / "Intermediate" / Folder / (Name + ".clvl");
	}

	static void ClearSnapshotTiles(const char* SnapshotFolder)
	{
		const std::filesystem::path Path = GetSnapshotPath(SnapshotFolder);
		if (Path.empty())
			return;
		const std::filesystem::path Folder = GetWorldTilesFolder(Path);

		std::vector<std::filesystem::path> Files;
		std::error_code Error;
		for (const auto& Entry : std::filesystem::recursive_directory_iterator(Folder, Error))
		{
			if (Entry.path().extension() == ".clvl" || Entry.path().extension() == ".cfoliage")
				Files.push_back(Entry.path());
		}
		for (const std::filesystem::path& File : Files)
			std::filesystem::remove(File, Error);
	}

	static AThing* GetTopThing(AThing* Thing)
	{
		while (Thing->Parent != nullptr)
			Thing = Thing->Parent;
		return Thing;
	}

	// The layer a thing without a parent is saved in, -1 for the level itself
	static int GetThingLayer(const HLevelEditorState& Level, const AThing* Top)
	{
		const u64 Guid = Top->Guid;
		if (const auto Chosen = Level.ChosenLayers.find(Guid); Chosen != Level.ChosenLayers.end())
			return Chosen->second;
		if (const auto Home = Level.TileHomes.find(Guid); Home != Level.TileHomes.end())
			return Home->second.Layer;
		return Level.LevelThings.contains(Guid) ? -1 : Level.NewThingsLayer;
	}

	// Which things the level itself doesn't save
	static void MarkTileThings(HLevelEditorState& Level, EngineWorld& World)
	{
		for (AThing* Thing : World.AllThings)
		{
			if (!Thing->bTransientThing)
				Thing->bPart = Level.Tiles != nullptr && GetThingLayer(Level, GetTopThing(Thing)) >= 0;
		}
	}

	static void OnEditorTileChange(HLevelEditorState& Level, EngineWorld& World, const HWorldTile& Tile, EWorldTileState Before)
	{
		const std::unordered_set<u64>& Touched = Level.History.GetUnsavedTouched();
		if (Tile.State == EWorldTileState::Visible)
		{
			const std::string& LayerName = Level.Tiles->GetLayers()[Tile.Layer].Name;
			for (const HWorldTile::HPart& Part : Tile.Parts)
			{
				if (Part.Level == nullptr)
					continue;
				HWorldTileFile File{ Tile.Layer, Tile.X, Tile.Z, Part.Source };
				File.Path = GetWorldTilesFolder(GCurrentLevelPath) / LayerName / (MakeWorldTileName(Tile.X, Tile.Z, Part.Source) + ".clvl"); // also when it came from the snapshot's
				for (HStableThingId Id : Part.Level->ThingIds)
				{
					if (!World.AllThings.IsValid(Id))
						continue;
					AThing* Thing = *World.AllThings.Get(Id);
					Thing->bLocked = !Part.Source.empty();
					if (Touched.contains(Thing->Guid)) // where it is saved, not where it is now
					{
						Level.TileHomes.emplace(Thing->Guid, File);
						Level.Tiles->FindTile(Tile.Layer, Tile.X, Tile.Z)->bKept = true;
					}
					else
					{
						Level.TileHomes.insert_or_assign(Thing->Guid, File);
					}
				}
			}
		}
		else if (Tile.State == EWorldTileState::Unloaded && Before >= EWorldTileState::Visible)
		{
			std::erase_if(Level.TileHomes, [&](const auto& Entry)
			{
				const HWorldTileFile& File = Entry.second;
				return File.Layer == Tile.Layer && File.X == Tile.X && File.Z == Tile.Z && !Level.History.GetTouched().contains(Entry.first); // KeepChangedTiles finds it by its home
			});
		}
	}

	// Of everything the history can change, so that an undo finds it
	static void KeepTilesOf(HLevelEditorState& Level, const std::unordered_set<u64>& Guids)
	{
		for (u64 Guid : Guids)
		{
			if (const auto Home = Level.TileHomes.find(Guid); Home != Level.TileHomes.end())
			{
				if (HWorldTile* Tile = Level.Tiles->FindTile(Home->second.Layer, Home->second.X, Home->second.Z))
					Tile->bKept = true;
			}
		}
	}

	static void KeepChangedTiles(HLevelEditorState& Level) { KeepTilesOf(Level, Level.History.GetTouched()); }

	static void RememberLevelThings(HLevelEditorState& Level, EngineWorld& World)
	{
		Level.LevelThings.clear();
		for (AThing* Thing : World.AllThings)
		{
			if (!Thing->bTransientThing && !Thing->bPart)
				Level.LevelThings.insert(Thing->Guid);
		}
	}

	static void CloseTiles(HLevelEditorState& Level)
	{
		Level.Tiles.reset();
		Level.TileHomes.clear();
		Level.ChosenLayers.clear();
		Level.LevelThings.clear();
		Level.TileShown[0] = -1;
	}

	// For the open level, if it has any
	static void OpenTiles(HLevelEditorState& Level, EngineWorld& World)
	{
		CloseTiles(Level);
		const HLevel* Document = GCurrentLevelDocument;
		if (Document == nullptr || Document->TileLayers.empty() || GCurrentLevelPath.empty())
			return;

		RememberLevelThings(Level, World);
		ClearSnapshotTiles("Play");
		Level.NewThingsLayer = 0;
		Level.Tiles = std::make_unique<HWorldTiles>(World, GCurrentLevelPath, Document->TileLayers, GetWorldTilesFolder(GetSnapshotPath("Play")));
		Level.Tiles->bAlwaysPhysics = true; // the view picks things by their bodies
		Level.Tiles->OnStateChange = [&Level, &World](const HWorldTile& Tile, EWorldTileState Before) { OnEditorTileChange(Level, World, Tile, Before); };
		Level.Tiles->LoadNow(Level.ViewportCamera.Pos);
	}

	static void CollectMeshBounds(AThing* Thing, std::unordered_map<std::string, Box>& Bounds)
	{
		if (AMeshInstance* Mesh = Reflection::Cast<AMeshInstance>(Thing); Mesh != nullptr && Mesh->Mesh.IsValid())
			Bounds[Mesh->Mesh.Path] = Mesh->Mesh->BoundingBox;
		for (AThing* Child : Thing->Children)
			CollectMeshBounds(Child, Bounds);
	}

	// The changes since the last save, to the level's tile files or, with Folder, to that one. False, logged,
	// when it couldn't.
	static bool WriteTileChanges(HLevelEditorState& Level, EngineWorld& World, const std::filesystem::path& Folder)
	{
		Editor::HWorldTileFiles::HEdits Edits;
		Edits.Folder = Folder;
		std::set<std::filesystem::path> Files;
		const auto AddHome = [&](u64 Guid)
		{
			const auto Home = Level.TileHomes.find(Guid);
			if (Home != Level.TileHomes.end() && Files.insert(Home->second.Path).second)
				Edits.Files.push_back(Home->second);
			return Home != Level.TileHomes.end();
		};

		std::vector<AThing*> Tops;
		for (u64 Guid : Level.History.GetUnsavedTouched())
		{
			if (Guid == LevelSettingsUndoKey)
				continue;
			const bool bHadHome = AddHome(Guid);
			AThing* Thing = World.FindThingByGuid(Guid);
			if (Thing == nullptr)
			{
				if (bHadHome)
					Edits.Removed.push_back(Guid);
				continue;
			}
			AThing* Top = GetTopThing(Thing);
			if (std::find(Tops.begin(), Tops.end(), Top) == Tops.end())
				Tops.push_back(Top);
		}

		std::unordered_map<std::string, Box> Bounds;
		for (AThing* Top : Tops)
		{
			const int Layer = GetThingLayer(Level, Top);
			for (AThing* Thing : GetSavedSubtrees({ Top }))
			{
				const bool bHadHome = AddHome(Thing->Guid);
				if (Layer < 0)
				{
					if (bHadHome)
						Edits.Removed.push_back(Thing->Guid); // it is the level's now
					continue;
				}
				Edits.Things.push_back(nlohmann::json::parse(World.SerialiseThing(Thing), nullptr, false));
				if (const AFoliageVolume* Volume = Reflection::Cast<AFoliageVolume>(Thing))
					Edits.MapOffsets[Thing->Guid] = Volume->HeightmapOffset;
			}
			if (Layer < 0)
				continue;
			CollectMeshBounds(Top, Bounds);
			if (Layer != 0 || Level.TileHomes.contains(Top->Guid) || Level.ChosenLayers.contains(Top->Guid))
				Edits.Layers[Top->Guid] = Layer; // else larger things find larger tiles
		}
		if (Edits.Things.empty() && Edits.Removed.empty())
			return true;

		const std::string& DataPath = GCurrentProject->DataPath;
		Editor::HWorldTileFiles TileFiles(DataPath, [&Bounds, &DataPath](const std::string& Path, Box& Out)
		{
			auto It = Bounds.find(Path);
			if (It == Bounds.end())
			{
				const std::unique_ptr<Mesh2> Mesh(LoadMeshAssetFromFile((std::filesystem::path(DataPath) / Path).string().c_str()));
				if (Mesh == nullptr)
					return false;
				It = Bounds.emplace(Path, Mesh->BoundingBox).first;
			}
			Out = It->second;
			return true;
		});
		nlohmann::json Report;
		if (!TileFiles.Open(GCurrentLevelPath) || !TileFiles.ApplyEdits(Edits, Report))
		{
			Log::Error("World tiles: %s", TileFiles.GetError().c_str());
			return false;
		}
		Log::Message("World tiles: %zu things written, %zu removed", Edits.Things.size(), Edits.Removed.size());
		return true;
	}

	// After saving: the world as the files have it now. Changed has the things that were written.
	static void ReloadSavedTiles(HLevelEditorState& Level, EngineWorld& World, const std::unordered_set<u64>& Changed, const std::vector<u64>& Selected)
	{
		HAssetKeepAlive KeepAssets;
		// What is the level's now stays when its tile goes
		const auto IsLevelThing = [&](HStableThingId Id) { return World.AllThings.IsValid(Id) && !(*World.AllThings.Get(Id))->bPart; };
		for (const auto& Tile : Level.Tiles->GetTiles())
		{
			for (HWorldTile::HPart& Part : Tile->Parts)
			{
				if (Part.Level != nullptr)
					std::erase_if(Part.Level->ThingIds, IsLevelThing);
			}
			if (Tile->bKept)
			{
				Level.Tiles->Unload(*Tile);
				Tile->bKept = false;
			}
		}
		// Those that weren't in a tile: new ones, and those an undo made again
		for (u64 Guid : Changed)
		{
			AThing* Thing = Guid != LevelSettingsUndoKey ? World.FindThingByGuid(Guid) : nullptr;
			if (Thing != nullptr && Thing->bPart)
				World.DeleteThing(GetTopThing(Thing)->StableId);
			Level.TileHomes.erase(Guid);
		}
		RememberLevelThings(Level, World);
		Level.ChosenLayers.clear();
		ClearSnapshotTiles("Play");
		Level.Tiles->Refresh();
		Level.Tiles->LoadNow(Level.ViewportCamera.Pos);
		KeepChangedTiles(Level);
		World.RefreshThingReferences();
		SelectGuids(Level, World, Selected);
	}

	// After scripts or others wrote files: loads the tiles they changed again. Not those with changes that
	// aren't saved, which join the new files when they are.
	static void RefreshTiles(HLevelEditorState& Level, EngineWorld& World)
	{
		HAssetKeepAlive KeepAssets;
		const std::vector<u64> Selected = GetSelectedGuids(Level);
		for (const auto& Tile : Level.Tiles->GetTiles())
			Tile->bKept = false;
		KeepTilesOf(Level, Level.History.GetUnsavedTouched());
		Level.Tiles->Refresh();
		KeepChangedTiles(Level);
		Level.Tiles->LoadNow(Level.ViewportCamera.Pos);
		World.RefreshThingReferences();
		Level.ValidateSelectedThing(World);
		if (GetSelectedGuids(Level) != Selected)
			SelectGuids(Level, World, Selected);
	}

	// For what a script made: it is saved with what is made by hand from now on
	static void MakeSelectionMine(HLevelEditorState& Level)
	{
		for (AThing* Selected : GetSavedSelection(Level, true))
		{
			const auto Unlock = [&](const auto& Self, AThing* Thing) -> void
			{
				if (Thing->bTransientThing)
					return;
				Thing->bLocked = false;
				Level.History.Touch(Thing->Guid);
				for (AThing* Child : Thing->Children)
					Self(Self, Child);
			};
			if (Selected->bLocked)
				Unlock(Unlock, GetTopThing(Selected));
		}
	}

	// Every frame while not playing
	static void UpdateTiles(HEditorState& Editor, HLevelEditorState& Level, EngineWorld& World)
	{
		if (Level.Tiles == nullptr || IsPlaying(Level))
			return;
		if (GCurrentLevelDocument != nullptr)
			Level.Tiles->SetLayers(GCurrentLevelDocument->TileLayers);
		KeepChangedTiles(Level);

		// The asset index notices files that scripts and others write
		const u64 Generation = Editor.AssetIndexer.GetStatus().Generation;
		if (Level.TilesGeneration != Generation && !IsLevelInteractionActive())
		{
			Level.TilesGeneration = Generation;
			FlushLevelEdits(Level, World);
			RefreshTiles(Level, World);
		}
		Level.Tiles->Update(Level.ViewportCamera.Pos);
	}

	// In Properties: where the thing is saved
	static void DrawThingTileProperties(EngineWorld& World, HLevelEditorState& Level, AThing* Thing)
	{
		if (Level.Tiles == nullptr || IsPlaying(Level) || Thing->bTransientThing)
			return;

		ImGui::PushID("ThingTile");
		const auto Home = Level.TileHomes.find(Thing->Guid);
		if (Thing->bLocked)
		{
			Editor::TextFaint(ICON_LOCK " Made by %s", Home != Level.TileHomes.end() ? Home->second.Source.c_str() : "a script");
			ImGui::SameLine();
			if (ImGui::SmallButton("Make Mine"))
				MakeSelectionMine(Level);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Saves the selected things with what is made by hand, to change them here.\nThe script leaves them alone from then on. It can't be undone.");
		}
		else if (Thing->Parent == nullptr)
		{
			const std::vector<HWorldTileLayer>& Layers = Level.Tiles->GetLayers();
			const int Now = GetThingLayer(Level, Thing);
			ImGui::SetNextItemWidth(160.0f);
			if (ImGui::BeginCombo("Saved In", Now < 0 ? "The level itself" : Layers[Now].Name.c_str()))
			{
				for (int Layer = -1; Layer < (int)Layers.size(); Layer++)
				{
					ImGui::PushID(Layer);
					if (ImGui::Selectable(Layer < 0 ? "The level itself" : Layers[Layer].Name.c_str(), Layer == Now) && Layer != Now)
					{
						Level.ChosenLayers[Thing->Guid] = Layer;
						Level.History.Touch(Thing->Guid);
					}
					ImGui::PopID();
				}
				ImGui::EndCombo();
			}
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("A tile layer: loaded when the viewer is near. The level itself: always there.");
		}
		ImGui::PopID();
	}

	static void DrawTilesWindow(EngineWorld& World, HLevelEditorState& Level)
	{
		// While playing, the game's
		HWorldTiles* Tiles = IsPlaying(Level) ? Level.Play->TheGame->GetWorldTiles() : Level.Tiles.get();
		if (Tiles == nullptr)
			return;

		if (const ImGuiWindow* Assets = ImGui::FindWindowByName(EditorUI::AssetsWindow); Assets != nullptr && Assets->DockId != 0)
			ImGui::SetNextWindowDockID(Assets->DockId, ImGuiCond_FirstUseEver);
		if (ImGui::Begin(EditorUI::TilesWindow, nullptr, ImGuiWindowFlags_NoFocusOnAppearing))
		{
			if (!IsPlaying(Level) && GCurrentLevelDocument != nullptr)
			{
				const std::vector<HWorldTileLayer>& Layers = Tiles->GetLayers();
				ImGui::SetNextItemWidth(160.0f);
				if (ImGui::BeginCombo("New Things Go To", Level.NewThingsLayer < 0 ? "The level itself" : Layers[Level.NewThingsLayer].Name.c_str()))
				{
					for (int Layer = -1; Layer < (int)Layers.size(); Layer++)
					{
						ImGui::PushID(Layer);
						if (ImGui::Selectable(Layer < 0 ? "The level itself" : Layers[Layer].Name.c_str(), Layer == Level.NewThingsLayer))
							Level.NewThingsLayer = Layer;
						ImGui::PopID();
					}
					ImGui::EndCombo();
				}
				if (ImGui::TreeNode("Layers"))
				{
					for (size_t i = 0; i < GCurrentLevelDocument->TileLayers.size(); i++)
					{
						HWorldTileLayer& Layer = GCurrentLevelDocument->TileLayers[i];
						ImGui::PushID((int)i);
						ImGui::SeparatorText(Layer.Name.c_str());
						Editor::TextFaint("%.0f m tiles", Layer.TileSize);
						if (Editor::Reflection_EditStructContents((char*)&Layer, Reflection::FindStruct<HWorldTileLayer>()))
							Level.SettingsEdit.MarkChanged("Edit Tile Layers");
						ImGui::PopID();
					}
					ImGui::TreePop();
				}
			}

			if (const HWorldTile* Shown = Level.TileShown[0] >= 0 ? Tiles->FindTile(Level.TileShown[0], Level.TileShown[1], Level.TileShown[2]) : nullptr)
			{
				HWorldTile* Tile = Tiles->FindTile(Shown->Layer, Shown->X, Shown->Z);
				ImGui::AlignTextToFramePadding();
				ImGui::Text("%s %d_%d", Tiles->GetLayers()[Tile->Layer].Name.c_str(), Tile->X, Tile->Z);
				ImGui::SameLine();
				ImGui::Checkbox("Pinned", &Tile->bPinned);
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("Stays loaded, however far the camera is");
				ImGui::SameLine();
				Editor::TextFaint("%s%s", GetWorldTileStateName(Tile->State), Tile->bKept ? ", stays while it has changes to undo" : "");
			}
			else
			{
				ImGui::AlignTextToFramePadding();
				Editor::TextFaint("Click a tile to pin it, double-click to go there, drag to look around");
			}

			HWorldTile* Clicked = nullptr;
			std::optional<Vector3> GoTo;
			Tiles->DrawDebugMap(&Clicked, &GoTo);
			if (Clicked != nullptr)
			{
				Level.TileShown[0] = Clicked->Layer;
				Level.TileShown[1] = Clicked->X;
				Level.TileShown[2] = Clicked->Z;
			}
			if (GoTo && !IsPlaying(Level))
				Level.ViewportCamera.Pos = *GoTo;
		}
		ImGui::End();
	}

	// In Intermediate/Play: a copy of what is being played, should the game take the editor down, and
	// what Play Standalone loads. Returns its path, empty when it could not be written.
	static std::filesystem::path WritePlaySnapshot(const std::string& Snapshot, const char* Folder = "Play")
	{
		const std::filesystem::path Path = GetSnapshotPath(Folder);
		if (Path.empty())
			return {};
		std::error_code Error;
		std::filesystem::create_directories(Path.parent_path(), Error);
		std::ofstream Stream(Path, std::ios::binary);
		Stream << Snapshot;
		return Stream.good() ? Path : std::filesystem::path();
	}

	static void StartPlay(HLevelEditorState& Level, EngineWorld& World, bool bFromViewportCamera)
	{
		const GameFactory& CreateGame = GetEditorConfig().CreateGame;
		if (IsPlaying(Level) || Level.Standalone)
			return;
		if (!CreateGame)
		{
			Log::Error("Play: the editor has no game (HEditorConfig::CreateGame)");
			return;
		}
		if (World.LightingBake.IsActive())
		{
			Log::Error("Play: not while lighting is baking");
			return;
		}

		FlushLevelEdits(Level, World);
		const std::vector<u64> Selected = GetSelectedGuids(Level);
		HLevel* Document = EnsureCurrentLevelDocument();
		const char* Path = GCurrentLevelPath.empty() ? nullptr : GCurrentLevelPath.c_str();

		auto Play = std::make_unique<HPlaySession>();
		if (Level.Tiles != nullptr)
		{
			MarkTileThings(Level, World);
			ClearSnapshotTiles("Play");
			if (!WriteTileChanges(Level, World, GetWorldTilesFolder(GetSnapshotPath("Play"))))
				return;
			Document->TilesOf = GCurrentLevelPath;
		}
		Play->Snapshot = World.SaveWorldLevelToString(Document->LightingData, Document);
		Document->TilesOf.clear();
		const std::filesystem::path SnapshotPath = WritePlaySnapshot(Play->Snapshot);
		for (const char* Name : ConsoleVariableSystem::GetConsoleVariableList())
		{
			if (const CVarData* Data = ConsoleVariableSystem::GetConsoleVariable(Name))
				Play->ConsoleVariables.push_back({ Name, *Data });
		}
		Play->DeferredSettings = World.MainView.DeferredSettings;

		ResetLevelGestures(Level);
		Level.History.SetSuspended(true);
		Level.bPathTracing = false; // the game's UI is drawn over the rasterised view

		World.Device->QueueWaitIdle();
		HAssetKeepAlive KeepAssets; // the game needs mostly the same
		if (Level.Tiles != nullptr)
			Level.Tiles->UnloadAll(); // it loads its own
		Play->PlayLevel = World.ReloadLevel(Play->Snapshot, EWorldType::Game, Path);
		SelectGuids(Level, World, Selected);

		Play->Host = std::make_unique<HEditorGameHost>();
		Play->Host->ViewSize = World.MainView.OutputSize;
		Play->Host->bHasInput = true;
		GetInput().LoadProject(); // as saved in the Input workspace
		GetInput().Reset();
		Play->TheGame = CreateGame(World, *Play->Host);

		HGameStart Start;
		Start.bLevelLoaded = true;
		Start.LoadedLevel = Play->PlayLevel;
		Start.LoadedLevelPath = SnapshotPath.string();
		Start.bInEditor = true;
		if (bFromViewportCamera)
			Start.Spawn = HGameSpawn{ Level.ViewportCamera.Pos, Level.ViewportCamera.Rot };

		Level.Play = std::move(Play);
		Level.Play->TheGame->Start(Start);
		Log::Message("Play started%s", bFromViewportCamera ? " from the camera" : "");
	}

	// bRestoreWorld false: at shutdown, the world is left as the game left it.
	// The window whose mouse Play captures (relative mouse mode is per window)
	static SDL_Window* GPlayMouseWindow = nullptr;

	static void StopPlay(HLevelEditorState& Level, EngineWorld& World, bool bRestoreWorld = true)
	{
		if (!IsPlaying(Level))
			return;

		std::unique_ptr<HPlaySession> Play = std::move(Level.Play);
		const std::vector<u64> Selected = GetSelectedGuids(Level);

		World.Device->QueueWaitIdle();
		HAssetKeepAlive KeepAssets; // the editor needs mostly the same
		Play->TheGame.reset();
		Play->Host.reset();
		GetInput().Reset(); // what the game left shaking stops
		Play->GameImage.reset();
		DebugUI::DestroyOverlay(Play->UI);
		Play->UI = nullptr;
		if (GPlayMouseWindow != nullptr)
			SDL_SetWindowRelativeMouseMode(GPlayMouseWindow, false);

		for (const auto& [Name, Saved] : Play->ConsoleVariables)
		{
			if (CVarData* Data = ConsoleVariableSystem::GetConsoleVariable(Name.c_str()))
			{
				Data->Bool = Saved.Bool;
				Data->Int = Saved.Int;
				Data->Float = Saved.Float;
			}
		}
		World.MainView.DeferredSettings = Play->DeferredSettings;

		if (bRestoreWorld)
		{
			const char* Path = GCurrentLevelPath.empty() ? nullptr : GCurrentLevelPath.c_str();
			if (HLevel* Restored = World.ReloadLevel(Play->Snapshot, EWorldType::Editor, Path))
			{
				EnsureCurrentLevelDocument()->Things   = std::move(Restored->Things);
				EnsureCurrentLevelDocument()->ThingIds = std::move(Restored->ThingIds);
				delete Restored;
			}
			if (Level.Tiles != nullptr)
			{
				for (const auto& Tile : Level.Tiles->GetTiles())
					Tile->bKept = false;
				Level.Tiles->Refresh(); // the changed ones from next to the snapshot
				KeepChangedTiles(Level);
				Level.Tiles->LoadNow(Level.ViewportCamera.Pos);
				World.RefreshThingReferences();
			}
		}
		else
		{
			World.WorldType = EWorldType::Editor;
		}
		delete Play->PlayLevel; // its things were the world's, deleted with it

		Level.History.SetSuspended(false);
		ResetLevelGestures(Level);
		SelectGuids(Level, World, Selected);
		Log::Message("Play stopped");
	}

	// Detached: the editor's camera starts where the game's is. Back: the game has the input, unless paused.
	static void SetPlayDetached(HLevelEditorState& Level, bool bDetached)
	{
		HPlaySession& Play = *Level.Play;
		if (Play.bDetached == bDetached)
			return;

		Play.bDetached = bDetached;
		ResetLevelGestures(Level);
		if (bDetached)
		{
			const HGameView View = Play.TheGame->GetView();
			Level.ViewportCamera.Pos = View.Position;
			Level.ViewportCamera.Rot = View.Rotation;
			Level.CameraTargetRot = View.Rotation;
			Play.Host->bHasInput = false;
		}
		else
		{
			Play.Host->bHasInput = !Play.bPaused;
			Play.bFocusView = true;
		}
	}

	// Paused, the mouse is the editor's; resumed in the game's view, the game has the input again.
	static void SetPlayPaused(HLevelEditorState& Level, bool bPaused)
	{
		HPlaySession& Play = *Level.Play;
		Play.bPaused = bPaused;
		Play.StepFrames = 0;
		if (bPaused)
		{
			Play.Host->bHasInput = false;
		}
		else if (!Play.bDetached)
		{
			Play.Host->bHasInput = true;
			Play.bFocusView = true;
		}
	}

	// Pauses if running, then plays one frame.
	static void StepPlayFrame(HLevelEditorState& Level)
	{
		if (!Level.Play->bPaused)
			SetPlayPaused(Level, true);
		Level.Play->StepFrames++;
	}

	// HEditorConfig::StandaloneGame beside the editor's own program; empty when there is none.
	static std::filesystem::path GetStandaloneGamePath()
	{
		const std::string& Name = GetEditorConfig().StandaloneGame;
		if (Name.empty())
			return {};

		const char* Base = SDL_GetBasePath(); // owned by SDL
		std::filesystem::path Path = Base != nullptr ? std::filesystem::u8path(Base) : std::filesystem::path();
		Path /= Name;
	#if defined(_WIN32)
		Path += ".exe";
	#endif
		return Path;
	}

	// The game's own program on the snapshot (unsaved edits included), from the player spawn or the camera.
	static void StartStandalone(HLevelEditorState& Level, EngineWorld& World, bool bFromViewportCamera)
	{
		if (IsPlaying(Level) || Level.Standalone || !GCurrentProject)
			return;

		const std::filesystem::path Program = GetStandaloneGamePath();
		std::error_code Error;
		if (Program.empty() || !std::filesystem::exists(Program, Error))
		{
			Log::Error("Play Standalone: no game program at '%s' (HEditorConfig::StandaloneGame)", Program.string().c_str());
			return;
		}

		FlushLevelEdits(Level, World);
		HLevel* Document = EnsureCurrentLevelDocument();
		if (Level.Tiles != nullptr)
		{
			MarkTileThings(Level, World);
			ClearSnapshotTiles("Standalone");
			if (!WriteTileChanges(Level, World, GetWorldTilesFolder(GetSnapshotPath("Standalone"))))
				return;
			Document->TilesOf = GCurrentLevelPath;
		}
		const std::string Text = World.SaveWorldLevelToString(Document->LightingData, Document);
		Document->TilesOf.clear();
		const std::filesystem::path Snapshot = WritePlaySnapshot(Text, "Standalone");
		if (Snapshot.empty())
		{
			Log::Error("Play Standalone: could not write the level to Intermediate/Standalone");
			return;
		}

		std::vector<std::string> Arguments = {
			"-project=" + std::filesystem::path(GCurrentProject->BasePath).string(),
			"-level=" + Snapshot.string(),
		};
		if (bFromViewportCamera)
		{
			const Vector3 Pos = Level.ViewportCamera.Pos;
			const Vector3 Rot = Level.ViewportCamera.Rot;
			char Spawn[192];
			snprintf(Spawn, sizeof(Spawn), "-spawn=%g,%g,%g,%g,%g", Pos.X, Pos.Y, Pos.Z, Rot.X, Rot.Y);
			Arguments.push_back(Spawn);
		}

		auto Process = std::make_unique<HChildProcess>();
		if (!Process->Start(Program.string(), Arguments, Program.parent_path().string()))
		{
			Log::Error("Play Standalone: '%s' did not start", Program.string().c_str());
			return;
		}
		Level.Standalone = std::move(Process);
		Log::Message("Play Standalone started%s", bFromViewportCamera ? " from the camera" : "");
	}

	static void StopStandalone(HLevelEditorState& Level)
	{
		if (!Level.Standalone)
			return;
		Level.Standalone->Stop();
		Level.Standalone.reset();
		Log::Message("Play Standalone stopped");
	}

	// Every frame: notices the standalone game closing by itself.
	static void UpdateStandalone(HLevelEditorState& Level)
	{
		if (Level.Standalone && !Level.Standalone->IsRunning())
		{
			Level.Standalone.reset();
			Log::Message("Play Standalone: the game closed");
		}
	}

	// Every frame, instead of the shell's world update while playing: Play and Stop, then the game's frame.
	// Another workspace in front: the game waits.
	static bool UpdatePlayWorld(HEditorState& Editor, HLevelEditorState& Level, EngineWorld& World)
	{
		if (Level.PendingPlay)
		{
			const bool bFromCamera = *Level.PendingPlay;
			Level.PendingPlay.reset();
			StartPlay(Level, World, bFromCamera);
		}

		if (!IsPlaying(Level))
			return false;

		HPlaySession& Play = *Level.Play;
		if (Play.Host->bQuitRequested)
		{
			StopPlay(Level, World);
			return false;
		}

		if (Editor.ActiveWorkspace != GLevelWorkspace)
			return true;

		Play.Host->ViewSize = World.MainView.OutputSize;
		if (Play.bPaused)
		{
			if (Play.StepFrames == 0)
			{
				World.UpdateRenderStates(); // what is moved while paused and detached
				return true;
			}
			Play.StepFrames--;
			UpdateGameFrame(*Play.TheGame, 1.0f / 60.0f);
			return true;
		}

		UpdateGameFrame(*Play.TheGame, Math::Min(Editor.DeltaTime, 0.1f));
		return true;
	}

	// The game has the input only while the level workspace is in front and its view is shown, running;
	// the mouse is captured while it has the input and asks for it.
	static void ApplyPlayInput(HEditorState& Editor, HLevelEditorState& Level)
	{
		if (!IsPlaying(Level))
		{
			Editor.bGameHasInput = false;
			return;
		}

		HEditorGameHost& Host = *Level.Play->Host;
		if (Editor.ActiveWorkspace != GLevelWorkspace || Level.Play->bDetached || Level.Play->bPaused)
			Host.bHasInput = false;
		Editor.bGameHasInput = Host.bHasInput;
		GPlayMouseWindow = Editor.Window->Window;
		SDL_SetWindowRelativeMouseMode(GPlayMouseWindow, Host.IsMouseCaptured());
	}

	// Events while the view plays with input: Shift+Esc stops, Shift+F1 frees the input, F8 F9 F10 as
	// their actions (whose shortcuts are off meanwhile).
	static void ProcessPlayEvent(HLevelEditorState& Level, const SDL_Event& Event)
	{
		HPlaySession& Play = *Level.Play;
		if (!Play.Host->bHasInput)
			return;

		if (Event.type == SDL_EVENT_KEY_DOWN && Event.key.repeat == 0 && (Event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_SHIFT | SDL_KMOD_ALT)) == 0)
		{
			switch (Event.key.key)
			{
			case SDLK_F8:  SetPlayDetached(Level, true); return;
			case SDLK_F9:  SetPlayPaused(Level, true); return;
			case SDLK_F10: StepPlayFrame(Level); return;
			default: break;
			}

			// The console: the game gives up the keyboard to the Log panel's line
			if (Event.key.scancode == SDL_SCANCODE_GRAVE)
			{
				Play.Host->bHasInput = false;
				FocusEditorConsole();
				return;
			}
		}

		if (Event.type == SDL_EVENT_KEY_DOWN && Event.key.repeat == 0 && (Event.key.mod & SDL_KMOD_SHIFT) != 0)
		{
			if (Event.key.key == SDLK_ESCAPE)
			{
				Play.Host->bQuitRequested = true;
				return;
			}
			if (Event.key.key == SDLK_F1)
			{
				Play.Host->bHasInput = false;
				return;
			}
		}

		// The game reads its input through Input, which the shell feeds every event
		if (Event.type == SDL_EVENT_MOUSE_WHEEL)
			Play.WheelY += (float)Event.wheel.y;
	}

	// After the main graph: the game's UI over this frame's view.
	static VkSemaphore RenderPlayUI(HEditorState& Editor, HLevelEditorState& Level, VkSemaphore WaitSemaphore)
	{
		if (!IsPlaying(Level) || Level.Play->GameImage == nullptr)
			return WaitSemaphore;

		HPlaySession& Play = *Level.Play;
		if (Play.UI == nullptr)
			Play.UI = DebugUI::CreateOverlay(Editor.Window);

		DebugUI::OverlayInput Input;
		Input.DeltaTime = Editor.DeltaTime;
		Input.WheelY = Play.WheelY;
		Play.WheelY = 0.0f;
		if (Play.Host->bHasInput && !Play.Host->IsMouseCaptured())
		{
			float X = 0.0f, Y = 0.0f;
			const SDL_MouseButtonFlags Buttons = SDL_GetMouseState(&X, &Y);
			Input.MousePos = Vector2(X - Play.ImagePos.x, Y - Play.ImagePos.y);
			Input.bMouseValid = Input.MousePos.X >= 0.0f && Input.MousePos.Y >= 0.0f
				&& Input.MousePos.X < Play.ImageSize.x && Input.MousePos.Y < Play.ImageSize.y;
			Input.MouseDown[0] = (Buttons & SDL_BUTTON_MASK(SDL_BUTTON_LEFT)) != 0;
			Input.MouseDown[1] = (Buttons & SDL_BUTTON_MASK(SDL_BUTTON_RIGHT)) != 0;
			Input.MouseDown[2] = (Buttons & SDL_BUTTON_MASK(SDL_BUTTON_MIDDLE)) != 0;
		}

		const TextureDesc2& Desc = Play.GameImage->GetDesc();
		DebugUI::BeginOverlayFrame(Play.UI, iVector2((int)Desc.Width, (int)Desc.Height), Input);
		Play.TheGame->DrawUI();
		const DebugUI::RenderResult Result = DebugUI::RenderOverlayFrame(Play.UI, WaitSemaphore, Play.GameImage);
		Play.GameImage.reset();
		return Result.FinishSemaphore;
	}

	// Over the top of the view: Play, Play from the camera and Play Standalone; while playing Stop,
	// Pause, Step, Detach and how input works.
	static void DrawPlayControls(HLevelEditorState& Level, EngineWorld& World, const ImVec2& Anchor)
	{
		if (Editor::BeginOverlayPanel("##ViewportPlay", Anchor, ImVec2(0.5f, 0.0f)))
		{
			if (Level.Standalone)
			{
				if (Editor::IconButton("##StopStandalone", ICON_SQUARE, "Close the standalone game (Shift+Esc)", true))
					StopStandalone(Level);
				ImGui::SameLine();
				ImGui::AlignTextToFramePadding();
				Editor::TextFaint("Playing in its own window");
			}
			else if (!IsPlaying(Level))
			{
				const HEditorConfig& Config = GetEditorConfig();
				const bool bBusy = World.LightingBake.IsActive() || Level.PendingPlay.has_value();
				ImGui::BeginDisabled(!Config.CreateGame || bBusy);
				if (Editor::IconButton("##Play", ICON_PLAY, "Play from the player spawn (Alt+P)"))
					Level.PendingPlay = false;
				ImGui::SameLine();
				if (Editor::IconButton("##PlayHere", ICON_CROSSHAIR, "Play from the camera (Alt+Shift+P)"))
					Level.PendingPlay = true;
				ImGui::EndDisabled();
				ImGui::SameLine();
				ImGui::BeginDisabled(Config.StandaloneGame.empty() || bBusy);
				if (Editor::IconButton("##PlayStandalone", ICON_EXTERNAL, "Play in the game's own window, from the player spawn (Ctrl+Alt+P)"))
					StartStandalone(Level, World, false);
				ImGui::EndDisabled();
			}
			else
			{
				HPlaySession& Play = *Level.Play;
				if (Editor::IconButton("##Stop", ICON_SQUARE, "Stop (Shift+Esc)", true))
					Play.Host->bQuitRequested = true;
				ImGui::SameLine();
				if (Editor::IconButton("##Pause", Play.bPaused ? ICON_PLAY : ICON_PAUSE, Play.bPaused ? "Resume (F9)" : "Pause (F9)", Play.bPaused))
					SetPlayPaused(Level, !Play.bPaused);
				ImGui::SameLine();
				if (Editor::IconButton("##Step", ICON_STEP_FORWARD, "Play one frame (F10)"))
					StepPlayFrame(Level);
				ImGui::SameLine();
				if (Editor::IconButton("##Detach", ICON_VIDEO, Play.bDetached ? "Return to the player (F8)" : "Detach: the editor's camera and tools in the running game (F8)", Play.bDetached))
					SetPlayDetached(Level, !Play.bDetached);
				ImGui::SameLine();
				ImGui::AlignTextToFramePadding();
				Editor::TextFaint(Play.bDetached ? "Detached  \xC2\xB7  F8 returns to the player"
					: Play.bPaused ? "Paused  \xC2\xB7  F9 resumes, F10 plays a frame"
					: Play.Host->bHasInput ? "Playing  \xC2\xB7  Shift+F1 frees the mouse" : "Playing  \xC2\xB7  click the view to play");
			}
		}
		Editor::EndOverlayPanel();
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

		StopPlay(State, World);
		State.ClearSelectedThing();
		ResetLevelHistory(State);
		World.ClearWorld();
		CloseTiles(State);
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
		OpenTiles(State, World);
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
		StopPlay(State, World);
		State.ClearSelectedThing();
		ResetLevelHistory(State);
		World.ClearWorld();
		CloseTiles(State);
		CloseCurrentLevelDocument();
	}

	// Asks for a path the first time. The saved point of the history is what counts as unmodified.
	// False when it did not save (the file dialog was cancelled). While playing, play stops first: the
	// level is saved as it is edited, not as the game left it.
	static bool SaveLevel(HLevelEditorState& State, EngineWorld& World)
	{
		StopPlay(State, World);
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
		if (State.Tiles != nullptr)
		{
			MarkTileThings(State, World);
			if (!WriteTileChanges(State, World, {}))
				return false;
		}
		World.SaveWorldLevel(GCurrentLevelPath.c_str(), LevelDocument->LightingData, LevelDocument);
		const std::unordered_set<u64> Changed = State.History.GetUnsavedTouched();
		State.History.MarkSaved();
		if (State.Tiles != nullptr && !Changed.empty())
			ReloadSavedTiles(State, World, Changed, GetSelectedGuids(State));

		// A level too big to render for its thumbnail gets the view it was saved with
		const size_t SavedThings = std::count_if(World.AllThings.begin(), World.AllThings.end(), [](const AThing* Thing) { return !Thing->bTransientThing; });
		if (SavedThings > (size_t)HAssetThumbnails::MaxLevelThingsForThumbnail && AssetSystem::Get().IsPathInBakedFolder(GCurrentLevelPath))
			State.CaptureThumbnailPath = AssetSystem::Get().MakePathRelativeToBakedFolder(GCurrentLevelPath);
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

	// Places a level instance (a sublevel) chosen in a file dialog.
	static void PlaceLevelInstanceWithDialog(EngineWorld& World, HLevelEditorState& Level)
	{
		char* Path = nullptr;
		std::filesystem::path LevelsDefaultPath = std::filesystem::path(GCurrentProject->BasePath + "/Data/Levels/");
		if (NFD_OpenDialog("clvl", LevelsDefaultPath.make_preferred().string().c_str(), &Path) == NFD_OKAY)
		{
			std::string PathStr = AssetSystem::Get().MakePathRelativeToBakedFolder(Path);
			free(Path);
			RecordThingCreated(Level, World, World.AddLevelInstance(AssetRef<HLevel>(PathStr)), "Place");
		}
	}

	static const char* GetThingTypeIcon(AThing* Thing);
	static ImVec4 GetThingTypeColour(AThing* Thing);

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
						if (Editor::MenuItem(nullptr, Type->Name))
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
						if (Editor::MenuItem(nullptr, Type->Name))
							CreateThingInFrontOfCamera(World, Level, Type);
					}
				}
			};

			// Start with AThing base class to show full hierarchy
			Editor::MenuSection("Create thing");
			const auto* ThingBase = Reflection::FindStruct<AThing>();
			MenuDrawer::DrawTypeMenuItem(World, Level, ThingBase);

			ImGui::Separator();
			if (Editor::MenuItem(ICON_LAYERS, "Place Level Instance..."))
				PlaceLevelInstanceWithDialog(World, Level);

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

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Placing dragged assets

	// Levels are placed as prefab instances, meshes as mesh instances, particle emitters as particle
	// systems, sound events as sound emitters.
	static bool CanPlaceAsset(const Reflection::Struct* Type)
	{
		return Type == Reflection::FindStruct<HLevel>() || Type == Reflection::FindStruct<Mesh2>() || Type == Reflection::FindStruct<HParticleEmitterSettings>()
			|| Type == Reflection::FindStruct<SoundEvent>();
	}

	// A new thing for the asset, named after it: attached to Parent at its origin, or at the top level
	// in Folder at Position. bRestOnSurface: a mesh is raised so that its bounds' bottom is at Position.
	// Selected, and one step of the level's history.
	static AThing* PlaceAsset(HLevelEditorState& Level, EngineWorld& World, const Reflection::Struct* Type, const std::string& Path,
		Vector3 Position, AThing* Parent, const std::string& Folder, bool bRestOnSurface)
	{
		const std::string Stem = std::filesystem::path(Path).stem().string();
		const Vector3 Placed = Parent != nullptr ? Vector3(0.0f) : Position;

		AThing* Thing = nullptr;
		if (Type == Reflection::FindStruct<HLevel>())
		{
			Thing = World.AddLevelInstance(AssetRef<HLevel>(Path));
			if (Thing == nullptr)
				return nullptr;
			Thing->Trans.Position = Placed;
		}
		else
		{
			if (Type == Reflection::FindStruct<Mesh2>())
			{
				AMeshInstance* Mesh = new AMeshInstance();
				Mesh->Mesh = AssetRef<Mesh2>(Path);
				Thing = Mesh;
			}
			else if (Type == Reflection::FindStruct<HParticleEmitterSettings>())
			{
				AParticleSystem* Particles = new AParticleSystem();
				Particles->ParticleAsset = AssetRef<HParticleEmitterSettings>(Path);
				Thing = Particles;
			}
			else if (Type == Reflection::FindStruct<SoundEvent>())
			{
				ASoundEmitter* Emitter = new ASoundEmitter();
				Emitter->Event = AssetRef<SoundEvent>(Path);
				Thing = Emitter;
			}
			else
			{
				return nullptr;
			}

			Thing->World = &World;
			Thing->Name = Stem;
			Thing->OnLoad(); // loads the asset
			Thing->Trans.Position = Placed;
			if (AMeshInstance* Mesh = Reflection::Cast<AMeshInstance>(Thing); Mesh != nullptr && bRestOnSurface && Parent == nullptr && Mesh->Mesh.IsValid())
				Thing->Trans.Position.Y -= Mesh->Mesh->BoundingBox.Min.Y;
			Thing->Trans.Update();
			World.AddThing(Thing);
		}

		Thing->Name = MakeUniqueThingName(World, Folder.empty() ? Thing->Name : Folder + "/" + Thing->GetShortName());
		if (Parent != nullptr)
			World.SetThingParent(Thing, Parent, false);
		Thing->Trans.Update();
		Thing->OnUpdateRenderState();

		Level.SetSelectedThing(Thing);
		RecordThingCreated(Level, World, Thing, "Place");
		return Thing;
	}

	static void ApplyPendingAssetDrop(HLevelEditorState& Level, EngineWorld& World)
	{
		if (!Level.PendingAssetDrop)
			return;

		const HLevelEditorState::HAssetDrop Drop = *Level.PendingAssetDrop;
		Level.PendingAssetDrop.reset();
		AThing* Parent = Drop.AttachTo != 0 ? World.FindThingByGuid(Drop.AttachTo) : nullptr;
		if (Drop.AttachTo != 0 && Parent == nullptr)
			return;

		const Camera& Cam = World.MainView.CameraCur;
		PlaceAsset(Level, World, Drop.Type, Drop.Path, Cam.Pos + Cam.Direction() * 5.0f, Parent, Drop.Folder, false);
		if (!Drop.Folder.empty() && GCurrentLevelDocument != nullptr)
			RevealThingFolder(*GCurrentLevelDocument, Drop.Folder);
	}

	// Adds copies of saved things with new GUIDs and unique names. References between the copied
	// things point at the copies; references to other things are kept. So do parent links: a copy goes
	// under the copy of its parent, or under its parent when that was not copied (and is in the level).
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
		std::vector<u64> CopyParents;
		for (size_t i = 0; i < States.size(); i++)
		{
			AThing* Copy = World.DeserialiseThingCopy(States[i], NewGuids[i], GuidRemap);
			if (Copy == nullptr)
				continue;

			Copy->Name = MakeUniqueThingName(World, Copy->Name);
			const bool bPrefabInstance = Reflection::Cast<ALevelThing>(Copy) != nullptr;
			World.AddThing(Copy, !bPrefabInstance, true);
			Copies.push_back(Copy);

			const u64 Parent = EngineWorld::GetSerialisedThingParent(States[i]);
			const auto Remapped = GuidRemap.find(Parent);
			CopyParents.push_back(Remapped != GuidRemap.end() ? Remapped->second : Parent);
		}

		// Trans is relative to the parent: a copy whose parent is not here keeps its local placement at the top level.
		for (size_t i = 0; i < Copies.size(); i++)
		{
			AThing* Parent = CopyParents[i] != 0 ? World.FindThingByGuid(CopyParents[i]) : nullptr;
			if (Parent != nullptr && Parent->IsEditable())
				World.SetThingParent(Copies[i], Parent, false);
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
		Level.SetSelection(GetHierarchyRoots(Copies));
		RecordThingsCreated(Level, World, Copies, Verb);
	}

	static std::vector<AThing*> GetCopiedThings(const HLevelEditorState& Level)
	{
		std::vector<AThing*> Things;
		const auto Add = [&Things](const auto& Self, AThing* Thing) -> void
		{
			if (Thing->bTransientThing)
				return;
			Things.push_back(Thing);
			for (AThing* Child : Thing->Children)
				Self(Self, Child);
		};
		for (AThing* Root : GetHierarchyRoots(GetSavedSelection(Level, true)))
			Add(Add, Root);
		return Things;
	}

	static void CopySelectedThings(HLevelEditorState& Level, EngineWorld& World)
	{
		nlohmann::json States = nlohmann::json::array();
		for (AThing* Thing : GetCopiedThings(Level))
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
		for (AThing* Thing : GetCopiedThings(Level))
			States.push_back(World.SerialiseThing(Thing));

		AddThingCopiesAsStep(Level, World, States, "Duplicate");
	}

	static void SelectAllThings(HLevelEditorState& Level, EngineWorld& World)
	{
		std::vector<AThing*> Things;
		for (AThing* Thing : World.AllThings)
		{
			if (Thing->IsEditable())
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
		if (GLevelState != nullptr && IsPlaying(*GLevelState))
		{
			Log::Error("Bake: not while playing");
			return;
		}
		if (GLevelState != nullptr && GLevelState->Tiles != nullptr)
		{
			Log::Error("Bake: a level made of tiles can't be baked yet");
			return;
		}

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
		if (Editor::IconButton("##CancelBake", ICON_X, "Cancel bake"))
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
			if (!bParentMoves && !Thing->bLocked)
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
			if (Thing->IsEditable())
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

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Viewport overlay

	static const ImGuizmo::OPERATION GGizmoOperations[] =
	{
		ImGuizmo::OPERATION::TRANSLATE, ImGuizmo::OPERATION::ROTATE, ImGuizmo::OPERATION::SCALE, ImGuizmo::OPERATION::BOUNDS,
	};

	// Transform tools: gizmo mode and space, snapping.
	static void DrawViewportToolsPanel(HLevelEditorState& Level, const ImVec2& Anchor)
	{
		if (Editor::BeginOverlayPanel("##ViewportTools", Anchor))
		{
			int Operation = 0;
			for (int Index = 0; Index < (int)std::size(GGizmoOperations); Index++)
				if (GGizmoOperations[Index] == Level.GizmoOperation)
					Operation = Index;
			static const char* const Icons[] = { ICON_MOVE, ICON_ROTATE, ICON_SCALE, ICON_BOUNDS };
			static const char* const Tooltips[] = { "Move (Q)", "Rotate (W)", "Scale (E)", "Bounds (R)" };
			if (Editor::Segmented("##Gizmo", Operation, Icons, Tooltips, (int)std::size(Icons)))
				Level.GizmoOperation = GGizmoOperations[Operation];

			Editor::ToolbarDivider();
			const bool bWorld = Level.GizmoMode == ImGuizmo::MODE::WORLD;
			if (Editor::BeginDropdown("##Space", bWorld ? ICON_GLOBE : ICON_BOX, bWorld ? "World" : "Local", "Gizmo axes"))
			{
				if (Editor::MenuItem(nullptr, "World", nullptr, bWorld, true, true))
					Level.GizmoMode = ImGuizmo::MODE::WORLD;
				if (Editor::MenuItem(nullptr, "Local", nullptr, !bWorld, true, true))
					Level.GizmoMode = ImGuizmo::MODE::LOCAL;
				Editor::EndDropdown();
			}

			ImGui::SameLine();
			if (Editor::IconButton("##Snap", ICON_MAGNET, "Snap (hold Ctrl while dragging to invert)", Level.bSnap))
				Level.bSnap = !Level.bSnap;
			ImGui::SameLine(0.0f, 0.0f);
			char SnapLabel[32];
			if (Level.GizmoOperation == ImGuizmo::OPERATION::ROTATE)
				snprintf(SnapLabel, sizeof(SnapLabel), "%g\xC2\xB0", Level.SnapRotate);
			else if (Level.GizmoOperation == ImGuizmo::OPERATION::SCALE)
				snprintf(SnapLabel, sizeof(SnapLabel), "%g", Level.SnapScale);
			else
				snprintf(SnapLabel, sizeof(SnapLabel), "%g m", Level.SnapTranslate);
			if (Editor::BeginDropdown("##SnapSettings", nullptr, SnapLabel, "Snap increments"))
			{
				Editor::MenuSection("Snap increments");
				ImGui::PushItemWidth(110.0f);
				ImGui::DragFloat("Move (m)", &Level.SnapTranslate, 0.01f, 0.001f, 100.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
				ImGui::DragFloat("Rotate (degrees)", &Level.SnapRotate, 0.5f, 0.1f, 180.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
				ImGui::DragFloat("Scale", &Level.SnapScale, 0.01f, 0.001f, 10.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
				ImGui::PopItemWidth();
				Editor::EndDropdown();
			}
		}
		Editor::EndOverlayPanel();
	}

	// View: camera, renderer and view mode, lighting bake.
	static void DrawViewportViewPanel(HLevelEditorState& Level, EngineWorld& World, const ImVec2& Anchor)
	{
		if (Editor::BeginOverlayPanel("##ViewportView", Anchor, ImVec2(1.0f, 0.0f)))
		{
			if (Editor::BeginDropdown("##Camera", ICON_CAMERA, "Perspective", "Camera"))
			{
				Editor::MenuSection("Camera");
				ImGui::SetNextItemWidth(150.0f);
				ImGui::SliderFloat("Speed", &Level.CameraSpeed, Level.MinCameraSpeed, Level.MaxCameraSpeed, "%.1f m/s");
				if (Editor::MenuItem(ICON_FOCUS, "Focus Selection", "F", false, Level.SelectedThing != nullptr))
					Level.FocusOnSelection(Level.ViewportCamera);
				Editor::EndDropdown();
			}

			ImGui::SameLine();
			auto& Settings = World.MainView.DeferredSettings;
			const std::span<const char* const> ViewModes = GetVisualisationModeNames();
			const std::span<const char* const> GiModes = GetGlobalIlluminationModeNames();
			const int ViewMode = (int)Settings.VisualisationMode;
			const int GiMode = (int)Settings.GlobalIlluminationMode;
			const char* ViewLabel = Level.bPathTracing ? "Path Traced"
				: ViewMode >= 0 && ViewMode < (int)ViewModes.size() ? ViewModes[ViewMode] : "Lit";
			if (Editor::BeginDropdown("##ViewMode", Level.bPathTracing ? ICON_SPARKLES : ICON_SUN, ViewLabel, "Renderer and view mode"))
			{
				Editor::MenuSection("Renderer");
				if (Editor::MenuItem(nullptr, "Rasterised", nullptr, !Level.bPathTracing, true, true))
					Level.bPathTracing = false;
				if (Editor::MenuItem(nullptr, "Path Traced", nullptr, Level.bPathTracing, !IsPlaying(Level), true))
					Level.bPathTracing = true;

				Editor::MenuSection("View mode");
				if (Editor::BeginMenu(ICON_LAYERS, ViewModes[ViewMode >= 0 && ViewMode < (int)ViewModes.size() ? ViewMode : 0], !Level.bPathTracing))
				{
					for (int Index = 0; Index < (int)ViewModes.size(); Index++)
					{
						if (Index == 1 || Index == 8)
							ImGui::Separator();
						if (Editor::MenuItem(nullptr, ViewModes[Index], nullptr, ViewMode == Index, true, true))
							Settings.VisualisationMode = (decltype(Settings.VisualisationMode))Index;
					}
					ImGui::EndMenu();
				}

				Editor::MenuSection("Global illumination");
				for (int Index = 0; Index < (int)GiModes.size(); Index++)
				{
					if (Editor::MenuItem(nullptr, GiModes[Index], nullptr, GiMode == Index, !Level.bPathTracing, true))
						Settings.GlobalIlluminationMode = (decltype(Settings.GlobalIlluminationMode))Index;
				}

				ImGui::Separator();
				if (Editor::MenuItem(nullptr, "Debug Drawing", "G", Level.bShowDebug))
					Level.bShowDebug = !Level.bShowDebug;
				if (Editor::BeginMenu(ICON_SLIDERS, "Render Settings"))
				{
					DrawRenderSettingsContents(World.MainView);
					ImGui::EndMenu();
				}
				Editor::EndDropdown();
			}

			Editor::ToolbarDivider();
			ImGui::BeginDisabled(World.LightingBake.IsActive() || IsPlaying(Level));
			if (Editor::BeginDropdown("##Bake", ICON_LIGHTBULB, "Bake", "Bake lighting into the level"))
			{
				Editor::MenuSection("Bake lighting");
				if (Editor::MenuItem(ICON_ZAP, "All"))                     RequestLightingBake(World, ELightingBakeContent::All);
				if (Editor::MenuItem(ICON_GRID, "Lightmaps"))              RequestLightingBake(World, ELightingBakeContent::Lightmaps);
				if (Editor::MenuItem(ICON_GRID_3, "Irradiance Volumes"))   RequestLightingBake(World, ELightingBakeContent::IrradianceVolumes);
				if (Editor::MenuItem(ICON_CIRCLE_DOT, "Reflection Captures")) RequestLightingBake(World, ELightingBakeContent::ReflectionCaptures);
				Editor::EndDropdown();
			}
			ImGui::EndDisabled();
		}
		Editor::EndOverlayPanel();
	}

	// Panels floating over the viewport image at Pos, Size.
	static void DrawViewportOverlay(HLevelEditorState& Level, EngineWorld& World, const ImVec2& Pos, const ImVec2& Size)
	{
		const float Margin = 10.0f;
		DrawViewportToolsPanel(Level, ImVec2(Pos.x + Margin, Pos.y + Margin));
		DrawPlayControls(Level, World, ImVec2(Pos.x + Size.x * 0.5f, Pos.y + Margin));
		DrawViewportViewPanel(Level, World, ImVec2(Pos.x + Size.x - Margin, Pos.y + Margin));

		if (World.LightingBake.IsActive())
		{
			if (Editor::BeginOverlayPanel("##ViewportBake", ImVec2(Pos.x + Size.x * 0.5f, Pos.y + Size.y - Margin), ImVec2(0.5f, 1.0f)))
				DrawLightingBakeProgress(World, 320.0f);
			Editor::EndOverlayPanel();
		}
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
		const bool bViewingGame = IsViewingGame(Level);

		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		const bool bViewportOpen = ImGui::Begin(EditorUI::ViewportWindow, nullptr, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
		ImGui::PopStyleVar();
		if (bViewportOpen)
		{
			if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
				Editor.ActiveWorkspace = GLevelWorkspace;

			if (ImGui::BeginChild("ViewportSurface", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
			{
				if (bViewingGame && Level.Play->bFocusView)
				{
					ImGui::SetWindowFocus();
					Level.Play->bFocusView = false;
				}

				// Hovered: the image itself, not an overlay panel. Focused: also while an overlay panel has focus.
				OutWindowHover = ImGui::IsWindowHovered();
				OutViewportFocus = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);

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

				// The world view is opaque: no checkerboard, and its alpha ignored.
				DebugUI::TextureWidgetSettings ViewSettings;
				ViewSettings.ShowCheckerboard = false;
				ViewSettings.ForceOpaqueAlpha = true;
				DebugUI::TextureWidget(FinalTexture, InOutViewSize, ViewSettings, InvalidateViewport);

				if (bViewingGame)
				{
					// The game's view: no editing tools over it, a frame around it
					HPlaySession& Play = *Level.Play;
					Play.ImagePos = ViewportPos;
					Play.ImageSize = ViewportSize;
					ImGui::GetWindowDrawList()->AddRect(ViewportPos, ImVec2(ViewportPos.x + ViewportSize.x, ViewportPos.y + ViewportSize.y),
						ImGui::GetColorU32(DebugUI::GetTheme().Success), 0.0f, 0, 2.0f);
					DrawPlayControls(Level, World, ImVec2(ViewportPos.x + ViewportSize.x * 0.5f, ViewportPos.y + 10.0f));
				}
				else
				{
					// Assets dropped on the view land where the cursor points, or in front of the camera
					if (const Editor::HAssetDragPayload* Dragged = Editor::GetDraggedAsset(); Dragged != nullptr && CanPlaceAsset(Dragged->Type) && ImGui::BeginDragDropTarget())
					{
						if (const Editor::HAssetDragPayload* Dropped = Editor::AcceptAssetDrop())
						{
							const Vector2 NDC = OutRelativeMousePosition / Vector2(InOutViewSize);
							const HWorldIntersectionResult Hit = World.CastCameraRayClosestHit(NDC, 1000.0f, ~0);
							const Vector3 Position = Hit.bHasIntersection ? Hit.IntersectionPoint : camera.Pos + camera.Direction() * 5.0f;
							const bool bOnFloor = Hit.bHasIntersection && Hit.IntersectionNormal.Y > 0.5f;
							PlaceAsset(Level, World, Dropped->Type, Dropped->Path, Position, nullptr, std::string(), bOnFloor);
						}
						ImGui::EndDragDropTarget();
					}

					// to column-major for ImGuizmo
					Matrix ViewMatrix = camera.GetViewMatrix();
					Matrix ProjectionMatrix = camera.GetProjectionMatrix();

					ViewMatrix.Transpose();
					ProjectionMatrix.Transpose();

					ImGuizmo::SetRect(ViewportPos.x, ViewportPos.y, ViewportSize.x, ViewportSize.y);
					ImGuizmo::SetDrawlist();

					if (Level.SelectedThing && !Level.SelectedThing->bLocked)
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
						bool Changed = ImGuizmo::Manipulate(&ViewMatrix.M[0][0], &ProjectionMatrix.M[0][0], Level.GizmoOperation, Level.GizmoMode, &Mat.M[0][0],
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

					DrawViewportOverlay(Level, World, ViewportPos, ViewportSize);

					// Detached: the running game's world, whose changes go at Stop
					if (IsPlaying(Level))
					{
						ImGui::GetWindowDrawList()->AddRect(ViewportPos, ImVec2(ViewportPos.x + ViewportSize.x, ViewportPos.y + ViewportSize.y),
							ImGui::GetColorU32(DebugUI::GetTheme().Warning), 0.0f, 0, 2.0f);
					}
				}
			}
			ImGui::EndChild();
		}
		ImGui::End();

		// While the game is shown: the view gives the game the input when clicked into, and takes it back when left
		if (bViewingGame)
		{
			HEditorGameHost& Host = *Level.Play->Host;
			if (!OutViewportFocus)
				Host.bHasInput = false;
			else if (OutWindowHover && Editor.LeftClicked)
				Host.bHasInput = true;
			return;
		}

		// Handle input
		if (OutViewportFocus)
		{
			auto keyboard = SDL_GetKeyboardState(NULL);

			if (SDL_GetMouseState(NULL, NULL) & SDL_BUTTON_MASK(SDL_BUTTON_RIGHT))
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

			if (OutWindowHover && Editor.LeftReleased && Editor.LeftMouseDragPixels < 4.0f && !bBlockViewportSelectionByGizmo)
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
		if (Reflection::Cast<AReverbVolume>(Thing))   return ICON_VOLUME;
		if (Reflection::Cast<AEffectVolume>(Thing))   return ICON_WAND;
		if (Reflection::Cast<AVolume>(Thing))         return ICON_BOX;
		if (Reflection::Cast<ALight>(Thing))          return ICON_LIGHTBULB;
		if (Reflection::Cast<ADecal>(Thing))          return ICON_STICKER;
		if (Reflection::Cast<AMeshInstance>(Thing))   return ICON_SHAPES; // water too
		if (Reflection::Cast<AWind>(Thing))           return ICON_FAST_FORWARD;
		if (Reflection::Cast<AParticleSystem>(Thing)) return ICON_SPARKLES;
		if (Reflection::Cast<ASoundEmitter>(Thing))   return ICON_VOLUME;
		if (Reflection::Cast<ALevelThing>(Thing))     return ICON_LAYERS;
		return ICON_CIRCLE;
	}

	static ImVec4 GetThingTypeColour(AThing* Thing)
	{
		if (Reflection::Cast<AReverbVolume>(Thing))   return DebugUI::Srgb(0xF0876A);
		if (Reflection::Cast<AFogVolume>(Thing))      return DebugUI::Srgb(0xB9C6D6);
		if (Reflection::Cast<AVolume>(Thing))         return DebugUI::Srgb(0x5DB55F);
		if (Reflection::Cast<ALight>(Thing))          return DebugUI::Srgb(0xE0A43A);
		if (Reflection::Cast<ADecal>(Thing))          return DebugUI::Srgb(0xE57BB0);
		if (Reflection::Cast<AWater>(Thing))          return DebugUI::Srgb(0x35C2D8);
		if (Reflection::Cast<AWind>(Thing))           return DebugUI::Srgb(0x9AD8F0);
		if (Reflection::Cast<AMeshInstance>(Thing))   return DebugUI::Srgb(0x6CA8FF);
		if (Reflection::Cast<AParticleSystem>(Thing)) return DebugUI::Srgb(0xB383F5);
		if (Reflection::Cast<ASoundEmitter>(Thing))   return DebugUI::Srgb(0xF0876A);
		if (Reflection::Cast<ALevelThing>(Thing))     return DebugUI::Srgb(0x4EC9B0);
		return DebugUI::GetTheme().TextDim;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Thing folders

	// The folder edits are EditorUndo's (CreateThingFolder and the rest): each returns its step.

	static constexpr const char* ThingsPayload = "COLUMBUS_THINGS";
	static constexpr const char* ThingFolderPayload = "COLUMBUS_THING_FOLDER";

	static void PushFolderStep(HLevelEditorState& Level, EngineWorld& World, const std::function<HUndoTransaction(HLevel&)>& Edit)
	{
		FlushLevelEdits(Level, World);
		Level.History.Push(Edit(*EnsureCurrentLevelDocument()));
	}

	static void RequestFolderRename(HLevelEditorState& Level, const std::string& Path)
	{
		if (Path.empty())
			return;
		Level.RenameFolderPath = Path;
		Level.RenameFolderText = GetThingShortName(Path);
		Level.bRenameFolderRequested = true;
	}

	static void CreateFolder(HLevelEditorState& Level, EngineWorld& World, const std::string& Parent)
	{
		std::string Path;
		PushFolderStep(Level, World, [&](HLevel& Document) { return CreateThingFolder(World, Document, Parent, Path); });
		RequestFolderRename(Level, Path);
	}

	// Ctrl+G: a new folder, in the primary thing's folder, holding the selected things.
	static void MoveSelectionToNewFolder(HLevelEditorState& Level, EngineWorld& World)
	{
		const std::vector<AThing*> Things = GetSavedSelection(Level);
		std::string Path;
		PushFolderStep(Level, World, [&](HLevel& Document) { return MoveThingsToNewFolder(World, Document, Things, Path); });
		RequestFolderRename(Level, Path);
	}

	static void ApplyPendingFolderDrop(HLevelEditorState& Level, EngineWorld& World)
	{
		if (!Level.PendingDrop)
			return;

		const HLevelEditorState::HFolderDrop Drop = *Level.PendingDrop;
		Level.PendingDrop.reset();
		if (Drop.bFolder)
		{
			PushFolderStep(Level, World, [&](HLevel& Document) { return MoveThingFolder(World, Document, Level.DraggedFolder, Drop.Target); });
			return;
		}

		std::vector<AThing*> Things;
		for (u64 Guid : Level.DraggedThings)
		{
			if (AThing* Thing = World.FindThingByGuid(Guid))
				Things.push_back(Thing);
		}
		if (Drop.AttachTo != 0)
		{
			if (AThing* Parent = World.FindThingByGuid(Drop.AttachTo))
				PushFolderStep(Level, World, [&](HLevel& Document) { return AttachThings(World, Document, Things, Parent); });
			return;
		}
		PushFolderStep(Level, World, [&](HLevel& Document) { return MoveThingsToFolder(World, Document, Things, Drop.Target); });
	}

	// Rows accept dragged things and folders into Target; a folder is not moved into itself.
	static void AcceptFolderDrop(HLevelEditorState& Level, const std::string& Target)
	{
		if (const Editor::HAssetDragPayload* Dragged = Editor::GetDraggedAsset())
		{
			if (CanPlaceAsset(Dragged->Type) && ImGui::BeginDragDropTarget())
			{
				if (const Editor::HAssetDragPayload* Dropped = Editor::AcceptAssetDrop())
					Level.PendingAssetDrop = HLevelEditorState::HAssetDrop{ Dropped->Type, Dropped->Path, Target, 0 };
				ImGui::EndDragDropTarget();
			}
			return;
		}

		if (!ImGui::BeginDragDropTarget())
			return;

		const ImGuiPayload* Active = ImGui::GetDragDropPayload();
		const bool bFolder = Active != nullptr && Active->IsDataType(ThingFolderPayload);
		const bool bAllowed = !bFolder || (!IsThingPathInFolder(Target, Level.DraggedFolder) && GetThingFolder(Level.DraggedFolder) != Target);
		if (bAllowed)
		{
			if (ImGui::AcceptDragDropPayload(ThingsPayload))
				Level.PendingDrop = HLevelEditorState::HFolderDrop{ false, Target };
			if (ImGui::AcceptDragDropPayload(ThingFolderPayload))
				Level.PendingDrop = HLevelEditorState::HFolderDrop{ true, Target };
		}
		ImGui::EndDragDropTarget();
	}

	// Thing rows take dragged things: the middle of a row attaches them to its thing, its top or bottom
	// edge puts them beside it (under the same parent, or in its folder at the top level), so that they
	// can be detached anywhere in a long list. Beside is the parent, not a place in its list: they go to
	// its end. A prefab's own thing takes them only beside it. Things the editor cannot move there are
	// left out (CanAttachThing); a row that takes none of them is no target. Top-level rows also take
	// dragged folders, into their folder.
	static void AcceptThingRowDrop(HLevelEditorState& Level, EngineWorld& World, AThing* Target)
	{
		// Assets: placed like dragged things go, attached to the row's thing or beside it
		if (const Editor::HAssetDragPayload* Dragged = Editor::GetDraggedAsset())
		{
			if (!CanPlaceAsset(Dragged->Type) || !ImGui::BeginDragDropTarget())
				return;

			const ImVec2 Min = ImGui::GetItemRectMin();
			const ImVec2 Max = ImGui::GetItemRectMax();
			const float Edge = (Max.y - Min.y) * 0.25f;
			const float MouseY = ImGui::GetMousePos().y;
			const bool bBeside = !Target->IsEditable() || MouseY < Min.y + Edge || MouseY > Max.y - Edge;
			AThing* NewParent = bBeside ? Target->Parent : Target;
			while (NewParent != nullptr && !NewParent->IsEditable()) // not into a prefab
				NewParent = NewParent->Parent;

			if (ImGui::AcceptDragDropPayload(Editor::AssetDragPayloadType, ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect) != nullptr)
			{
				const ImU32 Colour = ImGui::GetColorU32(ImGuiCol_DragDropTarget);
				ImDrawList* Draw = ImGui::GetWindowDrawList();
				if (!bBeside)
					Draw->AddRect(Min, Max, Colour, 0.0f, 0, 2.0f);
				else
				{
					const float Y = MouseY < (Min.y + Max.y) * 0.5f ? Min.y : Max.y;
					Draw->AddLine(ImVec2(Min.x, Y), ImVec2(Max.x, Y), Colour, 2.0f);
				}
				if (ImGui::GetDragDropPayload()->IsDelivery())
				{
					const std::string Folder = NewParent == nullptr ? GetThingFolder(Target->Name) : std::string();
					Level.PendingAssetDrop = HLevelEditorState::HAssetDrop{ Dragged->Type, Dragged->Path, Folder, NewParent != nullptr ? (u64)NewParent->Guid : 0 };
				}
			}
			ImGui::EndDragDropTarget();
			return;
		}

		const ImGuiPayload* Active = ImGui::GetDragDropPayload();
		if (Active != nullptr && Active->IsDataType(ThingFolderPayload) && Target->Parent == nullptr && Target->IsEditable())
		{
			AcceptFolderDrop(Level, GetThingFolder(Target->Name));
			return;
		}
		if (Active == nullptr || !Active->IsDataType(ThingsPayload))
			return;

		const ImVec2 Min = ImGui::GetItemRectMin();
		const ImVec2 Max = ImGui::GetItemRectMax();
		const float Edge = (Max.y - Min.y) * 0.25f;
		const float MouseY = ImGui::GetMousePos().y;
		const bool bBeside = !Target->IsEditable() || MouseY < Min.y + Edge || MouseY > Max.y - Edge;
		AThing* NewParent = bBeside ? Target->Parent : Target;
		const std::string Folder = GetThingFolder(Target->Name);

		const bool bAny = std::any_of(Level.DraggedThings.begin(), Level.DraggedThings.end(), [&](u64 Guid)
		{
			const AThing* Dragged = World.FindThingByGuid(Guid);
			if (Dragged == nullptr)
				return false;
			if (NewParent == nullptr) // into the folder: MoveThingsToFolder
				return Dragged->IsEditable() && (Dragged->Parent != nullptr || GetThingFolder(Dragged->Name) != Folder);
			return CanAttachThing(Dragged, NewParent);
		});
		if (!bAny || !ImGui::BeginDragDropTarget())
			return;

		const ImGuiPayload* Payload = ImGui::AcceptDragDropPayload(ThingsPayload, ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect);
		if (Payload != nullptr)
		{
			const ImU32 Colour = ImGui::GetColorU32(ImGuiCol_DragDropTarget);
			ImDrawList* Draw = ImGui::GetWindowDrawList();
			if (!bBeside)
				Draw->AddRect(Min, Max, Colour, 0.0f, 0, 2.0f);
			else
			{
				const float Y = MouseY < (Min.y + Max.y) * 0.5f ? Min.y : Max.y;
				Draw->AddLine(ImVec2(Min.x, Y), ImVec2(Max.x, Y), Colour, 2.0f);
			}

			if (Payload->IsDelivery())
				Level.PendingDrop = HLevelEditorState::HFolderDrop{ false, Folder, NewParent != nullptr ? (u64)NewParent->Guid : 0 };
		}
		ImGui::EndDragDropTarget();
	}

	// A thing row as a drag source: the saved selection when the thing is in it, otherwise the thing.
	// Prefab children are not dragged: their prefab keeps where they are.
	static void BeginThingDrag(HLevelEditorState& Level, AThing* Thing)
	{
		if (!Thing->IsEditable() || !ImGui::BeginDragDropSource())
			return;

		Level.DraggedThings.clear();
		if (Level.IsThingSelected(Thing))
		{
			for (AThing* Selected : GetHierarchyRoots(GetSavedSelection(Level)))
				Level.DraggedThings.push_back(Selected->Guid);
		}
		else
		{
			Level.DraggedThings.push_back(Thing->Guid);
		}

		const int Unused = 0;
		ImGui::SetDragDropPayload(ThingsPayload, &Unused, sizeof(Unused));
		if (Level.DraggedThings.size() == 1)
			ImGui::Text("%s %s", GetThingTypeIcon(Thing), Thing->GetShortName().c_str());
		else
			ImGui::Text("%s %d things", ICON_LAYERS, (int)Level.DraggedThings.size());
		ImGui::EndDragDropSource();
	}

	// One Things row: the tree node, with its type icon tinted and the name drawn over it.
	static bool DrawThingRow(HLevelEditorState& Level, AThing* Thing, ImGuiTreeNodeFlags Flags)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		if (Level.IsThingSelected(Thing))
			Flags |= ImGuiTreeNodeFlags_Selected;
		const bool bOpen = ImGui::TreeNodeEx((void*)Thing, Flags | ImGuiTreeNodeFlags_FramePadding | ImGuiTreeNodeFlags_SpanAvailWidth, "%s", "");

		const ImVec2 Min = ImGui::GetItemRectMin();
		const ImVec2 Max = ImGui::GetItemRectMax();
		float X = Min.x + ImGui::GetTreeNodeToLabelSpacing();
		const float Y = IM_TRUNC((Min.y + Max.y - ImGui::GetFontSize()) * 0.5f);
		ImDrawList* Draw = ImGui::GetWindowDrawList();
		if (Thing->bTransientThing)
		{
			Draw->AddText(ImVec2(X, Y), ImGui::GetColorU32(Theme.TextFaint), ICON_LINK);
			X += ImGui::CalcTextSize(ICON_LINK).x + 4.0f;
		}
		const char* Icon = GetThingTypeIcon(Thing);
		Draw->AddText(ImVec2(X, Y), ImGui::GetColorU32(GetThingTypeColour(Thing)), Icon);
		X += ImGui::CalcTextSize(Icon).x + 6.0f;
		Draw->PushClipRect(Min, Max, true);
		const std::string Label = Thing->GetShortName();
		Draw->AddText(ImVec2(X, Y), ImGui::GetColorU32(Thing->bTransientThing ? Theme.TextDim : Theme.Text), Label.c_str());
		Draw->PopClipRect();
		return bOpen;
	}

	// Right-click menu of a Things row: selects the thing first unless it is already selected.
	// The Things list draws its rows close together (ItemSpacing); menus opened from it keep the editor's spacing.
	static ImVec2 GThingsMenuSpacing;

	static bool BeginThingsContextMenu(const char* Id)
	{
		if (!ImGui::BeginPopupContextItem(Id))
			return false;
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, GThingsMenuSpacing);
		return true;
	}

	static void EndThingsContextMenu()
	{
		ImGui::PopStyleVar();
		ImGui::EndPopup();
	}

	static void DrawThingContextMenu(HLevelEditorState& Level, EngineWorld& World, AThing* Thing)
	{
		if (!BeginThingsContextMenu("ThingContext"))
			return;

		if (!Level.IsThingSelected(Thing))
			Level.SetSelectedThing(Thing);
		if (Editor::MenuItem(ICON_FOCUS, "Focus", "F"))
			Level.FocusOnSelection(Level.ViewportCamera);
		ImGui::Separator();
		const bool bCanEdit = HasSavedSelection(Level);
		const bool bCanCopy = HasSavedSelection(Level, true);
		if (Editor::MenuItem(ICON_COPY, "Copy", "Ctrl+C", false, bCanCopy))
			CopySelectedThings(Level, World);
		if (Editor::MenuItem(ICON_LAYERS, "Duplicate", "Ctrl+D", false, bCanCopy))
			DuplicateSelectedThings(Level, World);
		if (Editor::MenuItem(ICON_FOLDER_PLUS, "Move to New Folder", "Ctrl+G", false, bCanEdit))
			MoveSelectionToNewFolder(Level, World);
		const std::vector<AThing*> Saved = GetSavedSelection(Level);
		const bool bCanDetach = std::any_of(Saved.begin(), Saved.end(), [](const AThing* Selected) { return Selected->Parent != nullptr; });
		if (Editor::MenuItem(ICON_ARROW_UP, "Detach", nullptr, false, bCanDetach))
			PushFolderStep(Level, World, [&](HLevel& Document) { return AttachThings(World, Document, Saved, nullptr); });
		if (Editor::MenuItem(ICON_TRASH, "Delete", "Del", false, bCanEdit))
			DeleteSelectedThings(Level, World);
		EndThingsContextMenu();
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

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Things tree

	// A folder of one list of sibling things, rebuilt each frame from their names.
	struct HThingFolder
	{
		std::string Path;  // normalised; "" for the list itself
		std::string Label;
		std::vector<HThingFolder> Folders; // by label
		std::vector<AThing*> Things;       // in level order
		int Count = 0;                     // things inside, all the way down
	};

	static HThingFolder& FindOrAddThingFolder(HThingFolder& Root, const std::string& Path)
	{
		HThingFolder* Node = &Root;
		size_t Start = 0;
		while (Start < Path.size())
		{
			size_t End = Path.find('/', Start);
			if (End == std::string::npos)
				End = Path.size();
			const std::string SubPath = Path.substr(0, End);
			auto It = std::find_if(Node->Folders.begin(), Node->Folders.end(), [&SubPath](const HThingFolder& Folder) { return Folder.Path == SubPath; });
			if (It == Node->Folders.end())
			{
				Node->Folders.push_back(HThingFolder{ SubPath, Path.substr(Start, End - Start) });
				It = Node->Folders.end() - 1;
			}
			Node = &*It;
			Start = End + 1;
		}
		return *Node;
	}

	static std::string ToLowerCopy(std::string Text)
	{
		for (char& C : Text)
			C = (char)tolower((unsigned char)C);
		return Text;
	}

	static int FinishThingFolder(HThingFolder& Folder)
	{
		std::sort(Folder.Folders.begin(), Folder.Folders.end(), [](const HThingFolder& A, const HThingFolder& B) { return ToLowerCopy(A.Label) < ToLowerCopy(B.Label); });
		Folder.Count = (int)Folder.Things.size();
		for (HThingFolder& Sub : Folder.Folders)
			Folder.Count += FinishThingFolder(Sub);
		return Folder.Count;
	}

	static HThingFolder BuildThingFolders(const std::vector<AThing*>& Things, const std::vector<std::string>* KeptFolders)
	{
		HThingFolder Root;
		if (KeptFolders != nullptr)
		{
			for (const std::string& Kept : *KeptFolders)
			{
				const std::string Path = NormaliseThingPath(Kept);
				if (!Path.empty())
					FindOrAddThingFolder(Root, Path);
			}
		}
		for (AThing* Thing : Things)
			FindOrAddThingFolder(Root, GetThingFolder(Thing->Name)).Things.push_back(Thing);
		FinishThingFolder(Root);
		return Root;
	}

	// One drawing of the Things tree. The top list's folders are the level's (kept, saved open state,
	// editable); folders inside a prefab instance come from its prefab and are only shown.
	struct HThingsTreeDraw
	{
		EngineWorld& World;
		HLevelEditorState& Level;
		HLevel* Document = nullptr;
		std::string LowerFilter; // search: a thing shows when its name or a child matches, a folder when its path or something in it does

		std::vector<AThing*> VisibleOrder; // drawn things, top to bottom
		AThing* ClickedThing = nullptr;
		std::optional<std::string> ClickedFolder; // a top-level folder
	};

	static bool MatchesThingsFilter(const HThingsTreeDraw& Tree, const std::string& Text)
	{
		return ToLowerCopy(Text).find(Tree.LowerFilter) != std::string::npos;
	}

	static bool IsThingVisible(const HThingsTreeDraw& Tree, const AThing* Thing)
	{
		if (Tree.LowerFilter.empty() || MatchesThingsFilter(Tree, Thing->Name))
			return true;
		return std::any_of(Thing->Children.begin(), Thing->Children.end(), [&Tree](const AThing* Child) { return IsThingVisible(Tree, Child); });
	}

	static bool IsFolderVisible(const HThingsTreeDraw& Tree, const HThingFolder& Folder)
	{
		if (Tree.LowerFilter.empty() || MatchesThingsFilter(Tree, Folder.Path))
			return true;
		return std::any_of(Folder.Folders.begin(), Folder.Folders.end(), [&Tree](const HThingFolder& Sub) { return IsFolderVisible(Tree, Sub); })
			|| std::any_of(Folder.Things.begin(), Folder.Things.end(), [&Tree](const AThing* Thing) { return IsThingVisible(Tree, Thing); });
	}

	static void DrawThingFolderContents(HThingsTreeDraw& Tree, const HThingFolder& Folder, bool bTopList, bool bShowAll);

	// For rows whose press may start a drag: true on the release of a press on the last item (the
	// row RowKey names) that did not drag, so that dragging keeps the selection.
	static bool IsRowClickReleased(HLevelEditorState& Level, const std::string& RowKey)
	{
		if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen())
			Level.PressedRow = RowKey;
		if (!ImGui::IsMouseReleased(ImGuiMouseButton_Left) || Level.PressedRow != RowKey)
			return false;
		Level.PressedRow.clear();
		return ImGui::IsItemHovered() && !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left);
	}

	static void DrawThingList(HThingsTreeDraw& Tree, const std::vector<AThing*>& Things, bool bTopList, bool bShowAll)
	{
		const HThingFolder Root = BuildThingFolders(Things, bTopList && Tree.Document != nullptr ? &Tree.Document->Folders : nullptr);
		DrawThingFolderContents(Tree, Root, bTopList, bShowAll);
	}

	static void DrawThingFolderContextMenu(HThingsTreeDraw& Tree, const std::string& Path)
	{
		if (!BeginThingsContextMenu("FolderContext"))
			return;

		if (Editor::MenuItem(ICON_FOLDER_PLUS, "New Folder Inside"))
			CreateFolder(Tree.Level, Tree.World, Path);
		if (Editor::MenuItem(ICON_PEN, "Rename..."))
			RequestFolderRename(Tree.Level, Path);
		ImGui::Separator();
		if (Editor::MenuItem(ICON_TRASH, "Delete Folder"))
			PushFolderStep(Tree.Level, Tree.World, [&](HLevel& Document) { return DeleteThingFolder(Tree.World, Document, Path); });
		Editor::TextFaint("Its things move up a level");
		EndThingsContextMenu();
	}

	static void DrawThingFolderRow(HThingsTreeDraw& Tree, const HThingFolder& Folder, bool bTopList, bool bShowAll)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		ImGui::PushID(Folder.Path.c_str());

		// Open state: saved in the level for its own folders, but searching opens what it shows.
		const bool bSaved = bTopList && Tree.Document != nullptr;
		const bool bSavedOpen = bSaved && std::find(Tree.Document->OpenFolders.begin(), Tree.Document->OpenFolders.end(), Folder.Path) != Tree.Document->OpenFolders.end();
		if (!Tree.LowerFilter.empty())
			ImGui::SetNextItemOpen(true, ImGuiCond_Always);
		else if (bSaved)
			ImGui::SetNextItemOpen(bSavedOpen, ImGuiCond_Always);

		const ImGuiTreeNodeFlags Flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick | ImGuiTreeNodeFlags_FramePadding | ImGuiTreeNodeFlags_SpanAvailWidth;
		const bool bOpen = ImGui::TreeNodeEx("##folder", Flags, "%s", "");
		if (bSaved && Tree.LowerFilter.empty() && bOpen != bSavedOpen)
			SetThingFolderOpen(*Tree.Document, Folder.Path, bOpen);
		if (bTopList && IsRowClickReleased(Tree.Level, "folder:" + Folder.Path))
			Tree.ClickedFolder = Folder.Path;

		const ImVec2 Min = ImGui::GetItemRectMin();
		const ImVec2 Max = ImGui::GetItemRectMax();
		float X = Min.x + ImGui::GetTreeNodeToLabelSpacing();
		const float Y = IM_TRUNC((Min.y + Max.y - ImGui::GetFontSize()) * 0.5f);
		ImDrawList* Draw = ImGui::GetWindowDrawList();
		const char* Icon = bOpen ? ICON_FOLDER_OPEN : ICON_FOLDER;
		Draw->AddText(ImVec2(X, Y), ImGui::GetColorU32(DebugUI::Srgb(0xC9A55A)), Icon);
		X += ImGui::CalcTextSize(Icon).x + 6.0f;
		const std::string CountText = std::to_string(Folder.Count);
		const float CountX = Max.x - ImGui::CalcTextSize(CountText.c_str()).x - ImGui::GetStyle().FramePadding.x;
		Draw->PushClipRect(Min, ImVec2(CountX - 4.0f, Max.y), true);
		Draw->AddText(ImVec2(X, Y), ImGui::GetColorU32(bTopList ? Theme.Text : Theme.TextDim), Folder.Label.c_str());
		Draw->PopClipRect();
		Draw->AddText(ImVec2(CountX, Y), ImGui::GetColorU32(Theme.TextFaint), CountText.c_str());

		if (bTopList)
		{
			if (ImGui::BeginDragDropSource())
			{
				Tree.Level.DraggedFolder = Folder.Path;
				const int Unused = 0;
				ImGui::SetDragDropPayload(ThingFolderPayload, &Unused, sizeof(Unused));
				ImGui::Text("%s %s", ICON_FOLDER, Folder.Label.c_str());
				ImGui::EndDragDropSource();
			}
			AcceptFolderDrop(Tree.Level, Folder.Path);
			DrawThingFolderContextMenu(Tree, Folder.Path);
		}

		if (bOpen)
		{
			DrawThingFolderContents(Tree, Folder, bTopList, bShowAll || (!Tree.LowerFilter.empty() && MatchesThingsFilter(Tree, Folder.Path)));
			ImGui::TreePop();
		}
		ImGui::PopID();
	}

	static void DrawThingTreeRow(HThingsTreeDraw& Tree, AThing* Thing, bool bTopList, bool bShowAll)
	{
		Tree.VisibleOrder.push_back(Thing);

		const bool bHasChildren = std::any_of(Thing->Children.begin(), Thing->Children.end(), [&](const AThing* Child) { return bShowAll || IsThingVisible(Tree, Child); });
		ImGuiTreeNodeFlags Flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick;
		if (!bHasChildren)
			Flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
		if (!Tree.LowerFilter.empty() && bHasChildren)
			ImGui::SetNextItemOpen(true, ImGuiCond_Always);

		const bool bOpen = DrawThingRow(Tree.Level, Thing, Flags);
		// A plain press on a selected thing may start dragging the whole selection, so it selects
		// only that thing on release instead.
		const ImGuiIO& IO = ImGui::GetIO();
		if (Tree.Level.IsThingSelected(Thing) && !IO.KeyCtrl && !IO.KeyShift)
		{
			if (IsRowClickReleased(Tree.Level, "thing:" + std::to_string((u64)Thing->Guid)))
				Tree.ClickedThing = Thing;
		}
		else if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen())
		{
			Tree.ClickedThing = Thing;
		}
		BeginThingDrag(Tree.Level, Thing);
		AcceptThingRowDrop(Tree.Level, Tree.World, Thing);
		ImGui::PushID((void*)Thing);
		DrawThingContextMenu(Tree.Level, Tree.World, Thing);
		ImGui::PopID();

		if (bHasChildren && bOpen)
		{
			DrawThingList(Tree, Thing->Children, false, bShowAll);
			ImGui::TreePop();
		}
	}

	static void DrawThingFolderContents(HThingsTreeDraw& Tree, const HThingFolder& Folder, bool bTopList, bool bShowAll)
	{
		for (const HThingFolder& Sub : Folder.Folders)
		{
			if (bShowAll || IsFolderVisible(Tree, Sub))
				DrawThingFolderRow(Tree, Sub, bTopList, bShowAll);
		}
		for (AThing* Thing : Folder.Things)
		{
			if (bShowAll || IsThingVisible(Tree, Thing))
				DrawThingTreeRow(Tree, Thing, bTopList, bShowAll);
		}
	}

	// Click: select the folder's things. Ctrl+click: add them.
	static void ApplyFolderClick(HLevelEditorState& Level, EngineWorld& World, const std::string& Path)
	{
		if (!ImGui::GetIO().KeyCtrl)
			Level.ClearSelectedThing();
		for (AThing* Thing : GetThingsInFolder(World, Path))
			Level.AddSelectedThing(Thing);
	}

	static void DrawRenameFolderPopup(HLevelEditorState& Level, EngineWorld& World)
	{
		if (Level.bRenameFolderRequested)
		{
			ImGui::OpenPopup("RenameFolderPopup");
			Level.bRenameFolderRequested = false;
		}
		if (!ImGui::BeginPopup("RenameFolderPopup"))
			return;

		Editor::MenuSection("Rename Folder");
		if (ImGui::IsWindowAppearing())
			ImGui::SetKeyboardFocusHere();
		ImGui::SetNextItemWidth(220.0f);
		const bool bEnter = ImGui::InputText("##FolderName", &Level.RenameFolderText, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
		Editor::TextFaint("Use / to nest it: Lights/Ceiling");
		if (bEnter)
		{
			PushFolderStep(Level, World, [&](HLevel& Document) { return RenameThingFolder(World, Document, Level.RenameFolderPath, Level.RenameFolderText); });
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}

	static void DrawThingsOutliner(EngineWorld& World, HEditorState& EditorState, HLevelEditorState& Level)
	{
		Level.bIsOutlinerFocused = false;
		if (ImGui::Begin(EditorUI::ThingsWindow))
		{
			Level.bIsOutlinerFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
			if (Level.bIsOutlinerFocused)
				EditorState.ActiveWorkspace = GLevelWorkspace;

			const ImGuiStyle& Style = ImGui::GetStyle();
			Editor::SearchField("##ThingsSearch", Level.ThingsFilter, "Search things", ImGui::GetContentRegionAvail().x - ImGui::GetFrameHeight() - Style.ItemSpacing.x);
			ImGui::SameLine();
			if (Editor::IconButton("##CreateThing", ICON_PLUS, "Create a thing or place a level instance"))
				ImGui::OpenPopup("CreateThingPopup");
			DrawCreateThingPopup(World, Level);

			const float FooterHeight = ImGui::GetTextLineHeightWithSpacing() + Style.ItemSpacing.y;
			GThingsMenuSpacing = Style.ItemSpacing;
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(Style.ItemSpacing.x, 1.0f));
			ImGui::BeginChild("things_list", ImVec2(0, -FooterHeight), ImGuiChildFlags_None);

			HThingsTreeDraw Tree{ World, Level, GCurrentLevelDocument, ToLowerCopy(Level.ThingsFilter) };
			std::vector<AThing*> TopThings;
			int LockedCount = 0;
			for (AThing* Thing : World.AllThings)
			{
				if (Thing->bLocked)
					LockedCount++; // thousands, in folders that aren't the level's: they are found in the view
				else if (Thing->Parent == nullptr)
					TopThings.push_back(Thing);
			}
			DrawThingList(Tree, TopThings, true, false);
			if (!Level.ThingsFilter.empty() && Tree.VisibleOrder.empty() && !Tree.ClickedFolder)
				Editor::TextFaint("No things match \"%s\"", Level.ThingsFilter.c_str());

			// The space below the rows: drop here to move to the top level, right-click for a new folder.
			const float SpaceHeight = std::max(ImGui::GetContentRegionAvail().y, ImGui::GetFrameHeight());
			ImGui::InvisibleButton("##things_space", ImVec2(std::max(ImGui::GetContentRegionAvail().x, 1.0f), SpaceHeight));
			AcceptFolderDrop(Level, std::string());
			if (BeginThingsContextMenu("ThingsSpaceContext"))
			{
				if (Editor::MenuItem(ICON_FOLDER_PLUS, "New Folder"))
					CreateFolder(Level, World, std::string());
				EndThingsContextMenu();
			}

			if (Tree.ClickedThing)
				ApplyOutlinerClick(Level, World, Tree.ClickedThing, Tree.VisibleOrder);
			else if (Tree.ClickedFolder)
				ApplyFolderClick(Level, World, *Tree.ClickedFolder);
			ApplyPendingFolderDrop(Level, World);
			ApplyPendingAssetDrop(Level, World);

			ImGui::EndChild();
			ImGui::PopStyleVar();
			DrawRenameFolderPopup(Level, World);

			std::string Footer = std::to_string(World.AllThings.Size() - LockedCount) + " things";
			if (LockedCount > 0)
				Footer += ", " + std::to_string(LockedCount) + " made by scripts";
			if (!Level.Selection.empty())
				Footer += ", " + std::to_string(Level.Selection.size()) + " selected";
			Editor::TextFaint("%s", Footer.c_str());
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
				AThing* Thing = Level.SelectedThing;
				const DebugUI::HTheme& Theme = DebugUI::GetTheme();

				// Header: type icon, name, type and guid
				const char* Icon = GetThingTypeIcon(Thing);
				ImGui::PushStyleColor(ImGuiCol_Text, GetThingTypeColour(Thing));
				ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.3f);
				ImGui::TextUnformatted(Icon);
				ImGui::PopFont();
				ImGui::PopStyleColor();
				ImGui::SameLine();
				ImGui::BeginGroup();
				ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Bold), 0.0f);
				ImGui::TextUnformatted(Thing->Name.c_str());
				ImGui::PopFont();
				Editor::TextFaint("%s  #%llu", Thing->GetTypeVirtual()->Name, (unsigned long long)(u64)Thing->Guid);
				ImGui::EndGroup();
				AThing* SelectParent = nullptr; // once the panel is drawn: its edits are for this thing
				if (Thing->Parent != nullptr)
				{
					Editor::TextFaint(ICON_LINK " Attached to");
					ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
					ImGui::PushID("ParentLink");
					if (ImGui::TextLink(Thing->Parent->GetShortName().c_str()))
						SelectParent = Thing->Parent;
					ImGui::PopID();
					if (ImGui::IsItemHovered())
						ImGui::SetTooltip("Select %s", Thing->Parent->Name.c_str());
				}
				if (Level.Selection.size() > 1)
				{
					ImGui::PushStyleColor(ImGuiCol_Text, Theme.AccentHover);
					ImGui::Text(ICON_INFO " Editing the last selected of %d things", (int)Level.Selection.size());
					ImGui::PopStyleColor();
				}
				DrawThingTileProperties(World, Level, Thing);
				ImGui::Spacing();
				ImGui::BeginDisabled(Thing->bLocked);
				// A typed prefab instance only saves its ALevelThing part (placement); its own fields are rebuilt
				// from the prefab's template on load, so they are read-only here and edited on the prefab instead.
				const Reflection::Struct* ThingType = Level.SelectedThing->GetTypeVirtual();
				const Reflection::Struct* LevelThingType = Reflection::FindStruct<ALevelThing>();
				const bool bTypedPrefabInstance = ThingType != LevelThingType && Reflection::HasParentType(ThingType, LevelThingType);
				if (bTypedPrefabInstance)
					Editor::TextFaint(ICON_LOCK " Fields of %s come from the prefab template", ThingType->Name);
				if (Level.SelectedThing->bTransientThing)
					Editor::TextFaint(ICON_LINK " Part of a prefab instance: edits are not saved or undoable");
				if (Editor::Reflection_EditStructContents((char*)Level.SelectedThing, ThingType, 0, bTypedPrefabInstance ? LevelThingType : nullptr))
					Level.ThingEdit.MarkChanged("Edit " + Level.SelectedThing->Name);
				if (AIrradianceVolume* Volume = Reflection::Cast<AIrradianceVolume>(Level.SelectedThing))
				{
					ImGui::Separator();
					ImGui::BeginDisabled(World.LightingBake.IsActive());
					if (ImGui::Button(ICON_WAND " Bake Irradiance Volumes"))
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
					if (ImGui::Button(ICON_WAND " Bake Reflection Captures"))
						RequestLightingBake(World, ELightingBakeContent::ReflectionCaptures);
					ImGui::EndDisabled();
					ImGui::SameLine();
					GPUReflectionCapture* RuntimeCapture = World.SceneGPU->ReflectionCaptures.Get(Capture->ReflectionCaptureHandle);
					ImGui::TextDisabled(RuntimeCapture && RuntimeCapture->Radiance ? "Baked" : "Not baked");
				}
				if (AFoliageVolume* Foliage = Reflection::Cast<AFoliageVolume>(Level.SelectedThing))
				{
					// Renders the Foliage Ground meshes top-down within the next frame; see FoliageCaptureSystem.
					static std::string CaptureError;
					ImGui::PushID("FoliageCapture");
					ImGui::Separator();
					FoliageCaptureSystem& Capture = World.FoliageCapture;
					ImGui::BeginDisabled(Capture.IsPending() || IsPlaying(Level));
					if (ImGui::Button(ICON_WAND " Capture Ground"))
					{
						CaptureError.clear();
						if (Capture.Request(World, *Foliage, GCurrentLevelPath, &CaptureError))
							Level.ThingEdit.MarkChanged("Capture foliage ground"); // the volume now points at its height map
					}
					ImGui::EndDisabled();
					ImGui::SameLine();
					const iVector2 Size = Foliage->GetHeightmapSize();
					const HFoliageHeightmap* Heightmap = Foliage->Heightmap.Get();
					if (Capture.IsPending())
						ImGui::TextDisabled("Capturing...");
					else if (Heightmap != nullptr)
						ImGui::TextDisabled(Heightmap->Width == Size.X && Heightmap->Height == Size.Y ? "Captured %dx%d" : "Captured %dx%d, now %dx%d: capture again",
							Heightmap->Width, Heightmap->Height, Size.X, Size.Y);
					else
						ImGui::TextDisabled("Not captured (%dx%d)", Size.X, Size.Y);
					const HFoliageCaptureResult& Last = Capture.GetLastResult();
					if (!Capture.IsPending() && Last.VolumeGuid == (u64)Foliage->Guid)
						Editor::TextFaint("Last capture: %.0f%% ground, heights %.2f to %.2f m, %d ground primitives",
							Last.Coverage * 100.0f, Last.MinHeight, Last.MaxHeight, Last.GroundPrimitives);
					if (!CaptureError.empty())
						ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s", CaptureError.c_str());
					ImGui::PopID();
				}
				if (AWater* Water = Reflection::Cast<AWater>(Level.SelectedThing))
				{
					// Traces the land around the water over the next frames; see WaterBakeSystem.
					static std::string BakeError;
					static u64    CheckedWater = 0;
					static double CheckedAt = 0;
					static u32    Surroundings = 0;
					ImGui::PushID("WaterBake");
					ImGui::Separator();
					WaterBakeSystem& Bake = World.WaterBake;
					ImGui::BeginDisabled(Bake.IsPending() || IsPlaying(Level));
					if (ImGui::Button(ICON_WAND " Bake Water"))
					{
						BakeError.clear();
						// next to the file that has it: of a tile, or the level
						const auto Home = Level.TileHomes.find(Water->Guid);
						if (Bake.Request(World, *Water, Home != Level.TileHomes.end() ? Home->second.Path.string() : GCurrentLevelPath, &BakeError))
							Level.ThingEdit.MarkChanged("Bake water"); // the water now points at its map
					}
					ImGui::EndDisabled();
					ImGui::SetItemTooltip("Finds how deep the water is, where its shores are and how far the wind blows over it.\nWaves then shrink in the shallows and turn towards the beach, and it is calmer behind land.\nWater with a Flow Speed is simulated too: it runs around rocks, foams in rapids and falls. That takes some seconds.");
					ImGui::SameLine();
					const HWaterMap* Map = Water->Map.Get();
					if (Bake.IsPending(Water->Guid))
						ImGui::ProgressBar(Bake.GetProgress(), ImVec2(-1, 0));
					else if (Bake.IsPending())
						ImGui::TextDisabled("Baking another water...");
					else if (Map == nullptr)
						ImGui::TextDisabled("Not baked");
					else
					{
						// The level may have changed: looked at now and then, it goes through all meshes
						if (CheckedWater != (u64)Water->Guid || ImGui::GetTime() - CheckedAt > 1.0)
						{
							CheckedWater = Water->Guid;
							CheckedAt    = ImGui::GetTime();
							Surroundings = GetWaterSurroundings(World, *Water, *Map);
						}
						const char* Old = !Water->IsMapInPlace() ? "The water was turned or scaled: not used, bake again" :
							Map->TexelSize != Water->GetMapTexelSize() ? "Texel size changed: bake again" :
							Map->FlowSpeed != (Water->Ocean ? 0.0f : fabsf(Water->FlowSpeed)) ? "Flow speed changed: bake again" :
							Map->FlowSpeed != 0 && Map->ShapeDetail != Water->GetShapeDetail() ? "Shape detail changed: bake again" :
							Map->FlowSpeed != 0 && Map->Source != GetWaterSource(*Water->Mesh.Get()) ? "Its mesh changed: bake again" :
							Map->Surroundings != Surroundings ? "The land near it changed: bake again" : nullptr;
						if (Old != nullptr)
							ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s", Old);
						else
							ImGui::TextDisabled("Baked, %.3g m texels", Map->TexelSize);
					}
					const HWaterBakeResult& Last = Bake.GetLastResult();
					if (!Bake.IsPending() && Last.WaterGuid == (u64)Water->Guid)
					{
						Editor::TextFaint("Last bake: %d tiles, %.1f MB, deepest %.1f m, %.1f s", Last.Tiles, Last.Bytes / 1048576.0, Last.Deepest, Last.Seconds);
						if (Last.Fastest > 0)
						{
							Editor::TextFaint("Up to %.1f m/s, waves to %.1f m, level off by %.2f m", Last.Fastest, Last.Highest, Last.Mismatch);
							ImGui::SetItemTooltip("How far the water that the bed makes is from the mesh. If it's a lot, the mesh doesn't slope as its bed does.");
						}
					}
					if (const Mesh2* Shaped = Water->ShapedMesh.Get(); Shaped != nullptr && !Bake.IsPending())
					{
						int Triangles = 0, Authored = 0;
						for (const MeshPrimitive& Primitive : Shaped->Primitives)
							Triangles += (int)Primitive.Clusters.SourceIndexCount / 3;
						for (const MeshPrimitive& Primitive : Water->Mesh->Primitives)
							Authored += (int)Primitive.Clusters.SourceIndexCount / 3;
						if (Last.WaterGuid == (u64)Water->Guid && Last.Length > 0)
							Editor::TextFaint("%d triangles, the authored mesh has %d; %.0f per km", Triangles, Authored, Triangles / Last.Length * 1000);
						else
							Editor::TextFaint("%d triangles, the authored mesh has %d", Triangles, Authored);
						ImGui::SetItemTooltip("Of the mesh that the bake shaped. A larger Shape Detail makes fewer.");
					}
					const std::string& Error = BakeError.empty() ? Bake.GetLastError() : BakeError;
					if (!Error.empty())
						ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s", Error.c_str());
					ImGui::PopID();
				}
				ImGui::EndDisabled();
				if (SelectParent != nullptr)
					Level.SetSelectedThing(SelectParent);
			}
			else
			{
				ImGui::Spacing();
				ImGui::TextDisabled("Nothing selected");
				Editor::TextFaint("Click a thing in the viewport or in Things.");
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
			if (ImGui::Button(ICON_GRID_3 " Build Layout"))
				ApplyLightmapLayout(World, BuildLightmapLayout(World, LevelDocument.Lightmaps));
			ImGui::SameLine();
			if (ImGui::Button(ICON_LIGHTBULB " Bake Lightmaps"))
				RequestLightingBake(World, ELightingBakeContent::Lightmaps);
			if (!Bake.GetLastError().empty())
				ImGui::TextColored(DebugUI::GetTheme().ErrorText, "Last bake failed: %s", Bake.GetLastError().c_str());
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
			ImGui::TextColored(DebugUI::GetTheme().Warning, "%d lightmapped instances left out:", (int)Layout.Warnings.size());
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
				if (ImGui::Button(ICON_PLUS " Create Explicit ALevelThing Template"))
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
			if (LevelDocument->TileLayers.empty())
			{
				ImGui::SeparatorText("World Tiles");
				ImGui::BeginDisabled(IsPlaying(Level));
				if (ImGui::Button(ICON_MAP " Add Tile Layers and Save"))
				{
					LevelDocument->TileLayers = GetDefaultWorldTileLayers();
					if (SaveLevel(Level, World))
						OpenTiles(Level, World);
				}
				ImGui::EndDisabled();
				if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
					ImGui::SetTooltip("For a world too big for one level: new things are saved in tiles that load around the viewer.\nWhat the level has now stays in it.");
			}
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
					Debug.AddMesh(WorldTransform, Primitive.GPU, HighlightColour, true);
				}
			}
		}

		for (AThing* Child : Thing->Children)
		{
			DrawSelectedThingMeshHighlights(Debug, Child);
		}
	}

	// A spatial event's distances: full volume inside the inner rings, silent outside the outer ones.
	static void DrawSoundEmitterDebug(DebugRender& Debug, ASoundEmitter* Emitter)
	{
		const Vector3 Origin = Emitter->GetWorldTransform().Position;
		const Vector4 Colour(0.94f, 0.53f, 0.42f, 0.9f);
		Debug.AddSphere(Origin, 0.08f, Colour);

		const SoundEvent* Event = Emitter->Event.Get();
		if (Event == nullptr || !Event->Playback.bSpatial)
			return;

		// Three rings a radius, one in each axis plane (an arc is drawn in its frame's XY plane)
		const auto AddRings = [&](float Radius, const Vector4& RingColour)
		{
			const float Thickness = Math::Max(0.02f, Radius * 0.004f);
			const Vector3 Axes[3][2] = {
				{ Vector3(1, 0, 0), Vector3(0, 1, 0) },
				{ Vector3(1, 0, 0), Vector3(0, 0, 1) },
				{ Vector3(0, 1, 0), Vector3(0, 0, 1) },
			};
			for (const auto& Plane : Axes)
			{
				Matrix Frame(1.0f);
				Frame.SetColumn(0, Vector4(Plane[0], 0));
				Frame.SetColumn(1, Vector4(Plane[1], 0));
				Frame.SetColumn(2, Vector4(Vector3::Cross(Plane[0], Plane[1]), 0));
				Frame.SetColumn(3, Vector4(Origin, 1));
				Debug.AddArc(Frame, Radius, Thickness, 0.0f, Math::FPi * 2.0f, RingColour);
			}
		};
		AddRings(Event->Playback.MinDistance, Colour);
		AddRings(Event->Playback.MaxDistance, Vector4(Colour.XYZ(), 0.35f));
	}

	// An arrow of Length along Direction, both sides of its middle
	static void DrawDirectionArrow(DebugRender& Debug, const Vector3& Middle, const Vector3& Direction, float Length, const Vector4& Colour)
	{
		const Vector3 Side = Vector3::Cross(Vector3(0, 1, 0), Direction).Normalized();
		const Vector3 Tip  = Middle + Direction * (Length * 0.5f);
		const float   Width = Length * 0.012f;
		Debug.AddLineFromTo(Middle - Direction * (Length * 0.5f), Tip, Width, Colour);
		Debug.AddLineFromTo(Tip, Tip - (Direction - Side * 0.6f) * (Length * 0.25f), Width, Colour);
		Debug.AddLineFromTo(Tip, Tip - (Direction + Side * 0.6f) * (Length * 0.25f), Width, Colour);
	}

	static void DrawWindDebug(DebugRender& Debug, AWind* Wind)
	{
		DrawDirectionArrow(Debug, Wind->GetWorldTransform().Position, Wind->GetDirection(), 2.0f, Vector4(0.55f, 0.85f, 1.0f, 0.9f));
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
						World.MainView.DebugRender.AddMesh(Thing->GetWorldTransform().GetMatrix(), Primitive.GPU, Vector4(1, 1, 1, 1), true);
		}
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Workspace callbacks

	// Camera speed from the mouse wheel, while the viewport has focus. Keys are actions (MakeLevelActions).
	// While playing, the game's (ProcessPlayEvent).
	static void ProcessLevelEvent(HLevelEditorState& Level, const SDL_Event& Event)
	{
		if (IsViewingGame(Level))
		{
			ProcessPlayEvent(Level, Event);
			return;
		}

		if (!Level.bIsViewportFocused)
			return;

		if (Event.type == SDL_EVENT_MOUSE_WHEEL)
		{
			Level.CameraSpeed += float(Event.wheel.y);
			Level.CameraSpeed = Math::Clamp(Level.CameraSpeed, Level.MinCameraSpeed, Level.MaxCameraSpeed);
		}
	}

	// Projection from the viewport size of the last frame (the audio listener follows the main
	// view, see EngineWorld::EndFrame). While playing, the game's view.
	static void UpdateLevelCamera(HLevelEditorState& Level, EngineWorld& World)
	{
		Level.ValidateSelectedThing(World);

		if (IsViewingGame(Level))
		{
			ApplyGameView(World, Level.Play->TheGame->GetView(), World.MainView.OutputSize);
			return;
		}

		Camera& camera = Level.ViewportCamera;
		const iVector2 ViewportSize = World.MainView.OutputSize;
		camera.Perspective(60, ViewportSize.X / (float)ViewportSize.Y, 0.05f, 1000.0f);
		camera.Update();
	}

	// Debug geometry and the world view, into the shell's main graph.
	static void AddLevelRenderPasses(HLevelEditorState& Level, EngineWorld& World, RenderGraph& Graph)
	{
		Level.ValidateSelectedThing(World);
		if (!IsViewingGame(Level))
		{
			DrawDebugObjects(World, Level);
			if (!Level.CaptureThumbnailPath.empty())
				World.MainView.DebugRender.Clear(); // the thumbnail shows the level, not the editor's drawings

			// While playing, the game's view is set (UpdateLevelCamera)
			// World.MainView.RenderSize = World.MainView.OutputSize; // TODO: think of this logic
			World.MainView.CameraPrev = World.MainView.CameraCur;
			World.MainView.CameraCur = Level.ViewportCamera;
		}

		if (Level.bPathTracing)
		{
			if (!Level.PathTracingContext)
				Level.PathTracingContext = std::make_unique<PathTracingRenderContext>(World.Device);

			World.MainView.RenderSize = World.MainView.OutputSize;
			UploadGPUSceneRG(Graph, World.MainView, nullptr, true);
			World.LightingBake.AddPasses(Graph, World);
			World.FoliageCapture.AddPasses(Graph, World);
			World.WaterBake.AddPasses(Graph, World);
			Level.FinalTexture = RenderPathTraced(Graph, World.MainView, *Level.PathTracingContext);
		}
		else
		{
			if (!Level.DeferredContext)
				Level.DeferredContext = std::make_unique<DeferredRenderContext>(World.Device);

			PrepareDeferredView(World.MainView);
			UploadGPUSceneRG(Graph, World.MainView, Level.DeferredContext.get());
			World.LightingBake.AddPasses(Graph, World);
			World.FoliageCapture.AddPasses(Graph, World);
			World.WaterBake.AddPasses(Graph, World);
			Level.FinalTexture = RenderDeferred(Graph, World.MainView, *Level.DeferredContext);
		}

		if (!Level.CaptureThumbnailPath.empty())
		{
			// Only while the saved level is still the one open
			const bool bSameLevel = AssetSystem::Get().IsPathInBakedFolder(GCurrentLevelPath)
				&& AssetSystem::Get().MakePathRelativeToBakedFolder(GCurrentLevelPath) == Level.CaptureThumbnailPath;
			if (bSameLevel && Editor::AssetThumbnails != nullptr)
				Editor::AssetThumbnails->CaptureView(Level.CaptureThumbnailPath, Graph, Level.FinalTexture);
			Level.CaptureThumbnailPath.clear();
		}
	}

	static void FetchLevelRenderTexture(HLevelEditorState& Level, RenderGraph& Graph)
	{
		if (IsViewingGame(Level) && Level.FinalTexture != -1)
			Level.Play->GameImage = Graph.GetTextureAfterExecutionShared(Level.FinalTexture);
		Level.RenderTexture = Level.FinalTexture != -1 ? Graph.GetTextureAfterExecution(Level.FinalTexture) : nullptr;
		Level.FinalTexture = -1;
		Level.bRenderTextureFresh = true;
	}

	// Runs every frame between the graph and the UI. A frame the level did not render in (another
	// workspace was active) leaves RenderTexture pointing at a texture the graph frees after a few
	// frames; the frame that switches back to the level draws its windows before it renders again.
	static void DropStaleRenderTexture(HLevelEditorState& Level)
	{
		if (!Level.bRenderTextureFresh)
			Level.RenderTexture = nullptr;
		Level.bRenderTextureFresh = false;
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
		DrawTilesWindow(World, Level);

		EndLevelEdits(Level, World);
		Editor.bViewportFocused = Level.bIsViewportFocused || Level.bIsOutlinerFocused;
		ApplyPlayInput(Editor, Level);
	}

	// -level=<path in Data> opens a level on the first frame; -select=<name> then selects a thing by name.
	static void OpenStartupLevel(HLevelEditorState& Level, EngineWorld& World)
	{
		static bool bDone = false;
		if (bDone || !GCurrentProject)
			return;
		bDone = true;

		std::string RelativePath = GCommandLine.GetArgValue("-level");
		if (RelativePath.empty())
			RelativePath = GCurrentProject->StartLevel;
		if (RelativePath.empty() || !OpenLevelForEdit(Level, World, std::filesystem::path(GCurrentProject->DataPath) / RelativePath))
			return;

		const std::string SelectName = GCommandLine.GetArgValue("-select");
		for (int i = 0; i < World.AllThings.Size() && !SelectName.empty(); i++)
		{
			AThing* Thing = World.AllThings.Data()[i];
			if (Thing->Name == SelectName)
			{
				Level.SetSelectedThing(Thing);
				break;
			}
		}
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
		New.Icon = ICON_FILE;
		HEditorAction Open = MakeLevelAction(State, "File", "Open Level...", {}, OpenLevelWithDialog);
		Open.Icon = ICON_FOLDER_OPEN;
		HEditorAction Save = MakeLevelAction(State, "File", "Save Level", { { SDLK_S, ShortcutCtrl } }, SaveLevel);
		Save.Icon = ICON_SAVE;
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

		HEditorAction Undo = MakeLevelAction(State, "Edit", "Undo", { { SDLK_Z, ShortcutCtrl } }, [](HLevelEditorState& Level, EngineWorld& World) { UndoLevelStep(Level, World, true); });
		Undo.Icon = ICON_UNDO;
		Undo.bRepeat = true;
		Undo.CanExecute = [State](HEditorState&, EngineWorld&) { return State->History.CanUndo() && !IsLevelInteractionActive() && !IsPlaying(*State); };
		Undo.Label = [State](HEditorState&, EngineWorld&) { return State->History.CanUndo() ? "Undo " + State->History.GetUndoName() : std::string("Undo"); };
		Actions.push_back(std::move(Undo));

		HEditorAction Redo = MakeLevelAction(State, "Edit", "Redo", { { SDLK_Y, ShortcutCtrl }, { SDLK_Z, ShortcutCtrl | ShortcutShift } }, [](HLevelEditorState& Level, EngineWorld& World) { UndoLevelStep(Level, World, false); });
		Redo.Icon = ICON_REDO;
		Redo.bRepeat = true;
		Redo.CanExecute = [State](HEditorState&, EngineWorld&) { return State->History.CanRedo() && !IsLevelInteractionActive() && !IsPlaying(*State); };
		Redo.Label = [State](HEditorState&, EngineWorld&) { return State->History.CanRedo() ? "Redo " + State->History.GetRedoName() : std::string("Redo"); };
		Actions.push_back(std::move(Redo));

		// Clipboard and selection. Not during a drag or while typing (text fields keep these keys).
		const HEditorAction::Predicate CanEditSelection = [State](HEditorState&, EngineWorld&) { return HasSavedSelection(*State) && !IsLevelInteractionActive(); };

		HEditorAction Cut = MakeLevelAction(State, "Edit", "Cut", { { SDLK_X, ShortcutCtrl } }, CutSelectedThings);
		Cut.Icon = ICON_CUT;
		Cut.bSeparatorBefore = true;
		Cut.CanExecute = CanEditSelection;
		Actions.push_back(std::move(Cut));

		HEditorAction Copy = MakeLevelAction(State, "Edit", "Copy", { { SDLK_C, ShortcutCtrl } }, CopySelectedThings);
		Copy.Icon = ICON_COPY;
		Copy.CanExecute = [State](HEditorState&, EngineWorld&) { return HasSavedSelection(*State, true); };
		Actions.push_back(std::move(Copy));

		HEditorAction Paste = MakeLevelAction(State, "Edit", "Paste", { { SDLK_V, ShortcutCtrl } }, PasteThings);
		Paste.Icon = ICON_PASTE;
		Paste.CanExecute = [](HEditorState&, EngineWorld&) { return ClipboardMayHoldThings() && !IsLevelInteractionActive(); };
		Actions.push_back(std::move(Paste));

		HEditorAction Duplicate = MakeLevelAction(State, "Edit", "Duplicate", { { SDLK_D, ShortcutCtrl } }, DuplicateSelectedThings);
		Duplicate.Icon = ICON_LAYERS;
		Duplicate.CanExecute = [State](HEditorState&, EngineWorld&) { return HasSavedSelection(*State, true) && !IsLevelInteractionActive(); };
		Actions.push_back(std::move(Duplicate));

		HEditorAction MoveToFolder = MakeLevelAction(State, "Edit", "Move to New Folder", { { SDLK_G, ShortcutCtrl } }, MoveSelectionToNewFolder);
		MoveToFolder.Icon = ICON_FOLDER_PLUS;
		MoveToFolder.CanExecute = CanEditSelection;
		Actions.push_back(std::move(MoveToFolder));

		HEditorAction Delete = MakeLevelAction(State, "Edit", "Delete", { { SDLK_DELETE, 0 } }, [](HLevelEditorState& Level, EngineWorld& World) { DeleteSelectedThings(Level, World); });
		Delete.Icon = ICON_TRASH;
		Delete.Scope = EEditorShortcutScope::Viewport;
		Delete.CanExecute = CanEditSelection;
		Actions.push_back(std::move(Delete));

		HEditorAction SelectAll = MakeLevelAction(State, "Edit", "Select All", { { SDLK_A, ShortcutCtrl } }, SelectAllThings);
		SelectAll.bSeparatorBefore = true;
		Actions.push_back(std::move(SelectAll));

		HEditorAction Deselect = MakeLevelAction(State, "Edit", "Deselect", { { SDLK_ESCAPE, 0 } }, [](HLevelEditorState& Level, EngineWorld&) { Level.ClearSelectedThing(); });
		Deselect.Scope = EEditorShortcutScope::Viewport;
		Deselect.CanExecute = [State](HEditorState&, EngineWorld&) { return State->SelectedThing != nullptr; };
		Actions.push_back(std::move(Deselect));

		HEditorAction Focus = MakeLevelAction(State, "Edit", "Focus Selection", { { SDLK_F, 0 } }, [](HLevelEditorState& Level, EngineWorld&) { Level.FocusOnSelection(Level.ViewportCamera); });
		Focus.Icon = ICON_FOCUS;
		Focus.Scope = EEditorShortcutScope::Viewport;
		Focus.CanExecute = [State](HEditorState&, EngineWorld&) { return State->SelectedThing != nullptr; };
		Actions.push_back(std::move(Focus));

		HEditorAction Debug = MakeLevelAction(State, "View", "Debug Drawing", { { SDLK_G, 0 } }, [](HLevelEditorState& Level, EngineWorld&) { Level.bShowDebug = !Level.bShowDebug; });
		Debug.Scope = EEditorShortcutScope::Viewport;
		Debug.IsChecked = [State](HEditorState&, EngineWorld&) { return State->bShowDebug; };
		Actions.push_back(std::move(Debug));

		// Gizmo modes, shortcut only (the viewport toolbar shows them). Not while flying with the right mouse button.
		const std::pair<i32, ImGuizmo::OPERATION> GizmoKeys[] =
		{
			{ SDLK_Q, ImGuizmo::OPERATION::TRANSLATE },
			{ SDLK_W, ImGuizmo::OPERATION::ROTATE },
			{ SDLK_E, ImGuizmo::OPERATION::SCALE },
			{ SDLK_R, ImGuizmo::OPERATION::BOUNDS },
		};
		for (const auto& [Key, Operation] : GizmoKeys)
		{
			HEditorAction Gizmo = MakeLevelAction(State, "", GetGizmoStepVerb(Operation), { { Key, 0 } }, [Operation](HLevelEditorState& Level, EngineWorld&) { Level.GizmoOperation = Operation; });
			Gizmo.Scope = EEditorShortcutScope::Viewport;
			Gizmo.CanExecute = [](HEditorState&, EngineWorld&) { return (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_MASK(SDL_BUTTON_RIGHT)) == 0; };
			Actions.push_back(std::move(Gizmo));
		}

		// Play In Editor. While the game has the input these shortcuts are off: ProcessPlayEvent takes
		// Shift+Esc and F8 to F10 itself.
		const HEditorAction::Predicate CanPlay = [State](HEditorState&, EngineWorld& World)
		{
			return !IsPlaying(*State) && !State->Standalone && !State->PendingPlay && GetEditorConfig().CreateGame && !World.LightingBake.IsActive();
		};
		const HEditorAction::Predicate CanPlayStandalone = [State](HEditorState&, EngineWorld& World)
		{
			return !IsPlaying(*State) && !State->Standalone && !State->PendingPlay && !GetEditorConfig().StandaloneGame.empty() && !World.LightingBake.IsActive();
		};
		const HEditorAction::Predicate IsPlayingPredicate = [State](HEditorState&, EngineWorld&) { return IsPlaying(*State); };

		HEditorAction Play = MakeLevelAction(State, "Play", "Play", { { SDLK_P, ShortcutAlt } }, [](HLevelEditorState& Level, EngineWorld&) { Level.PendingPlay = false; });
		Play.Icon = ICON_PLAY;
		Play.CanExecute = CanPlay;
		Actions.push_back(std::move(Play));

		HEditorAction PlayHere = MakeLevelAction(State, "Play", "Play from Camera", { { SDLK_P, ShortcutAlt | ShortcutShift } }, [](HLevelEditorState& Level, EngineWorld&) { Level.PendingPlay = true; });
		PlayHere.Icon = ICON_CROSSHAIR;
		PlayHere.CanExecute = CanPlay;
		Actions.push_back(std::move(PlayHere));

		HEditorAction Standalone = MakeLevelAction(State, "Play", "Play Standalone", { { SDLK_P, ShortcutCtrl | ShortcutAlt } }, [](HLevelEditorState& Level, EngineWorld& World) { StartStandalone(Level, World, false); });
		Standalone.Icon = ICON_EXTERNAL;
		Standalone.CanExecute = CanPlayStandalone;
		Actions.push_back(std::move(Standalone));

		HEditorAction StandaloneHere = MakeLevelAction(State, "Play", "Play Standalone from Camera", {}, [](HLevelEditorState& Level, EngineWorld& World) { StartStandalone(Level, World, true); });
		StandaloneHere.CanExecute = CanPlayStandalone;
		Actions.push_back(std::move(StandaloneHere));

		HEditorAction Stop = MakeLevelAction(State, "Play", "Stop", { { SDLK_ESCAPE, ShortcutShift } }, [](HLevelEditorState& Level, EngineWorld&)
		{
			if (Level.Standalone)
				StopStandalone(Level);
			else
				Level.Play->Host->bQuitRequested = true;
		});
		Stop.Icon = ICON_SQUARE;
		Stop.bSeparatorBefore = true;
		Stop.CanExecute = [State](HEditorState&, EngineWorld&) { return IsPlaying(*State) || State->Standalone != nullptr; };
		Actions.push_back(std::move(Stop));

		HEditorAction Pause = MakeLevelAction(State, "Play", "Pause", { { SDLK_F9, 0 } }, [](HLevelEditorState& Level, EngineWorld&) { SetPlayPaused(Level, !Level.Play->bPaused); });
		Pause.Icon = ICON_PAUSE;
		Pause.CanExecute = IsPlayingPredicate;
		Pause.IsChecked = [State](HEditorState&, EngineWorld&) { return IsPlaying(*State) && State->Play->bPaused; };
		Actions.push_back(std::move(Pause));

		HEditorAction Step = MakeLevelAction(State, "Play", "Play One Frame", { { SDLK_F10, 0 } }, [](HLevelEditorState& Level, EngineWorld&) { StepPlayFrame(Level); });
		Step.Icon = ICON_STEP_FORWARD;
		Step.bRepeat = true;
		Step.CanExecute = IsPlayingPredicate;
		Actions.push_back(std::move(Step));

		HEditorAction Detach = MakeLevelAction(State, "Play", "Detach from Player", { { SDLK_F8, 0 } }, [](HLevelEditorState& Level, EngineWorld&) { SetPlayDetached(Level, !Level.Play->bDetached); });
		Detach.Icon = ICON_VIDEO;
		Detach.CanExecute = IsPlayingPredicate;
		Detach.IsChecked = [State](HEditorState&, EngineWorld&) { return IsPlaying(*State) && State->Play->bDetached; };
		Actions.push_back(std::move(Detach));

		return Actions;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Registration

	void RegisterLevelEditor()
	{
		GCommandLine.RegisterGlobalArg("-level", "Editor: level to open at start, relative to the project's Data folder");
		GCommandLine.RegisterGlobalArg("-select", "Editor: with -level, the name of a thing to select");

		auto State = std::make_shared<HLevelEditorState>();
		GLevelState = State.get();
		// Above the origin looking down at it, as a new game's level is laid out
		State->ViewportCamera.Pos = Vector3(0, 3, 8);
		State->ViewportCamera.Rot = Vector3(15, 0, 0);
		State->CameraTargetRot = State->ViewportCamera.Rot;
		State->ViewportCamera.Update();

		HEditorWorkspace Level;
		Level.Label       = ICON_BOXES " Level";
		Level.FocusWindow = EditorUI::ViewportWindow;
		Level.AssetTypes  = { Reflection::FindStruct<HLevel>() };

		Level.BuildDockLayout  = [State](HEditorState&, ImGuiID DockspaceId, const ImVec2& DockspaceSize) { BuildLevelDockLayout(*State, DockspaceId, DockspaceSize); };
		Level.UpdateAlways     = [State](HEditorState& Editor, EngineWorld& World)
		{
			DropStaleRenderTexture(*State);
			OpenStartupLevel(*State, World);
			State->ValidateSelectedThing(World);
			ApplyPlayInput(Editor, *State);
			UpdateStandalone(*State);
			UpdateTiles(Editor, *State, World);
		};
		Level.UpdateWorld      = [State](HEditorState& Editor, EngineWorld& World) { return UpdatePlayWorld(Editor, *State, World); };
		Level.Render           = [State](HEditorState& Editor, EngineWorld&, VkSemaphore Wait) { return RenderPlayUI(Editor, *State, Wait); };
		Level.Update           = [State](HEditorState&, EngineWorld& World) { UpdateLevelCamera(*State, World); };
		Level.ProcessEvent     = [State](HEditorState&, EngineWorld&, const SDL_Event& Event) { ProcessLevelEvent(*State, Event); };
		Level.AddRenderPasses  = [State](HEditorState&, EngineWorld& World, RenderGraph& Graph) { AddLevelRenderPasses(*State, World, Graph); };
		Level.AfterRenderGraph = [State](HEditorState&, EngineWorld&, RenderGraph& Graph) { FetchLevelRenderTexture(*State, Graph); };
		Level.DrawWindows      = [State](HEditorState& Editor, EngineWorld& World) { DrawLevelWindows(Editor, *State, World); };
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
		Level.Destroy = [State](HEditorState&, EngineWorld& World)
		{
			StopPlay(*State, World, false);
			StopStandalone(*State);
			CloseTiles(*State);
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
		RegisterEditorDebugDrawer<ASoundEmitter>("audio", DrawSoundEmitterDebug);
		RegisterEditorDebugDrawer<AWind>("wind", DrawWindDebug);
	}

}

#pragma once

// ColumbusEditor: the editor application as a library (target ColumbusEditor, folder Editor).
// A game's editor executable registers extensions, then hands over to the CLI or the editor:
//
//   RegisterDefaultEditorExtensions();   // level editor, asset editors, Types, built-in debug drawers
//   RegisterEditorWorkspace(...);        // game workspaces (tabs)
//   RegisterEditorDebugDrawer<T>(...);   // game debug drawers (LevelEditor.h)
//   if (auto Code = RunEditorCLI(argc, argv)) return *Code;
//   return RunEditor(argc, argv, Config);

#include "Core/Core.h"
#include "Core/Reflection.h"
#include "Graphics/UIIcons.h"
#include "Graphics/World.h"
#include "Scene/AssetIndex.h"
#include "Editor/AssetThumbnails.h"
#include "Game/Game.h"

#include "Lib/imgui/imgui.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

union SDL_Event;

namespace Columbus
{
	class RenderGraph;
	struct WindowVulkan;

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Window names

	// Stable ImGui identifiers: saved layouts and focus requests refer to these.
	namespace EditorUI
	{
		inline constexpr const char* WorkspaceWindow       = ICON_GRID " Workspace##EditorWorkspace";
		inline constexpr const char* ContentWindow         = "EditorContent##EditorContent";

		inline constexpr const char* ViewportWindow        = ICON_EYE " Viewport##EditorViewport";
		inline constexpr const char* ThingsWindow          = ICON_LIST_TREE " Things##EditorThings";
		inline constexpr const char* PropertiesWindow      = ICON_SLIDERS " Properties##EditorProperties";
		inline constexpr const char* LevelPropertiesWindow = ICON_LAYERS " Level##EditorLevelProperties";
		inline constexpr const char* TilesWindow           = ICON_MAP " World Tiles##EditorWorldTiles";
		inline constexpr const char* AssetsWindow          = ICON_FOLDER_OPEN " Assets##EditorAssets";
		inline constexpr const char* LogWindow             = ICON_LIST " Log##EditorLog";
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Editor state

	// Frame, input and window state owned by the shell and passed to every workspace callback.
	// Workspaces keep their own state (the level editor's camera and selection included).
	struct HEditorState
	{
		WindowVulkan* Window = nullptr; // the editor's window

		float DeltaTime = 0.0f;
		float EditorTime = 0.0f;
		u64 VramUsageBytes = 0;

		// Mouse input of the current frame
		Vector2 MouseMotion;
		bool LeftClicked = false;
		bool LeftReleased = false;
		bool bLeftMouseDown = false;
		float LeftMouseDragPixels = 0.0f;

		// Tools menu windows
		bool bShowLoadedAssets = false;
		bool bShowStats = false;
		bool bShowRenderGraphViz = false;
		bool bShowProjectSettings = false;
		bool bShowKeyboardShortcuts = false; // Help menu

		bool bUiThemeApplied = false;
		bool bMainDockBuilt = false;

		// Set by the active workspace while its viewport window has keyboard focus (as of the last
		// frame); viewport-scoped shortcuts need it.
		bool bViewportFocused = false;

		// Set by the level workspace while a game playing in the editor has the input: editor shortcuts
		// are off, and every event goes to the workspace's ProcessEvent (which gives it to the game).
		bool bGameHasInput = false;

		int ActiveWorkspace = 0;
		std::string PendingFocusWindow;

		// Keeps the current project's asset index (Intermediate/AssetIndex.db) up to date
		HAssetIndexer AssetIndexer;
		HAssetThumbnails Thumbnails;
	};

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Actions

	enum EEditorShortcutModifier : u8
	{
		ShortcutCtrl  = 1 << 0,
		ShortcutShift = 1 << 1,
		ShortcutAlt   = 1 << 2,
	};

	// A key (SDL_Keycode, such as SDLK_Z) with exactly these modifiers.
	struct HEditorShortcut
	{
		i32 Key = 0;
		u8 Modifiers = 0; // EEditorShortcutModifier bits
	};

	enum class EEditorShortcutScope
	{
		Workspace, // while the workspace is active and no text field is being edited
		Viewport,  // also only while the workspace's scene view has focus (HEditorState::bViewportFocused: the level editor's viewport or Things outliner)
	};

	// A command with optional menu entry and keyboard shortcuts. Workspace actions apply while their
	// workspace is active and take precedence; global ones (RegisterEditorAction) always apply.
	struct HEditorAction
	{
		using Predicate = std::function<bool(HEditorState&, EngineWorld&)>;
		using Callback = std::function<void(HEditorState&, EngineWorld&)>;

		std::string Menu; // menu bar menu, such as "Edit"; empty for a shortcut-only action
		std::string Name; // menu item text
		const char* Icon = nullptr; // menu item icon (UIIcons.h), optional
		std::vector<HEditorShortcut> Shortcuts; // the first one is shown in the menu
		EEditorShortcutScope Scope = EEditorShortcutScope::Workspace;
		bool bRepeat = false;           // also runs on key auto-repeat
		bool bSeparatorBefore = false;  // in its menu
		bool bAllowInTextInput = false; // its shortcuts also work while a text field has focus (Save)

		Callback Execute;
		Predicate CanExecute; // greyed out, and its shortcuts ignored, when false
		std::function<std::string(HEditorState&, EngineWorld&)> Label; // menu text instead of Name, such as "Undo Move Lamp"
		Predicate IsChecked; // a toggle: ticked in its menu while true
	};

	void RegisterEditorAction(HEditorAction Action);

	// "Ctrl+Shift+Z"
	std::string GetShortcutText(const HEditorShortcut& Shortcut);

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Workspaces

	// A tab of the workspace bar. Every callback is optional.
	struct HEditorWorkspace
	{
		using Callback = std::function<void(HEditorState&, EngineWorld&)>;
		using RenderGraphCallback = std::function<void(HEditorState&, EngineWorld&, RenderGraph&)>;

		const char* Label       = "";                     // tab label, including its icon
		const char* FocusWindow = EditorUI::ContentWindow; // focused when the workspace is opened

		std::vector<const Reflection::Struct*> AssetTypes; // asset types opened by OpenAsset

		Callback Update;       // every frame while active, before rendering
		Callback UpdateAlways; // every frame

		// Every frame, active or not, instead of the shell's world update (World.Update, transforms)
		// when it returns true: it has updated the world itself, or keeps it still. Play In Editor.
		std::function<bool(HEditorState&, EngineWorld&)> UpdateWorld;
		Callback Draw;         // body of the content window
		Callback DrawWindows;  // windows docked into the workspace's dockspace, after the content window
		Callback Destroy;      // at shutdown, while the device is alive

		// Every polled event while active, after ImGui has seen it.
		std::function<void(HEditorState&, EngineWorld&, const SDL_Event&)> ProcessEvent;

		// While active: passes added to the main graph before it executes, and the graph after it has
		// executed (to fetch its output textures). The level editor renders the world here.
		RenderGraphCallback AddRenderPasses;
		RenderGraphCallback AfterRenderGraph;

		// While active, after the main graph, for workspaces with their own graphs. Returns the semaphore to wait on next.
		std::function<VkSemaphore(HEditorState&, EngineWorld&, VkSemaphore)> Render;

		// Set to give the workspace a dockspace in the content window instead of Draw.
		std::function<void(HEditorState&, ImGuiID DockspaceId, const ImVec2& DockspaceSize)> BuildDockLayout;

		// Opens an asset of one of AssetTypes. Returns whether to switch to the workspace.
		std::function<bool(HEditorState&, EngineWorld&, const std::string& RelativePath)> OpenAsset;

		// The document the workspace edits, for the window title and ConfirmUnsavedChanges. A name
		// (empty: none) and whether it has unsaved changes. SaveDocument returns false when it was not
		// saved, such as when its file dialog was cancelled.
		std::function<std::string(HEditorState&, EngineWorld&)> DocumentName;
		std::function<bool(HEditorState&, EngineWorld&)> HasUnsavedChanges;
		std::function<bool(HEditorState&, EngineWorld&)> SaveDocument;

		// Menu entries and shortcuts while active.
		std::vector<HEditorAction> Actions;
	};

	// Workspaces appear in registration order. Returns the workspace's index.
	int RegisterEditorWorkspace(HEditorWorkspace Workspace);

	void QueueWorkspaceFocus(HEditorState& Editor, int Workspace);
	void FocusAssetBrowser(HEditorState& Editor);

	// Routes an asset to the workspace that registered its type. AssetType is detected from the file when null.
	bool OpenAssetInEditor(HEditorState& Editor, EngineWorld& World, const std::string& RelativePath, const Reflection::Struct* AssetType = nullptr);

	// Runs Continue once the unsaved changes of the workspace's document (every workspace's for -1) are
	// saved or discarded: at once when there are none, otherwise after asking Save / Don't Save / Cancel.
	// Cancel, or a save that does not happen, drops Continue. Call before replacing or closing documents.
	void ConfirmUnsavedChanges(HEditorState& Editor, EngineWorld& World, int Workspace, HEditorWorkspace::Callback Continue);

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Application

	struct HEditorConfig
	{
		std::function<void(EngineWorld&)> OnStartup; // after the project is loaded, before the first frame
		GameFactory CreateGame; // the game Play In Editor runs; none: Play is unavailable
		// The game's own program, for Play Standalone: relative to the editor's folder, without the
		// extension (.exe on Windows). Empty: Play Standalone is unavailable.
		std::string StandaloneGame;
		std::string DefaultProject; // the project folder when there is no -project
	};

	// The HEditorConfig of the running editor.
	const HEditorConfig& GetEditorConfig();

	// The level editor, asset editors, Types workspace and built-in debug drawers.
	void RegisterDefaultEditorExtensions();

	// Opens the editor window and runs until it closes. Register extensions first.
	int RunEditor(int argc, char** argv, const HEditorConfig& Config = {});

	// Runs the --cli command in argv and returns its exit code; nullopt when there is no --cli.
	// Register extensions first: render --overlay accepts the registered debug drawer categories.
	// DefaultProject: the project when there is no --project (HEditorConfig::DefaultProject); otherwise
	// the working directory.
	std::optional<int> RunEditorCLI(int argc, char** argv, const std::string& DefaultProject = std::string());

}

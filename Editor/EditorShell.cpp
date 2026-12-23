#include "Editor/EditorShell.h"
#include "Profiling/Profiling.h"
#include "Core/CommandLine.h"
#include "Editor/EditorPanels.h"
#include "Editor/LevelEditor.h"
#include "Editor/AssetEditors.h"

#include "Core/Util.h"
#include "Editor/CommonUI.h"
#include "Scene/Project.h"
#include "Scene/AssetImport.h"
#include "Graphics/Window.h"
#include "Graphics/RenderPasses/RenderPasses.h"
#include "Graphics/DebugUI.h"
#include "Common/Image/Image.h"

#include "Input/Input.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <dwmapi.h>
#endif

#include "Lib/imgui/imgui_internal.h"
#include "Lib/imgui/backends/imgui_impl_vulkan.h"
#include "Lib/implot/implot.h"
#include "Lib/ImGuizmo/src/ImGuizmo.h"
#include "Lib/nativefiledialog/src/include/nfd.h"

#include <cstring>
#include <filesystem>

// Global: the render CLI reports this counter too.
DECLARE_CPU_PROFILING_COUNTER(CpuCounter_Scene_Total);
IMPLEMENT_CPU_PROFILING_COUNTER("Total Frame", "SceneCPU", CpuCounter_Scene_Total);

// ROADMAP
// + basic editor
// - sound event editor
// + particle editor
// + localisation editor
// - animation editor
// + mesh/material editor (data binding)
// + texture editor (compression description)
// + level editor, world generator/preview
// - navmesh generation
// + data type preview
// + lighting data generation
// + cooking

// improvements:
// - unify some generic points between game/editor/other
// + several worlds(?) support for different editors
// + type icons
// + type world debug drawers
// + engine logo for fun


// PHYSICS TODO:
// + shape serialisation - do we add pointers/virtual support to our serialisation?
// + add as a property to the meshes
// + build rigidbodies/collision from the given descriptions
// - allow levels to have collision-only data (from Blender)
// - level collisions must differentiate with materials
// - test all edge cases
// + run a few simulations
// + convex
// + trimesh static
// + editor still to use trimeshes (static) for picking!
// - constraints

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Workspace registry

	static std::vector<HEditorWorkspace> GWorkspaces;
	static HEditorConfig GEditorConfig;

	const HEditorConfig& GetEditorConfig()
	{
		return GEditorConfig;
	}
	static std::vector<HEditorAction> GGlobalActions;

	int RegisterEditorWorkspace(HEditorWorkspace Workspace)
	{
		GWorkspaces.push_back(std::move(Workspace));
		return (int)GWorkspaces.size() - 1;
	}

	void RegisterEditorAction(HEditorAction Action)
	{
		GGlobalActions.push_back(std::move(Action));
	}

	void QueueWorkspaceFocus(HEditorState& Editor, int Workspace)
	{
		if (Workspace < 0 || Workspace >= (int)GWorkspaces.size())
			return;

		Editor.ActiveWorkspace = Workspace;
		Editor.PendingFocusWindow = GWorkspaces[Workspace].FocusWindow;
	}

	void FocusAssetBrowser(HEditorState& Editor)
	{
		Editor.ActiveWorkspace = GetLevelWorkspace();
		Editor.PendingFocusWindow = EditorUI::AssetsWindow;
	}

	bool OpenAssetInEditor(HEditorState& Editor, EngineWorld& World, const std::string& RelativePath, const Reflection::Struct* AssetType)
	{
		if (RelativePath.empty())
			return false;

		const Reflection::Struct* Type = AssetType;
		if (Type == nullptr)
		{
			const std::filesystem::path AbsolutePath = std::filesystem::path(GCurrentProject->DataPath) / RelativePath;
			Type = GetAssetTypeFromPath(AbsolutePath.string());
		}

		for (int Index = 0; Index < (int)GWorkspaces.size(); Index++)
		{
			const HEditorWorkspace& Workspace = GWorkspaces[Index];
			if (!Workspace.OpenAsset || std::find(Workspace.AssetTypes.begin(), Workspace.AssetTypes.end(), Type) == Workspace.AssetTypes.end())
				continue;

			if (Workspace.OpenAsset(Editor, World, RelativePath))
			{
				QueueWorkspaceFocus(Editor, Index);
				return true;
			}
			return false;
		}

		return false;
	}

	void RegisterDefaultEditorExtensions()
	{
		RegisterLevelEditor();
		RegisterAssetEditorWorkspaces();

		HEditorWorkspace Types;
		Types.Label = ICON_LIST " Types";
		Types.Draw  = [](HEditorState&, EngineWorld&) { DrawTypesWorkspace(); };
		RegisterEditorWorkspace(std::move(Types));

		HEditorAction Console;
		Console.Name = "Focus Console";
		Console.Shortcuts = { HEditorShortcut{ SDLK_GRAVE, 0 } };
		Console.Execute = [](HEditorState&, EngineWorld&) { FocusEditorConsole(); };
		RegisterEditorAction(std::move(Console));

		GCommandLine.RegisterGlobalArg("-open", "Editor: assets to open at start, relative to the project's Data folder and separated by ';'");
		GCommandLine.RegisterGlobalArg("-workspace", "Editor: workspace to show at start, by name (Level, Textures, Types...)");
	}

	// -open=a;b: each asset in its editor, the last one's workspace shown.
	static void OpenStartupAssets(HEditorState& Editor, EngineWorld& World)
	{
		static bool bDone = false;
		if (bDone || !GCurrentProject)
			return;
		bDone = true;

		const std::string List = GCommandLine.GetArgValue("-open");
		size_t Start = 0;
		while (Start < List.size())
		{
			size_t End = List.find(';', Start);
			if (End == std::string::npos)
				End = List.size();
			const std::string Path = List.substr(Start, End - Start);
			if (!Path.empty() && !OpenAssetInEditor(Editor, World, Path))
				Log::Warning("-open: cannot open %s in an editor", Path.c_str());
			Start = End + 1;
		}

		const auto Lower = [](std::string Text) { for (char& C : Text) C = (char)tolower((unsigned char)C); return Text; };
		const std::string Workspace = Lower(GCommandLine.GetArgValue("-workspace"));
		if (Workspace.empty())
			return;
		for (int Index = 0; Index < (int)GWorkspaces.size(); Index++)
		{
			const std::string Label = Lower(GWorkspaces[Index].Label);
			// Labels start with an icon: match the name after it.
			if (Label.size() >= Workspace.size() && Label.compare(Label.size() - Workspace.size(), Workspace.size(), Workspace) == 0)
			{
				QueueWorkspaceFocus(Editor, Index);
				return;
			}
		}
		Log::Warning("-workspace: no workspace named %s", Workspace.c_str());
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Actions and shortcuts

	std::string GetShortcutText(const HEditorShortcut& Shortcut)
	{
		std::string Text;
		if (Shortcut.Modifiers & ShortcutCtrl)  Text += "Ctrl+";
		if (Shortcut.Modifiers & ShortcutShift) Text += "Shift+";
		if (Shortcut.Modifiers & ShortcutAlt)   Text += "Alt+";

		const char* KeyName = SDL_GetKeyName((SDL_Keycode)Shortcut.Key);
		Text += (KeyName && KeyName[0]) ? KeyName : "?";
		return Text;
	}

	static bool CanExecuteAction(HEditorAction& Action, HEditorState& Editor, EngineWorld& World)
	{
		return Action.Execute && (!Action.CanExecute || Action.CanExecute(Editor, World));
	}

	// Runs the action bound to a key press. Returns whether an action took the key, which it does even
	// when it cannot run now, so that the key does not reach a lower-priority action.
	static bool RunActionShortcut(std::vector<HEditorAction>& Actions, HEditorState& Editor, EngineWorld& World, const SDL_KeyboardEvent& Key, bool bTextInput)
	{
		const u16 Mods = Key.mod;
		const u8 Pressed = ((Mods & SDL_KMOD_CTRL) ? ShortcutCtrl : 0) | ((Mods & SDL_KMOD_SHIFT) ? ShortcutShift : 0) | ((Mods & SDL_KMOD_ALT) ? ShortcutAlt : 0);

		for (HEditorAction& Action : Actions)
		{
			const bool bBound = std::any_of(Action.Shortcuts.begin(), Action.Shortcuts.end(), [&](const HEditorShortcut& Shortcut)
			{
				return Shortcut.Key == (i32)Key.key && Shortcut.Modifiers == Pressed;
			});
			if (!bBound || (bTextInput && !Action.bAllowInTextInput))
				continue;

			if (Action.Scope == EEditorShortcutScope::Viewport && !Editor.bViewportFocused)
				continue;

			if ((!Key.repeat || Action.bRepeat) && CanExecuteAction(Action, Editor, World))
				Action.Execute(Editor, World);
			return true;
		}

		return false;
	}

	// The active workspace's actions first, then global ones. Text fields keep their own keys, except
	// for actions that allow them; a modal window (such as the unsaved changes prompt) takes every key.
	static bool RunEditorShortcut(HEditorState& Editor, EngineWorld& World, const SDL_Event& Event)
	{
		if (Event.type != SDL_EVENT_KEY_DOWN || ImGui::GetTopMostPopupModal() != nullptr || Editor.bGameHasInput)
			return false;

		const bool bTextInput = ImGui::GetIO().WantTextInput;
		return RunActionShortcut(GWorkspaces[Editor.ActiveWorkspace].Actions, Editor, World, Event.key, bTextInput)
			|| RunActionShortcut(GGlobalActions, Editor, World, Event.key, bTextInput);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Unsaved changes

	// One request at a time: the documents it covers are asked about in workspace order.
	struct HUnsavedChangesPrompt
	{
		bool bActive = false;
		int Scope = -1;             // the workspace the request covers, -1 for all
		int Workspace = -1;         // the one being asked about
		std::vector<int> Discarded; // answered Don't Save
		HEditorWorkspace::Callback Continue;
		// After a Save the prompt goes on a frame later, so the saved document is drawn once more
		// before it can be replaced: a saved level captures its view then (see SaveLevel)
		bool bAdvanceNextFrame = false;
	};

	static HUnsavedChangesPrompt GUnsavedPrompt;

	static bool HasUnsavedDocument(int Index, HEditorState& Editor, EngineWorld& World)
	{
		const HEditorWorkspace& Workspace = GWorkspaces[Index];
		return Workspace.HasUnsavedChanges && Workspace.HasUnsavedChanges(Editor, World);
	}

	static std::string GetDocumentName(int Index, HEditorState& Editor, EngineWorld& World)
	{
		const HEditorWorkspace& Workspace = GWorkspaces[Index];
		return Workspace.DocumentName ? Workspace.DocumentName(Editor, World) : std::string();
	}

	// Asks about the next unsaved document of the request, or runs its continuation when none is left.
	static void AdvanceUnsavedChangesPrompt(HEditorState& Editor, EngineWorld& World)
	{
		for (int Index = 0; Index < (int)GWorkspaces.size(); Index++)
		{
			const bool bInScope = GUnsavedPrompt.Scope < 0 || GUnsavedPrompt.Scope == Index;
			const bool bDiscarded = std::find(GUnsavedPrompt.Discarded.begin(), GUnsavedPrompt.Discarded.end(), Index) != GUnsavedPrompt.Discarded.end();
			if (bInScope && !bDiscarded && HasUnsavedDocument(Index, Editor, World))
			{
				GUnsavedPrompt.Workspace = Index;
				return;
			}
		}

		HEditorWorkspace::Callback Continue = std::move(GUnsavedPrompt.Continue);
		GUnsavedPrompt = {};
		if (Continue)
			Continue(Editor, World);
	}

	void ConfirmUnsavedChanges(HEditorState& Editor, EngineWorld& World, int Workspace, HEditorWorkspace::Callback Continue)
	{
		if (GUnsavedPrompt.bActive)
			return; // already asking; the user answers that first

		GUnsavedPrompt = {};
		GUnsavedPrompt.bActive = true;
		GUnsavedPrompt.Scope = Workspace;
		GUnsavedPrompt.Continue = std::move(Continue);
		AdvanceUnsavedChangesPrompt(Editor, World);
	}

	// " - " separated window title part: the first document a workspace has open, * when modified.
	static std::string GetDocumentTitle(HEditorState& Editor, EngineWorld& World)
	{
		for (int Index = 0; Index < (int)GWorkspaces.size(); Index++)
		{
			const std::string Name = GetDocumentName(Index, Editor, World);
			if (!Name.empty())
				return Name + (HasUnsavedDocument(Index, Editor, World) ? "*" : "");
		}
		return std::string();
	}

	static void DrawUnsavedChangesPrompt(HEditorState& Editor, EngineWorld& World)
	{
		if (!GUnsavedPrompt.bActive)
			return;
		if (GUnsavedPrompt.bAdvanceNextFrame)
		{
			GUnsavedPrompt.bAdvanceNextFrame = false;
			AdvanceUnsavedChangesPrompt(Editor, World);
			return;
		}

		const char* PopupName = "Unsaved Changes##Prompt";
		if (!ImGui::IsPopupOpen(PopupName))
			ImGui::OpenPopup(PopupName);

		enum class EChoice { None, Save, Discard, Cancel };
		EChoice Choice = EChoice::None;

		const ImGuiViewport* Viewport = ImGui::GetMainViewport();
		ImGui::SetNextWindowPos(ImVec2(Viewport->Pos.x + Viewport->Size.x * 0.5f, Viewport->Pos.y + Viewport->Size.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
		if (ImGui::BeginPopupModal(PopupName, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking))
		{
			std::string Name = GetDocumentName(GUnsavedPrompt.Workspace, Editor, World);
			if (Name.empty())
				Name = "this document";

			ImGui::Text(ICON_WARNING "  Save changes to %s?", Name.c_str());
			ImGui::TextDisabled("Your changes are lost if you don't save them.");
			ImGui::Spacing();

			if (ImGui::Button(ICON_SAVE " Save", ImVec2(110.0f, 0.0f)))
				Choice = EChoice::Save;
			ImGui::SetItemDefaultFocus();
			ImGui::SameLine();
			if (ImGui::Button("Don't Save", ImVec2(110.0f, 0.0f)))
				Choice = EChoice::Discard;
			ImGui::SameLine();
			if (ImGui::Button("Cancel", ImVec2(110.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape))
				Choice = EChoice::Cancel;

			if (Choice != EChoice::None)
				ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}

		const HEditorWorkspace& Workspace = GWorkspaces[GUnsavedPrompt.Workspace];
		switch (Choice)
		{
		case EChoice::Save:
			if (Workspace.SaveDocument && Workspace.SaveDocument(Editor, World))
				GUnsavedPrompt.bAdvanceNextFrame = true;
			else
				GUnsavedPrompt = {}; // not saved: as Cancel
			break;
		case EChoice::Discard:
			GUnsavedPrompt.Discarded.push_back(GUnsavedPrompt.Workspace);
			AdvanceUnsavedChangesPrompt(Editor, World);
			break;
		case EChoice::Cancel:
			GUnsavedPrompt = {};
			break;
		default:
			break;
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Window frame, theme and main dock

	namespace EditorUI
	{
		enum class EWindowAction { None, Minimise, ToggleMaximise, Close };

		struct HWindowFrame
		{
			bool bEnabled = false;
			bool bAllowDrag = false;
			float BarHeight = 0.0f;
			float DragStart = 0.0f;
			float DragEnd = 0.0f;
			Texture2* IconTexture = nullptr;
			std::string WindowTitle;
			std::string DocumentTitle; // before the project name, such as "01_office*"
			EWindowAction PendingAction = EWindowAction::None;
#ifdef _WIN32
			HWND NativeWindow = nullptr;
			WNDPROC OriginalWindowProc = nullptr;
#endif
		};

#ifdef _WIN32
		static constexpr const wchar_t* WindowFrameProperty = L"ColumbusEditorWindowFrame";

		static void ApplyNativeFrameAppearance(HWND Window)
		{
			const DWMNCRENDERINGPOLICY Rendering = DWMNCRP_ENABLED;
			DwmSetWindowAttribute(Window, DWMWA_NCRENDERING_POLICY, &Rendering, sizeof(Rendering));
			const BOOL bDark = TRUE;
			DwmSetWindowAttribute(Window, DWMWA_USE_IMMERSIVE_DARK_MODE, &bDark, sizeof(bDark));
			const DWM_WINDOW_CORNER_PREFERENCE Corners = DWMWCP_ROUND;
			DwmSetWindowAttribute(Window, DWMWA_WINDOW_CORNER_PREFERENCE, &Corners, sizeof(Corners));
			// Keep a minimal DWM frame so Windows supplies the normal border and shadow.
			const MARGINS Margins{ 1, 1, 1, 1 };
			DwmExtendFrameIntoClientArea(Window, &Margins);
		}

		static LRESULT CALLBACK WindowFrameProc(HWND Window, UINT Message, WPARAM WParam, LPARAM LParam)
		{
			auto* Frame = static_cast<HWindowFrame*>(GetPropW(Window, WindowFrameProperty));
			if (Message == WM_NCCALCSIZE && WParam)
			{
				if (IsZoomed(Window))
				{
					// Exclude the invisible maximised resize borders and respect the taskbar.
					MONITORINFO Monitor{ sizeof(MONITORINFO) };
					if (GetMonitorInfoW(MonitorFromWindow(Window, MONITOR_DEFAULTTONEAREST), &Monitor))
						reinterpret_cast<NCCALCSIZE_PARAMS*>(LParam)->rgrc[0] = Monitor.rcWork;
				}
				// Preserve native frame styles without reserving a separate caption area.
				return 0;
			}
			if (Message == WM_ACTIVATE || Message == WM_DWMCOMPOSITIONCHANGED)
				ApplyNativeFrameAppearance(Window);
			return Frame ? CallWindowProcW(Frame->OriginalWindowProc, Window, Message, WParam, LParam)
				: DefWindowProcW(Window, Message, WParam, LParam);
		}
#endif

		static SDL_HitTestResult SDLCALL HitTestWindow(SDL_Window* Window, const SDL_Point* Point, void* Data)
		{
			const auto& Frame = *static_cast<HWindowFrame*>(Data);
			int Width, Height;
			SDL_GetWindowSize(Window, &Width, &Height);
			if (!(SDL_GetWindowFlags(Window) & SDL_WINDOW_MAXIMIZED))
			{
				constexpr int Border = 5;
				const bool Left = Point->x < Border;
				const bool Right = Point->x >= Width - Border;
				const bool Top = Point->y < Border;
				const bool Bottom = Point->y >= Height - Border;
				if (Top && Left) return SDL_HITTEST_RESIZE_TOPLEFT;
				if (Top && Right) return SDL_HITTEST_RESIZE_TOPRIGHT;
				if (Bottom && Left) return SDL_HITTEST_RESIZE_BOTTOMLEFT;
				if (Bottom && Right) return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
				if (Left) return SDL_HITTEST_RESIZE_LEFT;
				if (Right) return SDL_HITTEST_RESIZE_RIGHT;
				if (Top) return SDL_HITTEST_RESIZE_TOP;
				if (Bottom) return SDL_HITTEST_RESIZE_BOTTOM;
			}
			if (Frame.bAllowDrag && Point->y >= 0 && Point->y < Frame.BarHeight
				&& Point->x >= Frame.DragStart && Point->x < Frame.DragEnd)
				return SDL_HITTEST_DRAGGABLE;
			return SDL_HITTEST_NORMAL;
		}

		static void InitialiseWindowFrame(SDL_Window* Window, HWindowFrame& Frame, SPtr<DeviceVulkan> Device)
		{
#ifdef _WIN32
			// Icon.ico is already embedded in the executable; its image entry contains PNG pixels.
			const HMODULE Module = GetModuleHandleW(nullptr);
			const HRSRC IconResource = FindResourceW(Module, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(3));
			const HGLOBAL IconData = IconResource ? LoadResource(Module, IconResource) : nullptr;
			const auto* IconBytes = IconData ? static_cast<const u8*>(LockResource(IconData)) : nullptr;
			Image IconImage;
			if (IconBytes && IconImage.LoadFromMemory(IconBytes, SizeofResource(Module, IconResource)))
				Frame.IconTexture = Device->CreateTexture(IconImage);
			else
				Log::Warning("Could not load the editor toolbar icon.");
#endif
			SDL_SetWindowTitle(Window, "Columbus Editor");
			SDL_SetWindowMinimumSize(Window, 720, 480);
			if (SDL_SetWindowHitTest(Window, HitTestWindow, &Frame))
			{
#ifdef _WIN32
				const HWND NativeWindow = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(Window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
				if (NativeWindow == nullptr || !SetPropW(NativeWindow, WindowFrameProperty, &Frame))
				{
					SDL_SetWindowHitTest(Window, nullptr, nullptr);
					Log::Warning("Could not initialise the native editor frame.");
					return;
				}
				Frame.NativeWindow = NativeWindow;
				Frame.OriginalWindowProc = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(Frame.NativeWindow, GWLP_WNDPROC));
				if (!SetWindowLongPtrW(Frame.NativeWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(WindowFrameProc)))
				{
					RemovePropW(Frame.NativeWindow, WindowFrameProperty);
					SDL_SetWindowHitTest(Window, nullptr, nullptr);
					Frame.NativeWindow = nullptr;
					Log::Warning("Could not install the native editor frame.");
					return;
				}
#endif
				SDL_SetWindowBordered(Window, false);
#ifdef _WIN32
				// DWM needs normal top-level frame styles to supply rounding and a shadow.
				const LONG_PTR Style = GetWindowLongPtrW(Frame.NativeWindow, GWL_STYLE);
				SetWindowLongPtrW(Frame.NativeWindow, GWL_STYLE, (Style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
				ApplyNativeFrameAppearance(Frame.NativeWindow);
				SetWindowPos(Frame.NativeWindow, nullptr, 0, 0, 0, 0,
					SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
#endif
				Frame.bEnabled = true;
			}
			else
			{
				Log::Warning("Custom editor frame unavailable: %s", SDL_GetError());
			}
		}

		static void ShutdownWindowFrame(SDL_Window* Window, HWindowFrame& Frame, SPtr<DeviceVulkan> Device)
		{
			if (Frame.IconTexture)
			{
				DebugUI::ReleaseTextureWidget(Frame.IconTexture);
				Device->DestroyTexture(Frame.IconTexture);
				delete Frame.IconTexture;
				Frame.IconTexture = nullptr;
			}
			SDL_SetWindowHitTest(Window, nullptr, nullptr);
#ifdef _WIN32
			if (Frame.NativeWindow)
			{
				SetWindowLongPtrW(Frame.NativeWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(Frame.OriginalWindowProc));
				RemovePropW(Frame.NativeWindow, WindowFrameProperty);
			}
#endif
		}

		// The main menu bar is the window's title bar: taller than a menu bar, on the darkest surface.
		static float GetTitleBarHeight()
		{
			return IM_TRUNC(ImGui::GetFontSize() + 20.0f);
		}

		static bool BeginTitleBar()
		{
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, (GetTitleBarHeight() - ImGui::GetFontSize()) * 0.5f));
			ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
			const bool bOpen = ImGui::BeginMainMenuBar();
			ImGui::PopStyleVar(2);
			if (bOpen)
			{
				// Menus: roomier than other popups
				ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 6.0f));
				ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 7.0f));
				ImGui::PushStyleColor(ImGuiCol_Border, DebugUI::GetTheme().PopupBorder);
			}
			return bOpen;
		}

		static void EndTitleBar()
		{
			ImGui::PopStyleColor();
			ImGui::PopStyleVar(2);
			ImGui::EndMainMenuBar();
		}

		static void DrawToolbarIcon(const HWindowFrame& Frame)
		{
			if (!Frame.IconTexture || !BeginTitleBar())
				return;
			const float IconSize = std::min(20.0f, ImGui::GetWindowHeight() - 12.0f);
			ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x + 4.0f, ImGui::GetCursorScreenPos().y));
			ImVec2 Position = ImGui::GetCursorScreenPos();
			Position.y = ImGui::GetWindowPos().y + (ImGui::GetWindowHeight() - IconSize) * 0.5f;
			ImGui::SetCursorScreenPos(Position);
			DebugUI::TextureWidgetSettings Settings;
			Settings.ShowCheckerboard = false;
			Settings.Zoom = IconSize / (float)Frame.IconTexture->GetDesc().Width;
			DebugUI::TextureWidget(Frame.IconTexture, Vector2(IconSize, IconSize), Settings);
			ImGui::SameLine(0.0f, 6.0f);
			EndTitleBar();
		}

		// Projects and level import. The level editor appends its New/Open/Save Level actions.
		static void DrawFileMenu(HEditorState& EditorState, EngineWorld& World)
		{
			if (BeginTitleBar())
			{
				if (ImGui::BeginMenu("File"))
				{
					{
						if (Editor::MenuItem(ICON_FOLDER_PLUS, "New Project..."))
						{
							ConfirmUnsavedChanges(EditorState, World, -1, [](HEditorState&, EngineWorld&) { Editor::ShowModalWindow("New Project", []()->bool
							{
								static char Name[256]{};
								static char Path[512]{};

								ImGui::InputText("Name", Name, 256);
								ImGui::InputText("Path", Path, 512);
								ImGui::SameLine();
								if (ImGui::Button("..."))
								{
									char* SavePath = NULL;
									if (NFD_PickFolder(NULL, &SavePath) == NFD_OKAY)
									{
										strcpy(Path, SavePath);
									}
								}

								ImGui::BeginDisabled((strlen(Name) == 0) || (strlen(Path) == 0));
								if (ImGui::Button("Create"))
								{
									GCurrentProject = EngineProject::CreateProject(Name, Path);
									ImGui::EndDisabled();
									return true;
								}
								ImGui::EndDisabled();

								return false;
							}); });
						}

						if (Editor::MenuItem(ICON_FOLDER_OPEN, "Open Project..."))
						{
							ConfirmUnsavedChanges(EditorState, World, -1, [](HEditorState&, EngineWorld&)
							{
								char* Path = nullptr;
								if (NFD_OpenDialog("json", NULL, &Path) == NFD_OKAY)
								{
									GCurrentProject = EngineProject::LoadProject(Path);
									free(Path);
								}
							});
						}

						if (Editor::MenuItem(ICON_IMPORT, "Import Level..."))
						{
							Editor::ShowModalWindow("Import Level", []()->bool
							{
								static char SourcePath[512]{};


								auto SourceFolderPath = AssetSystem::Get().SourceDataPath;
								std::filesystem::path SourceRelativePath;

								ImGui::InputText("Source Path", SourcePath, 512);
								ImGui::SameLine();
								if (ImGui::Button("..."))
								{
									char* Path = NULL;
									if (NFD_OpenDialog("gltf,glb", NULL, &Path) == NFD_OKAY)
									{
										strcpy(SourcePath, Path);
										if (!AssetSystem::Get().IsPathInSourceFolder(SourcePath))
										{
											char ErrorBuf[4096]{ 0 };
											snprintf(ErrorBuf, 4096, "Source asset has to be in the data source folder");

											Editor::ShowMessageBox("Asset Import Error", ErrorBuf, {});
											Log::Error(ErrorBuf);

											memset(SourcePath, 0, 512);
										}
									}
								}

								ImGui::BeginDisabled((strlen(SourcePath) == 0));
								if (ImGui::Button("Import"))
								{
									auto SourcePathRel = AssetSystem::Get().MakePathRelativeToSourceFolder(SourcePath);
									auto DestPathAbs = std::filesystem::path(AssetSystem::Get().DataPath) / SourcePathRel;
									auto DestPathFolder = DestPathAbs.parent_path();

									std::filesystem::create_directories(DestPathFolder); // mimic the same folder structure as the source

									ImGui::EndDisabled();

									Assets::ImportLevel(SourcePath, DestPathAbs.string().c_str());

									return true;
								}
								ImGui::EndDisabled();

								return false;
							});
						}
					}

					ImGui::EndMenu();
				}

				EndTitleBar();
			}
		}

		// Full-viewport host window for the main dockspace.
		static void DrawMainLayout(HEditorState& EditorState, EngineWorld& World)
		{
			// Below the title bar (the main menu bar), which takes the top of the viewport's work area.
			ImGuiViewport* viewport = ImGui::GetMainViewport();
			ImGui::SetNextWindowPos(viewport->WorkPos);
			ImGui::SetNextWindowSize(viewport->WorkSize);
			ImGui::SetNextWindowViewport(viewport->ID);

			ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoDocking;
			window_flags |= ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove;
			window_flags |= ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;

			ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));

			if (ImGui::Begin("MainLayout", nullptr, window_flags))
			{
				ImGuiID dockspace_id = ImGui::GetID("MainDockspace");
				ImGuiDockNodeFlags dockspace_flags = ImGuiDockNodeFlags_PassthruCentralNode;
				ImGui::DockSpace(dockspace_id, ImVec2(0.0f, 0.0f), dockspace_flags);

				ImGui::PopStyleVar(3);
				DrawFileMenu(EditorState, World);
				ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
				ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
				ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
			}
			ImGui::End();

			ImGui::PopStyleVar(3);
		}

		// Global actions, then the active workspace's, appended to their menus in registration order.
		static void DrawActionMenus(HEditorState& Editor, EngineWorld& World)
		{
			if (!BeginTitleBar())
				return;

			auto DrawActions = [&](std::vector<HEditorAction>& Actions)
			{
				for (HEditorAction& Action : Actions)
				{
					if (Action.Menu.empty() || !ImGui::BeginMenu(Action.Menu.c_str()))
						continue;

					if (Action.bSeparatorBefore)
						ImGui::Separator();

					const std::string Label = Action.Label ? Action.Label(Editor, World) : Action.Name;
					const std::string Shortcut = Action.Shortcuts.empty() ? std::string() : GetShortcutText(Action.Shortcuts.front());
					const bool bEnabled = CanExecuteAction(Action, Editor, World);
					const bool bChecked = Action.IsChecked && Action.IsChecked(Editor, World);
					if (Editor::MenuItem(Action.Icon, Label.c_str(), Shortcut.empty() ? nullptr : Shortcut.c_str(), bChecked, bEnabled))
						Action.Execute(Editor, World);

					ImGui::EndMenu();
				}
			};

			DrawActions(GGlobalActions);
			DrawActions(GWorkspaces[Editor.ActiveWorkspace].Actions);
			EndTitleBar();
		}

		static void DrawToolsMenu(HEditorState& Editor)
		{
			if (BeginTitleBar())
			{
				if (ImGui::BeginMenu("Tools"))
				{
					if (Editor::MenuItem(ICON_TERMINAL, "Console", "`"))
						FocusEditorConsole();
					if (Editor::MenuItem(nullptr, "Loaded Assets", nullptr, Editor.bShowLoadedAssets))
						Editor.bShowLoadedAssets = !Editor.bShowLoadedAssets;
					if (Editor::MenuItem(nullptr, "Stats", nullptr, Editor.bShowStats))
						Editor.bShowStats = !Editor.bShowStats;
					if (Editor::MenuItem(nullptr, "Render Graph", nullptr, Editor.bShowRenderGraphViz))
						Editor.bShowRenderGraphViz = !Editor.bShowRenderGraphViz;
					ImGui::Separator();
					if (Editor::MenuItem(nullptr, "Project Settings", nullptr, Editor.bShowProjectSettings))
						Editor.bShowProjectSettings = !Editor.bShowProjectSettings;
					ImGui::EndMenu();
				}
				if (ImGui::BeginMenu("Help"))
				{
					if (Editor::MenuItem(ICON_KEYBOARD, "Keyboard Shortcuts", nullptr, false))
						Editor.bShowKeyboardShortcuts = true;
					ImGui::EndMenu();
				}
				EndTitleBar();
			}
		}

		// Help > Keyboard Shortcuts: every action with a shortcut, by workspace, and the viewport controls.
		static void DrawKeyboardShortcutsWindow(HEditorState& Editor)
		{
			if (!Editor.bShowKeyboardShortcuts)
				return;

			ImGui::SetNextWindowSize(ImVec2(520.0f, 560.0f), ImGuiCond_FirstUseEver);
			ImGui::SetNextWindowPosCenter(ImGuiCond_FirstUseEver);
			if (ImGui::Begin(ICON_KEYBOARD " Keyboard Shortcuts##EditorShortcuts", &Editor.bShowKeyboardShortcuts, ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse))
			{
				static std::string Filter;
				Editor::SearchField("##ShortcutFilter", Filter, "Filter shortcuts");
				ImGui::Spacing();

				const auto Matches = [](const std::string& Text)
				{
					if (Filter.empty())
						return true;
					const auto Lower = [](std::string Value) { for (char& C : Value) C = (char)tolower((unsigned char)C); return Value; };
					return Lower(Text).find(Lower(Filter)) != std::string::npos;
				};

				ImFont* Mono = DebugUI::GetFont(DebugUI::EFont::Mono);
				const auto Row = [&](const std::string& Name, const std::string& Keys)
				{
					if (!Matches(Name) && !Matches(Keys))
						return;
					ImGui::TableNextRow();
					ImGui::TableNextColumn();
					ImGui::TextUnformatted(Name.c_str());
					ImGui::TableNextColumn();
					ImGui::PushFont(Mono, 0.0f);
					ImGui::PushStyleColor(ImGuiCol_Text, DebugUI::GetTheme().TextDim);
					ImGui::TextUnformatted(Keys.c_str());
					ImGui::PopStyleColor();
					ImGui::PopFont();
				};

				const auto Section = [&](const char* Title, const std::vector<HEditorAction>& Actions)
				{
					bool bAny = false;
					for (const HEditorAction& Action : Actions)
						bAny |= !Action.Shortcuts.empty();
					if (!bAny)
						return;

					Editor::MenuSection(Title);
					if (ImGui::BeginTable(Title, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
					{
						ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 0.6f);
						ImGui::TableSetupColumn("Keys", ImGuiTableColumnFlags_WidthStretch, 0.4f);
						for (const HEditorAction& Action : Actions)
						{
							if (Action.Shortcuts.empty())
								continue;
							std::string Keys;
							for (const HEditorShortcut& Shortcut : Action.Shortcuts)
								Keys += (Keys.empty() ? "" : ", ") + GetShortcutText(Shortcut);
							const std::string Name = Action.Menu.empty() ? Action.Name : Action.Menu + " > " + Action.Name;
							Row(Name, Keys);
						}
						ImGui::EndTable();
					}
				};

				Section("Everywhere", GGlobalActions);
				for (const HEditorWorkspace& Workspace : GWorkspaces)
					Section(Workspace.Label, Workspace.Actions);

				Editor::MenuSection("Viewport");
				if (ImGui::BeginTable("ViewportControls", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
				{
					ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 0.6f);
					ImGui::TableSetupColumn("Keys", ImGuiTableColumnFlags_WidthStretch, 0.4f);
					Row("Look around", "Hold RMB");
					Row("Fly", "RMB + W A S D");
					Row("Fly up / down", "RMB + E / Q");
					Row("Select", "Click");
					Row("Add to / remove from selection", "Ctrl+Click");
					Row("Add to selection", "Shift+Click");
					Row("Select a range (Things)", "Shift+Click");
					Row("Invert snapping while dragging", "Hold Ctrl");
					ImGui::EndTable();
				}
			}
			ImGui::End();
		}

		// Frame rate and video memory, right-aligned before X.
		static void DrawTitleBarStats(const HEditorState& Editor, float RightX, float BarY, float Height)
		{
			const float Fps = Editor.DeltaTime > 0.0f ? 1.0f / Editor.DeltaTime : 0.0f;
			double Vram = 0.0;
			const char* VramUnits = HumanizeBytes(Editor.VramUsageBytes, Vram);
			char Stats[96];
			ImFormatString(Stats, sizeof(Stats), "%.0f fps   %.1f %s VRAM", Fps, Vram, VramUnits);

			ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Mono), ImGui::GetStyle().FontSizeBase * 0.92f);
			const ImVec2 Size = ImGui::CalcTextSize(Stats);
			const ImVec2 Pos(IM_TRUNC(RightX - Size.x - 14.0f), IM_TRUNC(BarY + (Height - Size.y) * 0.5f));
			ImGui::GetWindowDrawList()->AddText(Pos, ImGui::GetColorU32(DebugUI::GetTheme().TextFaint), Stats);
			ImGui::PopFont();
		}

		static void DrawWindowFrame(SDL_Window* Window, HWindowFrame& Frame, const HEditorState& Editor)
		{
			if (!BeginTitleBar())
				return;

			ImGuiWindow* Bar = ImGui::GetCurrentWindow();
			const float Height = Bar->Size.y;
			if (!Frame.bEnabled)
			{
				DrawTitleBarStats(Editor, Bar->Pos.x + Bar->Size.x, Bar->Pos.y, Height);
				EndTitleBar();
				return;
			}

			const DebugUI::HTheme& Theme = DebugUI::GetTheme();
			const ImVec2 Origin = ImGui::GetMainViewport()->Pos;
			const float ButtonWidth = 46.0f;
			const float ControlsX = Bar->Pos.x + Bar->Size.x - 3.0f * ButtonWidth;
			DrawTitleBarStats(Editor, ControlsX, Bar->Pos.y, Height);
			Frame.BarHeight = Height;
			Frame.DragStart = ImGui::GetCursorScreenPos().x - Origin.x + 8.0f;
			Frame.DragEnd = ControlsX - Origin.x;

			std::string ProjectName = GCurrentProject ? GCurrentProject->ProjectName : std::string();
			const size_t NameStart = ProjectName.find_first_not_of(" \t\r\n");
			ProjectName = NameStart == std::string::npos ? "Untitled Project"
				: ProjectName.substr(NameStart, ProjectName.find_last_not_of(" \t\r\n") - NameStart + 1);
			const std::string Title = (Frame.DocumentTitle.empty() ? std::string() : Frame.DocumentTitle + " - ") + ProjectName + " - Columbus Engine";
			if (Frame.WindowTitle != Title)
			{
				SDL_SetWindowTitle(Window, Title.c_str());
				Frame.WindowTitle = Title;
			}
			const float CenterX = Bar->Pos.x + Bar->Size.x * 0.5f;
			const float TitleHalfWidth = std::min(CenterX - (Origin.x + Frame.DragStart), ControlsX - 8.0f - CenterX);
			if (TitleHalfWidth > 0.0f)
			{
				ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Bold), 0.0f);
				ImGui::PushStyleColor(ImGuiCol_Text, Theme.TextDim);
				const ImVec2 TextSize = ImGui::CalcTextSize(Title.c_str());
				const float TextWidth = std::min(TextSize.x, TitleHalfWidth * 2.0f);
				const ImVec2 Min(floorf(CenterX - TextWidth * 0.5f), floorf(Bar->Pos.y + (Height - TextSize.y) * 0.5f));
				const ImVec2 Max(Min.x + TextWidth, Min.y + TextSize.y);
				ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), Min, Max, Max.x,
					Title.c_str(), nullptr, &TextSize);
				ImGui::PopStyleColor();
				ImGui::PopFont();
			}

			const bool bMaximised = (SDL_GetWindowFlags(Window) & SDL_WINDOW_MAXIMIZED) != 0;
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
			for (int Index = 0; Index < 3; ++Index)
			{
				const ImVec2 Min(ControlsX + Index * ButtonWidth, Bar->Pos.y);
				const ImVec2 Max(Min.x + ButtonWidth, Min.y + Height);
				ImGui::SetCursorScreenPos(Min);
				const char* Ids[] = { "##WindowMinimise", "##WindowMaximise", "##WindowClose" };
				if (ImGui::InvisibleButton(Ids[Index], ImVec2(ButtonWidth, Height)))
					Frame.PendingAction = Index == 0 ? EWindowAction::Minimise
						: Index == 1 ? EWindowAction::ToggleMaximise : EWindowAction::Close;

				ImDrawList* Draw = ImGui::GetWindowDrawList();
				const bool bHovered = ImGui::IsItemHovered();
				if (bHovered)
					Draw->AddRectFilled(Min, Max, ImGui::GetColorU32(Index == 2 ? DebugUI::Srgb(0xC42B1C)
						: ImGui::IsItemActive() ? Theme.Field : Theme.Header));

				const ImVec2 Center(floorf((Min.x + Max.x) * 0.5f), floorf((Min.y + Max.y) * 0.5f));
				const ImU32 Colour = ImGui::GetColorU32(bHovered ? Theme.Text : Theme.TextDim);
				if (Index == 0)
					Draw->AddLine(ImVec2(Center.x - 5, Center.y), ImVec2(Center.x + 5, Center.y), Colour);
				else if (Index == 1)
				{
					if (bMaximised)
					{
						Draw->AddLine(ImVec2(Center.x - 2, Center.y - 5), ImVec2(Center.x + 5, Center.y - 5), Colour);
						Draw->AddLine(ImVec2(Center.x + 5, Center.y - 5), ImVec2(Center.x + 5, Center.y + 2), Colour);
					}
					Draw->AddRect(ImVec2(Center.x - 5, Center.y - (bMaximised ? 2 : 5)),
						ImVec2(Center.x + (bMaximised ? 2 : 5), Center.y + 5), Colour);
				}
				else
				{
					Draw->AddLine(ImVec2(Center.x - 5, Center.y - 5), ImVec2(Center.x + 5, Center.y + 5), Colour);
					Draw->AddLine(ImVec2(Center.x + 5, Center.y - 5), ImVec2(Center.x - 5, Center.y + 5), Colour);
				}
			}
			ImGui::PopStyleVar();
			EndTitleBar();
		}

		static void ApplyWindowAction(SDL_Window* Window, HWindowFrame& Frame, bool& bCloseRequested)
		{
			// Apply after presentation so a resize cannot invalidate the acquired swapchain image.
			switch (Frame.PendingAction)
			{
				case EWindowAction::Minimise: SDL_MinimizeWindow(Window); break;
				case EWindowAction::ToggleMaximise:
					if (SDL_GetWindowFlags(Window) & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(Window);
					else SDL_MaximizeWindow(Window);
					break;
				case EWindowAction::Close: bCloseRequested = true; break;
				default: break;
			}
			Frame.PendingAction = EWindowAction::None;
		}


		static void ApplyEditorTheme(HEditorState& Editor)
		{
			if (Editor.bUiThemeApplied)
				return;

			DebugUI::ApplyTheme();
			Editor.bUiThemeApplied = true;
		}

		static void FlushWindowFocus(HEditorState& Editor)
		{
			if (!Editor.PendingFocusWindow.empty())
			{
				ImGui::SetWindowFocus(Editor.PendingFocusWindow.c_str());
				Editor.PendingFocusWindow.clear();
			}
		}

		static float GetWorkspaceBarHeight()
		{
			return IM_TRUNC(ImGui::GetFontSize() + 18.0f);
		}

		static void UpdateWorkspaceBarLayout()
		{
			ImGuiWindow* Workspace = ImGui::FindWindowByName(WorkspaceWindow);
			ImGuiDockNode* Node = Workspace ? Workspace->DockNode : nullptr;
			if (!Node || !Node->ParentNode || Node->ParentNode->SplitAxis != ImGuiAxis_Y
				|| Node->ParentNode->ChildNodes[0] != Node)
				return;

			// Also compact saved layouts, and keep the strip the same height when resizing.
			Node->LocalFlags |= ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoResizeY;
			Node->Size.y = Node->SizeRef.y = GetWorkspaceBarHeight();
			Node->WantLockSizeOnce = true;
		}

		static void BuildMainDockLayout(HEditorState& Editor)
		{
			if (Editor.bMainDockBuilt)
				return;

			ImGuiWindow* MainLayoutWindow = ImGui::FindWindowByName("MainLayout");
			if (!MainLayoutWindow)
				return;

			ImGuiID DockspaceId = MainLayoutWindow->GetID("MainDockspace");
			ImGuiDockNode* RootNode = ImGui::DockContextFindNodeByID(ImGui::GetCurrentContext(), DockspaceId);
			if (!RootNode)
				return;

			if (RootNode->IsSplitNode())
			{
				Editor.bMainDockBuilt = true;
				return;
			}

			ImGuiID RootId = DockspaceId;
			const float BarRatio = GetWorkspaceBarHeight() / std::max(RootNode->Size.y, GetWorkspaceBarHeight() * 2.0f);
			ImGuiID TopId = ImGui::DockBuilderSplitNode(RootId, ImGuiDir_Up, BarRatio, nullptr, &RootId);

			ImGui::DockBuilderDockWindow(WorkspaceWindow, TopId);
			ImGui::DockBuilderDockWindow(ContentWindow, RootId);

			if (ImGuiDockNode* TopNode = ImGui::DockBuilderGetNode(TopId))
			{
				TopNode->LocalFlags |= ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoWindowMenuButton | ImGuiDockNodeFlags_NoCloseButton | ImGuiDockNodeFlags_NoResizeY;
				TopNode->Size.y = TopNode->SizeRef.y = GetWorkspaceBarHeight();
				TopNode->WantLockSizeOnce = true;
			}
			if (ImGuiDockNode* ContentNode = ImGui::DockBuilderGetNode(RootId))
				ContentNode->LocalFlags |= ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoWindowMenuButton | ImGuiDockNodeFlags_NoCloseButton;

			ImGui::DockBuilderFinish(DockspaceId);
			Editor.bMainDockBuilt = true;
		}


		// A pill: the active workspace on a raised surface, the others as dimmed text.
		static bool DrawWorkspaceTab(const char* Label, bool bActive)
		{
			ImGuiWindow* Window = ImGui::GetCurrentWindow();
			if (Window->SkipItems)
				return false;

			const DebugUI::HTheme& Theme = DebugUI::GetTheme();
			const ImGuiID Id = Window->GetID(Label);
			const ImVec2 LabelSize = ImGui::CalcTextSize(Label, nullptr, true);
			const ImVec2 Size(LabelSize.x + 24.0f, ImGui::GetFrameHeight());
			const ImRect Rect(Window->DC.CursorPos,
				ImVec2(Window->DC.CursorPos.x + Size.x, Window->DC.CursorPos.y + Size.y));
			ImGui::ItemSize(Size, ImGui::GetStyle().FramePadding.y);
			if (!ImGui::ItemAdd(Rect, Id))
				return false;

			bool bHovered = false, bHeld = false;
			const bool Pressed = ImGui::ButtonBehavior(Rect, Id, &bHovered, &bHeld);
			if (bActive || bHovered || bHeld)
				Window->DrawList->AddRectFilled(Rect.Min, Rect.Max,
					ImGui::GetColorU32(bActive ? Theme.Field : Theme.Header), 6.0f);
			if (bActive)
				Window->DrawList->AddRect(Rect.Min, Rect.Max, ImGui::GetColorU32(Theme.PopupBorder), 6.0f);

			ImGui::PushStyleColor(ImGuiCol_Text, bActive ? Theme.Text : bHovered ? Theme.Text : Theme.TextDim);
			ImGui::RenderTextClipped(Rect.Min, Rect.Max, Label, nullptr, &LabelSize, ImVec2(0.5f, 0.5f), &Rect);
			ImGui::PopStyleColor();
			ImGui::RenderNavCursor(Rect, Id);
			return Pressed;
		}

		static void DrawWorkspaceWindow(HEditorState& Editor)
		{
			const DebugUI::HTheme& Theme = DebugUI::GetTheme();
			ImGui::PushStyleColor(ImGuiCol_WindowBg, Theme.Background);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, (GetWorkspaceBarHeight() - ImGui::GetFrameHeight()) * 0.5f));
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 4.0f));
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f, 0.0f));
			ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
			if (ImGui::Begin(WorkspaceWindow, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
			{
				for (int Index = 0; Index < (int)GWorkspaces.size(); Index++)
				{
					if (Index > 0)
						ImGui::SameLine();
					if (DrawWorkspaceTab(GWorkspaces[Index].Label, Editor.ActiveWorkspace == Index))
						QueueWorkspaceFocus(Editor, Index);
				}
			}
			ImGui::End();
			ImGui::PopStyleVar(4);
			ImGui::PopStyleColor();
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Editor UI

	static void DrawEditorUI(EngineWorld& World, HEditorState& EditorState)
	{
		EditorUI::ApplyEditorTheme(EditorState);
		// ImGuizmo tracks which gizmo the mouse is over per frame: without BeginFrame, one hover blocks every other gizmo for good.
		ImGuizmo::BeginFrame();
		EditorUI::BuildMainDockLayout(EditorState);
		Editor::OnOpenAssetRequested = [&EditorState, &World](const std::string& Path, const Reflection::Struct* Type)
		{
			OpenAssetInEditor(EditorState, World, Path, Type);
		};
		Editor::OnRevealAssetRequested = [&EditorState](const std::string& Path)
		{
			RevealAssetInBrowser(EditorState, Path);
		};
		Editor::AssetThumbnails = &EditorState.Thumbnails;

		for (HEditorWorkspace& Workspace : GWorkspaces)
		{
			if (Workspace.UpdateAlways)
				Workspace.UpdateAlways(EditorState, World);
		}
		OpenStartupAssets(EditorState, World);

		EditorUI::DrawWorkspaceWindow(EditorState);

		HEditorWorkspace& Active = GWorkspaces[EditorState.ActiveWorkspace];

		const bool bDockedWorkspace = (bool)Active.BuildDockLayout;
		if (bDockedWorkspace)
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));

		if (bDockedWorkspace)
			ImGui::PushStyleColor(ImGuiCol_WindowBg, DebugUI::GetTheme().Background);
		const bool bContentOpen = ImGui::Begin(EditorUI::ContentWindow, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse);
		if (bDockedWorkspace)
			ImGui::PopStyleColor();
		if (bContentOpen)
		{
			// One dockspace shared by docked workspaces, kept alive while others are shown.
			const ImGuiID DockId = ImGui::GetID("LevelDock");
			if (bDockedWorkspace)
			{
				const ImVec2 DockSize = ImGui::GetContentRegionAvail();
				ImGui::DockSpace(DockId, ImVec2(0.0f, 0.0f));
				Active.BuildDockLayout(EditorState, DockId, DockSize);
			}
			else
			{
				ImGui::DockSpace(DockId, ImVec2(0.0f, 0.0f), ImGuiDockNodeFlags_KeepAliveOnly);
				if (Active.Draw)
					Active.Draw(EditorState, World);
			}
		}
		ImGui::End();

		if (bDockedWorkspace)
			ImGui::PopStyleVar();

		if (Active.DrawWindows)
			Active.DrawWindows(EditorState, World);

		EditorUI::FlushWindowFocus(EditorState);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Application

	// TODO: application framework
	// TODO: common initialisation/shutdown
	// TODO: owner of the world, UI context, render context, etc.

	int RunEditor(int argc, char** argv, const HEditorConfig& Config)
	{
		COLUMBUS_ASSERT_MESSAGE(!GWorkspaces.empty(), "Register editor workspaces before RunEditor");

		InitializeEngine(argc, argv);

		// setup editor UI property updates
		{
			struct Local
			{
				static void SubscribeWithChildren(const Reflection::Struct* Struct)
				{
					Reflection::SubscribeUiChangeNotify(Struct->Guid, [](char* Object)
					{
						((AThing*)(Object))->OnUiPropertyChange();
					});

					for (const auto Child : Struct->Children)
					{
						SubscribeWithChildren(Child);
					}
				}
			};

			Local::SubscribeWithChildren(Reflection::FindStruct<AThing>());
		}

		Columbus::InstanceVulkan instance;
		auto device = instance.CreateDevice();

		{
		HEditorState Editor;
		EngineWorld World(device);
		World.WorldType = EWorldType::Editor;

		GCurrentProject = EngineProject::LoadProjectAuto(Config.DefaultProject);
		GCurrentProject->World = &World;
		AssetSystem::Get().DataPath = GCurrentProject->DataPath;
		AssetSystem::Get().SourceDataPath = (std::filesystem::path(GCurrentProject->BasePath) / "DataSrc").string();

		GEditorConfig = Config;
		if (Config.OnStartup)
			Config.OnStartup(World);

		auto renderGraph = RenderGraph(device, World.SceneGPU);
		EditorUI::HWindowFrame WindowFrame;
		WindowVulkan Window(instance, device);
		EditorUI::InitialiseWindowFrame(Window.Window, WindowFrame, device);
		SDL_MaximizeWindow(Window.Window);

		World.MainView.OutputSize = Window.GetSize();
		World.MainView.RenderSize = Window.GetSize();

		DebugUI::Context* UiContext = DebugUI::Create(&Window);
		Editor.Window = &Window;
		GetInput().Init(); // game controllers: the Input workspace's devices, and Play

		bool bRunning = true;

		Timer timer; // TODO: let world do delta time?
		timer.Reset();

		while (bRunning)
		{
			PROFILE_CPU(CpuCounter_Scene_Total, Frame);
			float DeltaTime = 0.0f;

			// The asset index follows the open project
			if (GCurrentProject && Editor.AssetIndexer.GetDataPath() != GCurrentProject->DataPath)
				Editor.AssetIndexer.Start(GCurrentProject->DataPath, HAssetIndex::GetDefaultDatabasePath(GCurrentProject->BasePath));

			// begin frame
			{
				GFrameNumber++;
				device->BeginFrame();
				World.BeginFrame();
				DebugUI::BeginFrame(UiContext);
				DeltaTime = (float)timer.Elapsed();
				timer.Reset();
				Editor.VramUsageBytes = device->GetUsedDeviceLocalMemoryBytes();
			}
			Editor.Thumbnails.Update(World, Editor.AssetIndexer);

			// input
			bool bWindowSizeChanged = false;
			{
				Editor.MouseMotion = {};
				Editor.LeftClicked = false;
				Editor.LeftReleased = false;

				PROFILE_SCOPE("Input events", World);
				SDL_Event event;
				while (SDL_PollEvent(&event))
				{
					DebugUI::ProcessInputSDL(UiContext, &event);
					GetInput().ProcessEvent(event);

					const auto CloseEditor = [&bRunning](HEditorState&, EngineWorld&) { bRunning = false; };
					if (event.type == SDL_EVENT_QUIT)
					{
						ConfirmUnsavedChanges(Editor, World, -1, CloseEditor);
					}

					if (event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST && event.window.windowID == SDL_GetWindowID(Window.Window))
					{
						if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
							ConfirmUnsavedChanges(Editor, World, -1, CloseEditor);
						if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED
							|| event.type == SDL_EVENT_WINDOW_RESTORED
							|| event.type == SDL_EVENT_WINDOW_MAXIMIZED)
							bWindowSizeChanged = true;
					}

					const bool bShortcutTaken = RunEditorShortcut(Editor, World, event);
					if (HEditorWorkspace& Active = GWorkspaces[Editor.ActiveWorkspace]; Active.ProcessEvent && !bShortcutTaken)
						Active.ProcessEvent(Editor, World, event);

					if (event.type == SDL_EVENT_MOUSE_MOTION) {
						Editor.MouseMotion.X += event.motion.xrel;
						Editor.MouseMotion.Y += event.motion.yrel;
						if (Editor.bLeftMouseDown)
						{
							Editor.LeftMouseDragPixels += (float)(Math::Abs(event.motion.xrel) + Math::Abs(event.motion.yrel));
						}
					}

					if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
						if (event.button.button == SDL_BUTTON_LEFT) {
							Editor.LeftClicked = true;
							Editor.bLeftMouseDown = true;
							Editor.LeftMouseDragPixels = 0.0f;
						}
					}

					if (event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
						if (event.button.button == SDL_BUTTON_LEFT) {
							Editor.LeftReleased = true;
							Editor.bLeftMouseDown = false;
						}
					}
				}
			}

			int WindowWidth, WindowHeight;
			SDL_GetWindowSize(Window.Window, &WindowWidth, &WindowHeight);
			if (!bRunning || (SDL_GetWindowFlags(Window.Window) & SDL_WINDOW_MINIMIZED)
				|| WindowWidth <= 0 || WindowHeight <= 0)
			{
				ImGui::EndFrame();
				DebugUI::EndFrame(UiContext);
				World.EndFrame();
				device->EndFrame();
				if (bRunning) SDL_Delay(16);
				timer.Reset();
				continue;
			}
			if (bWindowSizeChanged)
			{
				device->QueueWaitIdle();
				Window.OnResize(iVector2{ WindowWidth, WindowHeight });
				ImGui::GetIO().DisplaySize = ImVec2((float)WindowWidth, (float)WindowHeight);
			}

			HEditorWorkspace& ActiveWorkspace = GWorkspaces[Editor.ActiveWorkspace];

			// update
			{
				PROFILE_SCOPE("Update", World);
				Editor.DeltaTime = DeltaTime;
				Editor.EditorTime += DeltaTime;

				// The game's input: keys read as released unless Play has the input (as of the last frame)
				GetInput().SetFocus(Editor.bGameHasInput);
				GetInput().Update(DeltaTime);

				bool bWorldUpdated = false;
				for (HEditorWorkspace& Workspace : GWorkspaces)
				{
					if (Workspace.UpdateWorld && Workspace.UpdateWorld(Editor, World))
					{
						bWorldUpdated = true;
						break;
					}
				}

				if (!bWorldUpdated)
				{
					World.Update(DeltaTime);
					World.UpdateTransforms();
					World.PostUpdate();
				}

				if (ActiveWorkspace.Update)
					ActiveWorkspace.Update(Editor, World);
			}


			WindowSwapchainAcquireData AcquireData = Window.AcquireNextSwapchainImage();
			Texture2* SwapchainTexture = AcquireData.Image;

			VkSemaphore WaitSemaphore = AcquireData.ImageAcquiredSemaphore;

			// main render graph and viewport widget
			{
				PROFILE_SCOPE("Render", Frame);
				renderGraph.Clear();
				if (ActiveWorkspace.AddRenderPasses)
					ActiveWorkspace.AddRenderPasses(Editor, World, renderGraph);


				RenderGraphExecuteParameters RGParameters;
				RGParameters.DefaultViewportSize = Window.GetSize();
				RGParameters.WaitSemaphore = WaitSemaphore;
				RenderGraphExecuteResults RGResults = renderGraph.Execute(RGParameters);
				WaitSemaphore = RGResults.FinishSemaphore;
				World.LightingBake.PostExecute(World);
				World.FoliageCapture.PostExecute(World);
				World.WaterBake.PostExecute(World);
				if (ActiveWorkspace.AfterRenderGraph)
					ActiveWorkspace.AfterRenderGraph(Editor, World, renderGraph);

				if (ActiveWorkspace.Render)
					WaitSemaphore = ActiveWorkspace.Render(Editor, World, WaitSemaphore);
				WaitSemaphore = Editor.Thumbnails.Render(WaitSemaphore);

				// UI
				{
					PROFILE_SCOPE("Editor UI", UI);
					EditorUI::ApplyEditorTheme(Editor);
					EditorUI::DrawToolbarIcon(WindowFrame);
					EditorUI::UpdateWorkspaceBarLayout();
					EditorUI::DrawMainLayout(Editor, World);
					EditorUI::DrawActionMenus(Editor, World);
					EditorUI::DrawToolsMenu(Editor);
					WindowFrame.DocumentTitle = GetDocumentTitle(Editor, World);
					EditorUI::DrawWindowFrame(Window.Window, WindowFrame, Editor);
					Editor.bViewportFocused = false; // the active workspace sets it while drawing
					DrawEditorUI(World, Editor);
					if (Editor.bShowLoadedAssets)
						ShowLoadedAssets(&Editor.bShowLoadedAssets);
					if (Editor.bShowStats)
						ShowDebugStats(&Editor.bShowStats);
					GetInput().DrawDebugWindow();
					if (Editor.bShowRenderGraphViz)
						ShowRenderGraphVisualiser(renderGraph, &Editor.bShowRenderGraphViz);

					if (Editor.bShowProjectSettings)
						DrawProjectSettingsWindow(World, &Editor.bShowProjectSettings);

					EditorUI::DrawKeyboardShortcutsWindow(Editor);
					DrawUnsavedChangesPrompt(Editor, World);
					Editor::TickAllModalWindows();
					WindowFrame.bAllowDrag = !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
				}
			}

			// UI rendering
			{
				DebugUI::RenderResult Result = DebugUI::Render(UiContext, WaitSemaphore);
				WaitSemaphore = Result.FinishSemaphore;

				Window.Present(WaitSemaphore, Result.ResultTexture);
			}


			// end frame
			{
				DebugUI::EndFrame(UiContext);
				World.EndFrame();
				device->EndFrame();
			}
			bool bCloseRequested = false;
			EditorUI::ApplyWindowAction(Window.Window, WindowFrame, bCloseRequested);
			if (bCloseRequested)
				ConfirmUnsavedChanges(Editor, World, -1, [&bRunning](HEditorState&, EngineWorld&) { bRunning = false; });
		}

		device->QueueWaitIdle();
		Editor.Thumbnails.Destroy();
		EditorUI::ShutdownWindowFrame(Window.Window, WindowFrame, device);
		DebugUI::Destroy(UiContext);
		for (HEditorWorkspace& Workspace : GWorkspaces)
		{
			if (Workspace.Destroy)
				Workspace.Destroy(Editor, World);
		}
		// Workspace callbacks own GPU state: release it before the device.
		GWorkspaces.clear();
		GetInput().Shutdown();
		}

		device.reset();

		return 0;
	}

}

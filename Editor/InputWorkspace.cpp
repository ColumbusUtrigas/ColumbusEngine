// The Input workspace: the project's actions and their bindings (Data/Input/*.cinput), and the devices.
//
//   Actions   by category; the selected one's settings and bindings. A binding's input is set by pressing it.
//   Devices   what is connected, live, with rumble, light, trigger feel and wheel force to try.

#include "Editor/AssetEditors.h"
#include "Editor/CommonUI.h"
#include "Editor/EditorShell.h"
#include "Core/Serialisation.h"
#include "Graphics/DebugUI.h"
#include "Graphics/UIIcons.h"
#include "Input/Input.h"
#include "Scene/Project.h"
#include "System/Log.h"

#include "Lib/imgui/imgui.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace Columbus
{
	namespace
	{
		std::string ToJson(const HInputMap& Map)
		{
			nlohmann::json Json;
			Reflection_SerialiseStructJson(const_cast<HInputMap&>(Map), Json);
			return Json.dump();
		}

		HInputMap FromJson(const std::string& Text)
		{
			HInputMap Map;
			nlohmann::json Json = nlohmann::json::parse(Text);
			Reflection_DeserialiseStructJson(Map, Json);
			return Map;
		}

		// An input file of the project, as edited
		struct HInputFile
		{
			std::string Path; // relative to Data
			HInputMap Map;
			std::string Saved, Stable; // as on disk, and as after the last finished edit
			std::vector<std::string> Undo, Redo;

			bool IsDirty() const { return ToJson(Map) != Saved; }
		};

		struct HInputWorkspaceState
		{
			std::vector<HInputFile> Files;
			int File = -1;
			int Action = -1;
			std::string Filter;
			bool bLoaded = false;
			bool bSelectFile = false; // the tab of File is selected next frame: opened from elsewhere

			// Press to bind
			int ListenAction = -1, ListenBinding = -1;
			int ListenFrames = 0;
			bool bOpenListen = false; // opened where the popup is drawn: the ID stack must match
			ImVec2 MouseBoxMin, MouseBoxMax; // mouse buttons bind by clicking in it

			// The selected action, live: what the game would see
			HInputActionState Preview;
			int PreviewAction = -1;
			int Triggers = 0;          // since it went down
			float TriggerFlash = 0.0f; // seconds left of showing it triggered

			// Devices
			SDL_JoystickID Device = 0; // 0: the keyboard and mouse
			float RumbleLow = 0.5f, RumbleHigh = 0.5f, TriggerRumble = 0.5f;
			Vector3 Light = Vector3(0.2f, 0.4f, 1.0f);
			HInputTriggerFeel Feel;
			int FeelSide = 1;
			float Force = 0.3f, Spring = 0.5f;
			bool bWheelHeld = false;

			HInputFile* GetFile() { return File >= 0 && File < (int)Files.size() ? &Files[File] : nullptr; }
		};

		const char* GetDeviceIcon(EInputDevice Device)
		{
			switch (Device)
			{
			case EInputDevice::Key:            return ICON_KEYBOARD;
			case EInputDevice::MouseButton:
			case EInputDevice::MouseMotion:    return ICON_MOUSE;
			case EInputDevice::PadButton:
			case EInputDevice::PadAxis:        return ICON_GAMEPAD;
			default:                           return ICON_WHEEL;
			}
		}

		bool InputString(const char* Id, std::string& Text, const char* Hint = "")
		{
			char Buffer[256];
			snprintf(Buffer, sizeof(Buffer), "%s", Text.c_str());
			if (!ImGui::InputTextWithHint(Id, Hint, Buffer, sizeof(Buffer)))
				return false;
			Text = Buffer;
			return true;
		}

		bool Matches(const std::string& Text, const std::string& Filter)
		{
			auto Lower = [](std::string S) { std::transform(S.begin(), S.end(), S.begin(), [](unsigned char C) { return (char)tolower(C); }); return S; };
			return Filter.empty() || Lower(Text).find(Lower(Filter)) != std::string::npos;
		}

		///////////////////////////////////////////////////////////////////////////////////////////
		// Files

		void LoadFiles(HInputWorkspaceState& State)
		{
			State.bLoaded = true;
			if (GCurrentProject == nullptr)
				return;
			const std::vector<std::string> Paths = !GCurrentProject->InputMaps.empty() ? GCurrentProject->InputMaps : std::vector<std::string>{ "Input/Default.cinput" };
			for (const std::string& Path : Paths)
			{
				HInputFile File;
				File.Path = Path;
				if (!LoadInputMap(GCurrentProject->DataPath + "/" + Path, File.Map))
					continue;
				File.Saved = File.Stable = ToJson(File.Map);
				State.Files.push_back(std::move(File));
			}
			State.File = State.Files.empty() ? -1 : 0;
			State.Action = State.File >= 0 && !State.Files[0].Map.Actions.empty() ? 0 : -1;
		}

		bool SaveFile(HInputFile& File)
		{
			if (GCurrentProject == nullptr || !SaveInputMap(GCurrentProject->DataPath + "/" + File.Path, File.Map))
			{
				Log::Error("Could not save %s", File.Path.c_str());
				return false;
			}
			File.Saved = ToJson(File.Map);
			GetInput().LoadProject(); // Play sees it from now
			Log::Message("Saved %s", File.Path.c_str());
			return true;
		}

		// Input/Default.cinput, or another file listed in Project.json when there is one
		void CreateFile(HInputWorkspaceState& State)
		{
			if (GCurrentProject == nullptr)
				return;
			std::string Path = "Input/Default.cinput";
			std::error_code Error;
			for (int i = 2; std::filesystem::exists(std::filesystem::path(GCurrentProject->DataPath + "/" + Path), Error); i++)
				Path = "Input/Input" + std::to_string(i) + ".cinput";

			HInputFile File;
			File.Path = Path;
			File.Map.Actions.push_back(HInputAction{ .Name = "Jump", .Category = "Gameplay", .Bindings = { HInputBinding{ .Device = EInputDevice::Key, .Code = SDL_SCANCODE_SPACE } } });
			if (!SaveFile(File))
				return;
			File.Stable = File.Saved;

			// The default file is found unlisted; another needs the list
			if (Path != "Input/Default.cinput" || !GCurrentProject->InputMaps.empty())
			{
				if (GCurrentProject->InputMaps.empty())
					for (const HInputFile& Other : State.Files)
						GCurrentProject->InputMaps.push_back(Other.Path);
				GCurrentProject->InputMaps.push_back(Path);
				EngineProject::SaveProject(GCurrentProject);
				GetInput().LoadProject();
			}
			State.Files.push_back(std::move(File));
			State.File = (int)State.Files.size() - 1;
			State.Action = 0;
			State.bSelectFile = true;
		}

		// An undo step per finished edit: a field left, a button clicked
		void TrackUndo(HInputFile& File)
		{
			if (ImGui::IsAnyItemActive())
				return;
			std::string Json = ToJson(File.Map);
			if (Json == File.Stable)
				return;
			File.Undo.push_back(std::move(File.Stable));
			File.Redo.clear();
			File.Stable = std::move(Json);
		}

		void StepUndo(HInputWorkspaceState& State, bool bUndo)
		{
			HInputFile* File = State.GetFile();
			if (File == nullptr)
				return;
			std::vector<std::string>& From = bUndo ? File->Undo : File->Redo;
			if (From.empty())
				return;
			(bUndo ? File->Redo : File->Undo).push_back(File->Stable);
			File->Stable = From.back();
			From.pop_back();
			File->Map = FromJson(File->Stable);
			State.Action = std::min(State.Action, (int)File->Map.Actions.size() - 1);
		}

		///////////////////////////////////////////////////////////////////////////////////////////
		// Press to bind

		void Listen(HInputWorkspaceState& State, int Action, int Binding)
		{
			State.ListenAction = Action;
			State.ListenBinding = Binding;
			State.ListenFrames = 0;
			State.bOpenListen = true;
		}

		void DrawListenPopup(HInputWorkspaceState& State, HInputMap& Map)
		{
			if (State.bOpenListen)
			{
				ImGui::OpenPopup("Press to bind##Input");
				State.bOpenListen = false;
			}
			ImGui::SetNextWindowSize(ImVec2(380.0f, 0.0f));
			if (!ImGui::BeginPopupModal("Press to bind##Input", nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings))
				return;

			const bool bValid = State.ListenAction >= 0 && State.ListenAction < (int)Map.Actions.size()
				&& State.ListenBinding >= 0 && State.ListenBinding < (int)Map.Actions[State.ListenAction].Bindings.size();
			bool bClose = !bValid;

			// Not the frame it opened: the click that opened it would bind
			if (std::optional<HInputBinding> Pressed = GetInput().GetPressedBinding(); Pressed && bValid && State.ListenFrames++ > 0)
			{
				const ImVec2 Mouse = ImGui::GetIO().MousePos;
				const bool bInBox = Mouse.x >= State.MouseBoxMin.x && Mouse.y >= State.MouseBoxMin.y && Mouse.x < State.MouseBoxMax.x && Mouse.y < State.MouseBoxMax.y;
				if (Pressed->Device == EInputDevice::Key && Pressed->Code == SDL_SCANCODE_ESCAPE)
				{
					bClose = true;
				}
				else if (Pressed->Device != EInputDevice::MouseButton || bInBox)
				{
					HInputBinding& Binding = Map.Actions[State.ListenAction].Bindings[State.ListenBinding];
					const float Magnitude = fabsf(Binding.Scale);
					Binding.Device = Pressed->Device;
					Binding.Code = Pressed->Code;
					Binding.Scale = Pressed->Scale < 0.0f ? -Magnitude : Magnitude; // axes keep the direction pushed
					bClose = true;
				}
			}

			if (!bClose)
			{
				ImGui::TextUnformatted("Press a key or a button, or push a stick, trigger or pedal.");
				Editor::TextFaint("Escape cancels");

				const DebugUI::HTheme& Theme = DebugUI::GetTheme();
				const ImVec2 Min = ImGui::GetCursorScreenPos();
				const ImVec2 Max(Min.x + ImGui::GetContentRegionAvail().x, Min.y + 56.0f);
				ImDrawList* DrawList = ImGui::GetWindowDrawList();
				DrawList->AddRectFilled(Min, Max, ImGui::GetColorU32(Theme.Field), 6.0f);
				DrawList->AddRect(Min, Max, ImGui::GetColorU32(Theme.Accent), 6.0f);
				const char* Hint = ICON_MOUSE "  Click here with a mouse button to bind it";
				const ImVec2 TextSize = ImGui::CalcTextSize(Hint);
				DrawList->AddText(ImVec2((Min.x + Max.x - TextSize.x) * 0.5f, (Min.y + Max.y - TextSize.y) * 0.5f), ImGui::GetColorU32(Theme.TextDim), Hint);
				ImGui::Dummy(ImVec2(Max.x - Min.x, Max.y - Min.y));
				State.MouseBoxMin = Min;
				State.MouseBoxMax = Max;

				ImGui::Spacing();
				bClose = ImGui::Button("Cancel");
			}

			if (bClose)
			{
				State.ListenAction = State.ListenBinding = -1;
				State.MouseBoxMin = State.MouseBoxMax = ImVec2(0, 0);
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}

		///////////////////////////////////////////////////////////////////////////////////////////
		// Actions

		void DrawActionList(HInputWorkspaceState& State, HInputMap& Map)
		{
			const DebugUI::HTheme& Theme = DebugUI::GetTheme();
			ImGui::AlignTextToFramePadding();
			Editor::SectionTitle("Actions");
			ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::GetFrameHeight());
			if (Editor::IconButton("##AddAction", ICON_PLUS, "New action"))
			{
				HInputAction Action;
				Action.Name = "New Action";
				for (int i = 2; std::any_of(Map.Actions.begin(), Map.Actions.end(), [&](const HInputAction& A) { return A.Name == Action.Name; }); i++)
					Action.Name = "New Action " + std::to_string(i);
				if (State.Action >= 0)
					Action.Category = Map.Actions[State.Action].Category;
				Map.Actions.push_back(Action);
				State.Action = (int)Map.Actions.size() - 1;
			}

			std::vector<std::string> Categories;
			for (const HInputAction& Action : Map.Actions)
				if (std::find(Categories.begin(), Categories.end(), Action.Category) == Categories.end())
					Categories.push_back(Action.Category);

			int Delete = -1, Duplicate = -1;
			for (const std::string& Category : Categories)
			{
				ImGui::PushID(Category.c_str());
				ImGui::PushStyleColor(ImGuiCol_Text, Theme.TextFaint);
				ImGui::TextUnformatted(Category.empty() ? "Uncategorised" : Category.c_str());
				ImGui::PopStyleColor();
				for (int i = 0; i < (int)Map.Actions.size(); i++)
				{
					const HInputAction& Action = Map.Actions[i];
					if (Action.Category != Category || !Matches(Action.Name, State.Filter))
						continue;

					ImGui::PushID(i);
					if (ImGui::Selectable(Action.Name.c_str(), State.Action == i))
						State.Action = i;
					const std::string Count = std::to_string(Action.Bindings.size());
					ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::CalcTextSize(Count.c_str()).x);
					ImGui::TextColored(Action.Bindings.empty() ? Theme.Warning : Theme.TextFaint, "%s", Count.c_str());
					if (ImGui::BeginPopupContextItem("##Menu"))
					{
						if (Editor::MenuItem(ICON_COPY, "Duplicate")) Duplicate = i;
						if (Editor::MenuItem(ICON_TRASH, "Delete")) Delete = i;
						ImGui::EndPopup();
					}
					ImGui::PopID();
				}
				ImGui::PopID();
			}
			if (Map.Actions.empty())
				Editor::TextFaint("No actions yet");

			if (Duplicate >= 0)
			{
				HInputAction Copy = Map.Actions[Duplicate];
				Copy.Name += " Copy";
				Map.Actions.insert(Map.Actions.begin() + Duplicate + 1, Copy);
				State.Action = Duplicate + 1;
			}
			if (Delete >= 0)
			{
				Map.Actions.erase(Map.Actions.begin() + Delete);
				State.Action = std::min(State.Action, (int)Map.Actions.size() - 1);
			}
		}

		void DrawBindings(HInputWorkspaceState& State, HInputAction& Action)
		{
			const DebugUI::HTheme& Theme = DebugUI::GetTheme();
			int Remove = -1;
			if (ImGui::BeginTable("##Bindings", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp))
			{
				ImGui::TableSetupColumn("Input", ImGuiTableColumnFlags_WidthStretch, 1.6f);
				ImGui::TableSetupColumn("Feeds", ImGuiTableColumnFlags_WidthFixed, 70.0f);
				ImGui::TableSetupColumn("Scale", ImGuiTableColumnFlags_WidthStretch, 0.6f);
				ImGui::TableSetupColumn("Now", ImGuiTableColumnFlags_WidthStretch, 0.6f);
				ImGui::TableSetupColumn("##Fixed", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFrameHeight());
				ImGui::TableSetupColumn("##Delete", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFrameHeight());
				ImGui::TableHeadersRow();

				for (int b = 0; b < (int)Action.Bindings.size(); b++)
				{
					HInputBinding& Binding = Action.Bindings[b];
					ImGui::PushID(b);
					ImGui::TableNextRow();

					ImGui::TableNextColumn();
					const std::string Label = std::string(GetDeviceIcon(Binding.Device)) + "  " + GetBindingLabel(Binding, GetInput().Pad()) + "##Input";
					ImGui::PushStyleColor(ImGuiCol_Button, Theme.Field);
					ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
					if (ImGui::Button(Label.c_str(), ImVec2(-FLT_MIN, 0.0f)))
						Listen(State, State.Action, b);
					ImGui::PopStyleVar();
					ImGui::PopStyleColor();
					if (ImGui::IsItemHovered())
						ImGui::SetTooltip("Click, then press what should do it");

					ImGui::TableNextColumn();
					static const char* const Components[] = { "X", "Y" };
					static const char* const ComponentTips[] = { "Feeds X: Axis(), and Vector().X", "Feeds Y: Vector().Y" };
					Editor::Segmented("##Component", Binding.Component, Components, ComponentTips, 2);

					ImGui::TableNextColumn();
					ImGui::SetNextItemWidth(-FLT_MIN);
					ImGui::DragFloat("##Scale", &Binding.Scale, 0.01f, -100.0f, 100.0f, "%.2f");
					if (ImGui::IsItemHovered())
						ImGui::SetTooltip("Negative for the opposite direction (S, A)");

					ImGui::TableNextColumn();
					const float Now = GetInput().ReadBinding(Binding) * Binding.Scale + 0.0f; // no -0.00
					ImGui::TextColored(Now != 0.0f ? Theme.Accent : Theme.TextFaint, "%.2f", Now);

					ImGui::TableNextColumn();
					if (Editor::IconButton("##Fixed", Binding.bFixed ? ICON_LOCK : ICON_UNLOCK, Binding.bFixed ? "Fixed: players cannot rebind it" : "Players can rebind it", Binding.bFixed))
						Binding.bFixed = !Binding.bFixed;

					ImGui::TableNextColumn();
					if (Editor::IconButton("##Delete", ICON_TRASH, "Remove the binding"))
						Remove = b;
					ImGui::PopID();
				}
				ImGui::EndTable();
			}
			if (Remove >= 0)
				Action.Bindings.erase(Action.Bindings.begin() + Remove);

			if (ImGui::Button(ICON_PLUS " Add binding"))
			{
				Action.Bindings.push_back(HInputBinding{});
				Listen(State, State.Action, (int)Action.Bindings.size() - 1);
			}
		}

		// The action as the game would see it this frame, triggers included
		void DrawPreview(HInputWorkspaceState& State, const HInputAction& Action, float DeltaTime)
		{
			const DebugUI::HTheme& Theme = DebugUI::GetTheme();
			if (State.PreviewAction != State.Action)
			{
				State.Preview = HInputActionState{};
				State.PreviewAction = State.Action;
				State.Triggers = 0;
			}
			State.Preview.Update(Action, GetInput().ReadAction(Action), DeltaTime);
			if (State.Preview.bDown && !State.Preview.bWasDown)
				State.Triggers = 0;
			if (State.Preview.bTriggered)
			{
				State.Triggers++;
				State.TriggerFlash = 0.15f;
			}
			State.TriggerFlash = std::max(State.TriggerFlash - DeltaTime, 0.0f);

			const HInputActionState& S = State.Preview;
			Editor::PropertyLabel("Now", "Press its keys: what the game reads this frame");
			ImGui::TextColored(S.bDown ? Theme.Text : Theme.TextFaint, "%.2f, %.2f", S.Value.X, S.Value.Y);
			ImGui::SameLine(0.0f, 16.0f);
			ImGui::TextColored(S.bDown ? Theme.Text : Theme.TextFaint, S.bDown ? "down %.2f s" : "up", S.HeldTime);
			ImGui::SameLine(0.0f, 16.0f);
			ImGui::TextColored(State.TriggerFlash > 0.0f ? Theme.Accent : Theme.TextFaint, "triggered %i", State.Triggers);
		}

		void DrawActionDetails(HInputWorkspaceState& State, HInputMap& Map, float DeltaTime)
		{
			HInputAction& Action = Map.Actions[State.Action];

			// Renamed when the field is left
			static std::string NameEdit;
			static int NameEditAction = -1;
			static bool bNameActive = false;
			if (NameEditAction != State.Action || !bNameActive)
			{
				NameEdit = Action.Name;
				NameEditAction = State.Action;
			}
			Editor::PropertyLabel("Name", "Code reads it by this name: Input.Triggered(\"...\")");
			ImGui::SetNextItemWidth(-FLT_MIN);
			InputString("##Name", NameEdit);
			bNameActive = ImGui::IsItemActive();
			if (ImGui::IsItemDeactivatedAfterEdit() && !NameEdit.empty() && NameEdit != Action.Name)
			{
				if (std::any_of(Map.Actions.begin(), Map.Actions.end(), [&](const HInputAction& A) { return A.Name == NameEdit; }))
					Log::Warning("There is already an action named %s", NameEdit.c_str());
				else
					Action.Name = NameEdit;
			}

			Editor::PropertyLabel("Category", "Gameplay, Menu: settings menus group by it");
			ImGui::SetNextItemWidth(-FLT_MIN);
			InputString("##Category", Action.Category);

			Editor::PropertyLabel("Dead zone", "Below this length the action is at rest");
			ImGui::SetNextItemWidth(-FLT_MIN);
			ImGui::SliderFloat("##DeadZone", &Action.DeadZone, 0.0f, 0.9f, "%.2f");

			Editor::PropertyLabel("Hold time", "Triggered once held this long; 0: when pressed");
			ImGui::SetNextItemWidth(-FLT_MIN);
			ImGui::DragFloat("##HoldTime", &Action.HoldTime, 0.01f, 0.0f, 10.0f, "%.2f s");

			Editor::PropertyLabel("Repeat time", "Triggered again every this while held; 0: never");
			ImGui::SetNextItemWidth(-FLT_MIN);
			ImGui::DragFloat("##RepeatTime", &Action.RepeatTime, 0.01f, 0.0f, 10.0f, "%.2f s");

			DrawPreview(State, Action, DeltaTime);

			ImGui::Spacing();
			Editor::SectionTitle("Bindings");
			DrawBindings(State, Action);
		}

		///////////////////////////////////////////////////////////////////////////////////////////
		// Devices

		void Pill(int Id, const char* Label, bool bLit, bool bSameLine)
		{
			const DebugUI::HTheme& Theme = DebugUI::GetTheme();
			const float Width = ImGui::CalcTextSize(Label).x + ImGui::GetStyle().FramePadding.x * 2.0f;
			if (bSameLine)
			{
				ImGui::SameLine(0.0f, 4.0f);
				if (ImGui::GetContentRegionAvail().x < Width)
					ImGui::NewLine();
			}
			ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ImGui::GetFrameHeight() * 0.5f);
			ImGui::PushStyleColor(ImGuiCol_Button, bLit ? Theme.Accent : Theme.Field);
			ImGui::PushStyleColor(ImGuiCol_Text, bLit ? Theme.Background : Theme.TextDim);
			ImGui::PushID(Id);
			ImGui::SmallButton(Label);
			ImGui::PopID();
			ImGui::PopStyleColor(2);
			ImGui::PopStyleVar();
		}

		void Bar(const char* Label, float Value, float Min)
		{
			ImGui::PushID(Label);
			ImGui::PushStyleColor(ImGuiCol_PlotHistogram, DebugUI::GetTheme().Accent);
			char Text[64];
			snprintf(Text, sizeof(Text), "%s  %.2f", Label, Value);
			ImGui::ProgressBar(std::clamp((Value - Min) / (1.0f - Min), 0.0f, 1.0f), ImVec2(-FLT_MIN, 0.0f), Text);
			ImGui::PopStyleColor();
			ImGui::PopID();
		}

		void Stick(const char* Label, float X, float Y)
		{
			const DebugUI::HTheme& Theme = DebugUI::GetTheme();
			ImGui::PushID(Label);
			const float Radius = 26.0f;
			const ImVec2 Min = ImGui::GetCursorScreenPos();
			const ImVec2 Centre(Min.x + Radius + 2.0f, Min.y + Radius + 2.0f);
			ImDrawList* DrawList = ImGui::GetWindowDrawList();
			DrawList->AddCircleFilled(Centre, Radius, ImGui::GetColorU32(Theme.Field), 32);
			DrawList->AddCircle(Centre, Radius, ImGui::GetColorU32(Theme.Border), 32);
			DrawList->AddCircleFilled(ImVec2(Centre.x + X * Radius, Centre.y - Y * Radius), 4.0f, ImGui::GetColorU32(Theme.Accent), 12);
			ImGui::Dummy(ImVec2(Radius * 2.0f + 4.0f, Radius * 2.0f + 4.0f));
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s  %.2f, %.2f", Label, X, Y);
			ImGui::PopID();
		}

		void DrawLive(const HInputDevice* Device)
		{
			if (Device == nullptr)
			{
				int Count = 0;
				const bool* Keys = SDL_GetKeyboardState(&Count);
				bool bAny = false;
				ImGui::PushID("Keys");
				for (int Key = 1; Key < Count; Key++)
				{
					if (Keys[Key])
					{
						Pill(Key, SDL_GetScancodeName((SDL_Scancode)Key), true, bAny);
						bAny = true;
					}
				}
				ImGui::PopID();
				ImGui::PushID("Mouse");
				for (int Button = SDL_BUTTON_LEFT; Button <= SDL_BUTTON_X2; Button++)
				{
					const HInputBinding Binding{ .Device = EInputDevice::MouseButton, .Code = Button };
					Pill(Button, GetBindingLabel(Binding).c_str(), GetInput().ReadBinding(Binding) > 0.0f, bAny || Button > SDL_BUTTON_LEFT);
				}
				ImGui::PopID();
				return;
			}

			if (SDL_Gamepad* Pad = Device->Gamepad)
			{
				auto Axis = [Pad](SDL_GamepadAxis A) { return SDL_GetGamepadAxis(Pad, A) / 32767.0f; };
				Stick("Left stick", Axis(SDL_GAMEPAD_AXIS_LEFTX), -Axis(SDL_GAMEPAD_AXIS_LEFTY));
				ImGui::SameLine(0.0f, 16.0f);
				Stick("Right stick", Axis(SDL_GAMEPAD_AXIS_RIGHTX), -Axis(SDL_GAMEPAD_AXIS_RIGHTY));
				ImGui::SameLine(0.0f, 16.0f);
				ImGui::BeginGroup();
				Bar("Left trigger", Axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), 0.0f);
				Bar("Right trigger", Axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER), 0.0f);
				ImGui::EndGroup();
				ImGui::PushID("Buttons");
				for (int Button = 0; Button < SDL_GAMEPAD_BUTTON_COUNT; Button++)
				{
					if (!SDL_GamepadHasButton(Pad, (SDL_GamepadButton)Button))
						continue;
					const HInputBinding Binding{ .Device = EInputDevice::PadButton, .Code = Button };
					Pill(Button, GetBindingLabel(Binding, Pad).c_str(), SDL_GetGamepadButton(Pad, (SDL_GamepadButton)Button), Button > 0);
				}
				ImGui::PopID();
				return;
			}

			SDL_Joystick* Joystick = Device->Joystick;
			for (int Axis = 0; Axis < SDL_GetNumJoystickAxes(Joystick); Axis++)
				Bar(("Axis " + std::to_string(Axis)).c_str(), SDL_GetJoystickAxis(Joystick, Axis) / 32767.0f, -1.0f);
			ImGui::PushID("Buttons");
			for (int Button = 0; Button < SDL_GetNumJoystickButtons(Joystick); Button++)
				Pill(Button, std::to_string(Button).c_str(), SDL_GetJoystickButton(Joystick, Button), Button > 0);
			ImGui::PopID();
			if (SDL_GetNumJoystickHats(Joystick) > 0)
			{
				const Uint8 Hat = SDL_GetJoystickHat(Joystick, 0);
				const char* const Names[] = { "Up", "Right", "Down", "Left" };
				ImGui::PushID("Hat");
				for (int Direction = 0; Direction < 4; Direction++)
					Pill(Direction, Names[Direction], (Hat & (1 << Direction)) != 0, Direction > 0);
				ImGui::PopID();
			}
		}

		void DrawHaptics(HInputWorkspaceState& State, const HInputDevice& Device)
		{
			ImGui::PushID("Rumble");
			if (Device.Gamepad != nullptr && Device.bRumble)
			{
				Editor::PropertyLabel("Low motor");
				ImGui::SetNextItemWidth(-FLT_MIN);
				ImGui::SliderFloat("##Low", &State.RumbleLow, 0.0f, 1.0f, "%.2f");
				Editor::PropertyLabel("High motor");
				ImGui::SetNextItemWidth(-FLT_MIN);
				ImGui::SliderFloat("##High", &State.RumbleHigh, 0.0f, 1.0f, "%.2f");
				if (ImGui::Button(ICON_VIBRATE " Rumble"))
					SDL_RumbleGamepad(Device.Gamepad, (Uint16)(State.RumbleLow * 65535), (Uint16)(State.RumbleHigh * 65535), 500);
			}
			if (Device.Gamepad != nullptr && Device.bTriggerRumble)
			{
				ImGui::SameLine();
				if (ImGui::Button(ICON_VIBRATE " Rumble triggers"))
					SDL_RumbleGamepadTriggers(Device.Gamepad, (Uint16)(State.TriggerRumble * 65535), (Uint16)(State.TriggerRumble * 65535), 500);
			}
			if (Device.Gamepad != nullptr && Device.bLight)
			{
				Editor::PropertyLabel("Light");
				if (ImGui::ColorEdit3("##Light", &State.Light.X, ImGuiColorEditFlags_NoInputs))
					SDL_SetGamepadLED(Device.Gamepad, (Uint8)(State.Light.X * 255), (Uint8)(State.Light.Y * 255), (Uint8)(State.Light.Z * 255));
			}
			ImGui::PopID();
			if (Device.bAdaptiveTriggers)
			{
				ImGui::Spacing();
				Editor::SectionTitle("Trigger feel");
				ImGui::PushID("Feel");
				static const char* const Sides[] = { "L2", "R2" };
				static const char* const SideTips[] = { "Left trigger", "Right trigger" };
				Editor::Segmented("##Side", State.FeelSide, Sides, SideTips, 2);
				static const char* const Types[] = { "Off", "Resistance", "Weapon", "Vibration" };
				int Type = (int)State.Feel.Type;
				ImGui::SetNextItemWidth(160.0f);
				if (ImGui::Combo("Feel", &Type, Types, 4))
					State.Feel.Type = (ETriggerFeel)Type;
				ImGui::SetNextItemWidth(160.0f);
				ImGui::SliderFloat("Start", &State.Feel.Start, 0.0f, 1.0f, "%.2f");
				if (State.Feel.Type == ETriggerFeel::Weapon)
				{
					ImGui::SetNextItemWidth(160.0f);
					ImGui::SliderFloat("End", &State.Feel.End, 0.0f, 1.0f, "%.2f");
				}
				ImGui::SetNextItemWidth(160.0f);
				ImGui::SliderFloat("Strength", &State.Feel.Strength, 0.0f, 1.0f, "%.2f");
				if (State.Feel.Type == ETriggerFeel::Vibration)
				{
					ImGui::SetNextItemWidth(160.0f);
					ImGui::SliderFloat("Frequency", &State.Feel.Frequency, 1.0f, 120.0f, "%.0f Hz");
				}
				if (ImGui::Button("Apply"))
					GetInput().TestTriggerFeel(Device.Id, (ETriggerSide)State.FeelSide, State.Feel);
				ImGui::SameLine();
				if (ImGui::Button("Both off"))
				{
					GetInput().TestTriggerFeel(Device.Id, ETriggerSide::Left, HInputTriggerFeel{});
					GetInput().TestTriggerFeel(Device.Id, ETriggerSide::Right, HInputTriggerFeel{});
				}
				Editor::TextFaint("The game sets it with Input.SetTriggerFeel");
				ImGui::PopID();
			}
			if (Device.Haptic != nullptr)
			{
				ImGui::Spacing();
				Editor::SectionTitle("Force feedback");
				ImGui::PushID("Force");
				Editor::PropertyLabel("Force", "Negative pushes left");
				ImGui::SetNextItemWidth(-FLT_MIN);
				ImGui::SliderFloat("##Force", &State.Force, -1.0f, 1.0f, "%.2f");
				Editor::PropertyLabel("Spring", "Pulls to the centre");
				ImGui::SetNextItemWidth(-FLT_MIN);
				ImGui::SliderFloat("##Spring", &State.Spring, 0.0f, 1.0f, "%.2f");
				ImGui::Button("Hold to apply");
				const bool bHeld = ImGui::IsItemActive();
				if (bHeld != State.bWheelHeld)
					GetInput().TestWheel(Device.Id, bHeld ? State.Force : 0.0f, bHeld ? State.Spring : 0.0f);
				State.bWheelHeld = bHeld;
				ImGui::PopID();
			}
		}

		void DrawDevices(HInputWorkspaceState& State)
		{
			Editor::SectionTitle("Devices");
			if (ImGui::Selectable(ICON_KEYBOARD "  Keyboard and mouse", State.Device == 0))
				State.Device = 0;
			const HInputDevice* Selected = nullptr;
			for (const HInputDevice& Device : GetInput().GetDevices())
			{
				ImGui::PushID((int)Device.Id);
				const std::string Label = std::string(Device.Gamepad != nullptr ? ICON_GAMEPAD : ICON_WHEEL) + "  " + Device.Name;
				if (ImGui::Selectable(Label.c_str(), State.Device == Device.Id))
					State.Device = Device.Id;
				if (Device.Gamepad != nullptr && Device.Gamepad == GetInput().Pad())
				{
					ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::CalcTextSize("in use").x);
					Editor::TextFaint("in use");
				}
				if (State.Device == Device.Id)
					Selected = &Device;
				ImGui::PopID();
			}
			if (Selected == nullptr)
				State.Device = 0;

			ImGui::Spacing();
			Editor::SectionTitle("Live");
			ImGui::PushID("Live");
			DrawLive(Selected);
			ImGui::PopID();
			if (Selected != nullptr)
			{
				ImGui::Spacing();
				Editor::SectionTitle("Haptics");
				ImGui::PushID("Haptics");
				DrawHaptics(State, *Selected);
				ImGui::PopID();
			}
		}

		///////////////////////////////////////////////////////////////////////////////////////////

		void DrawWorkspace(HInputWorkspaceState& State, float DeltaTime)
		{
			if (!State.bLoaded)
				LoadFiles(State);
			HInputFile* File = State.GetFile();

			// A tab per file
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 5.0f));
			if (ImGui::BeginTabBar("##Files", ImGuiTabBarFlags_FittingPolicyScroll | ImGuiTabBarFlags_DrawSelectedOverline))
			{
				for (int i = 0; i < (int)State.Files.size(); i++)
				{
					const HInputFile& Tab = State.Files[i];
					ImGui::PushID(i);
					const std::string Label = std::string(ICON_GAMEPAD " ") + std::filesystem::path(Tab.Path).stem().string() + (Tab.IsDirty() ? " *" : "") + "###File";
					if (ImGui::BeginTabItem(Label.c_str(), nullptr, State.bSelectFile && State.File == i ? ImGuiTabItemFlags_SetSelected : 0))
					{
						if (State.File != i && !State.bSelectFile)
						{
							State.File = i;
							State.Action = Tab.Map.Actions.empty() ? -1 : 0;
						}
						ImGui::EndTabItem();
					}
					if (ImGui::IsItemHovered())
						ImGui::SetTooltip("Data/%s", Tab.Path.c_str());
					ImGui::PopID();
				}
				ImGui::EndTabBar();
			}
			State.bSelectFile = false;
			ImGui::PopStyleVar();
			File = State.GetFile();

			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
			if (ImGui::Button(ICON_PLUS " New File"))
				CreateFile(State);
			File = State.GetFile();
			if (File != nullptr)
			{
				ImGui::SameLine();
				ImGui::BeginDisabled(!File->IsDirty());
				if (ImGui::Button(ICON_SAVE " Save"))
					SaveFile(*File);
				ImGui::EndDisabled();
				ImGui::SameLine();
				Editor::ToolbarDivider();
				ImGui::SameLine();
				ImGui::BeginDisabled(File->Undo.empty());
				if (Editor::IconButton("##Undo", ICON_UNDO, "Undo (Ctrl+Z)"))
					StepUndo(State, true);
				ImGui::EndDisabled();
				ImGui::SameLine();
				ImGui::BeginDisabled(File->Redo.empty());
				if (Editor::IconButton("##Redo", ICON_REDO, "Redo (Ctrl+Y)"))
					StepUndo(State, false);
				ImGui::EndDisabled();
				ImGui::SameLine();
				Editor::SearchField("##Filter", State.Filter, "Filter actions", 220.0f);
			}
			ImGui::PopStyleVar();
			ImGui::Spacing();

			if (File == nullptr)
			{
				Editor::EmptyState("No input file yet", "New File creates Data/Input/Default.cinput: the game's actions (Jump, Move, Look)\nand the keys and buttons bound to them.");
				return;
			}

			HInputMap& Map = File->Map;
			if (State.Action >= (int)Map.Actions.size())
				State.Action = (int)Map.Actions.size() - 1;

			if (ImGui::BeginTable("##Layout", 3, ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV, ImGui::GetContentRegionAvail()))
			{
				ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthStretch, 0.22f);
				ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 0.48f);
				ImGui::TableSetupColumn("Devices", ImGuiTableColumnFlags_WidthStretch, 0.30f);
				ImGui::TableNextRow();

				ImGui::TableSetColumnIndex(0);
				if (ImGui::BeginChild("##Actions", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding))
					DrawActionList(State, Map);
				ImGui::EndChild();

				ImGui::TableSetColumnIndex(1);
				if (ImGui::BeginChild("##Action", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding))
				{
					if (State.Action >= 0)
						DrawActionDetails(State, Map, DeltaTime);
					else
						Editor::EmptyState("No action selected", "Pick one on the left, or add one.");
					DrawListenPopup(State, Map);
				}
				ImGui::EndChild();

				ImGui::TableSetColumnIndex(2);
				if (ImGui::BeginChild("##Devices", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding))
					DrawDevices(State);
				ImGui::EndChild();

				ImGui::EndTable();
			}

			TrackUndo(*File);
		}
	}

	void RegisterInputWorkspace()
	{
		auto State = std::make_shared<HInputWorkspaceState>();

		HEditorWorkspace Workspace;
		Workspace.Label = ICON_GAMEPAD " Input";
		Workspace.AssetTypes = { Reflection::FindStruct<HInputMap>() };
		Workspace.OpenAsset = [State](HEditorState&, EngineWorld&, const std::string& Path)
		{
			if (!State->bLoaded)
				LoadFiles(*State);
			const std::string Wanted = std::filesystem::path(Path).generic_string();
			for (int i = 0; i < (int)State->Files.size(); i++)
			{
				if (State->Files[i].Path == Wanted)
				{
					State->File = i;
					State->bSelectFile = true;
					State->Action = State->Files[i].Map.Actions.empty() ? -1 : 0;
					return true;
				}
			}
			Log::Warning("%s is not one of the project's input files (Project.json InputMaps)", Wanted.c_str());
			return false;
		};
		Workspace.Draw = [State](HEditorState& Editor, EngineWorld&) { DrawWorkspace(*State, Editor.DeltaTime); };
		Workspace.Destroy = [State](HEditorState&, EngineWorld&)
		{
			for (const HInputDevice& Device : GetInput().GetDevices()) // what the tests left on
			{
				if (Device.Gamepad != nullptr)
					SDL_RumbleGamepad(Device.Gamepad, 0, 0, 0);
				GetInput().TestTriggerFeel(Device.Id, ETriggerSide::Left, HInputTriggerFeel{});
				GetInput().TestTriggerFeel(Device.Id, ETriggerSide::Right, HInputTriggerFeel{});
				GetInput().TestWheel(Device.Id, 0.0f, 0.0f);
			}
		};

		Workspace.DocumentName = [State](HEditorState&, EngineWorld&)
		{
			HInputFile* File = State->GetFile();
			return File != nullptr ? std::filesystem::path(File->Path).stem().string() : std::string();
		};
		Workspace.HasUnsavedChanges = [State](HEditorState&, EngineWorld&)
		{
			return std::any_of(State->Files.begin(), State->Files.end(), [](const HInputFile& File) { return File.IsDirty(); });
		};
		Workspace.SaveDocument = [State](HEditorState&, EngineWorld&)
		{
			bool bSaved = true;
			for (HInputFile& File : State->Files)
				if (File.IsDirty())
					bSaved &= SaveFile(File);
			return bSaved;
		};

		HEditorAction Save;
		Save.Menu = "File";
		Save.Name = "Save Input";
		Save.Icon = ICON_SAVE;
		Save.Shortcuts = { { SDLK_S, ShortcutCtrl } };
		Save.bAllowInTextInput = true;
		Save.Execute = [State](HEditorState&, EngineWorld&) { if (HInputFile* File = State->GetFile()) SaveFile(*File); };
		Save.CanExecute = [State](HEditorState&, EngineWorld&) { HInputFile* File = State->GetFile(); return File != nullptr && File->IsDirty(); };
		Workspace.Actions.push_back(std::move(Save));

		HEditorAction Undo;
		Undo.Menu = "Edit";
		Undo.Name = "Undo";
		Undo.Icon = ICON_UNDO;
		Undo.bRepeat = true;
		Undo.Shortcuts = { { SDLK_Z, ShortcutCtrl } };
		Undo.Execute = [State](HEditorState&, EngineWorld&) { StepUndo(*State, true); };
		Undo.CanExecute = [State](HEditorState&, EngineWorld&) { HInputFile* File = State->GetFile(); return File != nullptr && !File->Undo.empty() && !ImGui::IsAnyItemActive(); };
		Workspace.Actions.push_back(std::move(Undo));

		HEditorAction Redo;
		Redo.Menu = "Edit";
		Redo.Name = "Redo";
		Redo.Icon = ICON_REDO;
		Redo.bRepeat = true;
		Redo.Shortcuts = { { SDLK_Y, ShortcutCtrl }, { SDLK_Z, ShortcutCtrl | ShortcutShift } };
		Redo.Execute = [State](HEditorState&, EngineWorld&) { StepUndo(*State, false); };
		Redo.CanExecute = [State](HEditorState&, EngineWorld&) { HInputFile* File = State->GetFile(); return File != nullptr && !File->Redo.empty() && !ImGui::IsAnyItemActive(); };
		Workspace.Actions.push_back(std::move(Redo));

		RegisterEditorWorkspace(std::move(Workspace));
	}
}

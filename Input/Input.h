#pragma once

// Input, in two layers.
//
//   Devices  the keyboard, mouse, pad and wheel as SDL sees them, by SDL's own types:
//              Input.KeyPressed(SDL_SCANCODE_F1)    Input.PadAxis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER)
//            For prototypes, debug keys and tools.
//
//   Actions  what the game means, bound to inputs in data (Data/Input/*.cinput) so players can rebind them:
//              Input.Triggered("Interact")    Input.Vector("Move")    Input.Axis("Accelerate")
//            Whoever polls decides when an action matters: the pause menu polls the menu's actions,
//            the player's code does not run meanwhile.
//
// Without focus (the console is open, the editor has the input) both read as nothing, and haptics stop.

#include <Core/Reflection.h>
#include <Core/Types.h>
#include <Math/Vector2.h>
#include <Math/Vector3.h>

#include <SDL3/SDL.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Columbus
{
	///////////////////////////////////////////////////////////////////////////////////////////////
	// Actions: data

	enum class EInputDevice
	{
		Key,            // Code: SDL_Scancode
		MouseButton,    // Code: SDL_BUTTON_LEFT ...
		MouseMotion,    // Code: 0 X, 1 Y (pixels this frame, Y up), 2 the wheel
		PadButton,      // Code: SDL_GamepadButton, by position: South is Cross, or B on a Nintendo layout
		PadAxis,        // Code: SDL_GamepadAxis; sticks -1..1 with Y up, triggers 0..1
		JoystickButton, // Code: the button's number
		JoystickAxis,   // Code: the axis' number, from where it rested when connected (pedals rest at an end)
		JoystickHat,    // Code: SDL_HAT_UP, SDL_HAT_RIGHT ...
	};

	// One input feeding one component of an action
	struct HInputBinding
	{
		EInputDevice Device = EInputDevice::Key;
		int Code = 0;
		int Component = 0;   // 0 X, 1 Y: W feeds Move's Y, the stick's X axis feeds its X
		float Scale = 1.0f;  // negative for the opposite direction (S, A); the mouse's pixels to the stick's range
		bool bFixed = false; // players cannot rebind it

		bool operator==(const HInputBinding&) const = default;
	};

	struct HInputAction
	{
		std::string Name;
		std::string Category;    // Gameplay, Menu: rebinding menus group by it and look for clashes within it
		std::vector<HInputBinding> Bindings;
		float DeadZone = 0.0f;   // on the value's length: below it the action is at rest
		float HoldTime = 0.0f;   // Triggered once held this long; 0 when pressed
		float RepeatTime = 0.0f; // Triggered again every this while held (menus scrolling); 0 never

		bool operator==(const HInputAction&) const = default;
	};

	// A .cinput file: the project's actions, or the player's rebound ones
	struct HInputMap
	{
		std::vector<HInputAction> Actions;
	};

	// An action from frame to frame
	struct HInputActionState
	{
		Vector2 Value;
		bool bDown = false, bWasDown = false, bTriggered = false;
		float HeldTime = 0.0f;    // seconds down; on the frame it is released, how long it was
		float NextTrigger = 0.0f; // the held time it triggers at next

		void Update(const HInputAction& Action, const Vector2& NewValue, float DeltaTime);
	};

	// .cinput files, saved by reflection
	bool LoadInputMap(const std::string& Path, HInputMap& Map);
	bool SaveInputMap(const std::string& Path, const HInputMap& Map);

	// As shown to players, with the pad's own labels when given one: "Space", "Cross", "B", "Left Stick X"
	std::string GetBindingLabel(const HInputBinding& Binding, SDL_Gamepad* Pad = nullptr);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Haptics: data

	enum class ETriggerSide : u8 { Left, Right };
	enum class ETriggerFeel : u8 { Off, Resistance, Weapon, Vibration };

	// How a DualSense trigger resists, over the pull from 0 to 1
	struct HInputTriggerFeel
	{
		ETriggerFeel Type = ETriggerFeel::Off;
		float Start = 0.0f;
		float End = 1.0f;        // Weapon: where it gives way
		float Strength = 1.0f;
		float Frequency = 30.0f; // Vibration, Hz

		bool operator==(const HInputTriggerFeel&) const = default;
	};

	// A connected pad, wheel or joystick, with SDL's handles for anything not wrapped here
	struct HInputDevice
	{
		SDL_JoystickID Id = 0;
		std::string Name;
		SDL_Joystick* Joystick = nullptr; // always
		SDL_Gamepad* Gamepad = nullptr;   // when SDL knows its layout; wheels are joysticks
		SDL_Haptic* Haptic = nullptr;     // force feedback
		bool bRumble = false, bTriggerRumble = false, bLight = false, bAdaptiveTriggers = false;

		float Rest[16] = {};              // joystick axes when connected
		HInputTriggerFeel SentFeel[2];    // what was last sent, to send changes only
		float SentForce = 0.0f, SentSpring = 0.0f;
		int ForceEffect = -1, SpringEffect = -1;
	};

	// Buttons as events leave them: down now, and pressed or released since the last frame
	template <int Count>
	struct HInputButtons
	{
		bool Down[Count] = {};
		bool Pressed[Count] = {}, Released[Count] = {};         // this frame
		bool PressedNext[Count] = {}, ReleasedNext[Count] = {}; // from events, for the next frame

		void Set(int Button, bool bDown)
		{
			if (Button < 0 || Button >= Count || Down[Button] == bDown)
				return;
			Down[Button] = bDown;
			(bDown ? PressedNext : ReleasedNext)[Button] = true;
		}
		void ReleaseAll()
		{
			for (int i = 0; i < Count; i++)
				Set(i, false);
		}
		void NextFrame()
		{
			std::copy(std::begin(PressedNext), std::end(PressedNext), Pressed);
			std::copy(std::begin(ReleasedNext), std::end(ReleasedNext), Released);
			std::fill(std::begin(PressedNext), std::end(PressedNext), false);
			std::fill(std::begin(ReleasedNext), std::end(ReleasedNext), false);
		}
		bool IsDown(int Button) const { return Button >= 0 && Button < Count && Down[Button]; }
		bool IsPressed(int Button) const { return Button >= 0 && Button < Count && Pressed[Button]; }
		bool IsReleased(int Button) const { return Button >= 0 && Button < Count && Released[Button]; }
		// 1 while down, and for the frame of a press too short to be seen down
		float Value(int Button) const { return IsDown(Button) || IsPressed(Button) ? 1.0f : 0.0f; }
	};

	///////////////////////////////////////////////////////////////////////////////////////////////

	// One player for now: one pad (the one last used) and one wheel or joystick (the first)
	class HInput
	{
	public:
		// The engine runs it
		void Init();
		void Shutdown();
		void ProcessEvent(const SDL_Event& Event);
		void SetFocus(bool bFocus);
		bool HasFocus() const { return bFocus; }
		void Update(float DeltaTime);
		void LoadProject(); // the project's .cinput files, then the player's rebinds
		void Reset();       // between plays: actions at rest, haptics off
		void DrawDebugWindow();

		///////////////////////////////////////////////////////////////////////////////////////////
		// Devices. Presses come from events: a tap between two frames is still pressed and released.

		bool KeyDown(SDL_Scancode Key) const;
		bool KeyPressed(SDL_Scancode Key) const;
		bool KeyReleased(SDL_Scancode Key) const;

		bool MouseDown(int Button) const; // SDL_BUTTON_LEFT ...
		bool MousePressed(int Button) const;
		bool MouseReleased(int Button) const;
		Vector2 MouseDelta() const;       // pixels this frame, Y up
		float MouseWheel() const;         // this frame

		bool PadDown(SDL_GamepadButton Button) const;
		bool PadPressed(SDL_GamepadButton Button) const;
		bool PadReleased(SDL_GamepadButton Button) const;
		float PadAxis(SDL_GamepadAxis Axis) const; // sticks -1..1 with Y up, triggers 0..1
		SDL_Gamepad* Pad() const;                  // the pad in use, for everything else SDL offers

		bool JoystickDown(int Button) const;
		bool JoystickPressed(int Button) const;
		bool JoystickReleased(int Button) const;
		float JoystickAxis(int Axis) const;        // from where it rested when connected
		u8 JoystickHat() const;                    // SDL_HAT_UP | SDL_HAT_RIGHT ...
		SDL_Joystick* Joystick() const;

		const std::vector<HInputDevice>& GetDevices() const { return Devices; }
		// A binding's input now, before its scale, focus or not: for tools
		float ReadBinding(const HInputBinding& Binding) const;
		// An action's value from its bindings now, after its dead zone and scale, focus or not: for tools
		Vector2 ReadAction(const HInputAction& Action) const;

		///////////////////////////////////////////////////////////////////////////////////////////
		// Actions. An unknown name is an error and reads as nothing.

		bool Down(std::string_view Action) const;      // past its dead zone
		bool Pressed(std::string_view Action) const;
		bool Released(std::string_view Action) const;
		bool Triggered(std::string_view Action) const; // pressed, or held HoldTime; again every RepeatTime
		float HeldFor(std::string_view Action) const;  // seconds; on the frame it is released, how long it was
		float Axis(std::string_view Action) const;     // X
		Vector2 Vector(std::string_view Action) const;

		// Sensitivity and inverting, from the game's settings: the action's value times this. (1, -1) inverts Y.
		// Kept when the actions are loaded again.
		void SetActionScale(std::string_view Action, const Vector2& Scale);

		// The game's actions, with the bindings players start from
		void SetActions(std::vector<HInputAction> NewActions);
		const std::vector<HInputAction>& GetActions() const { return Actions; }

		// Rebinding, for a settings menu. Binding is the index in the action's list; one past the end adds one.
		bool Rebind(std::string_view Action, int Binding, const HInputBinding& To);
		bool Unbind(std::string_view Action, int Binding);
		void ResetBindings();
		// The actions players changed: saved to Saved/InputBindings.cinput, set on start
		std::vector<HInputAction> GetPlayerBindings() const;
		void SetPlayerBindings(const std::vector<HInputAction>& Changed);
		bool SavePlayerBindings() const;

		// Press to bind: the input that went down this frame, focus or not. Mouse motion does not count.
		std::optional<HInputBinding> GetPressedBinding() const;
		// For "press [X] to interact": the action's first binding on the kind of device last used
		const HInputBinding* GetPromptBinding(std::string_view Action) const;

		///////////////////////////////////////////////////////////////////////////////////////////
		// Haptics: on the pad in use and on the wheel. Lasting ones stay until changed.

		void Rumble(float Low, float High, float Seconds);
		void RumbleTriggers(float Left, float Right, float Seconds);
		void SetLight(const Vector3& Colour);
		void SetTriggerFeel(ETriggerSide Side, const HInputTriggerFeel& Feel);
		void SetWheelForce(float Force);     // -1..1, negative pushes left
		void SetWheelSpring(float Strength); // 0..1, pulls to the centre

		// Straight to a device, focus or not, for tools trying them out. The game's requests do not see these:
		// turn them off again.
		void TestTriggerFeel(SDL_JoystickID Device, ETriggerSide Side, const HInputTriggerFeel& Feel);
		void TestWheel(SDL_JoystickID Device, float Force, float Spring);

	private:
		void Open(SDL_JoystickID Id);
		void Close(SDL_JoystickID Id);
		HInputDevice* FindDevice(SDL_JoystickID Id);
		const HInputDevice* FindDevice(SDL_JoystickID Id) const;
		void UsePad(SDL_JoystickID Id);
		int FindAction(std::string_view Name) const;
		const HInputActionState& GetState(std::string_view Action) const;
		void SendHaptics();

		bool bFocus = false;

		HInputButtons<SDL_SCANCODE_COUNT> Keys;
		HInputButtons<8> MouseButtons;                      // by SDL_BUTTON_*
		HInputButtons<SDL_GAMEPAD_BUTTON_COUNT> PadButtons; // of the pad in use
		HInputButtons<128> JoystickButtons;                 // of the wheel
		Vector2 MouseMotion, MouseMotionNext;               // this frame, and gathering for the next
		float MouseWheelValue = 0.0f, MouseWheelNext = 0.0f;
		float PadAxes[SDL_GAMEPAD_AXIS_COUNT] = {}, PrevPadAxes[SDL_GAMEPAD_AXIS_COUNT] = {};
		float JoystickAxes[16] = {}, PrevJoystickAxes[16] = {};
		u8 Hat = 0, PrevHat = 0;

		std::vector<HInputDevice> Devices;
		SDL_JoystickID PadId = 0, JoystickId = 0;
		EInputDevice LastDevice = EInputDevice::Key;

		std::vector<HInputAction> Actions, Defaults;
		std::vector<HInputActionState> States; // by action
		std::map<std::string, Vector2, std::less<>> Scales;

		HInputTriggerFeel Feel[2];
		float WheelForce = 0.0f, WheelSpring = 0.0f;
	};

	HInput& GetInput();
}

CREFLECT_DECLARE_ENUM(Columbus::EInputDevice, "3B0E54A2-61C8-4D7F-9E15-8A2C47D06B91");
CREFLECT_DECLARE_STRUCT(Columbus::HInputBinding, 1, "C7D2195E-0F4B-4A38-B6E1-5D93A8E2F014");
CREFLECT_DECLARE_STRUCT(Columbus::HInputAction, 1, "4E8A6C13-B92D-47F0-A5C8-1F07D3E96B2A");
CREFLECT_DECLARE_STRUCT(Columbus::HInputMap, 2, "6A1C2E5B-7D44-4F0E-9B83-3E2B0C9D51A7");

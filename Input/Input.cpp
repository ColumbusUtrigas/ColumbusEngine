#include "Input/Input.h"
#include <Profiling/Profiling.h>

#include "Core/CVar.h"
#include "Core/Serialisation.h"
#include "Math/MathUtil.h"
#include "Scene/Project.h"
#include "System/Log.h"

#include "Lib/imgui/imgui.h"

#include <cfloat>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>

using namespace Columbus;

CREFLECT_ENUM_BEGIN(EInputDevice, "")
	CREFLECT_ENUM_FIELD(EInputDevice::Key, 0)
	CREFLECT_ENUM_FIELD(EInputDevice::MouseButton, 1)
	CREFLECT_ENUM_FIELD(EInputDevice::MouseMotion, 2)
	CREFLECT_ENUM_FIELD(EInputDevice::PadButton, 3)
	CREFLECT_ENUM_FIELD(EInputDevice::PadAxis, 4)
	CREFLECT_ENUM_FIELD(EInputDevice::JoystickButton, 5)
	CREFLECT_ENUM_FIELD(EInputDevice::JoystickAxis, 6)
	CREFLECT_ENUM_FIELD(EInputDevice::JoystickHat, 7)
CREFLECT_ENUM_END()

CREFLECT_STRUCT_BEGIN(HInputBinding, "")
	CREFLECT_STRUCT_FIELD(EInputDevice, Device, "")
	CREFLECT_STRUCT_FIELD(int, Code, "")
	CREFLECT_STRUCT_FIELD(int, Component, "")
	CREFLECT_STRUCT_FIELD(float, Scale, "")
	CREFLECT_STRUCT_FIELD(bool, bFixed, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HInputAction, "")
	CREFLECT_STRUCT_FIELD(std::string, Name, "")
	CREFLECT_STRUCT_FIELD(std::string, Category, "")
	CREFLECT_STRUCT_FIELD_ARRAY(HInputBinding, Bindings, "")
	CREFLECT_STRUCT_FIELD(float, DeadZone, "")
	CREFLECT_STRUCT_FIELD(float, HoldTime, "")
	CREFLECT_STRUCT_FIELD(float, RepeatTime, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HInputMap, "")
	CREFLECT_STRUCT_FIELD_ARRAY(HInputAction, Actions, "")
CREFLECT_STRUCT_END()

ConsoleVariable<bool> CVar_InputDebug("input.debug", "Shows the Input window: devices and actions", false);

namespace Columbus
{
	namespace
	{
		float Normalise(Sint16 Value) { return Math::Clamp(Value / 32767.0f, -1.0f, 1.0f); }
		bool IsPast(float Value) { return fabsf(Value) >= 0.5f; }

		// For prompts: which actions' bindings the player is using
		int GetDeviceKind(EInputDevice Device)
		{
			switch (Device)
			{
			case EInputDevice::PadButton:
			case EInputDevice::PadAxis:        return 1;
			case EInputDevice::JoystickButton:
			case EInputDevice::JoystickAxis:
			case EInputDevice::JoystickHat:    return 2;
			default:                           return 0; // keyboard and mouse
			}
		}

		std::string GetPlayerBindingsPath()
		{
			return GCurrentProject->BasePath + "/Saved/InputBindings.cinput";
		}

		///////////////////////////////////////////////////////////////////////////////////////////
		// DualSense trigger effects: SDL passes the output report through (SDL_SendGamepadEffect)

		struct HDualSenseEffects
		{
			u8 EnableBits1, EnableBits2, RumbleRight, RumbleLeft;
			u8 HeadphoneVolume, SpeakerVolume, MicrophoneVolume, AudioEnableBits, MicLightMode, AudioMuteBits;
			u8 RightTrigger[11];
			u8 LeftTrigger[11];
			u8 Unknown1[6];
			u8 LedFlags, Unknown2[2], LedAnim, LedBrightness, PadLights, LedRed, LedGreen, LedBlue;
		};
		static_assert(sizeof(HDualSenseEffects) == 47);

		// Over ten zones of the pull: 0x05 off, 0x21 resistance, 0x25 weapon, 0x26 vibration
		void EncodeFeel(const HInputTriggerFeel& Feel, u8 Out[11])
		{
			memset(Out, 0, 11);
			const int Strength = (int)std::lround(Math::Clamp(Feel.Strength, 0.0f, 1.0f) * 8.0f);
			if (Feel.Type == ETriggerFeel::Off || Strength <= 0)
			{
				Out[0] = 0x05;
				return;
			}

			if (Feel.Type == ETriggerFeel::Weapon)
			{
				const int Start = Math::Clamp((int)std::lround(Feel.Start * 9.0f), 2, 7);
				const int End = Math::Clamp((int)std::lround(Feel.End * 9.0f), Start + 1, 8);
				const u32 Zones = (1u << Start) | (1u << End);
				Out[0] = 0x25;
				Out[1] = (u8)Zones;
				Out[2] = (u8)(Zones >> 8);
				Out[3] = (u8)(Strength - 1);
				return;
			}

			u32 Zones = 0, Strengths = 0;
			for (int Zone = Math::Clamp((int)std::lround(Feel.Start * 9.0f), 0, 9); Zone < 10; Zone++)
			{
				Zones |= 1u << Zone;
				Strengths |= (u32)(Strength - 1) << (3 * Zone);
			}
			Out[0] = Feel.Type == ETriggerFeel::Resistance ? 0x21 : 0x26;
			Out[1] = (u8)Zones;
			Out[2] = (u8)(Zones >> 8);
			memcpy(Out + 3, &Strengths, 4);
			if (Feel.Type == ETriggerFeel::Vibration)
				Out[9] = (u8)Math::Clamp((int)std::lround(Feel.Frequency), 1, 255);
		}

		void SendFeel(HInputDevice& Device, ETriggerSide Side, const HInputTriggerFeel& Feel)
		{
			HDualSenseEffects Effects = {};
			Effects.EnableBits1 = Side == ETriggerSide::Right ? 0x04 : 0x08;
			EncodeFeel(Feel, Side == ETriggerSide::Right ? Effects.RightTrigger : Effects.LeftTrigger);
			SDL_SendGamepadEffect(Device.Gamepad, &Effects, sizeof(Effects));
		}

		// A constant force or a spring on the steering axis; zero stops it
		void SendWheelEffect(HInputDevice& Device, bool bSpring, float Amount)
		{
			int& Effect = bSpring ? Device.SpringEffect : Device.ForceEffect;
			if (Amount == 0.0f)
			{
				if (Effect >= 0)
					SDL_StopHapticEffect(Device.Haptic, Effect);
				return;
			}

			SDL_HapticEffect Data = {};
			SDL_HapticDirection Direction = {};
			Direction.type = SDL_HAPTIC_STEERING_AXIS;
			if (bSpring)
			{
				Data.type = SDL_HAPTIC_SPRING;
				Data.condition.direction = Direction;
				Data.condition.length = SDL_HAPTIC_INFINITY;
				Data.condition.right_sat[0] = Data.condition.left_sat[0] = (Uint16)(Amount * 65535.0f);
				Data.condition.right_coeff[0] = Data.condition.left_coeff[0] = (Sint16)(Amount * 32767.0f);
			}
			else
			{
				Data.type = SDL_HAPTIC_CONSTANT;
				Data.constant.direction = Direction;
				Data.constant.length = SDL_HAPTIC_INFINITY;
				Data.constant.level = (Sint16)(Amount * 32767.0f);
			}

			if (Effect < 0)
				Effect = SDL_CreateHapticEffect(Device.Haptic, &Data);
			else
				SDL_UpdateHapticEffect(Device.Haptic, Effect, &Data);
			if (Effect >= 0)
				SDL_RunHapticEffect(Device.Haptic, Effect, 1);
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Files and labels

	bool LoadInputMap(const std::string& Path, HInputMap& Map)
	{
		std::ifstream File(std::filesystem::u8path(Path));
		if (!File)
			return false;
		nlohmann::json Json = nlohmann::json::parse(File, nullptr, false);
		if (Json.is_discarded() || !Json.is_object())
		{
			Log::Error("Input: %s is not valid JSON", Path.c_str());
			return false;
		}
		Map = HInputMap{};
		HMissingFields Missing;
		Reflection_DeserialiseStructJson(Map, Json, &Missing);
		Missing.Report(Path);
		return true;
	}

	bool SaveInputMap(const std::string& Path, const HInputMap& Map)
	{
		nlohmann::json Json;
		Reflection_SerialiseStructJson(const_cast<HInputMap&>(Map), Json);
		std::error_code Error;
		std::filesystem::create_directories(std::filesystem::u8path(Path).parent_path(), Error);
		std::ofstream File(std::filesystem::u8path(Path));
		File << Json.dump(1, '\t');
		return (bool)File;
	}

	std::string GetBindingLabel(const HInputBinding& Binding, SDL_Gamepad* Pad)
	{
		const int Code = Binding.Code;
		switch (Binding.Device)
		{
		case EInputDevice::Key:
		{
			const char* Name = SDL_GetScancodeName((SDL_Scancode)Code);
			return Name != nullptr && *Name != 0 ? Name : "Key " + std::to_string(Code);
		}
		case EInputDevice::MouseButton:
		{
			const char* const Names[] = { "Mouse", "Mouse Left", "Mouse Middle", "Mouse Right", "Mouse X1", "Mouse X2" };
			return Code > 0 && Code < (int)std::size(Names) ? Names[Code] : "Mouse " + std::to_string(Code);
		}
		case EInputDevice::MouseMotion:
		{
			const char* const Names[] = { "Mouse X", "Mouse Y", "Mouse Wheel" };
			return Code >= 0 && Code < (int)std::size(Names) ? Names[Code] : "Mouse";
		}
		case EInputDevice::PadButton:
		{
			if (Pad != nullptr)
			{
				switch (SDL_GetGamepadButtonLabel(Pad, (SDL_GamepadButton)Code))
				{
				case SDL_GAMEPAD_BUTTON_LABEL_A:        return "A";
				case SDL_GAMEPAD_BUTTON_LABEL_B:        return "B";
				case SDL_GAMEPAD_BUTTON_LABEL_X:        return "X";
				case SDL_GAMEPAD_BUTTON_LABEL_Y:        return "Y";
				case SDL_GAMEPAD_BUTTON_LABEL_CROSS:    return "Cross";
				case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE:   return "Circle";
				case SDL_GAMEPAD_BUTTON_LABEL_SQUARE:   return "Square";
				case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: return "Triangle";
				default: break;
				}
			}
			const char* const Names[] = { "South", "East", "West", "North", "Back", "Guide", "Start", "Left Stick", "Right Stick",
				"Left Shoulder", "Right Shoulder", "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "Misc", "Right Paddle 1",
				"Left Paddle 1", "Right Paddle 2", "Left Paddle 2", "Touchpad", "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6" };
			static_assert(std::size(Names) == SDL_GAMEPAD_BUTTON_COUNT);
			return Code >= 0 && Code < (int)std::size(Names) ? Names[Code] : "Pad " + std::to_string(Code);
		}
		case EInputDevice::PadAxis:
		{
			const char* const Names[] = { "Left Stick X", "Left Stick Y", "Right Stick X", "Right Stick Y", "Left Trigger", "Right Trigger" };
			static_assert(std::size(Names) == SDL_GAMEPAD_AXIS_COUNT);
			return Code >= 0 && Code < (int)std::size(Names) ? Names[Code] : "Pad Axis " + std::to_string(Code);
		}
		case EInputDevice::JoystickButton: return "Button " + std::to_string(Code);
		case EInputDevice::JoystickAxis:   return "Axis " + std::to_string(Code);
		case EInputDevice::JoystickHat:
			return Code == SDL_HAT_UP ? "Hat Up" : Code == SDL_HAT_RIGHT ? "Hat Right" : Code == SDL_HAT_DOWN ? "Hat Down" : Code == SDL_HAT_LEFT ? "Hat Left" : "Hat";
		}
		return "?";
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Lifetime and devices

	void HInput::Init()
	{
		PROFILE_SCOPE("Start input", Loading);
		SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1"); // the editor reads pads while another window has focus
		if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD | SDL_INIT_HAPTIC))
			Log::Error("Input: %s", SDL_GetError());

		int Count = 0;
		if (SDL_JoystickID* Ids = SDL_GetJoysticks(&Count))
		{
			for (int i = 0; i < Count; i++)
				Open(Ids[i]);
			SDL_free(Ids);
		}
		LoadProject();
	}

	void HInput::Shutdown()
	{
		SetFocus(false);
		SendHaptics();
		while (!Devices.empty())
			Close(Devices.back().Id);
		SDL_QuitSubSystem(SDL_INIT_GAMEPAD | SDL_INIT_HAPTIC);
	}

	void HInput::Open(SDL_JoystickID Id)
	{
		if (FindDevice(Id) != nullptr)
			return;

		HInputDevice Device;
		Device.Id = Id;
		if (SDL_IsGamepad(Id) && SDL_GetJoystickTypeForID(Id) != SDL_JOYSTICK_TYPE_WHEEL)
		{
			Device.Gamepad = SDL_OpenGamepad(Id);
			Device.Joystick = SDL_GetGamepadJoystick(Device.Gamepad);
			const SDL_PropertiesID Properties = SDL_GetGamepadProperties(Device.Gamepad);
			Device.bRumble = SDL_GetBooleanProperty(Properties, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false);
			Device.bTriggerRumble = SDL_GetBooleanProperty(Properties, SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN, false);
			Device.bLight = SDL_GetBooleanProperty(Properties, SDL_PROP_GAMEPAD_CAP_RGB_LED_BOOLEAN, false);
			Device.bAdaptiveTriggers = SDL_GetGamepadType(Device.Gamepad) == SDL_GAMEPAD_TYPE_PS5;
		}
		else
		{
			Device.Joystick = SDL_OpenJoystick(Id);
		}
		if (Device.Joystick == nullptr)
		{
			Log::Error("Input: could not open device %u: %s", Id, SDL_GetError());
			return;
		}

		Device.Name = SDL_GetJoystickName(Device.Joystick) ? SDL_GetJoystickName(Device.Joystick) : "Joystick";
		for (int Axis = 0; Axis < std::min(SDL_GetNumJoystickAxes(Device.Joystick), 16); Axis++)
			Device.Rest[Axis] = Normalise(SDL_GetJoystickAxis(Device.Joystick, Axis));
		if (SDL_IsJoystickHaptic(Device.Joystick))
			Device.Haptic = SDL_OpenHapticFromJoystick(Device.Joystick);

		if (Device.Gamepad != nullptr && PadId == 0)
			PadId = Id;
		if (Device.Gamepad == nullptr && JoystickId == 0)
			JoystickId = Id;

		Log::Message("Input: %s connected", Device.Name.c_str());
		Devices.push_back(std::move(Device));
	}

	void HInput::Close(SDL_JoystickID Id)
	{
		auto It = std::find_if(Devices.begin(), Devices.end(), [Id](const HInputDevice& Device) { return Device.Id == Id; });
		if (It == Devices.end())
			return;
		if (It->Haptic != nullptr)
			SDL_CloseHaptic(It->Haptic);
		if (It->Gamepad != nullptr)
			SDL_CloseGamepad(It->Gamepad);
		else
			SDL_CloseJoystick(It->Joystick);
		Log::Message("Input: %s disconnected", It->Name.c_str());
		Devices.erase(It);

		// The next of the same kind takes over
		if (Id == PadId)
		{
			PadButtons.ReleaseAll();
			auto Next = std::find_if(Devices.begin(), Devices.end(), [](const HInputDevice& Device) { return Device.Gamepad != nullptr; });
			PadId = Next != Devices.end() ? Next->Id : 0;
		}
		if (Id == JoystickId)
		{
			JoystickButtons.ReleaseAll();
			auto Next = std::find_if(Devices.begin(), Devices.end(), [](const HInputDevice& Device) { return Device.Gamepad == nullptr; });
			JoystickId = Next != Devices.end() ? Next->Id : 0;
		}
	}

	HInputDevice* HInput::FindDevice(SDL_JoystickID Id)
	{
		auto It = std::find_if(Devices.begin(), Devices.end(), [Id](const HInputDevice& Device) { return Device.Id == Id; });
		return It != Devices.end() ? &*It : nullptr;
	}

	const HInputDevice* HInput::FindDevice(SDL_JoystickID Id) const
	{
		return const_cast<HInput*>(this)->FindDevice(Id);
	}

	void HInput::UsePad(SDL_JoystickID Id)
	{
		if (Id == PadId)
			return;
		PadButtons.ReleaseAll();
		PadId = Id;
	}

	void HInput::ProcessEvent(const SDL_Event& Event)
	{
		switch (Event.type)
		{
		case SDL_EVENT_JOYSTICK_ADDED:
			Open(Event.jdevice.which);
			break;
		case SDL_EVENT_JOYSTICK_REMOVED:
			Close(Event.jdevice.which);
			break;

		case SDL_EVENT_KEY_DOWN:
		case SDL_EVENT_KEY_UP:
			Keys.Set(Event.key.scancode, Event.key.down);
			LastDevice = EInputDevice::Key;
			break;

		case SDL_EVENT_MOUSE_BUTTON_DOWN:
		case SDL_EVENT_MOUSE_BUTTON_UP:
			MouseButtons.Set(Event.button.button, Event.button.down);
			LastDevice = EInputDevice::MouseButton;
			break;
		case SDL_EVENT_MOUSE_MOTION:
			MouseMotionNext += Vector2(Event.motion.xrel, -Event.motion.yrel);
			LastDevice = EInputDevice::MouseMotion;
			break;
		case SDL_EVENT_MOUSE_WHEEL:
			MouseWheelNext += Event.wheel.y;
			break;

		// The pad in use is the one last pressed or pushed
		case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
		case SDL_EVENT_GAMEPAD_BUTTON_UP:
			if (Event.gbutton.down)
			{
				UsePad(Event.gbutton.which);
				LastDevice = EInputDevice::PadButton;
			}
			if (Event.gbutton.which == PadId)
				PadButtons.Set(Event.gbutton.button, Event.gbutton.down);
			break;
		case SDL_EVENT_GAMEPAD_AXIS_MOTION:
			if (abs(Event.gaxis.value) > 16000)
			{
				UsePad(Event.gaxis.which);
				LastDevice = EInputDevice::PadAxis;
			}
			break;

		case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
		case SDL_EVENT_JOYSTICK_BUTTON_UP:
			if (Event.jbutton.which == JoystickId)
			{
				JoystickButtons.Set(Event.jbutton.button, Event.jbutton.down);
				LastDevice = EInputDevice::JoystickButton;
			}
			break;

		default:
			break;
		}
	}

	void HInput::SetFocus(bool bInFocus)
	{
		if (bFocus && !bInFocus)
		{
			for (HInputDevice& Device : Devices)
			{
				if (Device.Gamepad != nullptr)
				{
					SDL_RumbleGamepad(Device.Gamepad, 0, 0, 0);
					SDL_RumbleGamepadTriggers(Device.Gamepad, 0, 0, 0);
				}
			}
		}
		bFocus = bInFocus;
	}

	void HInput::Reset()
	{
		States.assign(Actions.size(), HInputActionState{});
		Feel[0] = Feel[1] = HInputTriggerFeel{};
		WheelForce = WheelSpring = 0.0f;
		const bool bHadFocus = bFocus;
		SetFocus(false); // stops rumble
		bFocus = bHadFocus;
		SendHaptics();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// A frame

	void HInput::Update(float DeltaTime)
	{
		Keys.NextFrame();
		MouseButtons.NextFrame();
		PadButtons.NextFrame();
		JoystickButtons.NextFrame();
		MouseMotion = MouseMotionNext;
		MouseMotionNext = Vector2(0.0f);
		MouseWheelValue = MouseWheelNext;
		MouseWheelNext = 0.0f;

		memcpy(PrevPadAxes, PadAxes, sizeof(PadAxes));
		memset(PadAxes, 0, sizeof(PadAxes));
		if (const HInputDevice* Device = FindDevice(PadId))
		{
			for (int Axis = 0; Axis < SDL_GAMEPAD_AXIS_COUNT; Axis++)
				PadAxes[Axis] = Normalise(SDL_GetGamepadAxis(Device->Gamepad, (SDL_GamepadAxis)Axis));
			PadAxes[SDL_GAMEPAD_AXIS_LEFTY] *= -1.0f;
			PadAxes[SDL_GAMEPAD_AXIS_RIGHTY] *= -1.0f;
		}

		memcpy(PrevJoystickAxes, JoystickAxes, sizeof(JoystickAxes));
		memset(JoystickAxes, 0, sizeof(JoystickAxes));
		PrevHat = Hat;
		Hat = 0;
		if (const HInputDevice* Device = FindDevice(JoystickId))
		{
			for (int Axis = 0; Axis < std::min(SDL_GetNumJoystickAxes(Device->Joystick), 16); Axis++)
				JoystickAxes[Axis] = Normalise(SDL_GetJoystickAxis(Device->Joystick, Axis)) - Device->Rest[Axis];
			if (SDL_GetNumJoystickHats(Device->Joystick) > 0)
				Hat = SDL_GetJoystickHat(Device->Joystick, 0);
		}

		for (size_t i = 0; i < Actions.size(); i++)
			States[i].Update(Actions[i], bFocus ? ReadAction(Actions[i]) : Vector2(0.0f), DeltaTime);

		SendHaptics();
	}

	Vector2 HInput::ReadAction(const HInputAction& Action) const
	{
		Vector2 Value(0.0f);
		for (const HInputBinding& Binding : Action.Bindings)
			(Binding.Component == 1 ? Value.Y : Value.X) += ReadBinding(Binding) * Binding.Scale;

		const float Length = Value.Length();
		if (Length <= Action.DeadZone)
			return Vector2(0.0f);
		if (Action.DeadZone > 0.0f)
			Value *= (Length - Action.DeadZone) / (1.0f - Action.DeadZone) / Length; // starts from zero past it

		if (auto It = Scales.find(Action.Name); It != Scales.end())
		{
			Value.X *= It->second.X;
			Value.Y *= It->second.Y;
		}
		return Value;
	}

	void HInputActionState::Update(const HInputAction& Action, const Vector2& NewValue, float DeltaTime)
	{
		Value = NewValue;
		bWasDown = bDown;
		bDown = Value.X != 0.0f || Value.Y != 0.0f;
		if (bDown && !bWasDown)
		{
			HeldTime = 0.0f;
			NextTrigger = Action.HoldTime;
		}
		else if (bDown)
		{
			HeldTime += DeltaTime;
		}
		else if (!bWasDown)
		{
			HeldTime = 0.0f; // kept for the frame it is released
		}
		bTriggered = bDown && HeldTime >= NextTrigger;
		if (bTriggered)
			NextTrigger = Action.RepeatTime > 0.0f ? NextTrigger + Action.RepeatTime : FLT_MAX;
	}

	float HInput::ReadBinding(const HInputBinding& Binding) const
	{
		const int Code = Binding.Code;
		switch (Binding.Device)
		{
		case EInputDevice::Key:            return Keys.Value(Code);
		case EInputDevice::MouseButton:    return MouseButtons.Value(Code);
		case EInputDevice::MouseMotion:    return Code == 0 ? MouseMotion.X : Code == 1 ? MouseMotion.Y : Code == 2 ? MouseWheelValue : 0.0f;
		case EInputDevice::PadButton:      return PadButtons.Value(Code);
		case EInputDevice::PadAxis:        return Code >= 0 && Code < SDL_GAMEPAD_AXIS_COUNT ? PadAxes[Code] : 0.0f;
		case EInputDevice::JoystickButton: return JoystickButtons.Value(Code);
		case EInputDevice::JoystickAxis:   return Code >= 0 && Code < 16 ? JoystickAxes[Code] : 0.0f;
		case EInputDevice::JoystickHat:    return (Hat & Code) != 0 ? 1.0f : 0.0f;
		}
		return 0.0f;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Devices

	bool HInput::KeyDown(SDL_Scancode Key) const { return bFocus && Keys.IsDown(Key); }
	bool HInput::KeyPressed(SDL_Scancode Key) const { return bFocus && Keys.IsPressed(Key); }
	bool HInput::KeyReleased(SDL_Scancode Key) const { return bFocus && Keys.IsReleased(Key); }

	bool HInput::MouseDown(int Button) const { return bFocus && MouseButtons.IsDown(Button); }
	bool HInput::MousePressed(int Button) const { return bFocus && MouseButtons.IsPressed(Button); }
	bool HInput::MouseReleased(int Button) const { return bFocus && MouseButtons.IsReleased(Button); }
	Vector2 HInput::MouseDelta() const { return bFocus ? MouseMotion : Vector2(0.0f); }
	float HInput::MouseWheel() const { return bFocus ? MouseWheelValue : 0.0f; }

	bool HInput::PadDown(SDL_GamepadButton Button) const { return bFocus && PadButtons.IsDown(Button); }
	bool HInput::PadPressed(SDL_GamepadButton Button) const { return bFocus && PadButtons.IsPressed(Button); }
	bool HInput::PadReleased(SDL_GamepadButton Button) const { return bFocus && PadButtons.IsReleased(Button); }
	float HInput::PadAxis(SDL_GamepadAxis Axis) const { return bFocus && Axis >= 0 && Axis < SDL_GAMEPAD_AXIS_COUNT ? PadAxes[Axis] : 0.0f; }
	SDL_Gamepad* HInput::Pad() const { const HInputDevice* Device = FindDevice(PadId); return Device != nullptr ? Device->Gamepad : nullptr; }

	bool HInput::JoystickDown(int Button) const { return bFocus && JoystickButtons.IsDown(Button); }
	bool HInput::JoystickPressed(int Button) const { return bFocus && JoystickButtons.IsPressed(Button); }
	bool HInput::JoystickReleased(int Button) const { return bFocus && JoystickButtons.IsReleased(Button); }
	float HInput::JoystickAxis(int Axis) const { return bFocus && Axis >= 0 && Axis < 16 ? JoystickAxes[Axis] : 0.0f; }
	u8 HInput::JoystickHat() const { return bFocus ? Hat : 0; }
	SDL_Joystick* HInput::Joystick() const { const HInputDevice* Device = FindDevice(JoystickId); return Device != nullptr ? Device->Joystick : nullptr; }

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Actions

	int HInput::FindAction(std::string_view Name) const
	{
		for (size_t i = 0; i < Actions.size(); i++)
		{
			if (Actions[i].Name == Name)
				return (int)i;
		}
		return -1;
	}

	const HInputActionState& HInput::GetState(std::string_view Action) const
	{
		static const HInputActionState Rest;
		const int Index = FindAction(Action);
		if (Index < 0)
		{
			Log::Error("Input: no action %.*s", (int)Action.size(), Action.data());
			return Rest;
		}
		return States[Index];
	}

	bool HInput::Down(std::string_view Action) const { return GetState(Action).bDown; }
	bool HInput::Pressed(std::string_view Action) const { const HInputActionState& S = GetState(Action); return S.bDown && !S.bWasDown; }
	bool HInput::Released(std::string_view Action) const { const HInputActionState& S = GetState(Action); return !S.bDown && S.bWasDown; }
	bool HInput::Triggered(std::string_view Action) const { return GetState(Action).bTriggered; }
	float HInput::HeldFor(std::string_view Action) const { return GetState(Action).HeldTime; }
	float HInput::Axis(std::string_view Action) const { return GetState(Action).Value.X; }
	Vector2 HInput::Vector(std::string_view Action) const { return GetState(Action).Value; }

	void HInput::SetActionScale(std::string_view Action, const Vector2& Scale)
	{
		Scales.insert_or_assign(std::string(Action), Scale);
	}

	void HInput::SetActions(std::vector<HInputAction> NewActions)
	{
		Actions = Defaults = std::move(NewActions);
		States.assign(Actions.size(), HInputActionState{});
	}

	void HInput::LoadProject()
	{
		if (GCurrentProject == nullptr)
			return;

		// The files Project.json lists, or Input/Default.cinput
		const bool bListed = !GCurrentProject->InputMaps.empty();
		const std::vector<std::string> Paths = bListed ? GCurrentProject->InputMaps : std::vector<std::string>{ "Input/Default.cinput" };
		std::vector<HInputAction> All;
		std::vector<const std::string*> Origins; // The file each action of All came from
		for (const std::string& Path : Paths)
		{
			HInputMap Map;
			if (!LoadInputMap(GCurrentProject->DataPath + "/" + Path, Map))
			{
				if (bListed)
					Log::Error("Input: could not load %s", Path.c_str());
				continue;
			}

			for (HInputAction& Action : Map.Actions)
			{
				const auto Same = std::find_if(All.begin(), All.end(), [&](const HInputAction& A) { return A.Name == Action.Name; });
				if (Same != All.end())
				{
					Log::Error("Input: action %s in %s is already defined in %s, ignored", Action.Name.c_str(), Path.c_str(), Origins[Same - All.begin()]->c_str());
					continue;
				}
				All.push_back(std::move(Action));
				Origins.push_back(&Path);
			}
		}
		SetActions(std::move(All));

		HInputMap Player;
		if (LoadInputMap(GetPlayerBindingsPath(), Player))
			SetPlayerBindings(Player.Actions);
	}

	bool HInput::Rebind(std::string_view Action, int Binding, const HInputBinding& To)
	{
		const int Index = FindAction(Action);
		if (Index < 0)
			return false;
		std::vector<HInputBinding>& Bindings = Actions[Index].Bindings;
		if (Binding == (int)Bindings.size())
			Bindings.emplace_back();
		if (Binding < 0 || Binding >= (int)Bindings.size() || Bindings[Binding].bFixed)
			return false;
		Bindings[Binding] = To;
		Bindings[Binding].bFixed = false;
		return true;
	}

	bool HInput::Unbind(std::string_view Action, int Binding)
	{
		const int Index = FindAction(Action);
		if (Index < 0)
			return false;
		std::vector<HInputBinding>& Bindings = Actions[Index].Bindings;
		if (Binding < 0 || Binding >= (int)Bindings.size() || Bindings[Binding].bFixed)
			return false;
		Bindings.erase(Bindings.begin() + Binding);
		return true;
	}

	void HInput::ResetBindings()
	{
		Actions = Defaults;
	}

	std::vector<HInputAction> HInput::GetPlayerBindings() const
	{
		std::vector<HInputAction> Changed;
		for (size_t i = 0; i < Actions.size(); i++)
		{
			if (Actions[i] != Defaults[i])
				Changed.push_back(Actions[i]);
		}
		return Changed;
	}

	// Actions the game no longer has are dropped
	void HInput::SetPlayerBindings(const std::vector<HInputAction>& Changed)
	{
		ResetBindings();
		for (const HInputAction& Action : Changed)
		{
			if (const int Index = FindAction(Action.Name); Index >= 0)
				Actions[Index].Bindings = Action.Bindings;
		}
	}

	bool HInput::SavePlayerBindings() const
	{
		if (GCurrentProject == nullptr)
			return false;
		return SaveInputMap(GetPlayerBindingsPath(), HInputMap{ GetPlayerBindings() });
	}

	std::optional<HInputBinding> HInput::GetPressedBinding() const
	{
		auto Found = [](EInputDevice Device, int Code, float Scale = 1.0f) { return HInputBinding{ .Device = Device, .Code = Code, .Scale = Scale }; };

		for (int Key = 1; Key < SDL_SCANCODE_COUNT; Key++)
			if (Keys.Pressed[Key]) return Found(EInputDevice::Key, Key);
		for (int Button = 1; Button < 8; Button++)
			if (MouseButtons.Pressed[Button]) return Found(EInputDevice::MouseButton, Button);
		for (int Button = 0; Button < SDL_GAMEPAD_BUTTON_COUNT; Button++)
			if (PadButtons.Pressed[Button]) return Found(EInputDevice::PadButton, Button);
		for (int Axis = 0; Axis < SDL_GAMEPAD_AXIS_COUNT; Axis++)
			if (IsPast(PadAxes[Axis]) && !IsPast(PrevPadAxes[Axis])) return Found(EInputDevice::PadAxis, Axis, PadAxes[Axis] < 0.0f ? -1.0f : 1.0f);
		for (int Button = 0; Button < 128; Button++)
			if (JoystickButtons.Pressed[Button]) return Found(EInputDevice::JoystickButton, Button);
		if (const u8 NewHat = Hat & ~PrevHat)
			return Found(EInputDevice::JoystickHat, NewHat & -NewHat); // its lowest direction
		for (int Axis = 0; Axis < 16; Axis++)
			if (IsPast(JoystickAxes[Axis]) && !IsPast(PrevJoystickAxes[Axis])) return Found(EInputDevice::JoystickAxis, Axis, JoystickAxes[Axis] < 0.0f ? -1.0f : 1.0f);
		return std::nullopt;
	}

	const HInputBinding* HInput::GetPromptBinding(std::string_view Action) const
	{
		const int Index = FindAction(Action);
		if (Index < 0)
		{
			Log::Error("Input: no action %.*s", (int)Action.size(), Action.data());
			return nullptr;
		}
		for (const HInputBinding& Binding : Actions[Index].Bindings)
		{
			if (GetDeviceKind(Binding.Device) == GetDeviceKind(LastDevice))
				return &Binding;
		}
		return nullptr;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Haptics

	void HInput::Rumble(float Low, float High, float Seconds)
	{
		if (SDL_Gamepad* Gamepad = Pad(); Gamepad != nullptr && bFocus)
			SDL_RumbleGamepad(Gamepad, (Uint16)(Math::Clamp(Low, 0.0f, 1.0f) * 65535), (Uint16)(Math::Clamp(High, 0.0f, 1.0f) * 65535), (Uint32)(Seconds * 1000));
	}

	void HInput::RumbleTriggers(float Left, float Right, float Seconds)
	{
		if (SDL_Gamepad* Gamepad = Pad(); Gamepad != nullptr && bFocus)
			SDL_RumbleGamepadTriggers(Gamepad, (Uint16)(Math::Clamp(Left, 0.0f, 1.0f) * 65535), (Uint16)(Math::Clamp(Right, 0.0f, 1.0f) * 65535), (Uint32)(Seconds * 1000));
	}

	void HInput::SetLight(const Vector3& Colour)
	{
		if (SDL_Gamepad* Gamepad = Pad())
			SDL_SetGamepadLED(Gamepad, (Uint8)(Math::Clamp(Colour.X, 0.0f, 1.0f) * 255), (Uint8)(Math::Clamp(Colour.Y, 0.0f, 1.0f) * 255), (Uint8)(Math::Clamp(Colour.Z, 0.0f, 1.0f) * 255));
	}

	void HInput::SetTriggerFeel(ETriggerSide Side, const HInputTriggerFeel& NewFeel) { Feel[(int)Side] = NewFeel; }
	void HInput::SetWheelForce(float Force) { WheelForce = Math::Clamp(Force, -1.0f, 1.0f); }
	void HInput::SetWheelSpring(float Strength) { WheelSpring = Math::Clamp(Strength, 0.0f, 1.0f); }

	// Lasting effects follow what is asked, on the pad in use, while in focus: losing focus, changing pads
	// and quitting all stop them
	void HInput::SendHaptics()
	{
		for (HInputDevice& Device : Devices)
		{
			if (Device.bAdaptiveTriggers)
			{
				for (int Side = 0; Side < 2; Side++)
				{
					const HInputTriggerFeel Wanted = bFocus && Device.Id == PadId ? Feel[Side] : HInputTriggerFeel{};
					if (Wanted != Device.SentFeel[Side])
						SendFeel(Device, (ETriggerSide)Side, Device.SentFeel[Side] = Wanted);
				}
			}
			if (Device.Haptic != nullptr)
			{
				const float Force = bFocus ? WheelForce : 0.0f;
				const float Spring = bFocus ? WheelSpring : 0.0f;
				if (Force != Device.SentForce)
					SendWheelEffect(Device, false, Device.SentForce = Force);
				if (Spring != Device.SentSpring)
					SendWheelEffect(Device, true, Device.SentSpring = Spring);
			}
		}
	}

	void HInput::TestTriggerFeel(SDL_JoystickID Id, ETriggerSide Side, const HInputTriggerFeel& TestFeel)
	{
		if (HInputDevice* Device = FindDevice(Id); Device != nullptr && Device->bAdaptiveTriggers)
			SendFeel(*Device, Side, TestFeel);
	}

	void HInput::TestWheel(SDL_JoystickID Id, float Force, float Spring)
	{
		if (HInputDevice* Device = FindDevice(Id); Device != nullptr && Device->Haptic != nullptr)
		{
			SendWheelEffect(*Device, false, Math::Clamp(Force, -1.0f, 1.0f));
			SendWheelEffect(*Device, true, Math::Clamp(Spring, 0.0f, 1.0f));
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////

	void HInput::DrawDebugWindow()
	{
		if (!CVar_InputDebug.GetValue())
			return;

		ImGui::SetNextWindowSize(ImVec2(420, 520), ImGuiCond_FirstUseEver);
		bool bOpen = true;
		if (ImGui::Begin("Input", &bOpen))
		{
			ImGui::Text("Focus: %s", bFocus ? "the game" : "not the game (everything reads as nothing)");
			for (const HInputDevice& Device : Devices)
				ImGui::BulletText("%s%s", Device.Name.c_str(), Device.Id == PadId ? "  (in use)" : Device.Id == JoystickId ? "  (the wheel)" : "");

			if (ImGui::BeginTable("##InputActions", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
			{
				ImGui::TableSetupColumn("Action");
				ImGui::TableSetupColumn("State");
				ImGui::TableSetupColumn("Value");
				ImGui::TableHeadersRow();
				for (size_t i = 0; i < Actions.size(); i++)
				{
					const HInputActionState& S = States[i];
					ImGui::TableNextRow();
					ImGui::TableNextColumn();
					if (S.bDown)
						ImGui::TextUnformatted(Actions[i].Name.c_str());
					else
						ImGui::TextDisabled("%s", Actions[i].Name.c_str());
					ImGui::TableNextColumn();
					if (S.bDown)
						ImGui::Text("%s %.2fs", S.bTriggered ? "Triggered" : "Down", S.HeldTime);
					else
						ImGui::TextDisabled("-");
					ImGui::TableNextColumn();
					ImGui::Text("%.2f %.2f", S.Value.X, S.Value.Y);
				}
				ImGui::EndTable();
			}
		}
		ImGui::End();
		if (!bOpen)
			CVar_InputDebug.SetValue(false);
	}

	HInput& GetInput()
	{
		static HInput Input;
		return Input;
	}
}

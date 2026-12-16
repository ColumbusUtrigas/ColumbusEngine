#include "TestFramework.h"

#include "Input/Input.h"
#include "System/Log.h"

#include "Lib/json/single_include/nlohmann/json.hpp"

#include <SDL3/SDL.h>

#include <cmath>
#include <filesystem>
#include <fstream>

using namespace Columbus;

// Input is fed SDL events, as the hosts do: no devices needed.

namespace
{
	constexpr float Frame = 1.0f / 60.0f;

	bool Near(float A, float B) { return fabsf(A - B) < 0.001f; }

	void SendKey(HInput& Input, SDL_Scancode Key, bool bDown)
	{
		SDL_Event Event = {};
		Event.type = bDown ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
		Event.key.scancode = Key;
		Event.key.down = bDown;
		Input.ProcessEvent(Event);
	}

	void SendMouseMotion(HInput& Input, float X, float Y)
	{
		SDL_Event Event = {};
		Event.type = SDL_EVENT_MOUSE_MOTION;
		Event.motion.xrel = X;
		Event.motion.yrel = Y;
		Input.ProcessEvent(Event);
	}

	HInputBinding Key(SDL_Scancode Code, int Component = 0, float Scale = 1.0f)
	{
		return HInputBinding{ .Device = EInputDevice::Key, .Code = Code, .Component = Component, .Scale = Scale };
	}

	HInputAction Action(const char* Name, std::vector<HInputBinding> Bindings)
	{
		return HInputAction{ .Name = Name, .Bindings = std::move(Bindings) };
	}
}

TEST_CASE(Input, DevicesFromEvents)
{
	HInput Input;
	Input.SetFocus(true);

	SendKey(Input, SDL_SCANCODE_F1, true);
	Input.Update(Frame);
	CHECK(Input.KeyPressed(SDL_SCANCODE_F1));
	CHECK(Input.KeyDown(SDL_SCANCODE_F1));

	Input.Update(Frame);
	CHECK(!Input.KeyPressed(SDL_SCANCODE_F1));
	CHECK(Input.KeyDown(SDL_SCANCODE_F1));

	SendKey(Input, SDL_SCANCODE_F1, false);
	Input.Update(Frame);
	CHECK(Input.KeyReleased(SDL_SCANCODE_F1));
	CHECK(!Input.KeyDown(SDL_SCANCODE_F1));

	// A tap between two frames is still seen
	SendKey(Input, SDL_SCANCODE_E, true);
	SendKey(Input, SDL_SCANCODE_E, false);
	Input.Update(Frame);
	CHECK(Input.KeyPressed(SDL_SCANCODE_E));
	CHECK(Input.KeyReleased(SDL_SCANCODE_E));
	CHECK(!Input.KeyDown(SDL_SCANCODE_E));

	SendMouseMotion(Input, 3.0f, 4.0f);
	SendMouseMotion(Input, 1.0f, 0.0f);
	Input.Update(Frame);
	CHECK(Near(Input.MouseDelta().X, 4.0f));
	CHECK(Near(Input.MouseDelta().Y, -4.0f)); // Y up
	Input.Update(Frame);
	CHECK(Near(Input.MouseDelta().X, 0.0f));

	// Without focus, nothing
	SendKey(Input, SDL_SCANCODE_F1, true);
	Input.SetFocus(false);
	Input.Update(Frame);
	CHECK(!Input.KeyPressed(SDL_SCANCODE_F1));
	CHECK(!Input.KeyDown(SDL_SCANCODE_F1));
}

TEST_CASE(Input, ActionsTrigger)
{
	HInput Input;
	Input.SetFocus(true);
	HInputAction Open = Action("Open", { Key(SDL_SCANCODE_E) });
	Open.HoldTime = 0.5f;
	HInputAction Scroll = Action("Scroll", { Key(SDL_SCANCODE_DOWN) });
	Scroll.RepeatTime = 0.25f;
	Input.SetActions({ Action("Jump", { Key(SDL_SCANCODE_SPACE) }), Open, Scroll });

	SendKey(Input, SDL_SCANCODE_SPACE, true);
	Input.Update(Frame);
	CHECK(Input.Pressed("Jump"));
	CHECK(Input.Triggered("Jump"));
	Input.Update(Frame);
	CHECK(Input.Down("Jump"));
	CHECK(!Input.Triggered("Jump"));
	SendKey(Input, SDL_SCANCODE_SPACE, false);
	Input.Update(Frame);
	CHECK(Input.Released("Jump"));
	CHECK(Near(Input.HeldFor("Jump"), Frame)); // kept for the frame it is released

	// Hold: once, after half a second
	SendKey(Input, SDL_SCANCODE_E, true);
	int Triggers = 0, TriggerFrame = -1;
	for (int i = 0; i < 60; i++)
	{
		Input.Update(Frame);
		if (Input.Triggered("Open"))
		{
			Triggers++;
			TriggerFrame = i;
		}
	}
	CHECK(Triggers == 1);
	CHECK(TriggerFrame >= 29 && TriggerFrame <= 31);
	SendKey(Input, SDL_SCANCODE_E, false);

	// Repeat: on press, then every quarter second
	SendKey(Input, SDL_SCANCODE_DOWN, true);
	Triggers = 0;
	for (int i = 0; i < 60; i++)
	{
		Input.Update(Frame);
		Triggers += Input.Triggered("Scroll") ? 1 : 0;
	}
	CHECK(Triggers == 4); // 0, 0.25, 0.5, 0.75 s
}

TEST_CASE(Input, ActionsCombine)
{
	HInput Input;
	Input.SetFocus(true);
	HInputAction Look = Action("Look", { { .Device = EInputDevice::MouseMotion, .Code = 0, .Component = 0, .Scale = 0.5f },
	                                     { .Device = EInputDevice::MouseMotion, .Code = 1, .Component = 1, .Scale = 0.5f } });
	HInputAction Lean = Action("Lean", { Key(SDL_SCANCODE_Q, 0, -0.1f) });
	Lean.DeadZone = 0.2f;
	Input.SetActions({
		Action("Move", { Key(SDL_SCANCODE_W, 1), Key(SDL_SCANCODE_S, 1, -1.0f), Key(SDL_SCANCODE_D, 0), Key(SDL_SCANCODE_A, 0, -1.0f) }),
		Look, Lean });

	SendKey(Input, SDL_SCANCODE_W, true);
	SendKey(Input, SDL_SCANCODE_D, true);
	Input.Update(Frame);
	CHECK(Near(Input.Vector("Move").X, 1.0f));
	CHECK(Near(Input.Vector("Move").Y, 1.0f));

	SendKey(Input, SDL_SCANCODE_S, true); // cancels W
	SendKey(Input, SDL_SCANCODE_D, false);
	Input.Update(Frame);
	CHECK(!Input.Down("Move"));
	CHECK(Input.Released("Move"));

	SendMouseMotion(Input, 10.0f, -4.0f);
	Input.Update(Frame);
	CHECK(Near(Input.Vector("Look").X, 5.0f));
	CHECK(Near(Input.Vector("Look").Y, 2.0f));

	// Sensitivity from the game's settings: (1, -1) inverts Y
	Input.SetActionScale("Look", Vector2(2.0f, -1.0f));
	SendMouseMotion(Input, 10.0f, -4.0f);
	Input.Update(Frame);
	CHECK(Near(Input.Vector("Look").X, 10.0f));
	CHECK(Near(Input.Vector("Look").Y, -2.0f));

		SendKey(Input, SDL_SCANCODE_Q, true); // 0.1, inside the dead zone
	Input.Update(Frame);
	CHECK(!Input.Down("Lean"));
	CHECK(Near(Input.Axis("Lean"), 0.0f));

	// Without focus actions rest, and release
	Input.SetFocus(false);
	Input.Update(Frame);
	CHECK(!Input.Down("Move"));
}

TEST_CASE(Input, Rebinding)
{
	HInput Input;
	Input.SetFocus(true);
	HInputBinding Escape = Key(SDL_SCANCODE_ESCAPE);
	Escape.bFixed = true;
	Input.SetActions({ Action("Jump", { Key(SDL_SCANCODE_SPACE) }), Action("Pause", { Escape }) });

	CHECK(Input.Rebind("Jump", 0, Key(SDL_SCANCODE_J)));
	CHECK(Input.Rebind("Jump", 1, Key(SDL_SCANCODE_K))); // one past the end adds
	CHECK(!Input.Rebind("Pause", 0, Key(SDL_SCANCODE_P)));
	CHECK(!Input.Unbind("Pause", 0));

	SendKey(Input, SDL_SCANCODE_K, true);
	Input.Update(Frame);
	CHECK(Input.Pressed("Jump"));

	const std::vector<HInputAction> Changed = Input.GetPlayerBindings();
	REQUIRE(Changed.size() == 1);
	CHECK(Changed[0].Name == "Jump");
	CHECK(Changed[0].Bindings.size() == 2);

	Input.ResetBindings();
	CHECK(Input.GetPlayerBindings().empty());
	Input.SetPlayerBindings(Changed);
	CHECK(Input.GetActions()[0].Bindings[0].Code == SDL_SCANCODE_J);

	// Press to bind sees what went down this frame, focus or not
	Input.SetFocus(false);
	SendKey(Input, SDL_SCANCODE_G, true);
	Input.Update(Frame);
	const std::optional<HInputBinding> Pressed = Input.GetPressedBinding();
	REQUIRE(Pressed.has_value());
	CHECK(Pressed->Device == EInputDevice::Key);
	CHECK(Pressed->Code == SDL_SCANCODE_G);

	// An unknown action is an error and reads as nothing
	const size_t Logged = Log::GetData().size();
	CHECK(!Input.Triggered("NoSuchAction"));
	CHECK(Log::GetData().size() > Logged);
}

TEST_CASE(Input, MapFiles)
{
	HInputMap Map;
	HInputAction Move = Action("Move", { Key(SDL_SCANCODE_W, 1), { .Device = EInputDevice::PadAxis, .Code = SDL_GAMEPAD_AXIS_LEFTX, .bFixed = true } });
	Move.Category = "Gameplay";
	Move.DeadZone = 0.2f;
	Move.HoldTime = 0.1f;
	Move.RepeatTime = 0.3f;
	Map.Actions = { Move, Action("Jump", { Key(SDL_SCANCODE_SPACE) }) };

	const std::string Path = (std::filesystem::temp_directory_path() / "ColumbusInputTest.cinput").string();
	REQUIRE(SaveInputMap(Path, Map));

	// Enums by name
	{
		std::ifstream File(Path);
		const nlohmann::json Json = nlohmann::json::parse(File);
		CHECK(Json["Actions"][0]["Bindings"][1]["Device"] == "PadAxis");
	}

	HInputMap Loaded;
	REQUIRE(LoadInputMap(Path, Loaded));
	REQUIRE(Loaded.Actions.size() == 2);
	CHECK(Loaded.Actions[0] == Map.Actions[0]);
	CHECK(Loaded.Actions[1] == Map.Actions[1]);
	std::filesystem::remove(Path);

	CHECK(GetBindingLabel(Key(SDL_SCANCODE_SPACE)) == "Space");
	CHECK(GetBindingLabel({ .Device = EInputDevice::PadButton, .Code = SDL_GAMEPAD_BUTTON_SOUTH }) == "South");
}

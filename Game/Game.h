#pragma once

// The game-facing side of the engine: a project's game is a Game subclass, run by a host.
//
// A host owns the window (or the editor viewport), the device, the frame loop, input routing and
// rendering. The game owns what is global to a play session: players, menus, HUD, settings, level
// flow. Everything inside a level stays in Things.
//
// Hosts:
//   RunGame         - the standalone game: a window and a loop, below.
//   the editor      - Play In Editor runs the same Game in the editor's world and viewport.
//   your own loop   - an application can use the engine as a library: construct the Game itself and
//                     call UpdateGameFrame / ApplyGameView, or not use Game at all. Automated
//                     playthroughs are such a host: fixed delta time, keys fed to Input as SDL events.
//
// One play session is one Game object: constructed when play starts, Start() called once, destroyed
// when play stops. The world outlives it, so the destructor must undo what the game added to the
// world (UI images, rigidbodies, globals). Hosts wait for the GPU to be idle before destroying it.
//
// Input is polled: the host updates Input (Input/Input.h) before Tick, and the game reads its actions
// there, Input.Triggered("Jump"). Without the input (console, paused, editor) everything reads as
// nothing.
//
// A frame, in every host (see UpdateGameFrame):
//   Input.Update
//   Tick -> World.Update -> PostPhysics -> World.UpdateTransforms / PostUpdate
//   GetView -> camera and audio listener
//   DrawUI, then the world is rendered with the UI over it
//
// ImGui: DrawUI is the game's picture (menus, HUD) and is drawn into the game's image. ImGui windows
// made anywhere else (Tick, a Thing's OnTick) are debug windows: in the standalone game they share
// the same screen; in the editor they become editor windows.

#include <Input/Input.h>
#include <Math/Vector2.h>
#include <Math/Vector3.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace Columbus
{
	struct EngineWorld;
	struct HLevel;
	class HWorldTiles;

	// Where the player should be, given as a view: the eye position and the camera rotation (degrees).
	struct HGameSpawn
	{
		Vector3 Position;
		Vector3 Rotation;
	};

	struct HGameStart
	{
		std::string Level;               // relative to the Data folder, or absolute. Empty: the game's own start (splash, menu, ...)
		bool bLevelLoaded = false;       // the world already holds the level to play (Play In Editor)
		HLevel* LoadedLevel = nullptr;   // then: that level, the host's, and the file it is a copy of what is played in
		std::string LoadedLevelPath;
		std::optional<HGameSpawn> Spawn; // instead of the game's own spawn point
		bool bInEditor = false;
	};

	// What the game sees of its host.
	class IGameHost
	{
	public:
		virtual ~IGameHost() = default;

		// Standalone: quits. In the editor: stops playing.
		virtual void RequestQuit() = 0;

		// A request: the host decides, such as the editor while its mouse is released to the editor.
		virtual void SetMouseCaptured(bool bCaptured) = 0;
		virtual bool IsMouseCaptured() const = 0;

		// The size of what the game is shown in: the window, or the editor viewport.
		virtual iVector2 GetViewSize() const = 0;

		// Whether input is the game's now: the standalone window has the keyboard focus and the console
		// is closed; in the editor, the viewport is playing and has not been left. Input's actions read
		// nothing otherwise.
		virtual bool HasInputFocus() const = 0;
	};

	struct HGameView
	{
		Vector3 Position;
		Vector3 Rotation; // degrees, as Camera::Rot
		float FovY = 60.0f;
		float Near = 0.05f;
		float Far  = 1000.0f;
	};

	class Game
	{
	public:
		Game(EngineWorld& World, IGameHost& Host) : World(World), Host(Host), Input(GetInput()) {}
		virtual ~Game() = default;

		Game(const Game&) = delete;
		Game& operator=(const Game&) = delete;

		virtual void Start(const HGameStart& Options) {}

		// Before the world updates: input, game logic, everything physics should see this frame.
		virtual void Tick(float DeltaTime) {}

		// After the world has updated and physics has stepped.
		virtual void PostPhysics(float DeltaTime) {}

		virtual HGameView GetView() = 0;

		// The game's own UI with ImGui, over the view. ImGui's display size is the view size.
		virtual void DrawUI() {}

		// The tiles the game streams (Scene/WorldTiles.h), if its world is made of them, for the debug map
		virtual HWorldTiles* GetWorldTiles() { return nullptr; }

	public:
		EngineWorld& World;
		IGameHost& Host;
		HInput& Input; // the player's actions and devices
	};

	using GameFactory = std::function<std::unique_ptr<Game>(EngineWorld& World, IGameHost& Host)>;

	// One frame of game logic, in the order every host uses: Tick, World.Update, PostPhysics, transforms.
	// A host that pauses the game skips it.
	void UpdateGameFrame(Game& TheGame, float DeltaTime);

	// Puts the game's view into the world's main view (the previous camera kept for motion vectors)
	// and moves the audio listener to it.
	void ApplyGameView(EngineWorld& World, const HGameView& View, const iVector2& ViewSize);

	// Reads -level=<path> and -spawn=x,y,z[,pitch,yaw] from the command line; without -level, the
	// project's StartLevel.
	HGameStart GetGameStartFromCommandLine();

	struct HGameConfig
	{
		GameFactory CreateGame;
		std::function<void(EngineWorld&)> OnStartup; // after the project is loaded, before the game is created
		std::string DefaultProject; // the project folder when there is no -project
	};

	// The standalone game: opens a window and runs the game until it quits or the window closes.
	int RunGame(int argc, char** argv, const HGameConfig& Config);
}

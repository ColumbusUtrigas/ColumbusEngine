#include "Game/Game.h"

#include "Core/Core.h"
#include "Core/Assert.h"
#include "Core/CommandLine.h"
#include "Core/CVar.h"
#include "Core/Timer.h"
#include "Graphics/Camera.h"
#include "Graphics/DebugUI.h"
#include "Graphics/RenderPasses/RenderPasses.h"
#include "Graphics/Window.h"
#include "Graphics/World.h"
#include "Scene/Project.h"

#include <SDL.h>

#include "Lib/imgui/imgui.h"

#include <cstdio>

namespace Columbus
{
	void UpdateGameFrame(Game& TheGame, float DeltaTime)
	{
		TheGame.Tick(DeltaTime);
		TheGame.World.Update(DeltaTime);
		TheGame.PostPhysics(DeltaTime);
		TheGame.World.UpdateTransforms();
		TheGame.World.PostUpdate();
	}

	void ApplyGameView(EngineWorld& World, const HGameView& View, const iVector2& ViewSize)
	{
		Camera Cam;
		Cam.Pos = View.Position;
		Cam.Rot = View.Rotation;
		Cam.Perspective(View.FovY, ViewSize.X / (float)Math::Max(ViewSize.Y, 1), View.Near, View.Far);
		Cam.Update();

		World.MainView.CameraPrev = World.MainView.CameraCur;
		World.MainView.CameraCur = Cam;

		AudioListener Listener;
		Listener.Position = Cam.Pos;
		Listener.Forward = Cam.Direction();
		Listener.Right = Cam.Right();
		Listener.Up = Cam.Up();
		World.Audio.MasterMixer.SetListener(Listener);
	}

	HGameStart GetGameStartFromCommandLine()
	{
		HGameStart Start;
		Start.Level = GCommandLine.GetArgValue("-level", "");
		if (Start.Level.empty() && GCurrentProject != nullptr)
			Start.Level = GCurrentProject->StartLevel;

		const std::string SpawnText = GCommandLine.GetArgValue("-spawn", "");
		if (!SpawnText.empty())
		{
			float V[5] = { 0, 0, 0, 0, 0 };
			const int Read = sscanf(SpawnText.c_str(), "%f,%f,%f,%f,%f", &V[0], &V[1], &V[2], &V[3], &V[4]);
			if (Read == 3 || Read == 5)
			{
				Start.Spawn = HGameSpawn{ Vector3(V[0], V[1], V[2]), Vector3(V[3], V[4], 0) };
			}
			else
			{
				Log::Error("-spawn=%s: expected x,y,z or x,y,z,pitch,yaw", SpawnText.c_str());
			}
		}

		return Start;
	}

	namespace
	{
		class HStandaloneGameHost : public IGameHost
		{
		public:
			explicit HStandaloneGameHost(WindowVulkan& Window) : Window(Window) {}

			void RequestQuit() override { bRunning = false; }

			// While the console is open, the game's capture waits for it to close
			void SetMouseCaptured(bool bCaptured) override
			{
				bMouseCaptured = bCaptured;
				if (!bConsoleOpen)
					SDL_SetRelativeMouseMode((SDL_bool)bCaptured);
			}

			bool IsMouseCaptured() const override { return bMouseCaptured; }
			iVector2 GetViewSize() const override { return Window.GetSize(); }
			bool HasInputFocus() const override { return !bConsoleOpen && SDL_GetKeyboardFocus() == Window.Window; }

			// The console takes the keyboard and frees the mouse; closing gives them back
			void SetConsoleOpen(bool bOpen)
			{
				bConsoleOpen = bOpen;
				SDL_SetRelativeMouseMode((SDL_bool)(bMouseCaptured && !bOpen));
			}

		public:
			WindowVulkan& Window;
			bool bRunning = true;
			bool bMouseCaptured = false;
			bool bConsoleOpen = false;
		};

		// Input the game does not get while the console is open
		bool IsConsoleInputEvent(const SDL_Event& Event)
		{
			switch (Event.type)
			{
			case SDL_KEYDOWN: case SDL_KEYUP: case SDL_TEXTINPUT: case SDL_TEXTEDITING:
			case SDL_MOUSEMOTION: case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: case SDL_MOUSEWHEEL:
				return true;
			default:
				return false;
			}
		}

		// Engine debug windows of the standalone game.
		void DrawStandaloneDebugWindows(EngineWorld& World, float DeltaTime)
		{
			if (ImGui::Begin("Audio"))
			{
				float Speed = World.Audio.MasterMixer.GetSpeed();
				ImGui::SliderFloat("Speed", &Speed, 0.1f, 1.0f);
				World.Audio.MasterMixer.SetSpeed(Speed);

				ImGui::SliderFloat("Low Pass Freq", &World.Audio.MasterMixer.LowPass.Frequency, 0.1f, 1.0f);
			}
			ImGui::End();

			if (ImGui::Begin("FPS"))
			{
				ImGui::Text("%i fps", (int)(1.0f / Math::Max(DeltaTime, 0.0001f)));
				ImGui::Text("%f ms", DeltaTime * 1000);
			}
			ImGui::End();

			ShowLoadedAssets();
		}
	}

	int RunGame(int argc, char** argv, const HGameConfig& Config)
	{
		COLUMBUS_ASSERT_MESSAGE(Config.CreateGame != nullptr, "RunGame needs HGameConfig::CreateGame");

		InitializeEngine(argc, argv);

		Columbus::InstanceVulkan Instance;
		auto Device = Instance.CreateDevice();

		{
			EngineWorld World(Device);
			World.WorldType = EWorldType::Game;

			GCurrentProject = EngineProject::LoadProjectAuto(Config.DefaultProject);
			GCurrentProject->World = &World;
			AssetSystem::Get().DataPath = GCurrentProject->DataPath;

			if (Config.OnStartup)
				Config.OnStartup(World);

			auto Graph = RenderGraph(Device, World.SceneGPU);
			WindowVulkan Window(Instance, Device);
			DeferredRenderContext DeferredContext(Device);
			DebugUI::Context* UiContext = DebugUI::Create(&Window);

			HStandaloneGameHost Host(Window);
			ConsoleCommand QuitCommand("quit", "Closes the game", [&Host](std::span<const std::string>) { Host.RequestQuit(); });

			std::unique_ptr<Game> TheGame = Config.CreateGame(World, Host);
			TheGame->Start(GetGameStartFromCommandLine());

			World.Audio.Play();

			Timer FrameTimer;
			FrameTimer.Reset();

			while (Host.bRunning)
			{
				GFrameNumber++;
				Device->BeginFrame();
				World.BeginFrame();
				DebugUI::BeginFrame(UiContext);

				const float DeltaTime = (float)FrameTimer.Elapsed();
				FrameTimer.Reset();

				SDL_Event Event;
				while (SDL_PollEvent(&Event))
				{
					DebugUI::ProcessInputSDL(UiContext, &Event);

					if (Event.type == SDL_QUIT)
					{
						Host.bRunning = false;
					}

					if (Event.type == SDL_WINDOWEVENT &&
						(Event.window.event == SDL_WINDOWEVENT_RESIZED || Event.window.event == SDL_WINDOWEVENT_MAXIMIZED))
					{
						Device->QueueWaitIdle();
						Window.Swapchain->IsOutdated = true;
						Window.OnResize(iVector2{ Event.window.data1, Event.window.data2 });
						Log::Message("Window resized: %i %i", Event.window.data1, Event.window.data2);
					}

					// The console, on the key under Escape whatever the layout
					if (Event.type == SDL_KEYDOWN && Event.key.keysym.scancode == SDL_SCANCODE_GRAVE && Event.key.repeat == 0)
					{
						Host.SetConsoleOpen(!Host.bConsoleOpen);
						continue;
					}
					if (Host.bConsoleOpen && IsConsoleInputEvent(Event))
						continue;

					TheGame->ProcessEvent(Event);
				}

				UpdateGameFrame(*TheGame, DeltaTime);
				ApplyGameView(World, TheGame->GetView(), Window.GetSize());

				DrawStandaloneDebugWindows(World, DeltaTime);
				TheGame->DrawUI();
				if (DebugUI::DropDownConsole(Host.bConsoleOpen, DeltaTime) == DebugUI::EConsoleInput::Cancelled)
					Host.SetConsoleOpen(false);

				// Rendering
				{
					World.MainView.OutputSize = Window.GetSize();
					Graph.Clear();

					PrepareDeferredView(World.MainView);
					UploadGPUSceneRG(Graph, World.MainView, &DeferredContext);
					RenderGraphTextureRef FinalTexture = RenderDeferred(Graph, World.MainView, DeferredContext);

					WindowSwapchainAcquireData AcquireData = Window.AcquireNextSwapchainImage();

					RenderGraphExecuteParameters Parameters;
					Parameters.DefaultViewportSize = Window.GetSize();
					Parameters.WaitSemaphore = AcquireData.ImageAcquiredSemaphore;
					RenderGraphExecuteResults Results = Graph.Execute(Parameters);

					// Rendering has now populated this frame's profiling counters.
					ShowDebugStats();

					DebugUI::RenderResult UiResult =
						DebugUI::RenderOverlay(UiContext, Results.FinishSemaphore, Graph.GetTextureAfterExecutionShared(FinalTexture));

					Window.Present(UiResult.FinishSemaphore, UiResult.ResultTexture);
				}

				DebugUI::EndFrame(UiContext);
				World.EndFrame();
				Device->EndFrame();
			}

			Device->QueueWaitIdle();
			TheGame.reset();

			DebugUI::Destroy(UiContext);
		}

		return 0;
	}
}

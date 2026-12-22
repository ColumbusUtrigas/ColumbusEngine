#include "Game/Game.h"
#include "Profiling/Profiling.h"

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
#include "Scene/WorldTiles.h"

#include <SDL3/SDL.h>

#include "Lib/imgui/imgui.h"

#include <cstdio>

namespace Columbus
{
	void UpdateGameFrame(Game& TheGame, float DeltaTime)
	{
		{
			PROFILE_SCOPE("Game tick", World);
			TheGame.Tick(DeltaTime);
		}
		TheGame.World.Update(DeltaTime);
		{
			PROFILE_SCOPE("Game post physics", World);
			TheGame.PostPhysics(DeltaTime);
		}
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
					SDL_SetWindowRelativeMouseMode(Window.Window, bCaptured);
			}

			bool IsMouseCaptured() const override { return bMouseCaptured; }
			iVector2 GetViewSize() const override { return Window.GetSize(); }
			bool HasInputFocus() const override { return !bConsoleOpen && SDL_GetKeyboardFocus() == Window.Window; }

			// The console takes the keyboard and frees the mouse; closing gives them back
			void SetConsoleOpen(bool bOpen)
			{
				bConsoleOpen = bOpen;
				SDL_SetWindowRelativeMouseMode(Window.Window, bMouseCaptured && !bOpen);
			}

		public:
			WindowVulkan& Window;
			bool bRunning = true;
			bool bMouseCaptured = false;
			bool bConsoleOpen = false;
		};

		// Engine debug windows of the standalone game.
		void DrawStandaloneDebugWindows(EngineWorld& World, Game& TheGame, float DeltaTime)
		{
			if (ImGui::Begin("Audio"))
			{
				ImGui::Text("%u sounds playing", World.Audio.GetPlayingCount());

				// Occlusion of each spatial sound: Direct (what comes straight), Reverb (what it sends)
				const auto& Occluded = World.AudioOcclusionPass.GetDebugSounds();
				if (!Occluded.empty() && ImGui::TreeNode("Occlusion", "Occlusion (%u)", (u32)Occluded.size()))
				{
					for (size_t i = 0; i < Occluded.size(); i++)
					{
						ImGui::PushID((int)i);
						const auto& Sound = Occluded[i];
						const float Distance = (Sound.Position - World.Audio.GetListener().Position).Length();
						ImGui::Text("%5.1f m   direct %.2f   reverb %.2f", Distance, Sound.Direct, Sound.Reverb);
						ImGui::PopID();
					}
					ImGui::TreePop();
				}

				for (int Bus = 0; Bus < (int)EAudioBus::Count; Bus++)
				{
					ImGui::PushID(Bus);

					const EAudioBus AudioBus = (EAudioBus)Bus;
					float Volume  = World.Audio.GetBusVolume(AudioBus);
					float LowPass = World.Audio.GetBusLowPass(AudioBus);
					bool  bPaused = World.Audio.IsBusPaused(AudioBus);

					ImGui::SeparatorText(GetAudioBusName(AudioBus));
					if (ImGui::SliderFloat("Volume", &Volume, 0.0f, 1.0f))
						World.Audio.SetBusVolume(AudioBus, Volume);
					if (ImGui::SliderFloat("Low-pass Hz", &LowPass, 0.0f, 20000.0f, "%.0f", ImGuiSliderFlags_Logarithmic))
						World.Audio.SetBusLowPass(AudioBus, LowPass);
					if (ImGui::Checkbox("Paused", &bPaused))
						World.Audio.SetBusPaused(AudioBus, bPaused);

					ImGui::PopID();
				}
			}
			ImGui::End();

			if (ImGui::Begin("FPS"))
			{
				ImGui::Text("%i fps", (int)(1.0f / Math::Max(DeltaTime, 0.0001f)));
				ImGui::Text("%f ms", DeltaTime * 1000);
			}
			ImGui::End();

			if (HWorldTiles* Tiles = TheGame.GetWorldTiles())
			{
				ImGui::SetNextWindowSize(ImVec2(460, 560), ImGuiCond_FirstUseEver);
				if (ImGui::Begin("World Tiles"))
					Tiles->DrawDebugMap();
				ImGui::End();
			}

			ShowLoadedAssets();
			GetInput().DrawDebugWindow();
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

			HInput& Input = GetInput();
			Input.Init();

			HStandaloneGameHost Host(Window);
			ConsoleCommand QuitCommand("quit", "Closes the game", [&Host](std::span<const std::string>) { Host.RequestQuit(); });

			std::unique_ptr<Game> TheGame = Config.CreateGame(World, Host);
			{
				PROFILE_SCOPE("Start game", Loading);
				TheGame->Start(GetGameStartFromCommandLine());
			}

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
					PROFILE_SCOPE("Input event", World);
					DebugUI::ProcessInputSDL(UiContext, &Event);
					Input.ProcessEvent(Event);

					if (Event.type == SDL_EVENT_QUIT)
					{
						Host.bRunning = false;
					}

					if (Event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED)
					{
						Device->QueueWaitIdle();
						Window.Swapchain->IsOutdated = true;
						Window.OnResize(iVector2{ Event.window.data1, Event.window.data2 });
						Log::Message("Window resized: %i %i", Event.window.data1, Event.window.data2);
					}

					// The console, on the key under Escape whatever the layout
					if (Event.type == SDL_EVENT_KEY_DOWN && Event.key.scancode == SDL_SCANCODE_GRAVE && Event.key.repeat == 0)
					{
						Host.SetConsoleOpen(!Host.bConsoleOpen);
						continue;
					}
				}

				Input.SetFocus(Host.HasInputFocus());
				Input.Update(DeltaTime);
				UpdateGameFrame(*TheGame, DeltaTime);
				ApplyGameView(World, TheGame->GetView(), Window.GetSize());

				{
					PROFILE_SCOPE("Game UI", UI);
					DrawStandaloneDebugWindows(World, *TheGame, DeltaTime);
					TheGame->DrawUI();
				}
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
			Input.Shutdown();

			DebugUI::Destroy(UiContext);
		}

		return 0;
	}
}

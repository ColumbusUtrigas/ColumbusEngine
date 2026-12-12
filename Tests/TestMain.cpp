#include "TestFramework.h"
#include "Graphics/Vulkan/InstanceVulkan.h"
#include "Graphics/World.h"
#include "Scene/Project.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>

#define SDL_MAIN_HANDLED
#include <SDL.h>

namespace Columbus::Testing
{

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Run state

	static std::filesystem::path              GExecutableDirectory;
	static std::filesystem::path              GTempDirectory;
	static UPtr<InstanceVulkan>               GInstance;
	static SPtr<DeviceVulkan>                 GDevice;
	static std::vector<std::function<void()>> GShutdownCallbacks;
	static int                                GCaseFailures = 0;

	std::vector<HTestCase>& GetTestCases()
	{
		static std::vector<HTestCase> Cases;
		return Cases;
	}

	void ReportFailure(const char* File, int Line, const char* Expression, const std::string& Message)
	{
		GCaseFailures++;
		std::fprintf(stderr, "%s(%d): FAILED %s%s%s\n", File, Line, Expression, Message.empty() ? "" : ": ", Message.c_str());
		std::fflush(stderr);
	}

	const std::filesystem::path& GetExecutableDirectory()
	{
		return GExecutableDirectory;
	}

	const std::filesystem::path& GetTempDirectory()
	{
		if (GTempDirectory.empty())
		{
			std::random_device Random;
			GTempDirectory = std::filesystem::temp_directory_path() / ("ColumbusEngineTests-" + std::to_string(Random()));
			std::filesystem::create_directories(GTempDirectory);
		}
		return GTempDirectory;
	}

	InstanceVulkan& GetInstance()
	{
		if (GInstance == nullptr)
			GInstance = std::make_unique<InstanceVulkan>();
		return *GInstance;
	}

	SPtr<DeviceVulkan> GetDevice()
	{
		if (GDevice == nullptr)
			GDevice = GetInstance().CreateDevice();
		return GDevice;
	}

	void AddShutdownCallback(std::function<void()> Callback)
	{
		GShutdownCallbacks.push_back(std::move(Callback));
	}

	static void Shutdown(bool bKeepTemp)
	{
		if (GDevice != nullptr)
			GDevice->QueueWaitIdle();

		for (auto It = GShutdownCallbacks.rbegin(); It != GShutdownCallbacks.rend(); ++It)
			(*It)();
		GShutdownCallbacks.clear();

		GDevice.reset();
		GInstance.reset();

		if (!GTempDirectory.empty())
		{
			if (bKeepTemp)
			{
				std::printf("Temporary files kept in %s\n", GTempDirectory.string().c_str());
			}
			else
			{
				std::error_code Error;
				std::filesystem::remove_all(GTempDirectory, Error);
			}
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Shared world

	EngineWorld& GetTestWorld()
	{
		static EngineProject Project;
		static EngineWorld*  World = nullptr;

		if (World == nullptr)
		{
			const std::filesystem::path ProjectDir = GetTempDirectory() / "WorldProject";
			std::filesystem::create_directories(ProjectDir / "Data");

			Project.Version     = EngineProject::DataVersion;
			Project.ProjectName = "EngineTests";
			Project.BasePath    = ProjectDir.string();
			Project.DataPath    = (ProjectDir / "Data").string();

			World = new EngineWorld(GetDevice(), false);
			World->WorldType = EWorldType::Editor;
			Project.World = World;
			GCurrentProject = &Project;
			AssetSystem::Get().DataPath = Project.DataPath;

			AddShutdownCallback([]
			{
				CloseCurrentLevelDocument();
				World->ClearWorld();
				delete World;
				World = nullptr;
				GCurrentProject = nullptr;
			});
		}

		return *World;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Runner

	static std::string GetCaseName(const HTestCase& Case)
	{
		return std::string(Case.Suite) + "." + Case.Name;
	}

	static int Run(int argc, char** argv)
	{
		std::vector<std::string> Suites;
		std::vector<std::string> Filters;
		bool bList     = false;
		bool bKeepTemp = false;

		for (int i = 1; i < argc; i++)
		{
			if (std::strcmp(argv[i], "--suite") == 0 && i + 1 < argc)       Suites.push_back(argv[++i]);
			else if (std::strcmp(argv[i], "--filter") == 0 && i + 1 < argc) Filters.push_back(argv[++i]);
			else if (std::strcmp(argv[i], "--list") == 0)                     bList = true;
			else if (std::strcmp(argv[i], "--keep-temp") == 0)                bKeepTemp = true;
			else
			{
				std::fprintf(stderr, "Unknown argument: %s\nUsage: EngineTests [--suite NAME]... [--filter TEXT]... [--list] [--keep-temp]\n", argv[i]);
				return 2;
			}
		}

		const std::vector<HTestCase>& Cases = GetTestCases();
		for (const std::string& Suite : Suites)
		{
			const bool bKnown = std::any_of(Cases.begin(), Cases.end(), [&Suite](const HTestCase& Case) { return Suite == Case.Suite; });
			if (!bKnown)
			{
				std::fprintf(stderr, "Unknown suite: %s\n", Suite.c_str());
				return 2;
			}
		}

		std::vector<const HTestCase*> Selected;
		for (const HTestCase& Case : Cases)
		{
			const std::string Name = GetCaseName(Case);
			const bool bSuiteSelected  = std::find(Suites.begin(), Suites.end(), Case.Suite) != Suites.end();
			const bool bFilterSelected = std::any_of(Filters.begin(), Filters.end(), [&Name](const std::string& Filter) { return Name.find(Filter) != std::string::npos; });
			const bool bAll            = Suites.empty() && Filters.empty();

			if (bSuiteSelected || bFilterSelected || (bAll && !Case.bExplicit))
				Selected.push_back(&Case);
		}

		if (bList)
		{
			for (const HTestCase* Case : Selected)
				std::printf("%s%s\n", GetCaseName(*Case).c_str(), Case->bExplicit ? " (explicit)" : "");
			return 0;
		}

		if (Selected.empty())
		{
			std::fprintf(stderr, "No test cases selected.\n");
			return 2;
		}

		std::vector<std::string> Failed;
		for (const HTestCase* Case : Selected)
		{
			const std::string Name = GetCaseName(*Case);
			std::printf("[ RUN      ] %s\n", Name.c_str());
			std::fflush(stdout);

			GCaseFailures = 0;
			const auto Start = std::chrono::steady_clock::now();
			Case->Fn();
			const auto Milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - Start).count();

			std::printf("%s %s (%lld ms)\n", GCaseFailures == 0 ? "[       OK ]" : "[  FAILED  ]", Name.c_str(), (long long)Milliseconds);
			std::fflush(stdout);
			if (GCaseFailures != 0)
				Failed.push_back(Name);
		}

		Shutdown(bKeepTemp);

		std::printf("\n%d of %d test cases passed.\n", (int)(Selected.size() - Failed.size()), (int)Selected.size());
		for (const std::string& Name : Failed)
			std::printf("  FAILED %s\n", Name.c_str());

		return Failed.empty() ? 0 : 1;
	}

}

int main(int argc, char** argv)
{
	using namespace Columbus;

	// Shaders are loaded relative to the working directory.
	Testing::GExecutableDirectory = std::filesystem::absolute(argv[0]).parent_path();
	std::filesystem::current_path(Testing::GExecutableDirectory);

	SDL_SetMainReady();
	InitializeEngine(argc, argv);
	return Testing::Run(argc, argv);
}

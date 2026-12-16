#pragma once

#include <string>
#include <vector>

namespace Columbus
{
	struct EngineWorld;
	struct HLevel;

	struct EngineProjectLevelEntry
	{
		std::string LevelName;

		// paths are relative to project base path
		std::string SourcePath;
		std::string ImportedPath;
	};

	struct EngineProject
	{
	public:
		static constexpr int DataVersion = 0;

		int Version;
		std::string ProjectName;
		std::string BasePath;
		std::string DataPath;

		int StartLevelIndex = -1;
		// Relative to Data: what the game plays without -level, and what the editor opens without -level.
		std::string StartLevel;
		std::vector<EngineProjectLevelEntry> Levels;
		// Relative to Data: the game's input maps, merged in order. Empty: Input/Default.cinput when it exists.
		std::vector<std::string> InputMaps;

	public:
		EngineWorld* World = nullptr;

	public:
		static EngineProject* CreateProject(std::string Name, std::string Path);
		// From -project, else DefaultPath (a game build passes its own folder), else the working directory.
		static EngineProject* LoadProjectAuto(const std::string& DefaultPath = std::string());
		static EngineProject* LoadProject(std::string Path);
		static void           SaveProject(const EngineProject* Project);
	};

	extern EngineProject* GCurrentProject;
	extern std::string    GCurrentLevelPath;
	extern HLevel*        GCurrentLevelDocument;

	void CloseCurrentLevelDocument();
	void SetCurrentLevelDocument(HLevel* Level, std::string Path);
	HLevel* EnsureCurrentLevelDocument();

}

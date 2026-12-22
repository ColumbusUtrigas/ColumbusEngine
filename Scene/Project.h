#pragma once

#include "Physics/CollisionLayers.h"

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

		// Collision (CollisionLayers.h): names of the project's layers, from ECollisionLayer::FirstGameBit
		// on, and its profiles (replacing the engine's of the same name). In Project.json profiles name
		// their layers: { "Name": "HeavyCrate", "Layers": ["Dynamic", "Sound"], "CollidesWith": ["All"] }
		std::vector<std::string>       CollisionLayers;
		std::vector<HCollisionProfile> CollisionProfiles;

		// Decal layers (HDecalLayers): names of the 8 layers decals project onto and mesh instances
		// receive. Unnamed: layer 0 is World. Project.json "DecalLayers": ["World", "Vehicle"].
		std::vector<std::string> DecalLayers;

		// Audio occlusion's cost (AudioOcclusion): how often a playing sound is cast again, and how many
		// sounds at most a frame besides those that start. Project.json "AudioOcclusion".
		struct HAudioOcclusionSettings
		{
			float UpdateInterval    = 0.1f; // s
			u32   MaxSoundsPerFrame = 32;
		} AudioOcclusion;

		// Rendering: GeometryPoolMB is the fixed size of the mesh geometry pool (GPUResources),
		// made when the first mesh loads; a change applies after a restart
		struct HRenderingSettings
		{
			u32 GeometryPoolMB = 1024;
		} Rendering;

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

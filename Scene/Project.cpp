#include "Project.h"
#include <Profiling/Profiling.h>
#include "Core/Core.h"
#include "Graphics/World.h"

#include <iomanip>
#include <fstream>
#include <filesystem>
#include <utility>
#include "Lib/json/single_include/nlohmann/json.hpp"

namespace Columbus
{

	EngineProject* GCurrentProject = nullptr;
	std::string    GCurrentLevelPath = "";
	HLevel*        GCurrentLevelDocument = nullptr;

	void CloseCurrentLevelDocument()
	{
		delete GCurrentLevelDocument;
		GCurrentLevelDocument = nullptr;
		GCurrentLevelPath.clear();
	}

	void SetCurrentLevelDocument(HLevel* Level, std::string Path)
	{
		CloseCurrentLevelDocument();
		GCurrentLevelDocument = Level;
		GCurrentLevelPath = std::move(Path);
	}

	HLevel* EnsureCurrentLevelDocument()
	{
		if (!GCurrentLevelDocument)
			GCurrentLevelDocument = new HLevel();

		return GCurrentLevelDocument;
	}

	EngineProject* EngineProject::CreateProject(std::string Name, std::string Path)
	{
		EngineProject* Project = new EngineProject
		{
			.ProjectName = Name,
			.BasePath = Path,
		};

		SaveProject(Project);

		return Project;
	}

	EngineProject* EngineProject::LoadProjectAuto(const std::string& DefaultPath)
	{
		std::string ProjectPath = GCommandLine.GetArgValue("-project", "");
		if (ProjectPath.empty())
			ProjectPath = DefaultPath;
		if (ProjectPath.empty())
		{
			Log::Message("Project path is not specified. Falling back to default. Use -project <path> to specify the project path.");
		}

		return LoadProject(ProjectPath);
	}

	EngineProject* EngineProject::LoadProject(std::string Path)
	{
		PROFILE_SCOPE("Load project", Loading);
		EngineProject* Project = new EngineProject();

		if (Path.empty())
		{
			// fall back to default project setup
			Project->BasePath = ".";
			Project->DataPath = "./Data";
			Project->Version = EngineProject::DataVersion;
			Project->ProjectName = "Project";
			Project->StartLevelIndex = 0;
		}
		else
		{
			nlohmann::json json;
			Path += "/Project.json";
			std::ifstream ifs(Path);
			if (!ifs.is_open())
			{
				Log::Fatal("Couldn't load project from %s", Path.c_str());
			}

			ifs >> json;

			auto Base = std::filesystem::path(Path).parent_path();

			Project->BasePath = Base.string();
			Project->DataPath = (Base / "Data").string();

			Project->Version = json.value("Version", 0);
			Project->ProjectName = json.value("ProjectName", std::string("Project"));
			Project->StartLevelIndex = json.value("StartLevelIndex", -1);
			Project->StartLevel = json.value("StartLevel", std::string());
			if (json.contains("InputMaps") && json["InputMaps"].is_array())
			{
				for (const auto& Element : json["InputMaps"])
				{
					if (Element.is_string())
						Project->InputMaps.push_back(Element.get<std::string>());
				}
			}

			// Collision: layer names first, as profiles name their layers
			if (json.contains("CollisionLayers") && json["CollisionLayers"].is_array())
			{
				for (const auto& Element : json["CollisionLayers"])
					Project->CollisionLayers.push_back(Element.is_string() ? Element.get<std::string>() : std::string());
			}
			SetCollisionConfig(Project->CollisionLayers, {});

			if (json.contains("CollisionProfiles") && json["CollisionProfiles"].is_array())
			{
				const auto ReadLayers = [](const nlohmann::json& Element, const char* Key)
				{
					std::vector<std::string> Names;
					if (Element.contains(Key) && Element[Key].is_array())
						for (const auto& Name : Element[Key])
							if (Name.is_string())
								Names.push_back(Name.get<std::string>());
					return CollisionLayersFromNames(Names);
				};

				for (const auto& Element : json["CollisionProfiles"])
				{
					if (!Element.is_object() || !Element.contains("Name") || !Element["Name"].is_string())
						continue;
					HCollisionProfile& Profile = Project->CollisionProfiles.emplace_back();
					Profile.Name         = Element["Name"].get<std::string>();
					Profile.Layers       = ReadLayers(Element, "Layers");
					Profile.CollidesWith = ReadLayers(Element, "CollidesWith");
				}
			}
			SetCollisionConfig(Project->CollisionLayers, Project->CollisionProfiles);

			if (json.contains("DecalLayers") && json["DecalLayers"].is_array())
			{
				for (const auto& Element : json["DecalLayers"])
					Project->DecalLayers.push_back(Element.is_string() ? Element.get<std::string>() : std::string());
			}

			if (json.contains("AudioOcclusion") && json["AudioOcclusion"].is_object())
			{
				const auto& Occlusion = json["AudioOcclusion"];
				Project->AudioOcclusion.UpdateInterval    = Occlusion.value("UpdateInterval", Project->AudioOcclusion.UpdateInterval);
				Project->AudioOcclusion.MaxSoundsPerFrame = Occlusion.value("MaxSoundsPerFrame", Project->AudioOcclusion.MaxSoundsPerFrame);
			}

			if (json.contains("Rendering") && json["Rendering"].is_object())
			{
				const auto& Rendering = json["Rendering"];
				Project->Rendering.GeometryPoolMB = Rendering.value("GeometryPoolMB", Project->Rendering.GeometryPoolMB);
			}

			for (auto& Element : json["Levels"].array())
			{
				EngineProjectLevelEntry Level;
				Level.LevelName = Element["LevelName"];
				Level.ImportedPath = Element["ImportedPath"];
				Level.SourcePath = Element["SourcePath"];
			}

			if (Project->Version != EngineProject::DataVersion)
			{
				Log::Fatal("Project version doesn't match. Loaded %i, required %i", Project->Version, EngineProject::DataVersion);
			}
		}

		return Project;
	}

	void EngineProject::SaveProject(const EngineProject* Project)
	{
		nlohmann::json json;
		json["Version"] = Project->Version;
		json["ProjectName"] = Project->ProjectName;
		json["StartLevelIndex"] = Project->StartLevelIndex;
		if (!Project->StartLevel.empty())
			json["StartLevel"] = Project->StartLevel;
		if (!Project->InputMaps.empty())
			json["InputMaps"] = Project->InputMaps;
		if (!Project->CollisionLayers.empty())
			json["CollisionLayers"] = Project->CollisionLayers;
		if (!Project->DecalLayers.empty())
			json["DecalLayers"] = Project->DecalLayers;
		json["AudioOcclusion"] = {
			{ "UpdateInterval",    Project->AudioOcclusion.UpdateInterval },
			{ "MaxSoundsPerFrame", Project->AudioOcclusion.MaxSoundsPerFrame },
		};
		json["Rendering"] = {
			{ "GeometryPoolMB", Project->Rendering.GeometryPoolMB },
		};
		for (const HCollisionProfile& Profile : Project->CollisionProfiles)
		{
			nlohmann::json Element;
			Element["Name"]         = Profile.Name;
			Element["Layers"]       = CollisionLayersToNames(Profile.Layers);
			Element["CollidesWith"] = CollisionLayersToNames(Profile.CollidesWith);
			json["CollisionProfiles"].push_back(Element);
		}

		for (int i = 0; i < (int)Project->Levels.size(); i++)
		{
			json["Levels"][i]["LevelName"] = Project->Levels[i].LevelName;
			json["Levels"][i]["ImportedPath"] = Project->Levels[i].ImportedPath;
			json["Levels"][i]["SourcePath"] = Project->Levels[i].SourcePath;
		}

		std::ofstream ofs(Project->BasePath + "/Project.json");
		ofs << std::setw(4) << json;
	}

}

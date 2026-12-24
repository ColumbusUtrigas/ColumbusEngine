#include "Core/Core.h"
#include "Core/CVar.h"
#include "Core/Serialisation.h"
#include "Animation/AnimationAsset.h"
#include "Animation/AnimationRuntime.h"
#include "Animation/Skeleton.h"
#include "Graphics/World.h"
#include "Graphics/RenderPasses/RenderPasses.h"
#include "Graphics/Vulkan/BufferVulkan.h"
#include "Graphics/Vulkan/InstanceVulkan.h"
#include "Scene/Project.h"
#include "Scene/WorldTiles.h"
#include "Scene/LevelLightingAsset.h"
#include "Common/Float/Float.h"
#include "Lib/STB/stb_image_write.h"
#include "Lib/tinyexr/tinyexr.h"
#include "Profiling/Profiling.h"
#include "Editor/LevelEditor.h"
#include "Editor/EditorCLI.h"

#include <algorithm>
#include <chrono>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_map>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <io.h>
#else
#include <unistd.h>
#define _dup dup
#define _dup2 dup2
#define _close close
#define _fileno fileno
#endif

using namespace Columbus;
extern ConsoleVariable<int> CVar_LightmapBakeSamplesPerFrame;
DECLARE_CPU_PROFILING_COUNTER(CpuCounter_Scene_Total);

namespace
{
	using Json = nlohmann::ordered_json;
	using Path = std::filesystem::path;
	// Registered editor debug drawer categories, plus wireframe meshes.
	std::vector<std::string> OverlayNames()
	{
		std::vector<std::string> Names = GetEditorDebugDrawerCategories();
		Names.push_back("wireframe");
		return Names;
	}
	constexpr const char* PrimitiveNames[] = { "box", "sphere", "cone", "cylinder", "capsule", "line", "triangle", "arc", "mesh" };

	struct Capture
	{
		std::string Resource;
		Path File;
		bool IsBuffer = false;
	};

	std::optional<Capture> CaptureForFrame(const Capture& Request, int Frame, bool Last)
	{
		if (Frame < 0)
		{
			return std::nullopt;
		}

		std::string File = Request.File.string();
		size_t Position = File.find("{frame}");

		if (Position == std::string::npos)
		{
			return Last ? std::optional<Capture>(Request) : std::nullopt;
		}

		char Number[16];
		snprintf(Number, sizeof(Number), "%04d", Frame);

		while (Position != std::string::npos)
		{
			File.replace(Position, 7, Number);
			Position = File.find("{frame}", Position);
		}

		Capture Result = Request;
		Result.File = File;
		return Result;
	}

	struct Options
	{
		std::string Command, Renderer = "deferred";
		Path Project, Level, Runtime, DebugFile, GraphJson, GraphDot, ProfileJson;
		Path FrameEvents;
		std::vector<Capture> Captures;
		std::vector<std::string> Settings, CVars, Overlays;
		Vector3 Position = Vector3(5, 1, 0), Rotation = Vector3(0), Target;
		Vector3 CameraStep = Vector3(0);
		iVector2 Size = {1280, 720};
		float Fov = 60, Near = 0.05f, Far = 1000, Delta = 1.0f / 60;
		int Warmup = 8, Frames = 1, Steps = 0;
		u32 Seed = 123;
		u64 Selected = 0;
		bool HasTarget = false, HasRotation = false, InspectGraph = false, ListResources = false, Overwrite = false, Help = false;
		bool Profile = false, ProfileFrames = false;
		bool LightmapLayout = false;
		bool BakeLightmaps = false;
		bool BakeLighting = false;
		std::string BakeContent; // volumes,captures,lightmaps; empty: from the bake flags
		bool CaptureFoliage = false;
		bool BakeWater = false;
		bool ListThings = false;
		bool Advance = false; // the simulation goes on, a step a measured frame
	};

	using Diagnostics = CLI::ScopedDiagnostics;

	struct WorkingDirectory
	{
		Path Previous;
		~WorkingDirectory() { std::error_code Ignored; std::filesystem::current_path(Previous, Ignored); }
	};
	struct WaitOnExit
	{
		SPtr<DeviceVulkan> Device;
		EngineWorld& World;
		~WaitOnExit() { Device->QueueWaitIdle(); World.ClearWorld(); }
	};

	void Help()
	{
		std::puts(
			"Rendering CLI (JSON stdout, engine diagnostics stderr):\n"
			"  --cli render-schema                       Discover flags, settings, enums, CVars and primitives\n"
			"  --cli cvars [--cvar Name=Value ...]        Read/set process-local CVars, no GPU required\n"
			"  --cli render <level.clvl> [options]\n"
			"    --project DIR                          Project root; level paths use Data/\n"
			"    --runtime DIR                          Directory containing PrecompiledShaders/ (default executable directory)\n"
			"    --renderer deferred|path-traced         Rendering algorithm (both currently require ray tracing)\n"
			"    --output FILE.png|FILE.exr              Capture the actual texture returned by the renderer\n"
			"    --capture TextureName=FILE              Capture a graph texture by its real name; repeatable\n"
			"    --dump-buffer BufferName=FILE.bin       Read back a graph buffer; repeatable\n"
			"      Use #ID instead of a resource name when names are ambiguous. Append @Mip:Layer to select a texture subresource; default is @0:0.\n"
			"      {frame} in a filename captures every measured frame, numbered from 0000.\n"
			"    --size WIDTHxHEIGHT --position X,Y,Z --rotation X,Y,Z | --look-at X,Y,Z\n"
			"    --fov DEGREES --near DISTANCE --far DISTANCE\n"
			"    --frame-events FILE                     Apply scene edits before numbered measured frames\n"
			"    --camera-step X,Y,Z                    Translate camera per measured frame, after stationary warmup\n"
			"    --warmup N --frames N                  Render N warmup frames plus N frames; capture the last\n"
			"    --steps N --dt SECONDS                  Advance simulation before rendering (default no steps)\n"
			"    --advance                               Advance it by another --dt before each measured frame too\n"
			"    --lightmap-layout                       Pack lightmapped instances with the level's settings and report\n"
			"                                            the layout as lightmap_layout; --view LightmapDensity shows it\n"
			"    --bake-lightmaps                        Bake the level's lightmaps before rendering, save them into its .clight\n"
			"    --bake-lighting                         Bake irradiance volumes and reflection captures before rendering, save them into its .clight\n"
			"                                            and report lightmap_bake; --set Lightmaps.Field=Value overrides the\n"
			"                                            level's settings (SamplesPerTexel, Bounces, AtlasSize, TexelsPerMetre, ...)\n"
			"    --bake-content LIST                     Bake only these, comma separated: lightmaps, volumes, captures\n"
			"    --bake-water                            Bake the shore map of every water (WaterMap.h) before rendering, save it next\n"
			"                                            to the level and report water_bake; saves the level when a map's path changed\n"
			"    --capture-foliage                       Capture every foliage volume's ground before rendering (meshes marked\n"
			"                                            FoliageGround), save the height maps next to the level, and report\n"
			"                                            foliage_capture; saves the level when a volume's height map path changed\n"
			"    --list-things                           Report world-space mesh bounds, lights, volumes and captures as things\n"
			"    --seed N                               Seed scene/render randomness before loading\n"
			"    --view ENUM                            Shorthand for --set Deferred.VisualisationMode=ENUM\n"
			"    --set Field.Path=Value                  Deferred.* / Effects.* reflected leaf fields; repeatable\n"
			"    --cvar Name=Value                       Typed process-local CVar overrides; repeatable\n"
			"    --overlay NAME                         Editor debug drawer category or wireframe; render-schema lists them\n"
			"    --select GUID                          Highlight a thing and its descendants\n"
			"    --debug-file FILE.json                 Array of debug primitives (see render-schema); reapplied each frame\n"
			"    --list-resources                       List actual graph texture and buffer names in the report\n"
			"    --inspect-graph                        Include passes, dependencies, resource lifetimes and allocations\n"
			"    --graph-json FILE --graph-dot FILE      Export graph inspection after execution\n"
			"    --profile                              Export Stat CPU/GPU timings, memory and counts in JSON stdout\n"
			"    --profile-json FILE                    Also save performance and run metadata; implies --profile\n"
			"    --profile-frames                        Include individual measured frames; implies --profile\n"
			"      --warmup is excluded; --frames sets measured sample count. Profiling needs no image capture.\n"
			"    -waitforprofiler                       Wait for Tracy to connect before starting\n"
			"    --overwrite                            Explicitly allow replacing output files\n"
			"  Paths for output/debug/graph files are relative to the invoking working directory.\n"
			"  PNG clamps channels to [0,1]; EXR retains float values. Normals are raw packed data.\n"
			"  .bin textures retain GPU format bytes, with depth-only data for depth/stencil.\n"
			"  Frozen warmup never ticks things or steps physics. Path tracing --frames controls accumulation.\n"
			"  Exit codes: 0 success, 1 operational failure, 2 invalid request.");
	}

	template<class T> CLI::Result<T> Number(std::string_view Text)
	{
		T Result{};
		const auto Parsed = std::from_chars(Text.data(), Text.data() + Text.size(), Result);
		if (Text.empty() || Parsed.ec != std::errc() || Parsed.ptr != Text.data() + Text.size())
		{
			return CLI::Invalid("Invalid number: " + std::string(Text));
		}
		if constexpr (std::is_floating_point_v<T>)
			if (!std::isfinite(Result))
			{
				return CLI::Invalid("Expected a finite number.");
			}
		return Result;
	}
	CLI::Result<bool> Boolean(std::string_view Text)
	{
		if (Text == "true") return true;
		if (Text == "false") return false;
		return CLI::Invalid("Expected true or false: " + std::string(Text));
	}
	CLI::Result<Vector3> Vector(std::string_view Text)
	{
		const auto A = Text.find(','), B = A == Text.npos ? Text.npos : Text.find(',', A + 1);
		if (A == Text.npos || B == Text.npos || Text.find(',', B + 1) != Text.npos)
		{
			return CLI::Invalid("Expected X,Y,Z: " + std::string(Text));
		}
		CLI_TRY(X, Number<float>(Text.substr(0, A)));
		CLI_TRY(Y, Number<float>(Text.substr(A + 1, B - A - 1)));
		CLI_TRY(Z, Number<float>(Text.substr(B + 1)));
		return Vector3(X, Y, Z);
	}
	CLI::Result<std::pair<std::string, std::string>> Assignment(std::string_view Text)
	{
		const auto At = Text.find('=');
		if (At == Text.npos || At == 0 || At + 1 == Text.size())
		{
			return CLI::Invalid("Expected Name=Value: " + std::string(Text));
		}
		return std::pair<std::string, std::string>{std::string(Text.substr(0, At)), std::string(Text.substr(At + 1))};
	}
	CLI::Result<Options> Parse(int argc, char** argv, const std::string& Command)
	{
		Options O; O.Command = Command;
		for (int i = 1; i < argc; ++i)
		{
			std::string_view Arg(argv[i]);
			if (Arg == "--cli" || Arg == Command) continue;
			if (Arg == "--help" || Arg == "-h") { O.Help = true; continue; }
			if (Command == "render" && Arg == "--inspect-graph") { O.InspectGraph = true; continue; }
			if (Command == "render" && Arg == "--list-resources") { O.ListResources = true; continue; }
			if (Command == "render" && Arg == "--overwrite") { O.Overwrite = true; continue; }
			if (Command == "render" && Arg == "-waitforprofiler") continue; // InitializeEngine's
			if (Command == "render" && Arg == "--profile") { O.Profile = true; continue; }
			if (Command == "render" && Arg == "--profile-frames") { O.Profile = O.ProfileFrames = true; continue; }
			if (Command == "render" && Arg == "--lightmap-layout") { O.LightmapLayout = true; continue; }
			if (Command == "render" && Arg == "--bake-lightmaps") { O.BakeLightmaps = true; continue; }
			if (Command == "render" && Arg == "--bake-lighting") { O.BakeLighting = true; continue; }
			if (Command == "render" && Arg == "--bake-water") { O.BakeWater = true; continue; }
			if (Command == "render" && Arg == "--capture-foliage") { O.CaptureFoliage = true; continue; }
			if (Command == "render" && Arg == "--advance") { O.Advance = true; continue; }
			if (Command == "render" && Arg == "--list-things") { O.ListThings = true; continue; }
			if (!Arg.starts_with('-'))
			{
				if (!O.Level.empty())
				{
					return CLI::Invalid("Expected only one level path.");
				}
				O.Level = Arg; continue;
			}
			const auto Equals = Arg.find('=');
			const std::string Name(Arg.substr(0, Equals));
			if (Command != "render" && Name != "--cvar")
			{
				return CLI::Invalid("Option requires render: " + Name);
			}
			std::string Value;
			if (Equals != Arg.npos) Value = Arg.substr(Equals + 1);
			else if (++i < argc) Value = argv[i];
			else return CLI::Invalid("Missing value for " + Name);
			if (Value.empty())
			{
				return CLI::Invalid("Empty value for " + Name);
			}
			if (Name == "--project" || Name == "-project") O.Project = Value;
			else if (Name == "--runtime") O.Runtime = Value;
			else if (Name == "--renderer") O.Renderer = Value;
			else if (Name == "--output") O.Captures.push_back({"", Value});
			else if (Name == "--capture" || Name == "--dump-buffer") { CLI_TRY(Assigned, Assignment(Value)); auto [N, V] = std::move(Assigned); O.Captures.push_back({N, V, Name == "--dump-buffer"}); }
			else if (Name == "--set") O.Settings.push_back(Value);
			else if (Name == "--cvar") O.CVars.push_back(Value);
			else if (Name == "--bake-content") { O.BakeContent = Value; O.BakeLighting = true; }
			else if (Name == "--view") O.Settings.push_back("Deferred.VisualisationMode=" + Value);
			else if (Name == "--overlay") O.Overlays.push_back(Value);
			else if (Name == "--debug-file") O.DebugFile = Value;
			else if (Name == "--graph-json") O.GraphJson = Value;
			else if (Name == "--graph-dot") O.GraphDot = Value;
			else if (Name == "--profile-json") { O.ProfileJson = Value; O.Profile = true; }
			else if (Name == "--position") { CLI_TRY(Parsed, Vector(Value)); O.Position = Parsed; }
			else if (Name == "--camera-step") { CLI_TRY(Parsed, Vector(Value)); O.CameraStep = Parsed; }
			else if (Name == "--frame-events") O.FrameEvents = Value;
			else if (Name == "--rotation") { CLI_TRY(Parsed, Vector(Value)); O.Rotation = Parsed; O.HasRotation = true; }
			else if (Name == "--look-at") { CLI_TRY(Parsed, Vector(Value)); O.Target = Parsed; O.HasTarget = true; }
			else if (Name == "--fov") { CLI_TRY(Parsed, Number<float>(Value)); O.Fov = Parsed; }
			else if (Name == "--near") { CLI_TRY(Parsed, Number<float>(Value)); O.Near = Parsed; }
			else if (Name == "--far") { CLI_TRY(Parsed, Number<float>(Value)); O.Far = Parsed; }
			else if (Name == "--dt") { CLI_TRY(Parsed, Number<float>(Value)); O.Delta = Parsed; }
			else if (Name == "--warmup") { CLI_TRY(Parsed, Number<int>(Value)); O.Warmup = Parsed; }
			else if (Name == "--frames") { CLI_TRY(Parsed, Number<int>(Value)); O.Frames = Parsed; }
			else if (Name == "--steps") { CLI_TRY(Parsed, Number<int>(Value)); O.Steps = Parsed; }
			else if (Name == "--seed") { CLI_TRY(Parsed, Number<u32>(Value)); O.Seed = Parsed; }
			else if (Name == "--select") { CLI_TRY(Parsed, Number<u64>(Value)); O.Selected = Parsed; }
			else if (Name == "--size")
			{
				const auto At = Value.find('x');
				if (At == Value.npos)
				{
					return CLI::Invalid("Expected WIDTHxHEIGHT.");
				}
				CLI_TRY(Width, Number<int>(std::string_view(Value).substr(0, At)));
				CLI_TRY(Height, Number<int>(std::string_view(Value).substr(At + 1)));
				O.Size = {Width, Height};
			}
			else return CLI::Invalid("Unknown render option: " + Name);
		}
		return O;
	}

	Json Leaf(const char* Data, const Reflection::Field& F)
	{
		switch (F.Type)
		{
		case Reflection::FieldType::Bool: return *reinterpret_cast<const bool*>(Data);
		case Reflection::FieldType::Int: return *reinterpret_cast<const int*>(Data);
		case Reflection::FieldType::Float: return *reinterpret_cast<const float*>(Data);
		case Reflection::FieldType::Enum:
		{
			const auto* E = F.Enum->FindFieldByValue(*reinterpret_cast<const int*>(Data));
			return E ? Json(E->Name) : Json(nullptr);
		}
		default: return nullptr;
		}
	}
	CLI::Result<Json> SettingsSchema(const char* Data, const Reflection::Struct* Type, const std::string& Prefix)
	{
		if (!Type)
		{
			return CLI::Failed("Rendering settings reflection is unavailable.");
		}
		Json Result = Json::array();
		for (const auto& F : Type->Fields)
		{
			const std::string Name = Prefix + F.Name;
			if (F.Type == Reflection::FieldType::Struct)
			{
				CLI_TRY(Children, SettingsSchema(Data + F.Offset, F.Struct, Name + "."));
				for (auto& Item : Children) Result.push_back(std::move(Item));
			}
			else
			{
				Json Item{{"name", Name}, {"type", F.Typename}, {"value", Leaf(Data + F.Offset, F)}, {"metadata", F.Meta ? F.Meta : ""}};
				if (F.Enum) { Item["values"] = Json::array(); for (const auto& E : F.Enum->Fields) Item["values"].push_back(E.Name); }
				Result.push_back(std::move(Item));
			}
		}
		return Result;
	}
	CLI::Result<> SetField(char* Data, const Reflection::Struct* Type, std::string_view Name, std::string_view Value)
	{
		if (!Type)
		{
			return CLI::Failed("Settings reflection is unavailable.");
		}
		const auto Dot = Name.find('.');
		const auto Part = Name.substr(0, Dot);
		const auto It = std::find_if(Type->Fields.begin(), Type->Fields.end(), [&](const auto& F) { return Part == F.Name; });
		if (It == Type->Fields.end())
		{
			return CLI::Invalid("Unknown settings field: " + std::string(Name));
		}
		Data += It->Offset;
		if (Dot != Name.npos)
		{
			if (It->Type != Reflection::FieldType::Struct)
			{
				return CLI::Invalid("Expected nested settings struct.");
			}
			return SetField(Data, It->Struct, Name.substr(Dot + 1), Value);
		}
		switch (It->Type)
		{
		case Reflection::FieldType::Bool: { CLI_TRY(Parsed, Boolean(Value)); *reinterpret_cast<bool*>(Data) = Parsed; break; }
		case Reflection::FieldType::Float: { CLI_TRY(Parsed, Number<float>(Value)); *reinterpret_cast<float*>(Data) = Parsed; break; }
		case Reflection::FieldType::Int: { CLI_TRY(Parsed, Number<int>(Value)); *reinterpret_cast<int*>(Data) = Parsed; break; }
		case Reflection::FieldType::Enum:
		{
			const auto Found = std::find_if(It->Enum->Fields.begin(), It->Enum->Fields.end(), [&](const auto& E) {
				const std::string_view N(E.Name); const auto P = N.rfind("::");
				return Value == N || Value == N.substr(P == N.npos ? 0 : P + 2);
			});
			if (Found == It->Enum->Fields.end())
			{
				return CLI::Invalid("Invalid enum value: " + std::string(Value));
			}
			*reinterpret_cast<int*>(Data) = Found->Value; break;
		}
		default: return CLI::Invalid("Set scalar leaf fields individually.");
		}
		return {};
	}
	CLI::Result<> ApplySettings(RenderView& View, const std::vector<std::string>& Settings)
	{
		for (const auto& S : Settings)
		{
			CLI_TRY(Assigned, Assignment(S)); auto [Name, Value] = std::move(Assigned);
			if (Name.starts_with("Lightmaps.")) continue; // ApplyLightmapSettings
			if (Name.starts_with("Deferred.")) CLI_CHECK(SetField(reinterpret_cast<char*>(&View.DeferredSettings), Reflection::FindStruct<HDeferredRenderSettings>(), std::string_view(Name).substr(9), Value));
			else if (Name.starts_with("Effects.")) CLI_CHECK(SetField(reinterpret_cast<char*>(&View.EffectsSettings), Reflection::FindStruct<HEffectsSettings>(), std::string_view(Name).substr(8), Value));
			else return CLI::Invalid("Settings must start with Deferred., Effects. or Lightmaps.: " + Name);
		}
		return {};
	}
	CLI::Result<> ApplyLightmapSettings(HLightmapSettings& Lightmaps, const std::vector<std::string>& Settings)
	{
		for (const auto& S : Settings)
		{
			CLI_TRY(Assigned, Assignment(S)); auto [Name, Value] = std::move(Assigned);
			if (Name.starts_with("Lightmaps.")) CLI_CHECK(SetField(reinterpret_cast<char*>(&Lightmaps), Reflection::FindStruct<HLightmapSettings>(), std::string_view(Name).substr(10), Value));
		}
		return {};
	}
	CLI::Result<> ValidateSettings(const RenderView& V)
	{
		const auto& D = V.DeferredSettings; const auto& E = V.EffectsSettings;
		if (D.RenderResolution < 0.25f || D.RenderResolution > 1 || D.FSR1Sharpening < 0 || D.FSR1Sharpening > 2 ||
			D.RTGIDownsampleFactor < 1 || D.RTGIDownsampleFactor > 8 || D.RTGIDiffuseBoost < 0)
		{
			return CLI::Invalid("Invalid deferred settings range; see render-schema constraints.");
		}
		if (D.RenderResolution != 1 && !D.ApplyFSR1)
		{
			return CLI::Invalid("RenderResolution requires ApplyFSR1=true.");
		}
		if (D.VisualisationMode == EDeferredRenderVisualisationMode::LightingOnly || D.VisualisationMode == EDeferredRenderVisualisationMode::Shadows)
		{
			return CLI::Invalid("LightingOnly and Shadows visualisation are not implemented; inspect/capture the actual lighting or RTShadow resources.");
		}
		if (E.DepthOfField.FStop <= 0 || E.DepthOfField.SensorSize <= 0 || E.DepthOfField.FocusDistance <= 0 || E.ColourCorrection.Temperature <= 0 ||
			E.Sky.Samples < 1 || E.Sky.Samples > 256 || E.Sky.LightSamples < 1 || E.Sky.LightSamples > 256 || E.Sky.PlanetRadiusKm <= 0 || E.Sky.AtmosphereHeightKm <= 0 || E.Sky.RayleightHeightKm <= 0 || E.Sky.MieHeight <= 0 || E.Sky.OzoneFalloff <= 0)
		{
			return CLI::Invalid("Invalid effects sampling or physical dimensions.");
		}
		const auto& F = E.VolumetricFog;
		if (F.FroxelPixelSize < 1 || F.FroxelPixelSize > 128 || F.FroxelSlices < 1 || F.FroxelSlices > 512 || F.IntegrationSteps < 1 || F.IntegrationSteps > 512 || F.ShadowSamples < 1 || F.ShadowSamples > 64 || F.MaxLights < 0 || F.MaxLights > 128 || F.SampleFilter < 0 || F.SampleFilter > 3 || F.MaxDistance <= 0 || F.TemporalBlend < 0 || F.TemporalBlend > 1 || F.Anisotropy <= -1 || F.Anisotropy >= 1 || F.Density < 0)
		{
			return CLI::Invalid("Invalid volumetric fog settings.");
		}
		return {};
	}
	Json CVarValue(const CVarData& D)
	{
		switch (D.Type) { case CVarDataType::Bool: return D.Bool; case CVarDataType::Int: return D.Int; default: return D.Float; }
	}
	Json CVars()
	{
		Json Result = Json::array();
		for (const char* Name : ConsoleVariableSystem::GetConsoleVariableList())
		{
			const auto& D = *ConsoleVariableSystem::GetConsoleVariable(Name);
			Result.push_back(Json{{"name", D.Name}, {"description", D.Description}, {"type", D.Type == CVarDataType::Bool ? "bool" : D.Type == CVarDataType::Int ? "int" : "float"}, {"value", CVarValue(D)}});
		}
		return Result;
	}
	CLI::Result<> SetCVars(const std::vector<std::string>& Settings)
	{
		// Validate the whole request before changing any variables.
		std::vector<std::pair<CVarData*, Json>> Changes;
		for (const auto& S : Settings)
		{
			CLI_TRY(Assigned, Assignment(S)); auto [Name, Value] = std::move(Assigned);
			if (Name.size() >= 1024)
			{
				return CLI::Invalid("CVar name is too long.");
			}
			CVarData* D = ConsoleVariableSystem::GetConsoleVariable(Name.c_str());
			if (!D)
			{
				return CLI::Invalid("Unknown CVar: " + Name);
			}
			Json Parsed;
			if (D->Type == CVarDataType::Bool) { CLI_TRY(V, Boolean(Value)); Parsed = V; }
			else if (D->Type == CVarDataType::Int) { CLI_TRY(V, Number<int>(Value)); Parsed = V; }
			else { CLI_TRY(V, Number<float>(Value)); Parsed = V; }
			if (D->Name == "r.PathTracing.Bounces" && (Parsed.get<int>() < 1 || Parsed.get<int>() > 64))
			{
				return CLI::Invalid("Path tracing bounces must be 1..64.");
			}
			Changes.emplace_back(D, Parsed);
		}
		for (auto& [D, V] : Changes)
			switch (D->Type) { case CVarDataType::Bool: D->SetValue(V.get<bool>()); break; case CVarDataType::Int: D->SetValue(V.get<int>()); break; case CVarDataType::Float: D->SetValue(V.get<float>()); break; }
		return {};
	}
	Json ProfilerDefinition(int Id, const char* Category, const char* Name)
	{
		return Json{{"id", Id}, {"category", Category}, {"name", Name}};
	}
	Json ProfilerRegistry()
	{
		Json Result;
		auto Group = [&](const char* Key, auto Categories, auto Counters) {
			Result[Key] = Json::array();
			for (const char* Category : Categories) for (auto* Counter : Counters(Category))
			{
				Json Entry = ProfilerDefinition(Counter->Id, Category, Counter->Text);
				if constexpr (requires { Counter->ResetEveryFrame; }) Entry["reset_every_frame"] = Counter->ResetEveryFrame;
				Result[Key].push_back(std::move(Entry));
			}
		};
		Group("cpu_ms", GetProfilerCategoryListCPU(), GetProfilerCategoryCPU);
		Group("gpu_ms", GetProfilerCategoryListGPU(), GetProfilerCategoryGPU);
		Group("memory_bytes", GetProfilerCategoryListMemory(), GetProfilerCategoryMemory);
		Group("counts", GetProfilerCategoryListCounting(), GetProfilerCategoryCounting);
		return Result;
	}
	Json Statistics(const std::vector<double>& Values)
	{
		if (Values.empty()) return nullptr;
		std::vector<double> Sorted = Values; std::sort(Sorted.begin(), Sorted.end());
		const double Mean = std::accumulate(Values.begin(), Values.end(), 0.0) / Values.size();
		double Variance = 0; for (double V : Values) Variance += (V - Mean) * (V - Mean);
		auto Percentile = [&](double P) {
			const double Index = P * (Sorted.size() - 1);
			const size_t Low = size_t(Index), High = std::min(Low + 1, Sorted.size() - 1);
			return Sorted[Low] + (Sorted[High] - Sorted[Low]) * (Index - Low);
		};
		return Json{{"samples", Values.size()}, {"min", Sorted.front()}, {"max", Sorted.back()}, {"mean", Mean},
			{"p50", Percentile(0.5)}, {"p95", Percentile(0.95)}, {"stddev", std::sqrt(Variance / Values.size())}, {"first", Values.front()}, {"last", Values.back()}};
	}
	struct PerformanceMeasurements
	{
		struct Series { Json Definition; std::vector<double> Values; };
		std::array<std::map<int, Series>, 4> Groups;
		std::vector<double> Wall, DeviceMemory;
		Json Frames = Json::array();
		bool KeepFrames;
		static constexpr const char* Keys[] = {"cpu_ms", "gpu_ms", "memory_bytes", "counts"};

		explicit PerformanceMeasurements(bool KeepFrames) : KeepFrames(KeepFrames) {}
		CLI::Result<> Record(DeviceVulkan& Device, double WallMs, int RenderFrame, int MeasuredFrame)
		{
			std::unordered_map<int, double> GPU;
			for (const auto& Timing : Device._Profiler.ReadFrameTimings(Device._Profiler.CurrentFrame)) GPU[Timing.Counter->Id] += Timing.Milliseconds;
			Json Frame{{"frame", MeasuredFrame}, {"render_frame", RenderFrame}, {"wall_ms", WallMs}};
			auto Add = [&](int Kind, auto Categories, auto Counters, auto Value) -> CLI::Result<> {
				if (KeepFrames) Frame[Keys[Kind]] = Json::object();
				for (const char* Category : Categories) for (auto* Counter : Counters(Category))
				{
					auto& S = Groups[Kind][Counter->Id];
					if (S.Definition.is_null())
					{
						S.Definition = ProfilerDefinition(Counter->Id, Category, Counter->Text);
						if constexpr (requires { Counter->ResetEveryFrame; }) S.Definition["reset_every_frame"] = Counter->ResetEveryFrame;
					}
					Json V = Value(Counter);
					if (!V.is_null())
					{
						const double Number = V.template get<double>();
						if (!std::isfinite(Number) || Number < 0)
						{
							return CLI::Failed("Invalid profiler sample.");
						}
						S.Values.push_back(Number);
					}
					if (KeepFrames) Frame[Keys[Kind]][std::to_string(Counter->Id)] = V;
				}
				return {};
			};
			CLI_CHECK(Add(0, GetProfilerCategoryListCPU(), GetProfilerCategoryCPU, [](auto* C) { return Json((double)C->Time); }));
			CLI_CHECK(Add(1, GetProfilerCategoryListGPU(), GetProfilerCategoryGPU, [&](auto* C) { auto It = GPU.find(C->Id); return It == GPU.end() ? Json(nullptr) : Json(It->second); }));
			CLI_CHECK(Add(2, GetProfilerCategoryListMemory(), GetProfilerCategoryMemory, [](auto* C) { return Json((u64)C->Memory); }));
			CLI_CHECK(Add(3, GetProfilerCategoryListCounting(), GetProfilerCategoryCounting, [](auto* C) { return Json(C->Count.load()); }));
			const u64 Usage = Device.GetUsedDeviceLocalMemoryBytes();
			Wall.push_back(WallMs); DeviceMemory.push_back(double(Usage));
			if (KeepFrames) { Frame["device_local_memory_bytes"] = Usage; Frames.push_back(std::move(Frame)); }
			return {};
		}
		Json Report(int Warmup) const
		{
			Json Result{{"schema_version", 1}, {"measured_frames", Wall.size()}, {"excluded_warmup_frames", Warmup},
				{"wall_ms", Statistics(Wall)}, {"device_local_memory_bytes", Statistics(DeviceMemory)},
				{"measurement_mode", "One frame in flight; fence wait every frame. Frozen rendering, no presentation."},
				{"notes", {"CPU scopes overlap; timings and memory categories must not be summed.",
					"CPU uses current-frame Time; GPU reads completed current-frame timestamps, including the final frame.",
					"Missing GPU instrumentation is null, not zero. CPU scopes unused this frame report zero.",
					"Memory and persistent counts are resident snapshots before teardown; per-frame counts reset at BeginFrame.",
					"Device-local memory uses the Stat VRAM getter (driver/VMA heap usage), not process RSS.",
					"Image readback, if requested, is included in the final measured render. File encoding and report serialization are excluded."}}};
			for (int Kind = 0; Kind < 4; ++Kind)
			{
				Result[Keys[Kind]] = Json::array();
				for (const auto& [Id, S] : Groups[Kind])
				{
					Json Entry = S.Definition; Entry["statistics"] = Statistics(S.Values); Result[Keys[Kind]].push_back(std::move(Entry));
				}
			}
			if (KeepFrames) Result["frames"] = Frames;
			return Result;
		}
	};

	CLI::Result<Json> Schema()
	{
		RenderView View;
		CLI_TRY(Fields, SettingsSchema(reinterpret_cast<const char*>(&View.DeferredSettings), Reflection::FindStruct<HDeferredRenderSettings>(), "Deferred."));
		CLI_TRY(Effects, SettingsSchema(reinterpret_cast<const char*>(&View.EffectsSettings), Reflection::FindStruct<HEffectsSettings>(), "Effects."));
		for (auto& Field : Effects) Fields.push_back(std::move(Field));
		Json Primitives = Json::array();
		for (auto N : PrimitiveNames) Primitives.push_back(N);
		Json Overlays = Json::array(); for (const auto& N : OverlayNames()) Overlays.push_back(N);
		Json Flags{
			{"--project", { {"type", "directory"}, {"default", "working directory"} }},
			{"--runtime", { {"type", "directory"}, {"default", "executable directory"} }},
			{"--renderer", { {"values", {"deferred", "path-traced"}}, {"default", "deferred"} }},
			{"--output", { {"type", "path"}, {"description", "Capture renderer's returned texture"} }},
			{"--capture", { {"type", "TextureName=path"}, {"repeatable", true} }},
			{"--dump-buffer", { {"type", "BufferName=path"}, {"repeatable", true} }},
			{"--size", { {"type", "WIDTHxHEIGHT"}, {"default", "1280x720"} }},
			{"--position", { {"type", "X,Y,Z"}, {"default", "5,1,0"} }},
			{"--frame-events", {{"type", "path"}, {"description", "JSON array of frame, camera pose, guid transform, spawn_level/delete, emissive, pose (clip, time, joints), reload_level, load_level_async, cvars or settings (as --set, from then on) events"}}},
			{"--camera-step", { {"type", "X,Y,Z per measured frame"}, {"default", "0,0,0"} }},
			{"--rotation", { {"type", "X,Y,Z degrees"}, {"default", "0,0,0"} }},
			{"--look-at", { {"type", "X,Y,Z"}, {"exclusive_with", "--rotation"} }},
			{"--fov", { {"type", "float degrees"}, {"default", 60} }},
			{"--near", { {"type", "float"}, {"default", 0.05} }},
			{"--far", { {"type", "float"}, {"default", 1000} }},
			{"--warmup", { {"type", "int"}, {"default", 8} }},
			{"--frames", { {"type", "int"}, {"default", 1} }},
			{"--steps", { {"type", "int"}, {"default", 0} }},
			{"--advance", { {"type", "flag"}, {"description", "Advance the simulation by --dt before each measured frame"} }},
			{"--dt", { {"type", "float seconds"}, {"default", 1.0/60} }},
			{"--seed", { {"type", "uint32"}, {"default", 123} }},
			{"--view", { {"type", "EDeferredRenderVisualisationMode"}, {"description", "Deferred.VisualisationMode shorthand"} }},
			{"--set", { {"type", "Field.Path=Value"}, {"repeatable", true} }},
			{"--cvar", { {"type", "Name=Value"}, {"repeatable", true} }},
			{"--overlay", { {"values", Overlays}, {"repeatable", true} }},
			{"--select", { {"type", "uint64 thing GUID"} }},
			{"--debug-file", { {"type", "JSON file"} }},
			{"--list-resources", { {"type", "flag"} }},
			{"--inspect-graph", { {"type", "flag"} }},
			{"--lightmap-layout", { {"type", "flag"}, {"description", "Build and apply the level's lightmap layout; report it as lightmap_layout"} }},
			{"--graph-json", { {"type", "path"} }},
			{"--graph-dot", { {"type", "path"} }},
			{"--profile", { {"type", "flag"}, {"description", "Stat timings, memory and counts; excludes warmup"} }},
			{"--profile-json", { {"type", "path"}, {"implies", "--profile"} }},
			{"--profile-frames", { {"type", "flag"}, {"implies", "--profile"}, {"description", "Include individual measured frames"} }},
			{"-waitforprofiler", { {"type", "flag"}, {"description", "Wait for Tracy (tracy-profiler or tracy-capture) to connect before starting"} }},
			{"--overwrite", { {"type", "flag"}, {"default", false} }}
		};
		for (auto& Field : Fields) { Field["default"] = Field["value"]; Field.erase("value"); }
		return Json{{"schema_version", 1}, {"commands", {"render", "render-schema", "cvars"}}, {"options", Flags},
			{"renderers", {"deferred", "path-traced"}}, {"settings", Fields}, {"cvars", CVars()}, {"overlays", Overlays},
			{"profiling", {{"counters", ProfilerRegistry()}, {"units", {{"cpu_ms", "milliseconds"}, {"gpu_ms", "milliseconds"}, {"memory_bytes", "bytes"}, {"counts", "count"}}},
				{"statistics", {"samples", "min", "max", "mean", "p50", "p95", "stddev", "first", "last"}}, {"percentiles", "Linear interpolation at p*(N-1); population standard deviation"}}},
			{"unimplemented_views", {"LightingOnly", "Shadows"}},
			{"resource_selection", "Actual graph name or #ID. --output captures renderer return value. Captures observe final resource contents."},
			{"capture_formats", {"png", "exr", "bin"}}, {"buffer_formats", {"bin"}},
			{"capture_sequence", "Use {frame} in a capture filename for every measured frame, numbered from 0000; ordinary filenames capture only the last frame."},
			{"constraints", {{"size", "1..8192 per dimension, max 16777216 pixels"}, {"frames", "1..65536"}, {"warmup", "0..65536"}, {"steps", "0..65536"}, {"dt", "(0,1] seconds"}, {"fov", "(0,179) degrees"}, {"near_far", "0 < near < far"}, {"render_scale", "0.25..1; FSR1 required below 1"}, {"RTGIDownsampleFactor", "1..8"}, {"FSR1Sharpening", "0..2"}, {"path_tracing_bounces", "1..64"}}},
			{"debug_primitives", {{"types", Primitives}, {"common", {{"position", {0,0,0}}, {"rotation", {0,0,0}}, {"scale", {1,1,1}}, {"colour", {1,1,1,1}}, {"wireframe", false}, {"ztest", true}}},
				{"fields", {{"box", "size: [x,y,z]"}, {"sphere", "radius"}, {"cone", "radius,height"}, {"cylinder", "radius,height"}, {"capsule", "radius,height"}, {"line", "from,to,width"}, {"triangle", "a,b,c"}, {"arc", "radius,width,start,end (radians)"}, {"mesh", "asset: project-relative Mesh2 .cas path"}}},
				{"example", Json::array({Json{{"type", "box"}, {"position", {0,1,0}}, {"size", {2,2,2}}, {"colour", {1,0,0,1}}, {"wireframe", true}}})}}}};
	}

	CLI::Result<Json> ReadJson(const Path& File)
	{
		std::ifstream Stream(File);
		if (!Stream)
		{
			return CLI::Failed("Cannot read " + File.string());
		}
		Json Parsed = Json::parse(Stream, nullptr, false);
		if (Parsed.is_discarded())
		{
			return CLI::Invalid("Invalid JSON in " + File.string());
		}
		return Parsed;
	}

	CLI::Result<float> JFloat(const Json& J)
	{
		if (!J.is_number())
		{
			return CLI::Invalid("Expected numeric debug primitive value.");
		}
		const float Value = J.get<float>();
		if (!std::isfinite(Value))
		{
			return CLI::Invalid("Nonfinite debug primitive.");
		}
		return Value;
	}

	CLI::Result<Vector3> JVector(const Json& J)
	{
		if (!J.is_array() || J.size() != 3)
		{
			return CLI::Invalid("Expected three debug coordinates.");
		}
		CLI_TRY(X, JFloat(J[0]));
		CLI_TRY(Y, JFloat(J[1]));
		CLI_TRY(Z, JFloat(J[2]));
		return Vector3(X, Y, Z);
	}
	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Frame events

	// Validated once when the file is read, so applying an event cannot fail on its JSON.
	struct HFrameEvent
	{
		int  Frame = 0;
		bool bBeforeBeginFrame = false;

		bool bCamera = false;
		std::optional<Vector3> CameraPosition;
		std::optional<Vector3> CameraLookAt;

		bool bCVars = false;
		std::vector<std::string> CVars;
		std::vector<std::string> Settings; // as --set, from this frame on

		std::optional<std::string> ReloadLevel;
		std::optional<std::string> LoadLevelAsync; // replaces the level once it is loaded

		// Thing edits
		u64  Guid = 0;
		std::optional<std::string> SpawnLevel;
		bool bDelete = false;
		std::optional<Vector3> Position;
		std::optional<Vector3> Rotation;
		std::optional<Vector3> Scale;
		std::optional<Vector3> Emissive;

		// Pose of a skinned mesh: its rest pose, or a clip's at a time, then joints turned by degrees
		bool        bPose = false;
		std::string PoseClip;
		float       PoseTime = 0.0f;
		std::vector<std::pair<std::string, Vector3>> PoseJoints;
	};

	CLI::Result<> ReadEventVector(const Json& Object, const char* Key, std::optional<Vector3>& Out)
	{
		const auto It = Object.find(Key);
		if (It == Object.end())
		{
			return {};
		}

		auto Parsed = JVector(*It);
		if (!Parsed)
		{
			return CLI::Invalid(std::string("Frame event field ") + Key + " must be three finite numbers.");
		}
		Out = *Parsed.Value;
		return {};
	}

	CLI::Result<std::vector<HFrameEvent>> ParseFrameEvents(const Json& Events)
	{
		std::vector<HFrameEvent> Parsed;
		for (const Json& Event : Events)
		{
			if (!Event.is_object())
			{
				return CLI::Invalid("Each frame event must be a JSON object.");
			}

			HFrameEvent E;
			const auto Frame = Event.find("frame");
			if (Frame == Event.end() || !Frame->is_number_integer())
			{
				return CLI::Invalid("Each frame event needs an integer frame.");
			}
			E.Frame = Frame->get<int>();

			if (const auto It = Event.find("before_begin_frame"); It != Event.end())
			{
				if (!It->is_boolean())
				{
					return CLI::Invalid("Frame event before_begin_frame must be true or false.");
				}
				E.bBeforeBeginFrame = It->get<bool>();
			}

			if (const auto It = Event.find("camera"); It != Event.end())
			{
				if (!It->is_object())
				{
					return CLI::Invalid("Frame event camera must be an object with position and/or look_at.");
				}
				E.bCamera = true;
				CLI_CHECK(ReadEventVector(*It, "position", E.CameraPosition));
				CLI_CHECK(ReadEventVector(*It, "look_at", E.CameraLookAt));
			}

			if (const auto It = Event.find("cvars"); It != Event.end())
			{
				if (!It->is_array())
				{
					return CLI::Invalid("Frame event cvars must be an array of Name=Value strings.");
				}
				for (const Json& CVar : *It)
				{
					if (!CVar.is_string())
					{
						return CLI::Invalid("Frame event cvars must be an array of Name=Value strings.");
					}
					E.CVars.push_back(CVar.get<std::string>());
				}
				E.bCVars = true;
			}

			if (const auto It = Event.find("settings"); It != Event.end())
			{
				if (!It->is_array() || It->empty() || !std::all_of(It->begin(), It->end(), [](const Json& Setting) { return Setting.is_string(); }))
				{
					return CLI::Invalid("Frame event settings must be an array of Field.Path=Value strings.");
				}
				E.Settings = It->get<std::vector<std::string>>();
			}

			if (const auto It = Event.find("reload_level"); It != Event.end())
			{
				if (!It->is_string())
				{
					return CLI::Invalid("Frame event reload_level must be a level path.");
				}
				E.ReloadLevel = It->get<std::string>();
			}

			if (const auto It = Event.find("load_level_async"); It != Event.end())
			{
				if (!It->is_string())
				{
					return CLI::Invalid("Frame event load_level_async must be a level path.");
				}
				E.LoadLevelAsync = It->get<std::string>();
			}

			// Everything else edits a thing, named by guid.
			if (!E.bCamera && !E.bCVars && E.Settings.empty() && !E.ReloadLevel && !E.LoadLevelAsync)
			{
				const auto Guid = Event.find("guid");
				if (Guid == Event.end() || !Guid->is_number_unsigned())
				{
					return CLI::Invalid("Frame events that edit a thing need a guid (unsigned integer).");
				}
				E.Guid = Guid->get<u64>();

				if (const auto It = Event.find("spawn_level"); It != Event.end())
				{
					if (!It->is_string())
					{
						return CLI::Invalid("Frame event spawn_level must be a level path.");
					}
					E.SpawnLevel = It->get<std::string>();
				}

				if (const auto It = Event.find("delete"); It != Event.end())
				{
					if (!It->is_boolean())
					{
						return CLI::Invalid("Frame event delete must be true or false.");
					}
					E.bDelete = It->get<bool>();
				}

				CLI_CHECK(ReadEventVector(Event, "position", E.Position));
				CLI_CHECK(ReadEventVector(Event, "rotation", E.Rotation));
				CLI_CHECK(ReadEventVector(Event, "scale", E.Scale));
				CLI_CHECK(ReadEventVector(Event, "emissive", E.Emissive));

				if (const auto It = Event.find("pose"); It != Event.end())
				{
					if (!It->is_object())
					{
						return CLI::Invalid("Frame event pose must be an object: clip (.canim path), time, joints (name to X,Y,Z degrees).");
					}
					E.bPose = true;
					if (const auto Clip = It->find("clip"); Clip != It->end())
					{
						if (!Clip->is_string())
						{
							return CLI::Invalid("Frame event pose clip must be an animation path.");
						}
						E.PoseClip = Clip->get<std::string>();
					}
					CLI_TRY(Time, JFloat(It->value("time", Json(0))));
					E.PoseTime = Time;
					const Json Joints = It->value("joints", Json::object());
					if (!Joints.is_object())
					{
						return CLI::Invalid("Frame event pose joints must be an object of joint name to X,Y,Z degrees.");
					}
					for (const auto& [Name, Value] : Joints.items())
					{
						CLI_TRY(Degrees, JVector(Value));
						E.PoseJoints.push_back({ Name, Degrees });
					}
				}
			}

			Parsed.push_back(std::move(E));
		}
		return Parsed;
	}

	void ApplyEventTransform(AThing& Thing, const HFrameEvent& Event)
	{
		if (Event.Position)
		{
			Thing.Trans.Position = *Event.Position;
		}

		if (Event.Rotation)
		{
			Thing.Trans.Rotation = Quaternion(*Event.Rotation);
		}

		if (Event.Scale)
		{
			Thing.Trans.Scale = *Event.Scale;
		}

		Thing.bRenderStateDirty = true;
	}

	void ApplyEventPose(AThing& Thing, const HFrameEvent& Event)
	{
		if (!Event.bPose)
		{
			return;
		}

		AMeshInstance*  MeshThing     = dynamic_cast<AMeshInstance*>(&Thing);
		const Skeleton* SkeletonAsset = MeshThing != nullptr && MeshThing->Mesh.IsValid() ? MeshThing->Mesh->Skeleton.Get() : nullptr;
		if (SkeletonAsset == nullptr)
		{
			Log::Error("Frame event poses a thing without a skeleton");
			return;
		}

		SkeletonPose Pose;
		Anim::BuildRestPose(*SkeletonAsset, Pose);
		if (!Event.PoseClip.empty())
		{
			AssetRef<AnimClip> Clip(Event.PoseClip);
			Clip.Resolve();
			if (Clip.IsValid())
			{
				Anim::SampleAnimClip(*SkeletonAsset, Clip.Get(), Event.PoseTime, Pose);
			}
			else
			{
				Log::Error("Frame event could not load clip %s", Event.PoseClip.c_str());
			}
		}

		for (const auto& [Name, Degrees] : Event.PoseJoints)
		{
			const int Joint = SkeletonAsset->FindJointIndexByName(Name);
			if (Joint < 0)
			{
				Log::Error("Frame event could not find joint %s", Name.c_str());
				continue;
			}
			Pose.Local[Joint].Rotation = Pose.Local[Joint].Rotation * Quaternion(Degrees);
		}
		Anim::BuildModelPose(*SkeletonAsset, Pose);
		MeshThing->SetPose(Pose);
	}

	AThing* ResolveEventThing(EngineWorld& World, const HFrameEvent& Event, std::unordered_map<u64, HStableThingId>& Spawned)
	{
		const u64 Guid = Event.Guid;

		if (Event.SpawnLevel)
		{
			if (World.ThingGuidToId.contains(Guid) || Spawned.contains(Guid))
			{
				Log::Error("Frame event would duplicate thing identifier %llu", (unsigned long long)Guid);
				return nullptr;
			}

			AssetRef<HLevel> Asset(*Event.SpawnLevel);
			Asset.Resolve();
			AThing* Thing = World.AddLevelInstance(Asset);

			if (Thing != nullptr)
			{
				// Keep prefab GUIDs intact; the event identifier is a local alias.
				Spawned.emplace(Guid, Thing->StableId);
			}

			return Thing;
		}

		const auto Existing = World.ThingGuidToId.find(Guid);
		const auto Alias    = Spawned.find(Guid);

		if (Existing != World.ThingGuidToId.end() && World.AllThings.IsValid(Existing->second))
		{
			return *World.AllThings.Get(Existing->second);
		}

		if (Alias != Spawned.end() && World.AllThings.IsValid(Alias->second))
		{
			return *World.AllThings.Get(Alias->second);
		}

		return nullptr;
	}

	void ApplyEventMaterial(EngineWorld& World, AThing& Thing, const HFrameEvent& Event)
	{
		if (!Event.Emissive)
		{
			return;
		}

		AMeshInstance* Mesh = Reflection::Cast<AMeshInstance>(&Thing);

		if (Mesh == nullptr)
		{
			Log::Error("Frame-event emissive change requires a mesh instance");
			return;
		}

		for (auto& Material : Mesh->Materials)
		{
			if (Material.IsValid())
			{
				Material->EmissiveFactor = Vector4(*Event.Emissive, 1);
				World.RefreshMaterial(Material.Get());
			}
		}
	}

	void ApplyCameraFrameEvents(Camera& ViewCamera, const std::vector<HFrameEvent>& Events, int Frame)
	{
		if (Frame < 0)
		{
			return;
		}

		for (const HFrameEvent& Event : Events)
		{
			if (Event.Frame != Frame || !Event.bCamera)
			{
				continue;
			}

			const Vector3 Position = Event.CameraPosition.value_or(ViewCamera.Pos);
			const Vector3 Target   = Event.CameraLookAt ? *Event.CameraLookAt : Position + ViewCamera.Direction();
			const Vector3 Direction = Target - Position;
			const bool DistinctTarget = Direction.Length() > 0.000001f;
			const bool ValidUp = DistinctTarget && std::abs(Direction.Normalized().Y) < 0.99999f;

			if (!ValidUp)
			{
				Log::Error("Camera frame event needs a distinct target not parallel to camera up");
				continue;
			}

			ViewCamera.Pos = Position;
			ViewCamera.SetTarget(Target);
			ViewCamera.Update();
		}
	}

	CLI::Result<> ApplyFrameEvents(EngineWorld& World, const std::vector<HFrameEvent>& Events, int Frame, std::unordered_map<u64, HStableThingId>& Spawned, std::shared_ptr<HLevelLoad>& Loading, bool BeforeBeginFrame = false)
	{
		if (Loading != nullptr && BeforeBeginFrame && (Loading->IsReady() || Loading->HasFailed()))
		{
			if (Loading->IsReady())
			{
				World.ClearWorld();
				Spawned.clear();
				std::unique_ptr<HLevel> Level(World.ApplyLevel(*Loading));
				Log::Message("Level %s applied at frame %i", Loading->Path.c_str(), Frame);
			}
			Loading = nullptr;
		}

		if (Frame < 0)
		{
			return {};
		}

		for (const HFrameEvent& Event : Events)
		{
			if (Event.Frame != Frame || Event.bBeforeBeginFrame != BeforeBeginFrame)
			{
				continue;
			}

			if (Event.bCamera || !Event.Settings.empty())
			{
				continue; // applied with the camera and --set
			}

			if (Event.bCVars)
			{
				CLI_CHECK(SetCVars(Event.CVars));
				continue;
			}

			if (Event.ReloadLevel)
			{
				World.ClearWorld();
				Spawned.clear();
				std::unique_ptr<HLevel> Level(World.LoadLevelCLVL(Event.ReloadLevel->c_str()));

				if (Level != nullptr)
				{
					World.AddLevel(Level.get());
				}
				else
				{
					Log::Error("Frame event could not load its replacement level");
				}

				continue;
			}

			if (Event.LoadLevelAsync)
			{
				Log::Message("Level %s asked for at frame %i", Event.LoadLevelAsync->c_str(), Frame);
				Loading = World.LoadLevelAsync(*Event.LoadLevelAsync);
				continue;
			}

			AThing* Thing = ResolveEventThing(World, Event, Spawned);

			if (Thing == nullptr)
			{
				Log::Error("Frame event could not resolve its thing");
				continue;
			}

			if (Event.bDelete)
			{
				World.DeleteThing(Thing->StableId);
				Spawned.erase(Event.Guid);
				continue;
			}

			ApplyEventTransform(*Thing, Event);
			ApplyEventMaterial(World, *Thing, Event);
			ApplyEventPose(*Thing, Event);
		}
		return {};
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Debug primitives

	CLI::Result<> DrawPrimitives(EngineWorld& World, const Json& Primitives, std::unordered_map<std::string, SPtr<Mesh2>>& Meshes)
	{
		for (const auto& P : Primitives)
		{
			if (!P.is_object())
			{
				return CLI::Invalid("Each debug primitive must be an object.");
			}
			const Json TypeValue = P.value("type", Json());
			if (!TypeValue.is_string())
			{
				return CLI::Invalid("Debug primitive requires a string type.");
			}
			const std::string Type = TypeValue.get<std::string>();

			CLI_TRY(Pos, JVector(P.value("position", Json{0,0,0})));
			CLI_TRY(Rot, JVector(P.value("rotation", Json{0,0,0})));
			CLI_TRY(Scale, JVector(P.value("scale", Json{1,1,1})));
			if (Scale.X <= 0 || Scale.Y <= 0 || Scale.Z <= 0)
			{
				return CLI::Invalid("Primitive scale must be positive.");
			}
			Transform T(Pos, Rot, Scale);

			const Json C = P.value("colour", Json{1,1,1,1});
			if (!C.is_array() || C.size() != 4)
			{
				return CLI::Invalid("Expected RGBA primitive colour.");
			}
			CLI_TRY(R, JFloat(C[0])); CLI_TRY(G, JFloat(C[1])); CLI_TRY(B, JFloat(C[2])); CLI_TRY(A, JFloat(C[3]));
			const Vector4 Colour(R, G, B, A);

			const Json WireValue = P.value("wireframe", Json(false));
			const Json ZValue = P.value("ztest", Json(true));
			if (!WireValue.is_boolean() || !ZValue.is_boolean())
			{
				return CLI::Invalid("wireframe and ztest must be booleans.");
			}
			const bool Wire = WireValue.get<bool>();
			const bool Z = ZValue.get<bool>();

			auto Positive = [&](const char* Name, float Default) -> CLI::Result<float>
			{
				CLI_TRY(Value, JFloat(P.value(Name, Json(Default))));
				if (Value <= 0)
				{
					return CLI::Invalid(std::string(Name) + " must be positive.");
				}
				return Value;
			};

			auto& D = World.MainView.DebugRender;
			if (Type == "box")
			{
				CLI_TRY(Size, JVector(P.value("size", Json{1,1,1})));
				if (Size.X <= 0 || Size.Y <= 0 || Size.Z <= 0)
				{
					return CLI::Invalid("Box size must be positive.");
				}
				T.Scale *= Size; T.Update(); D.AddBox(T.GetMatrix(), Colour, Wire, Z);
			}
			else if (Type == "sphere")
			{
				CLI_TRY(Radius, Positive("radius", 1));
				T.Scale *= Radius; T.Update(); D.AddSphere(T.GetMatrix(), Colour, Wire, Z);
			}
			else if (Type == "cone" || Type == "cylinder" || Type == "capsule")
			{
				CLI_TRY(Radius, Positive("radius", Type == "capsule" ? 0.5f : 1));
				CLI_TRY(Height, Positive("height", 1));
				if (Type == "cone") D.AddCone(T.GetMatrix(), Radius, Height, Colour, Wire, Z);
				else if (Type == "cylinder") D.AddCylinder(T.GetMatrix(), Radius, Height, Colour, Wire, Z);
				else D.AddCapsule(T.GetMatrix(), Radius, Height, Colour, Wire, Z);
			}
			else if (Type == "line")
			{
				CLI_TRY(From, JVector(P.value("from", Json())));
				CLI_TRY(To, JVector(P.value("to", Json())));
				CLI_TRY(Width, Positive("width", 0.02f));
				if (From.Distance(To) <= 0.000001f)
				{
					return CLI::Invalid("Line endpoints must differ.");
				}
				D.AddLineFromTo((T.GetMatrix() * Vector4(From, 1)).XYZ(), (T.GetMatrix() * Vector4(To, 1)).XYZ(), Width, Colour, Wire, Z);
			}
			else if (Type == "triangle")
			{
				CLI_TRY(V0, JVector(P.value("a", Json())));
				CLI_TRY(V1, JVector(P.value("b", Json())));
				CLI_TRY(V2, JVector(P.value("c", Json())));
				D.AddTri((T.GetMatrix() * Vector4(V0, 1)).XYZ(), (T.GetMatrix() * Vector4(V1, 1)).XYZ(), (T.GetMatrix() * Vector4(V2, 1)).XYZ(), Colour, Wire, Z);
			}
			else if (Type == "arc")
			{
				CLI_TRY(Radius, Positive("radius", 1));
				CLI_TRY(Width, Positive("width", 0.02f));
				CLI_TRY(Start, JFloat(P.value("start", Json())));
				CLI_TRY(End, JFloat(P.value("end", Json())));
				D.AddArc(T.GetMatrix(), Radius, Width, Start, End, Colour, Wire, Z);
			}
			else if (Type == "mesh")
			{
				const Json AssetValue = P.value("asset", Json());
				if (!AssetValue.is_string())
				{
					return CLI::Invalid("Mesh primitive requires a string asset path.");
				}
				const std::string Asset = AssetValue.get<std::string>();
				auto& Cached = Meshes[Asset];
				if (!Cached) Cached = SPtr<Mesh2>(World.Assets.LoadAssetRaw<Mesh2>(Asset.c_str()), [Assets = &World.Assets](Mesh2* M) { Assets->UnloadAssetRaw(M); });
				Mesh2* M = Cached.get();
				if (!M)
				{
					return CLI::Failed("Cannot load debug mesh.");
				}
				for (const auto& Prim : M->Primitives) D.AddMesh(T.GetMatrix(), Prim.GPU, Colour, Wire, Z);
			}
			else return CLI::Invalid("Unknown debug primitive: " + Type);
		}

		return {};
	}

	Json TextureDescription(const TextureDesc2& D)
	{
		return Json{{"format", TextureFormatGetInfo(D.Format).FriendlyName}, {"type", TextureTypeToString(D.Type)}, {"width", D.Width}, {"height", D.Height}, {"depth", D.Depth}, {"mips", D.Mips}, {"layers", D.ArrayLayers}, {"samples", D.Samples}};
	}
	Json GraphInspection(RenderGraph& Graph, bool IncludePasses)
	{
		RenderGraphDebugInformation Info; Graph.GetDebugInformation(Info);
		Json Result{{"textures", Json::array()}, {"buffers", Json::array()}};
		for (const auto& T : Info.Textures)
		{
			Json D = TextureDescription(T.Desc); D["id"] = T.Id; D["name"] = T.DebugName; D["external"] = T.bExternal;
			D["allocated_bytes"] = T.AllocatedSize; D["first_pass"] = T.FirstUsage == INT_MAX ? Json(nullptr) : Json(T.FirstUsage); D["last_pass"] = T.LastUsage == INT_MIN ? Json(nullptr) : Json(T.LastUsage); D["version"] = T.Version;
			Result["textures"].push_back(std::move(D));
		}
		for (const auto& B : Info.Buffers) Result["buffers"].push_back(Json{{"id", B.Id}, {"name", B.DebugName}, {"bytes", B.Desc.Size}, {"allocated_bytes", B.AllocatedSize}, {"external", B.bExternal}, {"version", B.Version}});
		if (IncludePasses)
		{
			Result["passes"] = Json::array();
			for (const auto& P : Info.Passes)
			{
				Json D{{"id", P.Id}, {"name", P.Name}, {"type", P.Type == RenderGraphPassType::Raster ? "raster" : "compute"}, {"submit_before_execution", P.Parameters.SubmitBeforeExecution}};
				auto Edges = [](const auto& Resources, const char* Kind, auto Id) {
					Json A = Json::array();
					for (const auto& R : Resources) A.push_back(Json{{"id", Id(R)}, {"kind", Kind}, {"version", R.Version}, {"access", R.Access}, {"stage", R.Stage}});
					return A;
				};
				auto TextureId = [](const auto& R) { return R.Texture; };
				auto BufferId = [](const auto& R) { return R.Buffer; };
				D["texture_reads"] = Edges(P.Dependencies.GetTextureReads(), "texture", TextureId);
				D["texture_writes"] = Edges(P.Dependencies.GetTextureWrites(), "texture", TextureId);
				const auto AddRanges = [](Json& Entries, const auto& Accesses)
				{
					for (size_t i = 0; i < Accesses.size(); ++i)
					{
						const auto& Range = Accesses[i].Range;
						Entries[i]["range"] = Json{{"base_mip", Range.BaseMip}, {"mip_count", Range.MipCount}, {"base_layer", Range.BaseLayer}, {"layer_count", Range.LayerCount}, {"aspect", u32(Range.Aspect)}};
					}
				};
				AddRanges(D["texture_reads"], P.Dependencies.GetTextureReads());
				AddRanges(D["texture_writes"], P.Dependencies.GetTextureWrites());
				D["texture_barriers"] = Json::array();
				for (const auto& Barrier : P.TextureBarriers)
				{
					D["texture_barriers"].push_back(Json{{"id", Barrier.Texture}, {"base_mip", Barrier.Range.BaseMip}, {"mip_count", Barrier.Range.MipCount}, {"base_layer", Barrier.Range.BaseLayer}, {"layer_count", Barrier.Range.LayerCount}, {"source_access", Barrier.Writer.Access}, {"source_stage", Barrier.Writer.Stage}, {"destination_access", Barrier.Reader.Access}, {"destination_stage", Barrier.Reader.Stage}});
				}
				D["buffer_reads"] = Edges(P.Dependencies.GetBufferReads(), "buffer", BufferId);
				D["buffer_writes"] = Edges(P.Dependencies.GetBufferWrites(), "buffer", BufferId);
				Result["passes"].push_back(std::move(D));
			}
		}
		return Result;
	}
	std::string Dot(RenderGraph& Graph)
	{
		// Use IDs for DOT identifiers; real names are escaped labels, including spaces/duplicates.
		RenderGraphDebugInformation Info; Graph.GetDebugInformation(Info);
		std::string S = "digraph RenderGraph {\n";
		for (const auto& T : Info.Textures) S += "t" + std::to_string(T.Id) + " [shape=box,label=" + Json(T.DebugName).dump() + "];\n";
		for (const auto& B : Info.Buffers) S += "b" + std::to_string(B.Id) + " [shape=box,label=" + Json(B.DebugName).dump() + "];\n";
		for (const auto& P : Info.Passes)
		{
			std::string Id = "p" + std::to_string(P.Id); S += Id + " [label=" + Json(P.Name).dump() + "];\n";
			for (const auto& R : P.Dependencies.GetTextureReads()) S += "t" + std::to_string(R.Texture) + " -> " + Id + ";\n";
			for (const auto& R : P.Dependencies.GetTextureWrites()) S += Id + " -> t" + std::to_string(R.Texture) + ";\n";
			for (const auto& R : P.Dependencies.GetBufferReads()) S += "b" + std::to_string(R.Buffer) + " -> " + Id + ";\n";
			for (const auto& R : P.Dependencies.GetBufferWrites()) S += Id + " -> b" + std::to_string(R.Buffer) + ";\n";
		}
		return S + "}\n";
	}
	CLI::Result<int> FindResource(RenderGraph& Graph, const Capture& C, int Final)
	{
		if (C.Resource.empty()) return Final;
		RenderGraphDebugInformation Info; Graph.GetDebugInformation(Info);
		const size_t Count = C.IsBuffer ? Info.Buffers.size() : Info.Textures.size();
		if (C.Resource.starts_with('#'))
		{
			CLI_TRY(Id, Number<int>(std::string_view(C.Resource).substr(1)));
			if (Id < 0 || size_t(Id) >= Count)
			{
				return CLI::Invalid("Resource ID out of range: " + C.Resource);
			}
			return Id;
		}
		int Found = -1;
		for (size_t i = 0; i < Count; ++i)
		{
			const auto& Name = C.IsBuffer ? Info.Buffers[i].DebugName : Info.Textures[i].DebugName;
			if (Name == C.Resource) { if (Found != -1) return CLI::Invalid("Ambiguous resource name; use #ID: " + Name); Found = int(i); }
		}
		if (Found == -1)
		{
			return CLI::Invalid("Graph resource does not exist: " + C.Resource + ". Use --list-resources.");
		}
		return Found;
	}

	struct Readback
	{
		Capture Request;
		int Id = -1;
		RenderGraphTextureViewRef View;
		u32 Mip = 0;
		u32 Layer = 0;
		std::string Name;
		TextureDesc2 Texture;
		SPtr<Buffer> Staging;
	};
	// Hard errors fail the command; a bad subresource selector is reported as success=false with the error logged.
	CLI::Result<std::optional<Readback>> AddReadback(RenderGraph& Graph, const Capture& C, int Final)
	{
		Readback R;
		R.Request = C;
		Capture Selection = C;

		if (!C.IsBuffer)
		{
			const size_t Separator = Selection.Resource.rfind('@');
			if (Separator != std::string::npos)
			{
				const std::string_view Suffix(Selection.Resource.data() + Separator + 1, Selection.Resource.size() - Separator - 1);
				const size_t Colon = Suffix.find(':');
				const auto ParseIndex = [](std::string_view Text, u32& Value)
				{
					const auto Parsed = std::from_chars(Text.data(), Text.data() + Text.size(), Value);
					return !Text.empty() && Parsed.ec == std::errc() && Parsed.ptr == Text.data() + Text.size();
				};

				const bool ValidMip = ParseIndex(Suffix.substr(0, Colon), R.Mip);
				const bool ValidLayer = Colon == std::string_view::npos || ParseIndex(Suffix.substr(Colon + 1), R.Layer);
				if (!ValidMip || !ValidLayer)
				{
					Log::Error("Invalid texture capture selector; expected Texture@Mip:Layer");
					return std::optional<Readback>();
				}
				Selection.Resource.resize(Separator);
			}
		}
		CLI_TRY(Id, FindResource(Graph, Selection, Final)); R.Id = Id;
		BufferDesc B{}; B.HostVisible = true; B.CpuAccess = BufferCpuAccess::Read;
		if (C.IsBuffer) { B.Size = Graph.GetBufferDesc(R.Id).Size; R.Name = Graph.GetBufferName(R.Id); }
		else
		{
			const auto Parent = Graph.GetTextureDesc(R.Id);
			if (R.Mip >= Parent.Mips || R.Layer >= TextureUtils::TextureLayerCount(Parent))
			{
				Log::Error("Texture capture mip or layer is out of range: %s", C.Resource.c_str());
				return std::optional<Readback>();
			}

			const auto ViewType = Parent.Type == TextureType::Texture3D ? TextureType::Texture3D : (Parent.Type == TextureType::Texture1D || Parent.Type == TextureType::Texture1DArray ? TextureType::Texture1D : TextureType::Texture2D);
			const auto Aspect = TextureFormatGetInfo(Parent.Format).HasDepth ? TextureBindingFlags::AspectDepth : TextureBindingFlags::AspectColour;
			R.View = Graph.CreateTextureView(R.Id, { .ViewType = ViewType, .BaseMip = R.Mip, .MipCount = 1, .BaseLayer = R.Layer, .LayerCount = 1, .Aspect = Aspect });
			R.Texture = Graph.GetTextureDesc(R.View);
			R.Name = Graph.GetTextureName(R.Id);
			if (R.Texture.Samples != 1)
			{
				return CLI::Invalid("Multisampled readback requires resolve.");
			}
			B.Size = ImageUtils::ImageCalcByteSizeForMip(R.Texture.Width, R.Texture.Height, R.Texture.Depth, 0, R.Texture.Format);
			if (R.Texture.Format == TextureFormat::Depth32FStencil8) B.Size = u64(R.Texture.Width) * R.Texture.Height * R.Texture.Depth * 4;
			if (R.Texture.Format == TextureFormat::Depth24 || R.Texture.Format == TextureFormat::Depth24Stencil8) B.Size = u64(R.Texture.Width) * R.Texture.Height * R.Texture.Depth * 4;
			if (C.File.extension() != ".bin" && (R.Texture.Depth != 1 || TextureFormatGetInfo(R.Texture.Format).HasCompression))
			{
				return CLI::Invalid("Use .bin for compressed or 3D textures.");
			}
		}
		if (B.Size == 0 || B.Size > 1024ull * 1024 * 1024)
		{
			return CLI::Invalid("Readback size must be between 1 byte and 1 GiB.");
		}
		R.Staging = SPtr<Buffer>(Graph.Device->CreateBuffer(B, nullptr), [D = Graph.Device](Buffer* P) { D->DestroyBuffer(P); delete P; });
		RenderPassDependencies Deps(Graph.Allocator);
		if (C.IsBuffer) Deps.ReadBuffer(R.Id, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
		else Deps.Read(R.View, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
		const auto StagingId = Graph.RegisterExternalBuffer(R.Staging.get(), ("CLI Staging " + R.Name).c_str());
		Deps.WriteBuffer(StagingId, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
		Graph.AddPass(("CLI Readback " + R.Name).c_str(), RenderGraphPassType::Compute, {}, Deps, [R](RenderGraphContext& Context) {
			if (R.Request.IsBuffer) Context.CommandBuffer->CopyBuffer(Context.GetRenderGraphBuffer(R.Id).get(), R.Staging.get(), 0, 0, R.Staging->GetDesc().Size);
			else
			{
				auto T = Context.GetRenderGraphTextureView(R.View);
				const auto Aspect = TextureFormatGetInfo(R.Texture.Format).HasDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
				Context.CommandBuffer->CopyImageToBuffer(T->GetTexture(), R.Staging.get(), {}, {(int)R.Texture.Width, (int)R.Texture.Height, (int)R.Texture.Depth}, 0, Aspect, T->GetDesc());
			}
		});
		return R;
	}
	template<class T> T Load(const u8* P) { T V; std::memcpy(&V, P, sizeof V); return V; }
	float Half(const u8* P) { Float16 H; H.u = Load<u16>(P); return Float16to32(H).f; }
	float SmallFloat(u32 V, int Mantissa)
	{
		const u32 E = V >> Mantissa, M = V & ((1u << Mantissa) - 1);
		if (E == 31) return M ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
		return std::ldexp(E == 0 ? float(M) : float((1u << Mantissa) + M), (E == 0 ? -14 : int(E) - 15) - Mantissa);
	}
	CLI::Result<std::vector<float>> Decode(const Readback& R, const u8* P)
	{
		const auto F = R.Texture.Format; const auto Info = TextureFormatGetInfo(F);
		std::vector<float> Pixels(size_t(R.Texture.Width) * R.Texture.Height * 4, 0);
		const size_t Stride = F == TextureFormat::Depth32FStencil8 || F == TextureFormat::Depth24 || F == TextureFormat::Depth24Stencil8 ? 4 : Info.BitsPerPixel / 8;
		for (size_t i = 0; i < Pixels.size() / 4; ++i, P += Stride)
		{
			float* V = Pixels.data() + i * 4; V[3] = 1;
			switch (F)
			{
			case TextureFormat::R8: case TextureFormat::RG8: case TextureFormat::RGB8: case TextureFormat::RGBA8:
			case TextureFormat::R8SRGB: case TextureFormat::RG8SRGB: case TextureFormat::RGB8SRGB: case TextureFormat::RGBA8SRGB:
			case TextureFormat::BGRA8: case TextureFormat::BGRA8SRGB:
				for (int c = 0; c < Info.NumChannels; ++c) V[c] = P[c] / 255.0f;
				if (F == TextureFormat::BGRA8 || F == TextureFormat::BGRA8SRGB) std::swap(V[0], V[2]);
				break;
			case TextureFormat::R16: case TextureFormat::RG16: case TextureFormat::RGB16: case TextureFormat::RGBA16:
				for (int c = 0; c < Info.NumChannels; ++c) V[c] = Load<u16>(P + c * 2) / 65535.0f; break;
			case TextureFormat::R16F: case TextureFormat::RG16F: case TextureFormat::RGB16F: case TextureFormat::RGBA16F:
				for (int c = 0; c < Info.NumChannels; ++c) V[c] = Half(P + c * 2); break;
			case TextureFormat::R32F: case TextureFormat::RG32F: case TextureFormat::RGB32F: case TextureFormat::RGBA32F:
				for (int c = 0; c < Info.NumChannels; ++c) V[c] = Load<float>(P + c * 4); break;
			case TextureFormat::R11G11B10F:
			{
				u32 V32 = Load<u32>(P); V[0] = SmallFloat(V32 & 2047, 6); V[1] = SmallFloat((V32 >> 11) & 2047, 6); V[2] = SmallFloat(V32 >> 22, 5); break;
			}
			case TextureFormat::Depth32F: case TextureFormat::Depth32FStencil8: V[0] = Load<float>(P); break;
			case TextureFormat::Depth16: V[0] = Load<u16>(P) / 65535.0f; break;
			case TextureFormat::Depth24: case TextureFormat::Depth24Stencil8: V[0] = (Load<u32>(P) & 0xFFFFFF) / 16777215.0f; break;
			case TextureFormat::R8UInt: V[0] = P[0]; break;
			case TextureFormat::R32UInt: V[0] = float(Load<u32>(P)); break;
			case TextureFormat::RG32UInt: V[0] = float(Load<u32>(P)); V[1] = float(Load<u32>(P + 4)); break;
			default: return CLI::Invalid("Unsupported image conversion; use .bin for " + std::string(Info.FriendlyName));
			}
			if (Info.NumChannels == 1 || Info.HasDepth) V[1] = V[2] = V[0];
		}
		return Pixels;
	}
	CLI::Result<> CheckDestination(const Path& File, bool Overwrite)
	{
		CLI_TRY(Exists, CLI::FS::Exists(File));
		if (Exists)
		{
			CLI_TRY(IsFile, CLI::FS::IsRegularFile(File));
			if (!Overwrite || !IsFile)
			{
				return CLI::Invalid("Output already exists; use --overwrite: " + File.string());
			}
		}

		CLI_TRY(TemporaryExists, CLI::FS::Exists(Path(File.string() + ".rendering")));
		if (TemporaryExists)
		{
			return CLI::Invalid("Temporary output already exists: " + File.string() + ".rendering");
		}
		return {};
	}

	CLI::Result<> WriteFile(const Path& File, bool Overwrite, const std::function<CLI::Result<>(const Path&)>& Writer)
	{
		CLI_CHECK(CheckDestination(File, Overwrite));
		CLI_CHECK(CLI::FS::CreateDirectories(File.parent_path()));
		const Path Temporary(File.string() + ".rendering");
		CLI::FileCleanup Cleanup{Temporary};
		CLI_CHECK(Writer(Temporary));
		CLI_TRY(IsFile, CLI::FS::IsRegularFile(Temporary));
		CLI_TRY(Size, CLI::FS::FileSize(Temporary));
		if (!IsFile || Size == 0)
		{
			return CLI::Failed("Empty capture output.");
		}
#ifdef _WIN32
		if (!MoveFileExW(Temporary.c_str(), File.c_str(), MOVEFILE_WRITE_THROUGH | (Overwrite ? MOVEFILE_REPLACE_EXISTING : 0)))
		{
			return CLI::Failed("Cannot commit capture output: " + File.string());
		}
#else
		CLI_TRY(Exists, CLI::FS::Exists(File));
		if (!Overwrite && Exists)
		{
			return CLI::Failed("Output appeared during capture.");
		}
		CLI_CHECK(CLI::FS::Rename(Temporary, File));
#endif
		return {};
	}

	CLI::Result<> WriteText(const Path& File, const std::string& Text, bool Overwrite)
	{
		return WriteFile(File, Overwrite, [&](const Path& P) -> CLI::Result<>
		{
			std::ofstream S(P, std::ios::binary);
			S << Text;
			S.flush();
			if (!S)
			{
				return CLI::Failed("Cannot write " + P.string());
			}
			S.close();
			if (S.fail())
			{
				return CLI::Failed("Cannot close " + P.string());
			}
			return {};
		});
	}

	CLI::Result<Json> SaveReadback(const Readback& R, SPtr<DeviceVulkan> Device, bool Overwrite)
	{
		const size_t Bytes = size_t(R.Staging->GetDesc().Size);
		std::vector<u8> Data(Bytes);
		void* Mapped = Device->MapBuffer(R.Staging.get());
		VkResult Invalidated = vmaInvalidateAllocation(Device->_Allocator, static_cast<BufferVulkan*>(R.Staging.get())->_Allocation, 0, Bytes);
		if (Invalidated != VK_SUCCESS) { Device->UnmapBuffer(R.Staging.get()); return CLI::Failed("Cannot invalidate readback memory."); }
		std::memcpy(Data.data(), Mapped, Bytes); Device->UnmapBuffer(R.Staging.get());
		const std::string Ext = R.Request.File.extension().string();
		CLI_CHECK(WriteFile(R.Request.File, Overwrite, [&](const Path& P) -> CLI::Result<> {
			if (R.Request.IsBuffer || Ext == ".bin")
			{
				std::ofstream S(P, std::ios::binary); S.write(reinterpret_cast<char*>(Data.data()), Data.size()); S.flush(); if (!S) return CLI::Failed("Cannot write raw readback."); S.close(); if (S.fail()) return CLI::Failed("Cannot close raw readback."); return {};
			}
			CLI_TRY(Pixels, Decode(R, Data.data()));
			if (Ext == ".exr")
			{
				const char* Error = nullptr;
				if (SaveEXR(Pixels.data(), R.Texture.Width, R.Texture.Height, 4, 0, P.string().c_str(), &Error) != TINYEXR_SUCCESS)
				{
					std::string Message = Error ? Error : "EXR encoding failed"; if (Error) FreeEXRErrorMessage(Error); return CLI::Failed(Message);
				}
			}
			else
			{
				std::vector<u8> Pixels8(Pixels.size());
				for (size_t i = 0; i < Pixels.size(); ++i) Pixels8[i] = u8(std::round(std::clamp(std::isfinite(Pixels[i]) ? Pixels[i] : 0.0f, 0.0f, 1.0f) * 255));
				if (!stbi_write_png(P.string().c_str(), R.Texture.Width, R.Texture.Height, 4, Pixels8.data(), R.Texture.Width * 4))
				{
					return CLI::Failed("PNG encoding failed.");
				}
			}
			return {};
		}));
		CLI_TRY(FileSize, CLI::FS::FileSize(R.Request.File));
		Json Report{{"resource", R.Name}, {"id", R.Id}, {"kind", R.Request.IsBuffer ? "buffer" : "texture"}, {"path", R.Request.File.generic_string()}, {"file_bytes", FileSize}, {"readback_bytes", Bytes}};
		if (!R.Request.IsBuffer) { Report["texture"] = TextureDescription(R.Texture); Report["mip"] = R.Mip; Report["layer"] = R.Layer; Report["encoding"] = Ext == ".bin" ? "raw GPU format, selected mip/layer" : Ext == ".png" ? "channels clamped to [0,1], source encoding retained" : "float channels, source encoding retained"; }
		return Report;
	}

	CLI::Result<> ResolvePaths(Options& O, const char* Executable)
	{
		if (O.Project.empty()) { CLI_TRY(Current, CLI::FS::CurrentPath()); O.Project = std::move(Current); }
		CLI_TRY(Project, CLI::FS::Canonical(O.Project)); O.Project = std::move(Project);
		CLI_TRY(ProjectExists, CLI::FS::IsDirectory(O.Project));
		if (!ProjectExists)
		{
			return CLI::Invalid("Project directory does not exist.");
		}
		if (O.Level.empty())
		{
			return CLI::Invalid("render requires a .clvl level path.");
		}
		if (O.Level.is_relative()) O.Level = O.Project / (*O.Level.begin() == "Data" ? O.Level : Path("Data") / O.Level);
		CLI_TRY(Level, CLI::FS::Canonical(O.Level)); O.Level = std::move(Level);
		CLI_TRY(LevelExists, CLI::FS::IsRegularFile(O.Level));
		if (O.Level.extension() != ".clvl" || !LevelExists)
		{
			return CLI::Invalid("Level must be an existing .clvl file.");
		}

		if (O.Runtime.empty())
		{
#ifdef _WIN32
			std::vector<wchar_t> Buffer(32768);
			const DWORD N = GetModuleFileNameW(nullptr, Buffer.data(), DWORD(Buffer.size()));
			if (N == 0 || N == Buffer.size())
			{
				return CLI::Failed("Cannot find executable directory.");
			}
			O.Runtime = Path(Buffer.data()).parent_path();
#else
			CLI_TRY(AbsoluteExecutable, CLI::FS::Absolute(Executable));
			O.Runtime = AbsoluteExecutable.parent_path();
#endif
		}
		CLI_TRY(Runtime, CLI::FS::Canonical(O.Runtime)); O.Runtime = std::move(Runtime);
		CLI_TRY(HasShaders, CLI::FS::IsDirectory(O.Runtime / "PrecompiledShaders"));
		if (!HasShaders)
		{
			return CLI::Invalid("Runtime directory must contain PrecompiledShaders/.");
		}
		if (!O.DebugFile.empty()) { CLI_TRY(Debug, CLI::FS::Absolute(O.DebugFile)); O.DebugFile = Debug.lexically_normal(); }
		if (!O.FrameEvents.empty()) { CLI_TRY(Events, CLI::FS::Absolute(O.FrameEvents)); O.FrameEvents = Events.lexically_normal(); }

		auto PathKey = [](const Path& P)
		{
			std::error_code Error;
			const Path Canonical = std::filesystem::weakly_canonical(P, Error);
			auto Key = (Error ? P : Canonical).generic_wstring();
#ifdef _WIN32
			std::transform(Key.begin(), Key.end(), Key.begin(), [](wchar_t C) { return std::towlower(C); });
#endif
			return Key;
		};

		CLI_TRY(ProjectFile, CLI::FS::Canonical(O.Project / "Project.json"));
		std::set<std::wstring> Destinations;
		auto Destination = [&](Path& P) -> CLI::Result<>
		{
			CLI_TRY(Canonical, CLI::FS::Canonical(P)); P = std::move(Canonical);
			CLI_CHECK(CheckDestination(P, O.Overwrite));
			const auto Key = PathKey(P);
			if (!Destinations.insert(Key).second)
			{
				return CLI::Invalid("Output paths must be distinct.");
			}
			if (Key == PathKey(O.Level) || (!O.DebugFile.empty() && Key == PathKey(O.DebugFile)) || (!O.FrameEvents.empty() && Key == PathKey(O.FrameEvents)) || Key == PathKey(ProjectFile))
			{
				return CLI::Invalid("Output cannot replace an input file.");
			}
			return {};
		};

		for (auto& C : O.Captures)
		{
			CLI_CHECK(Destination(C.File));
			const auto E = C.File.extension();
			if (!C.IsBuffer && E != ".png" && E != ".exr" && E != ".bin")
			{
				return CLI::Invalid("Texture captures require .png, .exr or .bin.");
			}
		}

		if (!O.GraphJson.empty()) CLI_CHECK(Destination(O.GraphJson));
		if (!O.GraphDot.empty()) CLI_CHECK(Destination(O.GraphDot));
		if (!O.ProfileJson.empty()) CLI_CHECK(Destination(O.ProfileJson));
		return {};
	}
	CLI::Result<> ValidateOptions(const Options& O)
	{
		if (O.Renderer != "deferred" && O.Renderer != "path-traced")
		{
			return CLI::Invalid("Renderer must be deferred or path-traced.");
		}
		if (O.Size.X < 1 || O.Size.Y < 1 || O.Size.X > 8192 || O.Size.Y > 8192 || u64(O.Size.X) * O.Size.Y > 16777216)
		{
			return CLI::Invalid("Invalid capture size.");
		}
		if (O.Warmup < 0 || O.Warmup > 65536 || O.Frames < 1 || O.Frames > 65536 || O.Steps < 0 || O.Steps > 65536 || O.Delta <= 0 || O.Delta > 1)
		{
			return CLI::Invalid("Invalid frame counts or timestep.");
		}
		if (O.Fov <= 0 || O.Fov >= 179 || O.Near <= 0 || O.Far <= O.Near)
		{
			return CLI::Invalid("Invalid camera projection.");
		}
		auto Bounded = [](Vector3 V) { return std::abs(V.X) <= 1e9f && std::abs(V.Y) <= 1e9f && std::abs(V.Z) <= 1e9f; };
		if (!Bounded(O.Position) || !Bounded(O.Position + O.CameraStep * float(O.Frames)) || (O.HasTarget && !Bounded(O.Target)))
		{
			return CLI::Invalid("Camera coordinates must be within +/-1e9.");
		}
		if (!O.HasTarget && std::abs(std::cos(std::fmod(O.Rotation.X, 360.0f) * float(Math::Pi) / 180.0f)) < 0.00001f)
		{
			return CLI::Invalid("Camera direction must not be parallel to camera up.");
		}
		if (O.HasTarget && O.HasRotation)
		{
			return CLI::Invalid("Choose --look-at or --rotation.");
		}
		if (O.HasTarget && (O.Position.Distance(O.Target) < 0.000001f || std::abs((O.Target - O.Position).Normalized().Y) > 0.99999f))
		{
			return CLI::Invalid("Look-at needs a distinct target and a direction not parallel to camera up.");
		}
		const std::vector<std::string> Overlays = OverlayNames();
		for (const auto& N : O.Overlays)
		{
			if (std::find(Overlays.begin(), Overlays.end(), N) == Overlays.end())
			{
				return CLI::Invalid("Unknown overlay: " + N);
			}
		}
		if (O.Captures.empty() && !O.InspectGraph && !O.ListResources && O.GraphJson.empty() && O.GraphDot.empty() && !O.Profile)
		{
			return CLI::Invalid("Request --output, --capture, --dump-buffer, graph inspection or --profile.");
		}
		return {};
	}
	CLI::Result<Json> Render(Options O, const char* Executable)
	{
		CLI_CHECK(ValidateOptions(O)); CLI_CHECK(ResolvePaths(O, Executable));
		Json Primitives = Json::array();
		if (!O.DebugFile.empty()) { CLI_TRY(Parsed, ReadJson(O.DebugFile)); Primitives = std::move(Parsed); }

		std::vector<HFrameEvent> Events;
		if (!O.FrameEvents.empty())
		{
			CLI_TRY(EventsJson, ReadJson(O.FrameEvents));
			if (!EventsJson.is_array())
			{
				Log::Error("Frame events must be a JSON array");
				return Json{{"success", false}};
			}
			CLI_TRY(Parsed, ParseFrameEvents(EventsJson));
			Events = std::move(Parsed);
		}

		if (!Primitives.is_array() || Primitives.size() > 10000)
		{
			return CLI::Invalid("Debug file must contain an array of at most 10000 primitives.");
		}
		RenderView Check; CLI_CHECK(ApplySettings(Check, O.Settings)); CLI_CHECK(ValidateSettings(Check));
		if (int(O.Size.X * Check.DeferredSettings.RenderResolution) < 1 || int(O.Size.Y * Check.DeferredSettings.RenderResolution) < 1)
		{
			return CLI::Invalid("RenderResolution produces an empty internal viewport.");
		}
		if (O.Renderer == "path-traced" && Check.DeferredSettings.VisualisationMode != EDeferredRenderVisualisationMode::Final)
		{
			return CLI::Invalid("Path tracing supports Final view; use resource captures for intermediate data.");
		}
		std::srand(O.Seed); CLI_CHECK(SetCVars(O.CVars));
		CLI_TRY(PreviousDirectory, CLI::FS::CurrentPath());
		WorkingDirectory Cwd{PreviousDirectory}; CLI_CHECK(CLI::FS::SetCurrentPath(O.Runtime));
		InstanceVulkan Instance; auto Device = Instance.CreateDevice();
		if (!Device->SupportsRayTracing())
		{
			return CLI::Failed("This renderer currently requires Vulkan ray tracing; r.RayTracing must be true.");
		}
		// The project as the editor and the game load it: rendering, collision, decal layers. Checked
		// first, as LoadProject ends the process on a file it can't use.
		CLI_TRY(ProjectJson, ReadJson(O.Project / "Project.json"));
		if (!ProjectJson.is_object() || ProjectJson.value("Version", 0) != EngineProject::DataVersion)
		{
			return CLI::Invalid("Project.json is not a project of this engine version.");
		}
		const std::unique_ptr<EngineProject> ProjectOwner(EngineProject::LoadProject(O.Project.string()));
		EngineProject& Project = *ProjectOwner;
		struct ProjectScope { EngineProject* Previous; ~ProjectScope() { GCurrentProject = Previous; } } ProjectGuard{GCurrentProject};
		GCurrentProject = &Project;
		AssetSystem::Get().DataPath = Project.DataPath; AssetSystem::Get().SourceDataPath = (O.Project / "DataSrc").string();
		EngineWorld World(Device, false); Project.World = &World;
		World.WorldType = O.Steps > 0 ? EWorldType::Game : EWorldType::Editor;
		RenderGraph Graph(Device, World.SceneGPU);
		DeferredRenderContext Context(Device);
		PathTracingRenderContext PathContext(Device);
		std::vector<Readback> Readbacks;
		std::unordered_map<std::string, SPtr<Mesh2>> DebugMeshes;
		std::unordered_map<u64, HStableThingId> SpawnedThings;
		std::shared_ptr<HLevelLoad> LoadingLevel;
		WaitOnExit Drain{Device, World};
		std::unique_ptr<HLevel> Level(World.LoadLevelCLVL(O.Level.string().c_str()));
		if (!Level)
		{
			return CLI::Failed("Level loading failed.");
		}
		World.AddLevel(Level.get());
		std::unique_ptr<HWorldTiles> Tiles; // those around the camera
		if (!Level->TileLayers.empty())
		{
			if (O.BakeLighting || O.BakeLightmaps || O.LightmapLayout)
				return CLI::Failed("Baking a level made of tiles isn't supported yet.");
			if (O.BakeWater)
				return CLI::Failed("Bake water in the level its things are put from, or in the editor: a level made of tiles isn't written here.");
			if (O.CaptureFoliage)
				return CLI::Failed("Capture the ground in the level its things are put from, or in the editor: a level made of tiles isn't written here.");
			Tiles = MakeWorldTiles(World, O.Level.string(), *Level);
			Tiles->LoadNow(O.Position);
		}
		Json LightmapReport;
		if (O.LightmapLayout)
		{
			const HLightmapLayout Layout = BuildLightmapLayout(World, Level->Lightmaps);
			ApplyLightmapLayout(World, Layout);
			Json Instances = Json::array();
			for (const HLightmapInstanceLayout& Entry : Layout.Instances)
				Instances.push_back(Json{{"guid", std::to_string(Entry.ThingGuid)}, {"atlas", Entry.Atlas}, {"x", Entry.X}, {"y", Entry.Y}, {"size", Entry.Size},
					{"surface_area", Entry.SurfaceArea}, {"texels_per_metre", Entry.TexelsPerMetre}});
			LightmapReport = Json{{"settings", {{"texels_per_metre", Level->Lightmaps.TexelsPerMetre}, {"atlas_size", Level->Lightmaps.AtlasSize}, {"padding", Level->Lightmaps.Padding}}},
				{"atlas_size", Layout.AtlasSize}, {"atlas_occupancy", Layout.AtlasOccupancy}, {"instances", std::move(Instances)}, {"warnings", Layout.Warnings}};
		}
		Camera Camera; Camera.Pos = O.Position; Camera.Rot = {std::fmod(O.Rotation.X, 360.0f), std::fmod(O.Rotation.Y, 360.0f), std::fmod(O.Rotation.Z, 360.0f)};
		if (O.HasTarget) Camera.SetTarget(O.Target);
		Camera.Perspective(O.Fov, float(O.Size.X) / O.Size.Y, O.Near, O.Far); Camera.Update();
		World.MainView.CameraCur = World.MainView.CameraPrev = Camera;
		World.MainView.OutputSize = World.MainView.RenderSize = O.Size;
		World.UpdateViewEffects(); CLI_CHECK(ApplySettings(World.MainView, O.Settings)); CLI_CHECK(ValidateSettings(World.MainView));
		World.MainView.UI = nullptr;
		World.SceneGPU->Sky = World.MainView.EffectsSettings.Sky; World.SceneGPU->VolumetricFog = World.MainView.EffectsSettings.VolumetricFog;
		for (int Step = 0; Step < O.Steps; ++Step) { World.Update(O.Delta); World.PostUpdate(); }
		Json BakeReport;
		if (O.BakeLighting || O.BakeLightmaps)
		{
			// One bake of everything asked for, as the editor runs it.
			HLightingBakeRequest Request;
			Request.Content = (O.BakeLightmaps ? ELightingBakeContent::Lightmaps : ELightingBakeContent::None) |
				(O.BakeLighting ? ELightingBakeContent::ProbesAndCaptures : ELightingBakeContent::None);
			if (!O.BakeContent.empty())
			{
				Request.Content = ELightingBakeContent::None;
				if (O.BakeContent.find("volumes") != std::string::npos) Request.Content = Request.Content | ELightingBakeContent::IrradianceVolumes;
				if (O.BakeContent.find("captures") != std::string::npos) Request.Content = Request.Content | ELightingBakeContent::ReflectionCaptures;
				if (O.BakeContent.find("lightmaps") != std::string::npos) Request.Content = Request.Content | ELightingBakeContent::Lightmaps;
			}
			Request.Lightmaps = Level->Lightmaps;
			CLI_CHECK(ApplyLightmapSettings(Request.Lightmaps, O.Settings));
			Level->LightingData = EnsureLevelLightingDataAsset(AssetSystem::Get(), O.Level.string().c_str(), Level->LightingData);
			Request.LightingData = Level->LightingData;
			std::string Error;
			const auto BakeStart = std::chrono::steady_clock::now();
			const bool Baked = World.BakeLighting(Request, &Error);
			const double Seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - BakeStart).count();
			if (!Baked)
			{
				return CLI::Failed("Lighting bake failed: " + Error);
			}
			const LightingBakeSystem& Bake = World.LightingBake;
			const HLevelLightingData& BakedData = *Level->LightingData.Get();
			const HLightmapSettings& BakeSettings = Bake.GetLightmapSettings();
			Json Atlases = Json::array();
			for (const HLightmapAtlasData& Atlas : BakedData.Lightmaps.Atlases)
				Atlases.push_back(Json{{"atlas_size", Atlas.AtlasSize}, {"texture_size", {Atlas.Coefficients.Width, Atlas.Coefficients.Height}}, {"bytes", Atlas.Coefficients.Pixels.Size()}});
			BakeReport = Json{{"settings", {{"samples_per_texel", BakeSettings.SamplesPerTexel}, {"bounces", BakeSettings.Bounces}, {"atlas_size", BakeSettings.AtlasSize},
					{"texels_per_metre", BakeSettings.TexelsPerMetre}, {"denoise", BakeSettings.Denoise}, {"indirect_clamp", BakeSettings.IndirectClamp}}},
				{"seconds", Seconds}, {"instances", BakedData.Lightmaps.Instances.size()}, {"atlases", std::move(Atlases)},
				{"irradiance_volumes", BakedData.IrradianceVolumes.size()}, {"reflection_captures", BakedData.ReflectionCaptures.size()},
				{"saved", Bake.LastBakeSaved()}, {"lighting_data", Level->LightingData.Path}, {"warnings", Bake.GetLayout().Warnings}};
		}
		Json FoliageReport = Json::array(), WaterReport = Json::array();
		bool bLevelChanged = false; // a thing points at another map
		if (O.BakeWater)
		{
			for (AThing* Thing : World.AllThings)
			{
				AWater* Water = Reflection::Cast<AWater>(Thing);
				if (Water == nullptr)
					continue;
				const std::string PathBefore = Water->Map.Path, ShapedBefore = Water->ShapedMesh.Path;
				std::string Error;
				if (!World.BakeWaterMap(*Water, O.Level.generic_string(), &Error))
				{
					return CLI::Failed("Baking the water " + Water->Name + " failed: " + Error);
				}
				bLevelChanged |= Water->Map.Path != PathBefore || Water->ShapedMesh.Path != ShapedBefore;
				const HWaterBakeResult& R = World.WaterBake.GetLastResult();
				WaterReport.push_back(Json{{"name", Water->Name}, {"guid", std::to_string(R.WaterGuid)}, {"texel_size", R.TexelSize}, {"tiles", R.Tiles}, {"bytes", R.Bytes},
					{"wet_area", R.WetArea}, {"deepest", R.Deepest}, {"fastest", R.Fastest}, {"highest_wave", R.Highest}, {"level_mismatch", R.Mismatch}, {"source_triangles", R.SourceTriangles}, {"triangles", R.Triangles}, {"river_length", R.Length}, {"triangles_per_km", R.Triangles / std::max(R.Length, 1.0f) * 1000}, {"simulation_seconds", R.SimulationSeconds}, {"seconds", R.Seconds}, {"path", R.Path}});
			}
			World.UpdateRenderStates();
		}
		if (O.CaptureFoliage)
		{
			for (AThing* Thing : World.AllThings)
			{
				AFoliageVolume* Volume = Reflection::Cast<AFoliageVolume>(Thing);
				if (Volume == nullptr)
					continue;
				const std::string PathBefore = Volume->Heightmap.Path;
				std::string Error;
				if (!World.CaptureFoliageGround(*Volume, O.Level.generic_string(), &Error))
				{
					return CLI::Failed("Foliage ground capture of " + Volume->Name + " failed: " + Error);
				}
				bLevelChanged |= Volume->Heightmap.Path != PathBefore;
				const HFoliageCaptureResult& R = World.FoliageCapture.GetLastResult();
				FoliageReport.push_back(Json{{"name", Volume->Name}, {"guid", std::to_string(R.VolumeGuid)}, {"size", {R.Width, R.Height}}, {"coverage", R.Coverage},
					{"min_height", R.MinHeight}, {"max_height", R.MaxHeight}, {"ground_primitives", R.GroundPrimitives}, {"path", R.Path}});
			}
		}
		if (bLevelChanged)
		{
			std::filesystem::path LevelFile = O.Level;
			if (!LevelFile.is_absolute())
				LevelFile = std::filesystem::path(AssetSystem::Get().DataPath) / LevelFile;
			World.SaveWorldLevel(LevelFile.string().c_str(), Level->LightingData, Level.get());
		}
		Json Result{{"success", true}, {"renderer", O.Renderer}, {"level", O.Level.generic_string()}, {"project", O.Project.generic_string()}, {"runtime", O.Runtime.generic_string()}, {"seed", O.Seed}, {"simulation_steps", O.Steps}, {"dt", O.Delta}, {"warmup_frames", O.Warmup}, {"render_frames", O.Frames}, {"captures", Json::array()}};
		if (O.ListThings)
		{
			// World-space placement of what matters to lighting: mesh bounds, lights, volumes, captures.
			Json Things = Json::array();
			for (AThing* Thing : World.AllThings)
			{
				const Vector3 P = Thing->TransGlobal.Position, S = Thing->TransGlobal.Scale;
				if (AMeshInstance* Mesh = Reflection::Cast<AMeshInstance>(Thing))
				{
					if (!Mesh->Mesh.Get()) continue;
					const Box B = Mesh->Mesh->BoundingBox.CalcTransformedBox(Thing->TransGlobal.GetMatrix());
					Things.push_back(Json{{"kind", "mesh"}, {"name", Thing->Name}, {"min", {B.Min.X, B.Min.Y, B.Min.Z}}, {"max", {B.Max.X, B.Max.Y, B.Max.Z}}});
				}
				else if (ALight* Light = Reflection::Cast<ALight>(Thing))
					Things.push_back(Json{{"kind", "light"}, {"name", Thing->Name}, {"position", {P.X, P.Y, P.Z}}, {"range", Light->Range}, {"type", (int)Light->Type}});
				else if (Reflection::Cast<AIrradianceVolume>(Thing) || Reflection::Cast<AReflectionCaptureBox>(Thing))
					Things.push_back(Json{{"kind", Reflection::Cast<AIrradianceVolume>(Thing) ? "volume" : "capture"}, {"name", Thing->Name}, {"guid", (u64)Thing->Guid}, {"position", {P.X, P.Y, P.Z}}, {"extent", {S.X, S.Y, S.Z}}});
			}
			Result["things"] = std::move(Things);
		}
		Result["camera"] = Json{{"position", {Camera.Pos.X, Camera.Pos.Y, Camera.Pos.Z}}, {"rotation", {Camera.Rot.X, Camera.Rot.Y, Camera.Rot.Z}}, {"fov", O.Fov}, {"near", O.Near}, {"far", O.Far}, {"size", {O.Size.X, O.Size.Y}}};
		Result["gpu"] = Json{{"name", Device->_DeviceProperties.properties.deviceName}, {"driver_version", Device->_DeviceProperties.properties.driverVersion}, {"ray_tracing", Device->SupportsRayTracing()}, {"ray_query", Device->SupportsRayQuery()}};
		if (O.HasTarget) Result["camera"]["look_at"] = {O.Target.X, O.Target.Y, O.Target.Z};
		if (O.LightmapLayout) Result["lightmap_layout"] = std::move(LightmapReport);
		if (O.BakeLighting || O.BakeLightmaps) Result["lightmap_bake"] = std::move(BakeReport);
		if (O.CaptureFoliage) Result["foliage_capture"] = std::move(FoliageReport);
		if (O.BakeWater) Result["water_bake"] = std::move(WaterReport);
		Result["camera"]["step"] = {O.CameraStep.X, O.CameraStep.Y, O.CameraStep.Z};

		if (!O.FrameEvents.empty())
		{
			Result["frame_events"] = O.FrameEvents.generic_string();
		}
		PerformanceMeasurements Performance(O.ProfileFrames);
		for (int Frame = 0; Frame < O.Warmup + O.Frames; ++Frame)
		{
			const bool Last = Frame == O.Warmup + O.Frames - 1;
			Timer FrameTimer; FrameTimer.Reset();
			++GFrameNumber; Device->BeginFrame();
			CLI_CHECK(ApplyFrameEvents(World, Events, Frame - O.Warmup, SpawnedThings, LoadingLevel, true));
			World.BeginFrame();
			if (O.Advance && Frame >= O.Warmup) { World.Update(O.Delta); World.PostUpdate(); }
			int Final;
			{
				ProfileMarkerScopedCPU TotalFrame(CpuCounter_Scene_Total);
				World.MainView.CameraPrev = World.MainView.CameraCur;

				if (Frame >= O.Warmup && O.CameraStep != Vector3(0))
				{
					const Vector3 Direction = Camera.Direction();
					Camera.Pos += O.CameraStep;
					Camera.SetTarget(Camera.Pos + Direction);
					Camera.Update();
				}

				ApplyCameraFrameEvents(Camera, Events, Frame - O.Warmup);
				World.MainView.CameraCur = Camera;
				World.UpdateViewEffects(); CLI_CHECK(ApplySettings(World.MainView, O.Settings));
				for (const HFrameEvent& Event : Events)
				{
					if (Event.Frame <= Frame - O.Warmup) CLI_CHECK(ApplySettings(World.MainView, Event.Settings));
				}
				CLI_CHECK(ValidateSettings(World.MainView));
				World.MainView.UI = nullptr; World.SceneGPU->Sky = World.MainView.EffectsSettings.Sky; World.SceneGPU->VolumetricFog = World.MainView.EffectsSettings.VolumetricFog;
				CLI_CHECK(ApplyFrameEvents(World, Events, Frame - O.Warmup, SpawnedThings, LoadingLevel));

				// Flush changed render state without invoking gameplay post-physics ticks.
				for (auto* Thing : World.AllThings) if (Thing->bRenderStateDirty) { Thing->Trans.Update(); Thing->OnUpdateRenderState(); Thing->bRenderStateDirty = false; }
				if (!DrawWorldDebugForCLI(World, O.Overlays, O.Selected))
				{
					return CLI::Invalid("Selected thing GUID does not exist.");
				}
				CLI_CHECK(DrawPrimitives(World, Primitives, DebugMeshes));
				Graph.Clear();
				if (O.Renderer == "deferred")
				{
					PrepareDeferredView(World.MainView); UploadGPUSceneRG(Graph, World.MainView, &Context); Final = RenderDeferred(Graph, World.MainView, Context);
				}
				else
				{
					World.MainView.CameraCurUnjittered = World.MainView.CameraPrevUnjittered = Camera;
					World.MainView.RenderSize = O.Size; UploadGPUSceneRG(Graph, World.MainView, nullptr, true); Final = RenderPathTraced(Graph, World.MainView, PathContext);
					const bool LightingDebug = ConsoleVariableSystem::GetConsoleVariable("r.DebugOverlay.Irradiance")->GetValue<bool>() || ConsoleVariableSystem::GetConsoleVariable("r.DebugOverlay.ReflectionCaptures")->GetValue<bool>();
					if (!World.MainView.DebugRender.Objects.empty() || LightingDebug)
					{
						auto Textures = CreateSceneTextures(Graph, World.MainView, Context.History);
						RenderGBufferPass(Graph, World.MainView, Textures, CullClusters(Graph)); DebugOverlayPass(Graph, World.MainView, Textures, Final);
					}
				}
				Readbacks.clear();

				for (const auto& Request : O.Captures)
				{
					if (const auto Capture = CaptureForFrame(Request, Frame - O.Warmup, Last))
					{
						CLI_TRY(Readback, AddReadback(Graph, *Capture, Final));
						if (!Readback)
						{
							Result["success"] = false;
							return Result;
						}
						Readbacks.push_back(std::move(*Readback));
					}
				}

				RenderGraphExecuteParameters P{}; P.DefaultViewportSize = O.Size;
				auto Execution = Graph.Execute(P);
				// Consume the binary completion semaphore even without presentation; fence waits also
				// make graph pools, command buffers and descriptor sets safe to reuse next frame.
				auto Cmd = Device->CreateCommandBufferShared(); Cmd->Begin(); Cmd->End(); auto Fence = Device->CreateFence(false);
				Device->Submit(Cmd.get(), Fence, 1, &Execution.FinishSemaphore, 0, nullptr); Device->WaitForFence(Fence, UINT64_MAX);
				World.EndFrame();
			}
			const double WallMs = FrameTimer.Elapsed() * 1000;
			if (O.Profile && Frame >= O.Warmup) CLI_CHECK(Performance.Record(*Device, WallMs, Frame, Frame - O.Warmup));
			Device->EndFrame();
			if (Last)
			{
				Result["final_texture"] = Graph.GetTextureName(Final);
				Json Inspection = GraphInspection(Graph, true);
				if (O.InspectGraph) Result["graph"] = Inspection;
				else if (O.ListResources) Result["graph"] = GraphInspection(Graph, false);
				if (!O.GraphJson.empty()) { CLI_CHECK(WriteText(O.GraphJson, Inspection.dump(2), O.Overwrite)); Result["graph_json"] = O.GraphJson.generic_string(); }
				if (!O.GraphDot.empty()) { CLI_CHECK(WriteText(O.GraphDot, Dot(Graph), O.Overwrite)); Result["graph_dot"] = O.GraphDot.generic_string(); }
			}

			for (const auto& Readback : Readbacks)
			{
				CLI_TRY(Saved, SaveReadback(Readback, Device, O.Overwrite));
				Saved["frame"] = Frame - O.Warmup;
				Result["captures"].push_back(std::move(Saved));
			}
		}
		CLI_TRY(DeferredFields, SettingsSchema(reinterpret_cast<const char*>(&World.MainView.DeferredSettings), Reflection::FindStruct<HDeferredRenderSettings>(), "Deferred."));
		Result["effective_settings"] = std::move(DeferredFields);
		CLI_TRY(EffectFields, SettingsSchema(reinterpret_cast<const char*>(&World.MainView.EffectsSettings), Reflection::FindStruct<HEffectsSettings>(), "Effects."));
		for (auto& S : EffectFields) Result["effective_settings"].push_back(std::move(S));
		Result["cvars"] = CVars(); Result["debug_primitives"] = World.MainView.DebugRender.Objects.size(); Result["overlays"] = O.Overlays;
		Result["path_tracing_samples"] = PathContext.Frame;
		if (O.Profile)
		{
			Result["performance"] = Performance.Report(O.Warmup);
			if (!O.ProfileJson.empty())
			{
				Json Run = Result;
				for (const char* Key : {"success", "captures", "graph", "graph_json", "graph_dot", "performance"}) Run.erase(Key);
				CLI_CHECK(WriteText(O.ProfileJson, Json{{"schema_version", 1}, {"run", Run}, {"performance", Result["performance"]}}.dump(2), O.Overwrite));
				Result["profile_json"] = O.ProfileJson.generic_string();
			}
		}
		return Result;
	}
}

// A disengaged result lets the asset-only CLI keep its existing parser and startup.
std::optional<int> Columbus::RunRenderingCLI(int argc, char** argv, const std::string& DefaultProject)
{
	std::string Command;
	for (int i = 1; i < argc; ++i)
		if (std::string_view(argv[i]) == "--cli" && i + 1 < argc && !std::string_view(argv[i + 1]).starts_with('-')) { Command = argv[i + 1]; break; }
	// Also accept options between --cli and its command, as the existing CLI does.
	if (Command.empty()) for (int i = 1; i < argc; ++i) if (std::string_view(argv[i]) == "render" || std::string_view(argv[i]) == "render-schema" || std::string_view(argv[i]) == "cvars") { Command = argv[i]; break; }
	if (Command != "render" && Command != "render-schema" && Command != "cvars") return std::nullopt;
	auto Execute = [&]() -> CLI::Result<Json>
	{
		CLI_TRY(O, Parse(argc, argv, Command));
		if (O.Help) { Help(); return Json(); }
		if (O.Project.empty()) O.Project = DefaultProject;
		if (Command != "render" && !O.Level.empty())
		{
			return CLI::Invalid("A level path requires the render command.");
		}

		Diagnostics Redirect;
		CLI_CHECK(Redirect.Redirect());
		const size_t LogStart = Log::GetData().size();
		InitializeEngine(argc, argv);
		Json Result;
		if (Command == "render") { CLI_TRY(Rendered, Render(std::move(O), argv[0])); Result = std::move(Rendered); }
		else
		{
			CLI_CHECK(SetCVars(O.CVars));
			if (Command == "render-schema") { CLI_TRY(Description, Schema()); Result = std::move(Description); }
			else Result = Json{{"success", true}, {"cvars", CVars()}};
		}

		Result["warnings"] = Json::array(); Result["errors"] = Json::array();
		for (size_t i = LogStart; i < Log::GetData().size(); ++i)
		{
			const auto& M = Log::GetData()[i];
			const std::string Message(M.text.c_str());
			if (M.type == Log::Type_Warning) Result["warnings"].push_back(Message);
			if (M.type == Log::Type_Error || M.type == Log::Type_Fatal) Result["errors"].push_back(Message);
		}

		if (!Result["errors"].empty()) Result["success"] = false;
		return Result;
	};

	auto Result = Execute();
	if (!Result)
	{
		std::fprintf(stderr, "Rendering CLI: %s\n", Result.Failure.Message.c_str());
		return Result.Failure.ExitCode;
	}

	if (Result.Value->is_null()) return 0; // Help was already printed.
	const int ExitCode = Result.Value->contains("success") && !(*Result.Value)["success"].get<bool>() ? 1 : 0;
	std::cout << Result.Value->dump(2) << '\n';
	return std::cout.good() ? ExitCode : 1;
}

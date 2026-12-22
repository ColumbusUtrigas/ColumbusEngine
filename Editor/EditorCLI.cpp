#include "Editor/EditorCLI.h"
#include "Editor/EditorShell.h"
#include "Editor/WorldTileFiles.h"

#include "Core/Core.h"
#include "Core/Serialisation.h"
#include "Core/Asset.h"
#include "Scene/TextureAsset.h"
#include "Audio/AudioAssets.h"
#include "Scene/AssetImport.h"
#include "Scene/AssetIndex.h"
#include "Scene/LightmapUVs.h"
#include "Scene/MeshAsset.h"
#include "Graphics/Mesh.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#define _dup dup
#define _dup2 dup2
#define _close close
#define _fileno fileno
#endif

using namespace Columbus;

namespace
{
	using Json = nlohmann::ordered_json;
	constexpr size_t ArrayPreviewCount = 4;

	enum class CliCommand { Inspect, Reflection, ImportTexture, ImportSound, EditTexture, ImportGltf, EditMesh, GenerateLightmapUVs, ResaveMeshes, Assets };

	struct CliOptions
	{
		CliCommand Command = CliCommand::Inspect;
		std::filesystem::path Project;
		std::filesystem::path Asset;
		std::filesystem::path Output;
		std::string TypeSelector;
		std::string AssetsAction;   // assets: reindex, query, info or sql
		std::string AssetsArgument; // its filter, path or SQL
		std::vector<std::string> Settings;
		bool Full = false;
		bool Force = false;
	};

	void PrintHelp()
	{
		std::puts(
			"Usage: TestGameEditor.exe [--project=<directory>] --cli inspect <asset.cas> [--full]\n"
			"       TestGameEditor.exe --cli reflection [type-name-or-guid]\n"
			"       TestGameEditor.exe [--project=<directory>] --cli import-texture <source> [output.cas]\n"
			"                         [--set Name=Value ...]\n"
			"       TestGameEditor.exe [--project=<directory>] --cli import-sound <source> [output.cas]\n"
			"       TestGameEditor.exe [--project=<directory>] --cli edit-texture <asset.cas>\n"
			"                         --set Name=Value [--set Name=Value ...]\n"
			"       TestGameEditor.exe [--project=<directory>] --cli edit-mesh <asset.cas>\n"
			"                         --set Field.Path=Value [--set ...]\n"
			"       TestGameEditor.exe [--project=<directory>] --cli import-gltf <source.gltf|source.glb> <new-output-folder>\n"
			"       TestGameEditor.exe [--project=<directory>] --cli generate-lightmap-uvs <mesh.cas|folder>\n"
			"                         [--force] [--set LightmapUVResolution=N]\n"
			"       TestGameEditor.exe [--project=<directory>] --cli resave-meshes <mesh.cas|folder>\n"
			"       TestGameEditor.exe [--project=<directory>] --cli assets reindex [--full]\n"
			"       TestGameEditor.exe [--project=<directory>] --cli assets thumbnails\n"
			"       TestGameEditor.exe [--project=<directory>] --cli assets query \"<filter>\"\n"
			"       TestGameEditor.exe [--project=<directory>] --cli assets info <asset>\n"
			"       TestGameEditor.exe [--project=<directory>] --cli assets sql \"<SELECT ...>\"\n"
			"       TestGameEditor.exe --cli --help\n\n"
			"       TestGameEditor.exe --cli render-schema | cvars [--cvar Name=Value ...]\n"
			"       TestGameEditor.exe [--project=<directory>] --cli render <level.clvl>\n"
			"                         --output <image.png|image.exr> [--renderer deferred|path-traced]\n"
			"                         Use --cli render --help for capture, graph and debug options.\n"
			"       TestGameEditor.exe [--project=<directory>] --cli world init|put|query|check|retile <level.clvl>\n"
			"                         Levels made of tiles. Use --cli world --help.\n\n"
			"An editor built with a default project (such as one made by Tools/NewGame.cmake) uses\n"
			"it when there is no --project: below, \"the working directory\" then means that project.\n\n"
			"Inspect a binary reflected asset without starting the editor or loading dependencies.\n"
			"With --project, relative asset paths are relative to its Data directory;\n"
			"a leading Data/ is also accepted. Without --project, paths are relative to\n"
			"the working directory, with Data/ used as a fallback. Absolute paths work too.\n\n"
			"Writes JSON to stdout and engine diagnostics to stderr. Arrays show their\n"
			"first four elements; --full shows every element. Blobs show their byte size.\n"
			"Properties use the current reflected schema; defaulted_fields and\n"
			"unrecognized_fields describe differences in the stored top-level fields.\n"
			"reflection dumps all registered structs and enums, or one selected by exact\n"
			"name or GUID. It includes inherited fields, metadata, array element types,\n"
			"reference targets and enum values, and does not require a project or asset.\n"
			"\nimport-texture uses the editor's image importer, automatic settings and cooker.\n"
			"The project defaults to the working directory. Relative sources use DataSrc/\n"
			"and outputs use Data/; either prefix may be included. The default output mirrors\n"
			"the source path under DataSrc with a .cas extension (external sources use their\n"
			"filename). Outputs must be inside Data/ and existing files are never overwritten.\n"
			"Override TextureImportSettings with repeated --set, e.g. --set Compression=BC7\n"
			"--set ColourSpace=SRGB --set MipGen=Default --set AddressMode=Repeat --set MaxSize=1024.\n"
			"Use --cli reflection Columbus::TextureImportSettings for available properties\n"
			"and enum values. Enum names may be qualified or short; MaxSize=0 keeps full size.\n"
			"Import progress goes to stderr; stdout contains an inspection of the saved asset.\n"
			"\nimport-sound decodes a .wav (PCM, float or MS ADPCM), .ogg or .mp3 into a Sound\n"
			"asset: 16-bit samples at the source's rate and channels (stereo at most). Sources\n"
			"and outputs follow import-texture; stdout contains an inspection of the saved asset.\n"
			"\nedit-texture changes the same settings on an existing Texture2 .cas asset.\n"
			"Paths follow inspect. It recooks from embedded source pixels, without needing\n"
			"the original image, and preserves settings not mentioned in --set. AddressMode\n"
			"and MinResidentSize (streaming) alone do not recook pixels. The new file is verified before replacing the old\n"
			"one; failed edits preserve the original. Stdout contains the updated inspection.\n"
			"\nimport-gltf uses DataSrc/ for relative sources and Data/ for relative output\n"
			"folders, with the project defaulting to the working directory. The destination\n"
			"must be a new folder inside Data/. It imports meshes, materials, textures and\n"
			"a .clvl, plus supported skeletons/animations. Progress goes to stderr; stdout\n"
			"reports success, saved files, warnings and errors. Failed imports can leave\n"
			"partial output in the new folder and return exit code 1. No --set options yet.\n"
			"\nedit-mesh edits reflected, visible, writable Mesh2 settings in a .cas. Examples:\n"
			"--set FoliageGround=true --set CastShadows=false --set DefaultCollisionSettings.Shape.Type=Box\n"
			"--set DefaultCollisionSettings.Shape.Size.X=2 --set DefaultCollisionSettings.Friction=0.8.\n"
			"Booleans use true/false, floats must be finite, and enums use reflected short or\n"
			"qualified names. Vector and transform components are edited individually.\n"
			"Use reflection Columbus::Mesh2 to discover settings. Index existing arrays with\n"
			"Sockets[0].Name. Use an empty value to clear a string or asset reference.\n"
			"ImportSettings edits change metadata without rebuilding geometry.\n"
			"Geometry and material references are retained. The saved file is verified before\n"
			"replacing the original; stdout contains its inspection. Restart to reload changes.\n"
			"\ngenerate-lightmap-uvs builds lightmap UVs (UV2) for a Mesh2 .cas, or for every\n"
			"Mesh2 .cas under a folder (paths follow inspect). Meshes that already have UV2 are\n"
			"skipped unless --force is given; skinned meshes are always skipped. --set\n"
			"LightmapUVResolution=N (16-4096) stores a new minimum lightmap size on each mesh\n"
			"and regenerates meshes whose value changed. Generation splits vertices along chart\n"
			"seams. Each file is verified before replacing the original. Stdout lists every mesh\n"
			"with its status; the exit code is 1 if any mesh failed.\n"
			"\nresave-meshes stores what a mesh otherwise has to build on every load (clusters, LODs\n"
			"and collision) in a Mesh2 .cas, or in every one under a folder (paths follow inspect;\n"
			". is all of Data/ with --project). Meshes that have all of it are left alone. Each file\n"
			"is verified before replacing the original. Stdout lists every mesh with its status;\n"
			"the exit code is 1 if any mesh failed.\n"
			"\nassets searches the asset index, Intermediate/AssetIndex.db in the project\n"
			"(default: the working directory). It is a disposable SQLite database of facts read\n"
			"from every file under Data/; each command first brings it up to date (only new and\n"
			"changed files are read; progress goes to stderr). reindex --full rebuilds it.\n"
			"query filters: words match the path; type:mesh,texture names types (level, mesh,\n"
			"texture, material, particle, anim or part of a type name); in:Folder takes a folder\n"
			"and those in it; Key>N, Key>=N, Key<N, Key<=N, Key=V, Key!=V and Key:V (V within a\n"
			"text) compare facts, N takes k/m/g suffixes and kb/mb/gb in 1024s, size is the file\n"
			"size; uses:Path and usedby:Path follow direct references; is:unused, is:broken\n"
			"(references a missing file), is:error (unreadable); -term leaves out what it matches.\n"
			"All terms must match, e.g. query \"type:mesh Vertices>1m\" or \"is:unused -in:Old\".\n"
			"Facts are reflected fields outside arrays by dotted path (Source.Width), array\n"
			"element counts summed over enclosing arrays (Primitives.CPU.Vertices), and aliases:\n"
			"Mesh2 Vertices, Triangles; Texture2 Width, Height, Compression; HLevel Things.\n"
			"info lists one asset's facts, what it uses and what uses it (paths follow inspect).\n"
			"thumbnails makes the missing texture thumbnails (the editor makes the others).\n"
			"sql runs one read-only statement on tables assets(id, path, type, size, mtime, error),\n"
			"facts(asset, key, number, text), dependencies(asset, path) and thumbnails, or views\n"
			"asset_facts(path, type, key, number, text) and asset_dependencies(path, uses).\n"
			"Exit codes: 0 success, 1 command failed, 2 invalid arguments.");
	}

	CLI::Result<CliOptions> ParseOptions(int argc, char** argv)
	{
		CliOptions Options;
		std::vector<std::string> Positional;
		for (int Index = 1; Index < argc; ++Index)
		{
			const std::string_view Arg(argv[Index]);
			if (Arg == "--cli")
				continue;
			if (Positional.size() == 2 && Positional[0] == "assets" && Positional[1] == "query")
			{
				Positional.emplace_back(Arg); // the filter, which may start with -term
				continue;
			}
			if (Arg == "--full")
				Options.Full = true;
			else if (Arg == "--force")
				Options.Force = true;
			else if (Arg == "--set" || Arg.starts_with("--set="))
			{
				if (Arg == "--set")
				{
					if (++Index == argc || std::string_view(argv[Index]).starts_with('-'))
					{
						return CLI::Invalid("--set requires Name=Value.");
					}
					Options.Settings.emplace_back(argv[Index]);
				}
				else Options.Settings.emplace_back(Arg.substr(6));
			}
			else if (Arg.starts_with("--project=") || Arg.starts_with("-project="))
			{
				Options.Project = std::string(Arg.substr(Arg.find('=') + 1));
				if (Options.Project.empty())
				{
					return CLI::Invalid("--project requires a directory.");
				}
			}
			else if (Arg == "--project" || Arg == "-project")
			{
				if (++Index == argc || std::string_view(argv[Index]).starts_with('-'))
				{
					return CLI::Invalid("--project requires a directory.");
				}
				Options.Project = argv[Index];
			}
			else if (Arg.starts_with('-'))
			{
				return CLI::Invalid("Unknown CLI option: " + std::string(Arg));
			}
			else
				Positional.emplace_back(Arg);
		}
		if (!Positional.empty() && Positional[0] == "import-texture")
		{
			if (Positional.size() < 2 || Positional.size() > 3 || Positional[1].empty() ||
				(Positional.size() == 3 && Positional[2].empty()) || Options.Full)
			{
				return CLI::Invalid("Expected: --cli import-texture <source> [output.cas] [--set Name=Value ...]");
			}
			Options.Command = CliCommand::ImportTexture;
			Options.Asset = Positional[1];
			if (Positional.size() == 3) Options.Output = Positional[2];
		}
		else if (!Positional.empty() && Positional[0] == "import-sound")
		{
			if (Positional.size() < 2 || Positional.size() > 3 || Positional[1].empty() ||
				(Positional.size() == 3 && Positional[2].empty()) || Options.Full)
			{
				return CLI::Invalid("Expected: --cli import-sound <source> [output.cas]");
			}
			Options.Command = CliCommand::ImportSound;
			Options.Asset = Positional[1];
			if (Positional.size() == 3) Options.Output = Positional[2];
		}
		else if (!Positional.empty() && Positional[0] == "import-gltf")
		{
			if (Positional.size() != 3 || Positional[1].empty() || Positional[2].empty() || Options.Full)
			{
				return CLI::Invalid("Expected: --cli import-gltf <source.gltf|source.glb> <new-output-folder>");
			}
			Options.Command = CliCommand::ImportGltf;
			Options.Asset = Positional[1];
			Options.Output = Positional[2];
		}
		else if (!Positional.empty() && (Positional[0] == "edit-texture" || Positional[0] == "edit-mesh"))
		{
			if (Positional.size() != 2 || Positional[1].empty() || Options.Full || Options.Settings.empty())
			{
				return CLI::Invalid("Expected: --cli " + Positional[0] + " <asset.cas> --set Name=Value [--set Name=Value ...]");
			}
			Options.Command = Positional[0] == "edit-mesh" ? CliCommand::EditMesh : CliCommand::EditTexture;
			Options.Asset = Positional[1];
		}
		else if (!Positional.empty() && Positional[0] == "generate-lightmap-uvs")
		{
			if (Positional.size() != 2 || Positional[1].empty() || Options.Full)
			{
				return CLI::Invalid("Expected: --cli generate-lightmap-uvs <mesh.cas|folder> [--force] [--set LightmapUVResolution=N]");
			}
			Options.Command = CliCommand::GenerateLightmapUVs;
			Options.Asset = Positional[1];
		}
		else if (!Positional.empty() && Positional[0] == "resave-meshes")
		{
			if (Positional.size() != 2 || Positional[1].empty() || Options.Full)
			{
				return CLI::Invalid("Expected: --cli resave-meshes <mesh.cas|folder>");
			}
			Options.Command = CliCommand::ResaveMeshes;
			Options.Asset = Positional[1];
		}
		else if (!Positional.empty() && Positional[0] == "assets")
		{
			const bool bValid = Positional.size() >= 2 &&
				(((Positional[1] == "reindex" || Positional[1] == "thumbnails") && Positional.size() == 2) ||
				((Positional[1] == "query" || Positional[1] == "info" || Positional[1] == "sql") && Positional.size() == 3 && !Positional[2].empty()));
			if (!bValid || (Options.Full && Positional[1] != "reindex"))
			{
				return CLI::Invalid("Expected: --cli assets reindex [--full] | thumbnails | query \"<filter>\" | info <asset> | sql \"<SELECT ...>\"");
			}
			Options.Command = CliCommand::Assets;
			Options.AssetsAction = Positional[1];
			if (Positional.size() == 3) Options.AssetsArgument = Positional[2];
		}
		else if (!Positional.empty() && Positional[0] == "reflection")
		{
			if (Positional.size() > 2 || (Positional.size() == 2 && Positional[1].empty()) || Options.Full)
			{
				return CLI::Invalid("Expected: --cli reflection [type-name-or-guid]");
			}
			Options.Command = CliCommand::Reflection;
			if (Positional.size() == 2) Options.TypeSelector = Positional[1];
		}
		else
		{
			if (Positional.size() != 2 || Positional[0] != "inspect" || Positional[1].empty())
			{
				return CLI::Invalid("Expected a CLI command: inspect, reflection, import-texture, import-sound, edit-texture, import-gltf, edit-mesh, generate-lightmap-uvs, resave-meshes or assets.");
			}
			Options.Asset = Positional[1];
		}
		if (!Options.Settings.empty() && Options.Command != CliCommand::ImportTexture && Options.Command != CliCommand::EditTexture && Options.Command != CliCommand::EditMesh && Options.Command != CliCommand::GenerateLightmapUVs)
		{
			return CLI::Invalid("--set is only supported by import-texture, edit-texture, edit-mesh and generate-lightmap-uvs.");
		}
		if (Options.Force && Options.Command != CliCommand::GenerateLightmapUVs)
		{
			return CLI::Invalid("--force is only supported by generate-lightmap-uvs.");
		}
		return Options;
	}

	CLI::Result<std::filesystem::path> ResolveAssetPath(const CliOptions& Options)
	{
		if (!Options.Project.empty())
		{
			CLI_TRY(ProjectExists, CLI::FS::IsDirectory(Options.Project));
			if (!ProjectExists)
			{
				return CLI::Failed("Project directory does not exist: " + Options.Project.string());
			}
		}

		auto Path = Options.Asset;
		if (Path.is_relative())
		{
			if (!Options.Project.empty())
			{
				Path = Options.Project / (*Path.begin() == "Data" ? Path : std::filesystem::path("Data") / Path);
			}
			else
			{
				CLI_TRY(Exists, CLI::FS::Exists(Path));
				if (!Exists) Path = std::filesystem::path("Data") / Path;
			}
		}

		CLI_TRY(Absolute, CLI::FS::Absolute(Path));
		Path = Absolute.lexically_normal();
		std::string Extension = Path.extension().string();
		std::transform(Extension.begin(), Extension.end(), Extension.begin(), [](unsigned char C) { return (char)std::tolower(C); });
		if (Extension != ".cas")
		{
			return CLI::Failed("Expected a .cas asset.");
		}
		CLI_TRY(Exists, CLI::FS::IsRegularFile(Path));
		if (!Exists)
		{
			return CLI::Failed("Asset file does not exist: " + Path.string());
		}
		return Path;
	}

	// Engine initialization logs through printf. Keep stdout usable as a JSON stream.
	using ScopedDiagnostics = CLI::ScopedDiagnostics;

	const char* FieldKindName(Reflection::FieldType Type)
	{
		using Reflection::FieldType;
		switch (Type)
		{
		case FieldType::Bool: return "bool";
		case FieldType::Int: return "int";
		case FieldType::Float: return "float";
		case FieldType::Array: return "array";
		case FieldType::Blob: return "blob";
		case FieldType::String: return "string";
		case FieldType::Enum: return "enum";
		case FieldType::Struct: return "struct";
		case FieldType::AssetRef: return "asset_ref";
		case FieldType::ThingRef: return "thing_ref";
		}
		return "unknown";
	}

	Json DescribeEnum(const Reflection::Enum& Type)
	{
		Json Values = Json::array();
		for (const auto& Field : Type.Fields)
			Values.push_back(Json{{"name", Field.Name}, {"value", Field.Value}, {"index", Field.Index}});
		return Json{{"kind", "enum"}, {"name", Type.Name}, {"guid", Type.Guid ? Json(Type.Guid) : Json(nullptr)}, {"values", std::move(Values)}};
	}

	Json DescribeField(const Reflection::Field& Field)
	{
		const char* TypeName = Field.Struct ? Field.Struct->Name : (Field.Enum ? Field.Enum->Name : Field.Typename);
		Json Result{
			{"name", Field.Name}, {"kind", FieldKindName(Field.Type)}, {"type_name", TypeName},
			{"type_guid", Field.Typeguid ? Json(Field.Typeguid) : Json(nullptr)},
			{"metadata", Field.Meta ? Field.Meta : ""}
		};
		if (Field.Array)
			Result["element"] = DescribeField(Field.Array->ElementField);
		if (Field.Type == Reflection::FieldType::AssetRef || Field.Type == Reflection::FieldType::ThingRef)
		{
			const auto* Target = Field.Typeguid ? Reflection::FindStructByGuid(Field.Typeguid) : nullptr;
			Result["target_type"] = Target ? Json(Target->Name) : Json(nullptr);
		}
		if (Field.Enum)
			Result["values"] = DescribeEnum(*Field.Enum)["values"];
		return Result;
	}

	Json DescribeStruct(const Reflection::Struct& Type)
	{
		Json Fields = Json::array();
		for (const auto& Field : Type.Fields)
		{
			Json Description = DescribeField(Field);
			Description["inherited"] = std::none_of(Type.LocalFields.begin(), Type.LocalFields.end(), [&](const auto& Local)
			{
				return Local.Offset == Field.Offset && std::strcmp(Local.Name, Field.Name) == 0;
			});
			Fields.push_back(std::move(Description));
		}
		return Json{
			{"kind", "struct"}, {"name", Type.Name}, {"guid", Type.Guid}, {"version", Type.Version},
			{"parent", Type.Parent ? Json{{"name", Type.Parent->Name}, {"guid", Type.Parent->Guid}} : Json(nullptr)},
			{"native_binary", Type.IsNativeBinary}, {"fields", std::move(Fields)}
		};
	}

	CLI::Result<Json> DumpReflection(const std::string& Selector)
	{
		if (!Selector.empty())
		{
			const auto* Struct = Reflection::FindStructByName(Selector.c_str());
			if (!Struct) Struct = Reflection::FindStructByGuid(Selector.c_str());
			if (Struct) return DescribeStruct(*Struct);
			const auto* Enum = Reflection::FindEnumByName(Selector.c_str());
			if (!Enum) Enum = Reflection::FindEnumByGuid(Selector.c_str());
			if (Enum) return DescribeEnum(*Enum);
			return CLI::Failed("No reflected struct or enum matches: " + Selector);
		}

		// Stable ordering makes dumps easy to search and compare across builds.
		auto StructTypes = Reflection::GetAllStructs();
		auto EnumTypes = Reflection::GetAllEnums();
		const auto ByName = [](const auto* A, const auto* B) { return std::strcmp(A->Name, B->Name) < 0; };
		std::sort(StructTypes.begin(), StructTypes.end(), ByName);
		std::sort(EnumTypes.begin(), EnumTypes.end(), ByName);
		Json Structs = Json::array(), Enums = Json::array();
		for (const auto* Type : StructTypes) Structs.push_back(DescribeStruct(*Type));
		for (const auto* Type : EnumTypes) Enums.push_back(DescribeEnum(*Type));
		return Json{{"structs", std::move(Structs)}, {"enums", std::move(Enums)}};
	}

	// Mirrors only the public object-stream layout documented in Core/Serialisation.h.
	// Payload decoding remains the engine serializer's responsibility.
	struct BinaryHeader
	{
		u32 Magic;
		u32 FormatVersion;
		u32 TypeVersion;
		u32 FieldCount;
	};

	CLI::Result<std::string> ReadString(DataStream& Stream)
	{
		u32 Size = 0;
		if (!Stream.Read(Size) || Size > Stream.GetSize() - Stream.Tell())
		{
			return CLI::Failed("Invalid or truncated asset string.");
		}
		std::string Value(Size, '\0');
		if (Size && !Stream.ReadBytes(Value.data(), Size))
		{
			return CLI::Failed("Could not read asset string.");
		}
		return Value;
	}

	CLI::Result<Json> InspectStruct(const char* Object, const Reflection::Struct& Type, bool Full);

	CLI::Result<Json> InspectField(const char* Data, const Reflection::Field& Field, bool Full)
	{
		using Reflection::FieldType;
		switch (Field.Type)
		{
		case FieldType::Bool: return *reinterpret_cast<const bool*>(Data);
		case FieldType::Int:
			if (std::strcmp(Field.Typename, "u32") == 0 || std::strcmp(Field.Typename, "unsigned int") == 0)
				return *reinterpret_cast<const u32*>(Data);
			return *reinterpret_cast<const int*>(Data);
		case FieldType::Float: return *reinterpret_cast<const float*>(Data);
		case FieldType::String: return *reinterpret_cast<const std::string*>(Data);
		case FieldType::Blob:
		{
			const Blob& Value = *reinterpret_cast<const Blob*>(Data);
			Json Out{{"kind", "blob"}, {"bytes", Value.GetStoredSize()}};
			if (Value.IsInFile())
				Out["in_file"] = true; // deferred: left in the file until asked for
			return Out;
		}
		case FieldType::Enum:
		{
			const int Value = *reinterpret_cast<const int*>(Data);
			const auto* Entry = Field.Enum ? Field.Enum->FindFieldByValue(Value) : nullptr;
			return Json{{"value", Value}, {"name", Entry ? Json(Entry->Name) : Json(nullptr)}};
		}
		case FieldType::Struct:
			if (!Field.Struct)
			{
				return CLI::Failed("Unresolved reflected struct.");
			}
			return InspectStruct(Data, *Field.Struct, Full);
		case FieldType::Array:
		{
			// Use the same erased vector representation as the engine serializer.
			const auto& Array = *reinterpret_cast<const std::vector<char>*>(Data);
			const auto& Element = Field.Array->ElementField;
			const size_t Count = Element.Size > 0 ? Array.size() / Element.Size : 0;
			const size_t Shown = Full ? Count : std::min(Count, ArrayPreviewCount);
			Json Items = Json::array();
			for (size_t Index = 0; Index < Shown; ++Index)
				{ CLI_TRY(Item, InspectField(Array.data() + Index * Element.Size, Element, Full)); Items.push_back(std::move(Item)); }
			return Json{{"count", Count}, {"items", std::move(Items)}, {"omitted", Count - Shown}};
		}
		case FieldType::AssetRef:
			return Json{{"type_guid", Field.Typeguid}, {"path", *reinterpret_cast<const std::string*>(Data)}};
		case FieldType::ThingRef:
			return Json{{"type_guid", Field.Typeguid}, {"guid", std::to_string((u64)*reinterpret_cast<const HGuid*>(Data))}};
		}
		return CLI::Failed("Unsupported reflected field type.");
	}

	CLI::Result<Json> InspectStruct(const char* Object, const Reflection::Struct& Type, bool Full)
	{
		Json Properties = Json::object();
		for (const auto& Field : Type.Fields)
			{ CLI_TRY(Value, InspectField(Object + Field.Offset, Field, Full)); Properties[Field.Name] = std::move(Value); }
		return Properties;
	}

	struct LoadedAsset
	{
		const Reflection::Struct* Type;
		std::unique_ptr<void, std::function<void(void*)>> Object;
		Json Summary;
	};

	CLI::Result<LoadedAsset> LoadAsset(const std::filesystem::path& Path, const Reflection::Struct* ExpectedType = nullptr)
	{
		auto Stream = DataStream::CreateFromFile(Path.string().c_str(), "rb");
		if (!Stream.IsValid())
		{
			return CLI::Failed("Could not open asset.");
		}
		if (Stream.GetSize() > std::numeric_limits<u32>::max())
		{
			return CLI::Failed("Asset exceeds the binary serializer's supported size.");
		}
		BinaryHeader Header{};
		if (!Stream.Read(Header) || Header.Magic != 'ROBJ' || Header.FormatVersion != 1)
		{
			return CLI::Failed("Not a supported reflected .cas asset (expected ROBJ version 1).");
		}
		CLI_TRY(TypeGuid, ReadString(Stream));
		const auto* Type = Reflection::FindStructByGuid(TypeGuid.c_str());
		if (!Type || !Type->Constructor || !Type->Destructor)
		{
			return CLI::Failed("Asset type is not registered in this editor: " + TypeGuid);
		}
		if (ExpectedType && Type != ExpectedType)
		{
			return CLI::Failed(std::string("Expected ") + ExpectedType->Name + ", got " + Type->Name);
		}

		// Validate the field envelope before handing the stream to the engine loader.
		std::vector<std::string> StoredFields;
		Json Unrecognized = Json::array();
		for (u32 Index = 0; Index < Header.FieldCount; ++Index)
		{
			u32 NameSize = 0, FieldType = 0, PayloadSize = 0;
			if (!Stream.Read(NameSize) || !Stream.Read(FieldType) || !Stream.Read(PayloadSize) ||
				NameSize > Stream.GetSize() - Stream.Tell())
			{
				return CLI::Failed("Truncated asset field header.");
			}
			std::string Name(NameSize, '\0');
			if (!Stream.ReadBytes(Name.data(), NameSize) || PayloadSize > Stream.GetSize() - Stream.Tell())
			{
				return CLI::Failed("Truncated asset field: " + Name);
			}
			const auto Found = std::find_if(Type->Fields.begin(), Type->Fields.end(), [&](const auto& Field) { return Name == Field.Name; });
			if (Found == Type->Fields.end())
				Unrecognized.push_back(Json{{"name", Name}, {"type_code", FieldType}, {"bytes", PayloadSize}});
			else if ((u32)Found->Type != FieldType)
			{
				return CLI::Failed("Stored field type does not match reflection: " + Name);
			}
			StoredFields.push_back(Name);
			Stream.SeekSet(Stream.Tell() + PayloadSize);
		}
		if (Stream.Tell() != Stream.GetSize())
		{
			return CLI::Failed("Unexpected data after the reflected asset.");
		}

		std::unique_ptr<void, std::function<void(void*)>> Object(Type->Constructor(), Type->Destructor);
		if (!Object)
		{
			return CLI::Failed("Could not construct asset type.");
		}
		Stream.SeekSet(0);
		if (!Reflection_DeserialiseStructBinary(Stream, static_cast<char*>(Object.get()), Type))
		{
			return CLI::Failed("Could not deserialize asset.");
		}
		Json Defaulted = Json::array();
		for (const auto& Field : Type->Fields)
			if (std::find(StoredFields.begin(), StoredFields.end(), Field.Name) == StoredFields.end())
				Defaulted.push_back(Field.Name);
		Json Summary{
			{"path", Path.generic_string()}, {"size_bytes", Stream.GetSize()},
			{"type", Type->Name}, {"type_guid", TypeGuid},
			{"stored_version", Header.TypeVersion}, {"current_version", Type->Version},
			{"defaulted_fields", std::move(Defaulted)}, {"unrecognized_fields", std::move(Unrecognized)}
		};
		return LoadedAsset{Type, std::move(Object), std::move(Summary)};
	}

	CLI::Result<Json> InspectLoadedAsset(LoadedAsset& Asset, bool Full)
	{
		Json Result = Asset.Summary;
		CLI_TRY(Properties, InspectStruct(static_cast<const char*>(Asset.Object.get()), *Asset.Type, Full));
		Result["properties"] = std::move(Properties);
		return Result;
	}

	CLI::Result<Json> InspectAsset(const std::filesystem::path& Path, bool Full)
	{
		CLI_TRY(Asset, LoadAsset(Path));
		return InspectLoadedAsset(Asset, Full);
	}

	// Resolve and validate overrides before decoding/cooking. Values use the same
	// reflected fields and enum entries as the texture editor.
	CLI::Result<std::vector<std::pair<const Reflection::Field*, int>>> ParseTextureSettings(const CliOptions& Options)
	{
		std::vector<std::pair<const Reflection::Field*, int>> Settings;
		const auto* Type = Reflection::FindStruct<TextureImportSettings>();
		for (const std::string& Setting : Options.Settings)
		{
			const size_t Equals = Setting.find('=');
			if (Equals == std::string::npos || Equals == 0 || Equals + 1 == Setting.size())
			{
				return CLI::Invalid("Expected --set Name=Value, got: " + Setting);
			}
			const std::string Name = Setting.substr(0, Equals);
			const std::string_view Value = std::string_view(Setting).substr(Equals + 1);
			const auto Field = std::find_if(Type->Fields.begin(), Type->Fields.end(), [&](const auto& F) { return Name == F.Name; });
			if (Field == Type->Fields.end())
			{
				return CLI::Invalid("Unknown texture import setting: " + Name);
			}

			int ParsedValue = 0;
			bool Valid = false;
			if (Field->Type == Reflection::FieldType::Enum && Field->Enum)
			{
				for (const auto& Entry : Field->Enum->Fields)
				{
					const std::string_view FullName(Entry.Name);
					const size_t Separator = FullName.rfind("::");
					const auto ShortName = Separator == std::string_view::npos ? FullName : FullName.substr(Separator + 2);
					if (Value == FullName || Value == ShortName)
					{
						ParsedValue = Entry.Value;
						Valid = true;
						break;
					}
				}
			}
			else if (Field->Type == Reflection::FieldType::Int)
			{
				const auto Parsed = std::from_chars(Value.data(), Value.data() + Value.size(), ParsedValue);
				Valid = Parsed.ec == std::errc() && Parsed.ptr == Value.data() + Value.size() && ParsedValue >= 0;
			}
			if (!Valid || Field->Size != sizeof(ParsedValue))
			{
				return CLI::Invalid("Invalid value for texture import setting: " + Setting + ". Use --cli reflection Columbus::TextureImportSettings for supported values.");
			}
			Settings.emplace_back(&*Field, ParsedValue);
		}
		return Settings;
	}

	void ApplyTextureSettings(TextureImportSettings& Target, const std::vector<std::pair<const Reflection::Field*, int>>& Settings)
	{
		for (const auto& [Field, Value] : Settings)
			std::memcpy(reinterpret_cast<char*>(&Target) + Field->Offset, &Value, sizeof(Value));
	}

	template <typename T>
	CLI::Result<> SaveNewAsset(const T& Asset, const std::filesystem::path& Path)
	{
		// Exclusive creation also prevents concurrent imports from clobbering an asset.
		auto Stream = DataStream::CreateFromFile(Path.string().c_str(), "wbx");
		if (!Stream.IsValid())
		{
			return CLI::Failed("Could not create new asset: " + Path.string());
		}
		CLI::FileCleanup Cleanup{Path};
		const bool Saved  = Reflection_SerialiseStructBinary(Stream, const_cast<T&>(Asset)) && Stream.F.Flush();
		const bool Closed = Stream.F.Close();

		if (!Saved || !Closed)
		{
			return CLI::Failed("Could not save asset: " + Path.string());
		}

		Cleanup.Active = false;
		return {};
	}

	CLI::Result<Json> EditTexture(const CliOptions& Options, const std::filesystem::path& Path)
	{
		CLI_TRY(Settings, ParseTextureSettings(Options));
		CLI_TRY(Asset, LoadAsset(Path, Reflection::FindStruct<Texture2>()));
		if (Asset.Summary["stored_version"] > Asset.Summary["current_version"] || !Asset.Summary["unrecognized_fields"].empty())
		{
			return CLI::Failed("Cannot edit a texture with a newer version or unrecognized top-level fields.");
		}
		auto& Texture = *static_cast<Texture2*>(Asset.Object.get());
		const auto* SettingsType = Reflection::FindStruct<TextureImportSettings>();
		CLI_TRY(Before, InspectStruct(reinterpret_cast<const char*>(&Texture.ImportSettings), *SettingsType, false));
		ApplyTextureSettings(Texture.ImportSettings, Settings);
		CLI_TRY(After, InspectStruct(reinterpret_cast<const char*>(&Texture.ImportSettings), *SettingsType, false));
		if (Before == After)
		{
			std::fprintf(stderr, "[edit-texture] Settings already match; asset unchanged.\n");
			return InspectLoadedAsset(Asset, false);
		}

		bool NeedsRecook = false;
		for (const auto& [Name, Value] : Before.items())
		{
			if (Value != After.at(Name))
			{
				std::fprintf(stderr, "[edit-texture] %s: %s -> %s\n", Name.c_str(), Value.dump().c_str(), After.at(Name).dump().c_str());
				NeedsRecook |= Name != "AddressMode" && Name != "MinResidentSize"; // runtime settings
			}
		}
		if (NeedsRecook)
		{
			std::fprintf(stderr, "[edit-texture] Recooking from stored source pixels...\n");
			std::fflush(stderr);
			ImageCompression::InitImageCompression();
			if (!RecookTextureAsset(Texture))
			{
				return CLI::Failed("Texture cooking failed; original asset is unchanged.");
			}
		}

		// Verify a sibling file before replacing the original, so failed cooking,
		// serialization or replacement cannot leave a partially written asset.
		auto TemporaryPath = Path;
		TemporaryPath += ".editing";
		CLI_CHECK(SaveNewAsset(Texture, TemporaryPath));
		CLI::FileCleanup Cleanup{TemporaryPath};
		CLI_TRY(Result, InspectAsset(TemporaryPath, false));
		Result["path"] = Path.generic_string();
		CLI_CHECK(CLI::FS::Rename(TemporaryPath, Path));
		std::fprintf(stderr, "[edit-texture] Saved and verified %dx%d %s, %d mip levels.\n", Texture.Cooked.Width, Texture.Cooked.Height, Texture.Cooked.Format.c_str(), Texture.Cooked.Mips);
		return Result;
	}

	bool IsEditableMeshField(const Reflection::Field& Field)
	{
		const std::string_view Meta = Field.Meta ? Field.Meta : "";
		return Meta.find("Hidden") == Meta.npos && Meta.find("Noedit") == Meta.npos;
	}

	CLI::Result<Json> InspectMeshSettings(const Mesh2& Mesh)
	{
		Json Settings = Json::object();
		for (const auto& Field : Reflection::FindStruct<Mesh2>()->Fields)
		{
			if (IsEditableMeshField(Field))
			{
				CLI_TRY(Value, InspectField(reinterpret_cast<const char*>(&Mesh) + Field.Offset, Field, true));
				Settings[Field.Name] = std::move(Value);
			}
		}
		return Settings;
	}

	template <typename T>
	CLI::Result<> SetMeshNumber(char* Data, std::string_view Value, const std::string& Setting)
	{
		T Number = 0;
		const auto Parsed = std::from_chars(Value.data(), Value.data() + Value.size(), Number);

		if (Parsed.ec != std::errc() || Parsed.ptr != Value.data() + Value.size() || !std::isfinite(Number))
		{
			return CLI::Invalid("Invalid number for mesh field: " + Setting);
		}

		std::memcpy(Data, &Number, sizeof(Number));
		return {};
	}

	CLI::Result<> ApplyMeshSetting(Mesh2& Mesh, const std::string& Setting)
	{
		const size_t Equals = Setting.find('=');
		if (Equals == std::string::npos || Equals == 0)
		{
			return CLI::Invalid("Expected --set Field.Path=Value, got: " + Setting);
		}
		const std::string_view Name(Setting.data(), Equals);
		const std::string_view Value = std::string_view(Setting).substr(Equals + 1);

		char* Data = reinterpret_cast<char*>(&Mesh);
		const auto* Type = Reflection::FindStruct<Mesh2>();
		const Reflection::Field* Field = nullptr;
		for (size_t Start = 0; Start < Name.size();)
		{
			const size_t End = Name.find('.', Start);
			const auto Part = Name.substr(Start, End == std::string_view::npos ? End : End - Start);
			const size_t Bracket = Part.find('[');
			const auto Found = std::find_if(Type->Fields.begin(), Type->Fields.end(), [&](const auto& F) { return Part.substr(0, Bracket) == F.Name; });
			if (Found == Type->Fields.end())
			{
				return CLI::Invalid("Unknown mesh field: " + std::string(Name));
			}
			Field = &*Found;
			if (!IsEditableMeshField(*Field))
			{
				return CLI::Invalid("Mesh field is hidden or read-only: " + std::string(Name));
			}

			Data += Field->Offset;
			if (Bracket != Part.npos)
			{
				if (!Field->Array || Part.back() != ']' || Field->Array->ElementField.Size <= 0)
				{
					return CLI::Invalid("Expected an indexed mesh array: " + std::string(Part));
				}

				auto& Array = *reinterpret_cast<std::vector<char>*>(Data);
				Field = &Field->Array->ElementField;
				size_t Index = 0;
				const char* Close = Part.data() + Part.size() - 1;
				const auto Parsed = std::from_chars(Part.data() + Bracket + 1, Close, Index);

				if (Parsed.ec != std::errc() || Parsed.ptr != Close || Index >= Array.size() / Field->Size)
				{
					return CLI::Invalid("Invalid mesh array index: " + std::string(Part));
				}
				Data = Array.data() + Index * Field->Size;
			}

			if (End == std::string_view::npos)
			{
				break;
			}
			if (Field->Type != Reflection::FieldType::Struct || !Field->Struct || End + 1 == Name.size())
			{
				return CLI::Invalid("Expected a nested struct field: " + std::string(Name));
			}
			Type = Field->Struct;
			Start = End + 1;
		}

		CLI_TRY(Before, InspectField(Data, *Field, false));
		if (Field->Type == Reflection::FieldType::Bool && Field->Size == sizeof(bool))
		{
			if (Value != "true" && Value != "false")
			{
				return CLI::Invalid("Expected true or false: " + Setting);
			}
			*reinterpret_cast<bool*>(Data) = Value == "true";
		}
		else if (Field->Type == Reflection::FieldType::Int && Field->Size == sizeof(u32) &&
			(std::strcmp(Field->Typename, "u32") == 0 || std::strcmp(Field->Typename, "unsigned int") == 0))
		{
			CLI_CHECK(SetMeshNumber<u32>(Data, Value, Setting));
		}
		else if (Field->Type == Reflection::FieldType::Int && Field->Size == sizeof(int))
		{
			CLI_CHECK(SetMeshNumber<int>(Data, Value, Setting));
		}
		else if (Field->Type == Reflection::FieldType::String || Field->Type == Reflection::FieldType::AssetRef)
		{
			// As in InspectField, an unloaded asset reference starts with its path.
			*reinterpret_cast<std::string*>(Data) = Value;
		}
		else if (Field->Type == Reflection::FieldType::Float && Field->Size == sizeof(float))
		{
			CLI_CHECK(SetMeshNumber<float>(Data, Value, Setting));
		}
		else if (Field->Type == Reflection::FieldType::Enum && Field->Enum && Field->Size == sizeof(int))
		{
			const auto Entry = std::find_if(Field->Enum->Fields.begin(), Field->Enum->Fields.end(), [&](const auto& E)
			{
				const std::string_view FullName(E.Name);
				const size_t Separator = FullName.rfind("::");
				return Value == FullName || Value == (Separator == std::string_view::npos ? FullName : FullName.substr(Separator + 2));
			});
			if (Entry == Field->Enum->Fields.end())
			{
				return CLI::Invalid("Invalid enum value: " + Setting + ". Use --cli reflection " + Field->Enum->Name);
			}
			*reinterpret_cast<int*>(Data) = Entry->Value;
		}
		else
		{
			return CLI::Invalid("Expected an editable mesh leaf field: " + std::string(Name));
		}
		CLI_TRY(After, InspectField(Data, *Field, false));
		if (Before != After)
			std::fprintf(stderr, "[edit-mesh] %.*s: %s -> %s\n", (int)Name.size(), Name.data(), Before.dump().c_str(), After.dump().c_str());
		return {};
	}

	CLI::Result<Json> EditMesh(const CliOptions& Options, const std::filesystem::path& Path)
	{
		CLI_TRY(Asset, LoadAsset(Path, Reflection::FindStruct<Mesh2>()));
		if (Asset.Summary["stored_version"] > Asset.Summary["current_version"] || !Asset.Summary["unrecognized_fields"].empty())
		{
			return CLI::Failed("Cannot edit a mesh with a newer version or unrecognized top-level fields.");
		}
		auto& Mesh = *static_cast<Mesh2*>(Asset.Object.get());
		CLI_TRY(Before, InspectMeshSettings(Mesh));
		for (const auto& Setting : Options.Settings)
		{
			CLI_CHECK(ApplyMeshSetting(Mesh, Setting));
		}

		CLI_TRY(After, InspectMeshSettings(Mesh));
		if (Before == After)
		{
			std::fprintf(stderr, "[edit-mesh] Settings already match; asset unchanged.\n");
			return InspectLoadedAsset(Asset, false);
		}

		// Editing these mesh settings requires no geometry rebuild.
		auto TemporaryPath = Path;
		TemporaryPath += ".editing";
		CLI_CHECK(SaveNewAsset(Mesh, TemporaryPath));
		CLI::FileCleanup Cleanup{TemporaryPath};
		CLI_TRY(Verified, LoadAsset(TemporaryPath, Asset.Type));
		const auto& SavedMesh = *static_cast<const Mesh2*>(Verified.Object.get());
		CLI_TRY(SavedSettings, InspectMeshSettings(SavedMesh));

		if (SavedSettings != After)
		{
			return CLI::Failed("Saved mesh settings failed verification; original mesh is unchanged.");
		}

		CLI_TRY(Result, InspectLoadedAsset(Verified, false));
		Result["path"] = Path.generic_string();
		CLI_CHECK(CLI::FS::Rename(TemporaryPath, Path));
		std::fprintf(stderr, "[edit-mesh] Saved and verified mesh settings.\n");
		return Result;
	}

	CLI::Result<std::filesystem::path> ResolveAssetOrFolderPath(const CliOptions& Options)
	{
		if (!Options.Project.empty())
		{
			CLI_TRY(ProjectExists, CLI::FS::IsDirectory(Options.Project));
			if (!ProjectExists)
			{
				return CLI::Failed("Project directory does not exist: " + Options.Project.string());
			}
		}

		auto Path = Options.Asset;
		if (Path.is_relative())
		{
			if (!Options.Project.empty())
			{
				Path = Options.Project / (*Path.begin() == "Data" ? Path : std::filesystem::path("Data") / Path);
			}
			else
			{
				CLI_TRY(Exists, CLI::FS::Exists(Path));
				if (!Exists) Path = std::filesystem::path("Data") / Path;
			}
		}

		CLI_TRY(Absolute, CLI::FS::Absolute(Path));
		Path = Absolute.lexically_normal();
		CLI_TRY(IsFolder, CLI::FS::IsDirectory(Path));
		if (IsFolder)
		{
			return Path;
		}
		return ResolveAssetPath(Options);
	}

	// Reads only the header, so scanning a folder doesn't load textures and other large assets.
	bool IsMeshAssetFile(const std::filesystem::path& Path)
	{
		auto Stream = DataStream::CreateFromFile(Path.string().c_str(), "rb");
		BinaryHeader Header{};
		if (!Stream.IsValid() || !Stream.Read(Header) || Header.Magic != 'ROBJ' || Header.FormatVersion != 1)
			return false;
		const auto TypeGuid = ReadString(Stream);
		return TypeGuid && *TypeGuid.Value == Reflection::FindStruct<Mesh2>()->Guid;
	}

	// The mesh, or every mesh under the folder
	CLI::Result<std::vector<std::filesystem::path>> FindMeshAssets(const std::filesystem::path& Path)
	{
		std::vector<std::filesystem::path> Meshes;
		CLI_TRY(IsFolder, CLI::FS::IsDirectory(Path));
		if (IsFolder)
		{
			std::error_code Error;
			for (auto It = std::filesystem::recursive_directory_iterator(Path, Error); !Error && It != std::filesystem::recursive_directory_iterator(); It.increment(Error))
			{
				std::error_code FileError;
				std::string Extension = It->path().extension().string();
				std::transform(Extension.begin(), Extension.end(), Extension.begin(), [](unsigned char C) { return (char)std::tolower(C); });
				if (It->is_regular_file(FileError) && Extension == ".cas" && IsMeshAssetFile(It->path()))
					Meshes.push_back(It->path());
			}
			if (Error)
			{
				return CLI::Failed("Cannot list " + Path.string() + ": " + Error.message());
			}
			std::sort(Meshes.begin(), Meshes.end());
		}
		else Meshes.push_back(Path);
		return Meshes;
	}

	size_t CountMeshVertices(const Mesh2& Mesh)
	{
		size_t Count = 0;
		for (const MeshPrimitive& Primitive : Mesh.Primitives)
			Count += Primitive.CPU.Vertices.size();
		return Count;
	}

	// Fills Entry with the mesh's status; a failure is reported by the caller in the same entry.
	CLI::Result<> GenerateMeshLightmapUVsInto(Json& Entry, const std::filesystem::path& Path, bool Force, std::optional<int> Resolution)
	{
		CLI_TRY(Asset, LoadAsset(Path, Reflection::FindStruct<Mesh2>()));
		if (Asset.Summary["stored_version"] > Asset.Summary["current_version"] || !Asset.Summary["unrecognized_fields"].empty())
		{
			return CLI::Failed("Mesh has a newer version or unrecognized top-level fields.");
		}
		auto& Mesh = *static_cast<Mesh2*>(Asset.Object.get());
		Entry["vertices_before"] = CountMeshVertices(Mesh);

		const bool ResolutionChanged = Resolution && *Resolution != Mesh.ImportSettings.LightmapUVResolution;
		if (IsMeshSkinned(Mesh))
		{
			Entry["status"] = "skipped_skinned";
			return {};
		}
		if (MeshHasLightmapUVs(Mesh) && !Force && !ResolutionChanged)
		{
			Entry["status"] = "skipped_has_uvs";
			Entry["coverage"] = CalculateLightmapUVCoverage(Mesh);
			return {};
		}

		if (Resolution)
			Mesh.ImportSettings.LightmapUVResolution = *Resolution;
		std::fprintf(stderr, "[generate-lightmap-uvs] %s\n", Path.string().c_str());
		std::fflush(stderr);
		std::string Error;
		if (!GenerateLightmapUVs(Mesh, &Error))
		{
			return CLI::Failed(Error);
		}

		CookMeshAsset(Mesh);
		auto TemporaryPath = Path;
		TemporaryPath += ".editing";
		CLI_CHECK(SaveNewAsset(Mesh, TemporaryPath));
		CLI::FileCleanup Cleanup{TemporaryPath};
		CLI_TRY(Verified, LoadAsset(TemporaryPath, Asset.Type));
		const auto& Saved = *static_cast<const Mesh2*>(Verified.Object.get());
		if (!MeshHasLightmapUVs(Saved) || CountMeshVertices(Saved) != CountMeshVertices(Mesh))
		{
			return CLI::Failed("Saved mesh failed verification; original mesh is unchanged.");
		}
		CLI_CHECK(CLI::FS::Rename(TemporaryPath, Path));
		Entry["status"] = "generated";
		Entry["vertices_after"] = CountMeshVertices(Saved);
		Entry["coverage"] = CalculateLightmapUVCoverage(Saved);
		Entry["resolution"] = Saved.ImportSettings.LightmapUVResolution;
		if (Entry["coverage"].get<float>() < LightmapUVLowCoverage)
			Entry["hint"] = "Chart padding takes most of the square; a higher LightmapUVResolution wastes fewer texels.";
		return {};
	}

	Json GenerateMeshLightmapUVs(const std::filesystem::path& Path, bool Force, std::optional<int> Resolution)
	{
		Json Entry{{"path", Path.generic_string()}};
		if (auto Generated = GenerateMeshLightmapUVsInto(Entry, Path, Force, Resolution); !Generated)
		{
			Entry["status"] = "failed";
			Entry["error"] = Generated.Failure.Message;
		}
		return Entry;
	}

	CLI::Result<std::string> ResaveMesh(const std::filesystem::path& Path)
	{
		CLI_TRY(Asset, LoadAsset(Path, Reflection::FindStruct<Mesh2>()));
		if (Asset.Summary["stored_version"] > Asset.Summary["current_version"] || !Asset.Summary["unrecognized_fields"].empty())
		{
			return CLI::Failed("Mesh has a newer version or unrecognized top-level fields.");
		}
		auto& Mesh = *static_cast<Mesh2*>(Asset.Object.get());
		if (!CookMeshAsset(Mesh))
		{
			return std::string("skipped_current");
		}

		std::fprintf(stderr, "[resave-meshes] %s\n", Path.string().c_str());
		std::fflush(stderr);
		CLI_TRY(Before, InspectMeshSettings(Mesh));
		auto TemporaryPath = Path;
		TemporaryPath += ".editing";
		CLI_CHECK(SaveNewAsset(Mesh, TemporaryPath));
		CLI::FileCleanup Cleanup{TemporaryPath};
		CLI_TRY(Verified, LoadAsset(TemporaryPath, Asset.Type));
		auto& Saved = *static_cast<Mesh2*>(Verified.Object.get());
		CLI_TRY(After, InspectMeshSettings(Saved));
		if (After != Before || CountMeshVertices(Saved) != CountMeshVertices(Mesh) || CookMeshAsset(Saved))
		{
			return CLI::Failed("Saved mesh failed verification; original mesh is unchanged.");
		}
		CLI_CHECK(CLI::FS::Rename(TemporaryPath, Path));
		return std::string("resaved");
	}

	CLI::Result<Json> ResaveMeshesCommand(const std::filesystem::path& Path)
	{
		CLI_TRY(Meshes, FindMeshAssets(Path));
		Json Results = Json::array();
		Json Counts{{"resaved", 0}, {"skipped_current", 0}, {"failed", 0}};
		for (const auto& Mesh : Meshes)
		{
			Json Entry{{"path", Mesh.generic_string()}};
			auto Saved = ResaveMesh(Mesh);
			const std::string Status = Saved ? *Saved.Value : "failed";
			Entry["status"] = Status;
			if (!Saved)
				Entry["error"] = Saved.Failure.Message;
			Counts[Status] = Counts[Status].get<int>() + 1;
			Results.push_back(std::move(Entry));
		}
		const bool Success = Counts["failed"].get<int>() == 0;
		return Json{{"success", Success}, {"counts", std::move(Counts)}, {"meshes", std::move(Results)}};
	}

	CLI::Result<Json> GenerateLightmapUVsCommand(const CliOptions& Options, const std::filesystem::path& Path)
	{
		std::optional<int> Resolution;
		for (const std::string& Setting : Options.Settings)
		{
			constexpr std::string_view Prefix = "LightmapUVResolution=";
			int Value = 0;
			const std::string_view Text = std::string_view(Setting).substr(std::min(Setting.size(), Prefix.size()));
			const auto Parsed = std::from_chars(Text.data(), Text.data() + Text.size(), Value);
			if (!Setting.starts_with(Prefix) || Parsed.ec != std::errc() || Parsed.ptr != Text.data() + Text.size() || Value < 16 || Value > 4096)
			{
				return CLI::Invalid("generate-lightmap-uvs supports only --set LightmapUVResolution=N with N in 16-4096: " + Setting);
			}
			Resolution = Value;
		}

		CLI_TRY(Meshes, FindMeshAssets(Path));

		Json Results = Json::array();
		Json Counts{{"generated", 0}, {"skipped_has_uvs", 0}, {"skipped_skinned", 0}, {"failed", 0}};
		for (const auto& Mesh : Meshes)
		{
			Json Entry = GenerateMeshLightmapUVs(Mesh, Options.Force, Resolution);
			const std::string Status = Entry["status"];
			Counts[Status] = Counts[Status].get<int>() + 1;
			Results.push_back(std::move(Entry));
		}
		const bool Success = Counts["failed"].get<int>() == 0;
		return Json{{"success", Success}, {"counts", std::move(Counts)}, {"meshes", std::move(Results)}};
	}

	CLI::Result<bool> IsInsideDirectory(const std::filesystem::path& Path, const std::filesystem::path& Directory)
	{
		CLI_TRY(Relative, CLI::FS::Relative(Path, Directory));
		return !Relative.empty() && !Relative.is_absolute() && *Relative.begin() != "..";
	}

	CLI::Result<std::filesystem::path> ResolveImportPath(const std::filesystem::path& Path, const std::filesystem::path& Root)
	{
		return CLI::FS::Canonical(Path.is_absolute() ? Path :
			Root / (*Path.begin() == Root.filename() ? Path.lexically_relative(Root.filename()) : Path));
	}

	CLI::Result<Json> ImportGltf(const CliOptions& Options)
	{
		std::filesystem::path ProjectPath = Options.Project;
		if (ProjectPath.empty()) { CLI_TRY(Current, CLI::FS::CurrentPath()); ProjectPath = std::move(Current); }
		CLI_TRY(Project, CLI::FS::Canonical(ProjectPath));
		CLI_TRY(ProjectExists, CLI::FS::IsDirectory(Project));
		if (!ProjectExists)
		{
			return CLI::Failed("Project directory does not exist: " + Project.string());
		}
		CLI_TRY(SourceRoot, CLI::FS::Canonical(Project / "DataSrc"));
		CLI_TRY(DataRoot, CLI::FS::Canonical(Project / "Data"));
		CLI_TRY(SourcePath, ResolveImportPath(Options.Asset, SourceRoot));
		CLI_TRY(SourceExists, CLI::FS::IsRegularFile(SourcePath));
		std::string Extension = SourcePath.extension().string();
		std::transform(Extension.begin(), Extension.end(), Extension.begin(), [](unsigned char C) { return (char)std::tolower(C); });
		if (Extension != ".gltf" && Extension != ".glb")
		{
			return CLI::Failed("import-gltf requires a .gltf or .glb source file.");
		}
		if (!SourceExists)
		{
			return CLI::Failed("Source scene does not exist: " + SourcePath.string());
		}
		CLI_TRY(OutputPath, ResolveImportPath(Options.Output, DataRoot));
		CLI_TRY(OutputInside, IsInsideDirectory(OutputPath, DataRoot));
		if (OutputPath == DataRoot || !OutputInside)
		{
			return CLI::Failed("glTF output must be a new folder inside the project's Data directory.");
		}
		CLI_TRY(OutputExists, CLI::FS::Exists(OutputPath));
		if (OutputExists)
		{
			return CLI::Failed("Output already exists; choose a new folder: " + OutputPath.string());
		}
		CLI_CHECK(CLI::FS::CreateDirectories(OutputPath.parent_path()));
		CLI_TRY(Created, CLI::FS::MakeDirectory(OutputPath));
		if (!Created)
		{
			return CLI::Failed("Could not create a new output folder: " + OutputPath.string());
		}

		AssetSystem::Get().SourceDataPath = SourceRoot.generic_string();
		AssetSystem::Get().DataPath = DataRoot.generic_string();
		ImageCompression::InitImageCompression();
		// Pass an explicit level filename so folders containing dots stay folders.
		const auto LevelPath = (OutputPath / SourcePath.filename()).replace_extension(".clvl");
		const auto Report = Assets::ImportLevel(SourcePath.string().c_str(), LevelPath.string().c_str());
		Json Files = Json::array();
		for (const auto& File : Report.Files)
		{
			CLI_TRY(Relative, CLI::FS::Relative(File, DataRoot));
			CLI_TRY(Size, CLI::FS::FileSize(File));
			Files.push_back(Json{{"path", Relative.generic_string()}, {"size_bytes", Size}});
		}

		Json RelativeLevelPath = nullptr;
		if (!Report.LevelPath.empty()) { CLI_TRY(Relative, CLI::FS::Relative(Report.LevelPath, DataRoot)); RelativeLevelPath = Relative.generic_string(); }
		return Json{
			{"success", Report.Success}, {"source", SourcePath.generic_string()}, {"output_directory", OutputPath.generic_string()},
			{"level", RelativeLevelPath},
			{"files", std::move(Files)}, {"warnings", Report.Warnings}, {"errors", Report.Errors}
		};
	}

	struct HImportPaths
	{
		std::filesystem::path SourceRoot;
		std::filesystem::path DataRoot;
		std::filesystem::path SourcePath;
		std::filesystem::path OutputPath;
	};

	// Source under DataSrc and a new .cas output under Data, for single-asset imports. The default
	// output mirrors the source path with a .cas extension. Kind names the asset in errors.
	CLI::Result<HImportPaths> ResolveSingleAssetImport(const CliOptions& Options, const char* SourceKind, const char* OutputKind)
	{
		std::filesystem::path ProjectPath = Options.Project;
		if (ProjectPath.empty()) { CLI_TRY(Current, CLI::FS::CurrentPath()); ProjectPath = std::move(Current); }
		CLI_TRY(Project, CLI::FS::Canonical(ProjectPath));
		CLI_TRY(ProjectExists, CLI::FS::IsDirectory(Project));
		if (!ProjectExists)
		{
			return CLI::Failed("Project directory does not exist: " + Project.string());
		}

		HImportPaths Paths;
		CLI_TRY(SourceRoot, CLI::FS::Canonical(Project / "DataSrc"));
		CLI_TRY(DataRoot, CLI::FS::Canonical(Project / "Data"));
		CLI_TRY(SourcePath, ResolveImportPath(Options.Asset, SourceRoot));
		CLI_TRY(SourceExists, CLI::FS::IsRegularFile(SourcePath));
		if (!SourceExists)
		{
			return CLI::Failed(std::string("Source ") + SourceKind + " does not exist: " + SourcePath.string());
		}
		std::filesystem::path OutputPath;
		if (Options.Output.empty())
		{
			CLI_TRY(SourceInside, IsInsideDirectory(SourcePath, SourceRoot));
			auto RelativePath = SourcePath.filename();
			if (SourceInside) { CLI_TRY(Relative, CLI::FS::Relative(SourcePath, SourceRoot)); RelativePath = std::move(Relative); }
			OutputPath = DataRoot / RelativePath.replace_extension(".cas");
		}
		else { CLI_TRY(Resolved, ResolveImportPath(Options.Output, DataRoot)); OutputPath = std::move(Resolved); }

		CLI_TRY(CanonicalOutput, CLI::FS::Canonical(OutputPath));
		OutputPath = std::move(CanonicalOutput);
		CLI_TRY(OutputInside, IsInsideDirectory(OutputPath, DataRoot));
		std::string Extension = OutputPath.extension().string();
		std::transform(Extension.begin(), Extension.end(), Extension.begin(), [](unsigned char C) { return (char)std::tolower(C); });
		if (Extension != ".cas" || !OutputInside)
		{
			return CLI::Failed(std::string(OutputKind) + " output must be a .cas file inside the project's Data directory.");
		}
		CLI_TRY(OutputExists, CLI::FS::Exists(OutputPath));
		if (OutputExists)
		{
			return CLI::Failed("Output already exists; refusing to overwrite: " + OutputPath.string());
		}

		Paths.SourceRoot = std::move(SourceRoot);
		Paths.DataRoot   = std::move(DataRoot);
		Paths.SourcePath = std::move(SourcePath);
		Paths.OutputPath = std::move(OutputPath);
		return Paths;
	}

	CLI::Result<Json> ImportTexture(const CliOptions& Options)
	{
		CLI_TRY(Settings, ParseTextureSettings(Options));
		CLI_TRY(Paths, ResolveSingleAssetImport(Options, "image", "Texture"));
		const auto& [SourceRoot, DataRoot, SourcePath, OutputPath] = Paths;

		AssetSystem::Get().SourceDataPath = SourceRoot.generic_string();
		AssetSystem::Get().DataPath = DataRoot.generic_string();
		std::fprintf(stderr, "[import-texture] Reading %s\n", SourcePath.string().c_str());
		Image SourceImage;
		auto SourceStream = DataStream::CreateFromFile(SourcePath.string().c_str(), "rb");
		if (!SourceStream.IsValid() || !SourceImage.LoadFromStream(SourceStream))
		{
			return CLI::Failed("Could not decode source image: " + SourcePath.string());
		}
		std::fprintf(stderr, "[import-texture] Cooking %ux%u image with detected settings...\n", SourceImage.Width, SourceImage.Height);
		std::fflush(stderr);
		ImageCompression::InitImageCompression();
		std::unique_ptr<Texture2> Texture(ImportTextureAssetFromImage(SourceImage, SourcePath.generic_string().c_str()));
		if (!Texture)
		{
			return CLI::Failed("Texture import/cooking failed.");
		}
		if (!Settings.empty())
		{
			ApplyTextureSettings(Texture->ImportSettings, Settings);
			std::fprintf(stderr, "[import-texture] Cooking with requested settings...\n");
			std::fflush(stderr);
			if (!RecookTextureAsset(*Texture))
			{
				return CLI::Failed("Texture cooking failed with the requested settings.");
			}
		}
		std::fprintf(stderr, "[import-texture] Cooked %dx%d %s, %d mip levels. Saving %s\n",
			Texture->Cooked.Width, Texture->Cooked.Height, Texture->Cooked.Format.c_str(), Texture->Cooked.Mips, OutputPath.string().c_str());
		CLI_CHECK(CLI::FS::CreateDirectories(OutputPath.parent_path()));
		CLI_CHECK(SaveNewAsset(*Texture, OutputPath));
		CLI_TRY(Result, InspectAsset(OutputPath, false));
		std::fprintf(stderr, "[import-texture] Saved and verified.\n");
		return Result;
	}

	CLI::Result<Json> ImportSound(const CliOptions& Options)
	{
		CLI_TRY(Paths, ResolveSingleAssetImport(Options, "sound", "Sound"));

		AssetSystem::Get().SourceDataPath = Paths.SourceRoot.generic_string();
		AssetSystem::Get().DataPath = Paths.DataRoot.generic_string();
		std::fprintf(stderr, "[import-sound] Decoding %s\n", Paths.SourcePath.string().c_str());
		std::unique_ptr<Sound> Asset(ImportSoundFromSource(Paths.SourcePath.generic_string().c_str()));
		if (!Asset)
		{
			return CLI::Failed("Could not decode source sound: " + Paths.SourcePath.string());
		}

		static const char* Formats[] = { "PCM", "ADPCM", "Vorbis" };
		static const char* Modes[]   = { "decompressed on load", "compressed in memory", "streamed" };
		std::fprintf(stderr, "[import-sound] %u Hz, %u channels, %.2f s, %s %s. Saving %s\n",
			Asset->SampleRate, Asset->Channels, Asset->GetDuration(), Formats[(int)Asset->Format], Modes[(int)Asset->ImportSettings.LoadMode], Paths.OutputPath.string().c_str());
		CLI_CHECK(CLI::FS::CreateDirectories(Paths.OutputPath.parent_path()));
		CLI_CHECK(SaveNewAsset(*Asset, Paths.OutputPath));
		CLI_TRY(Result, InspectAsset(Paths.OutputPath, false));
		std::fprintf(stderr, "[import-sound] Saved and verified.\n");
		return Result;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Asset index

	Json AssetIndexFactValue(const HAssetIndexFact& Fact)
	{
		if (Fact.bHasNumber && Fact.bHasText)
			return Json{{"number", Fact.Number}, {"text", Fact.Text}};
		if (Fact.bHasNumber)
			return Fact.Number == std::floor(Fact.Number) && std::abs(Fact.Number) < 9.0e15 ? Json((long long)Fact.Number) : Json(Fact.Number);
		return Fact.Text;
	}

	CLI::Result<Json> AssetsCommand(const CliOptions& Options)
	{
		std::filesystem::path ProjectPath = Options.Project;
		if (ProjectPath.empty()) { CLI_TRY(Current, CLI::FS::CurrentPath()); ProjectPath = std::move(Current); }
		CLI_TRY(Project, CLI::FS::Canonical(ProjectPath));
		CLI_TRY(DataExists, CLI::FS::IsDirectory(Project / "Data"));
		if (!DataExists)
		{
			return CLI::Failed("Project has no Data directory: " + Project.string());
		}
		const std::filesystem::path DataRoot = Project / "Data";
		const std::string DatabasePath = HAssetIndex::GetDefaultDatabasePath(Project.string());

		// Always bring the index up to date first
		HAssetIndex Index;
		if (!Index.Open(DataRoot.string(), DatabasePath))
		{
			return CLI::Failed(Index.GetError());
		}
		HAssetIndexScanStats Stats;
		const bool bFull = Options.AssetsAction == "reindex" && Options.Full;
		const bool bScanned = Index.Scan(Stats, bFull, nullptr, [](u32 Done, u32 Total)
		{
			if (Done == Total || Done % 250 == 0)
				std::fprintf(stderr, "[assets] Read %u of %u new or changed files\n", Done, Total);
		});
		if (!bScanned)
		{
			return CLI::Failed("Asset index scan failed: " + Index.GetError());
		}
		std::fprintf(stderr, "[assets] %u files; %u read, %u removed, %u unreadable\n", Stats.Files, Stats.Indexed, Stats.Removed, Stats.Failed);

		if (Options.AssetsAction == "reindex")
		{
			return Json{{"database", DatabasePath}, {"files", Stats.Files}, {"indexed", Stats.Indexed}, {"removed", Stats.Removed}, {"unreadable", Stats.Failed}};
		}

		if (Options.AssetsAction == "thumbnails")
		{
			u32 Total = 0, Made = 0;
			do
			{
				if (!Index.UpdateTextureThumbnails(16, nullptr, Made))
				{
					return CLI::Failed(Index.GetError());
				}
				Total += Made;
				if (Made > 0)
					std::fprintf(stderr, "[assets] Made %u texture thumbnails\n", Total);
			} while (Made > 0);
			return Json{{"database", DatabasePath}, {"texture_thumbnails_made", Total}};
		}

		if (Options.AssetsAction == "query")
		{
			std::vector<HAssetIndexAsset> Assets;
			if (!Index.Query(Options.AssetsArgument, Assets))
			{
				return CLI::Invalid(Index.GetError());
			}
			Json Items = Json::array();
			for (const HAssetIndexAsset& Asset : Assets)
				Items.push_back(Json{{"path", Asset.Path}, {"type", Asset.Type}, {"size_bytes", Asset.Size}});
			return Json{{"filter", Options.AssetsArgument}, {"count", Assets.size()}, {"assets", std::move(Items)}};
		}

		if (Options.AssetsAction == "info")
		{
			// Index paths are relative to Data; accept the same forms as inspect
			std::filesystem::path Path = Options.AssetsArgument;
			if (Path.is_absolute())
				Path = Path.lexically_normal().lexically_relative(DataRoot);
			else if (!Path.empty() && *Path.begin() == "Data")
				Path = Path.lexically_relative("Data");
			const std::string Relative = Path.lexically_normal().generic_string();

			HAssetIndexAsset Asset;
			std::string ReadError;
			if (!Index.GetAsset(Relative, Asset, &ReadError))
			{
				return CLI::Failed(Index.GetError());
			}
			std::vector<HAssetIndexFact> Facts;
			std::vector<std::string> Uses, UsedBy;
			if (!Index.GetFacts(Asset.Path, Facts) || !Index.GetDependencies(Asset.Path, false, Uses) || !Index.GetDependencies(Asset.Path, true, UsedBy))
			{
				return CLI::Failed(Index.GetError());
			}
			Json FactsJson = Json::object();
			for (const HAssetIndexFact& Fact : Facts)
				FactsJson[Fact.Key] = AssetIndexFactValue(Fact);
			return Json{
				{"path", Asset.Path}, {"type", Asset.Type}, {"size_bytes", Asset.Size},
				{"error", ReadError.empty() ? Json(nullptr) : Json(ReadError)},
				{"facts", std::move(FactsJson)}, {"uses", Uses}, {"used_by", UsedBy}
			};
		}

		// sql: on a second, read-only connection
		HAssetIndex ReadOnly;
		HAssetIndexSqlResult Result;
		if (!ReadOnly.Open(DataRoot.string(), DatabasePath, true) || !ReadOnly.RunReadOnlySql(Options.AssetsArgument, Result))
		{
			return CLI::Failed(ReadOnly.GetError());
		}
		Json Rows = Json::array();
		for (const auto& Row : Result.Rows)
		{
			Json Values = Json::array();
			for (const HAssetIndexSqlValue& Value : Row)
			{
				switch (Value.Kind)
				{
				case HAssetIndexSqlValue::EKind::Null: Values.push_back(nullptr); break;
				case HAssetIndexSqlValue::EKind::Integer: Values.push_back(Value.Integer); break;
				case HAssetIndexSqlValue::EKind::Real: Values.push_back(Value.Real); break;
				default: Values.push_back(Value.Text); break;
				}
			}
			Rows.push_back(std::move(Values));
		}
		return Json{{"columns", Result.Columns}, {"row_count", Result.Rows.size()}, {"rows", std::move(Rows)}};
	}
}

// A disengaged result leaves normal editor startup completely unchanged.
std::optional<int> Columbus::RunEditorCLI(int argc, char** argv, const std::string& DefaultProject)
{
	bool Requested = false;
	bool Help = false;
	for (int Index = 1; Index < argc; ++Index)
	{
		const std::string_view Arg(argv[Index]);
		Requested |= Arg == "--cli";
		Help |= Arg == "--help" || Arg == "-h" || Arg == "help";
	}
	if (!Requested) return std::nullopt;
	Log::AttachTerminal();
	// Rendering owns its options and command-specific help in a separate translation unit.
	if (const auto RenderingResult = RunRenderingCLI(argc, argv, DefaultProject)) return *RenderingResult;
	if (const auto WorldResult = RunWorldCLI(argc, argv, DefaultProject)) return *WorldResult;
	if (Help || argc == 2)
	{
		PrintHelp();
		return 0;
	}

	auto Parsed = ParseOptions(argc, argv);
	if (!Parsed)
	{
		std::fprintf(stderr, "CLI: %s\nUse --cli --help for usage.\n", Parsed.Failure.Message.c_str());
		return 2;
	}
	if (Parsed.Value->Project.empty())
		Parsed.Value->Project = DefaultProject;

	auto Execute = [&]() -> CLI::Result<Json>
	{
		const auto& Options = *Parsed.Value;
		std::filesystem::path Path;
		if (Options.Command == CliCommand::Inspect || Options.Command == CliCommand::EditTexture || Options.Command == CliCommand::EditMesh)
		{
			CLI_TRY(Resolved, ResolveAssetPath(Options));
			Path = std::move(Resolved);
		}
		else if (Options.Command == CliCommand::GenerateLightmapUVs || Options.Command == CliCommand::ResaveMeshes)
		{
			CLI_TRY(Resolved, ResolveAssetOrFolderPath(Options));
			Path = std::move(Resolved);
		}

		ScopedDiagnostics Diagnostics;
		CLI_CHECK(Diagnostics.Redirect());
		InitializeEngine(argc, argv);
		std::fflush(stdout);

		switch (Options.Command)
		{
		case CliCommand::Inspect: return InspectAsset(Path, Options.Full);
		case CliCommand::Reflection: return DumpReflection(Options.TypeSelector);
		case CliCommand::ImportTexture: return ImportTexture(Options);
		case CliCommand::ImportSound: return ImportSound(Options);
		case CliCommand::EditTexture: return EditTexture(Options, Path);
		case CliCommand::EditMesh: return EditMesh(Options, Path);
		case CliCommand::ImportGltf: return ImportGltf(Options);
		case CliCommand::GenerateLightmapUVs: return GenerateLightmapUVsCommand(Options, Path);
		case CliCommand::ResaveMeshes: return ResaveMeshesCommand(Path);
		case CliCommand::Assets: return AssetsCommand(Options);
		}

		return CLI::Failed("Unknown CLI command.");
	};

	auto Result = Execute();
	if (!Result)
	{
		std::fprintf(stderr, "CLI: %s\n", Result.Failure.Message.c_str());
		return Result.Failure.ExitCode;
	}

	// Commands that report per-item results return 1 when any item failed.
	const CliCommand Command = Parsed.Value->Command;
	const bool bReportsSuccess = Command == CliCommand::ImportGltf || Command == CliCommand::GenerateLightmapUVs || Command == CliCommand::ResaveMeshes;
	const int ExitCode = bReportsSuccess && !(*Result.Value)["success"].get<bool>() ? 1 : 0;
	std::cout << Result.Value->dump(2) << '\n';
	return std::cout.good() ? ExitCode : 1;
}

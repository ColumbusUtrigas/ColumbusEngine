#include "WorldTileFiles.h"
#include "EditorCLI.h"

#include "Core/Core.h"
#include "Core/Tasks.h"
#include "Graphics/Foliage.h"
#include "Scene/AssetIndex.h"
#include "Scene/MeshAsset.h"
#include "Scene/ThingsPhysics.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_set>

namespace Columbus::Editor
{

	using Json = nlohmann::json;

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Level files as text

	static bool ReadText(const std::filesystem::path& Path, std::string& Out)
	{
		std::ifstream Stream(Path, std::ios::binary);
		if (!Stream)
			return false;
		std::stringstream Buffer;
		Buffer << Stream.rdbuf();
		Out = Buffer.str();
		return true;
	}

	// Through a file next to it, so that a crash or an open editor never sees half of one
	static bool WriteText(const std::filesystem::path& Path, const std::string& Text)
	{
		std::error_code Code;
		std::filesystem::create_directories(Path.parent_path(), Code);
		std::filesystem::path Temporary = Path;
		Temporary += ".tmp";
		{
			std::ofstream Stream(Temporary, std::ios::binary);
			Stream << Text;
			Stream.close();
			if (Stream.fail())
				return false;
		}
		std::filesystem::rename(Temporary, Path, Code);
		if (Code)
		{
			std::error_code Ignored;
			std::filesystem::remove(Temporary, Ignored);
			return false;
		}
		return true;
	}

	static std::string ToText(const Json& Value)
	{
		return Value.dump(4, ' ', false, Json::error_handler_t::replace);
	}

	static std::string WithoutReturns(std::string Text)
	{
		std::erase(Text, '\r');
		return Text;
	}

	// A reference is "<type GUID>===<path>" for assets and "<type GUID>===<number>" for things
	static bool ParseReference(const Json& Value, std::string& Target, bool& bThing)
	{
		if (!Value.is_string())
			return false;
		const std::string& Text = Value.get_ref<const std::string&>();
		if (Text.size() <= 39 || Text.compare(36, 3, "===") != 0)
			return false;
		Target = Text.substr(39);
		bThing = std::all_of(Target.begin(), Target.end(), [](char C) { return C >= '0' && C <= '9'; });
		return true;
	}

	template <typename Fn>
	static void VisitReferences(Json& Value, const Fn& Visit)
	{
		if (Value.is_structured())
		{
			for (auto& Item : Value)
				VisitReferences(Item, Visit);
			return;
		}
		std::string Target;
		bool bThing = false;
		if (ParseReference(Value, Target, bThing))
			Visit(Value, Target, bThing);
	}

	static std::string GetAssetPath(const Json& Thing, const char* Field)
	{
		std::string Target;
		bool bThing = false;
		return Thing.contains(Field) && ParseReference(Thing[Field], Target, bThing) && !bThing ? Target : std::string();
	}

	static u64 GetNumber(const Json& Thing, const char* Field)
	{
		return Thing.contains(Field) && Thing[Field].is_number_unsigned() ? Thing[Field].get<u64>() : 0;
	}

	static std::string GetName(const Json& Thing)
	{
		return Thing.contains("Name") && Thing["Name"].is_string() ? Thing["Name"].get<std::string>() : std::string();
	}

	static const Reflection::Struct* GetType(const Json& Thing)
	{
		if (!Thing.is_object() || !Thing.contains("0_type_guid") || !Thing["0_type_guid"].is_string())
			return nullptr;
		return Reflection::FindStructByGuid(Thing["0_type_guid"].get_ref<const std::string&>().c_str());
	}

	template <typename T>
	static bool IsA(const Reflection::Struct* Type)
	{
		return Type != nullptr && (Type == Reflection::FindStruct<T>() || Reflection::HasParentType(Type, Reflection::FindStruct<T>()));
	}

	static Transform GetTransform(const Json& Thing)
	{
		Transform Result;
		if (Thing.contains("Trans"))
		{
			Json Copy = Thing["Trans"];
			Reflection_DeserialiseStructJson(Result, Copy);
		}
		Result.bDirty = true;
		Result.Update();
		return Result;
	}

	// Coordinates are kept to a hundredth of a millimetre, so that moving things between tiles and back
	// writes the same text
	static double RoundCoordinate(double Value)
	{
		const double Rounded = std::round(Value * 1e5) / 1e5;
		return Rounded == 0.0 ? 0.0 : Rounded; // not -0
	}

	static void MoveThing(Json& Thing, double X, double Y, double Z)
	{
		Json& Position = Thing["Trans"]["Position"];
		Position["X"] = RoundCoordinate(Position.value("X", 0.0) + X);
		Position["Y"] = RoundCoordinate(Position.value("Y", 0.0) + Y);
		Position["Z"] = RoundCoordinate(Position.value("Z", 0.0) + Z);
	}

	static void SetTransform(Json& Thing, const Transform& Value)
	{
		Json& Trans = Thing["Trans"];
		Trans["Position"] = { { "X", RoundCoordinate(Value.Position.X) }, { "Y", RoundCoordinate(Value.Position.Y) }, { "Z", RoundCoordinate(Value.Position.Z) } };
		Trans["Rotation"] = { { "X", Value.Rotation.X }, { "Y", Value.Rotation.Y }, { "Z", Value.Rotation.Z }, { "W", Value.Rotation.W } };
		Trans["Scale"]    = { { "X", Value.Scale.X }, { "Y", Value.Scale.Y }, { "Z", Value.Scale.Z } };
	}

	static void Include(Box& Bounds, bool& bHas, const Box& Other)
	{
		Bounds = bHas ? Box(Vector3::Min(Bounds.Min, Other.Min), Vector3::Max(Bounds.Max, Other.Max)) : Other;
		bHas = true;
	}

	// The same number for the same things on every run
	static u64 HashGuid(const std::string& Text)
	{
		u64 Hash = 14695981039346656037ull; // FNV-1a, mixed at the end
		for (const char C : Text)
			Hash = (Hash ^ (u8)C) * 1099511628211ull;
		Hash ^= Hash >> 33; Hash *= 0xff51afd7ed558ccdull;
		Hash ^= Hash >> 33; Hash *= 0xc4ceb9fe1a85ec53ull;
		Hash ^= Hash >> 33;
		return Hash != 0 ? Hash : 1;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Bounds

	HMeshBoundsFn MakeIndexedMeshBounds(const std::string& DataPath, const std::string& DatabasePath)
	{
		struct HMeshBox { Box Bounds; int Known = 0; };
		auto Known = std::make_shared<std::unordered_map<std::string, HMeshBox>>();

		HAssetIndex Index;
		HAssetIndexSqlResult Result;
		if (Index.Open(DataPath, DatabasePath, true) &&
			Index.RunReadOnlySql("SELECT path, key, number FROM asset_facts WHERE key LIKE 'BoundingBox.%'", Result))
		{
			for (const auto& Row : Result.Rows)
			{
				HMeshBox&          Mesh  = (*Known)[Row[0].Text];
				const std::string& Key   = Row[1].Text; // BoundingBox.Min.X
				const float        Value = Row[2].Kind == HAssetIndexSqlValue::EKind::Integer ? (float)Row[2].Integer : (float)Row[2].Real;
				if (Key.size() != 17)
					continue;
				Vector3& Corner = Key[13] == 'i' ? Mesh.Bounds.Min : Mesh.Bounds.Max;
				(Key.back() == 'X' ? Corner.X : Key.back() == 'Y' ? Corner.Y : Corner.Z) = Value;
				Mesh.Known++;
			}
		}

		return [Known, DataPath](const std::string& Path, Box& Out)
		{
			auto It = Known->find(Path);
			if (It == Known->end() || It->second.Known != 6)
			{
				HMeshBox Mesh;
				if (const std::unique_ptr<Mesh2> Asset{ LoadMeshAssetFromFile((std::filesystem::path(DataPath) / Path).string().c_str()) })
				{
					Mesh.Bounds = Asset->BoundingBox;
					Mesh.Known  = 6;
				}
				It = Known->insert_or_assign(Path, Mesh).first;
			}
			Out = It->second.Bounds;
			return It->second.Known == 6;
		};
	}

	const Json* HWorldTileFiles::GetPrefab(const std::string& Path)
	{
		auto It = Prefabs.find(Path);
		if (It == Prefabs.end())
		{
			std::string Text;
			ReadText(DataPath / Path, Text);
			It = Prefabs.emplace(Path, Json::parse(Text, nullptr, false)).first;
		}
		return It->second.is_object() && It->second.contains("things") ? &It->second : nullptr;
	}

	bool HWorldTileFiles::GetBounds(const Json& Thing, const Matrix& Parent, Box& Out)
	{
		const Reflection::Struct* Type = GetType(Thing);
		const Matrix World = Parent * GetTransform(Thing).GetMatrix();

		Box Local;
		if (IsA<AMeshInstance>(Type))
		{
			const std::string Mesh = GetAssetPath(Thing, "Mesh");
			if (Mesh.empty() || !MeshBounds(Mesh, Local))
				return false;
		}
		else if (IsA<AVolume>(Type) || IsA<AInvisibleWall>(Type))
		{
			Local = Box(Vector3(-0.5f), Vector3(0.5f));
		}
		else if (IsA<ALevelThing>(Type))
		{
			const std::string Path = GetAssetPath(Thing, "LevelAsset");
			auto It = PrefabBounds.find(Path);
			if (It == PrefabBounds.end())
			{
				It = PrefabBounds.emplace(Path, std::nullopt).first; // also if it contains itself
				Box  All;
				bool bHas = false;
				if (const Json* Prefab = GetPrefab(Path))
				{
					std::unordered_map<u64, const Json*> ByGuid;
					for (const Json& Inner : (*Prefab)["things"])
						ByGuid[GetNumber(Inner, "1_Guid")] = &Inner;
					for (const Json& Inner : (*Prefab)["things"])
					{
						Matrix InnerParent;
						int Depth = 0;
						for (auto Up = ByGuid.find(GetNumber(Inner, "1_Parent")); Up != ByGuid.end() && Depth++ < 64; Up = ByGuid.find(GetNumber(*Up->second, "1_Parent")))
							InnerParent = GetTransform(*Up->second).GetMatrix() * InnerParent;
						Box Bounds;
						if (GetBounds(Inner, InnerParent, Bounds))
							Include(All, bHas, Bounds);
					}
				}
				if (bHas)
					PrefabBounds[Path] = All;
				It = PrefabBounds.find(Path);
			}
			if (!It->second.has_value())
				return false;
			Local = *It->second;
		}
		else
		{
			return false;
		}
		Out = Local.CalcTransformedBox(World);
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Reading

	bool HWorldTileFiles::Init(const std::string& InLevelPath)
	{
		LevelPath = InLevelPath;
		if (!LevelPath.is_absolute())
			LevelPath = DataPath / LevelPath;
		if (LevelPath.extension() != ".clvl")
			return Fail("Expected a .clvl level: " + InLevelPath);

		std::error_code Code;
		if (!std::filesystem::exists(LevelPath, Code))
		{
			if (!SaveLevelFile(LevelPath.string().c_str(), HLevel(), {}))
				return Fail("Couldn't write " + LevelPath.string());
		}

		std::string Text;
		ReadText(LevelPath, Text);
		Json File = Json::parse(Text, nullptr, false);
		if (!File.is_object())
			return Fail("Not a level: " + LevelPath.string());
		if (!ReadWorldTileLayers(File).empty())
			return Fail("The level has tile layers already: " + LevelPath.string());

		WriteWorldTileLayers(GetDefaultWorldTileLayers(), File);
		if (!WriteText(LevelPath, ToText(File)))
			return Fail("Couldn't write " + LevelPath.string());
		return Open(LevelPath.string());
	}

	bool HWorldTileFiles::Open(const std::string& InLevelPath)
	{
		LevelPath = InLevelPath;
		if (!LevelPath.is_absolute())
			LevelPath = DataPath / LevelPath;

		std::string Text;
		if (!ReadText(LevelPath, Text))
			return Fail("Couldn't read the level " + LevelPath.string());
		Level = Json::parse(Text, nullptr, false);
		if (!Level.is_object())
			return Fail("Not a level: " + LevelPath.string());
		Layers = ReadWorldTileLayers(Level);
		if (Layers.empty())
			return Fail("The level has no tile layers (--cli world init gives it some): " + LevelPath.string());
		return true;
	}

	int HWorldTileFiles::FindLayer(const std::string& Name) const
	{
		for (int i = 0; i < (int)Layers.size(); i++)
		{
			if (Layers[i].Name == Name)
				return i;
		}
		return -1;
	}

	bool HWorldTileFiles::ReadFiles(const std::vector<HWorldTileFile>& Files, std::vector<Json>& Out)
	{
		Out.assign(Files.size(), Json());
		TaskSystem::Get().ParallelFor("Read tiles", (u32)Files.size(), 1, [&](u32 Begin, u32 End)
		{
			for (u32 i = Begin; i < End; i++)
			{
				std::string Text;
				if (ReadText(Files[i].Path, Text))
					Out[i] = Json::parse(Text, nullptr, false);
			}
		});
		for (size_t i = 0; i < Files.size(); i++)
		{
			if (!Out[i].is_object() || !Out[i].contains("things") || !Out[i]["things"].is_array())
				return Fail("Not a level: " + Files[i].Path.string());
		}
		return true;
	}

	bool HWorldTileFiles::ReadThings(const std::vector<HWorldTileFile>& Files, std::vector<HWorldTileThing>& Out)
	{
		std::vector<Json> Levels;
		if (!ReadFiles(Files, Levels))
			return false;
		for (size_t i = 0; i < Files.size(); i++)
		{
			const HWorldTileFile& File = Files[i];
			const double Size = Layers[File.Layer].TileSize;
			for (Json& Saved : Levels[i]["things"])
			{
				HWorldTileThing Thing;
				Thing.Json      = std::move(Saved);
				Thing.Guid      = GetNumber(Thing.Json, "1_Guid");
				Thing.Parent    = GetNumber(Thing.Json, "1_Parent");
				Thing.MapOffset = Vector3((float)(File.X * Size), 0.0f, (float)(File.Z * Size));
				Thing.Layer     = File.Layer;
				Thing.X         = File.X;
				Thing.Z         = File.Z;
				Thing.Source    = File.Source;
				if (Thing.Parent == 0)
					MoveThing(Thing.Json, File.X * Size, 0.0, File.Z * Size);
				Out.push_back(std::move(Thing));
			}
		}
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Writing

	// "12_-7.Towns_Foliage_00F3.cfoliage" belongs to the tile file 12_-7.Towns.clvl next to it
	// and so does "12_-7.Towns_Water_00F4.cwater"
	static std::string GetMapOwner(const std::filesystem::path& Path)
	{
		const std::string Name = Path.stem().string();
		const size_t      Cut  = Path.extension() == ".cfoliage" ? Name.rfind("_Foliage_") : Path.extension() == ".cwater" || Path.extension() == ".cas" ? Name.rfind("_Water_") : std::string::npos;
		return Cut != std::string::npos ? Name.substr(0, Cut) : std::string();
	}

	bool HWorldTileFiles::FindRoots(const std::vector<HWorldTileThing>& Things, std::vector<size_t>& OutRoots, std::vector<Box>& OutBounds, bool bStrict)
	{
		std::unordered_map<u64, size_t> ByGuid;
		for (size_t i = 0; i < Things.size(); i++)
			ByGuid[Things[i].Guid] = i;

		OutRoots.assign(Things.size(), 0);
		OutBounds.assign(Things.size(), Box());
		std::vector<char> HasBounds(Things.size(), 0);
		for (size_t i = 0; i < Things.size(); i++)
		{
			size_t Root = i;
			Matrix Parent;
			for (int Depth = 0; Things[Root].Parent != 0; Depth++)
			{
				const auto Up = ByGuid.find(Things[Root].Parent);
				if (Up == ByGuid.end() || Depth > 64)
				{
					if (bStrict)
						return Fail("The thing " + GetName(Things[i].Json) + " is attached to one that isn't put with it");
					break;
				}
				Root = Up->second;
				Parent = GetTransform(Things[Root].Json).GetMatrix() * Parent;
			}
			OutRoots[i] = Root;

			Box Bounds;
			if (GetBounds(Things[i].Json, Parent, Bounds))
			{
				bool bHas = HasBounds[Root] != 0;
				Include(OutBounds[Root], bHas, Bounds);
				HasBounds[Root] = 1;
			}
		}
		for (size_t i = 0; i < Things.size(); i++)
		{
			if (OutRoots[i] == i && !HasBounds[i])
			{
				const Vector3 Position = GetTransform(Things[i].Json).Position;
				OutBounds[i] = Box(Position, Position);
			}
		}
		return true;
	}

	void HWorldTileFiles::Place(HWorldTileThing& Thing, const Box& Bounds, int Layer, bool bForceLayer)
	{
		const float Size = std::max(Bounds.CalcSize().X, Bounds.CalcSize().Z);
		if (Size > Layers[Layer].TileSize && !bForceLayer)
		{
			// The smallest tiles it fits in, else the largest
			for (int Other = 0; Other < (int)Layers.size(); Other++)
			{
				const float Now = Layers[Layer].TileSize, Then = Layers[Other].TileSize;
				if (Size > Now ? Then > Now : Then >= Size && Then < Now)
					Layer = Other;
			}
		}
		Thing.Layer = Layer;
		Thing.X = (int)std::floor(Bounds.CalcCenter().X / Layers[Layer].TileSize);
		Thing.Z = (int)std::floor(Bounds.CalcCenter().Z / Layers[Layer].TileSize);
	}

	bool HWorldTileFiles::Write(std::vector<HWorldTileThing>& Things, const std::vector<HWorldTileFile>& Old, bool bDryRun, Json& Report, const std::filesystem::path& OutFolder)
	{
		const bool bElsewhere = !OutFolder.empty();
		const std::filesystem::path Folder = bElsewhere ? OutFolder : GetWorldTilesFolder(LevelPath);
		std::map<std::filesystem::path, Json> Files;
		std::vector<std::pair<std::filesystem::path, std::unique_ptr<HFoliageHeightmap>>> Maps;
		std::vector<std::pair<std::filesystem::path, std::filesystem::path>> WaterMaps; // from, to
		std::set<std::filesystem::path> KeptMaps;

		Json   Header;
		HLevel Empty;
		Reflection_SerialiseStructJson(Empty, Header);
		Header["things"] = Json::array();

		std::map<std::string, u64> CountByLayer;
		for (HWorldTileThing& Thing : Things)
		{
			const HWorldTileLayer& Layer = Layers[Thing.Layer];
			const double CornerX = Thing.X * (double)Layer.TileSize, CornerZ = Thing.Z * (double)Layer.TileSize;
			const std::filesystem::path Path = Folder / Layer.Name / (MakeWorldTileName(Thing.X, Thing.Z, Thing.Source) + ".clvl");

			// A volume's captured ground moves with it into a file of its own
			const std::string MapPath = GetAssetPath(Thing.Json, "Heightmap");
			if (!MapPath.empty() && IsA<AFoliageVolume>(GetType(Thing.Json)))
			{
				char Suffix[64];
				snprintf(Suffix, sizeof(Suffix), "_Foliage_%016llX.cfoliage", (unsigned long long)Thing.Guid);
				const std::filesystem::path NewPath = Path.parent_path() / (Path.stem().string() + Suffix);
				const Vector3 Shift = Thing.MapOffset - Vector3((float)CornerX, 0.0f, (float)CornerZ);
				const bool    bStays = Shift == Vector3() && (bElsewhere || (DataPath / MapPath).lexically_normal() == NewPath.lexically_normal());
				if (!bStays)
				{
					std::unique_ptr<HFoliageHeightmap> Map(LoadFoliageHeightmapFromFile((DataPath / MapPath).string().c_str()));
					if (Map == nullptr)
						return Fail("Couldn't read the foliage map " + MapPath + " of " + GetName(Thing.Json));
					Map->Captured.Position += Shift;
					Maps.emplace_back(NewPath, std::move(Map));
				}
				if (!bStays || !bElsewhere) // else the level's own still fits
				{
					KeptMaps.insert(NewPath);
					const std::string Type = Thing.Json["Heightmap"].get<std::string>().substr(0, 39);
					Thing.Json["Heightmap"] = Type + NewPath.lexically_relative(DataPath).generic_string();
				}
			}

			// So do a water's map and its shaped mesh, which are relative to the water
			for (const auto& [Field, Extension] : { std::pair("Map", "cwater"), std::pair("ShapedMesh", "cas") })
			{
				const std::string WaterPath = GetAssetPath(Thing.Json, Field);
				if (WaterPath.empty() || !IsA<AWater>(GetType(Thing.Json)))
					continue;
				char Suffix[64];
				snprintf(Suffix, sizeof(Suffix), "_Water_%016llX.%s", (unsigned long long)Thing.Guid, Extension);
				const std::filesystem::path OldPath = DataPath / WaterPath, NewPath = Path.parent_path() / (Path.stem().string() + Suffix);
				if (!bElsewhere) // else the level's own still fits
				{
					std::error_code Code;
					KeptMaps.insert(NewPath);
					if (OldPath.lexically_normal() != NewPath.lexically_normal())
					{
						if (!std::filesystem::exists(OldPath, Code))
						{
							// It is being baked right now, or was lost: nothing to move, and no reason not to save the rest
							Log::Warning("The baked water %s of %s isn't there", WaterPath.c_str(), GetName(Thing.Json).c_str());
							continue;
						}
						WaterMaps.emplace_back(OldPath, NewPath);
					}
					const std::string Type = Thing.Json[Field].get<std::string>().substr(0, 39);
					Thing.Json[Field] = Type + NewPath.lexically_relative(DataPath).generic_string();
				}
			}

			if (Thing.Parent == 0)
				MoveThing(Thing.Json, -CornerX, 0.0, -CornerZ);
			auto& File = Files.try_emplace(Path, Header).first->second;
			File["things"].push_back(std::move(Thing.Json));
			CountByLayer[Layer.Name]++;
		}

		// Only what changed, so that the editor and git see that much
		size_t Written = 0, Same = 0, Removed = 0;
		for (const auto& [Path, File] : Files)
		{
			const std::string Text = ToText(File);
			std::string Before;
			if (ReadText(Path, Before) && WithoutReturns(std::move(Before)) == Text)
			{
				Same++;
				continue;
			}
			Written++;
			if (!bDryRun && !WriteText(Path, Text))
				return Fail("Couldn't write " + Path.string());
		}
		for (const auto& [Path, Map] : Maps)
		{
			if (!bDryRun && !SaveFoliageHeightmapToFile(*Map, Path.string().c_str()))
				return Fail("Couldn't write " + Path.string());
		}
		for (const auto& [From, To] : WaterMaps)
		{
			std::error_code Code;
			if (!bDryRun)
				std::filesystem::create_directories(To.parent_path(), Code);
			if (!bDryRun && !std::filesystem::copy_file(From, To, std::filesystem::copy_options::overwrite_existing, Code))
				return Fail("Couldn't write " + To.string());
		}

		if (bElsewhere)
		{
			for (const HWorldTileFile& File : Old)
			{
				const std::filesystem::path Path = Folder / Layers[File.Layer].Name / File.Path.filename();
				if (!Files.contains(Path) && !WriteText(Path, ToText(Header)))
					return Fail("Couldn't write " + Path.string());
			}
			return true;
		}

		for (const HWorldTileFile& File : Old)
		{
			std::error_code Code;
			if (!Files.contains(File.Path))
			{
				Removed++;
				if (!bDryRun && !std::filesystem::remove(File.Path, Code))
					return Fail("Couldn't remove " + File.Path.string());
			}
		}
		// Maps of the files written or removed here that no volume has any more
		std::set<std::pair<std::filesystem::path, std::string>> Owners;
		for (const HWorldTileFile& File : Old)
			Owners.insert({ File.Path.parent_path(), File.Path.stem().string() });
		for (const HWorldTileLayer& Layer : Layers)
		{
			std::error_code Code;
			std::vector<std::filesystem::path> Stale;
			for (const auto& Entry : std::filesystem::directory_iterator(Folder / Layer.Name, Code))
			{
				if (Owners.contains({ Folder / Layer.Name, GetMapOwner(Entry.path()) }) && !KeptMaps.contains(Entry.path()))
					Stale.push_back(Entry.path());
			}
			for (const std::filesystem::path& Path : Stale)
			{
				if (!bDryRun)
					std::filesystem::remove(Path, Code);
			}
		}

		Report["things"] = CountByLayer;
		Report["files"]  = { { "written", Written }, { "unchanged", Same }, { "removed", Removed } };
		if (bDryRun)
			Report["dry_run"] = true;
		return true;
	}

	bool HWorldTileFiles::Put(const Json& Input, const HPutOptions& Options, Json& Report)
	{
		if (!Input.is_array())
			return Fail("Expected a list of things");
		if (!std::all_of(Options.Source.begin(), Options.Source.end(), [](unsigned char C) { return std::isalnum(C) || C == '_' || C == '-'; }) || Options.Source.find("_Foliage_") != std::string::npos || Options.Source.find("_Water_") != std::string::npos)
			return Fail("A source is a name of letters, digits, _ and -: " + Options.Source);
		const int WantedLayer = Options.Layer.empty() ? 0 : FindLayer(Options.Layer);
		if (WantedLayer < 0)
			return Fail("The level has no tile layer " + Options.Layer);

		// What comes in. Instances larger than a tile are opened, again for what is in them.
		const float TileSize = Layers[WantedLayer].TileSize;
		std::vector<HWorldTileThing> Things;
		std::unordered_set<u64> Incoming;
		std::vector<std::string> Repeated;
		Json Split = Json::array();
		const auto Add = [&](Json Thing, const Vector3& MapOffset)
		{
			HWorldTileThing New;
			New.Json      = std::move(Thing);
			New.Guid      = GetNumber(New.Json, "1_Guid");
			New.Parent    = GetNumber(New.Json, "1_Parent");
			New.MapOffset = MapOffset;
			New.Source    = Options.Source;
			if (New.Guid == 0 || !Incoming.insert(New.Guid).second)
				Repeated.push_back(GetName(New.Json) + " (" + std::to_string(New.Guid) + ")");
			Things.push_back(std::move(New));
		};
		const auto Open = [&](const auto& Self, const Json& Thing, const Vector3& MapOffset, int Depth) -> void
		{
			Box Bounds;
			const bool bLarge = Options.bSplitPrefabs && Depth < 16 && GetNumber(Thing, "1_Parent") == 0 && IsA<ALevelThing>(GetType(Thing)) && GetBounds(Thing, Matrix(), Bounds) &&
				std::max(Bounds.CalcSize().X, Bounds.CalcSize().Z) > TileSize;
			const Json* Prefab = bLarge ? GetPrefab(GetAssetPath(Thing, "LevelAsset")) : nullptr;
			if (Prefab == nullptr || (Prefab->contains("InstanceTemplate") && !(*Prefab)["InstanceTemplate"].is_null())) // one with a type of its own does something
			{
				Add(Thing, MapOffset);
				return;
			}

			Split.push_back(GetName(Thing));
			const Transform Place = GetTransform(Thing);
			const Quaternion& R = Place.Rotation;
			const bool bMovedOnly = Place.Scale == Vector3(1.0f) && R.X == 0 && R.Y == 0 && R.Z == 0;
			std::unordered_map<u64, u64> NewGuids;
			for (const Json& Inner : (*Prefab)["things"])
			{
				const u64 Guid = GetNumber(Inner, "1_Guid");
				NewGuids[Guid] = HashGuid(Options.Source + "/" + std::to_string(GetNumber(Thing, "1_Guid")) + "/" + std::to_string(Guid));
			}
			for (Json Inner : (*Prefab)["things"])
			{
				Inner["1_Guid"] = NewGuids[GetNumber(Inner, "1_Guid")];
				const u64 Parent = GetNumber(Inner, "1_Parent");
				if (Parent != 0 && NewGuids.contains(Parent))
					Inner["1_Parent"] = NewGuids[Parent];
				else
					Inner.erase("1_Parent");
				VisitReferences(Inner, [&](Json& Value, const std::string& Target, bool bThing)
				{
					const auto Found = bThing ? NewGuids.find(std::strtoull(Target.c_str(), nullptr, 10)) : NewGuids.end();
					if (Found != NewGuids.end())
						Value = Value.get<std::string>().substr(0, 39) + std::to_string(Found->second);
				});
				if (!Inner.contains("1_Parent"))
				{
					if (bMovedOnly)
					{
						MoveThing(Inner, Place.Position.X, Place.Position.Y, Place.Position.Z);
					}
					else
					{
						Transform World;
						World.SetFromMatrix(Place.GetMatrix() * GetTransform(Inner).GetMatrix());
						SetTransform(Inner, World);
					}
				}
				Self(Self, Inner, MapOffset + Place.Position, Depth + 1);
			}
		};
		for (const Json& Thing : Input)
		{
			Json Moved = Thing;
			if (GetType(Moved) == nullptr)
				return Fail("A thing has no known type: " + GetName(Moved));
			if (GetNumber(Moved, "1_Parent") == 0)
				MoveThing(Moved, Options.Offset.X, Options.Offset.Y, Options.Offset.Z);
			Open(Open, Moved, Options.Offset, 0);
		}
		if (!Options.Source.empty() && !Options.bKeepGuids && Repeated.empty())
		{
			const auto GetNew = [&](u64 Guid) { return HashGuid(Options.Source + "/" + std::to_string(Guid)); };
			std::unordered_set<u64> New;
			for (HWorldTileThing& Thing : Things)
			{
				VisitReferences(Thing.Json, [&](Json& Value, const std::string& Target, bool bThing)
				{
					const u64 Guid = bThing ? std::strtoull(Target.c_str(), nullptr, 10) : 0;
					if (Guid != 0 && Incoming.contains(Guid))
						Value = Value.get<std::string>().substr(0, 39) + std::to_string(GetNew(Guid));
				});
				if (Thing.Parent != 0)
					Thing.Json["1_Parent"] = Thing.Parent = GetNew(Thing.Parent);
				Thing.Json["1_Guid"] = Thing.Guid = GetNew(Thing.Guid);
				New.insert(Thing.Guid);
			}
			Incoming = std::move(New);
		}
		if (!Repeated.empty())
			return Fail("Things need a GUID (1_Guid) of their own; " + std::to_string(Repeated.size()) + " haven't, such as " + Repeated[0]);

		// Attached things go where the first they hang on goes
		std::vector<size_t> Roots;
		std::vector<Box>    Bounds;
		if (!FindRoots(Things, Roots, Bounds, true))
			return false;
		Json Moved = Json::array();
		size_t MovedCount = 0;
		for (size_t i = 0; i < Things.size(); i++)
		{
			if (Roots[i] != i)
				continue;
			Place(Things[i], Bounds[i], WantedLayer, Options.bForceLayer);
			if (Things[i].Layer != WantedLayer && MovedCount++ < 20)
			{
				const float Size = std::max(Bounds[i].CalcSize().X, Bounds[i].CalcSize().Z);
				Moved.push_back({ { "name", GetName(Things[i].Json) }, { "size", std::round(Size) }, { "layer", Layers[Things[i].Layer].Name } });
			}
		}
		for (size_t i = 0; i < Things.size(); i++)
		{
			Things[i].Layer = Things[Roots[i]].Layer;
			Things[i].X     = Things[Roots[i]].X;
			Things[i].Z     = Things[Roots[i]].Z;
		}

		// What is there. By hand: things not put again stay, unless they hang on one that is.
		std::vector<HWorldTileFile> Mine, Others;
		for (HWorldTileFile& File : FindWorldTileFiles(LevelPath.string(), Layers))
			(File.Source == Options.Source ? Mine : Others).push_back(std::move(File));
		if (Options.Source.empty())
		{
			std::vector<HWorldTileThing> There;
			if (!ReadThings(Mine, There))
				return false;
			std::unordered_set<u64> Gone;
			for (bool bMore = true; std::exchange(bMore, false);)
			{
				for (const HWorldTileThing& Thing : There)
				{
					if ((Incoming.contains(Thing.Guid) || (Thing.Parent != 0 && Gone.contains(Thing.Parent))) && Gone.insert(Thing.Guid).second)
						bMore = true;
				}
			}
			std::erase_if(There, [&](const HWorldTileThing& Thing) { return Gone.contains(Thing.Guid); });
			There.insert(There.end(), std::make_move_iterator(Things.begin()), std::make_move_iterator(Things.end()));
			Things = std::move(There);
		}

		// A GUID is one thing's in the whole world
		std::vector<Json> OtherLevels;
		if (!ReadFiles(Others, OtherLevels))
			return false;

		// What someone made theirs in the editor isn't the script's any more
		if (!Options.Source.empty() && !Options.bKeepGuids)
		{
			std::unordered_set<u64> ByHand;
			const auto AddByHand = [&](const Json& File)
			{
				if (!File.contains("things"))
					return;
				for (const Json& Thing : File["things"])
					ByHand.insert(GetNumber(Thing, "1_Guid"));
			};
			AddByHand(Level);
			for (size_t i = 0; i < Others.size(); i++)
			{
				if (Others[i].Source.empty())
					AddByHand(OtherLevels[i]);
			}
			std::unordered_set<size_t> Theirs;
			for (size_t i = 0; i < Things.size(); i++)
			{
				if (ByHand.contains(Things[i].Guid))
					Theirs.insert(Roots[i]);
			}
			std::vector<HWorldTileThing> Rest;
			for (size_t i = 0; i < Things.size(); i++)
			{
				if (Theirs.contains(Roots[i]))
					Incoming.erase(Things[i].Guid);
				else
					Rest.push_back(std::move(Things[i]));
			}
			if (!Theirs.empty())
				Report["left_to_those_who_changed_them"] = Theirs.size();
			Things = std::move(Rest);
		}

		std::string Taken;
		size_t TakenCount = 0;
		const auto CheckTaken = [&](const Json& File, const std::string& Where)
		{
			if (!File.contains("things"))
				return;
			for (const Json& Thing : File["things"])
			{
				if (Incoming.contains(GetNumber(Thing, "1_Guid")) && TakenCount++ == 0)
					Taken = std::to_string(GetNumber(Thing, "1_Guid")) + " is " + GetName(Thing) + " in " + Where;
			}
		};
		CheckTaken(Level, LevelPath.filename().string());
		for (size_t i = 0; i < Others.size(); i++)
			CheckTaken(OtherLevels[i], Layers[Others[i].Layer].Name + "/" + Others[i].Path.filename().string());
		if (TakenCount > 0)
			return Fail(std::to_string(TakenCount) + " GUIDs are other things' already: " + Taken);

		if (!Split.empty())
			Report["split_prefabs"] = Split;
		if (MovedCount > 0)
			Report["too_large_for_layer"] = { { "count", MovedCount }, { "first", Moved } };
		return Write(Things, Mine, Options.bDryRun, Report);
	}

	bool HWorldTileFiles::ApplyEdits(const HEdits& Edits, Json& Report)
	{
		std::vector<HWorldTileThing> Things;
		std::unordered_map<u64, size_t> Incoming;
		for (const Json& Saved : Edits.Things)
		{
			HWorldTileThing Thing;
			Thing.Json   = Saved;
			Thing.Guid   = GetNumber(Saved, "1_Guid");
			Thing.Parent = GetNumber(Saved, "1_Parent");
			if (const auto Offset = Edits.MapOffsets.find(Thing.Guid); Offset != Edits.MapOffsets.end())
				Thing.MapOffset = Offset->second;
			if (!Incoming.emplace(Thing.Guid, Things.size()).second)
				return Fail("The same thing twice: " + GetName(Saved));
			Things.push_back(std::move(Thing));
		}
		std::vector<size_t> Roots;
		std::vector<Box>    Bounds;
		if (!FindRoots(Things, Roots, Bounds, true))
			return false;

		// Their files so far, and the ones they go to
		std::error_code Code;
		std::map<std::filesystem::path, HWorldTileFile> Files;
		for (const HWorldTileFile& File : Edits.Files)
		{
			if (std::filesystem::exists(File.Path, Code))
				Files.emplace(File.Path, File);
		}
		for (size_t i = 0; i < Things.size(); i++)
		{
			if (Roots[i] != i)
				continue;
			const auto Layer = Edits.Layers.find(Things[i].Guid);
			const bool bChosen = Layer != Edits.Layers.end() && Layer->second >= 0 && Layer->second < (int)Layers.size();
			Place(Things[i], Bounds[i], bChosen ? Layer->second : 0, bChosen);
		}
		for (size_t i = 0; i < Things.size(); i++)
		{
			const HWorldTileThing& Root = Things[Roots[i]];
			Things[i].Layer = Root.Layer;
			Things[i].X     = Root.X;
			Things[i].Z     = Root.Z;
			const std::filesystem::path Path = GetWorldTilesFolder(LevelPath) / Layers[Root.Layer].Name / (MakeWorldTileName(Root.X, Root.Z, "") + ".clvl");
			if (std::filesystem::exists(Path, Code))
				Files.emplace(Path, HWorldTileFile{ Root.Layer, Root.X, Root.Z, "", Path });
		}

		std::vector<HWorldTileFile> Old;
		for (const auto& [Path, File] : Files)
			Old.push_back(File);
		std::vector<HWorldTileThing> There;
		if (!ReadThings(Old, There))
			return false;

		std::unordered_set<u64> Gone(Edits.Removed.begin(), Edits.Removed.end());
		for (bool bMore = true; std::exchange(bMore, false);)
		{
			for (const HWorldTileThing& Thing : There)
			{
				if (Thing.Parent != 0 && Gone.contains(Thing.Parent) && !Incoming.contains(Thing.Guid) && Gone.insert(Thing.Guid).second)
					bMore = true;
			}
		}

		// Changed ones stay where they are in their file, so that its text changes little
		std::vector<char> Used(Things.size(), 0);
		std::vector<HWorldTileThing> Result;
		for (HWorldTileThing& Thing : There)
		{
			if (const auto New = Incoming.find(Thing.Guid); New != Incoming.end())
			{
				const HWorldTileThing& Changed = Things[New->second];
				if (Used[New->second] || std::tie(Changed.Layer, Changed.X, Changed.Z, Changed.Source) != std::tie(Thing.Layer, Thing.X, Thing.Z, Thing.Source))
					continue;
				Used[New->second] = 1;
				Result.push_back(Changed);
			}
			else if (!Gone.contains(Thing.Guid))
			{
				Result.push_back(std::move(Thing));
			}
		}
		for (size_t i = 0; i < Things.size(); i++)
		{
			if (!Used[i])
				Result.push_back(std::move(Things[i]));
		}
		return Write(Result, Old, false, Report, Edits.Folder);
	}

	bool HWorldTileFiles::Retile(const std::string& LayerName, float TileSize, bool bDryRun, Json& Report)
	{
		const int Layer = FindLayer(LayerName);
		if (Layer < 0)
			return Fail("The level has no tile layer " + LayerName);
		if (!(TileSize >= 16.0f && TileSize <= 65536.0f))
			return Fail("A tile size is 16 to 65536 metres");

		std::vector<HWorldTileFile> Files = FindWorldTileFiles(LevelPath.string(), Layers);
		std::erase_if(Files, [&](const HWorldTileFile& File) { return File.Layer != Layer; });
		std::vector<HWorldTileThing> Things;
		if (!ReadThings(Files, Things))
			return false;

		Layers[Layer].TileSize = TileSize;
		std::vector<size_t> Roots;
		std::vector<Box>    Bounds;
		FindRoots(Things, Roots, Bounds, false);
		for (size_t i = 0; i < Things.size(); i++)
			Place(Things[i], Bounds[Roots[i]], Layer, true);

		if (!Write(Things, Files, bDryRun, Report))
			return false;
		if (!bDryRun)
		{
			WriteWorldTileLayers(Layers, Level);
			if (!WriteText(LevelPath, ToText(Level)))
				return Fail("The tiles are written, but not their new size: couldn't write " + LevelPath.string());
		}
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Looking

	bool HWorldTileFiles::Query(const HQueryOptions& Options, Json& Report)
	{
		if (!Options.Layer.empty() && FindLayer(Options.Layer) < 0)
			return Fail("The level has no tile layer " + Options.Layer);

		// Things reach over the edge of their tile by up to half of it
		std::vector<HWorldTileFile> Files = FindWorldTileFiles(LevelPath.string(), Layers);
		std::erase_if(Files, [&](const HWorldTileFile& File)
		{
			const HWorldTileLayer& Layer = Layers[File.Layer];
			if ((!Options.Layer.empty() && Layer.Name != Options.Layer) || (!Options.Source.empty() && File.Source != Options.Source))
				return true;
			const float X = std::max({ File.X * Layer.TileSize - Options.X, Options.X - (File.X + 1) * Layer.TileSize, 0.0f });
			const float Z = std::max({ File.Z * Layer.TileSize - Options.Z, Options.Z - (File.Z + 1) * Layer.TileSize, 0.0f });
			return Options.Radius > 0.0f && std::sqrt(X * X + Z * Z) > Options.Radius + Layer.TileSize * 0.5f;
		});

		std::vector<HWorldTileThing> Things;
		if (!ReadThings(Files, Things))
			return false;
		if (Options.Layer.empty() && Options.Source.empty() && Level.contains("things"))
		{
			for (const Json& Saved : Level["things"])
			{
				HWorldTileThing Thing;
				Thing.Json   = Saved;
				Thing.Guid   = GetNumber(Saved, "1_Guid");
				Thing.Parent = GetNumber(Saved, "1_Parent");
				Things.push_back(std::move(Thing));
			}
		}

		std::unordered_map<u64, const Json*> ByGuid;
		for (const HWorldTileThing& Thing : Things)
			ByGuid[Thing.Guid] = &Thing.Json;

		const auto Round = [](float Value) { return std::round(Value * 1000.0) / 1000.0; };
		Json   Found = Json::array();
		size_t Count = 0;
		std::map<std::string, size_t> CountByTile;
		for (const HWorldTileThing& Thing : Things)
		{
			const std::string Name = GetName(Thing.Json);
			if (!Options.Name.empty() && Name.find(Options.Name) == std::string::npos)
				continue;

			Matrix Parent;
			u64 Up = Thing.Parent;
			for (int Depth = 0; Up != 0 && ByGuid.contains(Up) && Depth < 64; Depth++)
			{
				Parent = GetTransform(*ByGuid[Up]).GetMatrix() * Parent;
				Up = GetNumber(*ByGuid[Up], "1_Parent");
			}
			Box Bounds;
			Transform Place;
			Place.SetFromMatrix(Parent * GetTransform(Thing.Json).GetMatrix());
			const Vector3 Position = Place.Position;
			const bool bHasBounds = GetBounds(Thing.Json, Parent, Bounds);
			if (!bHasBounds)
				Bounds = Box(Position, Position);
			const float X = std::max({ Bounds.Min.X - Options.X, Options.X - Bounds.Max.X, 0.0f });
			const float Z = std::max({ Bounds.Min.Z - Options.Z, Options.Z - Bounds.Max.Z, 0.0f });
			if (Options.Radius > 0.0f && std::sqrt(X * X + Z * Z) > Options.Radius)
				continue;

			const std::string Tile = Thing.Layer < 0 ? "" : Layers[Thing.Layer].Name + "/" + MakeWorldTileName(Thing.X, Thing.Z, Thing.Source);
			CountByTile[Tile.empty() ? "(level)" : Tile]++;
			if (Count++ >= Options.Limit)
				continue;

			Json Entry;
			Entry["guid"] = Thing.Guid;
			Entry["name"] = Name;
			Entry["tile"] = Tile;
			if (const Reflection::Struct* Type = GetType(Thing.Json))
				Entry["type"] = Type->Name;
			Entry["position"] = { Round(Position.X), Round(Position.Y), Round(Position.Z) };
			if (bHasBounds)
			{
				Entry["min"] = { Round(Bounds.Min.X), Round(Bounds.Min.Y), Round(Bounds.Min.Z) };
				Entry["max"] = { Round(Bounds.Max.X), Round(Bounds.Max.Y), Round(Bounds.Max.Z) };
			}
			for (const char* Field : { "Mesh", "LevelAsset" })
			{
				if (const std::string Path = GetAssetPath(Thing.Json, Field); !Path.empty())
					Entry["asset"] = Path;
			}
			Found.push_back(std::move(Entry));
		}
		Report["count"]  = Count;
		Report["tiles"]  = CountByTile;
		Report["things"] = std::move(Found);
		return true;
	}

	bool HWorldTileFiles::Check(Json& Report)
	{
		std::vector<std::filesystem::path> Unknown;
		std::vector<HWorldTileFile> Files = FindWorldTileFiles(LevelPath.string(), Layers, &Unknown);
		Json Errors = Json::array(), Warnings = Json::array();
		size_t ErrorCount = 0, WarningCount = 0;
		const auto Say = [](Json& List, size_t& Count, const std::string& Text)
		{
			if (Count++ < 100)
				List.push_back(Text);
		};
		for (const std::filesystem::path& Path : Unknown)
			Say(Errors, ErrorCount, "Not a tile of any layer: " + Path.lexically_relative(GetWorldTilesFolder(LevelPath)).generic_string());

		std::vector<HWorldTileThing> Things;
		for (const HWorldTileFile& File : Files)
		{
			if (!ReadThings({ File }, Things))
				Say(Errors, ErrorCount, Error);
		}
		const auto Where = [&](const HWorldTileThing& Thing)
		{
			return GetName(Thing.Json) + " (" + std::to_string(Thing.Guid) + ") in " + (Thing.Layer < 0 ? LevelPath.filename().string() : Layers[Thing.Layer].Name + "/" + MakeWorldTileName(Thing.X, Thing.Z, Thing.Source));
		};
		if (Level.contains("things"))
		{
			for (const Json& Saved : Level["things"])
			{
				HWorldTileThing Thing;
				Thing.Json   = Saved;
				Thing.Guid   = GetNumber(Saved, "1_Guid");
				Thing.Parent = GetNumber(Saved, "1_Parent");
				Things.push_back(std::move(Thing));
			}
		}

		std::unordered_map<u64, const HWorldTileThing*> ByGuid;
		for (const HWorldTileThing& Thing : Things)
		{
			const auto [It, bNew] = ByGuid.emplace(Thing.Guid, &Thing);
			if (Thing.Guid == 0)
				Say(Errors, ErrorCount, "No GUID: " + Where(Thing));
			else if (!bNew)
				Say(Errors, ErrorCount, "The same GUID twice: " + Where(*It->second) + " and " + Where(Thing));
		}

		std::unordered_map<std::string, bool> Exists;
		for (HWorldTileThing& Thing : Things)
		{
			if (GetType(Thing.Json) == nullptr)
				Say(Warnings, WarningCount, "Unknown type, fine if the game has it: " + Where(Thing));
			VisitReferences(Thing.Json, [&](Json&, const std::string& Target, bool bThing)
			{
				if (bThing)
				{
					const u64 Guid = std::strtoull(Target.c_str(), nullptr, 10);
					if (Guid != 0 && !ByGuid.contains(Guid))
						Say(Warnings, WarningCount, "Refers to a thing that isn't there, " + Target + ": " + Where(Thing));
					return;
				}
				auto It = Exists.find(Target);
				if (It == Exists.end())
				{
					std::error_code Code;
					It = Exists.emplace(Target, std::filesystem::exists(DataPath / Target, Code)).first;
				}
				if (!It->second)
					Say(Errors, ErrorCount, "Missing asset " + Target + ": " + Where(Thing));
			});
			if (Thing.Parent != 0)
			{
				const auto Parent = ByGuid.find(Thing.Parent);
				if (Parent == ByGuid.end() || std::tie(Parent->second->Layer, Parent->second->X, Parent->second->Z, Parent->second->Source) != std::tie(Thing.Layer, Thing.X, Thing.Z, Thing.Source))
					Say(Errors, ErrorCount, "Attached to a thing that isn't in its file: " + Where(Thing));
				continue;
			}
			Box Bounds;
			if (Thing.Layer < 0 || !GetBounds(Thing.Json, Matrix(), Bounds))
				continue;
			const float TileSize = Layers[Thing.Layer].TileSize;
			if (std::max(Bounds.CalcSize().X, Bounds.CalcSize().Z) > TileSize)
				Say(Warnings, WarningCount, "Larger than its tile: " + Where(Thing));
			const float X = std::max({ Thing.X * TileSize - Bounds.Max.X, Bounds.Min.X - (Thing.X + 1) * TileSize, 0.0f });
			const float Z = std::max({ Thing.Z * TileSize - Bounds.Max.Z, Bounds.Min.Z - (Thing.Z + 1) * TileSize, 0.0f });
			if (X > 0.0f || Z > 0.0f)
				Say(Errors, ErrorCount, "Outside its tile, put it again: " + Where(Thing));
		}

		Report["success"]  = ErrorCount == 0;
		Report["files"]    = Files.size();
		Report["things"]   = Things.size();
		Report["errors"]   = { { "count", ErrorCount }, { "first", Errors } };
		Report["warnings"] = { { "count", WarningCount }, { "first", Warnings } };
		return true;
	}

}

///////////////////////////////////////////////////////////////////////////////////////////////////
// --cli world

namespace Columbus
{

	static void PrintWorldHelp()
	{
		std::puts(
			"Usage: <editor> [--project=<directory>] --cli world <command> <level.clvl> ...\n\n"
			"A world is a level with tile layers: Levels/Japan.clvl and, for each layer, a folder of\n"
			"level files, one for each tile: Levels/Japan.tiles/<layer>/<x>_<z>[.<source>].clvl.\n"
			"These commands take and give positions in the world. Levels are from Data/. All print JSON.\n\n"
			"  init <level>                 gives a level the default layers; makes it if it isn't there\n"
			"  put <level> <things.clvl>    puts the things of a level file into the tiles they are in\n"
			"      --source=<name>          they are this script's: all it put before is replaced, and\n"
			"                               nothing else. Its GUIDs (1_Guid) only have to differ from each\n"
			"                               other: the world gets others made from them, the same every\n"
			"                               time, unless --keep-guids. Without a source they join what is\n"
			"                               made by hand, replacing things with the same GUID.\n"
			"      --layer=<name>           default: the level's first. Things larger than its tiles go to\n"
			"                               a layer with larger ones, unless --force-layer\n"
			"      --split-prefabs          prefab instances larger than a tile become their things\n"
			"      --offset=<x,y,z>         added to every position\n"
			"      --dry-run                only says what it would do\n"
			"  query <level>                what is where\n"
			"      --at=<x,z> --radius=<m>  default: everywhere\n"
			"      --layer=, --source=, --name=<part of it>, --limit=<things listed, 200>\n"
			"  check <level>                same GUIDs, missing assets, things in the wrong tile; exit code 1\n"
			"                               if there are errors\n"
			"  retile <level> --layer=<name> --size=<m> [--dry-run]\n"
			"                               changes a layer's tile size and moves its things\n\n"
			"--cli render <level> shows what is there around the camera.\n"
			"Exit codes: 0 success, 1 command failed, 2 invalid arguments.");
	}

	static bool ParseNumbers(std::string_view Text, std::vector<float>& Out, size_t Count)
	{
		Out.clear();
		while (true)
		{
			float Value = 0;
			const auto Read = std::from_chars(Text.data(), Text.data() + Text.size(), Value);
			if (Read.ec != std::errc() || !std::isfinite(Value))
				return false;
			Out.push_back(Value);
			Text.remove_prefix(Read.ptr - Text.data());
			if (Text.empty())
				return Out.size() == Count;
			if (Text[0] != ',')
				return false;
			Text.remove_prefix(1);
		}
	}

	std::optional<int> RunWorldCLI(int argc, char** argv, const std::string& DefaultProject)
	{
		std::vector<std::string> Positional;
		std::map<std::string, std::string> Options;
		std::string Project;
		bool bHelp = false;
		for (int i = 1; i < argc; i++)
		{
			const std::string Arg = argv[i];
			const size_t Equals = Arg.find('=');
			if (Arg == "--cli")
				continue;
			if (Arg == "--help" || Arg == "-h")
				bHelp = true;
			else if ((Arg == "--project" || Arg == "-project") && i + 1 < argc)
				Project = argv[++i];
			else if (Arg.starts_with("--project=") || Arg.starts_with("-project="))
				Project = Arg.substr(Equals + 1);
			else if (Arg.starts_with("--"))
				Options[Arg.substr(2, Equals == std::string::npos ? std::string::npos : Equals - 2)] = Equals == std::string::npos ? "" : Arg.substr(Equals + 1);
			else
				Positional.push_back(Arg);
		}
		if (Positional.empty() || Positional[0] != "world")
			return std::nullopt;
		if (bHelp || Positional.size() == 1)
		{
			PrintWorldHelp();
			return 0;
		}

		using Json = nlohmann::json;
		const auto Execute = [&]() -> CLI::Result<Json>
		{
			const std::string& Command = Positional[1];
			const std::map<std::string, std::vector<std::string>> Allowed =
			{
				{ "init",   {} },
				{ "put",    { "source", "keep-guids", "layer", "force-layer", "split-prefabs", "offset", "dry-run" } },
				{ "query",  { "at", "radius", "layer", "source", "name", "limit" } },
				{ "check",  {} },
				{ "retile", { "layer", "size", "dry-run" } },
			};
			const auto Known = Allowed.find(Command);
			if (Known == Allowed.end())
				return CLI::Invalid("Expected world init, put, query, check or retile.");
			if (Positional.size() != (Command == "put" ? 4u : 3u))
				return CLI::Invalid(Command == "put" ? "Expected: world put <level.clvl> <things.clvl>" : "Expected: world " + Command + " <level.clvl>");
			for (const auto& [Name, Value] : Options)
			{
				if (std::find(Known->second.begin(), Known->second.end(), Name) == Known->second.end())
					return CLI::Invalid("world " + Command + " has no option --" + Name);
			}

			Editor::HWorldTileFiles::HPutOptions   Put;
			Editor::HWorldTileFiles::HQueryOptions Query;
			std::vector<float> Numbers;
			Put.Source        = Query.Source = Options["source"];
			Put.Layer         = Query.Layer  = Options["layer"];
			Put.bKeepGuids    = Options.contains("keep-guids");
			Put.bForceLayer   = Options.contains("force-layer");
			Put.bSplitPrefabs = Options.contains("split-prefabs");
			Put.bDryRun       = Options.contains("dry-run");
			Query.Name        = Options["name"];
			if (Options.contains("offset"))
			{
				if (!ParseNumbers(Options["offset"], Numbers, 3))
					return CLI::Invalid("--offset takes x,y,z");
				Put.Offset = Vector3(Numbers[0], Numbers[1], Numbers[2]);
			}
			if (Options.contains("at") != Options.contains("radius"))
				return CLI::Invalid("--at and --radius go together");
			if (Options.contains("at"))
			{
				if (!ParseNumbers(Options["at"], Numbers, 2))
					return CLI::Invalid("--at takes x,z");
				Query.X = Numbers[0];
				Query.Z = Numbers[1];
				if (!ParseNumbers(Options["radius"], Numbers, 1) || Numbers[0] <= 0.0f)
					return CLI::Invalid("--radius takes metres");
				Query.Radius = Numbers[0];
			}
			if (Options.contains("limit"))
			{
				if (!ParseNumbers(Options["limit"], Numbers, 1) || Numbers[0] < 0.0f)
					return CLI::Invalid("--limit takes a number");
				Query.Limit = (size_t)Numbers[0];
			}
			float Size = 0.0f;
			if (Command == "retile")
			{
				if (!ParseNumbers(Options["size"], Numbers, 1) || Options["layer"].empty())
					return CLI::Invalid("Expected: world retile <level.clvl> --layer=<name> --size=<m>");
				Size = Numbers[0];
			}

			if (Project.empty())
				Project = DefaultProject;
			if (Project.empty()) { CLI_TRY(Current, CLI::FS::CurrentPath()); Project = Current.string(); }
			CLI_TRY(Root, CLI::FS::Canonical(Project));
			CLI_TRY(DataExists, CLI::FS::IsDirectory(Root / "Data"));
			if (!DataExists)
				return CLI::Failed("Project has no Data directory: " + Root.string());
			const std::filesystem::path DataPath = Root / "Data";

			CLI::ScopedDiagnostics Diagnostics;
			CLI_CHECK(Diagnostics.Redirect());
			InitializeEngine(argc, argv);
			AssetSystem::Get().DataPath = DataPath.string();

			// The sizes of meshes come from the asset index
			Editor::HMeshBoundsFn MeshBounds = [](const std::string&, Box&) { return false; };
			if (Command != "init")
			{
				const std::string Database = HAssetIndex::GetDefaultDatabasePath(Root.string());
				HAssetIndex Index;
				HAssetIndexScanStats Stats;
				if (!Index.Open(DataPath.string(), Database) || !Index.Scan(Stats))
					return CLI::Failed("Asset index scan failed: " + Index.GetError());
				Index.Close();
				MeshBounds = Editor::MakeIndexedMeshBounds(DataPath.string(), Database);
			}

			Editor::HWorldTileFiles Tiles(DataPath, MeshBounds);
			Json Report = Json::object();
			bool bDone = Command == "init" ? Tiles.Init(Positional[2]) : Tiles.Open(Positional[2]);
			if (bDone && Command == "init")
			{
				Report["level"] = Tiles.GetLevelPath().generic_string();
				for (const HWorldTileLayer& Layer : Tiles.GetLayers())
					Report["layers"].push_back({ { "name", Layer.Name }, { "tile_size", Layer.TileSize }, { "visible", Layer.VisibleDistance }, { "physics", Layer.PhysicsDistance } });
			}
			else if (bDone && Command == "put")
			{
				std::filesystem::path Input = Positional[3];
				std::error_code Code;
				if (Input.is_relative() && !std::filesystem::exists(Input, Code))
					Input = DataPath / Input;
				std::ifstream Stream(Input, std::ios::binary);
				if (!Stream)
					return CLI::Failed("Couldn't read " + Input.string());
				const Json File = Json::parse(Stream, nullptr, false);
				if (!File.is_object() || !File.contains("things"))
					return CLI::Failed("Not a level: " + Input.string());
				bDone = Tiles.Put(File["things"], Put, Report);
			}
			else if (bDone && Command == "query")
				bDone = Tiles.Query(Query, Report);
			else if (bDone && Command == "check")
				bDone = Tiles.Check(Report);
			else if (bDone && Command == "retile")
				bDone = Tiles.Retile(Options["layer"], Size, Options.contains("dry-run"), Report);
			if (!bDone)
				return CLI::Failed(Tiles.GetError());
			return Report;
		};

		auto Result = Execute();
		if (!Result)
		{
			std::fprintf(stderr, "CLI: %s\n", Result.Failure.Message.c_str());
			return Result.Failure.ExitCode;
		}
		std::cout << Result.Value->dump(2, ' ', false, Json::error_handler_t::replace) << '\n';
		return Result.Value->value("success", true) ? 0 : 1;
	}

}

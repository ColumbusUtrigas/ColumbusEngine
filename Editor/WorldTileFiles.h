#pragma once

// Writes the tiles of a world (Scene/WorldTiles.h says what they are) and tells what is in them: behind
// --cli world and the editor. Works on the files, without a world or a device; positions in and out are
// the world's. Each thing goes to the tile its middle is in: of its mesh for things that have one, since
// some are modelled in place, far from their position.

#include "Math/Box.h"
#include "Scene/WorldTiles.h"
#include "Core/Serialisation.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Columbus
{
	// --cli world; nullopt for any other command
	std::optional<int> RunWorldCLI(int argc, char** argv, const std::string& DefaultProject);
}

namespace Columbus::Editor
{

	// Bounds of a mesh asset by its path from the data folder; false: not known
	using HMeshBoundsFn = std::function<bool(const std::string& Mesh, Box& OutBounds)>;
	// From the project's asset index, which has to be up to date; opens the mesh if it isn't in there
	HMeshBoundsFn MakeIndexedMeshBounds(const std::string& DataPath, const std::string& DatabasePath);

	struct HWorldTileThing
	{
		nlohmann::json Json; // as in a level file; positions of things without a parent are the world's
		u64 Guid   = 0;
		u64 Parent = 0;

		// Where its foliage map thinks the world's origin is
		Vector3 MapOffset;

		// Its file. Without a layer it hasn't one yet.
		int Layer = -1;
		int X = 0;
		int Z = 0;
		std::string Source;
	};

	class HWorldTileFiles
	{
	public:
		struct HPutOptions
		{
			// Whose things they are. A script's replace all that it put before, anywhere; without one they join
			// those made by hand, replacing the ones with the same GUIDs.
			std::string Source;
			// A script's GUIDs are its own, so that scripts can all count from 1: the world gets others made
			// from them and Source, the same every time. Kept, they have to be unique in the whole world.
			bool        bKeepGuids = false;
			std::string Layer;                // empty: the first
			bool        bForceLayer = false;  // also things larger than its tiles
			bool        bSplitPrefabs = false; // instances larger than a tile become their things
			Vector3     Offset;               // added to all positions
			bool        bDryRun = false;
		};

		struct HQueryOptions
		{
			float       X = 0, Z = 0;
			float       Radius = 0; // 0: everywhere
			std::string Layer, Source, Name; // empty: any; Name is a part of it
			size_t      Limit = 200;
		};

		// What the editor changed, all at once
		struct HEdits
		{
			std::vector<nlohmann::json>                Things;     // new or changed, with all that they are attached to and all that is attached to them
			std::vector<u64>                           Removed;    // from tiles, whether deleted or now in the level itself
			std::vector<HWorldTileFile>                Files;      // that hold any of them so far, whoever made those
			std::unordered_map<u64, int>               Layers;     // of things without a parent; not here: the first, or larger tiles if they need them
			std::unordered_map<u64, Vector3>           MapOffsets; // HWorldTileThing::MapOffset of foliage volumes
			std::filesystem::path                      Folder;     // where to write files (emptied ones too), leaving the level's as they are; empty: the level's
		};

		HWorldTileFiles(const std::filesystem::path& DataPath, HMeshBoundsFn MeshBounds) : DataPath(DataPath), MeshBounds(std::move(MeshBounds)) {}

		// All return false with GetError. LevelPath is absolute or from the data folder.
		bool Init(const std::string& LevelPath);  // gives the level the default layers, making it if it isn't there
		bool Open(const std::string& LevelPath);
		// Things as a level file's "things"
		bool Put(const nlohmann::json& Things, const HPutOptions& Options, nlohmann::json& Report);
		// Things end up in files made by hand; what they were in before loses them
		bool ApplyEdits(const HEdits& Edits, nlohmann::json& Report);
		bool Query(const HQueryOptions& Options, nlohmann::json& Report);
		bool Check(nlohmann::json& Report); // Report["errors"] says what is wrong
		bool Retile(const std::string& Layer, float TileSize, bool bDryRun, nlohmann::json& Report);

		const std::string& GetError() const { return Error; }
		const std::vector<HWorldTileLayer>& GetLayers() const { return Layers; }
		const std::filesystem::path& GetLevelPath() const { return LevelPath; }

		// World bounds of a thing alone, in Parent's space; false for what has no size (a point at its position)
		bool GetBounds(const nlohmann::json& Thing, const Matrix& Parent, Box& Out);

	private:
		bool Fail(const std::string& Message) { Error = Message; return false; }
		bool ReadFiles(const std::vector<HWorldTileFile>& Files, std::vector<nlohmann::json>& Out);
		bool ReadThings(const std::vector<HWorldTileFile>& Files, std::vector<HWorldTileThing>& Out); // to world positions
		int  FindLayer(const std::string& Name) const;
		const nlohmann::json* GetPrefab(const std::string& Path);
		// For each thing, the one it hangs on in the end (itself, if on none), and for those the bounds of all
		// that hangs on them; a point for what has no size. bStrict: false when some parent isn't among them.
		bool FindRoots(const std::vector<HWorldTileThing>& Things, std::vector<size_t>& OutRoots, std::vector<Box>& OutBounds, bool bStrict);
		// The layer and tile of things without a parent, by their bounds: Layer, or one with larger tiles
		void Place(HWorldTileThing& Thing, const Box& Bounds, int Layer, bool bForceLayer);
		// Writes the things' files and removes those of Old that aren't among them any more. With OutFolder,
		// it writes there instead, and empties them.
		bool Write(std::vector<HWorldTileThing>& Things, const std::vector<HWorldTileFile>& Old, bool bDryRun, nlohmann::json& Report, const std::filesystem::path& OutFolder = {});

		std::filesystem::path        DataPath;
		HMeshBoundsFn                MeshBounds;
		std::filesystem::path        LevelPath;
		nlohmann::json               Level;
		std::vector<HWorldTileLayer> Layers;
		std::string                  Error;

		std::unordered_map<std::string, nlohmann::json>      Prefabs;
		std::unordered_map<std::string, std::optional<Box>>  PrefabBounds;
	};

}

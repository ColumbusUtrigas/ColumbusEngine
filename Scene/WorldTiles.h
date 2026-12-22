#pragma once

// A world too big for one level, in tiles that come and go around the viewer.
//
// The level (Levels/Japan.clvl) holds what is always there and its tile layers (HLevel::TileLayers).
// Everything else is in ordinary level files next to it, in a folder per layer:
//
//   Levels/Japan.clvl
//   Levels/Japan.tiles/Village/12_-7.clvl         the tile's things made by hand
//   Levels/Japan.tiles/Village/12_-7.Towns.clvl   and those a script called Towns makes
//
// Tile (X, Z) of a layer covers X * TileSize to (X + 1) * TileSize, the same along Z. Positions in its
// files are from its corner (X * TileSize, 0, Z * TileSize). A thing is in the tile its middle is in, so it
// may reach over the edge. Which tiles there are is what the folder holds; nothing else lists them.
//
// The game makes an HWorldTiles for the level and tells it every frame where the viewer is:
//
//   Level.reset(World.LoadLevelCLVL(Path)); World.AddLevel(Level.get());
//   Tiles = MakeWorldTiles(World, Path, *Level); // null if the level has none
//   Tiles->LoadNow(Start);   // waits, behind a loading screen
//   ... Tick: Tiles->Update(Viewer);
//
// It only loads levels in the background, adds and removes them (EngineWorld::LoadLevelAsync, ApplyLevel,
// RemoveLevel, SetLevelPhysics). The tools that write tiles are in Editor/WorldTileFiles.h.

#include "Graphics/World.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Columbus
{

	// One tile file: whose it is, and where
	struct HWorldTileFile
	{
		int Layer = 0; // of the level's TileLayers
		int X = 0;
		int Z = 0;
		std::string           Source; // the script that makes it; empty: made by hand
		std::filesystem::path Path;   // absolute
		std::filesystem::file_time_type Time; // when it was last written
	};

	std::filesystem::path GetWorldTilesFolder(const std::filesystem::path& LevelPath);
	// "12_-7" or "12_-7.Towns", without .clvl. False if it isn't a tile's name.
	bool        ParseWorldTileName(const std::string& Name, int& X, int& Z, std::string& Source);
	std::string MakeWorldTileName(int X, int Z, const std::string& Source);
	// Every tile file of the level's layers, by layer, tile and source. LevelPath is absolute or from the
	// data folder. OutUnknown gets the level files in the tile folder that belong to no tile. Files in
	// Overlay, a folder like the level's, replace the level's of the same name.
	std::vector<HWorldTileFile> FindWorldTileFiles(const std::string& LevelPath, const std::vector<HWorldTileLayer>& Layers, std::vector<std::filesystem::path>* OutUnknown = nullptr,
		const std::filesystem::path& Overlay = {});

	// Roads and buildings, trees, terrain, and what is seen from very far
	std::vector<HWorldTileLayer> GetDefaultWorldTileLayers();

	// A tile goes up one state at a time, and from any of them back to Unloaded or, without physics
	// again, to Visible. It goes back a bit further away than it came.
	enum class EWorldTileState : u8
	{
		Unloaded,
		Loading,
		Loaded,  // in memory, not in the world
		Visible, // in the world, without physics
		Active,  // with physics
	};
	const char* GetWorldTileStateName(EWorldTileState State);

	struct HWorldTile
	{
		int Layer = 0;
		int X = 0;
		int Z = 0;
		EWorldTileState State = EWorldTileState::Unloaded;
		bool bFailed = false; // some file of it couldn't be loaded
		bool bPinned = false; // stays, however far away
		bool bKept   = false; // stays as well, and as it is in the world whatever its files do: the editor's changes are in it

		// One for each file
		struct HPart
		{
			std::string Source;
			std::string Path;
			std::filesystem::file_time_type Time;
			std::shared_ptr<HLevelLoad> Load;  // Loading and Loaded
			std::unique_ptr<HLevel>     Level; // Visible and Active
		};
		std::vector<HPart> Parts;

		// What it covers on the ground; in the world also where its things reach over the edge
		float MinX = 0, MinZ = 0, MaxX = 0, MaxZ = 0;
		float Distance = 0; // from the viewer to that

		// The last time it came
		u32   Things = 0;
		u32   Meshes = 0;
		float LoadMs = 0; // from asking to ready, in the background
		float AddMs  = 0; // of the frame it was added in

	private:
		friend class HWorldTiles;
		std::chrono::steady_clock::time_point Asked;
	};

	class HWorldTiles
	{
	public:
		// Told after a tile's state changed, with the one before. Must not change tiles.
		std::function<void(const HWorldTile& Tile, EWorldTileState Before)> OnStateChange;

		// Physics for whatever is in the world, not by distance (the editor picks with it)
		bool bAlwaysPhysics = false;

		HWorldTiles(EngineWorld& World, const std::string& LevelPath, const std::vector<HWorldTileLayer>& Layers, const std::filesystem::path& Overlay = {});
		~HWorldTiles(); // what it added leaves the world too
		HWorldTiles(const HWorldTiles&) = delete;
		HWorldTiles& operator=(const HWorldTiles&) = delete;

		// Every frame. Asks for tiles that came near, nearest first, and lets go of those far away. At most
		// one tile a frame enters or leaves the world.
		void Update(const Vector3& Viewer);
		// Everything the viewer should have there, now: at the start, after a jump, for a picture
		void LoadNow(const Vector3& Viewer);
		// Whether all that should be in the world around the viewer is, with its physics
		bool IsReady(const Vector3& Viewer) const;

		// Looks at the folder again: tiles whose files were added, removed or written since load again. Not
		// those that are kept.
		void Refresh();
		void SetLayers(const std::vector<HWorldTileLayer>& Layers); // their distances; the same layers otherwise
		void Unload(HWorldTile& Tile);
		void UnloadAll();

		const std::vector<HWorldTileLayer>&             GetLayers() const { return Layers; }
		const std::vector<std::unique_ptr<HWorldTile>>& GetTiles() const { return Tiles; }
		HWorldTile* FindTile(int Layer, int X, int Z) const;
		const Vector3& GetViewer() const { return Viewer; }
		const std::string& GetLevelPath() const { return LevelPath; }

		// ImGui, in the current window: a map of the tiles with their states and costs. Drag to look around.
		// OutClicked gets the tile that was clicked, OutGoTo the place that was double-clicked.
		void DrawDebugMap(HWorldTile** OutClicked = nullptr, std::optional<Vector3>* OutGoTo = nullptr);

	private:
		bool WantsLoad(const HWorldTile& Tile) const;
		bool WantsVisible(const HWorldTile& Tile) const;
		bool WantsUnload(const HWorldTile& Tile) const;
		bool WantsPhysics(const HWorldTile& Tile) const; // of one that is in the world

		void Measure(const Vector3& Viewer);
		void SetState(HWorldTile& Tile, EWorldTileState State);
		void Load(HWorldTile& Tile, EIOPriority Priority);
		bool UpdateLoading(HWorldTile& Tile); // true once it's all there
		void Add(HWorldTile& Tile);
		void SetPhysics(HWorldTile& Tile, bool bEnabled);
		void ResetArea(HWorldTile& Tile);

		EngineWorld&                             World;
		std::string                              LevelPath;
		std::filesystem::path                    Overlay;
		std::vector<HWorldTileLayer>             Layers;
		std::vector<std::unique_ptr<HWorldTile>> Tiles; // by layer, X, Z
		Vector3                                  Viewer;

		// Debug map
		int   MapLayer = 0;
		float MapRange = 3000.0f; // metres from the middle to the edge
		Vector3 MapOffset;        // of the middle from the viewer
	};

	// For a level that was loaded from LevelPath; null if it has no tiles
	std::unique_ptr<HWorldTiles> MakeWorldTiles(EngineWorld& World, const std::string& LevelPath, const HLevel& Level);

}

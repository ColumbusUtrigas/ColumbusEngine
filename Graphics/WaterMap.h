#pragma once

#include "Core/Blob.h"
#include "Core/Reflection.h"
#include "Core/Types.h"
#include "Math/Vector3.h"
#include "Math/Vector4.h"
#include "Scene/Transform.h"

#include <memory>
#include <string>
#include <vector>

// Baked water: what is around a water (AWater), seen from above. How deep it is, how far the shore is, how
// far the wind blows over it, and for one with a FlowSpeed how it flows. Made offline from the static meshes of the level: the game only loads it.
// Without a map a water has its OpenDistance and Depth everywhere.
//
// The bake (WaterBakeSystem) traces rays (WaterMapTrace.hlsl) in two rounds:
//
//   Scan    a grid of 16 x 16 points per tile over all of the water, to find where there is land
//   Tiles   every texel of the tiles that are near it: down to the bed, up and around to see whether the
//           texel is inside of something solid (dry), and over the water to land
//
// and works the distances out of that on the CPU. Only tiles near a shore are kept: a map grows with the coast, not
// with the sea. Like the foliage capture, its passes join the frame's graph (AddPasses after
// UploadGPUSceneRG) and it goes on for as many frames as it takes, so the editor stays usable.
//
// A water that flows is then simulated until it has settled (FlowSimulation in WaterMap.cpp): shallow water over
// the bed that was found, on the CPU. A river of several pieces is baked piece by piece, each with a bit of
// its neighbours, so that they agree where they meet.
//
// It also gets a mesh of its own (Job::MakeShape), which is drawn and which rays see in place of the authored one: that one
// raised to where the water stands over rocks and behind jumps, with triangles only where its shape needs them
// (AWater::ShapeDetail). Its normals are the authored mesh's: the map has the finer slopes, for each pixel. At the ends of a
// piece it is as the authored mesh is, so that pieces meet. Falls keep the authored shape. The authored mesh stays the
// source: the bake only looks at that one, and draws all waters with it as long as it traces.

namespace Columbus
{
	struct AWater;
	struct EngineWorld;
	struct Mesh2;
	struct AssetSystem;
	class  Buffer;
	class  DataStream;
	class  RenderGraph;
	class  DeviceVulkan;

	static constexpr int WaterMapFormatVersion = 3;
	static constexpr int WaterMapTile          = 128; // texels, WATER_MAP_TILE in Water.hlsli
	static constexpr int WaterMapTileStored    = WaterMapTile + 2; // with a border of the neighbours' for filtering
	static constexpr int WaterMapReach         = 200; // texels from the shore that are kept
	static constexpr int WaterMapMaxTiles      = 31 * 31; // a texture of 4096

	///////////////////////////////////////////////////////////////////////////////////////////////
	// The map (.cwater, one per water)

	struct HWaterMap
	{
		// Index values: a tile without a shore near it, one with no water, else 2 + the tile stored
		static constexpr u16 TileOpen = 0;
		static constexpr u16 TileDry  = 1;

		int   FormatVersion = WaterMapFormatVersion;
		float TexelSize = 1; // metres
		int   TilesX = 0, TilesZ = 0;
		int   TileCount = 0; // stored

		// The least x and z corner, from the water's position. The map lies along the world's axes: a water
		// that was turned or scaled since has none.
		Vector3   Origin;
		Transform Captured;
		u32       Surroundings = 0; // GetWaterSurroundings when it was baked
		float FlowSpeed = 0; // that it was simulated with, m/s
		float ShapeDetail = 0; // that its mesh was made with, metres
		u32   Source = 0; // GetWaterSource of the mesh it was made from

		Blob Index; // TilesX x TilesZ u16
		Blob Tiles; // TileCount x WaterMapTileStored^2 x 4 halves, metres: depth, distance to the nearest
		            // shore, the same to larger land only and smoothed, kilometres of open water around.
		            // On land all but the last are negative: the ground is that high, the water that far

		// Only of water that flows, TileCount x WaterMapTileStored^2 each
		Blob Flow;   // 4 halves: the current along x and z (m/s), how much higher the water stands than its
		             // mesh (metres), foam (0 to 1)

		float GetReach() const { return TexelSize * WaterMapReach; }

		// What the shaders read (WaterMapHeader in Water.hlsli), while the map is loaded as an asset
		struct Resources;
		Resources* GPU = nullptr;
		u64 GetAddress() const; // 0 without
	};

	HWaterMap* ReadWaterMap(const char* Path, DataStream& File); // on any thread
	HWaterMap* LoadWaterMapFromFile(const char* Path);
	bool SaveWaterMapToFile(const HWaterMap& Map, const char* Path);
	void RegisterWaterAssetLoaders(AssetSystem& Assets, DeviceVulkan* Device);

	// <level folder>/<level name>_Water_<water guid>.cwater, relative to the data folder. Its shaped mesh has the same name, .cas
	std::string MakeWaterMapPath(const std::string& LevelPath, u64 WaterGuid);

	// A number that changes with the authored mesh
	u32 GetWaterSource(const Mesh2& Mesh);

	// A number that changes with the static meshes that reach down to the water near its shores: another than
	// the map's means that it is out of date. Only loaded ones count.
	u32 GetWaterSurroundings(EngineWorld& World, AWater& Water, const HWaterMap& Map);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Bake

	struct HWaterBakeResult
	{
		u64    WaterGuid = 0;
		std::string Path; // relative to the data folder
		float  TexelSize = 0;
		int    Tiles = 0;
		u64    Bytes = 0;
		float  WetArea = 0;  // square metres of the tiles kept
		float  Deepest = 0;  // metres, where there is a bed
		// Water that flows:
		float  Fastest = 0;   // m/s
		float  Highest = 0;   // metres, of its standing waves
		float  Mismatch = 0;  // metres between the level that the bed makes and the mesh, the mean square's root
		double SimulationSeconds = 0;
		int    SourceTriangles = 0; // of the authored mesh
		int    Triangles = 0;       // of the shaped one
		float  Length = 0;          // metres of river in it
		double Seconds = 0;
	};

	class WaterBakeSystem
	{
	public:
		WaterBakeSystem();
		~WaterBakeSystem();

		// Starts a bake of the water into MakeWaterMapPath(LevelPath, guid) and points its Map there. False
		// (with the reason) when it can't be baked. If the bake fails later the water gets back what it had.
		bool Request(EngineWorld& World, AWater& Water, const std::string& LevelPath, std::string* OutError = nullptr);

		bool  IsPending() const { return Pending != nullptr; }
		bool  IsPending(u64 WaterGuid) const;
		float GetProgress() const; // 0 to 1

		// Adds this frame's part of the bake to its graph, after UploadGPUSceneRG.
		void AddPasses(RenderGraph& Graph, EngineWorld& World);
		// After the graph has executed: waits for the GPU and takes its part of the results. True when the bake
		// finished in this call; see GetLastResult and GetLastError.
		bool PostExecute(EngineWorld& World);

		const HWaterBakeResult& GetLastResult() const { return LastResult; }
		const std::string&      GetLastError() const { return LastError; }

		// The last part runs on a worker, several seconds for a river. Waits for it if that is where it is.
		bool WaitForSolving();

		// Drops a bake in progress: the world is being cleared.
		void Reset(EngineWorld& World);

	private:
		struct Job;

		void FindTiles();
		bool Finish(EngineWorld& World);

		std::unique_ptr<Job> Pending;
		HWaterBakeResult LastResult;
		std::string LastError;
	};
}

CREFLECT_DECLARE_STRUCT(Columbus::HWaterMap, 1, "9C41B7E2-55D8-4F0E-9B3A-1D7C6A20F8E4");

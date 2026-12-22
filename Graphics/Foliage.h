#pragma once

#include "Core/Blob.h"
#include "Core/Reflection.h"
#include "Core/Types.h"
#include "Scene/Transform.h"

#include <string>

// Procedural foliage: a foliage volume (AFoliageVolume, World.h) places small authored meshes (grass
// clumps) at runtime from a captured ground height map and per-layer rules. Nothing is stored per
// clump; the level holds the volume and its height map file.
//
// Ground capture: meshes whose asset has Mesh2::FoliageGround are rendered top-down, orthographic,
// over the volume, into a depth target that is read back as heights. Like the lighting bake, the
// capture's passes join the frame's render graph (AddPasses after UploadGPUSceneRG) and its result is
// read after the graph has executed (PostExecute), so the editor captures within its normal frame.

namespace Columbus
{
	struct AFoliageVolume;
	struct EngineWorld;
	class  Buffer;
	class  RenderGraph;

	static constexpr int FoliageHeightmapFormatVersion = 1;
	static constexpr int FoliageHeightmapMaxSize       = 4096;

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Captured ground (.cfoliage, one per volume)

	struct HFoliageHeightmap
	{
		int FormatVersion = FoliageHeightmapFormatVersion;
		int Width  = 0; // texels along the volume's local X
		int Height = 0; // texels along the volume's local Z

		// The volume's world transform when captured; its unit cube [-0.5, 0.5]^3 maps to the map.
		Transform Captured;

		// Width x Height u16, row-major from local -Z: the ground's local height, 0 at the volume's
		// bottom face to 65535 at its top, 0 also where no ground was found (see HasGround).
		// Texel (x, y) is at local X = (x + 0.5) / Width - 0.5, local Z = (y + 0.5) / Height - 0.5.
		Blob Heights;

		static bool HasGround(u16 Value) { return Value != 0; }
	};

	HFoliageHeightmap* LoadFoliageHeightmapFromFile(const char* Path);
	HFoliageHeightmap* ReadFoliageHeightmap(const char* Path, DataStream& File); // on any thread
	bool SaveFoliageHeightmapToFile(const HFoliageHeightmap& Heightmap, const char* Path);

	// <level folder>/<level name>_Foliage_<volume guid>.cfoliage, relative to the data folder.
	std::string MakeFoliageHeightmapPath(const std::string& LevelPath, u64 VolumeGuid);

	struct AssetSystem;
	void RegisterFoliageAssetLoaders(AssetSystem& Assets);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Ground capture

	struct HFoliageCaptureResult
	{
		u64   VolumeGuid = 0;
		int   Width = 0, Height = 0;
		int   GroundPrimitives = 0; // drawn, of meshes marked FoliageGround
		float Coverage = 0;         // fraction of texels with ground
		float MinHeight = 0, MaxHeight = 0; // world Y of the lowest and highest ground found
		std::string Path;           // the height map, relative to the data folder
	};

	class FoliageCaptureSystem
	{
	public:
		~FoliageCaptureSystem();

		// Queues a capture of the volume's ground into MakeFoliageHeightmapPath(LevelPath, guid) and points
		// its Heightmap there. False (with the reason) when the volume can't be captured, e.g. no ground.
		bool Request(EngineWorld& World, AFoliageVolume& Volume, const std::string& LevelPath, std::string* OutError = nullptr);

		bool IsPending() const { return Pending.VolumeGuid != 0; }

		// Adds the queued capture's passes to the frame's graph, after UploadGPUSceneRG.
		void AddPasses(RenderGraph& Graph, EngineWorld& World);

		// After the graph that AddPasses filled has executed: waits for the GPU, saves the height map and
		// (re)loads it into the volume. True when a capture finished in this call; see GetLastResult.
		bool PostExecute(EngineWorld& World);

		const HFoliageCaptureResult& GetLastResult() const { return LastResult; }
		const std::string& GetLastError() const { return LastError; }

		// Drops a queued or running capture: the world is being cleared.
		void Reset(EngineWorld& World);

	private:
		struct Job
		{
			u64 VolumeGuid = 0;
			std::string Path;
			Transform Captured;
			int Width = 0, Height = 0;
			Buffer* Readback = nullptr;
			bool Submitted = false;
			int GroundPrimitives = 0;
		};

		Job Pending;
		HFoliageCaptureResult LastResult;
		std::string LastError;
	};
}

CREFLECT_DECLARE_STRUCT(Columbus::HFoliageHeightmap, 1, "2B003D75-F123-454B-A837-207BC1DE14A4");

#include "WaterMap.h"

#include "Common/Float/Float.h"
#include "Core/Serialisation.h"
#include "Core/Tasks.h"
#include "Graphics/GPUResources.h"
#include "Graphics/GPUScene.h"
#include "Graphics/RenderGraph.h"
#include "Graphics/RenderPasses/RenderPasses.h"
#include "Graphics/ShaderCache.h"
#include "Graphics/Vulkan/DeviceVulkan.h"
#include "Graphics/World.h"
#include "Profiling/Profiling.h"
#include "Scene/MeshAsset.h"
#include "System/Log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <filesystem>
#include <functional>
#include <queue>
#include <unordered_map>

#include <Lib/meshoptimizer/meshoptimizer.h>

namespace Columbus
{
	///////////////////////////////////////////////////////////////////////////////////////////////
	// File

	HWaterMap* ReadWaterMap(const char* Path, DataStream& Stream)
	{
		std::unique_ptr<HWaterMap> Map = std::make_unique<HWaterMap>();
		if (!Reflection_DeserialiseStructBinary(Stream, *Map))
			return nullptr;

		const u64 Index = (u64)std::max(Map->TilesX, 0) * (u64)std::max(Map->TilesZ, 0) * sizeof(u16);
		const u64 Tiles = (u64)std::max(Map->TileCount, 0) * WaterMapTileStored * WaterMapTileStored * 4 * sizeof(u16);
		const bool bFlows = !Map->Flow.Bytes.empty();
		if (Map->FormatVersion != WaterMapFormatVersion || Index == 0 || Map->TileCount > WaterMapMaxTiles ||
			Map->Index.Bytes.size() != Index || Map->Tiles.Bytes.size() != Tiles ||
			Map->Flow.Bytes.size() != (bFlows ? Tiles : 0))
		{
			Log::Error("Water map %s is invalid (version %d, %dx%d, %d tiles); bake the water again", Path, Map->FormatVersion, Map->TilesX, Map->TilesZ, Map->TileCount);
			return nullptr;
		}
		Map->Captured.Update();
		return Map.release();
	}

	HWaterMap* LoadWaterMapFromFile(const char* Path)
	{
		DataStream Stream = DataStream::CreateFromFile(Path, "rb");
		if (!Stream.IsValid())
		{
			Log::Error("Couldn't load water map %s", Path);
			return nullptr;
		}
		return ReadWaterMap(Path, Stream);
	}

	bool SaveWaterMapToFile(const HWaterMap& Map, const char* Path)
	{
		DataStream Stream = DataStream::CreateFromFile(Path, "wb");
		return Stream.IsValid() && Reflection_SerialiseStructBinary(Stream, const_cast<HWaterMap&>(Map));
	}

	std::string MakeWaterMapPath(const std::string& LevelPath, u64 WaterGuid)
	{
		AssetSystem& Assets = AssetSystem::Get();
		std::filesystem::path Level = LevelPath;
		if (!Level.is_absolute())
			Level = std::filesystem::path(Assets.DataPath) / Level;

		char Name[64];
		snprintf(Name, sizeof(Name), "_Water_%016llX.cwater", (unsigned long long)WaterGuid);
		return Assets.MakePathRelativeToBakedFolder((Level.parent_path() / (Level.stem().string() + Name)).string());
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// On the GPU: a buffer with the index, and a texture with the tiles next to each other

	struct HWaterMap::Resources
	{
		struct Layer
		{
			Texture2*   Texture = nullptr;
			HGPUTexture Id{};
		};
		Layer   Tiles, Flow;
		Buffer* Index = nullptr;
	};

	struct GPUWaterMapHeader // WaterMapHeader in Water.hlsli, the index after it
	{
		Vector2 Origin;
		float   TexelSize;
		float   Reach;
		u32     TilesX, TilesZ;
		i32     Texture;
		u32     Columns; // of tiles in the texture
		Vector2 TextureTexel; // 1 / its size
		i32     Flow; // a texture, -1 for still water
		u32     Unused;
	};

	u64 HWaterMap::GetAddress() const
	{
		return GPU != nullptr ? GPU->Index->GetDeviceAddress() : 0;
	}

	static int GetWaterMapColumns(int TileCount)
	{
		return std::clamp((int)ceilf(sqrtf((float)TileCount)), 1, 31);
	}

	// The tiles as rows of a texture, in place of one after the other
	static void ArrangeWaterMapTiles(const HWaterMap& Map, std::vector<u8>& Tiles, size_t TexelBytes)
	{
		if (Tiles.empty())
			return;
		const int Columns = GetWaterMapColumns(Map.TileCount), Rows = (Map.TileCount + Columns - 1) / Columns;
		const size_t Line = WaterMapTileStored * TexelBytes;
		std::vector<u8> Texture(Line * Columns * WaterMapTileStored * Rows);
		for (int Tile = 0; Tile < Map.TileCount; Tile++)
			for (int z = 0; z < WaterMapTileStored; z++)
				memcpy(&Texture[((Tile / Columns * WaterMapTileStored + z) * Columns + Tile % Columns) * Line], &Tiles[(Tile * (size_t)WaterMapTileStored + z) * Line], Line);
		Tiles = std::move(Texture);
	}

	static void CreateWaterMapResources(DeviceVulkan& Device, HWaterMap& Map)
	{
		PROFILE_SCOPE("Create water map", Loading);
		Map.GPU = new HWaterMap::Resources;
		const int Columns = GetWaterMapColumns(Map.TileCount), Rows = std::max((Map.TileCount + Columns - 1) / Columns, 1);
		const auto MakeLayer = [&](HWaterMap::Resources::Layer& Layer, Blob& Data, TextureFormat Format, const char* Name) -> i32
		{
			if (Data.Bytes.empty())
				return -1;
			TextureDesc2 Desc;
			Desc.Width  = Columns * WaterMapTileStored;
			Desc.Height = Rows * WaterMapTileStored;
			Desc.Format = Format;
			Layer.Texture = Device.CreateTexture(Desc);
			Device.SetDebugName(Layer.Texture, Name);
			Device.UploadTextureMipData(Layer.Texture, 0, 0, Data.Bytes.data());
			Layer.Id = Device.Resources->AddTexture(Layer.Texture);
			AddProfilingMemory(MemoryCounter_SceneTextures, Layer.Texture->GetSize());
			Data.Bytes = {}; // it is on the GPU
			return Device.Resources->Slot(Layer.Id);
		};

		GPUWaterMapHeader Header{};
		Header.Origin       = Vector2(Map.Origin.X, Map.Origin.Z);
		Header.TexelSize    = Map.TexelSize;
		Header.Reach        = Map.GetReach();
		Header.TilesX       = (u32)Map.TilesX;
		Header.TilesZ       = (u32)Map.TilesZ;
		Header.Columns      = (u32)Columns;
		Header.TextureTexel = Vector2(1.0f / (Columns * WaterMapTileStored), 1.0f / (Rows * WaterMapTileStored));
		Header.Texture      = MakeLayer(Map.GPU->Tiles, Map.Tiles, TextureFormat::RGBA16F, "Water Map");
		Header.Flow         = MakeLayer(Map.GPU->Flow, Map.Flow, TextureFormat::RGBA16F, "Water Map Flow");

		std::vector<u8> Data(sizeof(Header) + ((Map.Index.Bytes.size() + 3) & ~(size_t)3));
		memcpy(Data.data(), &Header, sizeof(Header));
		memcpy(Data.data() + sizeof(Header), Map.Index.Bytes.data(), Map.Index.Bytes.size());
		Map.GPU->Index = Device.CreateBuffer(BufferDesc(Data.size(), BufferType::UAV), nullptr);
		Device.SetDebugName(Map.GPU->Index, "Water Map Index");
		Device.Uploads.UploadBuffer(Map.GPU->Index, 0, Data.data(), Data.size());
	}

	void RegisterWaterAssetLoaders(AssetSystem& Assets, DeviceVulkan* Device)
	{
		const Reflection::Struct* Type = Reflection::FindStruct<HWaterMap>();
		Assets.AssetLoaders[Type].Make = [](const char* Path, DataStream& File)
		{
			HWaterMap* Map = ReadWaterMap(Path, File);
			if (Map != nullptr)
			{
				ArrangeWaterMapTiles(*Map, Map->Tiles.Bytes, 8);
				ArrangeWaterMapTiles(*Map, Map->Flow.Bytes, 8);
			}
			return MakeAssetObject(Map);
		};
		Assets.AssetLoaders[Type].Finish = [Device](const char*, AssetObject Object, void*) -> void*
		{
			HWaterMap* Map = static_cast<HWaterMap*>(Object.release());
			CreateWaterMapResources(*Device, *Map);
			return Map;
		};
		Assets.AssetUnloaderFunctions[Type] = [Device](void* Asset)
		{
			HWaterMap* Map = static_cast<HWaterMap*>(Asset);
			for (HWaterMap::Resources::Layer* Layer : { &Map->GPU->Tiles, &Map->GPU->Flow })
			{
				if (Layer->Texture == nullptr)
					continue;
				Device->Resources->RemoveTexture(Layer->Id);
				RemoveProfilingMemory(MemoryCounter_SceneTextures, Layer->Texture->GetSize());
				Device->DestroyTextureDeferred(Layer->Texture);
			}
			Device->DestroyBufferDeferred(Map->GPU->Index);
			delete Map->GPU;
			delete Map;
		};
		Assets.AssetExtensions[Type] = "cwater";
	}

	u32 GetWaterSource(const Mesh2& Mesh)
	{
		u32 Hash = 0x811C9DC5u;
		for (const MeshPrimitive& Primitive : Mesh.Primitives)
			for (u32 Count : { Primitive.Clusters.SourceVertexCount, Primitive.Clusters.SourceIndexCount })
				Hash = (Hash ^ Count) * 0x01000193u;
		for (const Vector3& Corner : { Mesh.BoundingBox.Min, Mesh.BoundingBox.Max })
			for (float Value : { Corner.X, Corner.Y, Corner.Z })
				Hash = (Hash ^ (u32)(i32)lroundf(Value * 1000)) * 0x01000193u;
		return Hash;
	}

	u32 GetWaterSurroundings(EngineWorld& World, AWater& Water, const HWaterMap& Map)
	{
		if (Water.Mesh.Get() == nullptr)
			return 0;

		const Vector3 Position = Water.GetWorldTransform().Position;
		const float   Top      = Water.Mesh->BoundingBox.CalcTransformedBox(Water.GetWorldTransform().GetMatrix()).Max.Y + 1;
		const float   Tile     = Map.TexelSize * WaterMapTile;
		const u16*    Index    = reinterpret_cast<const u16*>(Map.Index.Bytes.data());

		u32 Result = 0;
		for (AThing* Thing : World.AllThings)
		{
			AMeshInstance* Instance = Reflection::Cast<AMeshInstance>(Thing);
			if (Instance == nullptr || Reflection::Cast<AWater>(Thing) != nullptr || Instance->Mesh.Get() == nullptr || !Instance->VisibleInMainView)
				continue;
			const Box Bounds = Instance->Mesh->BoundingBox.CalcTransformedBox(Instance->GetWorldTransform().GetMatrix());
			if (Bounds.Min.Y > Top)
				continue;

			const Vector3 Min = (Bounds.Min - Position - Map.Origin) / Tile, Max = (Bounds.Max - Position - Map.Origin) / Tile;
			bool bNear = false;
			for (int z = std::max((int)floorf(Min.Z), 0); z <= std::min((int)floorf(Max.Z), Map.TilesZ - 1) && !bNear; z++)
				for (int x = std::max((int)floorf(Min.X), 0); x <= std::min((int)floorf(Max.X), Map.TilesX - 1) && !bNear; x++)
					bNear = Index[z * Map.TilesX + x] > HWaterMap::TileDry;
			if (!bNear)
				continue;

			// where it is to 5 centimetres: a tile's things move with its corner
			u32 Hash = (u32)std::hash<std::string>()(Instance->Mesh.Path);
			for (const Vector3& Corner : { Bounds.Min - Position, Bounds.Max - Position })
				for (float Value : { Corner.X, Corner.Y, Corner.Z })
					Hash = (Hash ^ (u32)(i32)lroundf(Value * 20)) * 0x01000193u;
			for (const MeshPrimitive& Primitive : Instance->Mesh->Primitives)
				Hash = (Hash ^ Primitive.GPU.GetTriangleCount(0)) * 0x01000193u;
			Result += Hash; // in any order
		}
		return Result;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Rays

	struct WaterMapTraceConstants // WaterMapTrace.hlsl
	{
		u64     Output  = 0;
		Vector2 Origin;
		float   Spacing = 0;
		u32     Width   = 0;
		float   Top     = 0;
		float   Height  = 0;
		float   Level   = 0;
		u32     Flat    = 0;
		u32     Mode    = 0;
		u32     Object  = 0; // the water's dense index
	};

	struct WaterMapTraceShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/WaterMapTrace.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct PipelinePermutation
		{
			u32 MaxRecursionDepth = 1;
		};

		static RayTracingPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			RayTracingPipelineDesc Desc;
			Desc.Name = "WaterMapTrace";
			Desc.MaxRecursionDepth = Permutation.MaxRecursionDepth;
			return Desc;
		}

		struct Parameters
		{
			ShaderGPUScene              GPUScene;
			ShaderAccelerationStructure Scene;
			ShaderPushConstants<WaterMapTraceConstants> Constants { {}, ShaderType::Raygen };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.GPUScene);
			Binder.Bind(Params.Scene, 2, 0);
			Binder.Bind(Params.Constants);
		}
	};

	static constexpr float WaterInside     = -2000;
	static constexpr float WaterNone       = -3000;
	static constexpr float WaterBottomless = 10000;

	struct WaterTexel // of WaterMapTrace.hlsl
	{
		float   Level;
		float   Depth; // or one of the above
		Vector2 Flow;  // where the mesh says that it flows, m/s
		float   Own;   // 1: this water's mesh is here, 0: another piece of the river
	};

	static constexpr int ScanPoints    = 16; // along a tile
	static constexpr int ScanBatch     = 512 * 1024; // points a frame
	static constexpr int TileBatch     = 8; // tiles a frame
	static constexpr int OpenStep      = 8; // texels between points of the open distance
	static constexpr int OpenPoints    = WaterMapTile / OpenStep + 3; // along a tile, one more at both ends
	static constexpr int TileTexels    = WaterMapTileStored * WaterMapTileStored;
	static constexpr u64 TileBytes     = TileTexels * sizeof(WaterTexel) + OpenPoints * OpenPoints * sizeof(float);

	struct WaterBakeSystem::Job
	{
		struct Tile
		{
			int X = 0, Z = 0;
			std::vector<WaterTexel> Water; // WaterMapTileStored^2
			std::vector<float>   Open;  // OpenPoints^2
		};

		HWaterMap   Map;
		u64         WaterGuid = 0;
		std::string Path;
		Vector2     Corner; // Map.Origin in the world
		float       Depth = 0;
		float       FlowSpeed = 0;
		WaterMapTraceConstants Constants; // what all rays share
		std::chrono::steady_clock::time_point Start = std::chrono::steady_clock::now();

		std::vector<float> Scan; // depths, ScanPoints^2 a tile
		size_t             Scanned = 0;
		std::vector<Tile>  Tiles;
		size_t             Traced = 0;

		Buffer* Output   = nullptr;
		Buffer* Readback = nullptr;
		size_t  InFlight = 0; // points or tiles in it

		std::unique_ptr<Mesh2> Shaped; // starts as a copy of the authored mesh's geometry; none for still water
		std::string ShapedPath;

		// What the water had before, for when the bake fails
		AssetRef<HWaterMap> PreviousMap;
		AssetRef<Mesh2>     PreviousShaped;
		bool                bSaved = false;

		HTask             Solving; // Finish, once all rays are back
		std::atomic<bool> Stop = false;
		std::atomic<float> Solved = 0; // how much of the flow, 0 to 1
		std::string       Error;
		HWaterBakeResult  Result;

		void Solve();
		void MakeShape(const struct FlowSimulation& Flow, const std::vector<int>& Nearest, const std::vector<float>& Own, const iVector2& First);

		size_t GetScanWidth() const { return (size_t)Map.TilesX * ScanPoints; }
		size_t GetScanSize()  const { return GetScanWidth() * Map.TilesZ * ScanPoints; }
		bool   IsScanning() const { return Scanned < GetScanSize(); }
	};

	// Those with a shaped mesh are drawn with the authored one while a bake is pending
	static void UpdateShapedWaters(EngineWorld& World)
	{
		for (AThing* Thing : World.AllThings)
			if (AWater* Water = Reflection::Cast<AWater>(Thing); Water != nullptr && !Water->ShapedMesh.Path.empty())
				Water->bRenderStateDirty = true;
	}

	WaterBakeSystem::WaterBakeSystem() = default;
	WaterBakeSystem::~WaterBakeSystem() = default;

	bool WaterBakeSystem::IsPending(u64 WaterGuid) const
	{
		return Pending != nullptr && Pending->WaterGuid == WaterGuid;
	}

	float WaterBakeSystem::GetProgress() const
	{
		if (Pending == nullptr)
			return 1;
		const float Scan = (float)Pending->Scanned / (float)Pending->GetScanSize();
		const float Rays = Scan * 0.2f + (Pending->Tiles.empty() ? 0.0f : 0.8f * Pending->Traced / Pending->Tiles.size());
		return Pending->FlowSpeed > 0.01f ? Rays * 0.1f + Pending->Solved * 0.9f : Rays;
	}

	bool WaterBakeSystem::Request(EngineWorld& World, AWater& Water, const std::string& LevelPath, std::string* OutError)
	{
		const auto Fail = [&](const std::string& Error)
		{
			if (OutError) *OutError = Error;
			return false;
		};

		if (IsPending())
			return Fail("Water is being baked already.");
		if (!World.Device->SupportsRayTracing())
			return Fail("Baking water needs ray tracing.");
		if (LevelPath.empty())
			return Fail("Save the level first: the map is saved next to it.");
		if (Water.Mesh.Get() == nullptr)
			return Fail("The water has no mesh.");

		const Transform Place  = Water.GetWorldTransform();
		Box Bounds = Water.Mesh->BoundingBox.CalcTransformedBox(Place.GetMatrix());
		if (Water.FlowSpeed != 0 && !Water.Ocean)
		{
			// the current comes from the piece before and goes on in the next
			Bounds.Min -= Vector3(32, 0, 32);
			Bounds.Max += Vector3(32, 0, 32);
			for (AThing* Thing : World.AllThings)
			{
				const AWater* Other = Reflection::Cast<AWater>(Thing);
				if (Other == nullptr || Other->Mesh.Get() == nullptr)
					continue;
				const Box Near = Other->Mesh->BoundingBox.CalcTransformedBox(Other->TransGlobal.GetMatrix());
				if (Near.Min.X < Bounds.Max.X && Near.Max.X > Bounds.Min.X && Near.Min.Z < Bounds.Max.Z && Near.Max.Z > Bounds.Min.Z)
				{
					Bounds.Min.Y = std::min(Bounds.Min.Y, Near.Min.Y);
					Bounds.Max.Y = std::max(Bounds.Max.Y, Near.Max.Y);
				}
			}
		}
		const Vector3 Size = Bounds.CalcSize();

		std::unique_ptr<Job> New = std::make_unique<Job>();
		HWaterMap& Map = New->Map;
		Map.TexelSize  = Water.GetMapTexelSize();
		const float Tile = Map.TexelSize * WaterMapTile;
		Map.TilesX     = std::max((int)ceilf(Size.X / Tile), 1);
		Map.TilesZ     = std::max((int)ceilf(Size.Z / Tile), 1);
		if (Map.TilesX > 2048 || Map.TilesZ > 2048)
			return Fail("The water is too large for this Map Texel Size: raise it.");
		Map.Captured    = Place;
		Map.Source      = GetWaterSource(*Water.Mesh.Get());
		Map.ShapeDetail = Water.GetShapeDetail();
		Map.Origin   = Vector3(Bounds.Min.X - Place.Position.X, 0, Bounds.Min.Z - Place.Position.Z);

		New->WaterGuid = (u64)Water.Guid;
		New->Path      = MakeWaterMapPath(LevelPath, New->WaterGuid);
		New->Corner    = Vector2(Bounds.Min.X, Bounds.Min.Z);
		New->Depth     = Water.Depth;
		New->FlowSpeed = Water.Ocean ? 0 : fabsf(Water.FlowSpeed);
		New->Constants.Top    = Bounds.Max.Y + 1;
		New->Constants.Height = Size.Y + 2;
		New->Constants.Level  = Bounds.CalcCenter().Y;
		New->Constants.Flat   = Water.Ocean ? 1 : 0;
		New->Scan.reserve(New->GetScanSize());
		if (New->FlowSpeed > 0.01f)
		{
			New->ShapedPath = std::filesystem::path(New->Path).replace_extension(".cas").generic_string();
			New->Shaped     = std::make_unique<Mesh2>();
			New->Shaped->ImportSettings.GenerateLightmapUVs = false;
			New->Shaped->CastShadows = Water.Mesh->CastShadows;
			for (const MeshPrimitive& Source : Water.Mesh->Primitives)
			{
				MeshPrimitive& Primitive  = New->Shaped->Primitives.emplace_back();
				Primitive.Name            = Source.Name;
				Primitive.DefaultMaterial = Source.DefaultMaterial;
				Primitive.CPU             = Source.CPU;
				Primitive.CPU.UV2.clear();
			}
		}

		const u64 Bytes = std::max<u64>(ScanBatch * sizeof(WaterTexel), TileBatch * TileBytes);
		New->Output = World.Device->CreateBuffer(BufferDesc(Bytes, BufferType::UAV), nullptr);
		World.Device->SetDebugName(New->Output, "Water Map Rays");
		BufferDesc Desc;
		Desc.Size        = Bytes;
		Desc.HostVisible = true;
		Desc.CpuAccess   = BufferCpuAccess::Read;
		New->Readback    = World.Device->CreateBuffer(Desc, nullptr);
		World.Device->SetDebugName(New->Readback, "Water Map Readback");

		// It points at its map from now on (an undoable edit in the editor); the file is there once it is done
		New->PreviousMap    = Water.Map;
		New->PreviousShaped = Water.ShapedMesh;
		if (Water.Map.Path != New->Path)
			Water.Map = AssetRef<HWaterMap>(New->Path);
		if (Water.ShapedMesh.Path != New->ShapedPath)
			Water.ShapedMesh = AssetRef<Mesh2>(New->ShapedPath);

		Pending = std::move(New);
		UpdateShapedWaters(World);
		World.UpdateRenderStates(); // the next frame's rays see the authored meshes
		World.SceneGPU->Ocean.StaysFlat = true; // and oceans without their waves
		LastError.clear();
		return true;
	}

	void WaterBakeSystem::AddPasses(RenderGraph& Graph, EngineWorld& World)
	{
		if (Pending == nullptr || Pending->InFlight != 0 || Pending->Solving.IsValid())
			return;

		struct HTrace
		{
			WaterMapTraceConstants Constants;
			u32 Width, Height;
		};
		std::vector<HTrace> Traces;
		Job&      Bake    = *Pending;
		if (AWater* Water = World.FindThingByGuid<AWater>(Bake.WaterGuid))
			for (int i = 0; i < (int)Graph.Scene->Meshes.Size(); i++)
				if (const HStableMeshInstanceId Id = Graph.Scene->Meshes.Data()[i].Instance; Id.index == Water->GetMeshInstanceHandle().index && Id.generation == Water->GetMeshInstanceHandle().generation)
					Bake.Constants.Object = (u32)i;
		const u64 Address = Bake.Output->GetDeviceAddress();
		if (Bake.IsScanning())
		{
			const size_t Width = Bake.GetScanWidth(), Row = Bake.Scanned / Width;
			const size_t Rows  = std::min(std::max<size_t>(ScanBatch / Width, 1), Bake.GetScanSize() / Width - Row);
			const float  Step  = Bake.Map.TexelSize * WaterMapTile / ScanPoints;

			HTrace Trace{ Bake.Constants, (u32)Width, (u32)Rows };
			Trace.Constants.Output  = Address;
			Trace.Constants.Origin  = Bake.Corner + Vector2(0.5f, Row + 0.5f) * Step;
			Trace.Constants.Spacing = Step;
			Trace.Constants.Width   = (u32)Width;
			Traces.push_back(Trace);
			Bake.InFlight = Width * Rows;
		}
		else
		{
			Bake.InFlight = std::min<size_t>(TileBatch, Bake.Tiles.size() - Bake.Traced);
			for (size_t i = 0; i < Bake.InFlight; i++)
			{
				const Job::Tile& Tile   = Bake.Tiles[Bake.Traced + i];
				const float      Texel  = Bake.Map.TexelSize;
				const Vector2    Corner = Bake.Corner + Vector2((float)Tile.X, (float)Tile.Z) * (Texel * WaterMapTile);

				HTrace Trace{ Bake.Constants, WaterMapTileStored, WaterMapTileStored };
				Trace.Constants.Output  = Address + i * TileBytes;
				Trace.Constants.Origin  = Corner - Vector2(0.5f, 0.5f) * Texel;
				Trace.Constants.Spacing = Texel;
				Trace.Constants.Width   = WaterMapTileStored;
				Traces.push_back(Trace);

				Trace.Width = Trace.Height = OpenPoints;
				Trace.Constants.Output += TileTexels * sizeof(WaterTexel);
				Trace.Constants.Origin  = Corner - Vector2(1, 1) * (Texel * OpenStep);
				Trace.Constants.Spacing = Texel * OpenStep;
				Trace.Constants.Width   = OpenPoints;
				Trace.Constants.Mode    = 1;
				Traces.push_back(Trace);
			}
		}

		RENDER_GRAPH_SCOPED_COLOUR(Graph, Geometry);
		WaterMapTraceShader::Parameters Params;
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<WaterMapTraceShader>(Params);
		Graph.AddPass("Bake Water", RenderGraphPassType::Compute, {}, Dependencies, [Traces = std::move(Traces), Output = Bake.Output, Readback = Bake.Readback](RenderGraphContext& Context)
		{
			WaterMapTraceShader::Parameters Params;
			Params.Scene = Context.Scene->TLAS;
			RayTracingPipeline* Pipeline = GetRayTracingPipeline<WaterMapTraceShader>(Context, WaterMapTraceShader::Permutation {}, WaterMapTraceShader::PipelinePermutation {});
			Context.CommandBuffer->BindRayTracingPipeline(Pipeline);
			for (const HTrace& Trace : Traces)
			{
				Params.Constants.Value = Trace.Constants;
				Context.BindRayTracingParameters<WaterMapTraceShader>(Pipeline, Params);
				Context.CommandBuffer->TraceRays(Pipeline, Trace.Width, Trace.Height, 1);
			}

			const VkCommandBuffer Cmd = Context.CommandBuffer->_CmdBuf;
			VkMemoryBarrier Barrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
			Barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
			Barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			vkCmdPipelineBarrier(Cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &Barrier, 0, nullptr, 0, nullptr);
			const VkBufferCopy Copy{ 0, 0, Readback->GetDesc().Size };
			vkCmdCopyBuffer(Cmd, static_cast<BufferVulkan*>(Output)->_Buffer, static_cast<BufferVulkan*>(Readback)->_Buffer, 1, &Copy);
			Barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			Barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
			vkCmdPipelineBarrier(Cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &Barrier, 0, nullptr, 0, nullptr);
		});
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// From rays to distances

	// How far every texel is from the nearest one that is marked, in texels, exactly (Felzenszwalb and
	// Huttenlocher 2012)
	static std::vector<float> FindDistances(const std::vector<u8>& Marked, int Size)
	{
		constexpr float Far = 1e12f;
		std::vector<float> Result(Marked.size());
		for (size_t i = 0; i < Marked.size(); i++)
			Result[i] = Marked[i] ? 0.0f : Far;

		std::vector<float> Line(Size), Edge(Size + 1);
		std::vector<int>   Low(Size);
		const auto Pass = [&](size_t First, size_t Step)
		{
			for (int i = 0; i < Size; i++)
				Line[i] = Result[First + i * Step];
			int k = 0;
			Low[0]  = 0;
			Edge[0] = -Far;
			Edge[1] = Far;
			for (int i = 1; i < Size; i++)
			{
				float Cross = 0;
				for (;; k--)
				{
					const float j = (float)Low[k];
					Cross = ((Line[i] + (float)i * i) - (Line[Low[k]] + j * j)) / (2 * i - 2 * j);
					if (Cross > Edge[k] || k == 0)
						break;
				}
				if (Cross <= Edge[k]) // k is 0: the first isn't lowest anywhere
				{
					Low[0]  = i;
					Edge[1] = Far;
					continue;
				}
				k++;
				Low[k]      = i;
				Edge[k]     = Cross;
				Edge[k + 1] = Far;
			}
			k = 0;
			for (int i = 0; i < Size; i++)
			{
				while (Edge[k + 1] < i)
					k++;
				const float Away = (float)(i - Low[k]);
				Result[First + i * Step] = Away * Away + Line[Low[k]];
			}
		};
		for (int x = 0; x < Size; x++)
			Pass(x, Size);
		for (int y = 0; y < Size; y++)
			Pass((size_t)y * Size, 1);
		for (float& Value : Result)
			Value = sqrtf(Value);
		return Result;
	}

	// The mean of the texels up to Radius away along both axes, Times over
	static void Blur(std::vector<float>& Values, int Width, int Height, int Radius, int Times)
	{
		const auto Pass = [&](int Lines, int Size, size_t Next, size_t Step)
		{
			TaskSystem::Get().ParallelFor("Blur", (u32)Lines, 64, [&](u32 Begin, u32 End)
			{
				std::vector<float> Line(Size);
				for (u32 l = Begin; l < End; l++)
				{
					const size_t First = l * Next;
					const auto At = [&](int i) { return Values[First + std::clamp(i, 0, Size - 1) * Step]; };
					double Sum = 0;
					for (int i = -Radius; i <= Radius; i++)
						Sum += At(i);
					for (int i = 0; i < Size; i++)
					{
						Line[i] = (float)(Sum / (2 * Radius + 1));
						Sum += At(i + Radius + 1) - At(i - Radius);
					}
					for (int i = 0; i < Size; i++)
						Values[First + i * Step] = Line[i];
				}
			}, EProfileColour::Geometry);
		};
		for (int Time = 0; Time < Times; Time++)
		{
			Pass(Width, Height, 1, Width);
			Pass(Height, Width, Width, 1);
		}
	}

	static u16 ToHalf(float Value)
	{
		return Float32to16(Float32{ .f = Value }).u;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Water that flows: shallow water over the bed until it has settled, half a minute and more of it.
	//
	// Finite volumes that keep still water still over any bed (Audusse 2004) with HLLC between them, so where fast
	// water meets slow there is a jump. The mesh says how high
	// the water stands: the level is pulled to it, slowly, so that a river stays the one that was built while rocks
	// and jumps still shape it. The friction is found so that the mean speed is FlowSpeed: steep parts get
	// faster than that, deep and flat ones slower. One that is flat all the way is pushed.
	//
	// Shallow water has no standing waves of its own, the ones behind a jump or a rock: those are carried along with
	// the current as a wave that turns with g / speed, which is how such waves stand.

	struct FlowSimulation
	{
		static constexpr float G       = 9.81f;
		static constexpr float Seconds = 60, MeanSeconds = 12;

		enum ECell : u8 { Land, Wet, End }; // End: near where the mesh ends, the water comes and goes there

		int   Width = 0, Height = 0;
		float Texel = 1, FlowSpeed = 1;

		// a cell each
		std::vector<u8>      Kind;
		std::vector<float>   Level, Bed; // the mesh's height, the ground's
		std::vector<Vector2> Target;     // where the mesh says that it flows, m/s

		// what comes out
		std::vector<Vector2> Flow;
		std::vector<float>   Raised, Foam;
		float Mismatch = 0;

		struct State
		{
			std::vector<float> H, Hu, Hv;
			void Resize(size_t Size) { H.assign(Size, 0); Hu.assign(Size, 0); Hv.assign(Size, 0); }
		};

		struct Side { float H, U, V, Z; };  // depth, speed through the side and along it, bed
		struct Flux { float H, U, V; };

		static float MinMod(float A, float B)
		{
			return A * B <= 0 ? 0 : fabsf(A) < fabsf(B) ? A : B;
		}

		static Flux FindFlux(const Side& L, const Side& R)
		{
			const float Cl = sqrtf(G * L.H), Cr = sqrtf(G * R.H);
			if (L.H < 1e-5f && R.H < 1e-5f)
				return { 0, 0, 0 };
			float Sl = std::min(L.U - Cl, R.U - Cr), Sr = std::max(L.U + Cl, R.U + Cr);
			if (L.H < 1e-5f) Sl = R.U - 2 * Cr, Sr = R.U + Cr;
			if (R.H < 1e-5f) Sl = L.U - Cl, Sr = L.U + 2 * Cl;
			const float Fl = L.H * L.U, Fr = R.H * R.U;
			const float Pl = Fl * L.U + 0.5f * G * L.H * L.H, Pr = Fr * R.U + 0.5f * G * R.H * R.H;
			Flux Result;
			if (Sl >= 0)
				Result = { Fl, Pl, 0 };
			else if (Sr <= 0)
				Result = { Fr, Pr, 0 };
			else
			{
				const float Over = 1 / (Sr - Sl);
				Result = { (Sr * Fl - Sl * Fr + Sl * Sr * (R.H - L.H)) * Over, (Sr * Pl - Sl * Pr + Sl * Sr * (Fr - Fl)) * Over, 0 };
			}
			Result.V = Result.H * (Result.H >= 0 ? L.V : R.V);
			return Result;
		}

		static float SpeedOf(float Momentum, float H)
		{
			return H > 0.002f ? std::clamp(Momentum / H, -12.0f, 12.0f) : 0;
		}

		// Its values at the side before it and the one after, along Step
		void FindSides(const State& S, int i, int Step, const std::vector<float>& Through, const std::vector<float>& Along, Side& Before, Side& After) const
		{
			const float H = S.H[i], U = SpeedOf(Through[i], H), V = SpeedOf(Along[i], H);
			float Dh = 0, De = 0, Du = 0, Dv = 0;
			const int A = i - Step, B = i + Step;
			if (Kind[A] != Land && Kind[B] != Land && H > 0.02f)
			{
				Dh = MinMod(H - S.H[A], S.H[B] - H) * 0.5f;
				De = MinMod(H + Bed[i] - S.H[A] - Bed[A], S.H[B] + Bed[B] - H - Bed[i]) * 0.5f;
				Du = MinMod(U - SpeedOf(Through[A], S.H[A]), SpeedOf(Through[B], S.H[B]) - U) * 0.5f;
				Dv = MinMod(V - SpeedOf(Along[A], S.H[A]), SpeedOf(Along[B], S.H[B]) - V) * 0.5f;
			}
			Before = { H - Dh, U - Du, V - Dv, Bed[i] + Dh - De };
			After  = { H + Dh, U + Du, V + Dv, Bed[i] - Dh + De };
		}

		// What a step does to the cell along one axis, per second and metre
		Flux Change(const State& S, int i, int Step, const std::vector<float>& Through, const std::vector<float>& Along) const
		{
			Side Before, After, Other, Unused;
			FindSides(S, i, Step, Through, Along, Before, After);
			const auto Between = [](Side L, Side R, bool bLeft)
			{
				// as deep as the water is over the higher bed
				const float Z = std::max(L.Z, R.Z), Own = bLeft ? L.H : R.H;
				L.H = std::max(L.H + L.Z - Z, 0.0f);
				R.H = std::max(R.H + R.Z - Z, 0.0f);
				Flux Result = FindFlux(L, R);
				const float Now = bLeft ? L.H : R.H;
				Result.U += 0.5f * G * (Own * Own - Now * Now);
				return Result;
			};
			const auto Mirrored = [](Side Value) { Value.U = -Value.U; return Value; };

			Flux In, Out;
			if (Kind[i + Step] != Land)
				FindSides(S, i + Step, Step, Through, Along, Other, Unused);
			else
				Other = Mirrored(After);
			Out = Between(After, Other, true);
			if (Kind[i - Step] != Land)
				FindSides(S, i - Step, Step, Through, Along, Unused, Other);
			else
				Other = Mirrored(Before);
			In = Between(Other, Before, false);
			return { In.H - Out.H, In.U - Out.U + 0.5f * G * (After.H + Before.H) * (Before.Z - After.Z), In.V - Out.V };
		}

		void Run(const std::atomic<bool>& Stop, std::atomic<float>& Done)
		{
			PROFILE_SCOPE("Flow simulation", Geometry);
			TaskSystem&  Tasks = TaskSystem::Get();
			const size_t Size  = (size_t)Width * Height;
			std::vector<int> Cells;
			for (int i = 0; i < (int)Size; i++)
				if (Kind[i] != Land)
					Cells.push_back(i);
			const u32 Count = (u32)Cells.size(), Batch = 1024;

			State Now, Next, Last;
			Now.Resize(Size), Next.Resize(Size), Last.Resize(Size);
			std::vector<float> Cover(Size), NextCover(Size);
			std::vector<Vector2> Wave(Size), NextWave(Size);
			std::vector<float> SumH(Size), SumFoam(Size), SumWave(Size);
			std::vector<Vector2> SumFlow(Size);
			for (int i : Cells)
			{
				Now.H[i]  = std::max(Level[i] - Bed[i], 0.0f);
				Now.Hu[i] = Now.H[i] * Target[i].X;
				Now.Hv[i] = Now.H[i] * Target[i].Y;
			}

			// g h slope = friction speed^2, for the reach as a whole
			double Drive = 0;
			for (int i : Cells)
			{
				const float Dx = Kind[i - 1] != Land && Kind[i + 1] != Land ? Level[i + 1] - Level[i - 1] : 0, Dy = Kind[i - Width] != Land && Kind[i + Width] != Land ? Level[i + Width] - Level[i - Width] : 0;
				Drive += Now.H[i] * std::min(sqrtf(Dx * Dx + Dy * Dy) / (2 * Texel), 0.3f);
			}
			float Friction = std::clamp(float(G * Drive / std::max<size_t>(Cells.size(), 1)) / (FlowSpeed * FlowSpeed), 0.003f, 0.3f);

			const auto Advance = [&](const State& From, State& To, float Step)
			{
				Tasks.ParallelFor("Flow", Count, Batch, [&](u32 Begin, u32 End)
				{
					for (u32 n = Begin; n < End; n++)
					{
						const int  i = Cells[n];
						const Flux X = Change(From, i, 1, From.Hu, From.Hv), Y = Change(From, i, Width, From.Hv, From.Hu);
						const float K = Step / Texel;
						To.H[i]  = std::max(From.H[i] + K * (X.H + Y.H), 0.0f);
						To.Hu[i] = From.Hu[i] + K * (X.U + Y.V);
						To.Hv[i] = From.Hv[i] + K * (X.V + Y.U);
						const float U = SpeedOf(To.Hu[i], To.H[i]), V = SpeedOf(To.Hv[i], To.H[i]);
						const float Slow = To.H[i] / (1 + Step * Friction * sqrtf(U * U + V * V) / std::max(To.H[i], 0.02f));
						To.Hu[i] = U * Slow;
						To.Hv[i] = V * Slow;
					}
				}, EProfileColour::Geometry);
			};

			float Time = 0, Summed = 0;
			while (Time < Seconds && !Stop)
			{
				Done = Time / Seconds;
				std::vector<float> Fastest(Count / Batch + 1);
				std::vector<double> Speeds(Count / Batch + 1);
				Tasks.ParallelFor("Flow speed", Count, Batch, [&](u32 Begin, u32 End)
				{
					float  Most = 0;
					double Sum  = 0;
					for (u32 n = Begin; n < End; n++)
					{
						const int   i = Cells[n];
						const float U = SpeedOf(Now.Hu[i], Now.H[i]), V = SpeedOf(Now.Hv[i], Now.H[i]), C = sqrtf(G * Now.H[i]);
						Most = std::max(Most, std::max(fabsf(U), fabsf(V)) + C);
						Sum += sqrtf(U * U + V * V);
					}
					Fastest[Begin / Batch] = std::max(Fastest[Begin / Batch], Most);
					Speeds[Begin / Batch] += Sum;
				}, EProfileColour::Geometry);
				const float Most = std::max(*std::max_element(Fastest.begin(), Fastest.end()), 0.1f);
				const float Step = std::min(0.4f * Texel / Most, 0.1f);
				double Mean = 0;
				for (double Speed : Speeds)
					Mean += Speed / Count;
				Friction = std::clamp(Friction * powf(float(Mean) / FlowSpeed, 0.4f * Step), 0.003f, 0.3f);

				// A mesh without a slope, or with less than its bed needs: as if it had one
				const float Push = Friction <= 0.003f ? std::clamp(1 - float(Mean) / FlowSpeed, 0.0f, 1.0f) * 0.5f * Step : 0;

				// Heun's method
				Advance(Now, Next, Step);
				Advance(Next, Last, Step);
				const bool bSum = Time > Seconds - MeanSeconds;
				Summed += bSum ? Step : 0;
				Tasks.ParallelFor("Flow foam", Count, Batch, [&](u32 Begin, u32 End)
				{
					for (u32 n = Begin; n < End; n++)
					{
						const int i = Cells[n];
						float H  = 0.5f * (Now.H[i] + Last.H[i]);
						float Hu = 0.5f * (Now.Hu[i] + Last.Hu[i]), Hv = 0.5f * (Now.Hv[i] + Last.Hv[i]);
						const float Pushed = Push / std::max(Target[i].Length(), 0.01f);
						const float U = SpeedOf(Hu, H) + Target[i].X * Pushed, V = SpeedOf(Hv, H) + Target[i].Y * Pushed, Speed = sqrtf(U * U + V * V);

						// To the mesh: quickly where the water comes and goes
						const float Pull = 1 - expf(-Step / (Kind[i] == End ? 0.3f : 5.0f));
						const float Goal = std::max(Level[i] - Bed[i], 0.0f);
						const float NewH = H + (Goal - H) * Pull;
						Hu = U * NewH, Hv = V * NewH;
						if (Kind[i] == End)
						{
							Hu += (Goal * Target[i].X - Hu) * Pull;
							Hv += (Goal * Target[i].Y - Hv) * Pull;
						}
						Next.H[i] = NewH, Next.Hu[i] = Hu, Next.Hv[i] = Hv;

						// Water breaks where it is stopped, and where its surface is steep
						const auto At = [&](int Other) { return Kind[Other] != Land ? Other : i; };
						const int  E = At(i + 1), W = At(i - 1), S = At(i + Width), N = At(i - Width);
						const float Closing = -(SpeedOf(Now.Hu[E], Now.H[E]) - SpeedOf(Now.Hu[W], Now.H[W]) + SpeedOf(Now.Hv[S], Now.H[S]) - SpeedOf(Now.Hv[N], Now.H[N])) / (2 * Texel);
						const float SlopeX = (Now.H[E] + Bed[E] - Now.H[W] - Bed[W]) / (2 * Texel), SlopeY = (Now.H[S] + Bed[S] - Now.H[N] - Bed[N]) / (2 * Texel);
						const float Slope  = sqrtf(SlopeX * SlopeX + SlopeY * SlopeY);
						const float Froude = Speed / sqrtf(G * std::max(H, 0.05f));
						const float Jump   = H < 0.04f ? 0 : std::clamp((Closing - 0.6f) / 2.0f, 0.0f, 1.0f) * std::clamp((Froude - 0.3f) / 0.5f, 0.0f, 1.0f);
						const float Breaks = std::max(Jump, H < 0.04f ? 0 : std::clamp((Slope - 0.3f) / 0.5f, 0.0f, 1.0f));

						const auto Carried = [&](const auto& Values)
						{
							const auto Upwind = [&](float Way, int Before, int After, int Offset)
							{
								const int   Up   = Way > 0 ? Before : After, Down = Way > 0 ? After : Before;
								const int   Further = Kind[Up] != Land && Up != i ? At(Up + (Way > 0 ? -Offset : Offset)) : Up;
								auto Slope0 = Values[i] - Values[Up], Slope1 = Values[Down] - Values[i], Slope2 = Values[Up] - Values[Further];
								// second order where it is smooth
								return (Slope0 + (Limit(Slope0, Slope1) - Limit(Slope2, Slope0)) * 0.5f) * (fabsf(Way) / Texel);
							};
							return Values[i] - (Upwind(U, W, E, 1) + Upwind(V, N, S, Width)) * Step;
						};
						const float NewCover = Carried(Cover);
						NextCover[i] = std::clamp(NewCover + Step * (Breaks * 5.0f * (1 - NewCover) - NewCover / 3.5f), 0.0f, 1.0f);

						// The waves that stand behind it, 2 pi speed^2 / g long
						Vector2 NewWave = Carried(Wave);
						const float Turn = Step * G / std::max(Speed, 0.3f), Long = 6.283f * Speed * Speed / G;
						const float Cos = cosf(Turn), Sin = sinf(Turn);
						NewWave = Vector2(NewWave.X * Cos - NewWave.Y * Sin, NewWave.X * Sin + NewWave.Y * Cos);
						NewWave = NewWave * expf(-Step / (Long < 4 * Texel ? 0.3f : 3.0f));
						const float Highest = std::min(0.35f * H, 0.05f * Long);
						NewWave.X += Step * 2.5f * Jump * Highest;
						const float Length = NewWave.Length();
						NextWave[i] = Length > Highest ? NewWave * (Highest / Length) : NewWave;

						if (bSum)
						{
							SumH[i]    += Step * (NewH + Bed[i]);
							SumFlow[i] += Vector2(U, V) * Step;
							SumFoam[i] += Step * NextCover[i];
							SumWave[i] += Step * NextWave[i].X;
						}
					}
				}, EProfileColour::Geometry);
				std::swap(Now, Next);
				std::swap(Cover, NextCover);
				std::swap(Wave, NextWave);
				Time += Step;
			}

			// How much it stands out of its surroundings: the mesh has the rest
			Flow.assign(Size, Vector2(0, 0));
			Raised.assign(Size, 0);
			Foam.assign(Size, 0);
			std::vector<float> Wide(Size), Weights(Size);
			double Squares = 0;
			for (int i : Cells)
			{
				Flow[i]    = SumFlow[i] * (1 / Summed);
				Foam[i]    = SumFoam[i] / Summed;
				Raised[i]  = SumH[i] / Summed - std::max(Level[i], Bed[i]);
				Wide[i]    = Raised[i];
				Weights[i] = 1;
				Squares   += Raised[i] * Raised[i];
			}
			Mismatch = (float)sqrt(Squares / std::max<size_t>(Cells.size(), 1));
			const int Radius = std::max((int)lroundf(3 / Texel), 1);
			Blur(Wide, Width, Height, Radius, 2);
			Blur(Weights, Width, Height, Radius, 2);
			for (int i : Cells)
				Raised[i] = Kind[i] == End ? 0 : std::clamp(Raised[i] - Wide[i] / std::max(Weights[i], 1e-3f) + SumWave[i] / Summed, -0.6f * std::max(Level[i] - Bed[i], 0.0f), 1.0f);
		}

		static float   Limit(float A, float B) { return MinMod(A, B); }
		static Vector2 Limit(const Vector2& A, const Vector2& B) { return Vector2(MinMod(A.X, B.X), MinMod(A.Y, B.Y)); }
	};

	// The tiles to trace: those with water that have land within reach
	void WaterBakeSystem::FindTiles()
	{
		Job& Bake = *Pending;
		const int X = Bake.Map.TilesX, Z = Bake.Map.TilesZ;
		std::vector<u8> HasWater(X * Z), HasLand(X * Z);
		for (size_t i = 0; i < Bake.Scan.size(); i++)
		{
			const size_t Tile = i / Bake.GetScanWidth() / ScanPoints * X + i % Bake.GetScanWidth() / ScanPoints;
			HasWater[Tile] |= Bake.Scan[i] >= 0;
			HasLand[Tile]  |= Bake.Scan[i] < 0 && Bake.Scan[i] != WaterNone;
		}

		Bake.Map.Index.Bytes.assign((size_t)X * Z * sizeof(u16), 0);
		u16* Index = reinterpret_cast<u16*>(Bake.Map.Index.Bytes.data());
		const int Reach = (WaterMapReach + WaterMapTile - 1) / WaterMapTile;
		for (int z = 0; z < Z; z++)
		{
			for (int x = 0; x < X; x++)
			{
				if (!HasWater[z * X + x])
				{
					Index[z * X + x] = HasLand[z * X + x] ? HWaterMap::TileDry : HWaterMap::TileOpen;
					// its water may be between the points
					bool bNextToWater = false;
					for (int i = 0; i < 9; i++)
					{
						const int nx = x + i % 3 - 1, nz = z + i / 3 - 1;
						bNextToWater |= nx >= 0 && nz >= 0 && nx < X && nz < Z && HasWater[nz * X + nx];
					}
					if (!bNextToWater || !HasLand[z * X + x])
						continue;
				}
				bool bLand = false;
				for (int nz = std::max(z - Reach, 0); nz <= std::min(z + Reach, Z - 1) && !bLand; nz++)
					for (int nx = std::max(x - Reach, 0); nx <= std::min(x + Reach, X - 1) && !bLand; nx++)
						bLand = HasLand[nz * X + nx] != 0;
				if (bLand)
					Bake.Tiles.push_back({ x, z });
			}
		}
	}

	bool WaterBakeSystem::PostExecute(EngineWorld& World)
	{
		if (Pending != nullptr && Pending->Solving.IsValid())
		{
			if (!TaskSystem::Get().IsDone(Pending->Solving))
				return false;
			if (!Finish(World))
				Log::Error("%s", LastError.c_str());
			Reset(World);
			return true;
		}
		if (Pending == nullptr || Pending->InFlight == 0)
			return false;

		World.Device->QueueWaitIdle();
		Job& Bake = *Pending;
		std::vector<u8> Bytes;
		if (!ReadReadbackBuffer(*World.Device, Bake.Readback, Bytes))
		{
			Reset(World);
			LastError = "Couldn't read the water's rays back.";
			Log::Error("%s", LastError.c_str());
			return true;
		}

		if (Bake.IsScanning())
		{
			const WaterTexel* Points = reinterpret_cast<const WaterTexel*>(Bytes.data());
			for (size_t i = 0; i < Bake.InFlight; i++)
				Bake.Scan.push_back(Points[i].Depth);
			Bake.Scanned += Bake.InFlight;
			if (!Bake.IsScanning())
				FindTiles();
		}
		else
		{
			for (size_t i = 0; i < Bake.InFlight; i++)
			{
				Job::Tile& Tile  = Bake.Tiles[Bake.Traced + i];
				const u8*  Water = Bytes.data() + i * TileBytes;
				const u8*  Open  = Water + TileTexels * sizeof(WaterTexel);
				Tile.Water.assign((const WaterTexel*)Water, (const WaterTexel*)Open);
				Tile.Open.assign((const float*)Open, (const float*)(Water + TileBytes));
			}
			Bake.Traced += Bake.InFlight;
		}
		Bake.InFlight = 0;
		if (Bake.IsScanning() || Bake.Traced < Bake.Tiles.size())
			return false;

		// Seconds for a river: the frames go on
		Bake.Solving = TaskSystem::Get().Launch("Water map", [&Bake] { Bake.Solve(); }, {}, ETaskPriority::Background, EProfileColour::Geometry);
		return false;
	}

	// The map from what the rays found
	void WaterBakeSystem::Job::Solve()
	{
		Job&       Bake  = *this;
		HWaterMap& Map   = Bake.Map;
		u16*       Index = reinterpret_cast<u16*>(Map.Index.Bytes.data());
		std::vector<int> TileAt((size_t)Map.TilesX * Map.TilesZ, -1);
		for (size_t i = 0; i < Bake.Tiles.size(); i++)
			TileAt[Bake.Tiles[i].Z * Map.TilesX + Bake.Tiles[i].X] = (int)i;

		const bool  bOcean = Bake.Constants.Flat != 0;
		const float Texel  = Map.TexelSize, Reach = Map.GetReach();
		std::vector<std::vector<u16>> Results(Bake.Tiles.size());
		std::vector<float> Wet(Bake.Tiles.size()), Deepest(Bake.Tiles.size());
		TaskSystem::Get().ParallelFor("Water map tiles", (u32)Bake.Tiles.size(), 1, [&](u32 Begin, u32 End)
		{
			constexpr int Around = WaterMapReach + 1, Size = WaterMapTile + 2 * Around;
			std::vector<u8>    Dry(Size * Size);
			std::vector<float> Depths(Size * Size);
			for (u32 t = Begin; t < End; t++)
			{
				const Job::Tile& Tile = Bake.Tiles[t];

				// The tile and as much around it as matters
				for (int z = 0; z < Size; z++)
				{
					for (int x = 0; x < Size; x++)
					{
						const int gx = Tile.X * WaterMapTile + x - Around, gz = Tile.Z * WaterMapTile + z - Around;
						float     Value = WaterNone;
						if (gx >= 0 && gz >= 0 && gx < Map.TilesX * WaterMapTile && gz < Map.TilesZ * WaterMapTile)
						{
							const int tx = gx / WaterMapTile, tz = gz / WaterMapTile, Other = TileAt[tz * Map.TilesX + tx];
							const int lx = gx % WaterMapTile, lz = gz % WaterMapTile;
							Value = Other >= 0 ? Bake.Tiles[Other].Water[(lz + 1) * WaterMapTileStored + lx + 1].Depth :
								Bake.Scan[(gz * ScanPoints / WaterMapTile) * Bake.GetScanWidth() + gx * ScanPoints / WaterMapTile];
						}
						else
						{
							// past the edge of the water: the border knows the neighbouring piece
							const int lx = x - Around + 1, lz = z - Around + 1;
							if (lx >= 0 && lz >= 0 && lx < WaterMapTileStored && lz < WaterMapTileStored)
								Value = Tile.Water[lz * WaterMapTileStored + lx].Depth;
						}
						Dry[z * Size + x]    = Value < 0 && Value != WaterNone;
						Depths[z * Size + x] = Value;
					}
				}

				// Below 0 on land
				const auto FindShore = [&](const std::vector<u8>& Land)
				{
					std::vector<float> Away = FindDistances(Land, Size);
					std::vector<u8> Other(Land.size());
					for (size_t i = 0; i < Land.size(); i++)
						Other[i] = !Land[i];
					const std::vector<float> Inland = FindDistances(Other, Size);
					for (size_t i = 0; i < Land.size(); i++)
						Away[i] = Land[i] ? 0.5f - Inland[i] : Away[i] - 0.5f;
					return Away;
				};
				const std::vector<float> Shore = FindShore(Dry);
				std::vector<float> Beach = Shore;
				if (bOcean)
				{
					// Land as the long waves see it: without the rocks and with a smoother coast
					std::vector<float> Land(Dry.begin(), Dry.end());
					Blur(Land, Size, Size, std::max((int)lroundf(8 / Texel), 1), 3);
					std::vector<u8> Large(Land.size());
					for (size_t i = 0; i < Land.size(); i++)
						Large[i] = Land[i] > 0.5f;
					Beach = FindShore(Large);
					Blur(Beach, Size, Size, std::max((int)lroundf(4 / Texel), 1), 2);
				}

				// Past the end of the bed it falls off to the water's own depth
				const float Fall = 0.15f * Texel;
				for (float& Depth : Depths)
					Depth = Depth == WaterBottomless ? 1e9f : Depth;
				for (int Pass = 0; Pass < 2; Pass++)
				{
					for (int n = 0; n < Size * Size; n++)
					{
						const int i = Pass == 0 ? n : Size * Size - 1 - n, Side = Pass == 0 ? -1 : 1;
						const int x = i % Size, z = i / Size;
						if (Depths[i] < WaterBottomless)
							continue; // a bed
						for (const auto& [dx, dz, Way] : { std::tuple(Side, 0, 1.0f), std::tuple(0, Side, 1.0f), std::tuple(Side, Side, 1.414f), std::tuple(-Side, Side, 1.414f) })
						{
							if (x + dx < 0 || x + dx >= Size || z + dz < 0 || z + dz >= Size)
								continue;
							float Next = Depths[i + dx + dz * Size];
							if (Next < 0)
								continue;
							Next = Next >= WaterBottomless ? Next - WaterBottomless : Next; // one that was reached
							if (Next < 1e8f)
								Depths[i] = std::min(Depths[i], WaterBottomless + std::max(Next + Fall * Way, 0.0f));
						}
					}
				}

				std::vector<u16>& Result = Results[t];
				Result.resize(TileTexels * 4);
				bool bNear = false;
				for (int z = 0; z < WaterMapTileStored; z++)
				{
					for (int x = 0; x < WaterMapTileStored; x++)
					{
						const size_t i = (size_t)(z + Around - 1) * Size + x + Around - 1;
						float Depth = Depths[i];
						if (Depth == WaterNone) // under a bank mostly: as the water next to it
						{
							Depth = 0;
							for (int n = 0; n < 25 && Depth == 0; n++)
							{
								const float Next = Depths[i + (n % 5 - 2) + (n / 5 - 2) * Size];
								Depth = Next > 0 && Next < WaterBottomless ? Next : 0;
							}
						}
						else if (Depth < 0)
							Depth = Depth == WaterInside ? -0.5f : std::max(Depth, -20.0f);
						else
						{
							const bool bBed = Depth < WaterBottomless;
							Depth = bBed ? Depth : std::max(std::min(Depth - WaterBottomless, Bake.Depth), 0.0f);
							bNear |= Shore[i] < WaterMapReach;
							if (x > 0 && z > 0 && x <= WaterMapTile && z <= WaterMapTile)
							{
								Wet[t]    += Texel * Texel;
								Deepest[t] = std::max(Deepest[t], bBed ? Depth : 0.0f);
							}
						}

						// Between the points of the open distance that are on water
						const float ox = (x - 0.5f) / OpenStep + 1, oz = (z - 0.5f) / OpenStep + 1;
						const int   px = (int)ox, pz = (int)oz;
						float Open = 0, Weights = 0;
						for (int n = 0; n < 4; n++)
						{
							const float Value  = Tile.Open[(pz + n / 2) * OpenPoints + px + n % 2];
							const float Weight = Value < 0 ? 0.0f : fabsf(1 - n % 2 - (ox - px)) * fabsf(1 - n / 2 - (oz - pz)) + 1e-4f;
							Open    += Value * Weight;
							Weights += Weight;
						}
						Open = Weights > 0 ? Open / Weights : Texel * OpenStep;

						u16* Out = &Result[(z * WaterMapTileStored + x) * 4];
						Out[0] = ToHalf(Depth);
						Out[1] = ToHalf(std::clamp(Shore[i] * Texel, -Reach, Reach));
						Out[2] = ToHalf(std::clamp(Beach[i] * Texel, -Reach, Reach));
						Out[3] = ToHalf(Open * 0.001f);
					}
				}
				if (!bNear)
					Result.clear();
			}
		}, EProfileColour::Geometry);

		// The current: over all of the tiles at once
		std::unique_ptr<FlowSimulation> Flow;
		iVector2 First(INT_MAX, INT_MAX);
		std::vector<int> Nearest; // for each cell, the wet one next to it
		std::vector<float> Own;
		if (Bake.FlowSpeed > 0.01f)
		{
			const auto Start = std::chrono::steady_clock::now();
			const auto ForEach = [&](auto&& Fn)
			{
				for (const Job::Tile& Tile : Bake.Tiles)
					for (int z = 0; z < WaterMapTile; z++)
						for (int x = 0; x < WaterMapTile; x++)
							Fn(Tile.X * WaterMapTile + x, Tile.Z * WaterMapTile + z, Tile.Water[(z + 1) * WaterMapTileStored + x + 1]);
			};
			iVector2 End(INT_MIN, INT_MIN);
			ForEach([&](int x, int z, const WaterTexel& Water)
			{
				if (Water.Depth < 0)
					return;
				First = iVector2(std::min(First.X, x), std::min(First.Y, z));
				End   = iVector2(std::max(End.X, x), std::max(End.Y, z));
			});
			const int Pad = 8;
			First = iVector2(First.X - Pad, First.Y - Pad);
			Flow  = std::make_unique<FlowSimulation>();
			Flow->Width     = End.X - First.X + Pad + 1;
			Flow->Height    = End.Y - First.Y + Pad + 1;
			Flow->Texel     = Texel;
			Flow->FlowSpeed = Bake.FlowSpeed;
			if (End.X < 0 || (size_t)Flow->Width * Flow->Height > 64u * 1024 * 1024)
			{
				Error = End.X < 0 ? "The river has no water over its bed." : "The river is too large to simulate: cut it into pieces, or raise Map Texel Size.";
				return;
			}

			const int    W = Flow->Width;
			const size_t Size = (size_t)W * Flow->Height;
			Flow->Kind.assign(Size, FlowSimulation::Land);
			Flow->Level.assign(Size, 0);
			Flow->Bed.assign(Size, 0);
			Flow->Target.assign(Size, Vector2(0, 0));
			std::vector<u8> Covered(Size); // by a water mesh, on land too
			Own.assign(Size, 0);
			ForEach([&](int x, int z, const WaterTexel& Water)
			{
				x -= First.X;
				z -= First.Y;
				if (x < 1 || z < 1 || x >= W - 1 || z >= Flow->Height - 1)
					return;
				const int i = z * W + x;
				Covered[i] = Water.Depth != WaterNone;
				Own[i]     = Water.Own;
				if (Water.Depth < 0)
					return;
				Flow->Kind[i]   = FlowSimulation::Wet;
				Flow->Level[i]  = Water.Level;
				Flow->Bed[i]    = Water.Level - std::min(Water.Depth, Water.Depth == WaterBottomless ? Bake.Depth : 50.0f);
				Flow->Target[i] = Water.Flow;
			});

			// Outwards from the water, and inwards from where its mesh ends
			const auto Spread = [&](std::vector<int> Front, int Steps, auto&& Take)
			{
				for (int Step = 0; Step < Steps && !Front.empty(); Step++)
				{
					std::vector<int> Next;
					for (int i : Front)
					{
						const int x = i % W, z = i / W;
						for (const auto& [dx, dz] : { std::pair(1, 0), std::pair(-1, 0), std::pair(0, 1), std::pair(0, -1) })
							if (x + dx >= 0 && x + dx < W && z + dz >= 0 && z + dz < Flow->Height && Take(i, i + dx + dz * W))
								Next.push_back(i + dx + dz * W);
					}
					Front = std::move(Next);
				}
			};
			std::vector<int> WetCells, Outside;
			Nearest.assign(Size, -1);
			for (int i = 0; i < (int)Size; i++)
			{
				if (Flow->Kind[i] != FlowSimulation::Land)
				{
					WetCells.push_back(i);
					Nearest[i] = i;
				}
				else if (!Covered[i])
					Outside.push_back(i);
			}
			Spread(Outside, (int)ceilf(3 / Texel), [&](int, int To)
			{
				if (Flow->Kind[To] != FlowSimulation::Wet)
					return false;
				Flow->Kind[To] = FlowSimulation::End;
				return true;
			});
			Spread(WetCells, INT_MAX, [&](int From, int To)
			{
				if (Nearest[To] >= 0)
					return false;
				Nearest[To]     = Nearest[From];
				Flow->Level[To] = Flow->Level[From];
				Flow->Bed[To]   = Flow->Level[From] + 1;
				return true;
			});

			Flow->Run(Stop, Solved);
			if (Stop)
				return;

			// Where it falls, and 2.5 m around: a map from above has no room for a wall of water
			std::vector<int> Front;
			std::vector<float> Falls(Size);
			for (int i : WetCells)
			{
				for (int Step : { 1, W })
				{
					if (Flow->Kind[i + Step] != FlowSimulation::Land && fabsf(Flow->Level[i + Step] - Flow->Level[i]) > 0.8f * Texel && Falls[i] == 0)
					{
						Falls[i] = 1;
						Front.push_back(i);
					}
				}
			}
			Spread(Front, (int)ceilf(2.5f / Texel), [&](int, int To) { return Falls[To] == 0 ? (Falls[To] = 1, true) : false; });
			// Its real shape goes over into the mesh in the 4 m before that
			std::vector<float> Fading = Falls;
			const int Fade = std::max((int)lroundf(1 / Texel), 1);
			for (int i = 0; i < (int)Size; i++)
				if (Falls[i] != 0)
					Front.push_back(i);
			Spread(Front, Fade * 2, [&](int, int To) { return Fading[To] == 0 ? (Fading[To] = 1, true) : false; });
			Blur(Fading, W, Flow->Height, Fade, 2);
			// and at the ends of the piece, where the next one starts
			std::vector<int> ToEnd(Size, INT_MAX);
			Front.clear();
			for (int i : WetCells)
			{
				bool bEnd = Flow->Kind[i] == FlowSimulation::End;
				for (int Step : { 1, -1, W, -W })
					bEnd |= Flow->Kind[i + Step] != FlowSimulation::Land && Own[i + Step] != Own[i];
				if (bEnd)
				{
					ToEnd[i] = 0;
					Front.push_back(i);
				}
			}
			Spread(Front, (int)ceilf(5 / Texel), [&](int From, int To) { return ToEnd[To] == INT_MAX ? (ToEnd[To] = ToEnd[From] + 1, true) : false; });
			for (int i : WetCells)
			{
				const float Inside = std::clamp(((float)std::min(ToEnd[i], 1000) - 1) * Texel / 4, 0.0f, 1.0f);
				Flow->Raised[i] *= Inside * Inside * (3 - 2 * Inside);
				Flow->Raised[i] *= 1 - std::max(std::min(Fading[i], 1.0f), Falls[i]);
				Result.Fastest   = std::max(Result.Fastest, Flow->Flow[i].Length());
				Result.Highest   = std::max(Result.Highest, Flow->Raised[i]);
			}
			Result.Mismatch = Flow->Mismatch;
			Result.SimulationSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - Start).count();
			MakeShape(*Flow, Nearest, Own, First);
		}

		for (size_t i = 0; i < Results.size(); i++)
		{
			u16& Entry = Index[Bake.Tiles[i].Z * Map.TilesX + Bake.Tiles[i].X];
			if (Results[i].empty())
				continue; // stays what the scan found
			Entry = u16(2 + Map.TileCount++);
			const u8* Data = reinterpret_cast<const u8*>(Results[i].data());
			Map.Tiles.Bytes.insert(Map.Tiles.Bytes.end(), Data, Data + Results[i].size() * sizeof(u16));
			for (int n = 0; n < TileTexels && Flow != nullptr; n++)
			{
				const int x = std::clamp(Bake.Tiles[i].X * WaterMapTile + n % WaterMapTileStored - 1 - First.X, 0, Flow->Width - 1);
				const int z = std::clamp(Bake.Tiles[i].Z * WaterMapTile + n / WaterMapTileStored - 1 - First.Y, 0, Flow->Height - 1);
				const int Cell = z * Flow->Width + x, Water = Nearest[Cell];
				const u16 Values[4] = { ToHalf(Flow->Flow[Cell].X), ToHalf(Flow->Flow[Cell].Y), ToHalf(Flow->Raised[Water]), ToHalf(Flow->Foam[Water]) };
				Map.Flow.Bytes.insert(Map.Flow.Bytes.end(), (const u8*)Values, (const u8*)(Values + 4));
			}
			Result.WetArea += Wet[i];
			Result.Deepest  = std::max(Result.Deepest, Deepest[i]);
		}
		if (Map.TileCount == 0)
		{
			Error = "The water touches no land: there is nothing to bake.";
			return;
		}
		if (Map.TileCount > WaterMapMaxTiles)
		{
			Error = "The water has too long a shore for this Map Texel Size (" + std::to_string(Map.TileCount) + " tiles, at most " + std::to_string(WaterMapMaxTiles) + "): raise it.";
			return;
		}
		Map.FlowSpeed = FlowSpeed;
	}

	// The mesh that is drawn, from the authored one and how high the water stands. On the simulation's cells
	void WaterBakeSystem::Job::MakeShape(const FlowSimulation& Flow, const std::vector<int>& Nearest, const std::vector<float>& Own, const iVector2& First)
	{
		PROFILE_SCOPE("Shape water mesh", Geometry);
		const int    W = Flow.Width, H = Flow.Height;
		const float  Texel     = Map.TexelSize;
		const Matrix ToWorld   = Map.Captured.GetMatrix(), FromWorld = ToWorld.GetInverted();
		const Vector3 Raise    = (FromWorld * Vector4(0, 1, 0, 0)).XYZ();

		const auto GetCell = [&](const Vector3& P) // of the world: texels have their values in the middle
		{
			return Vector2((P.X - Corner.X) / Texel - 0.5f - First.X, (P.Z - Corner.Y) / Texel - 0.5f - First.Y);
		};
		const auto GetRaised = [&](int x, int z)
		{
			const int Water = Nearest[std::clamp(z, 0, H - 1) * W + std::clamp(x, 0, W - 1)];
			return Water >= 0 ? Flow.Raised[Water] : 0.0f;
		};
		const auto FindRaised = [&](const Vector3& P) // as the shaders do
		{
			const Vector2 Cell = GetCell(P);
			const int     x = (int)floorf(Cell.X), z = (int)floorf(Cell.Y);
			const float   u = Cell.X - x, v = Cell.Y - z;
			return (GetRaised(x, z) * (1 - u) + GetRaised(x + 1, z) * u) * (1 - v) + (GetRaised(x, z + 1) * (1 - u) + GetRaised(x + 1, z + 1) * u) * v;
		};

		// How many cells have a shape, from the corner on: for the number in any rectangle
		std::vector<u32> Bumps((size_t)(W + 1) * (H + 1));
		for (int z = 0; z < H; z++)
			for (int x = 0; x < W; x++)
				Bumps[(z + 1) * (size_t)(W + 1) + x + 1] = Bumps[(z + 1) * (size_t)(W + 1) + x] + Bumps[z * (size_t)(W + 1) + x + 1] - Bumps[z * (size_t)(W + 1) + x] + (fabsf(GetRaised(x, z)) > 0.005f ? 1 : 0);
		// By the places alone, so that two triangles split the edge between them alike
		const auto IsSplit = [&](const Vector3& A, const Vector3& B)
		{
			if (Vector2(A.X - B.X, A.Z - B.Z).Length() <= Texel * 1.1f)
				return false;
			const Vector2 a = GetCell(A), b = GetCell(B);
			const int x0 = std::clamp((int)floorf(std::min(a.X, b.X)) - 2, 0, W), x1 = std::clamp((int)ceilf(std::max(a.X, b.X)) + 3, 0, W);
			const int z0 = std::clamp((int)floorf(std::min(a.Y, b.Y)) - 2, 0, H), z1 = std::clamp((int)ceilf(std::max(a.Y, b.Y)) + 3, 0, H);
			const size_t Line = W + 1;
			return Bumps[z1 * Line + x1] + Bumps[z0 * Line + x0] != Bumps[z0 * Line + x1] + Bumps[z1 * Line + x0];
		};

		for (MeshPrimitive& Primitive : Shaped->Primitives)
		{
			CPUMeshResource& Mesh = Primitive.CPU;
			Result.SourceTriangles += (int)(Mesh.Indices.size() / 3);
			if (Mesh.Indices.empty() || Mesh.Normals.size() != Mesh.Vertices.size())
				continue;
			Mesh.Tangents.resize(Mesh.Vertices.size(), Vector4(1, 0, 0, 1));
			Mesh.UV1.resize(Mesh.Vertices.size(), Vector2(0, 0));

			std::vector<Vector3> World;
			for (const Vector3& Vertex : Mesh.Vertices)
				World.push_back((ToWorld * Vector4(Vertex, 1)).XYZ());

			// Halve the edges that are longer than a cell where the water has a shape
			for (int Pass = 0; Pass < 16 && Mesh.Indices.size() < 24'000'000; Pass++)
			{
				std::unordered_map<u64, u32> Middles;
				const auto FindMiddle = [&](u32 A, u32 B) -> u32
				{
					if (!IsSplit(World[A], World[B]))
						return ~0u;
					const auto [Entry, bNew] = Middles.try_emplace((u64)std::min(A, B) << 32 | std::max(A, B), (u32)World.size());
					if (bNew)
					{
						World.push_back((World[A] + World[B]) * 0.5f);
						Mesh.Vertices.push_back((Mesh.Vertices[A] + Mesh.Vertices[B]) * 0.5f);
						Mesh.Normals.push_back((Mesh.Normals[A] + Mesh.Normals[B]).Normalized());
						const Vector4 Tangent = Mesh.Tangents[A] + Mesh.Tangents[B];
						const Vector3 Along   = Tangent.XYZ().Length() > 1e-6f ? Tangent.XYZ().Normalized() : Mesh.Tangents[A].XYZ();
						Mesh.Tangents.push_back(Vector4(Along, Mesh.Tangents[A].W));
						Mesh.UV1.push_back((Mesh.UV1[A] + Mesh.UV1[B]) * 0.5f);
					}
					return Entry->second;
				};

				std::vector<u32> Indices;
				Indices.reserve(Mesh.Indices.size() * 2);
				const auto Add = [&](u32 A, u32 B, u32 C) { Indices.insert(Indices.end(), { A, B, C }); };
				for (size_t t = 0; t < Mesh.Indices.size(); t += 3)
				{
					u32 V[3] = { Mesh.Indices[t], Mesh.Indices[t + 1], Mesh.Indices[t + 2] };
					u32 M[3] = { FindMiddle(V[0], V[1]), FindMiddle(V[1], V[2]), FindMiddle(V[2], V[0]) };
					const int Count = (M[0] != ~0u) + (M[1] != ~0u) + (M[2] != ~0u);
					if (Count == 0)
						Add(V[0], V[1], V[2]);
					else if (Count == 3)
					{
						Add(V[0], M[0], M[2]);
						Add(M[0], V[1], M[1]);
						Add(M[2], M[1], V[2]);
						Add(M[0], M[1], M[2]);
					}
					else
					{
						// turned so that the first edge is the one that is alone
						while ((M[0] != ~0u) != (Count == 1))
						{
							std::rotate(V, V + 1, V + 3);
							std::rotate(M, M + 1, M + 3);
						}
						if (Count == 1)
						{
							Add(V[0], M[0], V[2]);
							Add(M[0], V[1], V[2]);
						}
						else
						{
							Add(M[2], M[1], V[2]);
							Add(V[0], V[1], M[1]);
							Add(V[0], M[1], M[2]);
						}
					}
				}
				const bool bDone = Indices.size() == Mesh.Indices.size();
				Mesh.Indices = std::move(Indices);
				if (bDone)
					break;
			}

			for (size_t i = 0; i < World.size(); i++)
				Mesh.Vertices[i] += Raise * FindRaised(World[i]);

			// The ends in the water stay as they are, where another piece may go on: edges with one triangle
			std::unordered_map<u64, int> Edges;
			for (size_t i = 0; i < Mesh.Indices.size(); i++)
			{
				const u32 A = Mesh.Indices[i], B = Mesh.Indices[i % 3 == 2 ? i - 2 : i + 1];
				Edges[(u64)std::min(A, B) << 32 | std::max(A, B)]++;
			}
			std::vector<u8> Locked(World.size());
			for (const auto& [Edge, Count] : Edges)
			{
				for (u32 Vertex : { (u32)(Edge >> 32), (u32)Edge })
				{
					const Vector2 Cell = GetCell(World[Vertex]);
					const int     x = (int)lroundf(Cell.X), z = (int)lroundf(Cell.Y);
					if (Count == 1 && x >= 0 && z >= 0 && x < W && z < H && Flow.Kind[z * W + x] != FlowSimulation::Land)
						Locked[Vertex] = meshopt_SimplifyVertex_Lock;
				}
			}

			// As few triangles as stay within the detail. A normal that turns by a fifth counts as much
			const size_t VertexCount = Mesh.Vertices.size();
			const float  Scale  = (ToWorld * Vector4(0, 1, 0, 0)).XYZ().Length();
			const float  Error  = std::max(Map.ShapeDetail, 0.001f) / std::max(Scale, 1e-6f);
			const float  Weight = 5 * Error / std::max(meshopt_simplifyScale(&Mesh.Vertices[0].X, VertexCount, sizeof(Vector3)), 1e-6f);
			const float  Weights[3] = { Weight, Weight, Weight };
			std::vector<u32> Indices(Mesh.Indices.size());
			Indices.resize(meshopt_simplifyWithAttributes(Indices.data(), Mesh.Indices.data(), Mesh.Indices.size(), &Mesh.Vertices[0].X, VertexCount, sizeof(Vector3),
				&Mesh.Normals[0].X, sizeof(Vector3), Weights, 3, Locked.data(), 0, Error, meshopt_SimplifyErrorAbsolute, nullptr));

			std::vector<u32> Remap(VertexCount);
			const size_t Kept = meshopt_optimizeVertexFetchRemap(Remap.data(), Indices.data(), Indices.size(), VertexCount);
			const auto Pack = [&](auto& Values)
			{
				auto Old = Values;
				for (size_t i = 0; i < VertexCount; i++)
					if (Remap[i] != ~0u)
						Values[Remap[i]] = Old[i];
				Values.resize(Kept);
			};
			Pack(Mesh.Vertices);
			Pack(Mesh.Normals);
			Pack(Mesh.Tangents);
			Pack(Mesh.UV1);
			for (u32& Index : Indices)
				Index = Remap[Index];
			Mesh.Indices = std::move(Indices);
			Result.Triangles += (int)(Mesh.Indices.size() / 3);
		}
		CookMeshAsset(*Shaped);

		// How long the river is: from any place in it to the furthest one, and from there again
		int From = -1;
		for (int i = 0; i < W * H && From < 0; i++)
			From = Flow.Kind[i] != FlowSimulation::Land && Own[i] != 0 ? i : -1;
		for (int Pass = 0; Pass < 2 && From >= 0; Pass++)
		{
			std::vector<float> Away((size_t)W * H, FLT_MAX);
			std::priority_queue<std::pair<float, int>, std::vector<std::pair<float, int>>, std::greater<>> Next;
			Away[From] = 0;
			Next.push({ 0.0f, From });
			while (!Next.empty())
			{
				const auto [Distance, i] = Next.top();
				Next.pop();
				if (Distance > Away[i])
					continue;
				From          = i;
				Result.Length = Distance * Texel;
				for (int n = 0; n < 9; n++)
				{
					const int x = i % W + n % 3 - 1, z = i / W + n / 3 - 1, Other = z * W + x;
					if (n == 4 || x < 0 || z < 0 || x >= W || z >= H || Flow.Kind[Other] == FlowSimulation::Land || Own[Other] == 0)
						continue;
					const float Way = Distance + (n % 2 ? 1.0f : 1.4142f);
					if (Way < Away[Other])
					{
						Away[Other] = Way;
						Next.push({ Way, Other });
					}
				}
			}
		}
	}

	bool WaterBakeSystem::Finish(EngineWorld& World)
	{
		Job&              Bake   = *Pending;
		HWaterMap&        Map    = Bake.Map;
		HWaterBakeResult& Result = Bake.Result;
		LastError = Bake.Error;
		if (!LastError.empty())
			return false;

		AWater* Water = World.FindThingByGuid<AWater>(Bake.WaterGuid);
		if (Water != nullptr)
			Map.Surroundings = GetWaterSurroundings(World, *Water, Map);

		AssetSystem& Assets = AssetSystem::Get();
		const std::string AbsolutePath = (std::filesystem::path(Assets.DataPath) / Bake.Path).string();
		std::error_code Ignored;
		std::filesystem::create_directories(std::filesystem::path(AbsolutePath).parent_path(), Ignored);
		if (!SaveWaterMapToFile(Map, AbsolutePath.c_str()))
		{
			LastError = "Couldn't save the water map to " + AbsolutePath;
			return false;
		}

		if (Bake.Shaped != nullptr)
		{
			const std::string MeshPath = (std::filesystem::path(Assets.DataPath) / Bake.ShapedPath).string();
			if (!SaveMeshAssetToFile(*Bake.Shaped, MeshPath.c_str()))
			{
				LastError = "Couldn't save the water's mesh to " + MeshPath;
				return false;
			}
			if (Assets.HasPath(Bake.ShapedPath))
				Assets.ReloadAsset(Bake.ShapedPath);
			if (Water != nullptr && Water->ShapedMesh.Path == Bake.ShapedPath)
				Water->ShapedMesh.Resolve();
		}

		// The water picks it up: a reload when it's loaded already, else a first load
		if (Assets.HasPath(Bake.Path))
			Assets.ReloadAsset(Bake.Path);
		if (Water != nullptr && Water->Map.Path == Bake.Path)
		{
			Water->Map.Resolve();
			Water->bRenderStateDirty = true;
		}

		Result.WaterGuid = Bake.WaterGuid;
		Result.Path      = Bake.Path;
		Result.TexelSize = Map.TexelSize;
		Result.Tiles     = Map.TileCount;
		Result.Bytes     = Map.Tiles.Bytes.size() + Map.Index.Bytes.size() + Map.Flow.Bytes.size();
		Result.Seconds   = std::chrono::duration<double>(std::chrono::steady_clock::now() - Bake.Start).count();
		LastResult       = Result;
		Bake.bSaved      = true;
		Log::Message("Baked water into %s: %d tiles of %.2g m texels, %.1f MB, %.1f s", Result.Path.c_str(), Result.Tiles, Result.TexelSize, Result.Bytes / 1048576.0, Result.Seconds);
		if (Result.Triangles > 0)
			Log::Message("Shaped its mesh with %d triangles (the authored one has %d), %.0f per km of river", Result.Triangles, Result.SourceTriangles, Result.Triangles / std::max(Result.Length, 1.0f) * 1000);
		return true;
	}

	bool WaterBakeSystem::WaitForSolving()
	{
		if (Pending == nullptr || !Pending->Solving.IsValid())
			return false;
		TaskSystem::Get().Wait(Pending->Solving);
		return true;
	}

	void WaterBakeSystem::Reset(EngineWorld& World)
	{
		if (Pending == nullptr)
			return;
		if (Pending->Solving.IsValid())
		{
			Pending->Stop = true;
			TaskSystem::Get().Wait(Pending->Solving);
		}
		World.Device->QueueWaitIdle();
		World.Device->DestroyBuffer(Pending->Output);
		World.Device->DestroyBuffer(Pending->Readback);
		World.SceneGPU->Ocean.StaysFlat = false;
		if (AWater* Water = World.FindThingByGuid<AWater>(Pending->WaterGuid); Water != nullptr && !Pending->bSaved)
		{
			if (Water->Map.Path == Pending->Path)
				Water->Map = Pending->PreviousMap;
			if (Water->ShapedMesh.Path == Pending->ShapedPath)
				Water->ShapedMesh = Pending->PreviousShaped;
			Water->bRenderStateDirty = true;
		}
		Pending.reset();
		UpdateShapedWaters(World);
	}

	bool EngineWorld::BakeWaterMap(AWater& Water, const std::string& LevelPath, std::string* OutError)
	{
		if (!WaterBake.Request(*this, Water, LevelPath, OutError))
			return false;

		while (WaterBake.IsPending())
		{
			if (WaterBake.WaitForSolving())
			{
				WaterBake.PostExecute(*this);
				continue;
			}
			Device->BeginFrame();
			RenderGraph Graph(Device, SceneGPU);
			UploadGPUSceneRG(Graph, MainView, nullptr);
			WaterBake.AddPasses(Graph, *this);
			RenderGraphExecuteParameters Parameters{};
			Parameters.DefaultViewportSize = MainView.RenderSize;
			Parameters.WaitSemaphore = VK_NULL_HANDLE;
			Graph.Execute(Parameters);
			WaterBake.PostExecute(*this); // waits for the GPU: frames here have nothing else to keep them apart
			Device->EndFrame();
		}
		if (OutError) *OutError = WaterBake.GetLastError();
		return WaterBake.GetLastError().empty();
	}
}

using namespace Columbus;

CREFLECT_STRUCT_BEGIN(HWaterMap, "")
	CREFLECT_STRUCT_FIELD(int, FormatVersion, "Noedit")
	CREFLECT_STRUCT_FIELD(float, TexelSize, "Noedit")
	CREFLECT_STRUCT_FIELD(int, TilesX, "Noedit")
	CREFLECT_STRUCT_FIELD(int, TilesZ, "Noedit")
	CREFLECT_STRUCT_FIELD(int, TileCount, "Noedit")
	CREFLECT_STRUCT_FIELD(Vector3, Origin, "Noedit")
	CREFLECT_STRUCT_FIELD(Transform, Captured, "Noedit")
	CREFLECT_STRUCT_FIELD(u32, Surroundings, "Noedit")
	CREFLECT_STRUCT_FIELD(float, FlowSpeed, "Noedit")
	CREFLECT_STRUCT_FIELD(float, ShapeDetail, "Noedit")
	CREFLECT_STRUCT_FIELD(u32, Source, "Noedit")
	CREFLECT_STRUCT_FIELD(Blob, Index, "Noedit")
	CREFLECT_STRUCT_FIELD(Blob, Tiles, "Noedit")
	CREFLECT_STRUCT_FIELD(Blob, Flow, "Noedit")
CREFLECT_STRUCT_END()

#include "Foliage.h"

#include "Core/CVar.h"
#include "Core/Serialisation.h"
#include "Graphics/GPUResources.h"
#include "Graphics/GPUScene.h"
#include "Profiling/Profiling.h"
#include "Graphics/RenderGraph.h"
#include "Graphics/RenderPasses/RenderPasses.h"
#include "Graphics/ShaderCache.h"
#include "Graphics/Vulkan/DeviceVulkan.h"
#include "Graphics/World.h"
#include "System/Log.h"

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace Columbus
{
	///////////////////////////////////////////////////////////////////////////////////////////////
	// Height map file

	HFoliageHeightmap* LoadFoliageHeightmapFromFile(const char* Path)
	{
		DataStream Stream = DataStream::CreateFromFile(Path, "rb");
		if (!Stream.IsValid())
		{
			Log::Error("Couldn't load foliage height map %s", Path);
			return nullptr;
		}
		return ReadFoliageHeightmap(Path, Stream);
	}

	HFoliageHeightmap* ReadFoliageHeightmap(const char* Path, DataStream& Stream)
	{
		HFoliageHeightmap* Heightmap = new HFoliageHeightmap();
		if (!Reflection_DeserialiseStructBinary(Stream, *Heightmap))
		{
			delete Heightmap;
			return nullptr;
		}

		const u64 Expected = (u64)std::max(Heightmap->Width, 0) * (u64)std::max(Heightmap->Height, 0) * sizeof(u16);
		if (Heightmap->FormatVersion != FoliageHeightmapFormatVersion || Expected == 0 || Heightmap->Heights.Bytes.size() != Expected)
		{
			Log::Error("Foliage height map %s is invalid (version %d, %dx%d, %llu bytes); capture the volume again",
				Path, Heightmap->FormatVersion, Heightmap->Width, Heightmap->Height, (unsigned long long)Heightmap->Heights.Bytes.size());
			delete Heightmap;
			return nullptr;
		}

		Heightmap->Captured.Update();
		return Heightmap;
	}

	bool SaveFoliageHeightmapToFile(const HFoliageHeightmap& Heightmap, const char* Path)
	{
		DataStream Stream = DataStream::CreateFromFile(Path, "wb");
		if (!Stream.IsValid())
			return false;

		return Reflection_SerialiseStructBinary(Stream, const_cast<HFoliageHeightmap&>(Heightmap));
	}

	std::string MakeFoliageHeightmapPath(const std::string& LevelPath, u64 VolumeGuid)
	{
		AssetSystem& Assets = AssetSystem::Get();
		std::filesystem::path AbsoluteLevelPath = LevelPath;
		if (!AbsoluteLevelPath.is_absolute())
			AbsoluteLevelPath = std::filesystem::path(Assets.DataPath) / AbsoluteLevelPath;

		char Name[64];
		snprintf(Name, sizeof(Name), "_Foliage_%016llX.cfoliage", (unsigned long long)VolumeGuid);
		const std::filesystem::path Path = AbsoluteLevelPath.parent_path() / (AbsoluteLevelPath.stem().string() + Name);
		return Assets.MakePathRelativeToBakedFolder(Path.string());
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Volume

	AFoliageVolume::AFoliageVolume()
	{
		DebugColour = Vector4(0.35f, 0.8f, 0.25f, 0.2f);
	}

	void AFoliageVolume::OnCreate()
	{
		Super::OnCreate();
		FoliageVolumeHandle = World->SceneGPU->AddFoliageVolume();
		OnUpdateRenderState();
	}

	void AFoliageVolume::OnDestroy()
	{
		World->SceneGPU->RemoveFoliageVolume(FoliageVolumeHandle);
		FoliageVolumeHandle = {};
		Super::OnDestroy();
	}

	void AFoliageVolume::OnUiPropertyChange()
	{
		Super::OnUiPropertyChange();
	}

	// Sends the volume's placement, layers and height map to the GPU scene. Reloads of the height map
	// or of a layer's mesh call it again: the scene must never keep a reloaded mesh's resources.
	void AFoliageVolume::OnUpdateRenderState()
	{
		Super::OnUpdateRenderState();
		if (World == nullptr || World->SceneGPU == nullptr)
			return;

		AssetSystem& Assets = AssetSystem::Get();
		Assets.UnsubscribeAllOwnedBy(this);

		bool bReuploadHeights = false;
		const HFoliageHeightmap* Map = Heightmap.Get();
		if (Map != nullptr)
		{
			Heightmap.Subscribe(this, [this](HFoliageHeightmap*)
			{
				bHeightmapReloaded = true;
				OnUpdateRenderState();
			});
			bReuploadHeights = bHeightmapReloaded;
			bHeightmapReloaded = false;
		}

		std::vector<GPUFoliageLayer> GPULayers;
		for (size_t LayerIndex = 0; LayerIndex < Layers.size(); LayerIndex++)
		{
			HFoliageLayer& Layer = Layers[LayerIndex];
			Mesh2* LayerMesh = Layer.Mesh.Get();
			if (LayerMesh == nullptr)
				continue;

			Layer.Mesh.Subscribe(this, [this](Mesh2*) { OnUpdateRenderState(); });
			if (!Layer.Enabled || Layer.Density <= 0.0f)
				continue;

			GPUFoliageLayer GPU;
			GPU.Bounds        = LayerMesh->BoundingBox;
			GPU.Density       = Layer.Density;
			GPU.ScaleMin      = std::max(0.0f, std::min(Layer.ScaleMin, Layer.ScaleMax));
			GPU.ScaleMax      = std::max(0.0f, std::max(Layer.ScaleMin, Layer.ScaleMax));
			GPU.MaxSlope      = std::clamp(Layer.MaxSlope, 0.0f, 90.0f);
			GPU.AlignToGround = std::clamp(Layer.AlignToGround, 0.0f, 1.0f);
			GPU.FadeEnd       = std::max(Layer.FadeEnd, 0.1f);
			GPU.FadeStart     = std::clamp(Layer.FadeStart, 0.0f, GPU.FadeEnd);
			// anchored to the volume, not its placement: moving it doesn't reshuffle its clumps
			GPU.Seed = (u32)((u64)Guid * 0x9E3779B97F4A7C15ull >> 32) ^ ((u32)LayerIndex * 0x85EBCA6Bu);

			for (MeshPrimitive& Primitive : LayerMesh->Primitives)
			{
				if (Primitive.GPU.Draws.empty())
					continue;
				Material* PrimitiveMaterial = Primitive.DefaultMaterial.Get();
				GPU.Primitives.push_back({ &Primitive.GPU, PrimitiveMaterial ? PrimitiveMaterial->GPU : HGPUMaterial{} });
			}
			if (!GPU.Primitives.empty())
				GPULayers.push_back(std::move(GPU));
		}

		const u16* Heights = Map ? reinterpret_cast<const u16*>(Map->Heights.Bytes.data()) : nullptr;
		Transform MapTransform = Map ? Map->Captured : TransGlobal;
		if (Map != nullptr)
		{
			MapTransform.Position += HeightmapOffset;
			MapTransform.Update();
		}
		World->SceneGPU->UpdateFoliageVolume(FoliageVolumeHandle, MapTransform.GetMatrix(),
			std::move(GPULayers), Map, Heights, Map ? Map->Width : 0, Map ? Map->Height : 0, bReuploadHeights);
	}

	void AFoliageVolume::OnOffset(const Vector3& Offset)
	{
		Super::OnOffset(Offset);
		HeightmapOffset += Offset;
	}

	iVector2 AFoliageVolume::GetHeightmapSize()
	{
		const Vector3 Scale = GetWorldTransform().Scale;
		const float   Texel = std::max(TexelSize, 0.01f);
		auto Texels = [Texel](float Size) { return std::clamp((int)std::ceil(fabsf(Size) / Texel), 1, FoliageHeightmapMaxSize); };
		return iVector2(Texels(Scale.X), Texels(Scale.Z));
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Ground capture

	// The shadow depth shader: draws one scene mesh with a world-to-clip matrix into depth only.
	struct FoliageGroundCaptureShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/ShadowDepth.csd";

		struct Permutation
		{
			int AlphaMasked = 0;
			int Clusters    = 0; // the capture draws meshes one by one
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("ALPHA_MASKED", &Permutation::AlphaMasked);
			Builder.Axis("CLUSTERS", &Permutation::Clusters);
		}

		struct PipelinePermutation
		{
			int Unused = 0;
		};

		static GraphicsPipelineDesc BuildPipelineDesc(const PipelinePermutation&)
		{
			GraphicsPipelineDesc Desc;
			Desc.Name = "FoliageGroundCapture";
			Desc.rasterizerState.Cull = CullMode::No; // ground seen from above, whichever way it winds
			Desc.depthStencilState.DepthFunc = ComparisonFunc::GEqual; // reverse Z: the highest ground wins
			return Desc;
		}

		struct Parameters
		{
			ShaderGPUScene Scene;
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
		}
	};

	struct FoliageGroundDrawConstants // ShadowDrawConstants in ShadowDepth.hlsl
	{
		Matrix WorldToClip;
		u32    ObjectId;
	};

	// Volume local [-0.5, 0.5]^3 to clip: X across, Z down the map's rows (the shader flips clip Y),
	// depth = local Y + 0.5, so the top face is 1 (near, reverse Z) and the bottom face 0.
	static Matrix MakeGroundCaptureWorldToClip(const Transform& Volume)
	{
		const Matrix LocalToClip(
			Vector4(2, 0,  0, 0),
			Vector4(0, 0, -2, 0),
			Vector4(0, 1,  0, 0.5f),
			Vector4(0, 0,  0, 1));
		return LocalToClip * Volume.GetWorldToLocalMatrix();
	}

	ConsoleVariable<bool> CVar_FoliageCaptureAllMeshes("r.Foliage.CaptureAllMeshes", "Debug: the foliage ground capture sees every mesh, not only FoliageGround ones", false);

	// Dense GPU scene indices of the primitives of every mesh instance whose mesh is FoliageGround.
	static std::vector<u32> GatherFoliageGround(EngineWorld& World)
	{
		const bool bAllMeshes = CVar_FoliageCaptureAllMeshes.GetValue();
		std::vector<u32> Result;
		for (AThing* Thing : World.AllThings)
		{
			AMeshInstance* Instance = Reflection::Cast<AMeshInstance>(Thing);
			if (Instance == nullptr || Instance->Mesh.Get() == nullptr || !(Instance->Mesh->FoliageGround || bAllMeshes))
				continue;

			const GPUSceneMeshInstance* SceneInstance = World.SceneGPU->MeshInstances.Get(Instance->GetMeshInstanceHandle());
			if (SceneInstance == nullptr)
				continue;

			for (HStableMeshId Primitive : SceneInstance->Primitives)
			{
				const int Dense = World.SceneGPU->Meshes.GetDenseIndex(Primitive);
				if (Dense >= 0)
					Result.push_back((u32)Dense);
			}
		}
		return Result;
	}

	FoliageCaptureSystem::~FoliageCaptureSystem()
	{
		// EngineWorld::ClearWorld has Reset it; a readback still here goes with the device.
	}

	bool FoliageCaptureSystem::Request(EngineWorld& World, AFoliageVolume& Volume, const std::string& LevelPath, std::string* OutError)
	{
		auto Fail = [&](const std::string& Error)
		{
			if (OutError) *OutError = Error;
			return false;
		};

		if (IsPending())
			return Fail("A foliage ground capture is already running.");
		if (LevelPath.empty())
			return Fail("Save the level first: the height map is saved next to it.");
		if (GatherFoliageGround(World).empty())
			return Fail("No ground to capture: tick Foliage Ground on the ground's mesh assets.");

		const iVector2 Size = Volume.GetHeightmapSize();

		Pending = Job{};
		Pending.VolumeGuid = (u64)Volume.Guid;
		Pending.Path       = MakeFoliageHeightmapPath(LevelPath, (u64)Volume.Guid);
		Pending.Captured   = Volume.GetWorldTransform();
		Pending.Width      = Size.X;
		Pending.Height     = Size.Y;

		BufferDesc Desc;
		Desc.Size        = (u64)Size.X * Size.Y * sizeof(float);
		Desc.HostVisible = true;
		Desc.CpuAccess   = BufferCpuAccess::Read;
		Pending.Readback = World.Device->CreateBuffer(Desc, nullptr);
		World.Device->SetDebugName(Pending.Readback, "FoliageGroundReadback");

		// The volume points at its height map from now on (an undoable edit in the editor); the file
		// exists once PostExecute has saved it.
		if (Volume.Heightmap.Path != Pending.Path)
			Volume.Heightmap = AssetRef<HFoliageHeightmap>(Pending.Path);

		LastError.clear();
		return true;
	}

	void FoliageCaptureSystem::AddPasses(RenderGraph& Graph, EngineWorld& World)
	{
		RENDER_GRAPH_SCOPED_COLOUR(Graph, Geometry);
		if (!IsPending() || Pending.Submitted)
			return;

		std::vector<u32> Ground = GatherFoliageGround(World);
		Pending.GroundPrimitives = (int)Ground.size();

		TextureDesc2 DepthDesc;
		DepthDesc.Usage  = TextureUsage::RenderTargetDepth;
		DepthDesc.Format = TextureFormat::Depth32F;
		DepthDesc.Width  = (u32)Pending.Width;
		DepthDesc.Height = (u32)Pending.Height;
		const RenderGraphTextureRef Depth = Graph.CreateTexture(DepthDesc, "FoliageGroundDepth");

		RenderPassParameters Parameters;
		Parameters.DepthStencilAttachment = RenderPassAttachment{ AttachmentLoadOp::Clear, Depth, AttachmentClearValue{ {}, 0.0f, 0 } };
		Parameters.ViewportSize           = iVector2(Pending.Width, Pending.Height);

		FoliageGroundCaptureShader::Parameters ShaderParams;
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<FoliageGroundCaptureShader>(ShaderParams);

		const Matrix WorldToClip = MakeGroundCaptureWorldToClip(Pending.Captured);
		const iVector2 Size(Pending.Width, Pending.Height);

		Graph.AddPass("FoliageGroundCapture", RenderGraphPassType::Raster, Parameters, Dependencies,
			[Ground = std::move(Ground), ShaderParams, WorldToClip, Size](RenderGraphContext& Context)
			{
				GraphicsPipeline* Pipelines[2] = {};
				GraphicsPipeline* Bound = nullptr;

				Context.CommandBuffer->SetViewport(0, 0, (float)Size.X, (float)Size.Y, 0, 1);
				Context.CommandBuffer->SetScissor(0, 0, Size.X, Size.Y);

				for (u32 ObjectId : Ground)
				{
					const GPUSceneMesh& Mesh   = Context.Scene->Meshes[ObjectId];
					const int           Masked = Context.Scene->GetShadingMode(Mesh) == MaterialShadingMode::Masked ? 1 : 0;

					GraphicsPipeline*& Pipeline = Pipelines[Masked];
					if (!Pipeline)
						Pipeline = GetGraphicsPipeline<FoliageGroundCaptureShader>(Context, { Masked }, {});
					if (Pipeline != Bound)
					{
						Context.CommandBuffer->BindGraphicsPipeline(Pipeline);
						Context.BindGraphicsParameters<FoliageGroundCaptureShader>(Pipeline, ShaderParams);
						Bound = Pipeline;
					}

					FoliageGroundDrawConstants Constants{ WorldToClip, ObjectId };
					Context.CommandBuffer->PushConstantsGraphics(Pipeline, ShaderType::Vertex, 0, sizeof(Constants), &Constants);
					Context.Device->Resources->DrawMesh(Context.CommandBuffer, *Mesh.MeshResource);
				}
			});

		ReadbackTexturePass(Graph, Depth, Pending.Readback);
		Pending.Submitted = true;
	}

	bool FoliageCaptureSystem::PostExecute(EngineWorld& World)
	{
		if (!IsPending() || !Pending.Submitted)
			return false;

		World.Device->QueueWaitIdle();

		std::vector<u8> Bytes;
		const bool Read = ReadReadbackBuffer(*World.Device, Pending.Readback, Bytes);
		World.Device->DestroyBuffer(Pending.Readback);
		Pending.Readback = nullptr;

		const Job Done = Pending;
		Pending = Job{};

		const size_t Texels = (size_t)Done.Width * Done.Height;
		if (!Read || Bytes.size() < Texels * sizeof(float))
		{
			LastError = "Couldn't read the foliage ground capture back.";
			Log::Error("%s", LastError.c_str());
			return true;
		}

		HFoliageHeightmap Heightmap;
		Heightmap.Width    = Done.Width;
		Heightmap.Height   = Done.Height;
		Heightmap.Captured = Done.Captured;
		if (const AFoliageVolume* DoneVolume = World.FindThingByGuid<AFoliageVolume>(Done.VolumeGuid))
			Heightmap.Captured.Position -= DoneVolume->HeightmapOffset;
		Heightmap.Heights.Bytes.resize(Texels * sizeof(u16));

		const float* Depths  = reinterpret_cast<const float*>(Bytes.data());
		u16*         Heights = reinterpret_cast<u16*>(Heightmap.Heights.Bytes.data());
		size_t Covered = 0;
		float  MinLocal = 1, MaxLocal = 0;
		for (size_t i = 0; i < Texels; i++)
		{
			const float D = Depths[i]; // local height + 0.5; cleared 0 where nothing was drawn
			if (!(D > 0.0f))
			{
				Heights[i] = 0;
				continue;
			}
			const float Local = std::min(D, 1.0f);
			Heights[i] = (u16)std::clamp((int)std::lround(Local * 65535.0f), 1, 65535);
			MinLocal = std::min(MinLocal, Local);
			MaxLocal = std::max(MaxLocal, Local);
			Covered++;
		}

		const std::string AbsolutePath = (std::filesystem::path(AssetSystem::Get().DataPath) / Done.Path).string();
		std::error_code Ignored;
		std::filesystem::create_directories(std::filesystem::path(AbsolutePath).parent_path(), Ignored);
		if (!SaveFoliageHeightmapToFile(Heightmap, AbsolutePath.c_str()))
		{
			LastError = "Couldn't save the foliage height map to " + AbsolutePath;
			Log::Error("%s", LastError.c_str());
			return true;
		}

		// The volume picks the new map up: a reload when it's loaded already, else a first load.
		AssetSystem& Assets = AssetSystem::Get();
		if (Assets.HasPath(Done.Path))
			Assets.ReloadAsset(Done.Path);
		if (AFoliageVolume* Volume = Reflection::Cast<AFoliageVolume>(World.FindThingByGuid(Done.VolumeGuid)))
		{
			if (Volume->Heightmap.Path == Done.Path)
				Volume->Heightmap.Resolve();
			// a first capture: the volume had no height map to subscribe to yet
			Volume->bHeightmapReloaded = true;
			Volume->OnUpdateRenderState();
		}

		const Matrix LocalToWorld = Done.Captured.GetMatrix();
		auto WorldY = [&](float Local) { return (LocalToWorld * Vector4(0, Local - 0.5f, 0, 1)).Y; };

		LastResult = HFoliageCaptureResult{};
		LastResult.VolumeGuid       = Done.VolumeGuid;
		LastResult.Width            = Done.Width;
		LastResult.Height           = Done.Height;
		LastResult.GroundPrimitives = Done.GroundPrimitives;
		LastResult.Coverage         = (float)Covered / (float)Texels;
		LastResult.MinHeight        = Covered ? WorldY(MinLocal) : 0.0f;
		LastResult.MaxHeight        = Covered ? WorldY(MaxLocal) : 0.0f;
		LastResult.Path             = Done.Path;

		Log::Message("Captured foliage ground %dx%d into %s: %.1f%% ground, %d primitives",
			Done.Width, Done.Height, Done.Path.c_str(), LastResult.Coverage * 100.0f, Done.GroundPrimitives);
		return true;
	}

	void FoliageCaptureSystem::Reset(EngineWorld& World)
	{
		if (Pending.Readback != nullptr)
		{
			World.Device->QueueWaitIdle();
			World.Device->DestroyBuffer(Pending.Readback);
		}
		Pending = Job{};
	}

	bool EngineWorld::CaptureFoliageGround(AFoliageVolume& Volume, const std::string& LevelPath, std::string* OutError)
	{
		if (!FoliageCapture.Request(*this, Volume, LevelPath, OutError))
			return false;

		Device->BeginFrame();
		RenderGraph Graph(Device, SceneGPU);
		UploadGPUSceneRG(Graph, MainView, nullptr);
		FoliageCapture.AddPasses(Graph, *this);

		RenderGraphExecuteParameters Parameters{};
		Parameters.DefaultViewportSize = MainView.RenderSize;
		Parameters.WaitSemaphore = VK_NULL_HANDLE;
		Graph.Execute(Parameters);
		FoliageCapture.PostExecute(*this);
		Device->EndFrame();

		if (!FoliageCapture.GetLastError().empty())
		{
			if (OutError) *OutError = FoliageCapture.GetLastError();
			return false;
		}
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Runtime placement: the GPU places clumps around the camera every frame, as instances the
	// cluster culling (GeometryRG.cpp) then picks LODs for, culls and draws like meshes

	ConsoleVariable<bool>  CVar_Foliage("r.Foliage", "Procedural foliage of foliage volumes", true);
	ConsoleVariable<float> CVar_FoliageDensity("r.Foliage.Density", "Fraction of each layer's clumps kept, 0..1 (scalability)", 1.0f);
	ConsoleVariable<int>   CVar_FoliageMaxInstances("r.Foliage.MaxInstances", "Instance slots reserved for foliage (a clump takes one per primitive of its mesh), 32 bytes each; layers past it are skipped", 2 * 1024 * 1024);
	ConsoleVariable<int>   CVar_FoliageMaxClusters("r.Foliage.MaxClusters", "Cluster slots reserved for foliage (instances x clusters of all LODs of their mesh), 8 bytes each; layers past it are skipped", 8 * 1024 * 1024);

	IMPLEMENT_COUNTING_PROFILING_COUNTER("Foliage Layers", "Foliage", CounterFoliageLayers, true);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Foliage Candidates", "Foliage", CounterFoliageCandidates, true);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Foliage Instance Capacity", "Foliage", CounterFoliageCapacity, true);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterFoliageGenerate);
	IMPLEMENT_GPU_PROFILING_COUNTER("Foliage Generate", "RenderGraphGPU", GpuCounterFoliageGenerate);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterFoliageFinalize);
	IMPLEMENT_GPU_PROFILING_COUNTER("Foliage Finalize", "RenderGraphGPU", GpuCounterFoliageFinalize);

	void PrepareFoliageFrame(RenderGraph& Graph, const RenderView& View)
	{
		PROFILE_SCOPE("Prepare foliage", Geometry);
		GPUScene& Scene = *Graph.Scene;
		GPUFoliageFrame& Frame = Scene.FoliageFrame;
		Frame = GPUFoliageFrame{};

		if (!CVar_Foliage.GetValue() || Scene.FoliageVolumes.Size() == 0)
			return;

		const float Keep = std::clamp(CVar_FoliageDensity.GetValue(), 0.0f, 1.0f);
		if (Keep <= 0.0f)
			return;

		GPUResources& Resources = *Graph.Device->Resources;
		const Vector3 Camera = View.CameraCur.Pos;
		const u64 Budget = std::min<u64>((u64)std::max(CVar_FoliageMaxInstances.GetValue(), 0), 65535ull * 64); // a culling dispatch's reach

		std::vector<GPUFoliageVolumeCompact>    Volumes;
		std::vector<GPUFoliagePrototypeCompact>& Prototypes = Frame.Prototypes;
		u64 Candidates = 0;
		u64 SlotCount  = 0;
		const u64 SlotBudget = (u64)std::clamp(CVar_FoliageMaxClusters.GetValue(), 0, 1 << 24); // slot ids have 25 bits
		bool bOverBudget = false;

		for (u32 VolumeIndex = 0; VolumeIndex < (u32)Scene.FoliageVolumes.Size(); VolumeIndex++)
		{
			const GPUFoliageVolume& Volume = Scene.FoliageVolumes[VolumeIndex];
			if (Volume.Heights == nullptr || Volume.Layers.empty() || Volumes.size() >= GPUScene::MaxFoliageVolumes)
				continue;

			const u32 VolumeSlot = (u32)Volumes.size();
			bool bVolumeUsed = false;

			for (const GPUFoliageLayer& Layer : Volume.Layers)
			{
				if (Prototypes.size() + Layer.Primitives.size() > GPUScene::MaxFoliagePrototypes)
				{
					static bool bWarned = false;
					if (!bWarned)
						Log::Warning("Foliage: too many layers in view (at most %d mesh primitives), the rest isn't drawn", GPUScene::MaxFoliagePrototypes);
					bWarned = true;
					break;
				}

				// Candidate cells: the world grid around the camera, within the layer's fade distance and the volume
				const float  Cell = 1.0f / sqrtf(Layer.Density);
				const float  MinX = std::max(Volume.WorldBounds.Min.X, Camera.X - Layer.FadeEnd);
				const float  MaxX = std::min(Volume.WorldBounds.Max.X, Camera.X + Layer.FadeEnd);
				const float  MinZ = std::max(Volume.WorldBounds.Min.Z, Camera.Z - Layer.FadeEnd);
				const float  MaxZ = std::min(Volume.WorldBounds.Max.Z, Camera.Z + Layer.FadeEnd);
				if (MinX >= MaxX || MinZ >= MaxZ)
					continue;
				// the camera far above (or below) the ground of the volume: nothing within the fade distance
				const float VerticalGap = std::max({ Volume.WorldBounds.Min.Y - Camera.Y, Camera.Y - Volume.WorldBounds.Max.Y, 0.0f });
				if (VerticalGap >= Layer.FadeEnd)
					continue;

				const int CellMinX = (int)floorf(MinX / Cell), CellMaxX = (int)ceilf(MaxX / Cell);
				const int CellMinZ = (int)floorf(MinZ / Cell), CellMaxZ = (int)ceilf(MaxZ / Cell);
				const u64 CountX = (u64)std::max(CellMaxX - CellMinX, 0), CountZ = (u64)std::max(CellMaxZ - CellMinZ, 0);
				const u64 Count  = CountX * CountZ;
				if (Count == 0 || Count > 0xFFFFFFFFull / 2)
					continue;

				// Every candidate could live. Below full density the kept ones are random: the expected count
				// plus a margin of 6 standard deviations and 64 never overflows in practice.
				const double Expected = (double)Count * Keep;
				const u64 Capacity = Keep >= 1.0f ? Count
					: std::min<u64>((u64)std::ceil(Expected + 6.0 * std::sqrt(Expected * (1.0 - Keep)) + 64.0), Count);
				const u64 InstanceCapacity = Capacity * Layer.Primitives.size();
				u64 Slots = 0; // each instance may draw any cluster of any LOD
				for (const GPUFoliageLayer::Primitive& Primitive : Layer.Primitives)
				{
					for (const GPUMeshLOD& LOD : Primitive.Resource->Header.LODs)
						Slots += LOD.ClusterCount * Capacity;
				}
				if (Frame.InstanceCapacity + InstanceCapacity > Budget || SlotCount + Slots > SlotBudget)
				{
					bOverBudget = true;
					continue;
				}

				const Vector3 BoundsCentre = Layer.Bounds.CalcCenter();
				const float   BoundsRadius = (Layer.Bounds.Max - Layer.Bounds.Min).Length() * 0.5f;
				const u32     Groups = (u32)((Count + 63) / 64);

				GPUFoliageGenerateConstants Constants{};
				Constants.CellOrigin[0]    = CellMinX;
				Constants.CellOrigin[1]    = CellMinZ;
				Constants.CellCount[0]     = (u32)CountX;
				Constants.CellCount[1]     = (u32)CountZ;
				Constants.CellSize         = Cell;
				Constants.Seed             = Layer.Seed;
				Constants.Volume           = VolumeSlot;
				Constants.ScaleMin         = Layer.ScaleMin;
				Constants.ScaleMax         = Layer.ScaleMax;
				Constants.CosMaxSlope      = cosf(Math::Radians(Layer.MaxSlope));
				Constants.AlignToGround    = Layer.AlignToGround;
				Constants.FadeStart        = Layer.FadeStart;
				Constants.FadeEnd          = Layer.FadeEnd;
				Constants.ShrinkDistance   = std::max(0.5f, 0.15f * (Layer.FadeEnd - Layer.FadeStart));
				Constants.Keep             = Keep;
				Constants.Bounds           = Vector4(BoundsCentre, BoundsRadius);
				Constants.FirstPrototype   = (u32)Prototypes.size();
				Constants.PrototypeCount   = (u32)Layer.Primitives.size();
				Constants.GroupsX          = std::min<u32>(Groups, 65535u);
				Frame.Dispatches.push_back(Constants);

				for (const GPUFoliageLayer::Primitive& Primitive : Layer.Primitives)
				{
					const int Slot = Resources.Slot(Primitive.Material);
					Prototypes.push_back({ Resources.GetGeometryOffset(Primitive.Resource->Geometry), Slot == GPUResources::InvalidSlot ? -1 : Slot, (u32)Capacity });
					Frame.Materials.push_back(Primitive.Material);

					u32 DrawCount = 0;
					for (const GPUMeshLOD& LOD : Primitive.Resource->Header.LODs)
						DrawCount += LOD.ClusterCount;
					Frame.DrawCounts.push_back(DrawCount);
				}

				Frame.InstanceCapacity += (u32)InstanceCapacity;
				SlotCount += Slots;
				Candidates += Count;
				bVolumeUsed = true;
			}

			if (bVolumeUsed)
			{
				const Matrix& L2W = Volume.LocalToWorld;
				GPUFoliageVolumeCompact Compact{};
				Compact.LocalToWorld = L2W;
				Compact.WorldToLocal = L2W.GetInverted();
				Compact.Heights      = Volume.Heights->GetDeviceAddress();
				Compact.Width        = (u32)Volume.Width;
				Compact.Height       = (u32)Volume.Height;
				auto AxisLength = [&](int Column) { return Vector3(L2W.M[0][Column], L2W.M[1][Column], L2W.M[2][Column]).Length(); };
				Compact.Size = Vector4(AxisLength(0), AxisLength(1), AxisLength(2), 0);
				Volumes.push_back(Compact);
			}
		}

		static bool bWarnedBudget = false;
		if (bOverBudget && !bWarnedBudget)
		{
			Log::Warning("Foliage: layers skipped, over r.Foliage.MaxInstances (%d) or r.Foliage.MaxClusters (%d); raise them or lower density / fade distances",
				CVar_FoliageMaxInstances.GetValue(), CVar_FoliageMaxClusters.GetValue());
			bWarnedBudget = true;
		}

		SetProfilingCount(CounterFoliageLayers, Frame.Dispatches.size());
		SetProfilingCount(CounterFoliageCapacity, Frame.InstanceCapacity);
		SetProfilingCount(CounterFoliageCandidates, Candidates);

		if (Frame.Dispatches.empty())
			return;

		// Instance slots: grown to fit, never shrunk
		const u64 InstanceBytes = (u64)Frame.InstanceCapacity * sizeof(GPUFoliageInstanceCompact);
		if (Scene.FoliageInstancesBuffer == nullptr || Scene.FoliageInstancesBuffer->GetSize() < InstanceBytes)
		{
			if (Scene.FoliageInstancesBuffer)
				Graph.Device->DestroyBufferDeferred(Scene.FoliageInstancesBuffer);
			BufferDesc Desc;
			Desc.Size      = std::max<u64>(InstanceBytes + InstanceBytes / 4, 64 * 1024 * sizeof(GPUFoliageInstanceCompact));
			Desc.BindFlags = BufferType::UAV;
			Scene.FoliageInstancesBuffer = Graph.Device->CreateBuffer(Desc, nullptr);
			Graph.Device->SetDebugName(Scene.FoliageInstancesBuffer, "GPUScene.FoliageInstances");
		}

		for (GPUFoliageGenerateConstants& Constants : Frame.Dispatches)
		{
			Constants.InstanceCapacity = Frame.InstanceCapacity;
			Constants.Instances        = Scene.FoliageInstancesBuffer->GetDeviceAddress();
			Constants.Volumes          = Scene.FoliageVolumesBuffer->GetDeviceAddress();
		}

		Graph.Device->Uploads.UploadBuffer(Scene.FoliageVolumesBuffer, 0, Volumes.data(), Volumes.size() * sizeof(GPUFoliageVolumeCompact));
	}

	struct FoliageGenerateShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/Foliage/FoliageGenerate.csd";

		struct Permutation
		{
			int Finalize = 0;
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("FINALIZE", &Permutation::Finalize);
		}

		struct Parameters
		{
			ShaderGPUScene    Scene;
			ShaderWriteBuffer Counters;
			ShaderWriteBuffer Args;
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.Counters, 2, 0);
			if (Params.Args.Ref != -1)
				Binder.Bind(Params.Args, 2, 1);
		}
	};

	FoliageFrameRG PlaceFoliage(RenderGraph& Graph)
	{
		const GPUFoliageFrame& Frame = Graph.Scene->FoliageFrame;
		FoliageFrameRG Result;
		if (Frame.Dispatches.empty())
			return Result;

		RENDER_GRAPH_SCOPED_MARKER(Graph, "Foliage", Geometry);

		const RenderGraphBufferRef Counters = Graph.CreateBuffer(BufferDesc(16, BufferType::UAV), "FoliageCount");
		Result.Count     = Counters;
		Result.Args      = Graph.CreateBuffer(BufferDesc(16, BufferType::IndirectArgs), "FoliageArgs");
		Result.Instances = Graph.RegisterExternalBuffer(Graph.Scene->FoliageInstancesBuffer, "FoliageInstances");

		{
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.WriteBuffer(Counters, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
			Graph.AddPass("FoliageClearCount", RenderGraphPassType::Compute, {}, Dependencies, [Counters](RenderGraphContext& Context)
			{
				Context.CommandBuffer->MemsetBuffer(Context.GetRenderGraphBuffer(Counters).get(), 0, 16, 0);
			});
		}

		{
			FoliageGenerateShader::Parameters Params;
			Params.Counters = Counters;

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<FoliageGenerateShader>(Params);
			Dependencies.WriteBuffer(Result.Instances, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

			Graph.AddPass("FoliageGenerate", RenderGraphPassType::Compute, {}, Dependencies, [Params, Dispatches = Frame.Dispatches](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterFoliageGenerate, Context);

				ComputePipeline* Pipeline = GetComputePipeline<FoliageGenerateShader>(Context, { 0 });
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<FoliageGenerateShader>(Pipeline, Params);

				// all layers append to the one instance list
				for (const GPUFoliageGenerateConstants& Constants : Dispatches)
				{
					const u64 Groups = ((u64)Constants.CellCount[0] * Constants.CellCount[1] + 63) / 64;
					Context.CommandBuffer->PushConstantsCompute(Pipeline, ShaderType::Compute, 0, sizeof(Constants), &Constants);
					Context.CommandBuffer->Dispatch(Constants.GroupsX, (u32)((Groups + Constants.GroupsX - 1) / Constants.GroupsX), 1);
				}
			});
		}

		{
			FoliageGenerateShader::Parameters Params;
			Params.Counters = Counters;
			Params.Args     = Result.Args;

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<FoliageGenerateShader>(Params);

			Graph.AddPass("FoliageFinalize", RenderGraphPassType::Compute, {}, Dependencies, [Params, InstanceCapacity = Frame.InstanceCapacity](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterFoliageFinalize, Context);
				ComputePipeline* Pipeline = GetComputePipeline<FoliageGenerateShader>(Context, { 1 });
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<FoliageGenerateShader>(Pipeline, Params);
				Context.CommandBuffer->PushConstantsCompute(Pipeline, ShaderType::Compute, 0, sizeof(InstanceCapacity), &InstanceCapacity);
				Context.CommandBuffer->Dispatch(1, 1, 1);
			});
		}

		return Result;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Asset registration, from EngineWorld

	void RegisterFoliageAssetLoaders(AssetSystem& Assets)
	{
		const Reflection::Struct* Type = Reflection::FindStruct<HFoliageHeightmap>();
		Assets.AssetLoaders[Type].Make = [](const char* Path, DataStream& File)
		{
			return MakeAssetObject(ReadFoliageHeightmap(Path, File));
		};
		Assets.AssetUnloaderFunctions[Type] = [](void* Asset)
		{
			delete static_cast<HFoliageHeightmap*>(Asset);
		};
		Assets.AssetExtensions[Type] = "cfoliage";
	}
}

using namespace Columbus;

CREFLECT_STRUCT_BEGIN(HFoliageHeightmap, "")
	CREFLECT_STRUCT_FIELD(int, FormatVersion, "Noedit")
	CREFLECT_STRUCT_FIELD(int, Width, "Noedit")
	CREFLECT_STRUCT_FIELD(int, Height, "Noedit")
	CREFLECT_STRUCT_FIELD(Transform, Captured, "Noedit")
	CREFLECT_STRUCT_FIELD(Blob, Heights, "Noedit")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HFoliageLayer, "")
	CREFLECT_STRUCT_FIELD_ASSETREF(Mesh2, Mesh, "")
	CREFLECT_STRUCT_FIELD(bool, Enabled, "")
	CREFLECT_STRUCT_FIELD(float, Density, "Min(0) SliderMin(0) SliderMax(64) Units(/m2) Tooltip(Clumps per square metre, before r.Foliage.Density)")
	CREFLECT_STRUCT_FIELD(float, ScaleMin, "Min(0) SliderMin(0) SliderMax(4)")
	CREFLECT_STRUCT_FIELD(float, ScaleMax, "Min(0) SliderMin(0) SliderMax(4)")
	CREFLECT_STRUCT_FIELD(float, MaxSlope, "Min(0) SliderMin(0) SliderMax(90) Units(deg) Tooltip(Steeper ground than this grows none)")
	CREFLECT_STRUCT_FIELD(float, AlignToGround, "SliderMin(0) SliderMax(1) Tooltip(0 upright along the volume's up; 1 along the ground normal)")
	CREFLECT_STRUCT_FIELD(float, FadeStart, "Min(0) Units(m) Tooltip(Thins out from this distance...)")
	CREFLECT_STRUCT_FIELD(float, FadeEnd, "Min(0) Units(m) Tooltip(...to none at this one)")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AFoliageVolume);
CREFLECT_STRUCT_BEGIN(AFoliageVolume, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(float, TexelSize, "Min(0.01) SliderMin(0.05) SliderMax(4) Units(m) Tooltip(Horizontal size of one height map texel; the height precision is the box height / 65536)")
	CREFLECT_STRUCT_FIELD_ARRAY(HFoliageLayer, Layers, "")
	CREFLECT_STRUCT_FIELD_ASSETREF(HFoliageHeightmap, Heightmap, "Noedit Tooltip(Written by Capture Ground)")
CREFLECT_STRUCT_END()

#include "LightingBake.h"

#include "Core/CVar.h"
#include "Graphics/GPUScene.h"
#include "Graphics/RenderPasses/RenderPasses.h"
#include "Graphics/RenderGraph.h"
#include "Graphics/ShaderCache.h"
#include "Graphics/World.h"
#include "Graphics/Vulkan/DeviceVulkan.h"
#include "Scene/LevelLightingAsset.h"
#include "System/Log.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <unordered_set>

ConsoleVariable<int> CVar_LightmapBakeSamplesPerFrame("r.Lightmaps.BakeSamplesPerFrame", "Samples per texel a lightmap bake adds to the atlas being baked each frame", 4);
ConsoleVariable<int> CVar_LightmapBakePreviewInterval("r.Lightmaps.BakePreviewInterval", "Frames between preview resolves of the atlas being baked", 4);
ConsoleVariable<int> CVar_LightingBakeVolumeSamplesPerFrame("r.LightingBake.VolumeSamplesPerFrame", "Rays per probe lobe an irradiance volume bake adds each frame", 8);
ConsoleVariable<int> CVar_LightingBakeCaptureSamplesPerFrame("r.LightingBake.CaptureSamplesPerFrame", "Samples per texel a reflection capture bake adds each frame", 4);
ConsoleVariable<float> CVar_LightmapBakeBackfaceThreshold("r.Lightmaps.BackfaceThreshold", "Texels whose first hits are backfaces more often than this are treated as inside geometry and dilated over", 0.25f);

namespace Columbus
{
	namespace
	{
		static constexpr int DilateIterations = 4;
		static constexpr u32 TexelStride = 64;      // LightmapTexel
		static constexpr u32 AccumulationStride = 4 * 16; // LIGHTMAP_ACCUM_STRIDE float4

		struct LightmapBakeTraceParameters
		{
			u32 AtlasSize;
			u32 SampleOffset;
			u32 SampleCount;
			u32 Bounces;
			u32 Random;
			float IndirectClamp;
			u32 Pad0 = 0;
			u32 Pad1 = 0;
		};
		static_assert(sizeof(LightmapBakeTraceParameters) == 32);

		struct LightmapBakeTraceShader
		{
			static constexpr const char* Path = "./PrecompiledShaders/Lightmaps/LightmapBakeTrace.csd";

			struct Permutation {};
			static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

			struct PipelinePermutation
			{
				u32 MaxRecursionDepth = 1;
			};

			static RayTracingPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
			{
				RayTracingPipelineDesc Desc;
				Desc.Name = "LightmapBakeTrace";
				Desc.MaxRecursionDepth = Permutation.MaxRecursionDepth;
				return Desc;
			}

			struct Parameters
			{
				ShaderGPUScene Scene;
				ShaderAccelerationStructure AccelerationStructure;
				ShaderReadBuffer Texels;
				ShaderReadWriteBuffer Accumulation;
				ShaderPushConstants<LightmapBakeTraceParameters> Constants { {}, ShaderType::Raygen };
			};

			static void Bind(ShaderBinder& Binder, const Parameters& Params)
			{
				Binder.Bind(Params.Scene);
				Binder.Bind(Params.AccelerationStructure, 2, 0);
				Binder.Bind(Params.Texels, 2, 1);
				Binder.Bind(Params.Accumulation, 2, 2);
				Binder.Bind(Params.Constants);
			}
		};

		enum class ELightmapBakeMode : int
		{
			ClearTexels = 0,
			RasterConservative = 1,
			RasterInside = 2,
			Resolve = 3,
			Dilate = 4,
			Denoise = 5,
		};

		struct LightmapBakeParameters
		{
			u32 AtlasSize;
			u32 Count;
			u32 Step;
			float BackfaceThreshold;
		};

		struct LightmapBakeShader
		{
			static constexpr const char* Path = "./PrecompiledShaders/Lightmaps/LightmapBake.csd";

			struct Permutation
			{
				int Mode = 0;
			};

			static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
			{
				Builder.Axis("MODE", &Permutation::Mode);
			}

			// Which set 2 fields are bound depends on Mode, mirroring the #if blocks of the shader.
			struct Parameters
			{
				ELightmapBakeMode Mode = ELightmapBakeMode::ClearTexels;
				ShaderGPUScene Scene;
				ShaderWriteBuffer TexelsWrite;
				ShaderReadBuffer TexelsRead;
				ShaderReadBuffer Triangles;
				ShaderReadBuffer Accumulation;
				ShaderReadStorageTexture Input;
				ShaderStorageTexture Output;
				ShaderPushConstants<LightmapBakeParameters> Constants { {}, ShaderType::Compute };
			};

			static void Bind(ShaderBinder& Binder, const Parameters& Params)
			{
				// Bound in every mode: reflection packs descriptor sets from 0, so the shader
				// declares the scene sets everywhere to keep its own at set 2.
				Binder.Bind(Params.Scene);
				switch (Params.Mode)
				{
				case ELightmapBakeMode::ClearTexels:
					Binder.Bind(Params.TexelsWrite, 2, 0);
					break;
				case ELightmapBakeMode::RasterConservative:
				case ELightmapBakeMode::RasterInside:
					Binder.Bind(Params.TexelsWrite, 2, 0);
					Binder.Bind(Params.Triangles, 2, 1);
					break;
				case ELightmapBakeMode::Resolve:
					Binder.Bind(Params.TexelsRead, 2, 0);
					Binder.Bind(Params.Accumulation, 2, 1);
					Binder.Bind(Params.Output, 2, 2);
					break;
				case ELightmapBakeMode::Dilate:
				case ELightmapBakeMode::Denoise:
					Binder.Bind(Params.TexelsRead, 2, 0);
					Binder.Bind(Params.Input, 2, 1);
					Binder.Bind(Params.Output, 2, 2);
					break;
				}
				Binder.Bind(Params.Constants);
			}
		};

		void AddBakeComputePass(RenderGraph& Graph, const char* Name, const LightmapBakeShader::Parameters& Params, iVector3 Groups)
		{
			RenderPassParameters Parameters;
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<LightmapBakeShader>(Params);

			Graph.AddPass(Name, RenderGraphPassType::Compute, Parameters, Dependencies, [Params, Groups](RenderGraphContext& Context)
			{
				ComputePipeline* Pipeline = GetComputePipeline<LightmapBakeShader>(Context, { (int)Params.Mode });
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<LightmapBakeShader>(Pipeline, Params);
				Context.CommandBuffer->Dispatch(Groups.X, Groups.Y, Groups.Z);
			});
		}

		void DestroyBuffer(SPtr<DeviceVulkan>& Device, Buffer*& Target)
		{
			if (Target != nullptr)
				Device->DestroyBufferDeferred(Target);
			Target = nullptr;
		}
	}

	LightingBakeSystem::~LightingBakeSystem()
	{
		ReleaseTexturePin();
		// GPUScene owns the display texture; only bake buffers are ours.
		if (Device)
		{
			DestroyBuffer(Device, Texels);
			DestroyBuffer(Device, Accumulation);
			DestroyBuffer(Device, Triangles);
			DestroyBuffer(Device, Scratch);
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Bake

	bool LightingBakeSystem::Start(EngineWorld& World, const HLightingBakeRequest& InRequest, std::string* OutError)
	{
		auto Fail = [this, OutError](const std::string& Message)
		{
			Log::Error("Lighting bake: %s", Message.c_str());
			LastError = Message;
			if (OutError)
				*OutError = Message;
			return false;
		};

		if (Active)
			Cancel(World);

		LastSaved = false;
		LastError.clear();

		if (World.SceneGPU == nullptr || !World.Device->SupportsRayTracing())
			return Fail("ray tracing is not supported on this device");

		Device = World.Device;
		Request = InRequest;
		Result = HLevelLightingData{};
		IrradianceVolumeGuids.clear();
		ReflectionCaptureGuids.clear();

		const bool BakeLightmaps = (Request.Content & ELightingBakeContent::Lightmaps) != ELightingBakeContent::None;
		const bool BakeVolumes   = (Request.Content & ELightingBakeContent::IrradianceVolumes) != ELightingBakeContent::None;
		const bool BakeCaptures  = (Request.Content & ELightingBakeContent::ReflectionCaptures) != ELightingBakeContent::None;

		for (AThing* Thing : World.AllThings)
		{
			if (BakeVolumes && Reflection::Cast<AIrradianceVolume>(Thing) != nullptr)
				IrradianceVolumeGuids.push_back((u64)Thing->Guid);
			if (BakeCaptures && Reflection::Cast<AReflectionCaptureBox>(Thing) != nullptr)
				ReflectionCaptureGuids.push_back((u64)Thing->Guid);
		}

		if (BakeLightmaps)
		{
			std::string Error;
			if (!StartLightmaps(World, Error))
			{
				// Lightmaps alone were asked for: nothing to do. Otherwise bake the rest.
				if (Request.Content == ELightingBakeContent::Lightmaps)
					return Fail(Error);
				Log::Warning("Lighting bake: lightmaps skipped: %s", Error.c_str());
				Request.Content = (ELightingBakeContent)((u32)Request.Content & ~(u32)ELightingBakeContent::Lightmaps);
			}
		}

		Stage = ELightingBakeStage::Lightmaps;
		StepIndex = 0;
		StepPending = false;
		StepTraced = false;
		SamplesDone = 0;
		if (GetStageItemCount(Stage) == 0)
			AdvanceStage();
		if (Stage == ELightingBakeStage::Done)
			return Fail("nothing to bake");

		StartTime = std::chrono::steady_clock::now();
		Active = true;

		ReleaseTexturePin();
		TexturesReady = Device->Streaming == nullptr;
		if (Device->Streaming != nullptr)
			TexturePin = Device->Streaming->PinAllTextures(0);

		Log::Message("Lighting bake started: %i lightmap atlas(es), %i irradiance volume(s), %i reflection capture(s), %i light(s) in the scene",
			GetStageItemCount(ELightingBakeStage::Lightmaps), (int)IrradianceVolumeGuids.size(), (int)ReflectionCaptureGuids.size(), (int)World.SceneGPU->Lights.Size());
		return true;
	}

	void LightingBakeSystem::Cancel(EngineWorld& World, bool RestorePrevious)
	{
		if (!Active)
			return;

		ReleaseAtlasResources(World);
		if (Device)
			DestroyBuffer(Device, Scratch);
		SamplesDone = 0;
		Active = false;
		StepPending = false;
		ReleaseTexturePin();
		Log::Message("Lighting bake cancelled");

		// The bake wrote into live GPUScene resources (lightmap atlases, probe buffers,
		// reflection cubemaps); put back what the asset has.
		if (RestorePrevious && World.SceneGPU != nullptr)
		{
			const bool OnlyLightmapsTouched = Stage == ELightingBakeStage::Lightmaps;
			if (!Request.LightingData.IsValid())
				World.SceneGPU->ClearLightmapAtlases();
			else if (OnlyLightmapsTouched)
				BakedLighting::ApplyLightmaps(World, Request.LightingData->Lightmaps);
			else
				BakedLighting::Apply(World, *Request.LightingData.Get());
		}
		Stage = ELightingBakeStage::Done;
	}

	void LightingBakeSystem::Reset(EngineWorld& World)
	{
		Cancel(World, false);
		Layout = HLightmapLayout{};
		if (World.SceneGPU != nullptr)
			World.SceneGPU->ClearLightmapAtlases();
	}

	void LightingBakeSystem::ReleaseTexturePin()
	{
		if (Device && Device->Streaming)
			Device->Streaming->UnpinTexture(TexturePin);
		TexturePin = {};
	}

	// Before the first trace: every streamed texture resident at full detail.
	bool LightingBakeSystem::WaitForTextures()
	{
		if (TexturesReady)
			return true;

		TextureProgress = Device->Streaming->GetPinProgress(TexturePin);
		if (!TextureProgress.IsSettled())
			return false;

		if (TextureProgress.Blocked > 0)
			Log::Warning("Lighting bake: %u of %u streamed textures could not reach full detail (failed reads or the hard cap); baking with what is resident",
				TextureProgress.Blocked, TextureProgress.Textures);
		Log::Message("Lighting bake: %u streamed textures at full detail after %.2f s", TextureProgress.Resident, GetElapsedSeconds());
		TexturesReady = true;
		return true;
	}

	void LightingBakeSystem::AddPasses(RenderGraph& Graph, EngineWorld& World)
	{
		RENDER_GRAPH_SCOPED_COLOUR(Graph, GI);
		if (!Active || StepPending || !WaitForTextures())
			return;

		switch (Stage)
		{
		case ELightingBakeStage::Lightmaps:          AddLightmapPasses(Graph, World, std::max(CVar_LightmapBakeSamplesPerFrame.GetValue(), 1)); break;
		case ELightingBakeStage::IrradianceVolumes:  AddIrradianceVolumePasses(Graph, World); break;
		case ELightingBakeStage::ReflectionCaptures: AddReflectionCapturePasses(Graph, World); break;
		case ELightingBakeStage::Done: break;
		}
	}

	bool LightingBakeSystem::PostExecute(EngineWorld& World)
	{
		if (!Active || !StepPending)
			return false;

		StepPending = false;
		Device->QueueWaitIdle();

		switch (Stage)
		{
		case ELightingBakeStage::Lightmaps:
			if (!FinishLightmapAtlas(World))
			{
				LastError = "lightmap atlas " + std::to_string(StepIndex) + " readback or compression failed";
				Log::Error("Lighting bake: %s", LastError.c_str());
				Cancel(World);
				return false;
			}
			break;
		case ELightingBakeStage::IrradianceVolumes:  FinishIrradianceVolume(World); break;
		case ELightingBakeStage::ReflectionCaptures: FinishReflectionCapture(World); break;
		case ELightingBakeStage::Done: break;
		}

		// Every step starts from zero samples, whichever stage it belongs to.
		SamplesDone = 0;
		StepIndex++;
		if (StepIndex < GetStageItemCount(Stage))
			return false;

		AdvanceStage();
		if (Stage != ELightingBakeStage::Done)
			return false;

		Commit(World);
		Active = false;
		ReleaseTexturePin();
		return true;
	}

	int LightingBakeSystem::GetStageItemCount(ELightingBakeStage InStage) const
	{
		switch (InStage)
		{
		case ELightingBakeStage::Lightmaps:
			return (Request.Content & ELightingBakeContent::Lightmaps) != ELightingBakeContent::None ? Layout.GetAtlasCount() : 0;
		case ELightingBakeStage::IrradianceVolumes:  return (int)IrradianceVolumeGuids.size();
		case ELightingBakeStage::ReflectionCaptures: return (int)ReflectionCaptureGuids.size();
		case ELightingBakeStage::Done: break;
		}
		return 0;
	}

	void LightingBakeSystem::AdvanceStage()
	{
		StepIndex = 0;
		while (Stage != ELightingBakeStage::Done)
		{
			Stage = (ELightingBakeStage)((int)Stage + 1);
			if (Stage == ELightingBakeStage::Done || GetStageItemCount(Stage) > 0)
				break;
		}
	}

	float LightingBakeSystem::GetProgress() const
	{
		if (!Active)
			return 0.0f;

		const int Total = GetStageItemCount(ELightingBakeStage::Lightmaps) + GetStageItemCount(ELightingBakeStage::IrradianceVolumes) + GetStageItemCount(ELightingBakeStage::ReflectionCaptures);
		float Done = (float)StepIndex;
		for (int Earlier = 0; Earlier < (int)Stage; Earlier++)
			Done += (float)GetStageItemCount((ELightingBakeStage)Earlier);
		const int StepTotal = Stage == ELightingBakeStage::Lightmaps ? Request.Lightmaps.SamplesPerTexel : StepSamplesTotal;
		Done += std::min((float)SamplesDone / (float)std::max(StepTotal, 1), 1.0f);
		return std::clamp(Done / (float)std::max(Total, 1), 0.0f, 1.0f);
	}

	std::string LightingBakeSystem::GetStatus() const
	{
		char Text[160] = "";
		if (Active && !TexturesReady)
		{
			snprintf(Text, sizeof(Text), "Waiting for textures: %u/%u at full detail", TextureProgress.Resident, TextureProgress.Textures);
			return Text;
		}
		switch (Stage)
		{
		case ELightingBakeStage::Lightmaps:
			snprintf(Text, sizeof(Text), "Lightmaps: atlas %d/%d, %d/%d samples", StepIndex + 1, GetStageItemCount(Stage), SamplesDone, Request.Lightmaps.SamplesPerTexel);
			break;
		case ELightingBakeStage::IrradianceVolumes:
			snprintf(Text, sizeof(Text), "Irradiance volume %d/%d, %d/%d rays", StepIndex + 1, GetStageItemCount(Stage), SamplesDone, StepSamplesTotal);
			break;
		case ELightingBakeStage::ReflectionCaptures:
			snprintf(Text, sizeof(Text), "Reflection capture %d/%d, %d/%d samples", StepIndex + 1, GetStageItemCount(Stage), SamplesDone, StepSamplesTotal);
			break;
		case ELightingBakeStage::Done:
			snprintf(Text, sizeof(Text), "Done");
			break;
		}
		return Text;
	}

	double LightingBakeSystem::GetElapsedSeconds() const
	{
		return std::chrono::duration<double>(std::chrono::steady_clock::now() - StartTime).count();
	}

	// Baked parts replace the asset's, the rest is kept. The result is applied as a whole, as a
	// level load would.
	void LightingBakeSystem::Commit(EngineWorld& World)
	{
		LastSaved = false;

		HLevelLightingData Data = Request.LightingData.IsValid() ? *Request.LightingData.Get() : HLevelLightingData{};
		if ((Request.Content & ELightingBakeContent::Lightmaps) != ELightingBakeContent::None)
			Data.Lightmaps = std::move(Result.Lightmaps);
		if ((Request.Content & ELightingBakeContent::IrradianceVolumes) != ELightingBakeContent::None)
			Data.IrradianceVolumes = std::move(Result.IrradianceVolumes);
		if ((Request.Content & ELightingBakeContent::ReflectionCaptures) != ELightingBakeContent::None)
			Data.ReflectionCaptures = std::move(Result.ReflectionCaptures);
		Result = HLevelLightingData{};

		if (!Request.LightingData.IsValid())
		{
			Log::Warning("Lighting bake: no level lighting asset, the result is applied but not saved");
			BakedLighting::Apply(World, Data);
			return;
		}

		*Request.LightingData.Get() = std::move(Data);
		const HLevelLightingData& Saved = *Request.LightingData.Get();
		if (!Request.LightingData.Path.empty())
		{
			const std::string Path = (std::filesystem::path(World.Assets.DataPath) / Request.LightingData.Path).string();
			LastSaved = SaveLevelLightingDataAssetToFile(Saved, Path.c_str());
			if (LastSaved)
				Log::Message("Lighting bake finished in %.1f s: %i lightmap atlas(es), %i irradiance volume(s), %i reflection capture(s), saved %s",
					GetElapsedSeconds(), (int)Saved.Lightmaps.Atlases.size(), (int)Saved.IrradianceVolumes.size(), (int)Saved.ReflectionCaptures.size(), Path.c_str());
			else
				Log::Error("Lighting bake: failed to save %s", Path.c_str());
		}

		BakedLighting::Apply(World, Saved);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Lightmaps

	bool LightingBakeSystem::StartLightmaps(EngineWorld& World, std::string& OutError)
	{
		HLightmapSettings& Settings = Request.Lightmaps;
		Settings.AtlasSize       = ClampLightmapAtlasSize(Settings.AtlasSize);
		Settings.SamplesPerTexel = std::clamp(Settings.SamplesPerTexel, 1, 65536);
		Settings.Bounces         = std::clamp(Settings.Bounces, 0, 16);

		HLightmapLayout NewLayout = BuildLightmapLayout(World, Settings);
		if (NewLayout.Instances.empty())
		{
			OutError = "no lightmapped instances with lightmap UVs";
			return false;
		}

		// Nested prefab instances can share a guid; baked data is matched by guid, so the
		// later ones would take the earlier ones' lightmaps.
		std::unordered_set<u64> Guids;
		for (const HLightmapInstanceLayout& Entry : NewLayout.Instances)
		{
			if (!Guids.insert(Entry.ThingGuid).second)
				NewLayout.Warnings.push_back("instance guid " + std::to_string(Entry.ThingGuid) + " is shared by several lightmapped instances; only one keeps its lightmap after reloading");
		}

		ApplyLightmapLayout(World, NewLayout); // sets Layout

		HLightmapData& Lightmaps = Result.Lightmaps;
		Lightmaps = HLightmapData{};
		Lightmaps.SamplesPerTexel = Settings.SamplesPerTexel;
		Lightmaps.Bounces = Settings.Bounces;
		Lightmaps.Atlases.resize(Layout.GetAtlasCount());
		for (const HLightmapInstanceLayout& Entry : Layout.Instances)
		{
			HLightmapInstanceData& Instance = Lightmaps.Instances.emplace_back();
			Instance.Owner.Guid = Entry.ThingGuid;
			Instance.Atlas = Entry.Atlas;
			Instance.ScaleOffset = Entry.ScaleOffset;
			Instance.MeshVertexCount = Entry.Instance && Entry.Instance->Mesh.Get() ? BakedLighting::CountMeshVertices(*Entry.Instance->Mesh.Get()) : 0;
		}

		SamplesDone = 0;
		FramesSinceResolve = 0;
		Rasterised = false;

		Log::Message("Lightmap bake: %i instance(s) in %i atlas(es) of %i, %i samples per texel, %i bounces",
			(int)Layout.Instances.size(), Layout.GetAtlasCount(), Layout.AtlasSize, Settings.SamplesPerTexel, Settings.Bounces);
		for (const std::string& Warning : Layout.Warnings)
			Log::Warning("Lightmap bake: %s", Warning.c_str());
		return true;
	}

	void LightingBakeSystem::CreateAtlasResources(EngineWorld& World)
	{
		const u32 AtlasSize = (u32)Layout.AtlasSize;
		const u64 TexelCount = (u64)AtlasSize * AtlasSize;

		Texels       = Device->CreateBuffer(BufferDesc(TexelCount * TexelStride, BufferType::UAV), nullptr);
		Accumulation = Device->CreateBuffer(BufferDesc(TexelCount * AccumulationStride, BufferType::UAV), nullptr);
		Device->SetDebugName(Texels, "LightmapBake.Texels");
		Device->SetDebugName(Accumulation, "LightmapBake.Accumulation");

		// Triangles of every primitive placed in this atlas, by GPUScene object id (the dense
		// mesh index uploaded this frame).
		std::vector<u32> TriangleList;
		const GPUScene& Scene = *World.SceneGPU;
		for (int MeshIndex = 0; MeshIndex < Scene.Meshes.Size(); MeshIndex++)
		{
			const GPUSceneMesh& Mesh = Scene.Meshes.Data()[MeshIndex];
			if (Mesh.LightmapId != StepIndex || Mesh.MeshResource == nullptr)
				continue;

			const u32 LOD   = Mesh.MeshResource->GetFinestTriangleLOD(); // what is drawn up close, whatever rays trace
			const u32 Count = Mesh.MeshResource->GetTriangleCount(LOD);
			for (u32 Triangle = 0; Triangle < Count; Triangle++)
			{
				TriangleList.push_back((u32)MeshIndex | (LOD << 28));
				TriangleList.push_back(Triangle);
			}
		}

		TriangleCount = (u32)(TriangleList.size() / 2);
		if (TriangleList.empty())
			TriangleList.resize(2, 0);
		Triangles = Device->CreateBuffer(BufferDesc(TriangleList.size() * sizeof(u32), BufferType::UAV), TriangleList.data());
		Device->SetDebugName(Triangles, "LightmapBake.Triangles");

		TextureDesc2 DisplayDesc;
		DisplayDesc.Usage  = TextureUsage::StorageSampled;
		DisplayDesc.Width  = AtlasSize * LightmapTileCount;
		DisplayDesc.Height = AtlasSize;
		DisplayDesc.Format = TextureFormat::RGBA16F;
		Display = Device->CreateTexture(DisplayDesc);
		World.SceneGPU->SetLightmapAtlasTexture(StepIndex, Display, (int)AtlasSize);

		SamplesDone = 0;
		FramesSinceResolve = 0;
		Rasterised = false;
	}

	void LightingBakeSystem::ReleaseAtlasResources(EngineWorld& World)
	{
		if (!Device)
			return;

		DestroyBuffer(Device, Texels);
		DestroyBuffer(Device, Accumulation);
		DestroyBuffer(Device, Triangles);
		TriangleCount = 0;

		// The display texture is the atlas texture in GPUScene until FinishLightmapAtlas replaces it.
		if (Display != nullptr && World.SceneGPU != nullptr && StepIndex < (int)World.SceneGPU->LightmapAtlases.size() &&
			World.SceneGPU->LightmapAtlases[StepIndex].Texture == Display)
		{
			World.SceneGPU->SetLightmapAtlasTexture(StepIndex, nullptr, 0);
		}
		Display = nullptr;
	}

	void LightingBakeSystem::AddLightmapPasses(RenderGraph& Graph, EngineWorld& World, int SamplesPerTexel)
	{
		const HLightmapSettings& Settings = Request.Lightmaps;

		if (Texels == nullptr)
			CreateAtlasResources(World);

		const u32 AtlasSize = (u32)Layout.AtlasSize;
		const u32 TexelCount = AtlasSize * AtlasSize;
		const iVector3 TexelGroups((int)((AtlasSize + 7) / 8), (int)((AtlasSize + 7) / 8), 1);

		RenderGraphBufferRef TexelsRef = Graph.RegisterExternalBuffer(Texels, "LightmapBakeTexels");
		RenderGraphBufferRef AccumulationRef = Graph.RegisterExternalBuffer(Accumulation, "LightmapBakeAccumulation");
		RenderGraphTextureRef DisplayRef = Graph.RegisterExternalTexture(SPtr<Texture2>(Display, [](Texture2*) {}), "LightmapBakeAtlas");

		if (!Rasterised)
		{
			LightmapBakeShader::Parameters Clear;
			Clear.Mode = ELightmapBakeMode::ClearTexels;
			Clear.TexelsWrite = TexelsRef;
			Clear.Constants.Value = { AtlasSize, 0, 0, 0.0f };
			AddBakeComputePass(Graph, "LightmapBakeClearTexels", Clear, iVector3((int)((TexelCount + 63) / 64), 1, 1));

			if (TriangleCount > 0)
			{
				RenderGraphBufferRef TrianglesRef = Graph.RegisterExternalBuffer(Triangles, "LightmapBakeTriangles");
				for (ELightmapBakeMode Mode : { ELightmapBakeMode::RasterConservative, ELightmapBakeMode::RasterInside })
				{
					LightmapBakeShader::Parameters Raster;
					Raster.Mode = Mode;
					Raster.TexelsWrite = TexelsRef;
					Raster.Triangles = TrianglesRef;
					Raster.Constants.Value = { AtlasSize, TriangleCount, 0, 0.0f };
					AddBakeComputePass(Graph, Mode == ELightmapBakeMode::RasterInside ? "LightmapBakeRaster" : "LightmapBakeRasterConservative", Raster, iVector3((int)((TriangleCount + 63) / 64), 1, 1));
				}
			}
			Rasterised = true;
		}

		const int Count = std::clamp(SamplesPerTexel, 1, Settings.SamplesPerTexel - SamplesDone);
		{
			LightmapBakeTraceShader::Parameters Trace;
			Trace.Texels = TexelsRef;
			Trace.Accumulation = AccumulationRef;
			LightmapBakeTraceParameters& Constants = Trace.Constants.Value;
			Constants = {};
			Constants.AtlasSize = AtlasSize;
			Constants.SampleOffset = (u32)SamplesDone;
			Constants.SampleCount = (u32)Count;
			Constants.Bounces = (u32)Settings.Bounces;
			Constants.IndirectClamp = std::max(Settings.IndirectClamp, 0.0f);

			RenderPassParameters Parameters;
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<LightmapBakeTraceShader>(Trace);

			Graph.AddPass("LightmapBakeTrace", RenderGraphPassType::Compute, Parameters, Dependencies, [Trace, AtlasSize](RenderGraphContext& Context)
			{
				LightmapBakeTraceShader::Parameters Params = Trace;
				Params.AccelerationStructure = Context.Scene->TLAS;
				Params.Constants.Value.Random = (u32)rand();

				RayTracingPipeline* Pipeline = GetRayTracingPipeline<LightmapBakeTraceShader>(Context, {}, {});
				Context.CommandBuffer->BindRayTracingPipeline(Pipeline);
				Context.BindRayTracingParameters<LightmapBakeTraceShader>(Pipeline, Params);
				Context.CommandBuffer->TraceRays(Pipeline, AtlasSize, AtlasSize, 1);
			});
		}
		SamplesDone += Count;

		const bool Finished = SamplesDone >= Settings.SamplesPerTexel;
		const bool Preview = SamplesDone == Count || ++FramesSinceResolve >= std::max(CVar_LightmapBakePreviewInterval.GetValue(), 1);
		if (!Finished && !Preview)
			return;
		FramesSinceResolve = 0;

		// Resolve, then (final only) denoise, then dilate; the chain ping-pongs between the
		// atlas texture and a scratch texture and must end in the atlas texture.
		const int DenoiseSteps = Finished && Settings.Denoise ? 2 : 0;
		const int ChainLength = DenoiseSteps + DilateIterations;
		RenderGraphTextureRef Scratch = Graph.CreateTexture(Graph.GetTextureDesc(DisplayRef), "LightmapBakeScratch");
		RenderGraphTextureRef Targets[2] = { DisplayRef, Scratch };
		int Current = (ChainLength % 2 == 0) ? 0 : 1;

		LightmapBakeShader::Parameters Resolve;
		Resolve.Mode = ELightmapBakeMode::Resolve;
		Resolve.TexelsRead = TexelsRef;
		Resolve.Accumulation = AccumulationRef;
		Resolve.Output = Targets[Current];
		Resolve.Constants.Value = { AtlasSize, 0, 0, CVar_LightmapBakeBackfaceThreshold.GetValue() };
		AddBakeComputePass(Graph, "LightmapBakeResolve", Resolve, TexelGroups);

		for (int Step = 0; Step < ChainLength; Step++)
		{
			const bool Denoise = Step < DenoiseSteps;
			LightmapBakeShader::Parameters Filter;
			Filter.Mode = Denoise ? ELightmapBakeMode::Denoise : ELightmapBakeMode::Dilate;
			Filter.TexelsRead = TexelsRef;
			Filter.Input = Targets[Current];
			Filter.Output = Targets[1 - Current];
			Filter.Constants.Value = { AtlasSize, 0, Denoise ? (1u << Step) : 1u, 0.0f };
			AddBakeComputePass(Graph, Denoise ? "LightmapBakeDenoise" : "LightmapBakeDilate", Filter, TexelGroups);
			Current = 1 - Current;
		}
		assert(Current == 0);

		if (Finished)
			StepPending = true;
	}

	bool LightingBakeSystem::FinishLightmapAtlas(EngineWorld& World)
	{
		Log::Message("Lightmap bake: atlas %i traced (%.1f s), compressing", StepIndex + 1, GetElapsedSeconds());

		HLightmapAtlasData& Atlas = Result.Lightmaps.Atlases[StepIndex];
		if (!BakedLighting::ReadbackLightmapAtlas(Device, Display, Layout.AtlasSize, Atlas))
			return false;

		// Swap the RGBA16F bake texture for the compressed one the level will load.
		Image View;
		TextureUtils::SetBorrowedImageViewFromStoredPixels(View, Atlas.Coefficients);
		TextureDesc2 Desc;
		Desc.Usage = TextureUsage::Sampled;
		TextureUtils::SetTextureDescImageFields(Desc, View);
		Texture2* Compressed = Device->CreateTexture(View, Desc);
		View.Data = nullptr;
		if (Compressed == nullptr)
			return false;

		Display = nullptr; // destroyed by GPUScene when replaced below
		World.SceneGPU->SetLightmapAtlasTexture(StepIndex, Compressed, Layout.AtlasSize);
		ReleaseAtlasResources(World);

		Log::Message("Lightmap bake: atlas %i/%i done (%.1f s)", StepIndex + 1, Layout.GetAtlasCount(), GetElapsedSeconds());
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Irradiance volumes and reflection captures: a few samples per frame each, like an atlas.
	// A whole volume or capture in one submission is far more than the driver allows before it
	// resets the device: every path vertex sends a shadow ray to every light.

	void LightingBakeSystem::AddIrradianceVolumePasses(RenderGraph& Graph, EngineWorld& World)
	{
		const u64 Guid = IrradianceVolumeGuids[StepIndex];
		AIrradianceVolume* Volume = World.FindThingByGuid<AIrradianceVolume>(Guid);
		if (Volume == nullptr)
		{
			Log::Warning("Lighting bake: irradiance volume %llu no longer exists, skipped", Guid);
			StepTraced = false;
			StepPending = true;
			return;
		}

		if (SamplesDone == 0)
			Volume->OnUpdateRenderState();

		GPUIrradianceVolume* RuntimeVolume = World.SceneGPU->IrradianceVolumes.Get(Volume->IrradianceVolumeHandle);
		if (RuntimeVolume == nullptr)
		{
			Log::Error("Lighting bake: irradiance volume %llu has no runtime entry, skipped", Guid);
			StepTraced = false;
			StepPending = true;
			return;
		}

		if (SamplesDone == 0)
		{
			StepSamplesTotal = std::max(Volume->RaysPerProbe, 1);
			DestroyBuffer(Device, Scratch);
			Scratch = Device->CreateBuffer(BufferDesc(GetIrradianceVolumeBakeScratchSize(*RuntimeVolume), BufferType::UAV), nullptr);
			Device->SetDebugName(Scratch, "LightingBake.IrradianceScratch");
		}

		const int Count = std::clamp(CVar_LightingBakeVolumeSamplesPerFrame.GetValue(), 1, StepSamplesTotal - SamplesDone);
		RenderBakeIrradianceVolume(Graph, World.MainView, *RuntimeVolume, StepSamplesTotal, Volume->Bounces, SamplesDone, Count, Scratch);
		SamplesDone += Count;

		if (SamplesDone >= StepSamplesTotal)
		{
			StepTraced = true;
			StepPending = true;
		}
	}

	void LightingBakeSystem::FinishIrradianceVolume(EngineWorld& World)
	{
		SamplesDone = 0;
		DestroyBuffer(Device, Scratch);

		AIrradianceVolume* Volume = World.FindThingByGuid<AIrradianceVolume>(IrradianceVolumeGuids[StepIndex]);
		GPUIrradianceVolume* RuntimeVolume = Volume != nullptr ? World.SceneGPU->IrradianceVolumes.Get(Volume->IrradianceVolumeHandle) : nullptr;
		if (!StepTraced || RuntimeVolume == nullptr)
			return;

		HIrradianceVolumeData Data;
		Data.Owner.Guid = Volume->Guid;
		Data.FormatVersion = IrradianceVolumeBakeFormatVersion;
		Data.ProbeCountX = Volume->ProbeCountX;
		Data.ProbeCountY = Volume->ProbeCountY;
		Data.ProbeCountZ = Volume->ProbeCountZ;
		Data.ProbeStride = sizeof(GPUIrradianceProbe);
		Data.RaysPerProbe = StepSamplesTotal;
		Data.Bounces = Volume->Bounces;
		Data.Position = Volume->TransGlobal.Position;
		Data.Extent = Volume->TransGlobal.Scale;

		if (!BakedLighting::ReadbackIrradianceProbes(Device, *RuntimeVolume, Data))
		{
			Log::Error("Lighting bake: probe readback failed for irradiance volume %llu", (u64)Volume->Guid);
			return;
		}

		Result.IrradianceVolumes.push_back(std::move(Data));
		Log::Message("Lighting bake: irradiance volume %i/%i done (%.1f s): %ix%ix%i probes, %i rays per probe, %i bounces", StepIndex + 1, (int)IrradianceVolumeGuids.size(),
			GetElapsedSeconds(), Volume->ProbeCountX, Volume->ProbeCountY, Volume->ProbeCountZ, StepSamplesTotal, Volume->Bounces);
	}

	void LightingBakeSystem::AddReflectionCapturePasses(RenderGraph& Graph, EngineWorld& World)
	{
		const u64 Guid = ReflectionCaptureGuids[StepIndex];
		AReflectionCaptureBox* Capture = World.FindThingByGuid<AReflectionCaptureBox>(Guid);
		if (Capture == nullptr)
		{
			Log::Warning("Lighting bake: reflection capture %llu no longer exists, skipped", Guid);
			StepTraced = false;
			StepPending = true;
			return;
		}

		if (SamplesDone == 0)
			Capture->OnUpdateRenderState();

		GPUReflectionCapture* RuntimeCapture = World.SceneGPU->ReflectionCaptures.Get(Capture->ReflectionCaptureHandle);
		if (RuntimeCapture == nullptr)
		{
			Log::Error("Lighting bake: reflection capture %llu has no runtime entry, skipped", Guid);
			StepTraced = false;
			StepPending = true;
			return;
		}

		if (SamplesDone == 0)
			StepSamplesTotal = std::clamp(Capture->SamplesPerTexel, 1, 4096); // as RenderBakeReflectionCapture clamps

		const int Count = std::clamp(CVar_LightingBakeCaptureSamplesPerFrame.GetValue(), 1, StepSamplesTotal - SamplesDone);
		RenderBakeReflectionCapture(Graph, World.MainView, *RuntimeCapture, StepSamplesTotal, Capture->Bounces, SamplesDone, Count);
		SamplesDone += Count;

		if (SamplesDone >= StepSamplesTotal)
		{
			StepTraced = true;
			StepPending = true;
		}
	}

	void LightingBakeSystem::FinishReflectionCapture(EngineWorld& World)
	{
		SamplesDone = 0;

		AReflectionCaptureBox* Capture = World.FindThingByGuid<AReflectionCaptureBox>(ReflectionCaptureGuids[StepIndex]);
		GPUReflectionCapture* RuntimeCapture = Capture != nullptr ? World.SceneGPU->ReflectionCaptures.Get(Capture->ReflectionCaptureHandle) : nullptr;
		if (!StepTraced || RuntimeCapture == nullptr)
			return;

		HReflectionCaptureData Data;
		Data.Owner.Guid = Capture->Guid;
		Data.FormatVersion = ReflectionCaptureBakeFormatVersion;
		Data.Resolution = RuntimeCapture->Resolution;
		Data.SamplesPerTexel = StepSamplesTotal;
		Data.Bounces = Capture->Bounces;
		Data.Position = Capture->TransGlobal.Position;
		Data.Extent = Capture->TransGlobal.Scale;

		if (!BakedLighting::ReadbackReflectionRadiance(Device, *RuntimeCapture, Data))
		{
			Log::Error("Lighting bake: radiance readback failed for reflection capture %llu", (u64)Capture->Guid);
			return;
		}

		Result.ReflectionCaptures.push_back(std::move(Data));
		Log::Message("Lighting bake: reflection capture %i/%i done (%.1f s)", StepIndex + 1, (int)ReflectionCaptureGuids.size(), GetElapsedSeconds());
	}
}

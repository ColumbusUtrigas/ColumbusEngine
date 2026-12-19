#pragma once

#include "BakedLighting.h"
#include "Lightmaps.h"
#include "Core/Asset.h"
#include "Graphics/StreamingSystem.h"
#include "Core/SmartPointer.h"
#include "Core/Types.h"

#include <chrono>
#include <string>
#include <vector>

namespace Columbus
{
	class RenderGraph;
	struct EngineWorld;
	class Buffer;
	class Texture2;
	class DeviceVulkan;

	// What a lighting bake produces. Whatever a bake leaves out keeps its current data in the
	// level lighting asset.
	enum class ELightingBakeContent : u32
	{
		None               = 0,
		Lightmaps          = 1 << 0,
		IrradianceVolumes  = 1 << 1,
		ReflectionCaptures = 1 << 2,

		ProbesAndCaptures  = IrradianceVolumes | ReflectionCaptures,
		All                = Lightmaps | IrradianceVolumes | ReflectionCaptures,
	};
	IMPLEMENT_ENUM_CLASS_BITOPS(ELightingBakeContent);

	struct HLightingBakeRequest
	{
		// Receives the result and is saved when it has a path; without an asset the result is
		// only applied.
		AssetRef<HLevelLightingData> LightingData;
		ELightingBakeContent Content = ELightingBakeContent::All;
		HLightmapSettings Lightmaps;
	};

	enum class ELightingBakeStage
	{
		Lightmaps,
		IrradianceVolumes,
		ReflectionCaptures,
		Done,
	};

	// Baked lighting of a world: the lightmap layout in use, and the bake in progress.
	//
	// A bake runs in stages: lightmap atlases, then irradiance volumes, then reflection
	// captures. It never executes a render graph of its own. Every frame AddPasses() adds the
	// current step's passes to the frame's graph (after UploadGPUSceneRG), and PostExecute(),
	// called after that graph has executed, waits for the GPU, reads back whatever finished
	// and moves on. A lightmap atlas takes many frames, a few samples per texel each, and is
	// periodically resolved into its GPUScene texture so the viewport shows it converging.
	// Irradiance volumes and reflection captures also add a few samples per frame
	// (r.LightingBake.VolumeSamplesPerFrame, r.LightingBake.CaptureSamplesPerFrame), so no
	// submission runs long enough for the driver to reset the device. After the last step the
	// result goes into the level lighting asset, which is saved and applied.
	//
	// EngineWorld::BakeLighting runs the same steps to completion, for tools without a frame
	// loop.
	//
	// A bake must not depend on what texture streaming happens to have resident: it pins every
	// streamed texture at full detail while it runs, and traces nothing until they are resident
	// (or cannot be: a failed read, or the hard cap; then it warns and bakes with what there is).
	class LightingBakeSystem
	{
	public:
		~LightingBakeSystem();

		// Starts a bake; a bake in progress is cancelled first. Returns false (with the reason)
		// when there is nothing to bake or the device cannot ray trace.
		bool Start(EngineWorld& World, const HLightingBakeRequest& Request, std::string* OutError = nullptr);

		// Stops the bake; RestorePrevious re-applies what the level lighting asset had.
		void Cancel(EngineWorld& World, bool RestorePrevious = true);

		// Cancels any bake and forgets the lightmap layout: the world is being cleared.
		void Reset(EngineWorld& World);

		bool IsActive() const { return Active; }

		// Adds the current step's passes; samples per frame for lightmaps come from
		// r.Lightmaps.BakeSamplesPerFrame.
		void AddPasses(RenderGraph& Graph, EngineWorld& World);

		// Finishes a step whose passes have executed (waits for the GPU). Returns true when the
		// whole bake completed in this call.
		bool PostExecute(EngineWorld& World);

		// The lightmap layout applied to GPUScene (see ApplyLightmapLayout).
		const HLightmapLayout& GetLayout() const { return Layout; }
		void SetLayout(const HLightmapLayout& InLayout) { Layout = InLayout; }

		ELightingBakeStage GetStage() const { return Stage; }
		float GetProgress() const; // 0..1 over all steps
		std::string GetStatus() const; // e.g. "Lightmaps: atlas 3/42, 128/256 samples"
		double GetElapsedSeconds() const;
		const HLightmapSettings& GetLightmapSettings() const { return Request.Lightmaps; }

		// Of the last completed bake.
		bool LastBakeSaved() const { return LastSaved; }
		const std::string& GetLastError() const { return LastError; }

	private:
		bool StartLightmaps(EngineWorld& World, std::string& OutError);
		void AddLightmapPasses(RenderGraph& Graph, EngineWorld& World, int SamplesPerTexel);
		bool FinishLightmapAtlas(EngineWorld& World);
		void CreateAtlasResources(EngineWorld& World);
		void ReleaseAtlasResources(EngineWorld& World);

		void AddIrradianceVolumePasses(RenderGraph& Graph, EngineWorld& World);
		void FinishIrradianceVolume(EngineWorld& World);
		void AddReflectionCapturePasses(RenderGraph& Graph, EngineWorld& World);
		void FinishReflectionCapture(EngineWorld& World);

		// Moves to the next stage with work in it, or to Done.
		void AdvanceStage();
		int GetStageItemCount(ELightingBakeStage InStage) const;
		void Commit(EngineWorld& World);

	private:
		HLightmapLayout Layout;

		SPtr<DeviceVulkan> Device;
		bool Active = false;
		HLightingBakeRequest Request;
		ELightingBakeStage Stage = ELightingBakeStage::Done;
		int StepIndex = 0;        // atlas, volume or capture within the stage
		bool StepPending = false; // the step's last passes were added; PostExecute finishes it
		bool StepTraced = false;  // the volume or capture step added its passes (false: skipped)
		int StepSamplesTotal = 0; // of the volume or capture being baked
		HLevelLightingData Result;

		// Things to bake, by guid: they are looked up when their turn comes.
		std::vector<u64> IrradianceVolumeGuids;
		std::vector<u64> ReflectionCaptureGuids;

		// Samples done of the current atlas, volume or capture.
		int SamplesDone = 0;
		Buffer* Scratch = nullptr; // irradiance volume probe placement data

		// Lightmap atlas being baked.
		int FramesSinceResolve = 0;
		bool Rasterised = false;
		Buffer* Texels = nullptr;
		Buffer* Accumulation = nullptr;
		Buffer* Triangles = nullptr;
		u32 TriangleCount = 0;
		Texture2* Display = nullptr; // owned by GPUScene once registered as the atlas texture

		std::chrono::steady_clock::time_point StartTime;
		bool LastSaved = false;
		std::string LastError;

		// Every streamed texture at full detail while the bake runs, see StreamingSystem
		HTexturePin TexturePin;
		bool TexturesReady = false;
		StreamingSystem::HPinProgress TextureProgress;
		void ReleaseTexturePin();
		bool WaitForTextures();
	};
}

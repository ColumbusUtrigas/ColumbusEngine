#pragma once

#include "Common/Image/Image.h"
#include "Graphics/Core/GraphicsCore.h"
#include "Graphics/Core/View.h"
#include "BakedLightingRuntime.h"
#include "Graphics/ShadowMaps.h"
#include "RadianceCache.h"
#include <Graphics/Lightmaps.h>
#include <Graphics/RenderGraph.h>
#include <Graphics/Camera.h>
#include <Graphics/GPUScene.h>
#include <functional>
#include <vector>

namespace Columbus
{

	// **********************************
	// Common
	//

	struct DeferredRenderContext;
	void UploadGPUSceneRG(RenderGraph& Graph, const RenderView& View, DeferredRenderContext* DeferredContext = nullptr, bool PathTraced = false);

	// Procedural foliage, see Graphics/Foliage.h. PrepareFoliageFrame runs in UploadGPUSceneRG: it picks
	// this frame's layers, reserves instance slots and uploads the volumes and prototypes into
	// Graph.Scene->FoliageFrame. PlaceFoliage, from CullClusters, places the instances.
	struct FoliageFrameRG
	{
		RenderGraphBufferRef Args      = -1; // VkDispatchIndirectCommand, a thread per instance; -1 without foliage
		RenderGraphBufferRef Count     = -1; // u32: instances placed, may exceed the capacity
		RenderGraphBufferRef Instances = -1;
	};
	void PrepareFoliageFrame(RenderGraph& Graph, const RenderView& View);
	FoliageFrameRG PlaceFoliage(RenderGraph& Graph);

	// GPU-driven mesh rendering, see GeometryRG.cpp. PrepareClusterFrame runs in UploadGPUSceneRG:
	// it lays out this frame's culled views in Graph.Scene->ClusterFrame: view 0 is the main view,
	// with occlusion its phase two view, then the shadow views being redrawn (ShadowDrawView::CullView).
	// After the main view's phase 1 depth, CullClustersPhaseTwo builds the HZB and culls what
	// phase 1 deferred into the phase two view.
	// CullClusters culls them all; a raster pass declares AddClusterDrawDependencies and draws a
	// view's bins with DrawClusterBins, binding each bin's pipeline in BindBin.
	struct ClusterCullingRG
	{
		RenderGraphBufferRef Counters = -1; // per view: batch count, bin counts, statistics; -1 without views
		RenderGraphBufferRef Args     = -1;
		RenderGraphBufferRef DrawArgs = -1;
		RenderGraphBufferRef Records  = -1;
		RenderGraphBufferRef Views     = -1;
		RenderGraphBufferRef Batches   = -1;
		RenderGraphBufferRef Instances = -1;
		RenderGraphBufferRef Foliage   = -1; // its placed instances; -1 without
	};
	void PrepareClusterFrame(RenderGraph& Graph, const RenderView& View, DeferredRenderContext* DeferredContext);
	ClusterCullingRG CullClusters(RenderGraph& Graph);
	void CullClustersPhaseTwo(RenderGraph& Graph, const ClusterCullingRG& Culling, RenderGraphTextureRef Depth);
	void ReadbackClusterCounters(RenderGraph& Graph, const ClusterCullingRG& Culling); // the Geometry statistics
	void AddClusterDrawDependencies(RenderPassDependencies& Dependencies, const ClusterCullingRG& Culling);
	void DrawClusterBins(RenderGraphContext& Context, const ClusterCullingRG& Culling, u32 ViewIndex, const std::function<void(EClusterBin)>& BindBin);
	void PrepareDeferredView(RenderView& View);

	RenderGraphTextureRef TonemapPass(RenderGraph& Graph, const RenderView& View, RenderGraphTextureRef SceneTexture);

	// TODO: move to a more appropriate place
	void ShowDebugStats(bool* Open = nullptr);
	void ShowLoadedAssets(bool* Open = nullptr);
	void ShowRenderGraphVisualiser(RenderGraph& Graph, bool* Open = nullptr);

	void ScreenshotPass(RenderGraph& Graph, RenderView& View, RenderGraphTextureRef Texture);

	// Copies a 2D texture's first mip into Destination as part of the graph, without waiting for
	// it. Destination is host visible with BufferCpuAccess::Read and holds the texture's bytes.
	// Read it with ReadReadbackBuffer once the frame's GPU work is done, MaxFramesInFlight frames later.
	void ReadbackTexturePass(RenderGraph& Graph, RenderGraphTextureRef Texture, Buffer* Destination);
	bool ReadReadbackBuffer(DeviceVulkan& Device, Buffer* Source, std::vector<u8>& Out);

	void ShaderMemsetTexture(RenderGraph& Graph, RenderGraphTextureRef Texture, Vector4 Value);

	// **********************************
	// Upscaling
	//
	// a texture will be created based on DstDesc, but size UpscaleTo will be used
	// that is to support dynamic resolution scaling and re-using one Texture
	RenderGraphTextureRef ApplyFSR1(RenderGraph& Graph, RenderGraphTextureRef Texture, const TextureDesc2& DstDesc, iVector2 UpscaleTo, bool IsHdr, bool UseSharpening, float Sharpening);

	// **********************************
	// Real-time
	//

	struct RTGIFrameHistory
	{
		HRenderGraphHistory ProbeRadianceSH;
		HRenderGraphHistory SampleCount;

		HRenderGraphHistory Depth;
		HRenderGraphHistory Normals;
		HRenderGraphHistory SurfaceData;

		HRenderGraphHistory UpsampledRadiance;
		HRenderGraphHistory UpsampledNormals;
	};

	struct RTGIDenoiserHistory
	{
		// Producers write the current set directly while reconstruction reads the previous set.
		RTGIFrameHistory Frames[2];

		Matrix InverseViewProjection = Matrix(1.0f);
		Matrix ViewProjection        = Matrix(1.0f);
		u32    FrameIndex            = 0;
		int    DownsampleFactor      = 0;
		bool   Valid                 = false;
		bool   UseRadianceCache      = false;
		float  DiffuseBoost          = 1;

		RenderGraphTextureRef PrepareGeometryTarget(RenderGraph& Graph, iVector2 Size, bool UseDenoiser);
	};

	struct GPULightRenderInfo
	{
		RenderGraphTextureRef RTShadow;
		// RT histories are owned by DeferredRenderContext::Shadows and keyed by stable light identity.
	};

	struct HistorySceneTextures
	{
		HRenderGraphHistory Depth;
		HRenderGraphHistory Roughness;
		HRenderGraphHistory Normals;

		// Of the front surface (HFrontSurface), only after a frame with water: else it was the scene's
		HRenderGraphHistory FrontDepth;
		HRenderGraphHistory FrontRoughness;
		HRenderGraphHistory FrontNormals;
		iVector2 FrontSize = iVector2(0, 0);

		// Of the fog, see VolumetricFog.cpp, and the grid they were made for
		HRenderGraphHistory FogLight;
		HRenderGraphHistory FogSky;
		HRenderGraphHistory FogAirSun;
		float FogSliceStart = 0; // 0: the last frame had no fog
		float FogSliceScale = 0;

		HRenderGraphHistory TAAHistory;
		HRenderGraphHistory RTReflectionsRadiance;
		HRenderGraphHistory SceneColour; // lit, with water, without fog: what screen traced reflections see. Null when nothing wants it
		bool      RTReflectionsReference = false; // RTReflectionsRadiance is the average of r.RTReflection.Reference

		RTGIDenoiserHistory RTGI_History;

		// Occlusion culling, see PrepareClusterFrame: a frame builds one HZB, the next one reads it
		Buffer*  HZB[2] = {};
		u32      HZBLast = 0; // the one last frame built
		iVector2 HZBRenderSize = iVector2(0, 0);
		Matrix   HZBViewProjection;
		bool     HZBValid = false;

		void Destroy(SPtr<DeviceVulkan> Device); // the buffers: the textures look after themselves
	};

	// just some type erasure to reduce nested includes, this struct shouldn't be accessed from outside
	struct FidelityFXContext
	{
		void* InterfaceFFX = nullptr; // FfxInterface*
		void* BlurContext  = nullptr; // FfxBlurContext*
		void* DofState     = nullptr; // InternalFfxDofState*
	};

	struct DeferredRenderContext;

	void InitDeferredRenderContext(SPtr<DeviceVulkan> Device, DeferredRenderContext* pContext);
	void ShutdownDeferredRenderContext(SPtr<DeviceVulkan> Device, DeferredRenderContext* pContext);

	struct DeferredRenderContext
	{
		SPtr<DeviceVulkan> Device;

		std::vector<GPULightRenderInfo> LightRenderInfos; // Compact RT mask list, not indexed by scene light.
		ShadowRenderState               Shadows;
		RadianceCache::State            RadianceCache;

		// Rebuilt for the current view/frame; the render graph owns the pooled buffer.
		RenderGraphBufferRef LightTiles = -1;
		RenderGraphBufferRef DecalTiles = -1; // see Decals.hlsli; built with the light tiles

		// Persistent bit per dense light index: "touches at least one screen tile", written by tile
		// culling. Two halves alternate per frame so consumers can also see last frame's bits.
		Buffer* LightTouched = nullptr;
		RenderGraphBufferRef LightTouchedRef = -1; // registered this frame; bound even when unused
		u32  LightTouchedHalf = 0;                 // half written this frame
		bool LightTouchedValid = false;            // this frame's half was written (tiled lights on)
		bool LightTouchedPrevValid = false;        // the other half holds last frame's bits

		u32 RTShadowCheckerboardFrame = 0; // advances once per frame while RT shadow checkerboarding is on

		// Bit index into LightTouched for a dense light index, or ~0u when there is nothing to test.
		u32 GetLightTouchedBit(u32 LightIndex, bool PreviousFrame) const;
		// Word offset into LightTouched of a light's 4-word tile box, or ~0u when there is none.
		u32 GetLightRectRecord(u32 LightIndex, bool PreviousFrame) const;

		// prepared once per view per frame, read by render passes
		BakedLightingPrepared BakedLighting;

		EDeferredRenderVisualisationMode VisualisationMode = EDeferredRenderVisualisationMode::Final;
		HistorySceneTextures History;

		FidelityFXContext* FFX = nullptr;

		DeferredRenderContext(SPtr<DeviceVulkan> Device) : Device(Device)
		{
			InitDeferredRenderContext(Device, this);
		}

		~DeferredRenderContext()
		{
			ShutdownDeferredRenderContext(Device, this);
		}
	};

	// What the camera sees first: the opaque scene with the nearest water over it, see Water.cpp.
	// Reflections, fog, depth of field, TAA and what is drawn over the scene go by it. What
	// lights the scene (shadows, GI, shading) goes by the GBuffer, where the bed under the water is.
	struct HFrontSurface
	{
		RenderGraphTextureRef Depth;
		RenderGraphTextureRef Normal;
		RenderGraphTextureRef Roughness;
		RenderGraphTextureRef Velocity;
		RenderGraphTextureRef Water = -1; // R32UInt, PackFrontWater in Common.hlsli, 0 where there is no water; -1 with none in view, the others are the scene's then
		std::vector<u32> Meshes; // the water in view but for the oceans, dense indices
		iVector4 LampPixels = iVector4(0, 0, 0, 0); // least and greatest pixel of where point and spot lights may reach the water

		bool HasWater() const { return Water != -1; }
		bool HasLamps() const { return LampPixels.Z > LampPixels.X && LampPixels.W > LampPixels.Y; }
	};

	struct SceneTextures
	{
		// Visibility buffer and depth: the geometry pass's only outputs, see VisibilityBuffer.hlsli
		RenderGraphTextureRef VisBuffer; // R32UInt 1 + (visible cluster slot, triangle), 0 where empty
		RenderGraphTextureRef GBufferDS; // Depth Stencil

		// Thin GBuffer, resolved from the visibility buffer for the passes before shading, see ThinGBuffer.hlsl
		RenderGraphTextureRef GBufferNormal;    // RG16F shading normal
		RenderGraphTextureRef GBufferRoughness; // R8 roughness of the reflection lobe, see GetReflectionLobe
		RenderGraphTextureRef GBufferGeometricNormal = -1; // RG16F, with RTGI
		RenderGraphTextureRef Velocity;

		HFrontSurface Front;

		// Material views of the debug visualisation modes, written by the shading pass (1x1 otherwise)
		RenderGraphTextureRef MaterialDebug;

		RenderGraphTextureRef RTReflections;    // of the front surface
		RenderGraphTextureRef RTReflectionRays = -1; // direction, and how far this frame's ray went, -1 to the sky; -1 with captures only
		RenderGraphTextureRef RTGI;
		RenderGraphTextureRef RTGIReflection = -1; // what rough surfaces and those under a coat reflect; -1 without RTGI
		RenderGraphTextureRef WaterGI = -1; // what of it falls on level water, a texel per probe, see Spatial.hlsl; -1 without water or without the denoiser
		RenderGraphTextureRef ContactShadowsSun = -1; // R8, see ContactShadows.cpp; -1 without a contact shadowed sun
		RenderGraphTextureRef VolumetricFog = -1; // the fog over black, only for its debug view
		RenderGraphTextureRef Fogged = -1; // the fog up to each cell of its grid, see Fog.hlsli; -1 without fog
		RenderGraphTextureRef Air    = -1; // the air in front of far things, with it

		RenderGraphTextureRef FinalBeforeTonemap;
		RenderGraphTextureRef FinalAfterTonemap;

		HistorySceneTextures& History;

		RadianceCache::RadianceCacheData RadianceCache;
	};

	// FidelityFX wrapper
	namespace FFX
	{
		// values match FfxBlurKernelPermutation
		enum class EFFXBlurSigma
		{
			k1_6 = 1, // FFX_BLUR_KERNEL_PERMUTATION_0
			k2_8 = 2, // FFX_BLUR_KERNEL_PERMUTATION_1
			k4_0 = 4, // FFX_BLUR_KERNEL_PERMUTATION_2
		};

		// values match FfxBlurKernelSize
		enum class EFFXBlurKernelSize
		{
			k3x3   = (1 << 0),
			k5x5   = (1 << 1),
			k7x7   = (1 << 2),
			k9x9   = (1 << 3),
			k11x11 = (1 << 4),
			k13x13 = (1 << 5),
			k15x15 = (1 << 6),
			k17x17 = (1 << 7),
			k19x19 = (1 << 8),
			k21x21 = (1 << 9),
		};

		void DispatchGaussianBlur(CommandBufferVulkan* CmdBuf, Texture2* Source, Texture2* Target, FidelityFXContext* Context, EFFXBlurSigma Sigma, EFFXBlurKernelSize KernelSize);

		RenderGraphTextureRef DispatchGaussianBlurRG(RenderGraph& Graph, RenderGraphTextureRef Source, FidelityFXContext* Context, EFFXBlurSigma Sigma, EFFXBlurKernelSize KernelSize);

		RenderGraphTextureRef DispatchDepthOfFieldRG(RenderGraph& Graph, RenderView& View, SceneTextures& Textures, FidelityFXContext* Context);

		// TODO: shadow denoiser
		// TODO: SSR
	}

	// Anti-Aliasing
	namespace Antialiasing
	{
		void ApplyJitter(RenderView& View);

		RenderGraphTextureRef RenderTAA(RenderGraph& Graph, RenderView& View, SceneTextures& Textures);
	}

	SceneTextures CreateSceneTextures(RenderGraph& Graph, const RenderView& View, HistorySceneTextures& History);
	void ExtractHistorySceneTextures(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, HistorySceneTextures& HistoryTextures);
	void PrepareTiledLights(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, DeferredRenderContext& DeferredContext);
	void AddWaterToTiledLights(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, DeferredRenderContext& DeferredContext);

	// Contact shadows, see ContactShadows.cpp. Resolve clears ELightFlags::ContactShadow from the frame's
	// lights that don't get them; the sun pass returns -1 when no directional light keeps it.
	void ResolveContactShadowLights(std::vector<GPULightCompact>& Lights);
	RenderGraphTextureRef RenderContactShadowsSun(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, const DeferredRenderContext& DeferredContext);
	void RenderGBufferPass(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, const ClusterCullingRG& Culling);
	void RenderThinGBuffer(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, const DeferredRenderContext& DeferredContext);
	RenderGraphTextureRef RenderShadingPass(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, DeferredRenderContext& DeferredContext);
	void DebugOverlayPass(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, RenderGraphTextureRef OverlayTexture); // only for DebugRender objects
	RenderGraphTextureRef DebugVisualisationPass(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, DeferredRenderContext& HistoryTextures);
	void RenderUIPass(RenderGraph& Graph, RenderView& View, RenderGraphTextureRef TextureToDrawTo);
	RenderGraphTextureRef RenderDeferred(RenderGraph& Graph, RenderView& View, DeferredRenderContext& HistoryTextures);

	void RenderPrepareSkyLut(RenderGraph& Graph, RenderView& View, SceneTextures& Textures, DeferredRenderContext& Context);
	void RenderDeferredSky(RenderGraph& Graph, RenderView& View, SceneTextures& Textures, DeferredRenderContext& Context, RenderGraphTextureRef OverTexture);

	// Clouds, see Sky.cpp. CreateSkyMaps makes or drops their textures, PrepareClouds says what of them this frame draws and
	// where they are seen, DrawClouds draws it. All in UploadGPUSceneRG
	void CreateSkyMaps(RenderGraph& Graph, const RenderView& View);
	void PrepareClouds(RenderGraph& Graph, const RenderView& View, GPUCloudsCompact& Clouds);
	void DrawClouds(RenderGraph& Graph);

	// Fog, see VolumetricFog.cpp. PrepareFog picks the view's grid, volumes and lights; RenderVolumetricFog makes it and
	// puts it over the lit scene; RenderFogGlow blurs what is behind it, from the refraction pyramid
	void PrepareFog(RenderGraph& Graph, const RenderView& View, GPUFogCompact& Fog);
	void RenderVolumetricFog(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures);
	void RenderFogGlow(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, RenderGraphTextureRef Pyramid);
	constexpr u32 FogGlowMips = 6; // of the pyramid
	bool HasFogGlow(const SceneTextures& Textures, const RenderView& View);

	// Water, see Water.cpp. PrepareOcean picks this frame's oceans, MoveOcean makes their waves and vertices.
	// PrepareFrontSurface and RenderFrontSurface make Textures.Front, before anything reads it; RenderWater
	// puts the water over the lit scene and sky.
	RenderGraphTextureRef SimulateWaterWaves(RenderGraph& Graph);
	void PrepareOcean(RenderGraph& Graph, const RenderView& View, bool PathTraced);
	void MoveOcean(RenderGraph& Graph);
	void PrepareFrontSurface(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures);
	void RenderFrontSurface(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures);
	void RenderWater(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, DeferredRenderContext& DeferredContext);

	void RenderDeferredTransparency(RenderGraph& Graph, RenderView& View, SceneTextures& Textures, DeferredRenderContext& Context);

	// Real-time raytracing
	//
	void RayTracedShadowsPass(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, DeferredRenderContext& DeferredContext);
	enum class EReflectionSource
	{
		Captures,
		Screen, // and where that misses the captures, or the sky
		ScreenAndRays, // where that misses rays
		Rays,
	};
	EReflectionSource GetReflectionSource(const DeviceVulkan* Device); // by r.Reflections.Mode and what the device can
	void RenderReflections(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, DeferredRenderContext& DeferredContext, EReflectionSource Source); // Textures.RTReflections, from rays or the screen
	void KeepSceneForReflections(RenderGraph& Graph, SceneTextures& Textures, EReflectionSource Source); // before fog
	void RayTracedGlobalIlluminationPass(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, DeferredRenderContext& DeferredContext);

	// Light baking
	// Bakes run a few samples per frame, so that no submission does more work than the driver
	// allows before it resets the device. Each call adds samples [SampleOffset, SampleOffset +
	// SampleCount) of Spp; the call with SampleOffset 0 also sets the bake up, and the one that
	// reaches Spp finishes it.

	// Scratch: a UAV buffer of GetIrradianceVolumeBakeScratchSize bytes, kept by the caller for
	// all the calls of one volume.
	u64 GetIrradianceVolumeBakeScratchSize(const GPUIrradianceVolume& Volume);
	void RenderBakeIrradianceVolume(RenderGraph& Graph, const RenderView& View, GPUIrradianceVolume& Volume, int Spp, int Bounces, int SampleOffset, int SampleCount, Buffer* Scratch);
	void RenderBakeReflectionCapture(RenderGraph& Graph, const RenderView& View, GPUReflectionCapture& Capture, int Spp, int Bounces, int SampleOffset, int SampleCount);

	// Baked GI runtime
	//
	void RenderApplyIrradianceProbes(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, DeferredRenderContext& DeferredContext);

	// **********************************
	// Path-Tracing
	//
	struct PathTracingRenderContext
	{
		SPtr<DeviceVulkan> Device;
		HRenderGraphHistory History;
		u32 Frame = 0;
		Camera PreviousCamera;
		bool HasPreviousCamera = false;

		explicit PathTracingRenderContext(SPtr<DeviceVulkan> InDevice) : Device(InDevice) {}
		PathTracingRenderContext(const PathTracingRenderContext&) = delete;
		PathTracingRenderContext& operator=(const PathTracingRenderContext&) = delete;
	};

	RenderGraphTextureRef RenderPathTraced(RenderGraph& Graph, const RenderView& View, PathTracingRenderContext& Context);

}

#pragma once

#include "Core/StableSparseArray.h"
#include "Graphics/Core/GraphicsCore.h"
#include "Graphics/Core/View.h"
#include "Graphics/Particles/ParticleEmitterCPU.h"
#include "Mesh.h"
#include "Camera.h"
#include "Graphics/Core/ShaderBinding.h"
#include "Graphics/Core/Texture.h"
#include "Graphics/Light.h"
#include "Graphics/Material.h"
#include "Graphics/Vulkan/DeviceVulkan.h"
#include "Profiling/Profiling.h"
#include <Core/Core.h>
#include <span>
#include <string>
#include <vector>
#include <unordered_map>
#include <array>

namespace Columbus
{

	// design idea:
	// the GPU scene is immutable during the rendering and is created as a "proxy" from
	// the CPU representation.
	// after update/upload of a GPU scene, it can be used during rendering in render graph
	// Similar concept as Unreal's RenderProxy, but simple

	///////////////////////////////////////////////////////////////////////////////////////////////
	// everything for an instance of a mesh

	struct GPUSceneMesh;
	struct GPUSceneMeshInstance;

	using HStableMeshId           = TStableSparseArray<GPUSceneMesh>::Handle;
	using HStableMeshInstanceId   = TStableSparseArray<GPUSceneMeshInstance>::Handle;

	// Render-side state shared by all primitive proxies belonging to one mesh instance.
	struct GPUSceneMeshInstance
	{
		std::vector<HStableMeshId> Primitives;
		std::vector<Matrix> SkinMatrices;
		std::vector<float> MorphWeights;
		u32 Water = 0; // in GPUScene::Waters, its own

		u64 SkinMatricesAddress = 0;
		u32 SkinMatrixCount = 0;

		u64 MorphWeightsAddress = 0;
		u32 MorphWeightCount = 0;
	};

	// Per-primitive dynamic deformation resources owned by a GPU scene primitive proxy.
	// A deformed (skinned, morphed) instance's own geometry: one range of the geometry pool
	// with its copy of the mesh header, which points the deformed streams at the outputs here
	struct GPUMeshDeform
	{
		GPUPoolRange Range;    // of the geometry pool: all of the below, device addresses
		u64 Header        = 0; // the instance's own GPUMeshGeometry: the streams and clusters below, the rest the mesh's
		u64 Positions     = 0; // float3 + packed tangent
		u64 PrevPositions = 0; // float3 + unused, last frame's
		u64 Normals       = 0; // packed
		HGPUBLAS BLAS;         // refitted every frame

		u32 VertexCount  = 0; // LOD 0's: the other LODs use them too
		u32 ClusterCount = 0; // of all LODs, theirs with posed bounds: after the normals
		u32 FramesSinceFullBLASBuild = 0;
	};

	// Primitive render proxy consumed by mesh upload, drawing, and TLAS construction.
	struct GPUSceneMesh
	{
		GPUMeshResource* MeshResource = nullptr;
		GPUMeshDeform* Deform = nullptr;
		HStableMeshInstanceId Instance{};

		Matrix Transform;
		Matrix PrevTransform = Matrix(1);
		HGPUMaterial MaterialId{};
		// Lightmap atlas of the owning instance, or -1; see ApplyLightmapLayout.
		int LightmapId = -1;
		int LightmapAtlasSize = 0;
		Vector4 LightmapScaleOffset = Vector4(0.0f); // atlas UV = UV2 * xy + zw
		bool CastShadows        = true; // into shadow maps and shadow rays, see AMeshInstance::CastShadows
		bool VisibleInMainView  = true; // off: only its shadow is seen, see AMeshInstance::VisibleInMainView
		u32  DecalLayers        = 1;    // HDecalLayers it receives
		u32   Water             = 0;    // in GPUScene::Waters
		bool  Ocean             = false; // AWater::Ocean
		u8    OceanSlot         = 0;    // 1 + its place in HOceanGrid's buffer this frame, 0 while its flat mesh is drawn
		bool MotionHistoryValid = false;

		// Its record in MeshesBuffer, see GPUScene::MarkMeshChanged
		bool Uploaded  = false; // there is one, and it was there last frame: PrevTransform was drawn
		bool Current   = false; // it is what the fields above say
		bool InChanged = false; // listed in GPUScene::ChangedMeshes
	};

	// Spans passed from game/editor code when creating or updating a mesh instance.
	struct GPUSceneMeshInstanceState
	{
		Matrix Transform = Matrix(1);
		std::span<const HGPUMaterial> Materials;
		std::span<const Matrix> SkinMatrices;
		std::span<const float> MorphWeights;
		bool CastShadows = true;
		bool VisibleInMainView = true;
		u32  DecalLayers = 1;
		float WaterFlow = 0;   // GPUWaterCompact
		u32   WaterExtent = 0;
		bool  Ocean = false;
		u64   WaterMap = 0;
	};

	// The three rows of an affine transform that aren't always 0, 0, 0, 1
	struct GPUMatrix3x4
	{
		Vector4 Rows[3];

		GPUMatrix3x4() = default;
		GPUMatrix3x4(const Matrix& M) : Rows{ M.Row0, M.Row1, M.Row2 } {}
	};

	// Shader-visible packed primitive record uploaded into GPUScene.MeshesBuffer. Where it was last frame is in
	// GPUScene.PreviousTransformsBuffer at the same index, for those with GPUSCENE_MESH_FLAG_MOVED.
	struct GPUSceneMeshCompact
	{
		GPUMatrix3x4 Transform;
		u32 Geometry;     // GPUMeshGeometry in the geometry pool, bytes: the mesh's streams, LODs and clusters (a deformed instance's own copy); 0 without
		u16 MaterialId;   // 0xFFFF without
		u16 Flags;        // GPUSCENE_MESH_FLAG_*, GPUScene.hlsli: motion history valid, deformed, casts shadows, shadow only; bits 4-6 OceanSlot, 7 moved, 8-15 decal layers received
		u32 Placement[2]; // in the lightmap, PackLightmapPlacement; of water, which has none: no lightmap and its number in GPUScene.WatersBuffer
	};

	static_assert(sizeof(GPUSceneMeshCompact) == 64, "GPUSceneMeshCompact must match shader layout");

	// A square of a lightmap atlas, in texels, from ScaleOffset (atlas UV = UV2 * xy + zw). TextureId is the atlas's
	// bindless slot, -1 while it isn't baked. LightmapTexture() and the others in GPUScene.hlsli read it.
	void PackLightmapPlacement(int TextureId, int AtlasSize, const Vector4& ScaleOffset, u32 (&Out)[2]);

	// A water, see AWater. Uploaded into GPUScene.WatersBuffer
	struct GPUWaterCompact
	{
		u64   Map    = 0; // the address of its baked shores (HWaterMap), 0 without
		float Flow   = 0; // m/s along the mesh's U
		u32   Extent = 0; // halves: kilometres open to the wind, metres deep

		bool operator==(const GPUWaterCompact&) const = default;
	};

	static_assert(sizeof(GPUWaterCompact) == 16);

	struct GPUCamera
	{
		Vector4 Position;
		Vector4 Direction;
		Vector4 Up;
		Vector4 Side;
		// TODO: focal length, focal distance, aperture, sensor, etc...

		GPUCamera() {}
		GPUCamera(const Camera& FromCamera)
		{
			Position = Vector4(FromCamera.Pos, 0);
			Direction = Vector4(FromCamera.Direction(), 0);
			Up = Vector4(FromCamera.Up(), 0);
			Side = Vector4(FromCamera.Right(), 0);
		}

		bool operator==(const GPUCamera&) const = default;
		bool operator!=(const GPUCamera&) const = default;
	};

	struct GPULightCompact
	{
		Vector4 Position;
		Vector4 Direction; // xyz: toward light for punctual/directional, emitting normal for planar area; w: emitter roll.
		Vector4 Color;
		LightType Type;
		float Range;
		float SourceRadius;
		float VolumetricIntensity;
		ELightFlags Flags; // 64
		Vector2 SizeOrSpotAngles; // 76

		u32   ShadowResolution  = 1024;
		u32   FirstShadowView   = 0;
		u32   ShadowViewCount   = 0;
		u32   RTShadowMaskIndex = 0;
		float ShadowDepthBias   = 0.0001f; // Reverse-Z receiver comparison bias.
		float ShadowNormalBias  = 0.01f;   // World units.
		float ShadowSlopeBias   = 2.0f;    // Raster slope-scaled depth bias.
		float ShadowFilterRadius = 1.0f;    // Fixed 3x3 PCF sample spacing in texels (0 = one hardware-PCF sample).
		float ShadowDistance     = 100.0f;
		u32   ShadowCascadeCount = 4;
		float ShadowSplitLambda  = 0.6f;
		float ShadowCascadeBlend = 0.1f;
		float ShadowConeAngle    = 150.0f;
		float ContactShadowLength = 0.2f; // world units, with ELightFlags::ContactShadow
		u32   _Pad[3]{};
	};

	static_assert(sizeof(GPULightCompact) == 144, "GPULightCompact must match shader layout");

	struct GPULight : GPULightCompact
	{
		// all GPULightCompact fields plus some state

		float ShadowNearPlane = 0.02f;

		// CPU-only local-light interactions. Keys contain primitive sparse index + generation.
		std::unordered_map<u64, u32> ShadowCasters; // Primitive key -> shadow face mask.
		u64 ShadowRevision   = 1;
		std::array<u32, 6> ShadowCasterCounts{};

		bool NeedsRTShadowDenoiser() const;
	};

	GPULightCompact CreateCompact(const GPULight& Light);

	// The view's fog, GPUFog in GPUScene.hlsli: HVolumetricFogSettings and the grid made for it, see PrepareFog
	struct GPUFogCompact
	{
		Vector4 AlbedoDensity;
		float   HeightFalloff  = 0;
		float   HeightOffset   = 0;
		float   TopVariation   = 0;
		float   Anisotropy     = 0;
		float   NoiseSize      = 1;
		float   NoiseAmount    = 0;
		float   ShadowStrength = 1;
		float   SkyLight       = 1;
		Vector3 Travel;
		float   GlowStrength   = 0;
		float   Range          = 1;
		float   SliceStart     = 1;
		float   SliceScale     = 1;
		float   AirHaze        = 0;
		int     Grid[3]        = { 1, 1, 1 };
		u32     Enabled        = 0;
		u32     VolumeCount    = 0;
		u32     LightCount     = 0;
		u32     Smooth         = 0;
		float   Churn          = 0;
		u32     SkyRays        = 0;
		u32     VolumesLit     = 0;
		u32     SunSteps       = 0;
		u32     _Pad           = 0;
	};
	static_assert(sizeof(GPUFogCompact) == 128, "GPUFogCompact must match GPUFog in GPUScene.hlsli");

	// The view's clouds, GPUClouds in GPUScene.hlsli: HCloudSettings and where their maps are, see PrepareClouds
	struct GPUCloudsCompact
	{
		float   Coverage  = 0;
		float   Density   = 0;
		float   Bottom    = 0;
		float   Thickness = 1;
		float   Size      = 1;
		float   Detail    = 0;
		float   High      = 0;
		float   Churn     = 0;
		float   ShadowStrength = 0;
		float   ShadowRange    = 1;
		float   MapHeight = 1;
		float   MapBlend  = 1;
		Vector4 MapShift  = Vector4(0);
		i32     OlderMap  = -1;
		i32     NewerMap  = -1;
		i32     OlderShadow = -1;
		i32     NewerShadow = -1;
		Vector4 ShadowSlope  = Vector4(0);
		Vector4 ShadowOffset = Vector4(0);
	};
	static_assert(sizeof(GPUCloudsCompact) == 112, "GPUCloudsCompact must match GPUClouds in GPUScene.hlsli");

	// The sky with its clouds, drawn a few rows a frame into one map while the last two are seen. See RenderPasses/Sky.cpp
	struct HSkyMaps
	{
		static constexpr int Count = 3;

		struct HMap
		{
			Texture2*   Texture = nullptr;
			HGPUTexture Id;
			Texture2*   Shadow  = nullptr; // what of the sun gets through the clouds, drawn along with it
			HGPUTexture ShadowId;
			Vector3     Eye;    // the camera when it was begun
			Vector3     Sun;
			Vector2     Travel; // and how far the clouds had moved
		};
		HMap       Maps[Count];
		Texture2*  Noise     = nullptr;
		bool       HasNoise  = false;
		bool       HasMap    = false; // else nothing of them is drawn yet
		int        Older     = 0;
		int        Newer     = 0;
		int        Drawn     = 1;     // the one being drawn...
		int        Row       = 0;     // ...from here on
		Vector2    Travel;
		float      Churn     = 0;
		float      Time      = -1;
		u64        LastFrame = ~0ull;

		// This frame, from PrepareClouds on
		int FirstRow = 0, Rows = 0;
	};

	enum class EFogVolumeShape : u32
	{
		Box    = 0,
		Sphere = 1,
	};

	// Shader-visible fog volume, see Fog.hlsli
	struct GPUFogVolumeCompact
	{
		GPUMatrix3x4 WorldToLocal;
		Vector3 Albedo;
		float   Density       = 0;
		float   Softness      = 0;
		float   NoiseAmount   = 0;
		float   NoiseSize     = 1;
		float   WindAmount    = 0;
		float   Churn         = 0;
		float   Replace       = 0;
		u32     Shape         = 0; // EFogVolumeShape
		float   HeightFalloff = 0;
		Vector3 Ambient;
		float   SkyLight      = 1;
	};
	static_assert(sizeof(GPUFogVolumeCompact) == 112, "GPUFogVolumeCompact must match GPUFogVolume in Fog.hlsli");

	struct GPUFogVolume
	{
		GPUFogVolumeCompact Compact;
		Box WorldBounds;
		int Priority = 0;
	};

	struct GPUDecal
	{
		Matrix Model;
		Matrix ModelInverse;
		HGPUMaterial Material{}; // GPUResources material, owned by the decal's material asset
		int   SortOrder    = 0;
		float Opacity      = 1.0f;
		float CosFadeStart = 0.5f;
		float CosFadeEnd   = 0.17f;
		u32   Layers       = 1; // HDecalLayers
	};

	// Shader-visible decal, see GPUSceneDecal in Decals.hlsli. The visible ones, sorted, culled
	// against the view (UploadGPUSceneRG); their tiles are built with the light tiles.
	struct GPUDecalCompact
	{
		Matrix Model;
		Matrix ModelInverse;
		i32    MaterialId; // material slot, -1 when not loaded
		u32    Layers;
		float  Opacity;
		float  CosFadeStart;
		float  CosFadeEnd;
		u32    _Pad[3];
	};

	static_assert(sizeof(GPUDecalCompact) == 160, "GPUDecalCompact must match GPUSceneDecal in Decals.hlsli");

	struct GPUViewCamera
	{
		Matrix ViewMatrix;
		Matrix ProjectionMatrix;
		Matrix ViewProjectionMatrix; // 192

		Matrix InverseViewMatrix;
		Matrix InverseProjectionMatrix;
		Matrix InverseViewProjectionMatrix; // 384

		Vector4 CameraPosition;
		Vector4 CameraForward;
		Vector4 CameraUp;
		Vector4 CameraRight; // 448

		Vector2 Jittering; // 456

		int _pad[14]; // 512
	};

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Baked lighting

	// layout must match Shaders/IrradianceVolume/IrradianceVolumeCommon.hlsli
	struct GPUIrradianceProbe
	{
		alignas(16) Vector4 PositionState;
		alignas(16) Vector4 Irradiance[6];
		Vector2 Distance[64];
	};

	struct GPUIrradianceVolume
	{
		int ProbeCountX = 0;
		int ProbeCountY = 0;
		int ProbeCountZ = 0;
		int ProbeStride = 0;

		float Intensity = 1.0f;
		float NormalBias = 0.2f;
		float BlendDistance = 0.0f;
		float Priority = 0.0f;

		Vector3 Position;
		Vector3 Extent;

		Buffer* Probes = nullptr; // owned by GPUScene

		iVector3 GetProbesCount() const { return iVector3(ProbeCountX, ProbeCountY, ProbeCountZ); }
		int GetTotalProbes() const { return ProbeCountX * ProbeCountY * ProbeCountZ; }
	};

	struct GPUReflectionCapture
	{
		int Resolution = 0;
		int MipCount = 0;

		float Intensity = 1.0f;
		float BlendDistance = 0.0f;
		float Priority = 0.0f;

		Vector3 Position;
		Vector3 Extent;

		// prefiltered radiance cubemap, owned by GPUScene.
		// RGBA32F while a bake is in flight, BC6H once baked data is applied.
		Texture2* Radiance = nullptr;
	};

	///////////////////////////////////////////////////////////////////////////////////////////////

	// per-particle data
	struct GPUParticleCompact
	{
		Vector4 Position_Rotation; // xyz=pos, w=rot
		Vector4 Size_Frame;        // xyz=scale, w=frame
		Vector4 Colour;            // xyzw=colour
	};

	// particles render proxy
	struct GPUSceneParticles
	{
		HParticleEmitterInstanceCPU* ParticleInstance; // data coming into GPUScene
		Buffer* DataBuffer = nullptr; // GPU packed particles data
	};


	// One lightmap atlas: a texture of 3 x 3 tiles of AtlasSize texels, one tile per SG lobe
	// (see Shaders/Lightmaps/LightmapSG.hlsli). BC6H once baked; RGBA16F while a bake is
	// in progress. The texture takes a slot in GPUResources for bindless sampling.
	struct GPULightmapAtlas
	{
		Texture2* Texture = nullptr;
		HGPUTexture TextureId{};
		int AtlasSize = 0;
	};

	// The world's wind, set by its AWind. Without one the air is still.
	struct HWind
	{
		Vector2 Direction = Vector2(1, 0); // where it blows, x and z
		float   Speed     = 0;             // m/s
		float   Gusts     = 0;             // how far gusts take the speed up and down, 0 to 1
		float   Swell     = 0;             // metres high: long waves from far away, on open sea only
	};

	// The moving surface of the oceans around the camera, made and drawn by RenderPasses/Water.cpp
	struct HOceanGrid
	{
		static constexpr u32 MaxOceans = 4; // the nearest; others stay their flat mesh

		Buffer*  Vertices = nullptr; // OceanBufferHeader (Water.hlsli), a triangle list, then a slot of vertices per ocean
		u32      Grid = 0;           // cells along a ring's side it was made for
		HGPUBLAS BLAS[MaxOceans];    // made when rays first ask for it
		u32      FramesSinceBuild[MaxOceans]{};

		HRenderGraphHistory Shape;   // the last frame's waves, WAVES_SHAPE in WaterWaves.hlsl
		float     ShapeTime = -1.0f;

		// This frame, from PrepareOcean on
		struct HOcean
		{
			u32 Mesh; // dense index
			Vector4 Bounds; // least x and z, greatest x and z
			float   Level;
		};
		std::vector<HOcean>   Oceans;         // the slots
		float                 DrawnTime = -1; // when water was last drawn, for the motion of what flows
		bool                  Traced = false; // rays see the waves
		bool                  StaysFlat = false; // never for them: a water bake traces the meshes at rest (WaterBakeSystem)
		RenderGraphTextureRef Waves = -1;
		RenderGraphTextureRef CurrentShape = -1;
	};

	// to be uploaded to the GPU
	struct GPUSceneCompact
	{
		// view description
		GPUViewCamera CameraCur;
		GPUViewCamera CameraPrev;

		iVector2 RenderSize;
		iVector2 OutputSize;

		// scene description
		Vector4 SunDirection;
		Vector4 SkySHR; // SH2 Red
		Vector4 SkySHG; // SH2 Green
		Vector4 SkySHB; // SH2 Blue
		Vector4 SkyAverage; // written by SkyLut.hlsl, as they are

		u32 MeshesCount;
		u32 MaterialsCount;
		u32 TexturesCount;
		u32 LightsCount;
		u32 DecalsCount;

		u32 DebugFlags; // unused, reserved for debug views
		u32 TextureFeedbackFrame      = 0; // texture streaming feedback, see StreamingSystem
		u32 TextureFeedbackAnisotropy = 0; // 0: no feedback, else the material sampler's anisotropy; 1136

		HSkySettings Sky;
		GPUFogCompact VolumetricFog;
		GPUCloudsCompact Clouds;

		// Foliage placed this frame, see GPUFoliageFrame; 0 without
		u64 FoliageInstances  = 0; // GPUFoliageInstanceCompact[]
		u64 FoliagePrototypes = 0; // GPUFoliagePrototypeCompact[]

		// GPU-driven cluster draws of the view, see Shaders/MeshClusters.hlsli
		u64 VisibleClusters = 0; // u32x2 per slot: mesh index (foliage: MESH_INDEX_FOLIAGE_BIT | instance), cluster id
		u64 GeometryPool    = 0; // GPUResources' geometry pool: every mesh, see Mesh.h

		Vector2 WindDirection = Vector2(1, 0); // HWind
		float   WindSpeed     = 0;
		float   WindGusts     = 0;
		float   Time          = 0; // seconds the world has run, for what moves on the GPU
		float   WindSwell     = 0;
		u64     OceanBuffer   = 0; // the ocean's vertices in frames whose rays see them, see HOceanGrid
		i32     WaterNoiseTexture = -1; // bindless slot of GPUScene::WaterNoise
		u32     _Pad0 = 0;
	};

	///////////////////////////////////////////////////////////////////////////////////////////////
	// GPU-driven cluster draws, see Graphics/RenderPasses/GeometryRG.cpp and Shaders/ClusterCulling.hlsl

	// A raster view the clusters are culled for: 320 bytes, GPUCullView in ClusterCulling.hlsl
	struct GPUCullView
	{
		Matrix  ViewProjection;
		Vector4 Origin;    // xyz camera position; w 1 perspective, 0 orthographic
		Vector4 Direction; // xyz view direction (orthographic); w LOD scale: pixels per unit error at distance 1 (or per unit, orthographic)
		float   LODErrorPixels = 1.0f;
		int     ForceLOD = -1;
		int     LODBias = 0;
		u32     Flags = 0; // CULL_VIEW_FLAG_*
		u32     BinBase[4]{};
		u32     BinCapacity[4]{};
		u32     BatchBase = 0;
		u32     BatchCapacity = 0;
		u32     CounterBase = 0;
		float   ExcludeLimit = 1.0f; // CullViewFlagExclude: |x|, |y| in Exclude's clip space
		Matrix  Exclude;             // CullViewFlagExclude: what lies entirely inside this view (the previous cascade) is skipped
		u32     InstanceBase  = 0;   // the view's mesh list in the cull instances buffer...
		u32     InstanceCount = ~0u; // ...or ~0u: every mesh
		u32     PhaseTwoView  = 0;   // CullViewFlagOcclusionPrev: where clusters last frame's HZB hides go
		u32     HZBMips       = 0;
		Matrix  OcclusionViewProjection; // CullViewFlagOcclusion: the view the HZB was made with
		float   ScreenSize[2]{};         // pixels of the depth the HZB was made from
		u32     HZBSize[2]{};            // mip 0
	};

	static_assert(sizeof(GPUCullView) == 320, "GPUCullView must match ClusterCulling.hlsl");

	// Bins of cluster draws: a pipeline each
	enum EClusterBin : u32
	{
		ClusterBinOpaque          = 0,
		ClusterBinMasked          = 1,
		ClusterBinTwoSided        = 2,
		ClusterBinMaskedTwoSided  = 3,
		ClusterBinCount           = 4,
	};

	enum ECullViewFlags : u32
	{
		CullViewFlagShadow    = 1, // CULL_VIEW_FLAG_* in ClusterCulling.hlsl
		CullViewFlagNoFrustum = 2,
		CullViewFlagNoCone    = 4,
		CullViewFlagExclude   = 8,
		CullViewFlagOcclusion = 16,
		CullViewFlagOcclusionPrev = 32, // phase 1: last frame's HZB with the meshes' previous transforms
	};

	// This frame's culled views; the slot and batch ranges are upper bounds from the meshes' LOD 0
	struct GPUClusterFrame
	{
		std::vector<GPUCullView> Views;
		std::vector<u32> Instances; // the mesh lists of views that have one

		// Occlusion of the main view, see ClusterCulling.hlsl: its phase two view (~0u without),
		// last frame's HZB (phase 1, null without) and the one this frame builds (phase 2)
		u32     PhaseTwoView = ~0u;
		Buffer* HZBPrevious  = nullptr;
		Buffer* HZBCurrent   = nullptr;
		u32 SlotCount  = 0;
		u32 BatchCount = 0;

		// The main view's instanced foliage draws, behind the slots' draw arguments
		struct FoliageDraws { EClusterBin Bin; u32 First, Count; };
		std::vector<FoliageDraws> Foliage;
		u32 FoliageDrawCount = 0;
		u32 FoliageSlotCount = 0; // behind the views' slots
	};

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Procedural foliage, see Graphics/Foliage.h. Matches Shaders/GPUScene.hlsli and Shaders/Foliage.

	// A primitive of a placed clump, written by the generate pass: 32 bytes. Culled and drawn as
	// a mesh with the prototype's geometry and material, see LoadFoliageMesh in GPUScene.hlsli.
	struct GPUFoliageInstanceCompact
	{
		Vector3 Position;
		float   Scale;
		u32     Rotation[2]; // quaternion xyzw, snorm16
		u32     Prototype;
		u32     _Pad;
	};
	static_assert(sizeof(GPUFoliageInstanceCompact) == 32);

	// One primitive of a layer's mesh, with an instanced draw for each cluster of each of its LODs:
	// the culling fills the draws in, see PASS 4 of ClusterCulling.hlsl
	struct GPUFoliagePrototypeCompact
	{
		u32 Geometry; // the mesh's GPUMeshGeometry header in the geometry pool, bytes
		i32 MaterialId;
		u32 InstanceCapacity = 0; // cluster slots per draw
		u32 FirstDraw = 0;        // in the cluster draw arguments
		u32 FirstSlot = 0;        // its draws' cluster slots, one draw's after the other's
	};
	static_assert(sizeof(GPUFoliagePrototypeCompact) == 20);

	struct GPUFoliageVolumeCompact
	{
		Matrix  LocalToWorld;
		Matrix  WorldToLocal;
		u64     Heights; // u16[Width * Height], see HFoliageHeightmap
		u32     Width;
		u32     Height;
		Vector4 Size;    // the box's world size along its local axes, metres
	};
	static_assert(sizeof(GPUFoliageVolumeCompact) == 160);

	// Push constants of one layer's generate dispatch: one thread per candidate cell of a world
	// grid around the camera
	struct GPUFoliageGenerateConstants
	{
		i32     CellOrigin[2];
		u32     CellCount[2];
		float   CellSize;
		u32     Seed;
		u32     Volume;
		u32     _Pad;
		float   ScaleMin, ScaleMax, CosMaxSlope, AlignToGround;
		float   FadeStart, FadeEnd, ShrinkDistance, Keep;
		Vector4 Bounds; // mesh bounding sphere at scale 1: xyz centre, w radius
		u32     FirstPrototype; // the primitives of the layer's mesh
		u32     PrototypeCount;
		u32     GroupsX;
		u32     InstanceCapacity; // of all layers together
		u64     Instances;
		u64     Volumes;
	};
	static_assert(sizeof(GPUFoliageGenerateConstants) <= 128);

	struct GPUFoliageLayer
	{
		struct Primitive
		{
			GPUMeshResource* Resource = nullptr;
			HGPUMaterial     Material{};
		};
		std::vector<Primitive> Primitives;
		Box   Bounds; // the mesh's, local
		float Density = 0, ScaleMin = 1, ScaleMax = 1, MaxSlope = 90, AlignToGround = 0, FadeStart = 0, FadeEnd = 0;
		u32   Seed = 0;
	};

	struct GPUFoliageVolume
	{
		Matrix LocalToWorld;
		Box    WorldBounds;
		Buffer* Heights = nullptr; // owned
		const void* HeightsSource = nullptr; // the HFoliageHeightmap uploaded into Heights
		int    Width = 0, Height = 0;
		std::vector<GPUFoliageLayer> Layers;
	};

	// What UploadGPUSceneRG prepared for this frame's foliage passes, see PlaceFoliage
	struct GPUFoliageFrame
	{
		std::vector<GPUFoliageGenerateConstants> Dispatches; // a layer each; none: no foliage
		std::vector<GPUFoliagePrototypeCompact>  Prototypes; // draws and slots laid out by PrepareClusterFrame
		std::vector<HGPUMaterial> Materials;  // per prototype
		std::vector<u32>          DrawCounts; // per prototype: clusters of all LODs
		u32 InstanceCapacity = 0;
	};

	using HStableLightId     = TStableSparseArray<GPULight>::Handle;
	using HStableDecalId     = TStableSparseArray<GPUDecal>::Handle;
	using HStableFogVolumeId = TStableSparseArray<GPUFogVolume>::Handle;
	using HStableParticlesId = TStableSparseArray<GPUSceneParticles>::Handle;
	using HStableIrradianceVolumeId  = TStableSparseArray<GPUIrradianceVolume>::Handle;
	using HStableReflectionCaptureId = TStableSparseArray<GPUReflectionCapture>::Handle;
	using HStableFoliageVolumeId     = TStableSparseArray<GPUFoliageVolume>::Handle;

	struct GPUScene
	{
		static constexpr int InitialMeshCapacity = 8192; // mesh records and TLAS instances; both grow, see EnsureMeshCapacity
		static constexpr int MaxGPULights = 8192;
		static constexpr int MaxDecals        = 8192;
		static constexpr int MaxVisibleDecals = 2048; // per view, see GatherVisibleDecals: 64 words of decal bits per tile
		static constexpr int MaxSkinMatrices = 65536;
		static constexpr int MaxMorphWeights = 65536;
		static constexpr int MaxFoliageVolumes    = 256;
		static constexpr int MaxFoliagePrototypes = 4096; // primitives of all layers in view
		static constexpr int MaxWaters            = 4096;
		static constexpr int MaxFogVolumes        = 128; // in view, and as many lights in the fog: a bit each in FogBlock, Fog.hlsli

		AccelerationStructure* TLAS = nullptr;

		TStableSparseArray<GPUSceneMeshInstance> MeshInstances;
		TStableSparseArray<GPUSceneMesh> Meshes;
		TStableSparseArray<GPULight>     Lights;
		TStableSparseArray<GPUDecal>     Decals;
		TStableSparseArray<GPUFogVolume> FogVolumes;
		TStableSparseArray<GPUSceneParticles> Particles;

		// static GI
		TStableSparseArray<GPUIrradianceVolume>  IrradianceVolumes;
		TStableSparseArray<GPUReflectionCapture> ReflectionCaptures;

		// procedural foliage
		TStableSparseArray<GPUFoliageVolume> FoliageVolumes;
		GPUFoliageFrame FoliageFrame;

		// Indexed by GPUSceneMesh::LightmapId.
		std::vector<GPULightmapAtlas> LightmapAtlases;

		SPtr<DeviceVulkan> Device;

		GPUCamera MainCamera;
		bool Dirty = false;
		size_t ShadowMaterialHash = 0;

		// ClearWorld requests a reset; the scene's deferred view consumes it on its next render.
		bool ResetHistory = false;

		// copied over from World
		HSkySettings Sky;
		HVolumetricFogSettings VolumetricFog;
		HWind Wind;
		float Time = 0; // EngineWorld::GetGlobalTime
		Vector2 WindTravel; // how far the wind has blown so far, x and z: what drifts goes by it, or it would jump when the wind changes

		Vector4 SunDirection = Vector4(1,1,1,0);

		// GPUScene also owns GPU-specific resources
		Buffer* SceneBuffer = nullptr;
		Buffer* LightsBuffer = nullptr;
		Buffer* MeshesBuffer = nullptr;
		Buffer* PreviousTransformsBuffer = nullptr; // GPUMatrix3x4 per mesh, as MeshesBuffer
		Buffer* WatersBuffer = nullptr;
		Buffer* DecalsBuffers = nullptr;
		Buffer* FogVolumesBuffer = nullptr; // of the view, see PrepareFog
		Buffer* FogLightsBuffer = nullptr;  // dense light indices
		Buffer* SkinMatricesBuffer = nullptr;
		Buffer* MorphWeightsBuffer = nullptr;
		Buffer* FoliageVolumesBuffer = nullptr;
		Buffer* FoliagePrototypesBuffer = nullptr;
		Buffer* FoliageInstancesBuffer = nullptr; // grows on demand, see PrepareFoliageFrame

		// GPU-driven cluster draws, see PrepareClusterFrame; grow on demand
		static constexpr u32 MaxCullViews = 64;
		GPUClusterFrame ClusterFrame;
		Buffer* CullViewsBuffer        = nullptr; // GPUCullView[MaxCullViews]
		Buffer* ClusterDrawArgsBuffer  = nullptr; // VkDrawIndexedIndirectCommand per slot
		Buffer* VisibleClustersBuffer  = nullptr; // u32x2 per slot: mesh, cluster id
		Buffer* ClusterBatchesBuffer   = nullptr; // u32x4 per batch
		Buffer* CullInstancesBuffer    = nullptr; // GPUClusterFrame::Instances

		// The cull counters of past frames, for the statistics (ReadbackClusterCounters): a
		// mapped buffer per frame in flight, and how the frame that filled it laid out its views
		struct HClusterCountersReadback
		{
			Buffer*    Buffer = nullptr;
			const u32* Mapped = nullptr;
			u32        ViewCount = 0;
			u32        PhaseTwoView = ~0u;
			bool       bFilled = false;
		};
		static constexpr u32 ClusterReadbackCount = 4; // MaxFramesInFlight + 1
		HClusterCountersReadback ClusterReadback[ClusterReadbackCount];
		u64 ClusterReadbackFrame = 0;

		// Set 1 of the GPUScene shaders: the buffers above, GPUResources' materials and the scene
		// sampler. Made once with the scene; set 0 is GPUResources' textures. The meshes buffer
		// moves when it grows (EnsureMeshCapacity), which rewrites its binding.
		VkDescriptorSetLayout SceneSetLayout = VK_NULL_HANDLE;
		VkDescriptorSet       SceneSet       = VK_NULL_HANDLE;

		// Linearly Transformed Cosines (LTC)
		Texture2* LTC_1 = nullptr;
		Texture2* LTC_2 = nullptr;

		// split sum approximation stuff
		Texture2* BRDF_LUT = nullptr;

		// Packed random numbers of the glinty NDF, see Glints.hlsli
		Texture2* GlintNoise = nullptr;

		// Foam on water: a tile of bubbles, see CreateFoamPattern
		Texture2* FoamPattern = nullptr;
		// Random numbers that every smooth noise of the water is made of, see CreateWaterNoise
		Texture2*   WaterNoise = nullptr;
		HGPUTexture WaterNoiseId;

		// Wisps of fog in a tile, see CreateFogNoise
		Texture2* FogNoise = nullptr;

		HOceanGrid Ocean;
		HSkyMaps   SkyMaps;
		void ReleaseSkyMaps(bool bDeferred);

		// Shared by shader-side diagnostics; independent of the editor UI font.
		Texture2* DebugFontAtlas = nullptr;

	public:
		void Update();

		// Grows the mesh records and the TLAS to hold every mesh; waits for the GPU when it does
		void EnsureMeshCapacity();
		u32 MeshCapacity = 0;
		void SavePreviousMeshTransforms(); // once a frame, before the frame's changes

		// Mesh records are uploaded when they change: whatever changes a field of a GPUSceneMesh
		// that goes into its record marks it. A changed mesh stays listed until its record has
		// settled, a frame after it stops: PrevTransform follows a frame later.
		// r.Mesh.CheckRecords finds what was missed.
		struct HMeshRange
		{
			u32 First = 0; // in Meshes
			u32 Count = 0;
		};
		void MarkMeshChanged(HStableMeshId Id);
		std::vector<HMeshRange> TakeChangedMeshes(); // the records to write now, in order; they count as written
		std::vector<HStableMeshId> ChangedMeshes;    // and removed ones, which are skipped
		bool bMeshRecordsLost     = false;           // a new, empty MeshesBuffer: all are written
		bool bMeshRecordsUploaded = false;           // this frame
		std::vector<GPUSceneMeshCompact> CheckedMeshRecords; // what MeshesBuffer holds, only with r.Mesh.CheckRecords
		std::vector<GPUMatrix3x4>        CheckedPrevious;    // and PreviousTransformsBuffer

		// Meshes know their water by its number here; 0 is for all that isn't one
		std::vector<GPUWaterCompact> Waters = std::vector<GPUWaterCompact>(1);
		std::vector<u32>             FreeWaters;
		bool                         bWatersChanged = true;
		u32 SetWater(u32 Number, const GPUWaterCompact& Water); // the number that has it now: another when it starts or stops being water

		// Skinned or morphed ones: the only ones the frame's bones, weights and deforms go through
		std::vector<HStableMeshInstanceId> DeformingInstances;

		Box GetMeshBounds(const GPUSceneMesh& Mesh);      // world space, of the current pose
		Box GetLocalMeshBounds(const GPUSceneMesh& Mesh); // mesh space
		// Shading mode of the mesh's material in GPUResources; Opaque when it has none.
		MaterialShadingMode GetShadingMode(const GPUSceneMesh& Mesh) const;
		void UpdateShadowCaster(HStableMeshId Id, bool Removed = false);
		void RebuildShadowCasters(GPULight& Light);

		bool IsMeshInstanceValid(HStableMeshInstanceId Id) const;

		// Foliage volumes. Update takes the volume's state; Heightmap (an HFoliageHeightmap's
		// u16 heights) is uploaded when HeightmapSource differs from the last one or bReuploadHeights.
		HStableFoliageVolumeId AddFoliageVolume();
		void UpdateFoliageVolume(HStableFoliageVolumeId Id, const Matrix& LocalToWorld, std::vector<GPUFoliageLayer> Layers,
			const void* HeightmapSource, const u16* Heights, int Width, int Height, bool bReuploadHeights);
		void RemoveFoliageVolume(HStableFoliageVolumeId Id);
		HStableMeshInstanceId AddMeshInstance(Mesh2& MeshAsset, const GPUSceneMeshInstanceState& State);
		void RemoveMeshInstance(HStableMeshInstanceId Id);
		void UpdateMeshInstance(HStableMeshInstanceId Id, const GPUSceneMeshInstanceState& State);
		// Atlas -1 removes the instance's lightmap.
		void SetMeshInstanceLightmap(HStableMeshInstanceId Id, int Atlas, int AtlasSize, const Vector4& ScaleOffset);
		void ClearMeshLightmaps();

		// Takes ownership of Texture as atlas Index (growing the list as needed); the previous
		// texture of that atlas is destroyed deferred. nullptr just releases it.
		void SetLightmapAtlasTexture(int Index, Texture2* Texture, int AtlasSize);
		void ClearLightmapAtlases();
		// Bindless texture index of an atlas, or -1 when it has no texture.
		int GetLightmapTextureIndex(int Atlas) const;

		HStableLightId AddLight(const GPULight& Light);
		void UpdateLight(HStableLightId Id, const GPULight& Light);
		void RemoveLight(HStableLightId Id);

		HStableParticlesId AddParticleSystem(HParticleEmitterInstanceCPU* Emitter);
		void DeleteParticleSystem(HStableParticlesId Id);

		// Baked lighting. Parameter fields on GPU* entries are written directly by the owning
		// things; GPU resources (probe buffers, radiance cubemaps) are created/destroyed only
		// through these functions so destruction and memory tracking stay in one place.
		HStableIrradianceVolumeId AddIrradianceVolume();
		void RemoveIrradianceVolume(HStableIrradianceVolumeId Id);
		void SetIrradianceProbes(GPUIrradianceVolume& Volume, const void* Data, u64 Size);
		void ReleaseIrradianceProbes(GPUIrradianceVolume& Volume, bool bDeferred = true);

		HStableReflectionCaptureId AddReflectionCapture();
		void RemoveReflectionCapture(HStableReflectionCaptureId Id);
		// (re)creates the RGBA32F full-mip-chain bake target if missing or mismatched, updates MipCount
		Texture2* EnsureReflectionBakeCubemap(GPUReflectionCapture& Capture);
		// replaces the radiance cubemap with a texture created from a (BC6H) cube image
		bool SetReflectionRadiance(GPUReflectionCapture& Capture, const Image& CubeImage);
		void ReleaseReflectionRadiance(GPUReflectionCapture& Capture, bool bDeferred = true);

		GPUSceneCompact CreateCompact(const RenderView& View) const;

		static GPUScene* CreateGPUScene(SPtr<DeviceVulkan> Device);
		static void DestroyGPUScene(GPUScene* Scene, SPtr<DeviceVulkan> Device);
	};

	// it's split up in two functions because populating/updating of a GPUScene might be done in different ways
	// and can be split up in different stages
	// void UpdateGPUScene(SPtr<DeviceVulkan> Device, CPUScene* cpuScene, GPUScene* gpuScene);
	// void UploadGPUScene();

	// GPUArray is a helper type used to pack both
	// Count and Data in one contiguous buffer
	template <typename T>
	struct GPUArray
	{
		uint32_t Count;
		static constexpr int Padding = 12;

		static size_t Bytesize(uint32_t InCount)
		{
			return sizeof(GPUArray::Count) + Padding + sizeof(T) * InCount;
		}

		size_t Bytesize()
		{
			return Bytesize(Count);
		}

		T& operator[](size_t Index)
		{
			return *(T*)(((char*)this) + sizeof(Count) + Padding + sizeof(T) * Index);
		}

		static SPtr<GPUArray<T>> Allocate(uint32_t InCount)
		{
			size_t Size = Bytesize(InCount);
			GPUArray<T>* Result = static_cast<GPUArray<T>*>(::operator new(Size));
			Result->Count = InCount;
			// Result->Data = Result + offsetof(GPUArray, Data);
			return SPtr<GPUArray<T>>(Result);
		}
	};

}

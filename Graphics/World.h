#pragma once

#include "Lib/json/include/nlohmann/json_fwd.hpp"
#include "BakedLighting.h"
#include "Foliage.h"
#include "GPUScene.h"
#include "Mesh.h"
#include "WaterMap.h"
#include "Lightmaps.h"
#include "LightingBake.h"
#include "Animation/AnimationRuntime.h"
#include "Audio/AudioOcclusion.h"
#include "Audio/AudioSystem.h"
#include "Graphics/Core/View.h"
#include "Graphics/Particles/ParticleEmitterCPU.h"
#include "Math/Box.h"
#include "Math/Geometry.h"
#include "Scene/Transform.h"
#include "Scene/Project.h"
#include "Physics/PhysicsWorld.h"
#include "Profiling/Profiling.h"
#include "UI/UISystem.h"
#include "Core/Asset.h"
#include "Core/ThingRef.h"

#include "Common/Model/Model.h"
#include <Core/Guid.h>
#include <memory>
#include <span>
#include <string>
#include <string_view>

DECLARE_MEMORY_PROFILING_COUNTER(MemoryCounter_SceneTextures);
DECLARE_MEMORY_PROFILING_COUNTER(MemoryCounter_SceneMeshes);
DECLARE_MEMORY_PROFILING_COUNTER(MemoryCounter_SceneBLAS);
DECLARE_MEMORY_PROFILING_COUNTER(MemoryCounter_SceneTLAS);

DECLARE_CPU_PROFILING_COUNTER(CpuCounter_SceneTransformUpdate);
DECLARE_CPU_PROFILING_COUNTER(CpuCounter_ScenePhysicsUpdate);

namespace Columbus
{

	struct AThing;
	struct ALevelThing;
	using HStableThingId = TStableSparseArray<AThing*>::Handle;

	struct EngineWorld;

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Thing folders

	// The editor groups things into folders by name: "Lighting/Ceiling/Lamp 3" is "Lamp 3" in the
	// folder "Lighting/Ceiling". Folders exist only in names (and in HLevel::Folders while empty);
	// nothing at runtime looks a thing up by name. Reading a name is tolerant: spaces around a
	// segment and empty segments ("A//B", "/A") are ignored.

	// The folder path of a thing name, normalised; empty at the root.
	std::string GetThingFolder(std::string_view Name);
	// The last segment of a thing name, trimmed.
	std::string GetThingShortName(std::string_view Name);
	// A normalised path or name: segments trimmed, empty ones dropped.
	std::string NormaliseThingPath(std::string_view Path);
	// Folder + "/" + short name, or the short name at the root.
	std::string JoinThingPath(std::string_view Folder, std::string_view ShortName);
	// Whether Path is Folder or inside it (both normalised); everything is inside the root "".
	bool IsThingPathInFolder(std::string_view Path, std::string_view Folder);

	// Holds what OnPrepareAsync made until OnCreate takes it. A copy of the thing starts without it.
	template <typename T>
	struct TPrepared
	{
		std::shared_ptr<T> Value;

		TPrepared() = default;
		TPrepared(const TPrepared&) {}
		TPrepared& operator=(const TPrepared&) { Value = nullptr; return *this; }

		std::shared_ptr<T> Take() { return std::move(Value); }
	};

	struct AThing
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AThing);
	public:
		// Common data definition

		Transform Trans;
		Transform TransGlobal;

		EngineWorld* World = nullptr;

		std::string Name;
		HGuid Guid;

		// Hierarchy: Trans is relative to Parent. Change it with EngineWorld::SetThingParent, which
		// keeps both sides in step. A level saves each thing's parent GUID ("1_Parent"), never
		// the children, which loading rebuilds in level order.
		AThing* Parent = nullptr;
		std::vector<AThing*> Children;

		bool bTransformDirty = true;
		bool bRenderStateDirty = false;
		HStableThingId StableId;

		bool bNeedsTicking = false;
		bool bNeedsPostPhysicsTicking = false;
		bool bPrepared = false; // OnPrepareAsync has run, for the next OnCreate
		bool bPhysicsEnabled = true; // see SetPhysicsEnabled
		bool bTransientThing = false; // TODO: remove that - it's a hack to not save transient things in the level
		bool bPart   = false; // of a level that is a part of the world (HLevel::bPart): not saved with the world's own
		bool bLocked = false; // in the editor: a script makes it, so it can be looked at and not changed
		bool IsEditable() const { return !bTransientThing && !bLocked; }

	public:
		virtual ~AThing() {}

		// Common functional definition

		// The name without its folder.
		std::string GetShortName() const { return GetThingShortName(Name); }

		// Sets Trans so that the thing ends up there; also marks its render state dirty.
		void SetWorldTransform(const Transform& WorldTransform);
		const Transform& GetWorldTransform();
		bool IsOwnedByNestedLevel() const;
		// Whether Ancestor is above the thing (its parent, or that one's, and so on).
		bool IsChildOf(const AThing* Ancestor) const;
		// Call after changing Trans directly: the world transforms of the thing and all below it are
		// recomputed when next asked for.
		void MarkTransformDirty();

		virtual void OnLoad();

		// The part of creating a thing that touches nothing but the thing: what takes long and needs
		// no one else. It may run on a worker, next to other things', well before OnCreate, and the
		// thing may be dropped in between. Call Super first.
		//
		// Allowed: the thing's own fields, and reading and referring to its loaded assets (copying an
		// AssetRef). Not: loading assets, other things (its parent and children too, so no world
		// transform), what the World has, CVars, sounds, the GPU. That goes into OnCreate.
		//
		// Keep what it makes in a TPrepared, which OnCreate takes. The constructor and copying (prefab
		// things are copies) run on workers too, under the same rules.
		virtual void OnPrepareAsync() {}

		// Main thread: puts the thing into the world. Prepares it first if that hasn't been done, in
		// AThing's: call Super before using what is prepared.
		virtual void OnCreate();
		virtual void OnDestroy() { AssetSystem::Get().UnsubscribeAllOwnedBy(this); }

		virtual void OnTick(float DeltaTime) {}
		virtual void OnPostPhysics() {}

		virtual void OnUpdateRenderState();

		virtual void OnUiPropertyChange();

		// Off: the thing is there without its bodies, neither collided with nor hit by rays, such as
		// something only seen from far away. It keeps them ready, so turning it on is quick. Before it
		// is created or after.
		virtual void SetPhysicsEnabled(bool bEnabled) { bPhysicsEnabled = bEnabled; }

		// The place it was saved in is elsewhere in this world, by Offset: for things not created yet, of
		// a level loaded with HLevelLoad::Offset. Moves things at the top level (others follow their
		// parent) and whatever else is in world coordinates.
		virtual void OnOffset(const Vector3& Offset);

	private:
		void UpdateWorldTransform();
	};

	struct AVolume : public AThing
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AVolume);
		using Super = AThing;

		Vector4 DebugColour = Vector4(1, 0, 0, 0.3f);
	public:
		bool ContainsPoint(const Vector3& Point) const;

	protected:
		// 1 inside the box (or everywhere with bInfinite), fading to 0 at BlendRadius outside it.
		float ComputeBoxBlendFactor(const Vector3& Point, bool bInfinite, float BlendRadius) const;
	};

	struct AEffectVolume : public AVolume
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AEffectVolume);
		using Super = AVolume;

	public:
		bool bInfiniteExtent = false;
		float Priority       = 0.0f;
		float BlendWeight    = 1.0f;
		float BlendRadius    = 5.0f;

		HEffectsSettings EffectsSettings;

	public:
		AEffectVolume()
		{
			DebugColour = Vector4(0, 1, 0, 0.3f);
		}

		float ComputeBlendFactor(const Vector3& Point) const;
	};

	// The reverb of a place, for the listener inside it. Volumes blend in order of Priority (a room
	// inside a hall: the room's is higher), each over its BlendRadius outside the box; outside
	// them all there is no reverb, unless an infinite one sets a default (outdoors).
	struct AReverbVolume : public AVolume
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AReverbVolume);
		using Super = AVolume;

	public:
		bool  bInfiniteExtent = false;
		float Priority        = 0.0f;
		float BlendRadius     = 2.0f;

		HAudioReverbSettings Reverb = { .Level = 0.3f, .Size = 0.5f, .Damping = 0.5f, .Width = 1.0f };

	public:
		AReverbVolume()
		{
			DebugColour = Vector4(0.95f, 0.55f, 0.25f, 0.25f);
		}

		float ComputeBlendFactor(const Vector3& Point) const { return ComputeBoxBlendFactor(Point, bInfiniteExtent, BlendRadius); }
	};

	struct AIrradianceVolume : public AVolume
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AIrradianceVolume);
		using Super = AVolume;

		int ProbeCountX = 16;
		int ProbeCountY = 16;
		int ProbeCountZ = 16;
		int RaysPerProbe = 2048;
		int Bounces = 5;
		float Intensity = 1.0f;
		float NormalBias = 0.2f;
		float BlendDistance = 0.0f;
		float Priority = 0.0f;

		HStableIrradianceVolumeId IrradianceVolumeHandle;

	public:
		AIrradianceVolume();

		virtual void OnCreate() override;
		virtual void OnDestroy() override;
		virtual void OnUpdateRenderState() override;
		virtual void OnUiPropertyChange() override;
	};

	struct AReflectionCaptureBox : public AVolume
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AReflectionCaptureBox);
		using Super = AVolume;

		int Resolution = 128;
		int SamplesPerTexel = 2048;
		int Bounces = 5;
		float Intensity = 1.0f;
		float BlendDistance = 0.0f;
		float Priority = 0.0f;

		HStableReflectionCaptureId ReflectionCaptureHandle;

	public:
		AReflectionCaptureBox();

		virtual void OnCreate() override;
		virtual void OnDestroy() override;
		virtual void OnUpdateRenderState() override;
		virtual void OnUiPropertyChange() override;
	};

	// One kind of foliage a volume places, e.g. a grass clump. Rules only for now (no painting).
	struct HFoliageLayer
	{
		AssetRef<Mesh2> Mesh;
		bool  Enabled  = true;
		float Density  = 8.0f;  // clumps per square metre, before r.Foliage.Density
		float ScaleMin = 0.8f;
		float ScaleMax = 1.2f;
		float MaxSlope = 35.0f; // degrees from the volume's up; steeper ground grows none
		float AlignToGround = 0.0f; // 0 upright along the volume's up, 1 along the ground normal
		float FadeStart = 30.0f; // metres: thins out from here...
		float FadeEnd   = 50.0f; // ...to none
	};

	// Places foliage layers over the ground inside its box, at runtime. The box's local Y is up; its top
	// and bottom bound the heights the capture sees (precision: box height / 65536).
	struct AFoliageVolume : public AVolume
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AFoliageVolume);
		using Super = AVolume;

		float TexelSize = 0.5f; // metres per height map texel, horizontally
		std::vector<HFoliageLayer> Layers;

		// Written by the ground capture (FoliageCaptureSystem)
		AssetRef<HFoliageHeightmap> Heightmap;

		HStableFoliageVolumeId FoliageVolumeHandle;
		bool bHeightmapReloaded = false; // upload it again: a reload may reuse the old one's address
		Vector3 HeightmapOffset; // the map was captured in a level that is this far away now

	public:
		AFoliageVolume();

		virtual void OnCreate() override;
		virtual void OnDestroy() override;
		virtual void OnUpdateRenderState() override;
		virtual void OnUiPropertyChange() override;
		virtual void OnOffset(const Vector3& Offset) override;

		// Height map texels along local X and Z for the current scale and TexelSize
		iVector2 GetHeightmapSize();
	};

	// Fog in a box or a ball, on top of the level's or instead of it: mist over a pond, dust in a hall, a cab without
	// any. It also sets how much of the sky fog in it sees, its own and the level's: a tunnel's none. Only drawn where the level's fog is on (HVolumetricFogSettings)
	struct AFogVolume : public AVolume
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AFogVolume);
		using Super = AVolume;

		EFogVolumeShape Shape = EFogVolumeShape::Box;

		float   Density       = 0.05f; // extinction per metre
		Vector3 Colour        = Vector3(0.95f, 0.97f, 1.0f);
		float   Softness      = 0.5f;
		float   HeightFalloff = 0.0f;
		float   ReplaceOther  = 0.0f;
		int     Priority      = 0;

		float   SkyLight      = 1.0f; // times the level's
		float   Ambient       = 0.0f; // light from all around, added
		Vector3 AmbientColour = Vector3(1.0f, 1.0f, 1.0f);

		float NoiseAmount = 0.6f;
		float NoiseSize   = 4.0f;
		float Churn       = 0.2f;
		float WindAmount  = 0.3f;

		HStableFogVolumeId FogVolumeHandle;

	public:
		AFogVolume();

		virtual void OnCreate() override;
		virtual void OnDestroy() override;
		virtual void OnUpdateRenderState() override;
	};

	struct ALight : public AThing
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(ALight);
		using Super = AThing;

	protected:
		HStableLightId LightHandle;
	public:
		LightType Type = LightType::Point;

		// common
		Vector3 Colour = Vector3(1, 1, 1);
		float Energy = 1.0f;
		float Range = 10.0f;
		float SourceRadius = 0.0f;
		bool  Shadows = false;
		ELightBakeMode BakeMode = ELightBakeMode::Mixed;

		// Shadows defaults preserve existing levels' ray-traced rendering.
		bool  RayTracedShadows   = true;
		int   ShadowResolution   = 1024;
		float ShadowDepthBias    = 0.0001f;
		float ShadowNormalBias   = 0.01f;
		float ShadowSlopeBias    = 2.0f;
		float ShadowFilterRadius = 1.0f;
		float ShadowNearPlane    = 0.02f;
		float ShadowDistance     = 100.0f;
		int   ShadowCascadeCount = 4;
		float ShadowSplitLambda  = 0.6f;
		float ShadowCascadeBlend = 0.1f;
		float ShadowConeAngle    = 150.0f;

		// Screen space contact shadows, for lights without ray traced shadows (those already have
		// contact detail). At most one directional light gets them, see ContactShadows.cpp.
		bool  ContactShadows      = false;
		float ContactShadowLength = 0.2f; // world units

		bool  AffectVolumetricFog = true;
		float VolumetricIntensity = 1.0f;

		// spot
		float InnerAngle = 40.0f;
		float OuterAngle = 70.0f;

		// area
		Vector2 Size = Vector2(1, 1);
		bool    TwoSided = false;

		// line
		float Length = 1.0f;

	public:
		virtual void OnCreate() override;
		virtual void OnDestroy() override;
		virtual void OnUpdateRenderState() override;
	};

	// Decal layers: a decal applies where the mesh instance receives one of the layers it projects
	// onto, so road marks (World) stay off the truck (Vehicle) and its dirt (Vehicle) off the road.
	// 8 layers, named by the project (EngineProject::DecalLayers); layer 0 is World by default.
	struct HDecalLayers
	{
		static constexpr u32 Count = 8;
		static constexpr u32 World = 1u << 0;

		u32 Mask = World;
	};

	// The 8 layer names, empty for unnamed ones
	const std::vector<std::string>& GetDecalLayerNames();

	// Projects a material along its local Y through its box (the unit cube scaled by the transform),
	// blended over the surfaces it covers by the material's decal channel strengths
	// (MaterialDecalSettings). Decals blend in sort order; equal ones in the scene's order.
	struct ADecal : public AThing
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(ADecal);
		using Super = AThing;
	public:
		HStableDecalId DecalHandle;

		AssetRef<Material> DecalMaterial;
		int   SortOrder      = 0;     // higher blends over lower
		float Opacity        = 1.0f;
		// Fades out where the surface turns away from the projection, so the decal does not stretch
		// down the sides it hits: full below the start angle, gone past the end (degrees between the
		// surface normal and the decal's up axis)
		float FadeAngleStart = 60.0f;
		float FadeAngleEnd   = 80.0f;
		HDecalLayers Layers;
	public:
		virtual void OnCreate() override;
		virtual void OnDestroy() override;
		virtual void OnUpdateRenderState() override;
	};

	enum class EShadowCastingOverride : u32
	{
		UseMesh = 0, // Mesh2::CastShadows
		On      = 1,
		Off     = 2,
	};

	struct AMeshInstance : public AThing
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AMesh);
		using Super = AThing;

	protected:
		HStableMeshInstanceId MeshInstance;
		std::vector<HGPUMaterial> MaterialIds;
		std::vector<Matrix> SkinMatrices;
		std::vector<float> MorphWeights;

		Rigidbody* EditorRigidbody = nullptr; // used for picking objects

		struct HPreparedBodies
		{
			const Mesh2* Mesh = nullptr; // what they were made for
			Rigidbody*   Body = nullptr;
			Rigidbody*   EditorBody = nullptr;

			HPreparedBodies() = default;
			HPreparedBodies(const HPreparedBodies&) = delete;
			~HPreparedBodies(); // those nobody took
		};
		TPrepared<HPreparedBodies> Prepared;

		Rigidbody* MakePhysicsBody();
		void       AddPhysicsBody(Rigidbody* Body); // as PhysicsBody; none for null
		void       MakeBodies(); // Prepared
		void       AddBodies(std::shared_ptr<HPreparedBodies> Bodies);

		Mesh2* DrawnMesh = nullptr; // that MeshInstance was made with
		void AddToScene(); // MeshInstance, in place of the one before

		// Runtime lightmap placement from a layout or baked data (not serialised); reapplied
		// whenever the GPU instance is recreated.
		int     LightmapAtlas = -1;
		int     LightmapAtlasSize = 0;
		Vector4 LightmapScaleOffset = Vector4(0.0f);

	public:

		Rigidbody* PhysicsBody = nullptr;

		AssetRef<Mesh2> Mesh;
		std::vector<AssetRef<Material>> Materials;

		// Static geometry that receives a lightmap. Needs lightmap UVs on the mesh.
		bool  Lightmapped = false;
		// Texel density multiplier on top of the level's texels per metre and the mesh's scale.
		float LightmapScale = 1.0f;

		// Overrides the mesh's CastShadows: into raster shadow maps and onto ray traced shadow rays.
		// Screen space contact shadows and lightmap bakes ignore it; the mesh stays visible to other rays.
		EShadowCastingOverride ShadowCasting = EShadowCastingOverride::UseMesh;

		// Off: only the shadow it casts is seen, raster and ray traced; the camera, reflections and
		// bounced light don't see the mesh. For shadow proxies.
		bool VisibleInMainView = true;

		// The decal layers it receives, none for no decals (characters, vehicles: their own layer)
		HDecalLayers ReceiveDecals;

	public:
		HStableMeshInstanceId GetMeshInstanceHandle() const { return MeshInstance; }

		virtual bool  IsSolid() const      { return true; } // off: nothing collides with it, it is only picked in the editor
		virtual float GetWaterFlow() const { return 0; }
		virtual Mesh2* GetDrawnMesh() { return Mesh.Get(); } // and traced; Mesh is what is picked and collides
		virtual u32   GetWaterExtent() const { return 0; } // GPUSceneMesh::WaterExtent
		virtual bool  IsOcean() const      { return false; }
		virtual u64   GetWaterMap() const  { return 0; } // GPUSceneMesh::WaterMap

		bool ResolveCastShadows() const
		{
			return ShadowCasting == EShadowCastingOverride::UseMesh ? Mesh.Get()->CastShadows : ShadowCasting == EShadowCastingOverride::On;
		}

		// Atlas -1 removes the lightmap.
		void SetLightmapPlacement(int Atlas, int AtlasSize, const Vector4& ScaleOffset);
		int GetLightmapAtlas() const { return LightmapAtlas; }

		void CreatePhysicsState();
		void SetPose(const SkeletonPose& Pose);
		void SetMorphs(std::span<const float> Weights);
		void SetMorphWeight(int MorphIndex, float Weight);

		virtual void OnPostPhysics() override;

		virtual void SetPhysicsEnabled(bool bEnabled) override;

		virtual void OnPrepareAsync() override;
		virtual void OnCreate() override;
		virtual void OnDestroy() override;
		virtual void OnUpdateRenderState() override;
	};

	// Water: a river, lake, pool or sea drawn over its bed. The mesh is the surface at rest, about
	// level; without one it is a square of 10 m, scaled by the thing. What it looks like is the
	// material's (Material::Water), how it moves is the wind's (AWind) and FlowSpeed's.
	struct AWater : public AMeshInstance
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AWater);
		using Super = AMeshInstance;
	public:
		// Mesh is the authored surface; water that flows is drawn as the mesh that the bake shapes from it (WaterMap.h)

		// A material in the Water mode; none for the mesh's own, or the default water
		AssetRef<Material> WaterMaterial;

		float FlowSpeed = 0; // m/s, along the mesh's U: lay the UVs so that U runs downstream

		// Open sea: its surface really moves, with waves metres high and whitecaps. The mesh, flat and
		// level, isn't drawn then: it only says how high the water is and how far it goes, all of the
		// rectangle around it. See HOceanGrid. Lakes and ponds are drawn as their mesh, rivers as ShapedMesh.
		bool Ocean = false;

		// Which of the wind's waves it can have. Near the shores its map knows better, where it is baked
		float OpenDistance = 500; // metres the wind blows over it
		float Depth        = 5;   // metres

		// The shores, see WaterMap.h
		float MapTexelSize = 0; // metres of its map's texels; 0: 2 for an ocean, else 0.5
		AssetRef<HWaterMap> Map; // written by Bake Water (WaterBakeSystem)

		// How far the shaped mesh may be off, metres: a larger one has fewer triangles
		float ShapeDetail = 0.03f;
		AssetRef<Mesh2> ShapedMesh; // written by Bake Water too, for water with a FlowSpeed

	private:
		void PickMaterials();
	public:
		float GetMapTexelSize() const;
		float GetShapeDetail() const;
		// It hasn't been turned or scaled since its map was baked, which would be wrong then
		bool  IsMapInPlace() const;

		virtual bool  IsSolid() const override      { return false; }
		virtual float GetWaterFlow() const override { return FlowSpeed; }
		virtual Mesh2* GetDrawnMesh() override;
		virtual u32   GetWaterExtent() const override;
		virtual bool  IsOcean() const override      { return Ocean; }
		virtual u64   GetWaterMap() const override;

		virtual void OnLoad() override;
		virtual void OnPrepareAsync() override;
		virtual void OnUpdateRenderState() override;
	};

	// The world's wind (GPUScene::Wind), blowing along the thing's X axis, level. One per world: of
	// several the last to change counts. Water makes its waves from it.
	struct AWind : public AThing
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AWind);
		using Super = AThing;
	public:
		float Speed = 4.0f; // m/s: 2 a light breeze, 5 a gentle one, 10 fresh, 20 a gale
		float Gusts = 0.4f; // how far gusts take the speed up and down
		float Swell = 0.7f; // metres: long waves from far away, on open sea only

		Vector3 GetDirection() const; // level, normalised
	public:
		virtual void OnDestroy() override;
		virtual void OnUpdateRenderState() override;
	};

	struct AParticleSystem : public AThing
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AParticleSystem);
		using Super = AThing;

	public:
		AssetRef<HParticleEmitterSettings> ParticleAsset;
		HParticleEmitterInstanceCPU*       ParticleInstance = nullptr;

		HStableParticlesId ParticleRenderHandle;

	public:
		AParticleSystem();

		virtual void OnCreate() override;
		virtual void OnDestroy() override;
		virtual void OnTick(float DeltaTime) override;
		virtual void OnUpdateRenderState() override;
		virtual void OnUiPropertyChange() override;
	};

	// One kind of things in a world made of tiles (Scene/WorldTiles.h)
	struct HWorldTileLayer
	{
		std::string Name; // also its folder

		float TileSize        = 512.0f;  // m; changing it means moving things between files: --cli world retile
		float VisibleDistance = 2000.0f; // m from the viewer to the tile
		float PhysicsDistance = 300.0f;  // things have bodies this near; 0: never
	};

	struct HLevel
	{
		EngineWorld* World = nullptr;

		AssetRef<HLevelLightingData> LightingData;
		HLightmapSettings Lightmaps;
		ALevelThing* InstanceTemplate = nullptr;
		std::vector<AThing*> Things;

		// Folders of the Things panel (see GetThingFolder). Folders are their things' names; this
		// keeps the ones made in the editor, so that they last while empty.
		std::vector<std::string> Folders;
		// The folders open in the Things panel. Editor view state: saved with the level, but not
		// an undo step or an unsaved change.
		// TODO: move to the per-user editor state once there is one; it is not level data.
		std::vector<std::string> OpenFolders;

		// The rest of the level is in tiles around it (Scene/WorldTiles.h). Usually empty, and then not saved.
		std::vector<HWorldTileLayer> TileLayers;
		// Of a copy the editor plays: the path of the level whose tiles these are. Those that were changed
		// are in the copy's own tile folder.
		std::string TilesOf;

		// Of a level in a world, not saved
		std::vector<HStableThingId> ThingIds; // what AddLevel added; the world may have deleted some since
		bool bPhysics = true; // of its things, see EngineWorld::SetLevelPhysics
		bool bPart    = false; // one of several that make up the world: things it refers to may not be there

		~HLevel();
	};

	void WriteWorldTileLayers(const std::vector<HWorldTileLayer>& Layers, nlohmann::json& LevelJson);
	std::vector<HWorldTileLayer> ReadWorldTileLayers(nlohmann::json& LevelJson);

	// Writes a level file: Metadata's saved fields (with its instance template) and the things, each
	// with its parent link. Shared by saving a world and by importing a level.
	bool SaveLevelFile(const char* Path, const HLevel& Metadata, const std::vector<AThing*>& Things);

	// A level loading in the background:
	//
	//   std::shared_ptr<HLevelLoad> Load = World.LoadLevelAsync("Levels/Street.clvl");
	//   ... every frame: Load->GetProgress() for a loading screen, or nothing while playing on ...
	//   if (Load->IsReady())
	//   {
	//       World.ClearWorld();               // if it replaces what is there
	//       Level = World.ApplyLevel(*Load);  // its things enter the world, now
	//   }
	//
	// The file is read and parsed off the main thread, then every asset the level needs loads (prefabs
	// and theirs too), then its things are made, some each frame, and prepared by the workers
	// (AThing::OnPrepareAsync): EngineWorld::EndFrame takes the main thread's part. Nothing of it is in the world until it is applied. Letting go of it cancels it;
	// that has to be before the world goes.
	struct HLevelLoad
	{
		enum class EStage { File, Assets, Things, Prepare, Ready, Failed, Applied };

		// Milliseconds a frame the main thread may spend on loading while this loads, if more than the
		// CVar assets.MainBudget: more behind a loading screen than while playing.
		double MainBudget = 0.0;

		const std::string Path;

		// How the level comes into the world. Set right after asking for it.
		Vector3 Offset;           // added to where its things are
		bool    bPhysics = true;  // HLevel::bPhysics
		bool    bPart    = false; // HLevel::bPart

		EStage GetStage() const { return Stage; }
		bool   IsReady() const { return Stage == EStage::Ready; }
		bool   HasFailed() const { return Stage == EStage::Failed; } // logged
		float  GetProgress() const; // 0 to 1 (ready), never going back

		HLevelLoad(EngineWorld& World, const std::string& Path, EIOPriority Priority);
		~HLevelLoad();
		HLevelLoad(const HLevelLoad&) = delete;
		HLevelLoad& operator=(const HLevelLoad&) = delete;

	private:
		friend struct EngineWorld;
		struct HFile; // shared with the task that reads it

		void    Update(AssetTime End); // main thread: as far as it goes until about End
		HLevel* Take();                // waits until it's ready; null if it failed
		void    Cancel();

		EngineWorld&           World;
		const EIOPriority      Priority;
		EStage                 Stage = EStage::File;
		HIORequest             Request;
		HTask                  Task;
		std::shared_ptr<HFile> File;
		size_t                 LoadedAssets = 0; // of its references, the first ones that are done
	};

	struct ALevelThing : public AThing
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(ALevelThing);
		using Super = AThing;

	public:
		AssetRef<HLevel> LevelAsset;
		HLevel* LevelCopy = nullptr;

		// Last level asset path instantiated into LevelCopy; used to detect editor asset-reference changes.
		std::string PreviousAssetPath;

	protected:
		// The copy of the prefab's things, prepared as well
		struct HPreparedLevel
		{
			const HLevel* Source = nullptr; // the prefab it is of
			HLevel*       Copy = nullptr;

			HPreparedLevel() = default;
			HPreparedLevel(const HPreparedLevel&) = delete;
			~HPreparedLevel(); // if nobody took it
		};
		TPrepared<HPreparedLevel> Prepared;

	public:
		virtual void OnLoad() override;
		virtual void SetPhysicsEnabled(bool bEnabled) override;

		virtual void OnPrepareAsync() override;
		virtual void OnCreate() override;
		virtual void OnDestroy() override;

		virtual void OnUiPropertyChange() override;
	};

	struct HWorldIntersectionResult
	{
		bool  bHasIntersection = false;
		float IntersectionFraction = 1.0f; // 0-1 along the distance of the cast

		AThing* HitThing = nullptr;
		const btCollisionObject* HitBody = nullptr; // tells apart bodies of one thing
		Vector3 IntersectionPoint;
		Vector3 IntersectionNormal;
	};

	enum class EWorldType
	{
		Game,
		Editor,
	};

	struct EngineWorld
	{
		// levels, things
		TStableSparseArray<AThing*> AllThings;
		std::unordered_map<u64, HStableThingId> ThingGuidToId; // for fast lookup by guid

		// systems
		AssetSystem& Assets;
		LightingBakeSystem LightingBake; // lightmap layout and the lighting bake in progress
		FoliageCaptureSystem FoliageCapture; // foliage volume ground capture in progress
		WaterBakeSystem WaterBake; // water map bake in progress
		AudioSystem Audio;
		AudioOcclusion AudioOcclusionPass; // muffles sounds behind what blocks sound, each frame (EndFrame)
		PhysicsWorld Physics;
		UISystem UI;

		// rendering
		SPtr<DeviceVulkan> Device;
		SPtr<GPUScene> SceneGPU;
		RenderView MainView;

		EWorldType WorldType = EWorldType::Editor;

	private:
		std::vector<AEffectVolume*> EffectVolumes;
		std::vector<AReverbVolume*> ReverbVolumes;

		void TrackVolume(AThing* Thing);
		void UntrackVolume(AThing* Thing);
		HAudioReverbSettings ComputeListenerReverb(const Vector3& Point);

	public:
		EngineWorld(SPtr<DeviceVulkan> Device, bool EnableAudioPlayback = true);
	public:
		// functions
		HLevel* LoadLevelCLVL(const char* Path); // now, not yet added to the world (AddLevel)

		// The same in the background, see HLevelLoad. Paths as for LoadLevelCLVL.
		std::shared_ptr<HLevelLoad> LoadLevelAsync(const std::string& Path, EIOPriority Priority = EIOPriority::Load);
		// Adds the loaded level to the world (AddLevel), once. If it isn't ready, waits. Null when it
		// couldn't be loaded. The caller owns the level, whose things belong to the world.
		HLevel* ApplyLevel(HLevelLoad& Load);
		// The main thread's part of the assets and levels loading in the background. EndFrame does it;
		// for loops that don't run the world.
		void UpdateLoading();

		// A level from the text SaveWorldLevelToString or a .clvl file holds, not yet added to the
		// world. Path (optional) finds its default lighting data and names it in messages.
		HLevel* LoadLevelFromString(const std::string& Text, const char* Path = nullptr);
		ALevelThing* AddLevelInstance(AssetRef<HLevel> LevelAsset);

		// Sends the material's current data to GPUResources (UpdateMaterial); call after editing it.
		void RefreshMaterial(Material* MaterialAsset);

		// TODO: move into GPUResources once meshes get a shared table (LOD/cluster streaming)
		void BuildMeshRuntimeResources(Mesh2* MeshAsset, const std::string& AssetDebugName = {});
		void UploadMeshRuntimeResources(Mesh2* MeshAsset, const std::string& AssetDebugName); // of a new mesh, after PrepareMeshRuntimeData
		void DestroyMeshRuntimeResources(Mesh2* MeshAsset);

		void ClearWorld();
		void SaveWorldLevel(const char* Path, AssetRef<HLevelLightingData> LightingData = {}, const HLevel* SourceMetadata = nullptr);
		// What SaveWorldLevel writes, as text.
		std::string SaveWorldLevelToString(AssetRef<HLevelLightingData> LightingData = {}, const HLevel* SourceMetadata = nullptr);
		// The things a level saves: all but transient ones (prefab children).
		std::vector<AThing*> GetSavedThings();

		// Replaces every thing with the level in LevelText (SaveWorldLevelToString), with the world
		// becoming Type first: things are created anew as game or editor things (physics, constraints).
		// Assets loaded before stay loaded (HAssetKeepAlive). Thing GUIDs are the saved ones; stable
		// ids are new. The caller owns the returned level, whose things belong to the world. Play In
		// Editor swaps the editor's level for the game's and back this way.
		HLevel* ReloadLevel(const std::string& LevelText, EWorldType Type, const char* Path = nullptr);

		// Attaches Thing to NewParent, or detaches it to the top level for null, keeping both sides'
		// Parent and Children in step. bKeepWorldTransform: it stays where it is (Trans is recomputed);
		// otherwise it keeps Trans and moves with its new parent. Its render state is marked dirty.
		// False, with an error, when NewParent is Thing or below it, or in another world. Any thing can
		// be attached at runtime; the editor keeps prefab children's structure as their prefab has it.
		bool SetThingParent(AThing* Thing, AThing* NewParent, bool bKeepWorldTransform = true);

		void AddLevel(HLevel* Level);
		// AThing::OnPrepareAsync for those that need it, on the workers and here; any thread
		static void PrepareThings(std::span<AThing* const> Things);
		// Takes a level out of the world: deletes the things AddLevel added and everything attached to
		// them. Other things' references to them become empty.
		void RemoveLevel(HLevel& Level);
		// AThing::SetPhysicsEnabled for all of a level's things
		void SetLevelPhysics(HLevel& Level, bool bEnabled);

		void ResolveThingThingReferences(AThing* Thing);

		// Re-points every saved thing's references (but a prefab instance's own) at the things now registered under their GUIDs,
		// null when the target is gone (after deleting or recreating things). Prefab instances and
		// their children keep the references remapped when they were instantiated.
		void RefreshThingReferences();

		// One thing as a level saves it, as JSON text: a prefab instance only saves its ALevelThing
		// part (placement), the rest comes from the prefab's template when it is loaded.
		std::string SerialiseThing(AThing* Thing) const;

		// Creates a thing from SerialiseThing output the way level loading does, prefab instances
		// rebuilt from their template. Not added to the world. Null, with an error, for invalid text.
		AThing* DeserialiseThing(const std::string& Text);

		// As DeserialiseThing, for pasting and duplicating: the thing gets NewGuid, and references to
		// things in GuidRemap (original GUID to copy GUID) point at those copies. Not added to the world.
		AThing* DeserialiseThingCopy(const std::string& Text, HGuid NewGuid, const std::unordered_map<u64, u64>& GuidRemap);

		// The parent GUID that SerialiseThing output holds; 0 for a thing at the top level. Deserialising
		// does not attach a thing: its parent may not exist yet. Attach it once it does (SetThingParent).
		static u64 GetSerialisedThingParent(const std::string& Text);

		// Lighting
		void ApplyLevelLightingData(AssetRef<HLevelLightingData> LightingData);

		// Runs a lighting bake to completion, for tools without a frame loop: each step is a
		// frame of its own (BeginFrame, a graph with the scene upload and the bake's passes,
		// EndFrame), as the editor runs it. False (with the reason) if it failed or did not start.
		bool BakeLighting(const HLightingBakeRequest& Request, std::string* OutError = nullptr);

		// Captures a foliage volume's ground now, rendering its own frame (for tools; the editor queues
		// FoliageCapture.Request instead). False with the reason on failure.
		bool CaptureFoliageGround(AFoliageVolume& Volume, const std::string& LevelPath, std::string* OutError = nullptr);

		// The same for the map of a water (the editor queues WaterBake.Request), as many frames as it takes
		bool BakeWaterMap(AWater& Water, const std::string& LevelPath, std::string* OutError = nullptr);

		AssetRef<Mesh2> LoadMesh(const Model& MeshModel, const std::string& AssetName);
		AssetRef<Mesh2> LoadMesh(std::span<CPUMeshResource> MeshPrimitives, const std::string& AssetName);

		HStableThingId AddThing(AThing* Thing, bool bResolveReferences = true, bool bCreate = true);
		void DeleteThing(HStableThingId ThingId);

		AThing* FindThingByGuid(u64 Guid);
		template <typename T>
		T* FindThingByGuid(u64 Guid) { return Reflection::Cast<T>(FindThingByGuid(Guid)); }

		// give the first found Thing of the type or nullptr if not found
		template <typename T>
		AThing* FindThingByType() { return FindThingByType(Reflection::FindStruct<T>()); }

		// give the first found Thing of the type or nullptr if not found
		AThing* FindThingByType(const Reflection::Struct* Type);

		// Rays find the bodies in any of the layers of CollisionMask (ECollisionLayer, the body's
		// Layers: what it is, not what it collides with).
		// The room a point is in, for audio: the reverb volume of the highest priority whose box has it
		// (bBoundedOnly: infinite ones left out). Null outside them all.
		const AReverbVolume* FindReverbVolumeAt(const Vector3& Point, bool bBoundedOnly = false) const;

		HWorldIntersectionResult CastRayClosestHit(const Geometry::Ray& Ray, float MaxDistance, int CollisionMask);
		HWorldIntersectionResult CastRayClosestHit(const Vector3& From, const Vector3& To, int CollisionMask);
		// Every body the ray passes into, nearest first: one hit per body, however many of its faces it crosses.
		void CastRayAllHits(const Vector3& From, const Vector3& To, u32 CollisionMask, std::vector<HWorldIntersectionResult>& OutHits);

		// will use MainView camera, screen coordinates must be in 0-1 range
		HWorldIntersectionResult CastCameraRayClosestHit(const Vector2& NormalisedScreenCoordinates, float MaxDistance, int CollisionMask);

		void BeginFrame();
		void Update(float DeltaTime);
		// Refresh camera-dependent effects without ticking things or stepping physics.
		void UpdateViewEffects();
		void UpdateTransforms();
		// Things' post-physics ticks, then UpdateRenderStates.
		void PostUpdate();
		// Brings the render state of things marked dirty up to date, without ticking anything.
		void UpdateRenderStates();
		void EndFrame();

		float GetGlobalTime() const { return GlobalTime; }

		void FreeResources();

		// Used by an AWater without its own
		AssetRef<Mesh2>    DefaultWaterMesh;
		AssetRef<Material> DefaultWaterMaterial;

		~EngineWorld()
		{
			CancelLevelLoads();
			ClearWorld();
			FreeResources();
		}

	private:
		friend struct ALevelThing;
		void AddLevelThings(HLevel* Level); // without bringing render states up to date

		std::vector<std::weak_ptr<HLevelLoad>> LevelLoads;
		void CancelLevelLoads();

		float GlobalTime     = 0.0f;
		float FrameDeltaTime = 0.0f; // the last Update's, for audio
	};

}

CREFLECT_DECLARE_ENUM(Columbus::EShadowCastingOverride, "D378DB52-CAC1-46CE-9EFD-D54E9D887546");
CREFLECT_DECLARE_STRUCT(Columbus::HWorldTileLayer, 1, "6C0E1B52-93D4-4C7F-8A1E-2D5B7F40C9A3");
CREFLECT_DECLARE_STRUCT(Columbus::HLevel, 3, "4112562B-4C50-47FD-B6F4-BAAC28FC4CE7");

CREFLECT_DECLARE_STRUCT_VIRTUAL(Columbus::AThing, 1, "1DE6D316-4F7F-4392-825A-63C77BFF8A85");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::AVolume, Columbus::AThing, 1, "EA5F80A9-684B-4F60-95A9-DBE4949B6268");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::AEffectVolume, Columbus::AVolume, 1, "1204F071-0B6D-451C-8497-57D78CCD1EF5");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::AReverbVolume, Columbus::AVolume, 1, "6572EFED-2E3D-430C-A061-B887DA0940A6");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::AIrradianceVolume, Columbus::AVolume, 1, "09B487F0-89E2-4A75-9B1D-B3F5BC05B2DB");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::AReflectionCaptureBox, Columbus::AVolume, 1, "703A6FA3-BB8C-4EAE-A6F9-A6F20C3B445F");
CREFLECT_DECLARE_STRUCT(Columbus::HFoliageLayer, 1, "DE76C513-1BB2-4051-A48A-8D3656896BB9");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::AFoliageVolume, Columbus::AVolume, 1, "5CE3209A-3478-4D46-8671-052A81AB85A1");
CREFLECT_DECLARE_ENUM(Columbus::EFogVolumeShape, "2E8C41B7-6D0A-4F93-B1C5-90F7A3D2684E");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::AFogVolume, Columbus::AVolume, 1, "8D5B7F12-3A9E-4C60-A7D4-1BE96C08F235");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::ALight, Columbus::AThing, 1, "51A293E0-F98F-47E0-948F-A1D839611B6F");
CREFLECT_DECLARE_STRUCT(Columbus::HDecalLayers, 1, "C3E1A7B9-2F64-4D0E-8B5A-71D9E6F0A2C4");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::ADecal, Columbus::AThing, 2, "A809BEA6-6318-4C85-95EE-34414AB36EBB");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::AMeshInstance, Columbus::AThing, 1, "ACE7499F-2693-4178-96EB-5D050B7BBD24");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::AWater, Columbus::AMeshInstance, 1, "7E2D9A64-1B3C-4F58-A0C7-6D94E1F3B825");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::AWind, Columbus::AThing, 1, "F41C6B08-52E9-4D7A-9B3E-08A7D5C2146F");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::ALevelThing, Columbus::AThing, 1, "CBF88292-8650-4764-ACFE-3C84AA6B072C");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::AParticleSystem, Columbus::AThing, 1, "FEBD331E-0CCE-47DA-B2F1-4A089EB60DE8");

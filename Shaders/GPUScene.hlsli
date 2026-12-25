#pragma once

#pragma pack_matrix(row_major)

#include "SkyCommon.hlsli"
#include "Common.hlsli"
#include "MaterialLayers.hlsli"
#include "MeshClusters.hlsli"

struct GPUViewCamera
{
	float4x4 ViewMatrix;
	float4x4 ProjectionMatrix;
	float4x4 ViewProjectionMatrix; // 192

	float4x4 InverseViewMatrix;
	float4x4 InverseProjectionMatrix;
	float4x4 InverseViewProjectionMatrix; // 384
	
	float4 CameraPosition;
	float4 CameraForward;
	float4 CameraUp;
	float4 CameraRight; // 448
	
	float2 Jittering; // 456
	
	int _pad[14]; // 512
};

// GPUFogCompact in GPUScene.h, for VolumetricFog/Fog.hlsli
struct GPUFog
{
	float4 AlbedoDensity; // of the height fog: rgb albedo, a extinction per metre at HeightOffset
	float  HeightFalloff;
	float  HeightOffset;
	float  TopVariation;
	float  Anisotropy;
	float  NoiseSize;
	float  NoiseAmount;
	float  ShadowStrength;
	float  SkyLight;
	float3 Travel;        // how far the wind has blown it, metres
	float  GlowStrength;
	float  Range;         // metres to the end of the grid
	float  SliceStart;    // see FogDistance
	float  SliceScale;
	float  AirHaze;
	int3   Grid;          // cells
	uint   Enabled;
	uint   VolumeCount;
	uint   LightCount;
	uint   Smooth;
	float  Churn;
	uint   SkyRays;       // how much sky fog sees is traced; 0: all of it is SkyLight
	uint   VolumesLit;    // some volume changes the light in it
	uint   SunSteps;      // through a volume towards the sun, 0: by its shape alone
	uint   _Pad;
};

// GPUCloudsCompact in GPUScene.h, for Clouds.hlsl and SkyRadiance
struct GPUClouds
{
	float  Coverage;
	float  Density;   // extinction per metre
	float  Bottom;    // metres
	float  Thickness;
	float  Size;      // metres across a cloud
	float  Detail;
	float  High;      // thin ice clouds
	float  Churn;     // metres their insides have moved against their shape
	float  ShadowStrength;
	float  ShadowRange; // metres the shadow's maps are wide
	float  MapHeight; // of the clouds over the camera
	float  MapBlend;  // from the older to the newer map
	float4 MapShift;  // how far the camera has moved past the clouds since the older map (xy) and the newer (zw)
	int    OlderMap;  // bindless, -1 without clouds
	int    NewerMap;
	int    OlderShadow;
	int    NewerShadow;
	float4 ShadowSlope;  // metres to the side for each up to the sun, for the older map (xy) and the newer (zw)
	float4 ShadowOffset; // the middle of the maps, where the way to the sun crosses height 0
};

struct GPUSceneStruct
{
	// view description
	GPUViewCamera CameraCur;
	GPUViewCamera CameraPrev;
	
    //SkySettings Sky;
	
	int2 RenderSize;
	int2 OutputSize;

	// scene description
    float4 SunDirection; // xyz - direction, w - unused
    float4 SkySHR; // sky SH2 red
    float4 SkySHG; // sky SH2 green
    float4 SkySHB; // sky SH2 blue
    float4 SkyAverage; // of the sky over the horizon, without the glow around the sun: what shade gets
	
	uint MeshesCount;
	uint MaterialsCount;
	uint TexturesCount;
	uint LightsCount;
	uint DecalsCount;
	
    uint DebugFlags; // unused, reserved for debug views
    uint TextureFeedbackFrame;      // texture streaming feedback, see WriteTextureFeedback
    uint TextureFeedbackAnisotropy; // 0: no feedback, else the scene sampler's anisotropy
	
    SkySettings Sky;
	GPUFog VolumetricFog;
	GPUClouds Clouds;

	// Foliage placed this frame, see GPUScene::LoadFoliageMesh; 0 without
	uint64_t FoliageInstances;  // GPUFoliageInstanceCompact, 32 bytes each
	uint64_t FoliagePrototypes; // GPUFoliagePrototype each

	// GPU-driven cluster draws of the view, see MeshClusters.hlsli
	uint64_t VisibleClusters; // uint2 per slot: mesh, cluster id
	uint64_t GeometryPool;    // GPUResources' geometry pool: every mesh, MeshClusters.hlsli

	float2 WindDirection; // HWind: x and z, m/s
	float  WindSpeed;
	float  WindGusts;
	float  Time; // seconds the world has run
	float  WindSwell; // metres high
	uint64_t OceanBuffer; // OceanBufferHeader (Water.hlsli) in the frames whose rays see the ocean's waves; 0: its flat mesh
	int  WaterNoiseTexture; // see WaterNoise in Water.hlsli
	uint _Pad0;
};

// A mesh index in cluster records and batches: of GPUSceneMeshes, or with this bit of the foliage
// instances placed this frame (Graphics/Foliage.h). See GPUScene::LoadSceneMesh.
#define MESH_INDEX_FOLIAGE_BIT 0x80000000u

// Matches GPUFoliagePrototypeCompact in GPUScene.h
struct GPUFoliagePrototype
{
	uint Geometry; // bytes into the geometry pool
	int  MaterialId;
	uint InstanceCapacity; // slots per draw
	uint FirstDraw;        // its instanced draws in the cluster draw arguments: one per LOD and cluster...
	uint FirstSlot;        // ...and their slots
};
#define FOLIAGE_PROTOTYPE_STRIDE 20

struct GPULight
{
	float4 Position;
	float4 Direction;
	float4 Color;
	uint   Type;
	float  Range;
	float  SourceRadius;
	float  VolumetricIntensity;
	uint   Flags;            // 64
	float2 SizeOrSpotAngles; // 76

	uint  ShadowResolution;
	uint  FirstShadowView;
	uint  ShadowViewCount;
	uint  RTShadowMaskIndex;
	float ShadowDepthBias;    // Reverse-Z receiver comparison bias.
	float ShadowNormalBias;   // World units.
	float ShadowSlopeBias;    // Raster slope-scaled depth bias.
	float ShadowFilterRadius; // Fixed PCF spacing in texels.
	float ShadowDistance;
	uint  ShadowCascadeCount;
	float ShadowSplitLambda;
	float ShadowCascadeBlend;
	float ShadowConeAngle;
	float ContactShadowLength; // world units, with GPULIGHT_FLAG_CONTACT_SHADOW // 128
	uint  _Pad0, _Pad1, _Pad2;
};


#define GPULIGHT_FLAG_TWOSIDED         1
#define GPULIGHT_FLAG_SHADOW           2
#define GPULIGHT_FLAG_RAYTRACED_SHADOW 4
#define GPULIGHT_FLAG_BAKE_MIXED       8  // indirect lighting is baked into lightmaps
#define GPULIGHT_FLAG_BAKE_BAKED       16 // direct and indirect lighting are baked into lightmaps
#define GPULIGHT_FLAG_CONTACT_SHADOW   32 // screen space contact shadows, see ContactShadows.cpp

// Ray tracing instance masks, see AccelerationStructureInstance::Mask. Shadow rays trace only this
// bit, which meshes with CastShadows off lack; every other ray leaves out what is only a shadow, and water unless it adds that.
#define RT_INSTANCE_MASK_SHADOW_CASTER 0x01 // shadow rays
#define RT_INSTANCE_MASK_WATER         0x02 // water surfaces, opaque to the rays that add it: reflections, the path tracer, reflection capture and water bakes
#define RT_INSTANCE_MASK_VISIBLE       0xFC // every other ray: not the shadow only instances

float3x3 AreaLightBasis(GPULight Light)
{
	float3x3 Basis = ComputeTangentsFromVector(normalize(Light.Direction.xyz));
	float    SinRoll;
	float    CosRoll;
	sincos(Light.Direction.w, SinRoll, CosRoll);
	return float3x3(CosRoll * Basis[0] + SinRoll * Basis[1], -SinRoll * Basis[0] + CosRoll * Basis[1], Basis[2]);
}

#define GPULIGHT_DIRECTIONAL 0
#define GPULIGHT_POINT 1
#define GPULIGHT_SPOT 2
#define GPULIGHT_RECTANGLE 3
#define GPULIGHT_DISC 4
#define GPULIGHT_LINE 5

#define GPUSCENE_MESH_FLAG_MOTION_VALID   1u
#define GPUSCENE_MESH_FLAG_DEFORMED       2u // skinned or morphed this frame: its header, vertices and clusters are its own, see GPUMeshDeform
#define GPUSCENE_MESH_FLAG_CAST_SHADOWS   4u
#define GPUSCENE_MESH_FLAG_SHADOW_ONLY    8u // not in the main view
#define GPUSCENE_MESH_OCEAN_SLOT_SHIFT    4u // 3 bits: OCEAN_SLOT in Water.hlsli
#define GPUSCENE_MESH_FLAG_MOVED          128u // since last frame, see GPUScene::LoadPreviousTransform
#define GPUSCENE_MESH_DECAL_LAYERS_SHIFT  8u // 8 bits: HDecalLayers received

// Of the 16 bit ids in records, 0xFFFF is none
int UnpackId(uint Value)
{
	Value &= 0xFFFF;
	return Value == 0xFFFF ? -1 : (int)Value;
}

float UnpackByte(uint Value, uint Index)
{
	return float((Value >> (Index * 8)) & 0xFF) / 255.0;
}

float3 UnpackBytes3(uint Value)
{
	return float3(Value & 0xFF, (Value >> 8) & 0xFF, (Value >> 16) & 0xFF) / 255.0;
}

// PackSharedExponent in GPUResources.cpp
float3 UnpackSharedExponent(uint Value)
{
	return float3(Value & 511, (Value >> 9) & 511, (Value >> 18) & 511) * exp2(float(Value >> 27) - 24.0);
}

// 64 bytes, GPUSceneMeshCompact in GPUScene.h. What is packed is unpacked where it is used, so that shaders carry
// little of it. Normals: MeshNormalMatrix. Last frame's transform: GPUScene::LoadPreviousTransform
struct GPUSceneMeshCompact
{
	float3x4 Transform;
	uint     Geometry; // bytes into the geometry pool, GPUScene::GetMeshGeometry; 0 without
	uint     MaterialAndFlags;
	uint2    Placement;

	int  MaterialId() { return UnpackId(MaterialAndFlags); }
	uint Flags()      { return MaterialAndFlags >> 16; } // GPUSCENE_MESH_FLAG_*

	// Its square of a lightmap atlas, PackLightmapPlacement in GPUScene.cpp
	int    LightmapTexture()     { return UnpackId(Placement.x); }      // bindless, -1 while it isn't baked
	uint   LightmapAtlasSize()   { return ((Placement.x >> 16) & 0x7FF) * 4; } // 0 without a lightmap
	float4 LightmapScaleOffset() // atlas UV = UV2 * xy + zw
	{
		const uint Size = (Placement.x >> 27) | ((Placement.y >> 24) << 5);
		return float4(Size, Size, Placement.y & 0xFFF, (Placement.y >> 12) & 0xFFF) / max(LightmapAtlasSize(), 1u);
	}

	uint Water() { return Placement.y; } // only of water: GPUScene::GPUSceneWaters
};

// Turns normals and tangents of the mesh to the world, to be normalised: the cofactors, which are the inverse transpose
// times the determinant. Its sign keeps the normals of mirrored meshes outside
float3x3 MeshNormalMatrix(float3x4 Transform)
{
	const float3 X = Transform[0].xyz, Y = Transform[1].xyz, Z = Transform[2].xyz;
	const float3 YZ = cross(Y, Z);
	return float3x3(YZ, cross(Z, X), cross(X, Y)) * (dot(X, YZ) < 0 ? -1.0 : 1.0);
}

struct GPUWater // GPUWaterCompact in GPUScene.h, see AWater
{
	uint64_t Map;    // WaterMapHeader (Water.hlsli), 0 without
	float    Flow;   // m/s along U
	uint     Extent; // halves: kilometres open to the wind, metres deep
};

#define GPUMATERIAL_FLAG_TWO_SIDED      1
#define GPUMATERIAL_FLAG_TRANSMISSION   2
#define GPUMATERIAL_FLAG_LAYERS         4 // coat, thin film or anisotropy: shading tier 1
#define GPUMATERIAL_FLAG_GLINTS_RETRO   8 // glints or retroreflection: shading tier 2

// 64 bytes, GPUMaterialCompact in Material.h, unpacked where it is used
struct GPUSceneMaterialCompact
{
	uint2 PackedAlbedo;   // halves
	uint  PackedEmissive;
	uint  AlbedoNormalIds;
	uint  OrmEmissiveIds; // 20
	uint  Surface;        // bytes: roughness, metallic, alpha cutoff, occlusion strength
	uint  ModeAndDecal;   // mode in 3 bits, flags in 5, bytes: decal strengths of occlusion, emissive, layers
	uint  DecalStrengths; // 32, bytes: albedo, normal, roughness, metallic
	uint4 Layers0;        // the layers, only there with GPUMATERIAL_FLAG_LAYERS, _TRANSMISSION or _GLINTS_RETRO...
	uint4 Layers1;        // ...or water, see LoadWaterMaterial in Water.hlsli

	float4 AlbedoFactor()   { return f16tof32(uint4(PackedAlbedo.x & 0xFFFF, PackedAlbedo.x >> 16, PackedAlbedo.y & 0xFFFF, PackedAlbedo.y >> 16)); }
	float  AlphaFactor()    { return f16tof32(PackedAlbedo.y >> 16); }
	float3 EmissiveFactor() { return UnpackSharedExponent(PackedEmissive); }
	bool   IsEmissive()     { return (PackedEmissive & 0x7FFFFFF) != 0; }

	int AlbedoId()   { return UnpackId(AlbedoNormalIds); }
	int NormalId()   { return UnpackId(AlbedoNormalIds >> 16); }
	int OrmId()      { return UnpackId(OrmEmissiveIds); }
	int EmissiveId() { return UnpackId(OrmEmissiveIds >> 16); }

	float Roughness()         { return UnpackByte(Surface, 0); }
	float Metallic()          { return UnpackByte(Surface, 1); }
	float AlphaCutoff()       { return max(float((Surface >> 16) & 0xFF) - 0.5, 0.0) / 255.0; } // between two steps of an 8 bit alpha
	float OcclusionStrength() { return UnpackByte(Surface, 3); }

	int ShadingMode() { return ModeAndDecal & 7; }
	int Flags()       { return (ModeAndDecal >> 3) & 31; } // GPUMATERIAL_FLAG_*

	// With GPUMATERIAL_FLAG_LAYERS
	float  CoatWeight()           { return UnpackByte(Layers0.x, 3); }
	float3 CoatColour()           { const float3 Root = UnpackBytes3(Layers0.x); return Root * Root; }
	float  CoatRoughness()        { const float  Root = UnpackByte(Layers0.z, 0); return Root * Root; }
	float  Anisotropy()           { return UnpackByte(Layers0.z, 2); }
	float  AnisotropyRotation()   { return float(Layers0.z >> 24) * (6.28318531 / 256.0); } // radians
	float  ThinFilmWeight()       { return UnpackByte(Layers1.x, 0); }
	float  ThinFilmIOR()          { return 1.0 + float((Layers1.x >> 8) & 0xFF) * 0.01; }
	float  ThinFilmThicknessMin() { return f16tof32(Layers0.w & 0xFFFF); } // nm
	float  ThinFilmThicknessMax() { return f16tof32(Layers0.w >> 16); }
	int    CoatNormalId()         { return UnpackId(Layers1.z); }
	int    AnisotropyId()         { return UnpackId(Layers1.z >> 16); }
	int    ThinFilmId()           { return UnpackId(Layers1.w >> 16); }
	// With GPUMATERIAL_FLAG_TRANSMISSION
	float  Transmission()         { return UnpackByte(Layers0.y, 3); }
	float3 TransmissionColour()   { const float3 Root = UnpackBytes3(Layers0.y); return Root * Root; }
	int    TransmissionColourId() { return UnpackId(Layers1.w); }
	// With GPUMATERIAL_FLAG_GLINTS_RETRO
	float  Retroreflectivity()    { return UnpackByte(Layers0.z, 1); }
	float  GlintWeight()          { const float Root = UnpackByte(Layers1.x, 2); return Root * Root; }
	float  GlintRoughness()       { const float Root = UnpackByte(Layers1.x, 3); return Root * Root; }
	float  GlintDensity()         { return f16tof32(Layers1.y & 0xFFFF); }
};

#define MATERIAL_SHADING_OPAQUE 0
#define MATERIAL_SHADING_TRANSPARENT 1
#define MATERIAL_SHADING_REFRACTIVE 2
#define MATERIAL_SHADING_MASKED 3
#define MATERIAL_SHADING_WATER 4 // see Water.hlsli

struct GPUMaterialSampledData
{
    float3 Albedo;
    float3 Emissive;
    float3 Normal; // -1 to 1, tangent space
    float  Occlusion;
    float  Roughness;
    float  Metallic;
    float  Alpha;
    int    ShadingMode;
    float  AlphaCutoff;
    int    Flags;  // GPUMATERIAL_FLAG_*
    MaterialLayers Layers; // see SetBRDFLayers
};

// Tangent-space normal from a normal map sample, BC5 (RG) or RGB
float3 DecodeMaterialNormal(float4 Encoded, bool RG)
{
    float3 Normal;
    if (RG)
    {
        float2 NormalXY = Encoded.rg * 2.0f - 1.0f;
        NormalXY.y *= -1.0f; // OpenGL to DX convention
        Normal = float3(NormalXY, sqrt(saturate(1.0f - dot(NormalXY, NormalXY))));
    }
    else
    {
        Normal = Encoded.rgb * 2.0f - 1.0f;
        Normal.y *= -1.0f; // OpenGL to DX convention
    }
    return normalize(Normal);
}

// Cached diffuse lighting needs no normal map or ORM texture sample.
struct GPUMaterialDiffuseData
{
    float3 Albedo;
    float3 Emissive;
};

namespace GPUScene
{
#ifndef GPU_SCENE_NO_BINDINGS
	#define GPUSCENE_TEXTURES_SET 0
	#define GPUSCENE_SCENE_SET 1
	
	// Set 0 is GPUResources (see its header): the material samplers by address mode, a byte of
	// info per texture, the bindless images
	[[vk::binding(0, GPUSCENE_TEXTURES_SET)]] SamplerState      TextureSamplers[3];
	[[vk::binding(1, GPUSCENE_TEXTURES_SET)]] ByteAddressBuffer TextureInfo;
	[[vk::binding(2, GPUSCENE_TEXTURES_SET)]] Texture2D         Textures[2000];

	#define GPUTEXTURE_INFO_ADDRESS_MASK 0x3 // TextureAddressMode: repeat, mirrored repeat, clamp
	#define GPUTEXTURE_INFO_NORMAL_RG    0x4 // two channel normal map (BC5)

	[[vk::binding(0, GPUSCENE_SCENE_SET)]] StructuredBuffer<GPUSceneStruct>          GPUSceneScene;
	[[vk::binding(1, GPUSCENE_SCENE_SET)]] StructuredBuffer<GPULight>                GPUSceneLights;
	[[vk::binding(2, GPUSCENE_SCENE_SET)]] StructuredBuffer<GPUSceneMeshCompact>     GPUSceneMeshes;
	[[vk::binding(3, GPUSCENE_SCENE_SET)]] StructuredBuffer<GPUSceneMaterialCompact> GPUSceneMaterials;
	// Texture streaming feedback (Graphics/StreamingSystem.h): a uint per bindless slot
	[[vk::binding(4, GPUSCENE_SCENE_SET)]] RWByteAddressBuffer                       GPUSceneTextureFeedback;
	[[vk::binding(5, GPUSCENE_SCENE_SET)]] StructuredBuffer<float3x4>                GPUScenePreviousTransforms; // as GPUSceneMeshes, see LoadPreviousTransform
	[[vk::binding(6, GPUSCENE_SCENE_SET)]] StructuredBuffer<GPUWater>                GPUSceneWaters;

	// The texture's info byte (GPUTEXTURE_INFO_*), 0 for no texture
	uint GetTextureInfo(int TextureId)
	{
		if (TextureId < 0)
		{
			return 0;
		}
		return (TextureInfo.Load(TextureId & ~3) >> ((TextureId & 3) * 8)) & 0xFF;
	}

	// The material sampler for the texture: its own address mode, anisotropic filtering
	SamplerState TextureSampler(int TextureId)
	{
		return TextureSamplers[NonUniformResourceIndex(GetTextureInfo(TextureId) & GPUTEXTURE_INFO_ADDRESS_MASK)];
	}

	bool IsTextureNormalRG(int TextureId)
	{
		return (GetTextureInfo(TextureId) & GPUTEXTURE_INFO_NORMAL_RG) != 0;
	}
	
    uint GetLightsCount()
    {
        return GPUSceneScene[0].LightsCount;
    }
	
	typedef MeshVertex Vertex;

    // The mesh's header, see MeshClusters.hlsli
    uint64_t GetMeshGeometry(GPUSceneMeshCompact Mesh)
    {
        return GPUSceneScene[0].GeometryPool + Mesh.Geometry;
    }

    // Where the mesh at MeshIndex was last frame. Foliage never moves
    float3x4 LoadPreviousTransform(uint MeshIndex, GPUSceneMeshCompact Mesh)
    {
        [branch] if ((Mesh.Flags() & GPUSCENE_MESH_FLAG_MOVED) != 0)
            return GPUScenePreviousTransforms[NonUniformResourceIndex(MeshIndex)];
        return Mesh.Transform;
    }

    GPUWater LoadWater(GPUSceneMeshCompact Mesh)
    {
        return GPUSceneWaters[NonUniformResourceIndex(Mesh.Water())];
    }

    // Mesh triangles, see MeshClusters.hlsli. Of a cluster id (its LOD in the top bits)...
    MeshTriangle LoadClusterTriangle(GPUSceneMeshCompact Mesh, uint ClusterId, uint Triangle)
    {
        return LoadMeshClusterTriangle(GPUSceneScene[0].GeometryPool, GetMeshGeometry(Mesh), ClusterId, Triangle);
    }

    // ...and of the LOD rays trace: Triangle is a hit's PrimitiveIndex()
    MeshTriangle LoadHitTriangle(GPUSceneMeshCompact Mesh, uint Triangle)
    {
        const uint LOD = LoadMeshGeometry(GetMeshGeometry(Mesh)).RayTracingLOD;
        return LoadMeshTriangle(GPUSceneScene[0].GeometryPool, GetMeshGeometry(Mesh), LOD, Triangle);
    }

    Vertex FetchVertex(MeshTriangle Triangle, uint Corner)
    {
        return LoadMeshTriangleVertex(GPUSceneScene[0].GeometryPool, Triangle, Corner);
    }

    // For vertex shaders of cluster draws: SV_VertexID is the vertex's index in the LOD
    struct ClusterVertexSource
    {
        MeshGeometry Geometry;
        MeshLOD      LOD;
        uint         Cluster;
    };

    ClusterVertexSource LoadClusterVertexSource(GPUSceneMeshCompact Mesh, uint ClusterId)
    {
        ClusterVertexSource Result;
        Result.Geometry = LoadMeshGeometry(GetMeshGeometry(Mesh));
        Result.LOD      = LoadMeshLOD(GetMeshGeometry(Mesh), ClusterId >> MESH_CLUSTER_LOD_SHIFT);
        Result.Cluster  = ClusterId & MESH_CLUSTER_INDEX_MASK;
        return Result;
    }

    float3 FetchClusterPosition(ClusterVertexSource Source, uint VertexId)
    {
        return LoadMeshPosition(GPUSceneScene[0].GeometryPool, Source.Geometry, Source.LOD, VertexId);
    }

    float2 FetchClusterUV(ClusterVertexSource Source, uint VertexId)
    {
        const uint64_t Pool = GPUSceneScene[0].GeometryPool;
        return LoadMeshUV1(Pool, Source.Geometry, Source.LOD, LoadMeshCluster(Pool, Source.LOD, Source.Cluster), VertexId);
    }

    Vertex FetchClusterVertex(ClusterVertexSource Source, uint VertexId)
    {
        const uint64_t Pool = GPUSceneScene[0].GeometryPool;
        return LoadMeshVertex(Pool, Source.Geometry, Source.LOD, LoadMeshCluster(Pool, Source.LOD, Source.Cluster), VertexId);
    }

    ///////////////////////////////////////////////////////////////////////////////////////////
    // Procedural foliage

    float2 UnpackSnorm16x2(uint V)
    {
        return float2(int2(int(V << 16) >> 16, int(V) >> 16)) / 32767.0;
    }

    uint64_t GetFoliagePrototype(uint Instance)
    {
        const uint Prototype = vk::RawBufferLoad<uint>(GPUSceneScene[0].FoliageInstances + uint64_t(Instance) * 32 + 24);
        return GPUSceneScene[0].FoliagePrototypes + uint64_t(Prototype) * FOLIAGE_PROTOTYPE_STRIDE;
    }

    GPUFoliagePrototype LoadFoliagePrototype(uint Instance)
    {
        const uint64_t P = GetFoliagePrototype(Instance);
        const uint4    W = vk::RawBufferLoad<uint4>(P + 4);
        GPUFoliagePrototype Result;
        Result.Geometry         = vk::RawBufferLoad<uint>(P);
        Result.MaterialId       = int(W.x);
        Result.InstanceCapacity = W.y;
        Result.FirstDraw        = W.z;
        Result.FirstSlot        = W.w;
        return Result;
    }

    // A foliage instance as a mesh: its prototype's (a layer mesh's primitive) geometry and
    // material, placed by the instance. Static: the previous transform is the current one.
    GPUSceneMeshCompact LoadFoliageMesh(uint Instance)
    {
        const uint64_t P = GetFoliagePrototype(Instance);
        const uint64_t I = GPUSceneScene[0].FoliageInstances + uint64_t(Instance) * 32;

        const float4 PositionScale = vk::RawBufferLoad<float4>(I, 16);
        const uint2  Packed        = vk::RawBufferLoad<uint2>(I + 16, 8);
        const float4 Q             = normalize(float4(UnpackSnorm16x2(Packed.x), UnpackSnorm16x2(Packed.y)));

        const float3x3 R = float3x3(
            1 - 2 * (Q.y * Q.y + Q.z * Q.z), 2 * (Q.x * Q.y - Q.w * Q.z),     2 * (Q.x * Q.z + Q.w * Q.y),
            2 * (Q.x * Q.y + Q.w * Q.z),     1 - 2 * (Q.x * Q.x + Q.z * Q.z), 2 * (Q.y * Q.z - Q.w * Q.x),
            2 * (Q.x * Q.z - Q.w * Q.y),     2 * (Q.y * Q.z + Q.w * Q.x),     1 - 2 * (Q.x * Q.x + Q.y * Q.y));
        const float S = PositionScale.w;

        GPUSceneMeshCompact Mesh = (GPUSceneMeshCompact)0;
        Mesh.Transform = float3x4(
            float4(R[0] * S, PositionScale.x),
            float4(R[1] * S, PositionScale.y),
            float4(R[2] * S, PositionScale.z));

        const uint2 Prototype = vk::RawBufferLoad<uint2>(P);
        Mesh.Geometry         = Prototype.x;
        Mesh.MaterialAndFlags = (Prototype.y & 0xFFFF) | (GPUSCENE_MESH_FLAG_MOTION_VALID << 16);
        Mesh.Placement        = uint2(0xFFFF, 0); // no lightmap
        return Mesh;
    }

    // A cluster record's mesh, see MESH_INDEX_FOLIAGE_BIT
    GPUSceneMeshCompact LoadSceneMesh(uint MeshIndex)
    {
        if ((MeshIndex & MESH_INDEX_FOLIAGE_BIT) != 0)
            return LoadFoliageMesh(MeshIndex & ~MESH_INDEX_FOLIAGE_BIT);
        return GPUSceneMeshes[NonUniformResourceIndex(MeshIndex)];
    }

    // The cluster of a (non-empty) visibility buffer texel, 1 + (visible cluster slot << 7 |
    // cluster triangle): x = mesh index, y = cluster id, see MeshClusters.hlsli
    uint2 LoadVisBufferCluster(uint Id)
    {
        return LoadVisibleCluster(GPUSceneScene[0].VisibleClusters, (Id - 1u) >> CLUSTER_SLOT_SHIFT);
    }

    GPUSceneMeshCompact LoadVisBufferMesh(uint Id, out uint MeshIndex, out MeshTriangle Triangle)
    {
        const uint2 Record = LoadVisBufferCluster(Id);
        MeshIndex = Record.x;
        const GPUSceneMeshCompact Mesh = LoadSceneMesh(Record.x);
        Triangle = LoadClusterTriangle(Mesh, Record.y, (Id - 1u) & CLUSTER_TRIANGLE_MASK);
        return Mesh;
    }

    int LoadVisBufferMaterialId(uint Id)
    {
        const uint MeshIndex = LoadVisBufferCluster(Id).x;
        if ((MeshIndex & MESH_INDEX_FOLIAGE_BIT) != 0)
            return vk::RawBufferLoad<int>(GetFoliagePrototype(MeshIndex & ~MESH_INDEX_FOLIAGE_BIT) + 4);
        return GPUSceneMeshes[NonUniformResourceIndex(MeshIndex)].MaterialId();
    }

    // Texture coordinates for material sampling. Raster passes use the hardware derivatives;
    // passes that rebuild a surface (visibility buffer resolve) pass analytic gradients.
    // Define MATERIAL_SAMPLE_EXPLICIT_ONLY in compute shaders: implicit sampling is pixel-only.
    struct MaterialCoords
    {
        float2 UV;
        float2 Ddx;
        float2 Ddy;
        bool   Explicit;
    };

    MaterialCoords MaterialCoordsImplicit(float2 UV)
    {
        MaterialCoords Result;
        Result.UV       = UV;
        Result.Ddx      = 0;
        Result.Ddy      = 0;
        Result.Explicit = false;
        return Result;
    }

    MaterialCoords MaterialCoordsGrad(float2 UV, float2 Ddx, float2 Ddy)
    {
        MaterialCoords Result;
        Result.UV       = UV;
        Result.Ddx      = Ddx;
        Result.Ddy      = Ddy;
        Result.Explicit = true;
        return Result;
    }

#if defined(TEXTURE_FEEDBACK) && !defined(GPU_SCENE_NO_BINDINGS)
    // Texture streaming feedback: passes that define TEXTURE_FEEDBACK and call TextureFeedbackBegin
    // per pixel report, for a rotating 1 in 16 pixel tiles, how finely each texture they sample is needed
    // (the visible surfaces from TextureFeedback.hlsl, forward transparent, shadow maps, rays):
    // the largest log2 of texels per UV unit along the texture's longer side, (x + 8) * 32 as a uint
    // per bindless slot (0 = unseen). The streaming system turns it into a mip with the texture's
    // full size. It is the hardware's mip choice with the scene sampler: each axis of the UV change
    // in texels; without anisotropy the longer change picks the mip, with anisotropic filtering N
    // (up to N samples along the longer change) max(shorter, longer / N) does. Mips keep the aspect,
    // so the resident size gives each axis's share of the longer side.
    static bool GTextureFeedback = false;

    // The rotation is over 8x8 pixel tiles, one in each 4x4 of tiles per frame: a tile is one to a
    // few waves (64 lanes; 32 on NVIDIA, 8 to 32 on Intel), so whole waves report or skip (a pixel
    // pattern puts a few reporting lanes in every wave, and the wave runs the reporting code for
    // them). Only the speed depends on how lanes map to tiles. Each pixel reports every 16 frames.
    #define TEXTURE_FEEDBACK_TILE 8u
    bool IsTextureFeedbackTile(uint2 Pixel, uint Frame)
    {
        const uint2 Tile = Pixel / TEXTURE_FEEDBACK_TILE;
        return ((Tile.x & 3u) | ((Tile.y & 3u) << 2)) == (Frame & 15u);
    }

    void TextureFeedbackBegin(uint2 Pixel)
    {
        const uint Frame = GPUSceneScene[0].TextureFeedbackFrame;
        GTextureFeedback = GPUSceneScene[0].TextureFeedbackAnisotropy != 0 && IsTextureFeedbackTile(Pixel, Frame);
    }

    // The encoded value for the texture (see above)
    uint EncodeTextureFeedback(int TextureId, float2 Ddx, float2 Ddy)
    {
        uint Width, Height;
        Textures[NonUniformResourceIndex(TextureId)].GetDimensions(Width, Height);
        const float2 Aspect    = float2(Width, Height) / (float)max(max(Width, Height), 1u);
        const float  RhoX      = length(Ddx * Aspect);
        const float  RhoY      = length(Ddy * Aspect);
        const float  MaxAniso  = (float)max(GPUSceneScene[0].TextureFeedbackAnisotropy, 1u);
        const float  Rho       = max(max(min(RhoX, RhoY), max(RhoX, RhoY) / MaxAniso), 1e-8);
        const float Log2Texels = -log2(Rho);
        return (uint)clamp((Log2Texels + 8.0) * 32.0, 1.0, 65535.0);
    }

#if defined(PIXEL_SHADER)
    // Vulkan lets helper lanes (quad padding for derivatives) take part in wave operations, but
    // their writes are discarded: one must never be the lane that writes a merged report
    [[vk::ext_builtin_input(/* HelperInvocation */ 23)]] static const bool GTextureFeedbackHelperLane;
#endif

    void RaiseTextureFeedback(int TextureId, uint Encoded)
    {
        uint Previous;
        GPUSceneTextureFeedback.InterlockedMax((uint)TextureId * 4u, Encoded, Previous);
    }

    // Lanes reporting the same texture merge their values first, so a texture costs one atomic per
    // wave, not one per lane: lanes of a wave mostly see the same few textures, and atomics on one
    // address are serialised (contention). Wave operations are on the active lanes, so the call may
    // be divergent, and nothing depends on the wave size (8 to 128 lanes). Ray tracing stages write
    // per lane: their lanes are grouped by the hardware.
    void WriteTextureFeedback(int TextureId, float2 Ddx, float2 Ddy)
    {
#if defined(MISS_SHADER) || defined(ANYHIT_SHADER) || defined(CLOSEST_HIT_SHADER) || defined(RAYGEN_SHADER)
        if (!GTextureFeedback || TextureId < 0)
            return;
        RaiseTextureFeedback(TextureId, EncodeTextureFeedback(TextureId, Ddx, Ddy));
#else
        bool Pending = GTextureFeedback && TextureId >= 0;
#if defined(PIXEL_SHADER)
        Pending = Pending && !GTextureFeedbackHelperLane;
#endif
        const uint Encoded = Pending ? EncodeTextureFeedback(TextureId, Ddx, Ddy) : 0;
        while (WaveActiveAnyTrue(Pending))
        {
            if (Pending)
            {
                const int  First = WaveReadLaneFirst(TextureId);
                if (TextureId == First)
                {
                    const uint Merged = WaveActiveMax(Encoded);
                    if (WaveIsFirstLane())
                    {
                        RaiseTextureFeedback(First, Merged);
                    }
                    Pending = false;
                }
            }
        }
#endif
    }

    // Ray tracing: the ray generation decides (TextureFeedbackBegin) and passes it in the payload;
    // hit shaders set it from there.
    bool TextureFeedbackActive() { return GTextureFeedback; }
    void TextureFeedbackSet(bool Enabled) { GTextureFeedback = Enabled; }
#else
    void TextureFeedbackBegin(uint2 Pixel) {}
    void WriteTextureFeedback(int TextureId, float2 Ddx, float2 Ddy) {}
    bool TextureFeedbackActive() { return false; }
    void TextureFeedbackSet(bool Enabled) {}
#endif

    // Ray cones (Akenine-Moller et al., "Texture Level of Detail Strategies for Real-Time Ray
    // Tracing", Ray Tracing Gems ch. 20): a ray carries the width of its footprint, which changes
    // by a spread per unit of distance. At a hit the width and the triangle's UV per world unit give
    // the UV footprint, passed on as explicit gradients: the sampler then picks the matching mip of
    // what is resident (the finest resident one when that mip is not), and the feedback reports it.
    // Like the hardware with the scene sampler (no anisotropy), the footprint is isotropic.
    float PixelSpreadAngle(float TraceHeight)
    {
        return 2.0 / (abs(GPUSceneScene[0].CameraCur.ProjectionMatrix[1][1]) * TraceHeight);
    }

    // Width of a pixel at a visible world position, for rays starting there
    float PixelFootprint(float3 WorldPosition, float TraceHeight)
    {
        const float ViewDepth = dot(WorldPosition - GPUSceneScene[0].CameraCur.CameraPosition.xyz, GPUSceneScene[0].CameraCur.CameraForward.xyz);
        return max(ViewDepth, 0.0) * PixelSpreadAngle(TraceHeight);
    }

    MaterialCoords MaterialCoordsRayCone(float2 UV, float ConeWidth, float3 RayDirection, float3 P0, float3 P1, float3 P2, float2 UV0, float2 UV1, float2 UV2)
    {
        const float3 Normal    = cross(P1 - P0, P2 - P0);
        const float  WorldArea = max(length(Normal), 1e-12);
        const float2 E1        = UV1 - UV0;
        const float2 E2        = UV2 - UV0;
        const float  UVArea    = abs(E1.x * E2.y - E1.y * E2.x);
        const float  CosTheta  = max(abs(dot(Normal / WorldArea, RayDirection)), 0.01);
        const float  Rho       = max(ConeWidth, 0.0) * sqrt(UVArea / WorldArea) / CosTheta;
        return MaterialCoordsGrad(UV, float2(Rho, 0), float2(0, Rho));
    }

    float4 SampleTextureWithDefault(int TextureId, float2 UV, float4 Default)
    {
        if (TextureId != -1)
        {
#if defined(TEXTURE_FEEDBACK) && !(defined(MISS_SHADER) || defined(ANYHIT_SHADER) || defined(CLOSEST_HIT_SHADER) || defined(RAYGEN_SHADER) || defined(MATERIAL_SAMPLE_EXPLICIT_ONLY))
            // the sample uses the gradients the feedback reports, so the mip it picks is the one asked for
            const float2 Ddx = ddx(UV);
            const float2 Ddy = ddy(UV);
            WriteTextureFeedback(TextureId, Ddx, Ddy);
            return Textures[NonUniformResourceIndex(TextureId)].SampleGrad(TextureSampler(TextureId), UV, Ddx, Ddy);
#endif
#if defined(MISS_SHADER) || defined(ANYHIT_SHADER) || defined(CLOSEST_HIT_SHADER) || defined(RAYGEN_SHADER) || defined(MATERIAL_SAMPLE_EXPLICIT_ONLY)
			return Textures[NonUniformResourceIndex(TextureId)].SampleLevel(TextureSampler(TextureId), UV, 0);
#else
            return Textures[NonUniformResourceIndex(TextureId)].Sample(TextureSampler(TextureId), UV);
#endif
			
        }
        else
        {
            return Default;
        }
    }

    float4 SampleTextureWithDefault(int TextureId, MaterialCoords Coords, float4 Default)
    {
        if (TextureId != -1 && Coords.Explicit)
        {
            WriteTextureFeedback(TextureId, Coords.Ddx, Coords.Ddy);
            return Textures[NonUniformResourceIndex(TextureId)].SampleGrad(TextureSampler(TextureId), Coords.UV, Coords.Ddx, Coords.Ddy);
        }

        return SampleTextureWithDefault(TextureId, Coords.UV, Default);
    }
	
    GPUMaterialDiffuseData SampleDiffuseMaterial(uint MaterialId, float2 UV)
    {
        GPUMaterialDiffuseData Result;
        Result.Albedo   = float3(1, 1, 1);
        Result.Emissive = float3(0, 0, 0);

        if (MaterialId != -1)
        {
            const GPUSceneMaterialCompact Material = GPUSceneMaterials[NonUniformResourceIndex(MaterialId)];
            Result.Albedo = SampleTextureWithDefault(Material.AlbedoId(), UV, float4(1, 1, 1, 1)).rgb * Material.AlbedoFactor().rgb;

            if (Material.IsEmissive())
            {
                Result.Emissive = SampleTextureWithDefault(Material.EmissiveId(), UV, float4(1, 1, 1, 1)).rgb * Material.EmissiveFactor();
            }
        }

        return Result;
    }

    // Occlusion, roughness and metal: the texture times the material's values, as glTF defines it
    float3 SampleMaterialORM(GPUSceneMaterialCompact Material, MaterialCoords UV)
    {
        return SampleTextureWithDefault(Material.OrmId(), UV, float4(1, 1, 1, 1)).rgb * float3(1, Material.Roughness(), Material.Metallic());
    }

    // Reuse an albedo sample when a raster pass has already tested its alpha.
    GPUMaterialSampledData SampleMaterial(GPUSceneMaterialCompact Material, MaterialCoords UV, float4 AlbedoSample)
    {
        GPUMaterialSampledData Result;
        Result.Albedo   = AlbedoSample.rgb * Material.AlbedoFactor().rgb;
        Result.Alpha    = AlbedoSample.a * Material.AlphaFactor();
        Result.Emissive = SampleTextureWithDefault(Material.EmissiveId(), UV, float4(1, 1, 1, 1)).rgb * Material.EmissiveFactor();

        Result.Normal = DecodeMaterialNormal(SampleTextureWithDefault(Material.NormalId(), UV, float4(0.5, 0.5, 1, 0)), IsTextureNormalRG(Material.NormalId()));

        const float3 ORM = SampleMaterialORM(Material, UV);

        Result.Occlusion   = lerp(1.0, ORM.r, Material.OcclusionStrength());
        Result.Roughness   = ORM.g;
        Result.Metallic    = ORM.b;
        Result.ShadingMode   = Material.ShadingMode();
        Result.AlphaCutoff   = Material.AlphaCutoff();
        Result.Flags         = Material.Flags();

        // Layers: textures are only sampled for layers that are present
        MaterialLayers Layers    = DefaultMaterialLayers();
        const int LayerFlags     = Material.Flags();

        [branch] if ((LayerFlags & GPUMATERIAL_FLAG_LAYERS) != 0 && Material.CoatWeight() > 0)
        {
            Layers.CoatWeight    = Material.CoatWeight();
            Layers.CoatRoughness = Material.CoatRoughness();
            Layers.CoatColour    = Material.CoatColour();
            Layers.CoatNormal    = DecodeMaterialNormal(SampleTextureWithDefault(Material.CoatNormalId(), UV, float4(0.5, 0.5, 1, 0)), IsTextureNormalRG(Material.CoatNormalId()));
        }

        // KHR_materials_anisotropy: RG direction, B strength; the rotation turns the direction
        [branch] if ((LayerFlags & GPUMATERIAL_FLAG_LAYERS) != 0 && Material.Anisotropy() > 0)
        {
            const float3 Aniso    = SampleTextureWithDefault(Material.AnisotropyId(), UV, float4(1, 0.5, 1, 1)).rgb;
            const float2 Dir      = Aniso.rg * 2.0 - 1.0;
            float Sin, Cos;
            sincos(Material.AnisotropyRotation(), Sin, Cos);
            const float2 Rotated  = float2(Cos * Dir.x - Sin * Dir.y, Sin * Dir.x + Cos * Dir.y);
            Layers.Anisotropy          = Material.Anisotropy() * Aniso.b;
            Layers.AnisotropyDirection = dot(Rotated, Rotated) > 1e-6 ? normalize(Rotated) : float2(1, 0);
            Layers.AnisotropyDirection.y *= -1.0f; // bitangent flipped like the normal map, OpenGL to DX
        }

        [branch] if ((LayerFlags & GPUMATERIAL_FLAG_TRANSMISSION) != 0)
        {
            Layers.Transmission       = Material.Transmission();
            Layers.TransmissionColour = Material.TransmissionColour() * SampleTextureWithDefault(Material.TransmissionColourId(), UV, float4(1, 1, 1, 1)).rgb;
        }

        // KHR_materials_iridescence: thickness texture in G
        [branch] if ((LayerFlags & GPUMATERIAL_FLAG_LAYERS) != 0 && Material.ThinFilmWeight() > 0)
        {
            Layers.ThinFilmWeight    = Material.ThinFilmWeight();
            Layers.ThinFilmIOR       = Material.ThinFilmIOR();
            Layers.ThinFilmThickness = lerp(Material.ThinFilmThicknessMin(), Material.ThinFilmThicknessMax(), SampleTextureWithDefault(Material.ThinFilmId(), UV, float4(1, 1, 1, 1)).g);
        }

        [branch] if ((LayerFlags & GPUMATERIAL_FLAG_GLINTS_RETRO) != 0)
        {
            Layers.Retroreflectivity = Material.Retroreflectivity();
            Layers.GlintWeight       = Material.GlintWeight();
            Layers.GlintDensity      = Material.GlintDensity();
            Layers.GlintRoughness    = Material.GlintRoughness();
        }

        Result.Layers = Layers;
        return Result;
    }

    GPUMaterialSampledData SampleMaterial(GPUSceneMaterialCompact Material, float2 UV, float4 AlbedoSample)
    {
        return SampleMaterial(Material, MaterialCoordsImplicit(UV), AlbedoSample);
    }

    GPUMaterialSampledData SampleMaterial(uint MaterialId, MaterialCoords UV)
    {
        if (MaterialId != -1)
        {
            GPUSceneMaterialCompact Material     = GPUSceneMaterials[NonUniformResourceIndex(MaterialId)];
            float4                  AlbedoSample = SampleTextureWithDefault(Material.AlbedoId(), UV, float4(1, 1, 1, 1));

            return SampleMaterial(Material, UV, AlbedoSample);
        }

        GPUMaterialSampledData Result;
        Result.Albedo      = float3(1, 1, 1);
        Result.Emissive    = float3(0, 0, 0);
        Result.Normal      = float3(0, 0, 1);
        Result.Occlusion   = 1;
        Result.Roughness   = 1;
        Result.Metallic    = 0;
        Result.Alpha       = 1;
        Result.ShadingMode   = MATERIAL_SHADING_OPAQUE;
        Result.AlphaCutoff   = 0.5;
        Result.Flags         = 0;
        Result.Layers        = DefaultMaterialLayers();

        return Result;
    }

    GPUMaterialSampledData SampleMaterial(uint MaterialId, float2 UV)
    {
        return SampleMaterial(MaterialId, MaterialCoordsImplicit(UV));
    }

    float SampleMaterialAlpha(GPUSceneMaterialCompact Material, float2 UV)
    {
        return SampleTextureWithDefault(Material.AlbedoId(), UV, float4(1,1,1,1)).a * Material.AlphaFactor();
    }

    // ConeWidth: the ray's footprint at the hit, see MaterialCoordsRayCone
    bool SampleAlphaMaskHit(uint ObjectId, uint PrimitiveIndexValue, float3 Barycentrics, float ConeWidth, float3 RayDirection, out float Alpha, out int ShadingMode, out float AlphaCutoff)
    {
        Alpha = 1.0f;
        ShadingMode = MATERIAL_SHADING_OPAQUE;
        AlphaCutoff = 0.5f;

        GPUSceneMeshCompact Mesh = GPUSceneMeshes[NonUniformResourceIndex(ObjectId)];
        if (Mesh.MaterialId() == -1)
        {
            return false;
        }

        GPUSceneMaterialCompact Material = GPUSceneMaterials[NonUniformResourceIndex(Mesh.MaterialId())];
        ShadingMode = Material.ShadingMode();
        AlphaCutoff = Material.AlphaCutoff();

        if (Material.ShadingMode() != MATERIAL_SHADING_MASKED)
        {
            return false;
        }

        const MeshTriangle Triangle = LoadHitTriangle(Mesh, PrimitiveIndexValue);
        Vertex Vert1 = FetchVertex(Triangle, 0);
        Vertex Vert2 = FetchVertex(Triangle, 1);
        Vertex Vert3 = FetchVertex(Triangle, 2);

        const float3 P0 = mul(Mesh.Transform, float4(Vert1.Position, 1));
        const float3 P1 = mul(Mesh.Transform, float4(Vert2.Position, 1));
        const float3 P2 = mul(Mesh.Transform, float4(Vert3.Position, 1));
        float2 UV = Vert1.UV * Barycentrics.x + Vert2.UV * Barycentrics.y + Vert3.UV * Barycentrics.z;
        MaterialCoords Coords = MaterialCoordsRayCone(UV, ConeWidth, RayDirection, P0, P1, P2, Vert1.UV, Vert2.UV, Vert3.UV);
        Alpha = SampleTextureWithDefault(Material.AlbedoId(), Coords, float4(1, 1, 1, 1)).a * Material.AlphaFactor();
        return true;
    }

    bool ShouldIgnoreAlphaMaskedHit(uint ObjectId, uint PrimitiveIndexValue, float3 Barycentrics, float ConeWidth, float3 RayDirection)
    {
        float Alpha;
        int ShadingMode;
        float AlphaCutoff;
        SampleAlphaMaskHit(ObjectId, PrimitiveIndexValue, Barycentrics, ConeWidth, RayDirection, Alpha, ShadingMode, AlphaCutoff);
        return ShadingMode == MATERIAL_SHADING_MASKED && Alpha < AlphaCutoff;
    }
    // The sky's map (Clouds.hlsl): the upper half of what is around the camera, the horizon along the map's border
    float2 SkyMapUV(float3 Direction)
    {
        const float2 P = Direction.xz / (abs(Direction.x) + abs(Direction.z) + max(Direction.y, 0));
        return float2(P.x + P.y, P.x - P.y) * 0.5 + 0.5;
    }

    float3 SkyMapDirection(float2 UV)
    {
        const float2 E = UV * 2 - 1;
        const float2 P = float2(E.x + E.y, E.x - E.y) * 0.5;
        return normalize(float3(P.x, max(1 - abs(P.x) - abs(P.y), 0), P.y));
    }

    // The sky with its clouds as the last two maps have it, each from where the camera and the clouds were then.
    // a: what gets through of the sun and the stars
    float4 SampleSkyMap(GPUClouds Clouds, float3 Direction)
    {
        const float  Distance = Clouds.MapHeight / sqrt(Direction.y * Direction.y + 0.0005); // of the clouds, about
        const float3 Older = float3(Direction.xz * Distance + Clouds.MapShift.xy, Direction.y * Distance).xzy;
        const float3 Newer = float3(Direction.xz * Distance + Clouds.MapShift.zw, Direction.y * Distance).xzy;
        const float4 A = Textures[Clouds.OlderMap].SampleLevel(TextureSamplers[2], SkyMapUV(Older), 0);
        const float4 B = Textures[Clouds.NewerMap].SampleLevel(TextureSamplers[2], SkyMapUV(Newer), 0);
        return lerp(A, B, Clouds.MapBlend);
    }

    // What comes from the sky. Without clouds, and under the horizon, the model of the clear one
    float3 SkyRadiance(float3 Position, float3 Direction, bool SunDisc = true)
    {
        const GPUClouds   Clouds   = GPUSceneScene[0].Clouds;
        const SkySettings Settings = GPUSceneScene[0].Sky;
        const float3      Sun      = normalize(GPUSceneScene[0].SunDirection.xyz);
        [branch] if (Clouds.NewerMap < 0 || Direction.y <= 0)
        {
            return Sky::Atmosphere(Position, Direction, Sun, Settings, SunDisc);
        }

        const float4 Map = SampleSkyMap(Clouds, Direction);
        float3 Result = Map.rgb;
        if (SunDisc)
        {
            Result += Map.a * Sky::SunDisc(Direction, Sun, Settings);
        }
        if (Settings.StarsBrightness > 0.01)
        {
            Result += Map.a * Sky::ProceduralStars(Direction, Sun, Settings);
        }
        return Result;
    }

    float SampleCloudShadow(int Map, float2 Place, float Range)
    {
        // Past its edge it goes on mirrored: that far nobody can tell which cloud a shadow is of
        const float2 UV = 1 - abs(frac(Place / Range * 0.5 + 0.25) * 2 - 1);
        return Textures[Map].SampleLevel(TextureSamplers[2], UV, 0).r;
    }

    // What of the sun gets through the clouds to a place (Clouds.hlsl). For all that the sun lights, but bakes: they are of a clear day
    float CloudShadow(float3 Position)
    {
#ifdef BAKES_CLEAR_SKY
        return 1;
#else
        const GPUClouds Clouds = GPUSceneScene[0].Clouds;
        [branch] if (Clouds.NewerShadow < 0 || Clouds.ShadowStrength <= 0)
        {
            return 1;
        }
        const float Older  = SampleCloudShadow(Clouds.OlderShadow, Position.xz - Clouds.ShadowSlope.xy * Position.y - Clouds.ShadowOffset.xy, Clouds.ShadowRange);
        const float Newer  = SampleCloudShadow(Clouds.NewerShadow, Position.xz - Clouds.ShadowSlope.zw * Position.y - Clouds.ShadowOffset.zw, Clouds.ShadowRange);
        const float Above  = smoothstep(0, 1, (Position.y - Clouds.Bottom) / Clouds.Thickness); // among them there is less over it
        return lerp(1, lerp(Older, Newer, Clouds.MapBlend), Clouds.ShadowStrength * (1 - Above));
#endif
    }
#endif // GPU_SCENE_NO_BINDINGS

} // namespace GPUScene

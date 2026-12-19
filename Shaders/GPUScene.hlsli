#pragma once

#pragma pack_matrix(row_major)

#include "SkyCommon.hlsli"
#include "Common.hlsli"
#include "MaterialLayers.hlsli"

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

struct GPUVolumetricFogSettings
{
	float4 AlbedoDensity; // rgb albedo, a density
	float4 Params0; // x height falloff, y height offset, z max distance, w anisotropy
	float4 Params1; // x noise scale, y noise amount, z shadow strength, w unused
	int4 Control; // x enabled, y froxel pixel size, z froxel slices, w integration steps
	int4 Control2; // x max lights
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
	
	uint MeshesCount;
	uint MaterialsCount;
	uint TexturesCount;
	uint LightsCount;
	uint DecalsCount;
	
    uint DebugFlags; // unused, reserved for debug views
    uint _pad[2];
	
    SkySettings Sky;
	GPUVolumetricFogSettings VolumetricFog;

	// Foliage placed this frame, see GPUScene::LoadFoliageMesh; 0 without
	uint64_t FoliageInstances;  // 32 bytes each: float3 position, float scale, snorm16x4 quaternion
	uint64_t FoliagePrototypes; // 64 bytes each, GPUFoliagePrototypeCompact
};

// Visibility buffer ids of procedural foliage (Graphics/Foliage.h): x = this bit | instance, y =
// prototype << VISBUFFER_FOLIAGE_TRIANGLE_BITS | triangle. Mesh ids never reach the bit.
#define VISBUFFER_FOLIAGE_BIT           0x80000000u
#define VISBUFFER_FOLIAGE_TRIANGLE_BITS 20u
#define VISBUFFER_FOLIAGE_TRIANGLE_MASK ((1u << VISBUFFER_FOLIAGE_TRIANGLE_BITS) - 1u)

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
// bit, which meshes with CastShadows off lack; every other ray traces all instances.
#define RT_INSTANCE_MASK_SHADOW_CASTER 0x01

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

struct GPUSceneMeshCompact
{
	float4x4 Transform; // 64
	float4x4 PrevTransform; // 128
    float4x4 NormalMatrix; // 192

	uint64_t VertexBuffer;   // 192
	uint64_t IndexBuffer;    // 200
	uint64_t Uv1Buffer;      // 208
	uint64_t Uv2Buffer;      // 216
	uint64_t NormalsBuffer;  // 224
	uint64_t TangentsBuffer; // 232

	uint VertexCount; // 240
	uint IndexCount;  // 244

	int MaterialId; // 248
	int LightmapId; // 252

	uint64_t PrevVertexBuffer; // 256
	uint MotionHistoryValid; // 264
	uint LightmapAtlasSize;  // 268, 0 without a lightmap
	float4 LightmapScaleOffset; // 272, atlas UV = UV2 * xy + zw
};

struct GPUSceneMaterialCompact
{
	float4 AlbedoFactor;   // 16
	float4 EmissiveFactor; // 32

	// textures
	int AlbedoId;
	int NormalId;
	int OrmId;
	int EmissiveId;  // 48

	float Roughness; // 52
	float Metallic;  // 56

	int Flags;
	int ShadingMode; // 64
    float AlphaCutoff; // 68

    // layers, 0 when absent, see Material in Material.h
    float CoatWeight;        // 72
    float CoatRoughness;     // 76
    float Retroreflectivity; // 80

    float3 CoatColour;
    float  OcclusionStrength; // 96
    float3 TransmissionColour;
    float  Transmission;      // 112
    float  Anisotropy;
    float  AnisotropyRotation; // radians
    float  ThinFilmWeight;
    float  ThinFilmIOR;        // 128
    float  ThinFilmThicknessMin;
    float  ThinFilmThicknessMax;
    float  GlintWeight;
    float  GlintDensity;       // 144
    float  GlintRoughness;
    int    AnisotropyId;
    int    TransmissionColourId;
    int    ThinFilmId;         // 160
    int    CoatNormalId;
    int    _Pad0, _Pad1, _Pad2; // 176
};

#define GPUMATERIAL_FLAG_NORMAL_RG      1
#define GPUMATERIAL_FLAG_TWO_SIDED      2
#define GPUMATERIAL_FLAG_COAT_NORMAL_RG 4
#define GPUMATERIAL_FLAG_TRANSMISSION   8
#define GPUMATERIAL_FLAG_LAYERS         16 // coat, thin film or anisotropy: shading tier 1
#define GPUMATERIAL_FLAG_GLINTS_RETRO   32 // glints or retroreflection: shading tier 2
#define MATERIAL_SHADING_OPAQUE 0
#define MATERIAL_SHADING_TRANSPARENT 1
#define MATERIAL_SHADING_REFRACTIVE 2
#define MATERIAL_SHADING_MASKED 3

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
	
	[[vk::binding(0, GPUSCENE_TEXTURES_SET)]] Texture2D    Textures[2000];

	[[vk::binding(0, GPUSCENE_SCENE_SET)]] StructuredBuffer<GPUSceneStruct>          GPUSceneScene;
	[[vk::binding(1, GPUSCENE_SCENE_SET)]] StructuredBuffer<GPULight>                GPUSceneLights;
	[[vk::binding(2, GPUSCENE_SCENE_SET)]] StructuredBuffer<GPUSceneMeshCompact>     GPUSceneMeshes;
	[[vk::binding(3, GPUSCENE_SCENE_SET)]] StructuredBuffer<GPUSceneMaterialCompact> GPUSceneMaterials;
    [[vk::binding(4, GPUSCENE_SCENE_SET)]] SamplerState                              GPUSceneSampler;
	
    uint GetLightsCount()
    {
        return GPUSceneScene[0].LightsCount;
    }
	
	struct Vertex
	{
		float3 Position;
		float3 PrevPosition;
		float3 Normal;
		float4 TangentAndSign;
		float2 UV;
		float2 UV2;
		uint   MaterialId;
	};
	
	uint FetchIndex(uint ObjectId, uint Index)
	{
		// 4 is sizeof(uint)
        return vk::RawBufferLoad(GPUSceneMeshes[NonUniformResourceIndex(ObjectId)].IndexBuffer + Index*4);
    }
	
	float3 FetchVertexPositionFromMesh(GPUSceneMeshCompact Mesh, uint Index)
	{
		// 12 is sizeof(float3)
        return vk::RawBufferLoad<float3>(Mesh.VertexBuffer + Index*12);
	}

	float3 FetchVertexPrevPositionFromMesh(GPUSceneMeshCompact Mesh, uint Index, float3 Fallback)
	{
        if (Mesh.PrevVertexBuffer == 0)
            return Fallback;

		// 12 is sizeof(float3)
        return vk::RawBufferLoad<float3>(Mesh.PrevVertexBuffer + Index*12);
	}
	
    float3 FetchVertexNormalFromMesh(GPUSceneMeshCompact Mesh, uint Index)
    {
		// 12 is sizeof(float3)
        return vk::RawBufferLoad<float3>(Mesh.NormalsBuffer + Index*12);
    }
	
    float4 FetchVertexTangentFromMesh(GPUSceneMeshCompact Mesh, uint Index)
    {
		// 16 is sizeof(float4)
        return vk::RawBufferLoad<float4>(Mesh.TangentsBuffer + Index*16);
    }

    float2 FetchVertexUVFromMesh(GPUSceneMeshCompact Mesh, uint Index)
    {
		// 8 is sizeof(float2)
        return vk::RawBufferLoad<float2>(Mesh.Uv1Buffer + Index*8);
    }

    float2 FetchVertexUV2FromMesh(GPUSceneMeshCompact Mesh, uint Index)
    {
        if (Mesh.Uv2Buffer != 0)
        {
			// 8 is sizeof(float2)
			return vk::RawBufferLoad<float2>(Mesh.Uv2Buffer + Index*8);
        }

        return float2(0,0);
    }

    uint FetchVertexMaterialFromMesh(GPUSceneMeshCompact Mesh, uint Index)
    {
		// TODO: per-vertex materials
        return Mesh.MaterialId;
    }
	
    Vertex FetchVertexByIndex(uint ObjectId, uint Index)
    {
        GPUSceneMeshCompact mesh = GPUSceneMeshes[NonUniformResourceIndex(ObjectId)];

        Vertex vertex;
        vertex.Position       = FetchVertexPositionFromMesh(mesh, Index);
        vertex.PrevPosition   = FetchVertexPrevPositionFromMesh(mesh, Index, vertex.Position);
        vertex.Normal         = FetchVertexNormalFromMesh(mesh, Index);
        vertex.TangentAndSign = FetchVertexTangentFromMesh(mesh, Index);
        vertex.UV             = FetchVertexUVFromMesh(mesh, Index);
        vertex.UV2            = FetchVertexUV2FromMesh(mesh, Index);
        vertex.MaterialId     = FetchVertexMaterialFromMesh(mesh, Index);
        return vertex;
    }
	
	// reads index by VertexIndex
    Vertex FetchVertex(uint ObjectId, uint VertexIndex)
    {
        uint index = FetchIndex(ObjectId, VertexIndex);
        return FetchVertexByIndex(ObjectId, index);
    }

    // FetchVertex of a mesh that may not be in GPUSceneMeshes (foliage)
    Vertex FetchVertexFromMesh(GPUSceneMeshCompact Mesh, uint VertexIndex)
    {
        const uint Index = vk::RawBufferLoad<uint>(Mesh.IndexBuffer + VertexIndex * 4);

        Vertex vertex;
        vertex.Position       = FetchVertexPositionFromMesh(Mesh, Index);
        vertex.PrevPosition   = FetchVertexPrevPositionFromMesh(Mesh, Index, vertex.Position);
        vertex.Normal         = FetchVertexNormalFromMesh(Mesh, Index);
        vertex.TangentAndSign = FetchVertexTangentFromMesh(Mesh, Index);
        vertex.UV             = FetchVertexUVFromMesh(Mesh, Index);
        vertex.UV2            = FetchVertexUV2FromMesh(Mesh, Index);
        vertex.MaterialId     = FetchVertexMaterialFromMesh(Mesh, Index);
        return vertex;
    }

    ///////////////////////////////////////////////////////////////////////////////////////////
    // Procedural foliage

    float2 UnpackSnorm16x2(uint V)
    {
        return float2(int2(int(V << 16) >> 16, int(V) >> 16)) / 32767.0;
    }

    int LoadFoliagePrototypeMaterial(uint Prototype)
    {
        return vk::RawBufferLoad<int>(GPUSceneScene[0].FoliagePrototypes + uint64_t(Prototype) * 64 + 40);
    }

    // A foliage instance as a mesh: the prototype's buffers placed by the instance. Static: the
    // previous transform is the current one.
    GPUSceneMeshCompact LoadFoliageMesh(uint Prototype, uint Instance)
    {
        const uint64_t P = GPUSceneScene[0].FoliagePrototypes + uint64_t(Prototype) * 64;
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
        Mesh.Transform = float4x4(
            float4(R[0] * S, PositionScale.x),
            float4(R[1] * S, PositionScale.y),
            float4(R[2] * S, PositionScale.z),
            float4(0, 0, 0, 1));
        Mesh.PrevTransform = Mesh.Transform;
        Mesh.NormalMatrix  = float4x4(float4(R[0], 0), float4(R[1], 0), float4(R[2], 0), float4(0, 0, 0, 1));

        Mesh.VertexBuffer   = vk::RawBufferLoad<uint64_t>(P + 0, 8);
        Mesh.IndexBuffer    = vk::RawBufferLoad<uint64_t>(P + 8, 8);
        Mesh.Uv1Buffer      = vk::RawBufferLoad<uint64_t>(P + 16, 8);
        Mesh.NormalsBuffer  = vk::RawBufferLoad<uint64_t>(P + 24, 8);
        Mesh.TangentsBuffer = vk::RawBufferLoad<uint64_t>(P + 32, 8);
        Mesh.MaterialId     = vk::RawBufferLoad<int>(P + 40);
        Mesh.IndexCount     = vk::RawBufferLoad<uint>(P + 44);
        Mesh.LightmapId     = -1;
        Mesh.MotionHistoryValid = 1;
        return Mesh;
    }

    // The mesh and triangle of a (non-empty) visibility buffer texel
    GPUSceneMeshCompact LoadVisBufferMesh(uint2 Ids, out uint Triangle)
    {
        if ((Ids.x & VISBUFFER_FOLIAGE_BIT) != 0)
        {
            Triangle = Ids.y & VISBUFFER_FOLIAGE_TRIANGLE_MASK;
            return LoadFoliageMesh(Ids.y >> VISBUFFER_FOLIAGE_TRIANGLE_BITS, Ids.x & ~VISBUFFER_FOLIAGE_BIT);
        }

        Triangle = Ids.y;
        return GPUSceneMeshes[NonUniformResourceIndex(Ids.x - 1u)];
    }

    int LoadVisBufferMaterialId(uint2 Ids)
    {
        if ((Ids.x & VISBUFFER_FOLIAGE_BIT) != 0)
            return LoadFoliagePrototypeMaterial(Ids.y >> VISBUFFER_FOLIAGE_TRIANGLE_BITS);
        return GPUSceneMeshes[NonUniformResourceIndex(Ids.x - 1u)].MaterialId;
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

    float4 SampleTextureWithDefault(int TextureId, float2 UV, float4 Default)
    {
        if (TextureId != -1)
        {
#if defined(MISS_SHADER) || defined(ANYHIT_SHADER) || defined(CLOSEST_HIT_SHADER) || defined(RAYGEN_SHADER) || defined(MATERIAL_SAMPLE_EXPLICIT_ONLY)
			return Textures[NonUniformResourceIndex(TextureId)].SampleLevel(GPUSceneSampler, UV, 0);
#else
            return Textures[NonUniformResourceIndex(TextureId)].Sample(GPUSceneSampler, UV);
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
            return Textures[NonUniformResourceIndex(TextureId)].SampleGrad(GPUSceneSampler, Coords.UV, Coords.Ddx, Coords.Ddy);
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
            Result.Albedo = SampleTextureWithDefault(Material.AlbedoId, UV, float4(1, 1, 1, 1)).rgb * Material.AlbedoFactor.rgb;

            if (any(Material.EmissiveFactor.rgb != 0))
            {
                Result.Emissive = SampleTextureWithDefault(Material.EmissiveId, UV, float4(1, 1, 1, 1)).rgb * Material.EmissiveFactor.rgb;
            }
        }

        return Result;
    }

    // Reuse an albedo sample when a raster pass has already tested its alpha.
    GPUMaterialSampledData SampleMaterial(GPUSceneMaterialCompact Material, MaterialCoords UV, float4 AlbedoSample)
    {
        GPUMaterialSampledData Result;
        Result.Albedo   = AlbedoSample.rgb * Material.AlbedoFactor.rgb;
        Result.Alpha    = AlbedoSample.a * Material.AlbedoFactor.a;
        Result.Emissive = SampleTextureWithDefault(Material.EmissiveId, UV, float4(1, 1, 1, 1)).rgb * Material.EmissiveFactor.rgb;

        Result.Normal = DecodeMaterialNormal(SampleTextureWithDefault(Material.NormalId, UV, float4(0.5, 0.5, 1, 0)), (Material.Flags & GPUMATERIAL_FLAG_NORMAL_RG) != 0);

        float3 ORM = SampleTextureWithDefault(Material.OrmId, UV, float4(1, Material.Roughness, Material.Metallic, 1)).rgb;

        Result.Occlusion   = lerp(1.0, ORM.r, Material.OcclusionStrength);
        Result.Roughness   = ORM.g;
        Result.Metallic    = ORM.b;
        Result.ShadingMode   = Material.ShadingMode;
        Result.AlphaCutoff   = Material.AlphaCutoff;
        Result.Flags         = Material.Flags;

        // Layers: textures are only sampled for layers that are present
        MaterialLayers Layers    = DefaultMaterialLayers();
        Layers.Retroreflectivity = Material.Retroreflectivity;

        [branch] if (Material.CoatWeight > 0)
        {
            Layers.CoatWeight    = Material.CoatWeight;
            Layers.CoatRoughness = Material.CoatRoughness;
            Layers.CoatColour    = Material.CoatColour;
            Layers.CoatNormal    = DecodeMaterialNormal(SampleTextureWithDefault(Material.CoatNormalId, UV, float4(0.5, 0.5, 1, 0)), (Material.Flags & GPUMATERIAL_FLAG_COAT_NORMAL_RG) != 0);
        }

        // KHR_materials_anisotropy: RG direction, B strength; the rotation turns the direction
        [branch] if (Material.Anisotropy > 0)
        {
            const float3 Aniso    = SampleTextureWithDefault(Material.AnisotropyId, UV, float4(1, 0.5, 1, 1)).rgb;
            const float2 Dir      = Aniso.rg * 2.0 - 1.0;
            float Sin, Cos;
            sincos(Material.AnisotropyRotation, Sin, Cos);
            const float2 Rotated  = float2(Cos * Dir.x - Sin * Dir.y, Sin * Dir.x + Cos * Dir.y);
            Layers.Anisotropy          = Material.Anisotropy * Aniso.b;
            Layers.AnisotropyDirection = dot(Rotated, Rotated) > 1e-6 ? normalize(Rotated) : float2(1, 0);
            Layers.AnisotropyDirection.y *= -1.0f; // bitangent flipped like the normal map, OpenGL to DX
        }

        [branch] if (Material.Transmission > 0)
        {
            Layers.Transmission       = Material.Transmission;
            Layers.TransmissionColour = Material.TransmissionColour * SampleTextureWithDefault(Material.TransmissionColourId, UV, float4(1, 1, 1, 1)).rgb;
        }

        // KHR_materials_iridescence: thickness texture in G
        [branch] if (Material.ThinFilmWeight > 0)
        {
            Layers.ThinFilmWeight    = Material.ThinFilmWeight;
            Layers.ThinFilmIOR       = Material.ThinFilmIOR;
            Layers.ThinFilmThickness = lerp(Material.ThinFilmThicknessMin, Material.ThinFilmThicknessMax, SampleTextureWithDefault(Material.ThinFilmId, UV, float4(1, 1, 1, 1)).g);
        }

        Layers.GlintWeight    = Material.GlintWeight;
        Layers.GlintDensity   = Material.GlintDensity;
        Layers.GlintRoughness = Material.GlintRoughness;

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
            float4                  AlbedoSample = SampleTextureWithDefault(Material.AlbedoId, UV, float4(1, 1, 1, 1));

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
        return SampleTextureWithDefault(Material.AlbedoId, UV, float4(1,1,1,1)).a * Material.AlbedoFactor.a;
    }

    bool SampleAlphaMaskHit(uint ObjectId, uint PrimitiveIndexValue, float3 Barycentrics, out float Alpha, out int ShadingMode, out float AlphaCutoff)
    {
        Alpha = 1.0f;
        ShadingMode = MATERIAL_SHADING_OPAQUE;
        AlphaCutoff = 0.5f;

        GPUSceneMeshCompact Mesh = GPUSceneMeshes[NonUniformResourceIndex(ObjectId)];
        if (Mesh.MaterialId == -1)
        {
            return false;
        }

        GPUSceneMaterialCompact Material = GPUSceneMaterials[NonUniformResourceIndex(Mesh.MaterialId)];
        ShadingMode = Material.ShadingMode;
        AlphaCutoff = Material.AlphaCutoff;

        if (Material.ShadingMode != MATERIAL_SHADING_MASKED)
        {
            return false;
        }

        Vertex Vert1 = FetchVertex(NonUniformResourceIndex(ObjectId), NonUniformResourceIndex(PrimitiveIndexValue * 3 + 0));
        Vertex Vert2 = FetchVertex(NonUniformResourceIndex(ObjectId), NonUniformResourceIndex(PrimitiveIndexValue * 3 + 1));
        Vertex Vert3 = FetchVertex(NonUniformResourceIndex(ObjectId), NonUniformResourceIndex(PrimitiveIndexValue * 3 + 2));

        float2 UV = Vert1.UV * Barycentrics.x + Vert2.UV * Barycentrics.y + Vert3.UV * Barycentrics.z;
        Alpha = SampleMaterialAlpha(Material, UV);
        return true;
    }

    bool ShouldIgnoreAlphaMaskedHit(uint ObjectId, uint PrimitiveIndexValue, float3 Barycentrics)
    {
        float Alpha;
        int ShadingMode;
        float AlphaCutoff;
        SampleAlphaMaskHit(ObjectId, PrimitiveIndexValue, Barycentrics, Alpha, ShadingMode, AlphaCutoff);
        return ShadingMode == MATERIAL_SHADING_MASKED && Alpha < AlphaCutoff;
    }
#endif // GPU_SCENE_NO_BINDINGS

} // namespace GPUScene

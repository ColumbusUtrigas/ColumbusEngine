#pragma once

#pragma pack_matrix(row_major)

#include "SkyCommon.hlsli"
#include "Common.hlsli"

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
	
    uint DebugFlags; // GPUSCENE_DEBUG_*
    uint _pad[2];
	
    SkySettings Sky;
	GPUVolumetricFogSettings VolumetricFog;
};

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
};

#define GPUSCENE_DEBUG_LIGHTMAP_DENSITY 1

#define GPULIGHT_FLAG_TWOSIDED         1
#define GPULIGHT_FLAG_SHADOW           2
#define GPULIGHT_FLAG_RAYTRACED_SHADOW 4
#define GPULIGHT_FLAG_BAKE_MIXED       8  // indirect lighting is baked into lightmaps
#define GPULIGHT_FLAG_BAKE_BAKED       16 // direct and indirect lighting are baked into lightmaps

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
    int3 _pad; // 80
};

#define GPUMATERIAL_FLAG_NORMAL_RG 1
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
};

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

    float4 SampleTextureWithDefault(int TextureId, float2 UV, float4 Default)
    {
        if (TextureId != -1)
        {
#if defined(MISS_SHADER) || defined(ANYHIT_SHADER) || defined(CLOSEST_HIT_SHADER) || defined(RAYGEN_SHADER)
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
    GPUMaterialSampledData SampleMaterial(GPUSceneMaterialCompact Material, float2 UV, float4 AlbedoSample)
    {
        GPUMaterialSampledData Result;
        Result.Albedo   = AlbedoSample.rgb * Material.AlbedoFactor.rgb;
        Result.Alpha    = AlbedoSample.a * Material.AlbedoFactor.a;
        Result.Emissive = SampleTextureWithDefault(Material.EmissiveId, UV, float4(1, 1, 1, 1)).rgb * Material.EmissiveFactor.rgb;

        float4 EncodedNormal = SampleTextureWithDefault(Material.NormalId, UV, float4(0.5, 0.5, 1, 0));

        if ((Material.Flags & GPUMATERIAL_FLAG_NORMAL_RG) != 0)
        {
            float2 NormalXY = EncodedNormal.rg * 2.0f - 1.0f;
            NormalXY.y *= -1.0f; // OpenGL to DX convention
            float NormalZ = sqrt(saturate(1.0f - dot(NormalXY, NormalXY)));
            Result.Normal = normalize(float3(NormalXY, NormalZ));
        }
        else
        {
            Result.Normal = normalize(EncodedNormal.rgb * 2.0f - 1.0f);
            Result.Normal.y *= -1.0f; // OpenGL to DX convention
        }

        float3 ORM = SampleTextureWithDefault(Material.OrmId, UV, float4(1, Material.Roughness, Material.Metallic, 1)).rgb;

        Result.Occlusion   = ORM.r;
        Result.Roughness   = ORM.g;
        Result.Metallic    = ORM.b;
        Result.ShadingMode = Material.ShadingMode;
        Result.AlphaCutoff = Material.AlphaCutoff;

        return Result;
    }

    GPUMaterialSampledData SampleMaterial(uint MaterialId, float2 UV)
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
        Result.ShadingMode = MATERIAL_SHADING_OPAQUE;
        Result.AlphaCutoff = 0.5;

        return Result;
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

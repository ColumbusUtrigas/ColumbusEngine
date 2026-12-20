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
    uint TextureFeedbackFrame;      // texture streaming feedback, see WriteTextureFeedback
    uint TextureFeedbackAnisotropy; // 0: no feedback, else the scene sampler's anisotropy
	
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

#define GPUSCENE_MESH_FLAG_MOTION_VALID   1u
#define GPUSCENE_MESH_DECAL_LAYERS_SHIFT  8u // 8 bits: HDecalLayers received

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
	uint Flags; // 264, GPUSCENE_MESH_FLAG_*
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
    uint   DecalStrengths0;    // MaterialDecalSettings as bytes: albedo, normal, roughness, metallic
    uint   DecalStrengths1;    // occlusion, emissive, layers
    int    _Pad0;              // 176
};

#define GPUMATERIAL_FLAG_TWO_SIDED      2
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
        Mesh.Flags = GPUSCENE_MESH_FLAG_MOTION_VALID;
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

        Result.Normal = DecodeMaterialNormal(SampleTextureWithDefault(Material.NormalId, UV, float4(0.5, 0.5, 1, 0)), IsTextureNormalRG(Material.NormalId));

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
            Layers.CoatNormal    = DecodeMaterialNormal(SampleTextureWithDefault(Material.CoatNormalId, UV, float4(0.5, 0.5, 1, 0)), IsTextureNormalRG(Material.CoatNormalId));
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

    // ConeWidth: the ray's footprint at the hit, see MaterialCoordsRayCone
    bool SampleAlphaMaskHit(uint ObjectId, uint PrimitiveIndexValue, float3 Barycentrics, float ConeWidth, float3 RayDirection, out float Alpha, out int ShadingMode, out float AlphaCutoff)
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

        const float3 P0 = mul(Mesh.Transform, float4(Vert1.Position, 1)).xyz;
        const float3 P1 = mul(Mesh.Transform, float4(Vert2.Position, 1)).xyz;
        const float3 P2 = mul(Mesh.Transform, float4(Vert3.Position, 1)).xyz;
        float2 UV = Vert1.UV * Barycentrics.x + Vert2.UV * Barycentrics.y + Vert3.UV * Barycentrics.z;
        MaterialCoords Coords = MaterialCoordsRayCone(UV, ConeWidth, RayDirection, P0, P1, P2, Vert1.UV, Vert2.UV, Vert3.UV);
        Alpha = SampleTextureWithDefault(Material.AlbedoId, Coords, float4(1, 1, 1, 1)).a * Material.AlbedoFactor.a;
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
#endif // GPU_SCENE_NO_BINDINGS

} // namespace GPUScene

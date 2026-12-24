#pragma once

// Decals (ADecal in Graphics/World.h): a material projected along the decal's local Y through its
// box, blended over the surface by the material's decal channel strengths.
//
// The CPU culls the scene's decals against the view and sorts them into blend order
// (GatherVisibleDecals); GPUSceneStruct.DecalsCount is how many. TiledLightsPrepare.hlsl gives
// every light tile (16x16 pixels and its depth range) a bitmask over that list, so a pixel visits
// only the decals whose box reaches its tile, lowest bit (first in blend order) first.
//
// Passes that apply decals define DECALS_BINDING and DECAL_TILES_BINDING (set 2) before including
// this, after GPUScene.hlsli and VisibilityBuffer.hlsli.

struct GPUSceneDecal
{
	float4x4 Model;
	float4x4 ModelInverse;
	int      MaterialId;   // material slot, -1 when not loaded
	uint     Layers;       // HDecalLayers it projects onto
	float    Opacity;
	float    CosFadeStart; // cos of the angle between surface normal and decal up where fading starts
	float    CosFadeEnd;
	uint     _Pad0, _Pad1, _Pad2; // scalars: a uint3 would align to 16 and break the 160 byte stride
};

static const uint DecalTileBits = 32;

uint GetDecalTileWordCount(uint DecalsCount)
{
	return max((DecalsCount + DecalTileBits - 1) / DecalTileBits, 1u);
}

// Channels a pass asks ApplyDecals for
#define DECAL_CHANNEL_ALBEDO    1u
#define DECAL_CHANNEL_NORMAL    2u
#define DECAL_CHANNEL_ROUGHNESS 4u
#define DECAL_CHANNEL_METALLIC  8u
#define DECAL_CHANNEL_OCCLUSION 16u
#define DECAL_CHANNEL_EMISSIVE  32u
#define DECAL_CHANNEL_LAYERS    64u
#define DECAL_CHANNEL_ALL       127u

// The material's decal strength of a channel (MaterialDecalSettings, packed as bytes)
float GetDecalStrength(GPUSceneMaterialCompact Material, uint Channel)
{
	const uint Index = firstbitlow(Channel);
	return Index < 4 ? UnpackByte(Material.DecalStrengths, Index) : UnpackByte(Material.ModeAndDecal, Index - 3);
}

#if defined(DECALS_BINDING)
#include "TiledLightsCommon.hlsli"

[[vk::binding(DECALS_BINDING, 2)]]     StructuredBuffer<GPUSceneDecal> Decals;
[[vk::binding(DECAL_TILES_BINDING, 2)]] StructuredBuffer<uint>         DecalTiles;

// What decals change: the sampled material, with the normal in world space
struct DecalSurface
{
	float3 Albedo;
	float3 Normal; // world space, unit
	float  Roughness;
	float  Metallic;
	float  Occlusion;
	float3 Emissive;
	MaterialLayers Layers;
};

DecalSurface MakeDecalSurface(GPUMaterialSampledData Material, float3 WorldNormal)
{
	DecalSurface Result;
	Result.Albedo    = Material.Albedo;
	Result.Normal    = WorldNormal;
	Result.Roughness = Material.Roughness;
	Result.Metallic  = Material.Metallic;
	Result.Occlusion = Material.Occlusion;
	Result.Emissive  = Material.Emissive;
	Result.Layers    = Material.Layers;
	return Result;
}

float3 DecalAxis(float4x4 Model, uint Axis)
{
	return float3(Model[0][Axis], Model[1][Axis], Model[2][Axis]);
}

// The decal's material coordinates at the surface; false when the decal does not cover it (outside
// its box, on layers the mesh does not receive, or without a material)
bool GetDecalCoords(GPUSceneDecal Decal, VisBufferSurface Surface, out GPUScene::MaterialCoords UV)
{
	const float3 Local = mul(Decal.ModelInverse, float4(Surface.Position, 1)).xyz;

	// projected along decal Y: U along X, V along Z
	UV.UV       = Local.xz + 0.5;
	UV.Ddx      = mul((float3x3)Decal.ModelInverse, Surface.PositionDdx).xz;
	UV.Ddy      = mul((float3x3)Decal.ModelInverse, Surface.PositionDdy).xz;
	UV.Explicit = true;

	return all(abs(Local) <= 0.5) && (Surface.DecalLayers & Decal.Layers) != 0 && Decal.MaterialId >= 0;
}

// The tile's decal bits, see TiledLightsPrepare.hlsl
uint GetDecalTileOffset(uint2 Pixel, uint Words)
{
	const uint2 TileCount = GetLightTileCount(GPUScene::GPUSceneScene[0].RenderSize);
	const uint2 Tile      = Pixel / LightTileSize;
	return (Tile.x + Tile.y * TileCount.x) * Words;
}

// One decal over the surface, when its box holds the pixel
void ApplyDecal(GPUSceneDecal Decal, inout DecalSurface Result, VisBufferSurface Surface, float3 GeometryNormal, uint Channels)
{
	GPUScene::MaterialCoords UV;
	if (!GetDecalCoords(Decal, Surface, UV))
	{
		return;
	}

	// fades where the surface turns from the projection, gone on surfaces facing away
	const float3 Up    = normalize(DecalAxis(Decal.Model, 1));
	const float  Angle = saturate((dot(GeometryNormal, Up) - Decal.CosFadeEnd) / max(Decal.CosFadeStart - Decal.CosFadeEnd, 1e-4));
	float Coverage = Decal.Opacity * Angle;
	if (Coverage <= 0)
	{
		return;
	}

	const GPUSceneMaterialCompact Material = GPUScene::GPUSceneMaterials[Decal.MaterialId];

	const float StrengthAlbedo = (Channels & DECAL_CHANNEL_ALBEDO) != 0 ? GetDecalStrength(Material, DECAL_CHANNEL_ALBEDO) : 0;
	float4 Albedo = Material.AlbedoFactor();
	if (Material.ShadingMode() != MATERIAL_SHADING_OPAQUE || StrengthAlbedo > 0)
	{
		Albedo *= GPUScene::SampleTextureWithDefault(Material.AlbedoId(), UV, float4(1, 1, 1, 1));
	}

	// coverage by the shading mode: Opaque fills the box, Masked cuts, the others blend by alpha
	if (Material.ShadingMode() == MATERIAL_SHADING_MASKED)
	{
		Coverage *= Albedo.a >= Material.AlphaCutoff() ? 1.0 : 0.0;
	}
	else if (Material.ShadingMode() != MATERIAL_SHADING_OPAQUE)
	{
		Coverage *= saturate(Albedo.a);
	}
	if (Coverage <= 0)
	{
		return;
	}

	Result.Albedo = lerp(Result.Albedo, Albedo.rgb, Coverage * StrengthAlbedo);

	const float StrengthNormal = (Channels & DECAL_CHANNEL_NORMAL) != 0 ? GetDecalStrength(Material, DECAL_CHANNEL_NORMAL) : 0;
	if (StrengthNormal > 0)
	{
		// the decal's frame laid onto the surface, so its detail follows slopes and curves
		const float3 Tangent   = normalize(DecalAxis(Decal.Model, 0));
		const float3 N         = Result.Normal;
		const float3 T         = normalize(Tangent - N * dot(N, Tangent) + 1e-6);
		const float3 B         = cross(N, T) * (dot(cross(N, T), DecalAxis(Decal.Model, 2)) < 0 ? -1.0 : 1.0);
		const float3 Encoded   = DecodeMaterialNormal(GPUScene::SampleTextureWithDefault(Material.NormalId(), UV, float4(0.5, 0.5, 1, 0)), GPUScene::IsTextureNormalRG(Material.NormalId()));
		const float3 DecalN    = normalize(T * Encoded.x + B * Encoded.y + N * Encoded.z);
		Result.Normal = normalize(lerp(N, DecalN, Coverage * StrengthNormal));
	}

	const float StrengthRoughness = (Channels & DECAL_CHANNEL_ROUGHNESS) != 0 ? GetDecalStrength(Material, DECAL_CHANNEL_ROUGHNESS) : 0;
	const float StrengthMetallic  = (Channels & DECAL_CHANNEL_METALLIC)  != 0 ? GetDecalStrength(Material, DECAL_CHANNEL_METALLIC)  : 0;
	const float StrengthOcclusion = (Channels & DECAL_CHANNEL_OCCLUSION) != 0 ? GetDecalStrength(Material, DECAL_CHANNEL_OCCLUSION) : 0;
	if (StrengthRoughness + StrengthMetallic + StrengthOcclusion > 0)
	{
		// as SampleMaterial reads it
		const float3 ORM = GPUScene::SampleTextureWithDefault(Material.OrmId(), UV, float4(1, Material.Roughness(), Material.Metallic(), 1)).rgb;
		Result.Roughness = lerp(Result.Roughness, ORM.g, Coverage * StrengthRoughness);
		Result.Metallic  = lerp(Result.Metallic,  ORM.b, Coverage * StrengthMetallic);
		Result.Occlusion = lerp(Result.Occlusion, lerp(1.0, ORM.r, Material.OcclusionStrength()), Coverage * StrengthOcclusion);
	}

	const float StrengthEmissive = (Channels & DECAL_CHANNEL_EMISSIVE) != 0 ? GetDecalStrength(Material, DECAL_CHANNEL_EMISSIVE) : 0;
	if (StrengthEmissive > 0)
	{
		const float3 Emissive = GPUScene::SampleTextureWithDefault(Material.EmissiveId(), UV, float4(1, 1, 1, 1)).rgb * Material.EmissiveFactor();
		Result.Emissive = lerp(Result.Emissive, Emissive, Coverage * StrengthEmissive);
	}

	const float StrengthLayers = (Channels & DECAL_CHANNEL_LAYERS) != 0 ? GetDecalStrength(Material, DECAL_CHANNEL_LAYERS) : 0;
	if (StrengthLayers > 0)
	{
		// weights blend; a layer the surface lacks takes the decal's parameters
		const float W = Coverage * StrengthLayers;
		MaterialLayers L = Result.Layers;
		const float CoatW = L.CoatWeight > 0 ? W : 1.0;
		L.CoatRoughness     = lerp(L.CoatRoughness, Material.CoatRoughness(), CoatW);
		L.CoatColour        = lerp(L.CoatColour, Material.CoatColour(), CoatW);
		L.CoatWeight        = lerp(L.CoatWeight, Material.CoatWeight(), W);
		const float FilmW   = L.ThinFilmWeight > 0 ? W : 1.0;
		L.ThinFilmThickness = lerp(L.ThinFilmThickness, Material.ThinFilmThicknessMax(), FilmW);
		L.ThinFilmIOR       = lerp(L.ThinFilmIOR, Material.ThinFilmIOR(), FilmW);
		L.ThinFilmWeight    = lerp(L.ThinFilmWeight, Material.ThinFilmWeight(), W);
		L.Retroreflectivity = lerp(L.Retroreflectivity, Material.Retroreflectivity(), W);
		Result.Layers = L;
	}
}

// Every decal of the pixel's tile over the surface, in blend order. GeometryNormal is the
// interpolated vertex normal, for the angle fade.
void ApplyDecals(inout DecalSurface Result, VisBufferSurface Surface, float3 GeometryNormal, uint2 Pixel, uint Channels)
{
	const uint DecalsCount = GPUScene::GPUSceneScene[0].DecalsCount;
	if (DecalsCount == 0 || Surface.DecalLayers == 0)
	{
		return;
	}

	const uint Words  = GetDecalTileWordCount(DecalsCount);
	const uint Offset = GetDecalTileOffset(Pixel, Words);

	for (uint Word = 0; Word < Words; Word++)
	{
		// The wave's decals: its pixels nearly always share a tile, and each tests its own box, so
		// the union only keeps the loop, the decal and its material in scalar registers
		uint Bits = WaveActiveBitOr(DecalTiles[Offset + Word]);
		while (Bits != 0)
		{
			const uint Bit = firstbitlow(Bits);
			Bits &= Bits - 1;
			ApplyDecal(Decals[Word * DecalTileBits + Bit], Result, Surface, GeometryNormal, Channels);
		}
	}
}
#endif

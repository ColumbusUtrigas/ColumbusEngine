#pragma pack_matrix(row_major)

// Sorts the screen's 8x8 tiles into the bins of ShadingTiles.hlsli, so each runs the version of
// the shading pass with only the features it has. Lean: per pixel it reads the visibility buffer
// and its material's flags (no surface is rebuilt), per tile it ORs them, and one thread checks
// the tile's lights for heavy ones (area lights, contact shadowed local lights) and appends the
// tile to its bin. Decals reaching the tile add the layers of their materials, when they blend them.

#include "GPUScene.hlsli"
#include "TiledLightsCommon.hlsli"
#include "ShadingTiles.hlsli"
#include "Decals.hlsli"

#define VISBUFFER_EMPTY 0u // as in VisibilityBuffer.hlsli

[[vk::binding(0, 2)]] Texture2D<uint2> VisBuffer;
#if USE_TILED_LIGHTS
[[vk::binding(1, 2)]] StructuredBuffer<uint> LightTiles;
#endif
[[vk::binding(2, 2)]] RWStructuredBuffer<uint> ShadingTiles; // ShadingBinCount lists of GetShadingTileCapacity
[[vk::binding(3, 2)]] RWByteAddressBuffer      ShadingArgs;  // ShadingBinCount dispatch commands, zeroed before
[[vk::binding(4, 2)]] StructuredBuffer<GPUSceneDecal> Decals;
[[vk::binding(5, 2)]] StructuredBuffer<uint>          DecalTiles;

// tile features, OR of its pixels
#define TILE_GEOMETRY     1u
#define TILE_LAYERS       2u
#define TILE_GLINTS_RETRO 4u
#define TILE_DECALS       8u

groupshared uint TileFeatures;

uint PixelFeatures(uint2 Pixel, uint2 RenderSize)
{
	if (any(Pixel >= RenderSize))
	{
		return 0;
	}

	const uint2 Ids = VisBuffer[Pixel];
	if (Ids.x == VISBUFFER_EMPTY)
	{
		return 0;
	}

	uint Features = TILE_GEOMETRY;
	const int MaterialId = GPUScene::LoadVisBufferMaterialId(Ids);
	if (MaterialId >= 0)
	{
		const int Flags = GPUScene::GPUSceneMaterials[MaterialId].Flags;
		Features |= (Flags & GPUMATERIAL_FLAG_LAYERS)       != 0 ? TILE_LAYERS       : 0u;
		Features |= (Flags & GPUMATERIAL_FLAG_GLINTS_RETRO) != 0 ? TILE_GLINTS_RETRO : 0u;
	}
	return Features;
}

// The features one word of the tile's decal bits adds: a decal blending layers (its material's
// Layers strength) needs the tier of its material's layers
uint DecalFeatures(uint2 Tile, uint2 RenderSize, uint WordIndex)
{
	const uint DecalsCount = GPUScene::GPUSceneScene[0].DecalsCount;
	const uint WordCount   = GetDecalTileWordCount(DecalsCount);
	if (DecalsCount == 0 || WordIndex >= WordCount)
	{
		return 0;
	}

	const uint2 DecalTile = Tile * ShadingTileSize / LightTileSize;
	uint Bits = DecalTiles[(DecalTile.x + DecalTile.y * GetLightTileCount(RenderSize).x) * WordCount + WordIndex];

	uint Features = Bits != 0 ? TILE_DECALS : 0u;
	while (Bits != 0)
	{
		const GPUSceneDecal Decal = Decals[WordIndex * DecalTileBits + firstbitlow(Bits)];
		Bits &= Bits - 1;

		if (Decal.MaterialId >= 0)
		{
			const GPUSceneMaterialCompact Material = GPUScene::GPUSceneMaterials[Decal.MaterialId];
			if (GetDecalStrength(Material, DECAL_CHANNEL_LAYERS) > 0)
			{
				Features |= (Material.Flags & GPUMATERIAL_FLAG_LAYERS)       != 0 ? TILE_LAYERS       : 0u;
				Features |= (Material.Flags & GPUMATERIAL_FLAG_GLINTS_RETRO) != 0 ? TILE_GLINTS_RETRO : 0u;
			}
		}
	}
	return Features;
}

// What only the HEAVY_LIGHTS versions of the shading pass evaluate
bool IsHeavyLight(uint LightIndex)
{
	const GPULight Light = GPUScene::GPUSceneLights[LightIndex];
	const bool Area    = Light.Type == GPULIGHT_RECTANGLE || Light.Type == GPULIGHT_DISC;
	const bool Contact = Light.Type != GPULIGHT_DIRECTIONAL && (Light.Flags & GPULIGHT_FLAG_CONTACT_SHADOW) != 0;
	return Area || Contact;
}

// Any heavy light that may touch the tile: of its 16x16 light tile, or of the scene
bool TileHasHeavyLights(uint2 Tile, uint2 RenderSize)
{
	const uint LightsCount = GPUScene::GPUSceneScene[0].LightsCount;
	const uint WordCount   = GetLightTileWordCount(LightsCount);

#if USE_TILED_LIGHTS
	const uint2 LightTile  = Tile * ShadingTileSize / LightTileSize;
	const uint  TileOffset = (LightTile.x + LightTile.y * GetLightTileCount(RenderSize).x) * WordCount;
#endif

	for (uint WordIndex = 0; WordIndex < WordCount; ++WordIndex)
	{
#if USE_TILED_LIGHTS
		uint LightMask = LightTiles[TileOffset + WordIndex];
#else
		const uint ValidBits = min(LightTileBits, LightsCount - WordIndex * LightTileBits);
		uint LightMask = ValidBits == LightTileBits ? 0xffffffffu : (1u << ValidBits) - 1;
#endif
		while (LightMask != 0)
		{
			const uint i = WordIndex * LightTileBits + firstbitlow(LightMask);
			LightMask &= LightMask - 1;
			if (IsHeavyLight(i))
			{
				return true;
			}
		}
	}
	return false;
}

[numthreads(8, 8, 1)]
void main(uint3 Group : SV_GroupID, uint3 GroupThread : SV_GroupThreadID, uint GroupIndex : SV_GroupIndex)
{
	const uint2 RenderSize = GPUScene::GPUSceneScene[0].RenderSize;

	if (GroupIndex == 0)
	{
		TileFeatures = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	// a decal word per thread: 64 threads, 2048 decals at most (GPUScene::MaxVisibleDecals)
	const uint Features = WaveActiveBitOr(PixelFeatures(Group.xy * ShadingTileSize + GroupThread.xy, RenderSize) | DecalFeatures(Group.xy, RenderSize, GroupIndex));
	if (WaveIsFirstLane())
	{
		InterlockedOr(TileFeatures, Features);
	}
	GroupMemoryBarrierWithGroupSync();

	if (GroupIndex != 0 || (TileFeatures & TILE_GEOMETRY) == 0)
	{
		return;
	}

	const uint Tier = (TileFeatures & TILE_GLINTS_RETRO) != 0 ? 2 : (TileFeatures & TILE_LAYERS) != 0 ? 1 : 0;
	const uint Bin  = ShadingBin(Tier, TileHasHeavyLights(Group.xy, RenderSize) ? 1 : 0, (TileFeatures & TILE_DECALS) != 0 ? 1 : 0);

	uint Slot;
	ShadingArgs.InterlockedAdd(Bin * ShadingArgsStride, 1, Slot);
	ShadingArgs.Store2(Bin * ShadingArgsStride + 4, uint2(1, 1));
	ShadingTiles[Bin * GetShadingTileCapacity(RenderSize) + Slot] = PackShadingTile(Group.xy);
}

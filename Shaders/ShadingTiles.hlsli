#pragma once

// Tile classification of the shading pass, see ShadingClassify.hlsl. Mirrored in GBuffer.cpp.
//
// Every 8x8 screen tile with geometry goes into one bin: its shading tier (the most complex
// material in it, decals' included: 0 base and transmission, 1 coat/film/anisotropy,
// 2 glints/retroreflection) times whether a heavy light touches it (rectangle, disc, or a local
// light with contact shadows) times whether a decal's box reaches its 16x16 decal tile. Each bin
// has a list of tiles and the indirect dispatch arguments for its version of the shading pass;
// all-sky tiles are in none.

static const uint ShadingTileSize    = 8;
static const uint ShadingTierCount   = 3;
static const uint ShadingBinCount    = ShadingTierCount * 4;
static const uint ShadingArgsStride  = 12; // VkDispatchIndirectCommand

uint ShadingBin(uint Tier, uint HeavyLights, uint Decals)
{
	return (Tier * 2 + HeavyLights) * 2 + Decals;
}

uint ShadingBinTier(uint Bin)   { return Bin / 4; }
uint ShadingBinHeavy(uint Bin)  { return (Bin >> 1) & 1; }
uint ShadingBinDecals(uint Bin) { return Bin & 1; }

uint2 GetShadingTileCount(uint2 RenderSize)
{
	return (RenderSize + ShadingTileSize - 1) / ShadingTileSize;
}

// Each bin's list has room for every tile of the screen
uint GetShadingTileCapacity(uint2 RenderSize)
{
	const uint2 Count = GetShadingTileCount(RenderSize);
	return Count.x * Count.y;
}

uint PackShadingTile(uint2 Tile)
{
	return Tile.x | (Tile.y << 16);
}

uint2 UnpackShadingTile(uint Packed)
{
	return uint2(Packed & 0xffff, Packed >> 16);
}

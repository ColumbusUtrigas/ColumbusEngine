#pragma once

// Screen region the RT shadow denoiser processes for one light: its tile bounding box from tile
// culling, plus the denoiser's read reach. Deferred lighting reads a light's mask only inside
// tiles that contain it, so nothing outside the box is ever consumed.
//
// Record layout (4 uints in LightTouched, cleared to 0, written by TiledLightsPrepare with
// InterlockedMax): 0xFFFF - MinTile.x, 0xFFFF - MinTile.y, MaxTile.x + 1, MaxTile.y + 1.
// A record of ~0u means "no record": the whole screen.

#include "../TiledLightsCommon.hlsli"

// Reach of the chain, in pixels: tile classification reads masks 8 px around its group, each of
// the 3 filter passes reads 4 px around its group. 8 + 3 * 4 = 20, so 24 keeps the final output
// exact inside the box.
static const uint RTShadowDenoiseMargin = 24;

// History is only valid where last frame's chain was exact for it: 8 + 4 (filter pass 0 writes
// the shadow history), plus 1 for the bilinear footprint.
static const uint RTShadowDenoiseHistoryInset = 13;

// Origin alignment: prepare groups cover 32x16 pixels, tile classification and filter 8x8.
static const uint2 RTShadowDenoiseAlign = uint2(32, 16);

struct RTShadowDenoiseRect
{
	uint2 Min; // inclusive, pixels
	uint2 Max; // exclusive, pixels
};

RTShadowDenoiseRect ReadRTShadowDenoiseRect(StructuredBuffer<uint> Records, uint Record, uint2 Size)
{
	RTShadowDenoiseRect Rect;
	Rect.Min = 0;
	Rect.Max = Size;

	if (Record == 0xffffffffu)
	{
		return Rect;
	}

	const uint4 Raw = uint4(Records[Record], Records[Record + 1], Records[Record + 2], Records[Record + 3]);

	if (Raw.z == 0) // untouched
	{
		Rect.Max = 0;
		return Rect;
	}

	const int2 Min = int2((0xFFFFu - Raw.xy) * LightTileSize) - int(RTShadowDenoiseMargin);
	const int2 Max = int2(Raw.zw * LightTileSize) + int(RTShadowDenoiseMargin);

	Rect.Min = uint2(max(Min, 0)) / RTShadowDenoiseAlign * RTShadowDenoiseAlign;
	Rect.Max = min(uint2(max(Max, 0)), Size);
	return Rect;
}

bool IsRTShadowDenoiseRectEmpty(RTShadowDenoiseRect Rect)
{
	return any(Rect.Min >= Rect.Max);
}

// Offsets an indirect launch (which starts at the box origin) to screen groups, and reports
// whether the group overlaps the box. Uniform per group, so callers may return before barriers.
bool MapRTShadowDenoiseGroup(RTShadowDenoiseRect Rect, uint Indirect, uint2 GroupPixels, inout uint2 GroupId)
{
	if (Indirect != 0)
	{
		GroupId += Rect.Min / GroupPixels;
	}

	const uint2 First = GroupId * GroupPixels;
	return !IsRTShadowDenoiseRectEmpty(Rect) && all(First < Rect.Max) && all(First + GroupPixels > Rect.Min);
}

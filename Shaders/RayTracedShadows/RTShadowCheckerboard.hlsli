#pragma once

#include "../Common.hlsli"

// Checkerboard RT shadows for denoised lights. Each frame half of the pixels trace, alternating
// frame to frame. An untraced pixel takes the 0/1 sample of its partner, a horizontal or vertical
// neighbour in the same 2x2 block. Copying one sample, rather than averaging several, keeps the
// value binary with the noise the denoiser's variance estimate expects.
//
// A pixel whose partner is on another surface (depth jump, sky, or off screen) traces itself, so
// shadows do not bleed across silhouettes. The trace shader and the denoiser's prepare pass both
// evaluate these rules and must agree, so they live here.

// Relative raw-depth difference two partners may have. With reverse Z, raw depth is roughly
// proportional to 1 / view depth, so this is about a 5% view-depth jump.
static const float RTShadowCheckerboardDepthTolerance = 0.05;

uint RTShadowCheckerboardHash(uint Value)
{
	Value ^= Value >> 16;
	Value *= 0x7feb352du;
	Value ^= Value >> 15;
	Value *= 0x846ca68bu;
	Value ^= Value >> 16;
	return Value;
}

// Both pixels of a pair compute the same direction (it depends on the 2x2 block), so the
// relation is mutual: the active one traces for both. 2x2 blocks never cross light tiles.
uint2 GetRTShadowCheckerboardPartner(uint2 Pixel, uint Frame)
{
	const uint2 Block = Pixel >> 1;
	const uint  Hash  = RTShadowCheckerboardHash(Block.x * 0x9E3779B1u ^ RTShadowCheckerboardHash(Block.y ^ (Frame * 0x85EBCA77u)));
	return Pixel ^ ((Hash & 1) != 0 ? uint2(1, 0) : uint2(0, 1));
}

bool IsRTShadowCheckerboardActive(uint2 Pixel, uint Frame)
{
	return ((Pixel.x + Pixel.y + Frame) & 1) == 0;
}

// Whether the pair can share one sample. Depths are raw device depths (reverse Z, sky is 0).
bool CanShareRTShadowSample(float Depth, float PartnerDepth, bool PartnerOnScreen)
{
	if (!PartnerOnScreen || Depth <= DEVICE_DEPTH_SKY_EPSILON || PartnerDepth <= DEVICE_DEPTH_SKY_EPSILON)
	{
		return false;
	}

	return abs(Depth - PartnerDepth) <= RTShadowCheckerboardDepthTolerance * max(Depth, PartnerDepth);
}

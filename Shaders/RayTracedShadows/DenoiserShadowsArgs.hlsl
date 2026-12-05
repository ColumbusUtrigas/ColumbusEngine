// Indirect dispatch arguments for the RT shadow denoiser, one record per dense light index.
// Each light's passes launch only over its screen box (see DenoiserShadowsRect.hlsli); a light
// that touches no tile launches no groups at all.

#include "DenoiserShadowsRect.hlsli"

[[vk::binding(0, 0)]] StructuredBuffer<uint>   LightTouched;
[[vk::binding(1, 0)]] RWStructuredBuffer<uint> Args;

[[vk::push_constant]]
struct _Params
{
	uint  LightCount;
	uint  FirstRectRecord; // this frame's record of light 0; records are 4 uints apart
	uint2 RenderSize;
} Params;

// Mirrored by RTShadowDenoiseArgsStride in RayTracedShadows.cpp (in u32s).
static const uint ArgsStride = 6;

[numthreads(64, 1, 1)]
void main(uint3 DispatchId : SV_DispatchThreadID)
{
	const uint LightIndex = DispatchId.x;

	if (LightIndex >= Params.LightCount)
	{
		return;
	}

	const RTShadowDenoiseRect Rect = ReadRTShadowDenoiseRect(LightTouched, Params.FirstRectRecord + LightIndex * 4, Params.RenderSize);
	const bool  Empty   = IsRTShadowDenoiseRectEmpty(Rect);
	const uint2 Extent  = Empty ? 0 : Rect.Max - Rect.Min;
	const uint2 Prepare = (Extent + uint2(31, 15)) / uint2(32, 16);
	const uint2 Tiles   = (Extent + 7) / 8;
	const uint  Base    = LightIndex * ArgsStride;

	// Group counts of zero are a valid no-op dispatch.
	Args[Base + 0] = Prepare.x;
	Args[Base + 1] = Prepare.y;
	Args[Base + 2] = Empty ? 0 : 1;
	Args[Base + 3] = Tiles.x;
	Args[Base + 4] = Tiles.y;
	Args[Base + 5] = Empty ? 0 : 1;
}

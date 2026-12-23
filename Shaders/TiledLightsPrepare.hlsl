// Light and decal tiles: for every 16x16 pixel tile and its depth range, a bitmask over the lights
// and one over the view's visible decals (Decals.hlsli).
#define GPU_SCENE_NO_BINDINGS
#include "GPUScene.hlsli"
#include "TiledLightsCommon.hlsli"
#include "Decals.hlsli"

[[vk::binding(0, 0)]] Texture2D<float> Depth;
[[vk::binding(1, 0)]] StructuredBuffer<GPULight> Lights;
[[vk::binding(2, 0)]] StructuredBuffer<GPUSceneStruct> Scene;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint> Tiles;
// This frame's half of the persistent per-light "touches any tile" bitmask and per-light tile
// bounding boxes, both cleared beforehand. Box layout: RayTracedShadows/DenoiserShadowsRect.hlsli.
[[vk::binding(4, 0)]] RWStructuredBuffer<uint> Touched;
[[vk::binding(5, 0)]] StructuredBuffer<GPUSceneDecal> Decals;
[[vk::binding(6, 0)]] RWStructuredBuffer<uint> DecalTiles;
#if WATER
// Once more for the tiles with water: what the lights reach from the bed up to the surface, no decals
[[vk::binding(7, 0)]] Texture2D<float> FrontDepth;
groupshared uint HasWater;
#endif

[[vk::push_constant]]
struct _Params
{
	uint TouchedWordOffset;
	uint RectWordOffset;
	uint BuildLightTiles; // 0 when r.TiledLights is off: decal tiles only
	uint _Pad0;
	uint2 FirstTile;
} Params;

// Grows the light's box to include this tile. Every field only grows, so a stale plain load
// can only cause a redundant atomic, never a missed one; it saves most of the contention.
void GrowLightRect(uint LightId, uint2 Tile)
{
	const uint  Base  = Params.RectWordOffset + LightId * 4;
	const uint4 Value = uint4(0xFFFFu - Tile, Tile + 1);

	[unroll]
	for (uint i = 0; i < 4; ++i)
	{
		if (Touched[Base + i] < Value[i])
		{
			InterlockedMax(Touched[Base + i], Value[i]);
		}
	}
}

static const uint LightsPerGroup = LightTileSize * LightTileSize;
static const uint WordsPerGroup  = LightsPerGroup / LightTileBits;

groupshared uint MinDepth;
groupshared uint MaxDepth;
groupshared uint LightMasks[WordsPerGroup]; // also the decal masks, after the lights

groupshared float3 TileCenter;
groupshared float3 TileExtent;
groupshared float4 TilePlanes[4];

float4 NormalizePlane(float4 Plane)
{
	return Plane * rsqrt(dot(Plane.xyz, Plane.xyz));
}

void PrepareTileBounds(uint2 TileId)
{
	const uint2 RenderSize = Scene[0].RenderSize;
	const uint2 PixelMin   = TileId * LightTileSize;
	const uint2 PixelMax   = min(PixelMin + LightTileSize, RenderSize);
	const float2 NdcMin    = ScreenUVToNDC(float2(PixelMin) / RenderSize);
	const float2 NdcMax    = ScreenUVToNDC(float2(PixelMax) / RenderSize);

	float3 BoundsMin = float3(1e30, 1e30, 1e30);
	float3 BoundsMax = -BoundsMin;

	[unroll]
	for (uint i = 0; i < 8; ++i)
	{
		const float2 Ndc        = float2((i & 1) ? NdcMax.x : NdcMin.x, (i & 2) ? NdcMax.y : NdcMin.y);
		const float  DepthValue = asfloat((i & 4) ? MaxDepth : MinDepth);
		const float3 Position   = ReconstructViewPositionFromDepthNDC(Ndc, DepthValue, Scene[0].CameraCur.InverseProjectionMatrix);
		BoundsMin = min(BoundsMin, Position);
		BoundsMax = max(BoundsMax, Position);
	}

	TileCenter = (BoundsMin + BoundsMax) * 0.5;
	TileExtent = (BoundsMax - BoundsMin) * 0.5 + 0.001;

	const float4x4 Projection = Scene[0].CameraCur.ProjectionMatrix;
	TilePlanes[0] = NormalizePlane(Projection[0] - NdcMin.x * Projection[3]);
	TilePlanes[1] = NormalizePlane(NdcMax.x * Projection[3] - Projection[0]);
	TilePlanes[2] = NormalizePlane(Projection[1] - NdcMax.y * Projection[3]);
	TilePlanes[3] = NormalizePlane(NdcMin.y * Projection[3] - Projection[1]);
}

bool LightIntersectsTile(GPULight Light)
{
	if (Light.Type == GPULIGHT_DIRECTIONAL)
	{
		return true;
	}

	const float3 Position  = mul(Scene[0].CameraCur.ViewMatrix, float4(Light.Position.xyz, 1)).xyz;
	const float3 Direction = mul((float3x3)Scene[0].CameraCur.ViewMatrix, Light.Direction.xyz);

	if (Light.Type == GPULIGHT_RECTANGLE || Light.Type == GPULIGHT_DISC)
	{
		// LTC has no finite range cutoff. Only the non-emitting half-space can be rejected.
		if ((Light.Flags & GPULIGHT_FLAG_TWOSIDED) != 0)
		{
			return true;
		}

		return dot(Direction, TileCenter - Position) + dot(abs(Direction), TileExtent) >= -0.001;
	}

	if (Light.Type != GPULIGHT_POINT && Light.Type != GPULIGHT_SPOT)
	{
		return false; // Deferred lighting does not shade other light types yet.
	}

	if (Light.Range <= 0)
	{
		return false;
	}

	const float  Radius     = Light.Range + max(0.001, abs(Position.z) * 1e-5);
	const float3 Separation = max(abs(Position - TileCenter) - TileExtent, 0);

	if (dot(Separation, Separation) > Radius * Radius)
	{
		return false;
	}

	[unroll]
	for (uint i = 0; i < 4; ++i)
	{
		if (dot(TilePlanes[i].xyz, Position) + TilePlanes[i].w < -Radius)
		{
			return false;
		}
	}

	if (Light.Type == GPULIGHT_SPOT && Light.SizeOrSpotAngles.y > 0)
	{
		const float3 ToTile = TileCenter - Position;
		const float3 Axis   = -normalize(Direction);
		const float  Axial  = dot(ToTile, Axis);
		const float  Radial = length(ToTile - Axis * Axial);
		const float  Cosine = Light.SizeOrSpotAngles.y;
		const float  Sine   = sqrt(saturate(1 - Cosine * Cosine));

		const float TileRadius = length(TileExtent);

		// A sphere enclosing the tile makes both cone tests conservative.
		if (Axial + TileRadius < 0 || Cosine * Radial - Sine * Axial > TileRadius)
		{
			return false;
		}
	}

	return true;
}

float3 DecalAxisView(float4x4 Model, uint Axis)
{
	// half the box along the axis, in view space
	return mul((float3x3)Scene[0].CameraCur.ViewMatrix, float3(Model[0][Axis], Model[1][Axis], Model[2][Axis]) * 0.5);
}

// The decal's box against the tile's view space box (on both boxes' axes) and side planes
bool DecalIntersectsTile(GPUSceneDecal Decal)
{
	const float3 Center = mul(Scene[0].CameraCur.ViewMatrix, float4(Decal.Model[0][3], Decal.Model[1][3], Decal.Model[2][3], 1)).xyz;
	const float3 Axes[3] = { DecalAxisView(Decal.Model, 0), DecalAxisView(Decal.Model, 1), DecalAxisView(Decal.Model, 2) };
	const float3 Offset  = Center - TileCenter;

	// the tile box's axes
	const float3 DecalExtent = abs(Axes[0]) + abs(Axes[1]) + abs(Axes[2]);
	if (any(abs(Offset) > TileExtent + DecalExtent))
	{
		return false;
	}

	// the decal box's axes
	[unroll]
	for (uint i = 0; i < 3; ++i)
	{
		const float  HalfLength = length(Axes[i]);
		const float3 Axis       = Axes[i] / max(HalfLength, 1e-6);
		if (abs(dot(Offset, Axis)) > HalfLength + dot(TileExtent, abs(Axis)))
		{
			return false;
		}
	}

	// the tile frustum's sides
	[unroll]
	for (uint p = 0; p < 4; ++p)
	{
		const float3 N      = TilePlanes[p].xyz;
		const float  Radius = abs(dot(N, Axes[0])) + abs(dot(N, Axes[1])) + abs(dot(N, Axes[2]));
		if (dot(N, Center) + TilePlanes[p].w < -Radius)
		{
			return false;
		}
	}

	return true;
}

[numthreads(LightTileSize, LightTileSize, 1)]
void main(uint3 Group : SV_GroupID, uint3 Thread : SV_DispatchThreadID, uint GroupIndex : SV_GroupIndex)
{
	const uint2 GroupId  = Group.xy + Params.FirstTile;
	const uint2 ThreadId = Thread.xy + Params.FirstTile * LightTileSize;
	const uint WordsPerTile = GetLightTileWordCount(Scene[0].LightsCount);
	const uint TileIndex    = GroupId.x + GroupId.y * GetLightTileCount(Scene[0].RenderSize).x;
	const uint TileOffset   = TileIndex * WordsPerTile;

	if (GroupIndex == 0)
	{
		MinDepth = asuint(1.0);
		MaxDepth = 0;
#if WATER
		HasWater = 0;
#endif
	}

	GroupMemoryBarrierWithGroupSync();

	const bool  Inside     = all(ThreadId < uint2(Scene[0].RenderSize));
	const float DepthValue = Inside ? Depth[ThreadId] : 0;
#if WATER
	const float Front = Inside ? FrontDepth[ThreadId] : 0;
	if (Front != DepthValue)
	{
		InterlockedOr(HasWater, 1);
	}

	GroupMemoryBarrierWithGroupSync();

	if (HasWater == 0)
	{
		return;
	}
#endif

	if (Inside)
	{
		if (IsSceneDepth(DepthValue))
		{
			InterlockedMin(MinDepth, asuint(DepthValue));
			InterlockedMax(MaxDepth, asuint(DepthValue));
		}
#if WATER
		if (Front != DepthValue)
		{
			InterlockedMin(MinDepth, asuint(Front));
			InterlockedMax(MaxDepth, asuint(Front));
		}
#endif
	}

	GroupMemoryBarrierWithGroupSync();

	const uint DecalWords      = GetDecalTileWordCount(Scene[0].DecalsCount);
	const uint DecalTileOffset = TileIndex * DecalWords;

	// These branches are uniform across the group. Clear every word, including empty scenes.
	const bool EmptyTile = MaxDepth == 0;
	if (Params.BuildLightTiles != 0 && (EmptyTile || Scene[0].LightsCount == 0))
	{
		for (uint i = GroupIndex; i < WordsPerTile; i += LightsPerGroup)
		{
			Tiles[TileOffset + i] = 0;
		}
	}
#if !WATER
	if (EmptyTile || Scene[0].DecalsCount == 0)
	{
		for (uint i = GroupIndex; i < DecalWords; i += LightsPerGroup)
		{
			DecalTiles[DecalTileOffset + i] = 0;
		}
	}
#endif
	if (EmptyTile)
	{
		return;
	}

	if (GroupIndex == 0)
	{
		PrepareTileBounds(GroupId);
	}

	GroupMemoryBarrierWithGroupSync();

	// Process batches instead of imposing a maximum number of lights per tile.
	const uint LightWords = Params.BuildLightTiles != 0 && Scene[0].LightsCount != 0 ? WordsPerTile : 0;
	for (uint FirstWord = 0; FirstWord < LightWords; FirstWord += WordsPerGroup)
	{
		if (GroupIndex < WordsPerGroup)
		{
			LightMasks[GroupIndex] = 0;
		}

		GroupMemoryBarrierWithGroupSync();

		const uint LightId = FirstWord * LightTileBits + GroupIndex;

		if (LightId < Scene[0].LightsCount)
		{
			if (LightIntersectsTile(Lights[LightId]))
			{
				InterlockedOr(LightMasks[GroupIndex / LightTileBits], 1u << (GroupIndex % LightTileBits));
				GrowLightRect(LightId, GroupId.xy);
			}
		}

		GroupMemoryBarrierWithGroupSync();

		if (GroupIndex < WordsPerGroup && FirstWord + GroupIndex < WordsPerTile)
		{
			const uint Mask = LightMasks[GroupIndex];
			Tiles[TileOffset + FirstWord + GroupIndex] = Mask;

			if (Mask != 0)
			{
				InterlockedOr(Touched[Params.TouchedWordOffset + FirstWord + GroupIndex], Mask);
			}
		}

		GroupMemoryBarrierWithGroupSync();
	}

#if !WATER
	// Decals, the same way; the bit order is the blend order
	const uint DecalsCount = Scene[0].DecalsCount;
	for (uint FirstWord = 0; FirstWord < (DecalsCount != 0 ? DecalWords : 0); FirstWord += WordsPerGroup)
	{
		if (GroupIndex < WordsPerGroup)
		{
			LightMasks[GroupIndex] = 0;
		}

		GroupMemoryBarrierWithGroupSync();

		const uint DecalId = FirstWord * DecalTileBits + GroupIndex;
		if (DecalId < DecalsCount && DecalIntersectsTile(Decals[DecalId]))
		{
			InterlockedOr(LightMasks[GroupIndex / DecalTileBits], 1u << (GroupIndex % DecalTileBits));
		}

		GroupMemoryBarrierWithGroupSync();

		if (GroupIndex < WordsPerGroup && FirstWord + GroupIndex < DecalWords)
		{
			DecalTiles[DecalTileOffset + FirstWord + GroupIndex] = LightMasks[GroupIndex];
		}

		GroupMemoryBarrierWithGroupSync();
	}
#endif
}

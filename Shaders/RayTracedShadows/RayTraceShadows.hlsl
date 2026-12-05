struct Payload
{
	float HitDistance;
	float Alpha;
	int ShadingMode;
	float AlphaCutoff;
};

#define PAYLOAD_TYPE Payload
#define PAYLOAD_HAS_ALPHA_MASK 1

#include "../GPUScene.hlsli"

#ifdef RAYGEN_SHADER
#include "../Common.hlsli"
#include "../RayTracingLightSampling.hlsli"
#include "../RayTracingAlphaMask.hlsli"

#include "../TiledLightsCommon.hlsli"

#define SET 2

// INPUTS
[[vk::binding(0, SET)]] RaytracingAccelerationStructure AccelerationStructure;
[[vk::binding(1, SET)]] Texture2D<float>  InputDepth;

// OUTPUTS
#if FUSED
// Capacity matches RTShadowMaskDescriptorCount and deferred lighting.
[[vk::binding(3, SET)]] [[vk::image_format("r8")]] RWTexture2D<float> OutputShadows[1000];
[[vk::binding(2, SET)]] StructuredBuffer<uint> LightTiles;
#else
[[vk::binding(2, SET)]] [[vk::image_format("r8")]] RWTexture2D<float> OutputShadows[1];
#endif

#if PACKED
struct ShadowOutputModes
{
	uint4 PackedBits[8];
};

[[vk::binding(0, 3)]] ConstantBuffer<ShadowOutputModes> OutputModes;
[[vk::binding(1, 3)]] [[vk::image_format("r32ui")]] RWTexture2D<uint> PackedShadows[1000];
#endif

bool IsPackedOutput(uint Index)
{
#if PACKED
	return (OutputModes.PackedBits[Index / 128][(Index / 32) % 4] & (1u << (Index % 32))) != 0;
#else
	return false;
#endif
}

void WriteShadow(uint Index, uint2 Pixel, float Visibility)
{
#if PACKED
	if (IsPackedOutput(Index))
	{
		if (Visibility > 0.01)
		{
			const uint Bit = 1u << ((Pixel.y % 4) * 8 + Pixel.x % 8);
			InterlockedOr(PackedShadows[NonUniformResourceIndex(Index)][Pixel / uint2(8, 4)], Bit);
		}

		return;
	}
#endif

	OutputShadows[NonUniformResourceIndex(Index)][Pixel] = Visibility;
}

[[vk::push_constant]]
struct _Params
{
	uint Random;
	uint LightId;
	uint ShadowCount;
} Params;

float TraceLightShadow(GPULight Light, float3 Origin, float RayBias, uint RngState)
{
	RayTracedLightSample LightSample = SampleRayTracedLight(Light, Origin, Random::UniformDistrubition2d(RngState));

	if (!LightSample.Valid)
	{
		return 0.0;
	}

	float3 Direction = normalize(LightSample.Direction);
	return TraceShadowRayWithAlphaMask(AccelerationStructure, Origin + Direction * RayBias, Direction, LightSample.Distance, RAY_FLAG_FORCE_OPAQUE, true);
}

[shader("raygeneration")]
void RayGen()
{
	const uint2 Pixel      = DispatchRaysIndex().xy;
	const uint2 RenderSize = GPUScene::GPUSceneScene[0].RenderSize;

#if PACKED
	if (any(Pixel >= RenderSize))
	{
		// The compaction shader treats padding lanes as lit, so preserve those bits too.
		for (uint i = 0; i < Params.ShadowCount; i++)
		{
			if (IsPackedOutput(i))
			{
				WriteShadow(i, Pixel, 1.0);
			}
		}

		return;
	}
#endif

	const float Depth = InputDepth[Pixel];

#if FUSED
	// Every pixel is defined, including sky and tiles that no longer contain this light.
	for (uint i = 0; i < Params.ShadowCount; i++)
	{
		if (!IsPackedOutput(i))
		{
			WriteShadow(i, Pixel, 0.0);
		}
	}

	if (IsSkyDepth(Depth))
	{
		return;
	}
#else
	if (IsSkyDepth(Depth))
	{
		WriteShadow(0, Pixel, 0.0);
		return;
	}
#endif

	const float3 Origin = ReconstructWorldPositionFromDepth(Pixel, Depth, RenderSize, GPUScene::GPUSceneScene[0].CameraCur.InverseViewProjectionMatrix);
	const float RayBias = max(0.02, 0.0002 * distance(Origin, GPUScene::GPUSceneScene[0].CameraCur.CameraPosition.xyz));
	const uint RngState = Random::Hash(Random::Hash(Pixel.x) + Random::Hash(Pixel.y) + Params.Random);

#if FUSED
	const uint  WordCount  = GetLightTileWordCount(GPUScene::GPUSceneScene[0].LightsCount);
	const uint2 Tile       = Pixel / LightTileSize;
	const uint  TileOffset = (Tile.x + Tile.y * GetLightTileCount(RenderSize).x) * WordCount;

	for (uint WordIndex = 0; WordIndex < WordCount; WordIndex++)
	{
		uint LightMask = LightTiles[TileOffset + WordIndex];

		while (LightMask != 0)
		{
			const uint LightId = WordIndex * LightTileBits + firstbitlow(LightMask);
			LightMask &= LightMask - 1;
			GPULight Light = GPUScene::GPUSceneLights[LightId];

			if (Light.RTShadowMaskIndex == 0xffffffffu)
			{
				continue;
			}

			const uint LightRngState = Random::Hash(RngState + Random::Hash(LightId));
			WriteShadow(Light.RTShadowMaskIndex, Pixel, TraceLightShadow(Light, Origin, RayBias, LightRngState));
		}
	}
#else
	GPULight Light = GPUScene::GPUSceneLights[Params.LightId];
	WriteShadow(0, Pixel, (Light.Flags & GPULIGHT_FLAG_SHADOW) != 0 ? TraceLightShadow(Light, Origin, RayBias, RngState) : 1.0);
#endif
}

#endif

[shader("miss")]
void Miss(inout Payload payload)
{
	payload.HitDistance = -1.0;
}

[shader("closesthit")]
void ClosestHit(inout Payload payload, BuiltInTriangleIntersectionAttributes attrib)
{
	payload.HitDistance = RayTCurrent();
	payload.Alpha = 1.0f;
	payload.ShadingMode = MATERIAL_SHADING_OPAQUE;
	payload.AlphaCutoff = 0.5f;

	float3 barycentrics = float3(1.0f - attrib.barycentrics.x - attrib.barycentrics.y, attrib.barycentrics.x, attrib.barycentrics.y);
	GPUScene::SampleAlphaMaskHit(InstanceID(), PrimitiveIndex(), barycentrics, payload.Alpha, payload.ShadingMode, payload.AlphaCutoff);
}

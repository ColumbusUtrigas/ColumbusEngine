// Light in the fog from all around: a ray in one direction for each cell of a coarser grid, blended over many frames.
// It brings the sky's, or what the radiance cache knows of the surface it meets: rooms stay dark, and a lit
// room's fog gets the colour of its walls. See Fog.hlsli

struct RayPayload
{
	float3 Colour;
	float3 Emissive;
	float  HitDistance;
	float3 Normal;
	uint   ObjectId;
	float2 RoughnessMetallic;
};

#if USE_SHARC
#define SHARC_UPDATE 0
#define SHARC_QUERY 1
#include "../RadianceCache/RadianceCache.hlsli"
#endif

#include "../GPUScene.hlsli"
#include "../Common.hlsli"
#include "../SkyCommon.hlsli"

#ifdef RAYGEN_SHADER
#include "../BlueNoise.hlsli"
#include "Fog.hlsli"

#define SET 2

[[vk::binding(0, SET)]] RaytracingAccelerationStructure AccelerationStructure;
[[vk::binding(1, SET)]] Texture2D<float>                Farthest;
[[vk::binding(2, SET)]] Texture3D<float4>               History; // a: how much is known, 1 for all
[[vk::binding(3, SET)]] SamplerState                    Linear;
[[vk::binding(4, SET)]] [[vk::image_format("rgba16f")]] RWTexture3D<float4> Output;

[[vk::push_constant]]
struct _Params
{
	uint  FrameIndex;
	float HistoryWeight;
	float PreviousSliceStart;
	float PreviousSliceScale;
} Params;

[shader("raygeneration")]
void RayGen()
{
	const uint3 Cell = DispatchRaysIndex().xyz;
	const float3 Size = float3(DispatchRaysDimensions().xyz);
	const GPUSceneStruct Scene = GPUScene::GPUSceneScene[0];
	const GPUFog Fog = Scene.VolumetricFog;

	// Seen at all? The grid's cells it is for, and one more that is blended with them
	const int2 First = int2(Cell.xy * FOG_SKY_SCALE);
	float Farthest4 = 0;
	for (int i = 0; i < 9; i++)
	{
		Farthest4 = max(Farthest4, Farthest[clamp(First + int2(i % 3, i / 3) * 2 - 1, 0, Fog.Grid.xy - 1)]);
	}
	if (FogDistance(Fog, max((float(Cell.z) - 1) * FOG_SKY_SCALE, 0)) > Farthest4)
	{
		Output[Cell] = 0;
		return;
	}

	const float3 Camera = Scene.CameraCur.CameraPosition.xyz;
	const float2 Blue   = BlueNoise2(Cell.xy + Cell.z * uint2(23, 41));
	const float  Middle = FogDistance(Fog, (Cell.z + 0.5) / Size.z * Fog.Grid.z);
	const float3 Centre = Camera + FogRay(Scene.CameraCur, (Cell.xy + 0.5) / Size.xy) * Middle;

	float4 Before = 0;
	if (Params.HistoryWeight > 0)
	{
		const float4 Clip = mul(Scene.CameraPrev.ViewProjectionMatrix, float4(Centre, 1));
		const float2 Past = ClipToScreenUV(Clip);
		if (Clip.w > 0 && all(Past >= 0) && all(Past <= 1))
		{
			const float Slice = log(1 + distance(Centre, Scene.CameraPrev.CameraPosition.xyz) / Params.PreviousSliceStart) / Params.PreviousSliceScale;
			if (Slice < Fog.Grid.z)
			{
				Before = max(History.SampleLevel(Linear, float3(Past, Slice / Fog.Grid.z), 0), 0);
			}
		}
	}

	const uint Rays = Before.a > 0.05 ? 1 : 6;
	float3 Sum = 0;
	for (uint Index = 0; Index < Rays; Index++)
	{
		// Even over the sphere. From in front of the surfaces its middle may be behind
		const float2 Xi     = frac(Blue + (Params.FrameIndex + Index * 7) * float2(0.7548776662, 0.5698402910));
		const float  Up     = 1 - 2 * Xi.x;
		const float  Across = sqrt(max(1 - Up * Up, 0));

		RayDesc Ray;
		Ray.Origin    = Camera + normalize(Centre - Camera) * min(Middle, max(Farthest4 - 0.05, 0));
		Ray.Direction = float3(Across * cos(TWO_PI * Xi.y), Up, Across * sin(TWO_PI * Xi.y));
		Ray.TMin      = 0.02;
		Ray.TMax      = 5000;

		RayPayload Hit = (RayPayload)0;
		TraceRay(AccelerationStructure, RAY_FLAG_FORCE_OPAQUE, RT_INSTANCE_MASK_VISIBLE, 0, 0, 0, Ray, Hit);

#if USE_SHARC
		Sum += Hit.Colour + Hit.Emissive;
#else
		Sum += Hit.HitDistance < 0 ? Hit.Colour : Hit.Emissive;
#endif
	}
	float3 Around = Sum / Rays;
	Around = any(!isfinite(Around)) ? 0 : min(Around, 1000.0);

	float4 Result = float4(Around, 1);
	if (Before.a > 0.05)
	{
		Result = float4(lerp(Around, Before.rgb / Before.a, Params.HistoryWeight), 1);
	}
	Output[Cell] = Result;
}
#endif

[shader("miss")]
void Miss(inout RayPayload payload)
{
	payload = (RayPayload)0;
	payload.Colour      = Sky::Atmosphere(WorldRayOrigin(), WorldRayDirection(), normalize(GPUScene::GPUSceneScene[0].SunDirection.xyz), GPUScene::GPUSceneScene[0].Sky, false); // the sun is a light
	payload.HitDistance = -1;
}

#include "../RayTracingClosestHit.hlsli"

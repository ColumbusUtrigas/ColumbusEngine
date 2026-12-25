// How much of the sun each cell of the air's table gets past mountains: a ray to it from somewhere in the cell each
// frame, blended over many. Without it air in front of a mountain glows as if the sun shone through. See Fog.hlsli

struct Payload
{
	float HitT;
};

#ifdef RAYGEN_SHADER
#include "../GPUScene.hlsli"
#include "../BlueNoise.hlsli"
#include "Fog.hlsli"

#define SET 2

[[vk::binding(0, SET)]] RaytracingAccelerationStructure AccelerationStructure;
[[vk::binding(1, SET)]] Texture2D<float> Farthest;
[[vk::binding(2, SET)]] Texture3D<float> History;
[[vk::binding(3, SET)]] SamplerState     Linear;
[[vk::binding(4, SET)]] [[vk::image_format("r16f")]] RWTexture3D<float> Output;

[[vk::push_constant]]
struct _Params
{
	uint  FrameIndex;
	float HistoryWeight; // 0 without one
	float PreviousSliceStart;
	float PreviousSliceScale;
} Params;

float AirDistance(float Slice)
{
	const float Edge = Slice / FOG_AIR_SLICES;
	return Edge * Edge * FOG_AIR_RANGE;
}

bool SeesSun(float3 Position, float3 Sun)
{
	RayDesc Ray;
	Ray.Origin    = Position;
	Ray.Direction = Sun;
	Ray.TMin      = 0.1;
	Ray.TMax      = 5000;

	Payload Hit;
	Hit.HitT = -1;
	TraceRay(AccelerationStructure, RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, RT_INSTANCE_MASK_SHADOW_CASTER, 0, 0, 0, Ray, Hit);
	return Hit.HitT <= 0;
}

[shader("raygeneration")]
void RayGen()
{
	const uint3 Cell = DispatchRaysIndex().xyz;
	const float3 Size = float3(DispatchRaysDimensions().xyz);
	const GPUSceneStruct Scene = GPUScene::GPUSceneScene[0];
	const GPUFog Fog = Scene.VolumetricFog;
	const float3 Camera = Scene.CameraCur.CameraPosition.xyz;
	const float3 Sun    = normalize(Scene.SunDirection.xyz);

	// The farthest thing seen in the column and those it blends with. Behind it, the air is as in front of it: from
	// inside of a mountain it would darken its outline
	const int2 First = int2((Cell.xy - 0.5) / Size.xy * Fog.Grid.xy), Last = int2(ceil((Cell.xy + 1.5) / Size.xy * Fog.Grid.xy));
	float Seen = 0;
	for (int y = First.y; y <= Last.y; y += 2) // each knows of its neighbours
	{
		for (int x = First.x; x <= Last.x; x += 2)
		{
			Seen = max(Seen, Farthest[clamp(int2(x, y), 0, Fog.Grid.xy - 1)]);
		}
	}

	float Before = -1;
	if (Params.HistoryWeight > 0)
	{
		const float3 Centre = Camera + FogRay(Scene.CameraCur, (Cell.xy + 0.5) / Size.xy) * AirDistance(Cell.z + 0.5);
		const float4 Clip   = mul(Scene.CameraPrev.ViewProjectionMatrix, float4(Centre, 1));
		const float2 Past   = ClipToScreenUV(Clip);
		if (Clip.w > 0 && all(Past >= 0) && all(Past <= 1))
		{
			const float Slice = sqrt(distance(Centre, Scene.CameraPrev.CameraPosition.xyz) / FOG_AIR_RANGE) * FOG_AIR_SLICES;
			Before = saturate(History.SampleLevel(Linear, float3(Past, Slice / FOG_AIR_SLICES), 0));
		}
	}

	const float2 Blue = BlueNoise2(Cell.xy + Cell.z * uint2(19, 37));
	const uint   Rays = Before >= 0 ? 1 : 8;
	float Visible = 0;
	for (uint i = 0; i < Rays; i++)
	{
		const float3 Within   = frac(float3(Blue, Blue.x + Blue.y) + (Params.FrameIndex + i * 5) * float3(0.7548776662, 0.5698402910, 0.6180339887));
		const float  Distance = min(AirDistance(Cell.z + Within.z), Seen * 0.995);
		Visible += SeesSun(Camera + FogRay(Scene.CameraCur, (Cell.xy + Within.xy) / Size.xy) * Distance, Sun) ? 1.0 / Rays : 0;
	}
	Visible = lerp(1, Visible, Fog.ShadowStrength);
	Output[Cell] = Before >= 0 ? lerp(Visible, Before, Params.HistoryWeight) : Visible;
}
#endif

[shader("miss")]
void Miss(inout Payload Hit)
{
	Hit.HitT = -1;
}

[shader("closesthit")]
void ClosestHit(inout Payload Hit, BuiltInTriangleIntersectionAttributes Attributes)
{
	Hit.HitT = RayTCurrent();
}

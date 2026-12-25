// Light of the sun and lamps in each cell of the fog that goes towards the camera: a shadow ray for each light that
// reaches it. The history is of what part of the light comes through (the light over what it were without shadows,
// kept in a): lamps that move or go out don't leave a trail. See Fog.hlsli

struct Payload
{
	float HitT;
};

#ifdef RAYGEN_SHADER
#include "../GPUScene.hlsli"
#include "../Common.hlsli"
#include "../BlueNoise.hlsli"
#include "Fog.hlsli"

#define SET 2

[[vk::binding(0, SET)]] RaytracingAccelerationStructure AccelerationStructure;
[[vk::binding(1, SET)]] StructuredBuffer<GPUFogVolume>  Volumes;
[[vk::binding(2, SET)]] StructuredBuffer<uint>          Lights;
[[vk::binding(3, SET)]] StructuredBuffer<FogBlock>      Blocks;
[[vk::binding(4, SET)]] Texture2D<float>                Farthest;
[[vk::binding(5, SET)]] Texture3D<float4>               Density;
[[vk::binding(6, SET)]] Texture3D<float4>               History;
[[vk::binding(7, SET)]] SamplerState                    Linear;
[[vk::binding(8, SET)]] [[vk::image_format("rgba16f")]] RWTexture3D<float4> Output;
[[vk::binding(9, SET)]] Texture3D<float4>               Noise;
[[vk::binding(10, SET)]] SamplerState                   Repeat;

#define FIRST_RAYS 4 // to each light where there is no history yet

[[vk::push_constant]]
struct _Params
{
	uint  FrameIndex;
	float HistoryWeight; // 0 without one
	float PreviousSliceStart;
	float PreviousSliceScale;
} Params;

struct FogLightHere
{
	float3 Colour;    // towards the camera, without shadows
	float3 Direction; // to it
	float  Distance;
	float  Cone;
};

bool LightFog(GPULight Light, float3 Position, float3 Ray, float Extinction, float SunDepth, GPUFog Fog, out FogLightHere Here)
{
	Here = (FogLightHere)0;
	Here.Direction = normalize(Light.Direction.xyz);
	Here.Distance  = 5000;

	float Attenuation = 1;
	float Depth       = SunDepth;

	if (Light.Type == GPULIGHT_DIRECTIONAL)
	{
		Here.Cone   = Light.SourceRadius;
		Attenuation = GPUScene::CloudShadow(Position);
	}
	else
	{
		const float3 ToLight = Light.Position.xyz - Position;
		Here.Distance = length(ToLight);
		if (Here.Distance >= Light.Range || Here.Distance <= EPSILON)
		{
			return false;
		}

		const float3 Axis = Here.Direction;
		Here.Direction = ToLight / Here.Distance;
		Here.Cone      = Light.SourceRadius / Here.Distance;
		Attenuation    = saturate(1 - Here.Distance * Here.Distance / (Light.Range * Light.Range)); // as on surfaces
		Attenuation   *= Attenuation;
		Depth          = Extinction * Here.Distance;

		if (Light.Type == GPULIGHT_SPOT)
		{
			Attenuation *= smoothstep(Light.SizeOrSpotAngles.y, Light.SizeOrSpotAngles.x, saturate(dot(Here.Direction, Axis)));
		}
		else if (Light.Type == GPULIGHT_RECTANGLE || Light.Type == GPULIGHT_DISC)
		{
			// Its solid angle, from afar: MakeAreaLightSample in RayTracingLightSampling.hlsli
			const float Cos  = dot(Axis, -Here.Direction);
			const float Area = Light.SizeOrSpotAngles.x * Light.SizeOrSpotAngles.y * (Light.Type == GPULIGHT_DISC ? PI : 4.0);
			Attenuation *= ((Light.Flags & GPULIGHT_FLAG_TWOSIDED) != 0 ? abs(Cos) : saturate(Cos)) * Area / (Here.Distance * Here.Distance + Area);
			Here.Cone    = sqrt(Area / PI) / Here.Distance;
		}
		if (Attenuation <= 0)
		{
			return false;
		}
	}

	Here.Colour = Light.Color.rgb * (Light.VolumetricIntensity * Attenuation * FogLightPhase(Depth, dot(Here.Direction, Ray), Fog.Anisotropy));
	return true;
}

bool IsLit(float3 Position, FogLightHere Light, float2 Xi)
{
	RayDesc Ray;
	Ray.Direction = Light.Cone > 0 ? normalize(Random::RandomDirectionCone(Light.Direction, min(Light.Cone, 0.5), Xi)) : Light.Direction;
	Ray.Origin    = Position;
	Ray.TMin      = 0.02;
	Ray.TMax      = max(Light.Distance - 0.05, 0.03);

	Payload Hit;
	Hit.HitT = -1;
	TraceRay(AccelerationStructure, RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, RT_INSTANCE_MASK_SHADOW_CASTER, 0, 0, 0, Ray, Hit);
	return Hit.HitT <= 0;
}

// The fog of a volume on the way from Position to its edge towards the sun, Exit metres, in steps that grow
float FogVolumeSunDepth(GPUFogVolume Volume, float3 Position, float3 ToSun, float Exit, GPUFog Fog, float Time, float Jitter)
{
	float Depth = 0;
	for (uint i = 0; i < Fog.SunSteps; i++)
	{
		const float  Along = (i + Jitter) / Fog.SunSteps;
		const float  Step  = 2 * Along * Exit / Fog.SunSteps;
		const float3 At    = Position + ToSun * (Along * Along * Exit);
		const float  Mask  = FogVolumeMask(Volume, FogVolumeLocal(Volume, At), 0);
		float Wisps = 1;
		[branch] if (Volume.NoiseAmount > 0 && Mask > 0)
		{
			Wisps = FogWisps(Noise, Repeat, At - Fog.Travel * Volume.WindAmount, Volume.NoiseSize, Volume.Churn, Time, Step * 0.5);
		}
		Depth += FogVolumeExtinction(Volume, Mask, Wisps) * Step;
	}
	return Depth;
}

[shader("raygeneration")]
void RayGen()
{
	const uint3 Cell = DispatchRaysIndex().xyz;
	const GPUSceneStruct Scene = GPUScene::GPUSceneScene[0];
	const GPUFog Fog = Scene.VolumetricFog;

	const float Extinction = Density[Cell].a;
	if (Extinction <= 0) // nothing there, or nobody sees it
	{
		Output[Cell] = 0;
		return;
	}

	const float3 Camera = Scene.CameraCur.CameraPosition.xyz;

	// Columns differ, and over frames each goes evenly through its cells
	const float2 Blue   = BlueNoise2(Cell.xy);
	const float2 Blue2  = BlueNoise2(Cell.xy + Cell.z * uint2(19, 37));
	const float3 Within = frac(float3(Blue, Blue.x + Blue.y) + Params.FrameIndex * float3(0.7548776662, 0.5698402910, 0.6180339887));
	const float2 Xi     = frac(Blue2 + Params.FrameIndex * float2(0.8191725134, 0.6710436067));

	const float2 UV       = (Cell.xy + Within.xy) / Fog.Grid.xy;
	const float3 Ray      = FogRay(Scene.CameraCur, UV);
	const float  Distance = min(FogDistance(Fog, Cell.z + Within.z), max(Farthest[Cell.xy] - 0.02, 0));
	const float3 Position = Camera + Ray * Distance;

	const FogBlock Block = Blocks[FogBlockIndex(Fog, Cell)];

	// What the sun has to come through: the height fog, and the volumes this place is in
	const float3 ToSun = normalize(Scene.SunDirection.xyz);
	float SunDepth = FogHeightDepth(Fog, Position.y, ToSun.y);
	const float ClearDepth = SunDepth;
	uint Word;
	for (Word = 0; Word < 4; Word++)
	{
		uint Bits = Block.Volumes[Word];
		while (Bits != 0)
		{
			const uint Bit = firstbitlow(Bits);
			Bits &= Bits - 1;
			const GPUFogVolume Volume = Volumes[Word * 32 + Bit];
			const float3 Local = FogVolumeLocal(Volume, Position);
			const float  Mask  = FogVolumeMask(Volume, Local, 0);
			if (Mask > 0)
			{
				const float Exit = FogVolumeExit(Volume, Local, ToSun);
				float Inside = Volume.Density * Mask * 0.7 * Exit;
				[branch] if (Fog.SunSteps > 0 && Volume.Density * Exit > 0.1) // less doesn't show
				{
					Inside = FogVolumeSunDepth(Volume, Position, ToSun, Exit, Fog, Scene.Time, frac(Xi.x + Within.z));
				}
				SunDepth = SunDepth * (1 - Volume.Replace * Mask) + Inside;
			}
		}
	}

	// History, by the middle of the cell
	const float  Middle = FogDistance(Fog, Cell.z + 0.5);
	const float3 Centre = Camera + FogRay(Scene.CameraCur, (Cell.xy + 0.5) / Fog.Grid.xy) * Middle;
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
	const uint Rays = Before.a > 0 ? 1 : FIRST_RAYS;

	float3 Lit = 0;
	float  Unshadowed = 0;
	for (Word = 0; Word < 4; Word++)
	{
		uint Bits = Block.Lights[Word];
		while (Bits != 0)
		{
			const uint Bit = firstbitlow(Bits);
			Bits &= Bits - 1;

			const GPULight Light = GPUScene::GPUSceneLights[Lights[Word * 32 + Bit]];
			FogLightHere Here;
			if (!LightFog(Light, Position, Ray, Extinction, SunDepth, Fog, Here))
			{
				continue;
			}

			float Visible = 1;
			if ((Light.Flags & GPULIGHT_FLAG_SHADOW) != 0)
			{
				Visible = 0;
				for (uint i = 0; i < Rays; i++)
				{
					Visible += IsLit(Position, Here, frac(Xi + i * float2(0.7548776662, 0.5698402910))) ? 1.0 / Rays : 0;
				}
				Visible = lerp(1, Visible, Fog.ShadowStrength);
			}
			Lit        += Here.Colour * Visible;
			float Clear = dot(Here.Colour, float3(0.2126, 0.7152, 0.0722));
			if (Fog.SunSteps > 0 && Light.Type == GPULIGHT_DIRECTIONAL)
			{
				// What volumes take is blended over frames like a shadow, as steps are noisy
				const float Cos = dot(Here.Direction, Ray);
				Clear *= FogLightPhase(ClearDepth, Cos, Fog.Anisotropy) / max(FogLightPhase(SunDepth, Cos, Fog.Anisotropy), 1e-6);
			}
			Unshadowed += Clear;
		}
	}

	float4 Result = float4(Lit, Unshadowed);
	if (Before.a > 0 && Unshadowed > 0)
	{
		// The same part of today's light. Where other lights are now, the past says less
		const float Ratio  = Unshadowed / Before.a;
		const float Weight = Params.HistoryWeight * saturate(1.5 - abs(log2(Ratio)));
		Result.rgb = lerp(Result.rgb, Before.rgb * Ratio, Weight);
	}
	Output[Cell] = min(Result, 60000.0);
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

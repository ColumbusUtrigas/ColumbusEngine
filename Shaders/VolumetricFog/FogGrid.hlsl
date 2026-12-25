// The compute passes of the fog, in order. See Fog.hlsli
#include "../GPUScene.hlsli"
#include "Fog.hlsli"

#define PASS_DEPTH      0 // how far the farthest thing in each column of cells is
#define PASS_WIDEN      1 // and in its neighbours, which its pixels see into
#define PASS_BLOCKS     2 // which volumes and lights reach each block of cells
#define PASS_DENSITY    3
#define PASS_INTEGRATE  4
#define PASS_AIR        5

#define SET 2

// The sky's light averaged over all directions: half of them see the ground, which throws a fifth of it back
float3 FogSkyAverage()
{
	return GPUScene::GPUSceneScene[0].SkyAverage.rgb * 0.6;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
#if FOG_PASS == PASS_DEPTH

[[vk::binding(0, SET)]] Texture2D<float> SceneDepth;
[[vk::binding(1, SET)]] SamplerState     Point;
[[vk::binding(2, SET)]] [[vk::image_format("r32f")]] RWTexture2D<float> Farthest;

groupshared uint GroupFarthest;

// A group for each cell, whose threads share its pixels: 64 reads one after another in one thread take three times as long
[numthreads(8, 8, 1)]
void main(uint3 Id : SV_GroupID, uint3 Thread : SV_GroupThreadID, uint Index : SV_GroupIndex)
{
	const GPUSceneStruct Scene = GPUScene::GPUSceneScene[0];
	const GPUFog Fog = Scene.VolumetricFog;
	const float2 Size  = float2(Scene.RenderSize);
	const int2   First = int2(floor(Id.xy * Size / Fog.Grid.xy));
	const int2   Last  = min(int2(ceil((Id.xy + 1) * Size / Fog.Grid.xy)), Scene.RenderSize) - 1;

	if (Index == 0)
	{
		GroupFarthest = asuint(1.0); // reversed: the least is the farthest
	}
	GroupMemoryBarrierWithGroupSync();

	float Depth = 1;
	for (int y = First.y + int(Thread.y) * 2; y <= Last.y; y += 16)
	{
		for (int x = First.x + int(Thread.x) * 2; x <= Last.x; x += 16)
		{
			const float4 Four = SceneDepth.Gather(Point, (float2(x, y) + 1) / Size);
			Depth = min(Depth, min(min(Four.x, Four.y), min(Four.z, Four.w)));
		}
	}
	InterlockedMin(GroupFarthest, asuint(max(Depth, 0.0))); // floats from 0 up are in the order of their bits
	GroupMemoryBarrierWithGroupSync();

	if (Index != 0)
	{
		return;
	}
	Depth = asfloat(GroupFarthest);
	if (IsSkyDepth(Depth))
	{
		Farthest[Id.xy] = 1e9;
		return;
	}
	const float2 UV = (Id.xy + 0.5) / Fog.Grid.xy;
	Farthest[Id.xy] = distance(ReconstructWorldPositionFromDepth(UV, Depth, Scene.CameraCur.InverseViewProjectionMatrix), Scene.CameraCur.CameraPosition.xyz);
}

////////////////////////////////////////////////////////////////////////////////////////////////////
#elif FOG_PASS == PASS_WIDEN

[[vk::binding(0, SET)]] Texture2D<float> Farthest;
[[vk::binding(1, SET)]] [[vk::image_format("r32f")]] RWTexture2D<float> Widened;

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const GPUFog Fog = GPUScene::GPUSceneScene[0].VolumetricFog;
	if (any(Id.xy >= uint2(Fog.Grid.xy)))
	{
		return;
	}

	const int Reach = Fog.Smooth != 0 ? 2 : 1;
	float Distance = 0;
	for (int y = -Reach; y <= Reach; y++)
	{
		for (int x = -Reach; x <= Reach; x++)
		{
			Distance = max(Distance, Farthest[clamp(int2(Id.xy) + int2(x, y), 0, Fog.Grid.xy - 1)]);
		}
	}
	Widened[Id.xy] = Distance;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
#elif FOG_PASS == PASS_BLOCKS

[[vk::binding(0, SET)]] StructuredBuffer<GPUFogVolume> Volumes;
[[vk::binding(1, SET)]] StructuredBuffer<uint>         Lights; // of GPUSceneLights
[[vk::binding(2, SET)]] RWStructuredBuffer<FogBlock>   Blocks;

[numthreads(4, 4, 4)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const GPUSceneStruct Scene = GPUScene::GPUSceneScene[0];
	const GPUFog Fog   = Scene.VolumetricFog;
	const uint3  First = Id * FOG_BLOCK;
	if (any(First >= uint3(Fog.Grid)))
	{
		return;
	}

	// The sphere around the block, and a cell more on each side for what is jittered
	const float Near = FogDistance(Fog, max(float(First.z) - 1, 0)), Far = FogDistance(Fog, First.z + FOG_BLOCK + 1);
	float3 Corners[8];
	float3 Centre = 0;
	uint i;
	for (i = 0; i < 8; i++)
	{
		const float2 UV = (float2(First.xy) + float2(i & 1 ? FOG_BLOCK + 1 : -1, i & 2 ? FOG_BLOCK + 1 : -1)) / Fog.Grid.xy;
		Corners[i] = Scene.CameraCur.CameraPosition.xyz + FogRay(Scene.CameraCur, UV) * (i & 4 ? Far : Near);
		Centre += Corners[i] / 8;
	}
	float Radius = 0;
	for (i = 0; i < 8; i++)
	{
		Radius = max(Radius, distance(Centre, Corners[i]));
	}

	FogBlock Block = (FogBlock)0;
	for (i = 0; i < Fog.VolumeCount; i++)
	{
		const GPUFogVolume Volume = Volumes[i];
		const float3 PerMetre = float3(length(Volume.WorldToLocal[0].xyz), length(Volume.WorldToLocal[1].xyz), length(Volume.WorldToLocal[2].xyz));
		if (all(abs(FogVolumeLocal(Volume, Centre)) <= 0.5 + PerMetre * Radius))
		{
			Block.Volumes[i / 32] |= 1u << (i % 32);
		}
	}
	for (i = 0; i < Fog.LightCount; i++)
	{
		const GPULight Light = GPUScene::GPUSceneLights[Lights[i]];
		bool Reaches = true;
		if (Light.Type != GPULIGHT_DIRECTIONAL)
		{
			const float3 Away = Centre - Light.Position.xyz;
			Reaches = length(Away) <= Light.Range + Radius;
			if (Light.Type == GPULIGHT_SPOT && Reaches)
			{
				// Outside of its cone when farther from it than the sphere's radius
				const float3 Axis   = -normalize(Light.Direction.xyz);
				const float  Along  = dot(Away, Axis);
				const float  Beside = sqrt(max(dot(Away, Away) - Along * Along, 0));
				const float  Cos    = saturate(Light.SizeOrSpotAngles.y), Sin = sqrt(1 - Cos * Cos);
				Reaches = Beside * Cos - Along * Sin <= Radius && Along >= -Radius;
			}
		}
		if (Reaches)
		{
			Block.Lights[i / 32] |= 1u << (i % 32);
		}
	}
	Blocks[FogBlockIndex(Fog, First)] = Block;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
#elif FOG_PASS == PASS_DENSITY

[[vk::binding(0, SET)]] StructuredBuffer<GPUFogVolume> Volumes;
[[vk::binding(1, SET)]] StructuredBuffer<FogBlock>     Blocks;
[[vk::binding(2, SET)]] Texture2D<float>               Farthest;
[[vk::binding(3, SET)]] Texture3D<float4>              Noise; // r: wisps, g and b: smooth, all 0 to 1 around 0.5
[[vk::binding(4, SET)]] SamplerState                   Repeat;
[[vk::binding(5, SET)]] [[vk::image_format("rgba16f")]] RWTexture3D<float4> Density;
[[vk::binding(6, SET)]] [[vk::image_format("rgba16f")]] RWTexture3D<float4> Ambient; // written with Fog.VolumesLit

#define VOLUME_POINTS 8
#define WISP_POINTS   8 // of them, that the wisps are read at
// Across the cell, for points one behind the other: each half and quarter of it both ways has as many
static const float2 VolumePoints[VOLUME_POINTS] =
{
	float2(1, -3) / 16, float2(-1, 3) / 16, float2(5, 1) / 16, float2(-3, -5) / 16,
	float2(-5, 5) / 16, float2(-7, -1) / 16, float2(3, 7) / 16, float2(7, -7) / 16,
};

[numthreads(4, 4, 4)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const GPUSceneStruct Scene = GPUScene::GPUSceneScene[0];
	const GPUFog Fog = Scene.VolumetricFog;
	if (any(Id >= uint3(Fog.Grid)))
	{
		return;
	}

	const float Near = FogDistance(Fog, Id.z);
	if (FogDistance(Fog, max(float(Id.z) - 1, 0)) > Farthest[Id.xy]) // behind all that is seen
	{
		Density[Id] = 0;
		return;
	}

	const float2 UV       = (Id.xy + 0.5) / Fog.Grid.xy;
	const float  Far      = FogDistance(Fog, Id.z + 1);
	const float3 Ray      = FogRay(Scene.CameraCur, UV);
	const float3 Position = Scene.CameraCur.CameraPosition.xyz + Ray * (Near + Far) * 0.5;
	const float  Width    = distance(Ray, FogRay(Scene.CameraCur, UV + float2(1.0 / Fog.Grid.x, 0))) * Far;
	const float  Cell     = max(Far - Near, Width);
	const float  Finest   = max((Far - Near) * 0.3, Width); // of wisps: across the screen they show finer than cells are deep, and sums over depth hide the rest

	// The height fog, averaged over the cell: far cells are taller than the fog is deep
	float Thick = 0;
	if (Fog.AlbedoDensity.w > 0)
	{
		float Raised = 0;
		float Wisps  = 1;
		if (Fog.NoiseAmount > 0 || Fog.TopVariation > 0)
		{
			const float3 Drifted = Position - Fog.Travel;
			const float2 Rolling = Noise.SampleLevel(Repeat, float3(Drifted.x, Scene.Time * Fog.Churn * 0.4, Drifted.z) / (Fog.NoiseSize * 4 * FOG_NOISE_TILE), max(log2(Cell / Fog.NoiseSize * 2), 0)).gb;
			Raised = (Rolling.x - 0.5) * 3 * Fog.TopVariation;
			Wisps  = lerp(1, FogWisps(Noise, Repeat, Drifted, Fog.NoiseSize, Fog.Churn, Scene.Time, Finest), Fog.NoiseAmount);
		}

		const float Half = max(abs(Ray.y) * (Far - Near), abs(Ray.y - FogRay(Scene.CameraCur, UV + float2(0, 1.0 / Fog.Grid.y)).y) * Far) * 0.5;
		const float A = clamp((Fog.HeightOffset + Raised - Position.y + Half) * Fog.HeightFalloff, -20, 6);
		const float B = clamp((Fog.HeightOffset + Raised - Position.y - Half) * Fog.HeightFalloff, -20, 6);
		Thick = Fog.AlbedoDensity.w * (A - B > 0.01 ? (exp(A) - exp(B)) / (A - B) : exp((A + B) * 0.5)) * Wisps;
	}
	float4 Result = float4(Fog.AlbedoDensity.rgb * Thick, Thick);
	float4 Around = float4(0, 0, 0, 1);

	// Volumes, at several points of the cell: far ones are as deep as a volume, and with one point it came and went as
	// they moved over it. What costs, the wisps, is read once for all of them
	float4 Fogs[VOLUME_POINTS], Lights[VOLUME_POINTS];
	uint i;
	[unroll] for (i = 0; i < VOLUME_POINTS; i++)
	{
		Fogs[i]   = Result;
		Lights[i] = Around;
	}
	const float3 AcrossX = FogRay(Scene.CameraCur, UV + float2(1.0 / Fog.Grid.x, 0)) - Ray;
	const float3 AcrossY = FogRay(Scene.CameraCur, UV + float2(0, 1.0 / Fog.Grid.y)) - Ray;
	const float  Apart   = max((Far - Near) / VOLUME_POINTS, Width * 0.35);

	const FogBlock Block = Blocks[FogBlockIndex(Fog, Id)];
	bool Any = false;
	for (uint Word = 0; Word < 4; Word++)
	{
		uint Bits = Block.Volumes[Word];
		while (Bits != 0)
		{
			const uint Bit = firstbitlow(Bits);
			Bits &= Bits - 1;

			const GPUFogVolume Volume = Volumes[Word * 32 + Bit];
			const float3 Middle = FogVolumeLocal(Volume, Position);
			const float3 LocalX = mul((float3x3)Volume.WorldToLocal, AcrossX), LocalY = mul((float3x3)Volume.WorldToLocal, AcrossY);
			const float3 LocalZ = mul((float3x3)Volume.WorldToLocal, Ray);

			float Shapes[VOLUME_POINTS];
			float Most = 0;
			[unroll] for (i = 0; i < VOLUME_POINTS; i++)
			{
				const float  Along = ((i + 0.5) / VOLUME_POINTS - 0.5) * (Far - Near);
				const float3 Local = Middle + LocalZ * Along + (LocalX * VolumePoints[i].x + LocalY * VolumePoints[i].y) * ((Near + Far) * 0.5 + Along);
				Shapes[i] = FogVolumeShape(Volume, Local, Apart * 0.5);
				Most = max(Most, Shapes[i]);
			}
			if (Most <= 0)
			{
				continue;
			}
			Any = true;

			// Wisps are as deep as cells: read once for a cell, the slices of the grid showed as rings
			float Wisps[WISP_POINTS];
			[unroll] for (i = 0; i < WISP_POINTS; i++)
			{
				Wisps[i] = 1;
			}
			[branch] if (Volume.NoiseAmount > 0 && Volume.Density > 0)
			{
				const float3 Drifted = Position - Fog.Travel * Volume.WindAmount;
				[unroll] for (i = 0; i < WISP_POINTS; i++)
				{
					Wisps[i] = FogWisps(Noise, Repeat, Drifted + Ray * (((i + 0.5) / WISP_POINTS - 0.5) * (Far - Near)), Volume.NoiseSize, Volume.Churn, Scene.Time, Finest);
				}
			}
			const float2 Thinning = float2(-Volume.HeightFalloff, -Volume.HeightFalloff * (Middle.y + 0.5));
			[unroll] for (i = 0; i < VOLUME_POINTS; i++)
			{
				const float Along = ((i + 0.5) / VOLUME_POINTS - 0.5) * (Far - Near);
				const float Up    = LocalZ.y * Along + (LocalX.y * VolumePoints[i].x + LocalY.y * VolumePoints[i].y) * ((Near + Far) * 0.5 + Along);
				const float Mask  = Shapes[i] * exp(clamp(Thinning.x * Up + Thinning.y, -Volume.HeightFalloff, 0));

				const float Wisp       = Wisps[i * WISP_POINTS / VOLUME_POINTS];
				const float Extinction = FogVolumeExtinction(Volume, Mask, Wisp);
				const float Kept       = 1 - Volume.Replace * Shapes[i];
				Fogs[i]   = Fogs[i] * (1 - Volume.Replace * Mask) + float4(Volume.Albedo, 1) * Extinction;
				Lights[i] = float4(Lights[i].rgb * Kept, lerp(1, Lights[i].a, Kept)) * float4(1, 1, 1, lerp(1, Volume.SkyLight, Shapes[i])) + float4(Volume.Ambient * Shapes[i], 0);
			}
		}
	}
	if (Any)
	{
		// The light of a point counts by the fog there
		Result = 0;
		Around = 0;
		[unroll] for (i = 0; i < VOLUME_POINTS; i++)
		{
			Result += Fogs[i] / VOLUME_POINTS;
			Around += Lights[i] * (Fogs[i].a / VOLUME_POINTS);
		}
		Around = Result.a > 0 ? Around / Result.a : float4(0, 0, 0, 1);
	}
	if (Fog.VolumesLit != 0)
	{
		Ambient[Id] = Around;
	}
	Density[Id] = Result;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
#elif FOG_PASS == PASS_INTEGRATE

[[vk::binding(0, SET)]] Texture3D<float4> Density;
[[vk::binding(1, SET)]] Texture3D<float4> Light;
[[vk::binding(2, SET)]] Texture3D<float4> SkyLight; // a in it: how much of it is known
[[vk::binding(3, SET)]] SamplerState      Linear;
[[vk::binding(4, SET)]] [[vk::image_format("rgba16f")]] RWTexture3D<float4> Fogged;
[[vk::binding(5, SET)]] Texture3D<float4> Ambient; // read with Fog.VolumesLit

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const GPUFog Fog = GPUScene::GPUSceneScene[0].VolumetricFog;
	if (any(Id.xy >= uint2(Fog.Grid.xy)))
	{
		return;
	}

	const float3 Sky = FogSkyAverage();

	float3 Sum  = 0;
	float  Left = 1;
	float  Near = 0;
	float4 Here = Density[uint3(Id.xy, 0)];
	float3 Lamps = Light[uint3(Id.xy, 0)].rgb, LampsNear = Lamps; // of this cell, and at its near side
	for (int z = 0; z < Fog.Grid.z; z++)
	{
		const float  Far  = FogDistance(Fog, z + 1);

		// Light goes evenly from the middle of a cell to the next: in thick fog what is seen is only the front of a
		// cell, and with one light for all of it, it flickered as the slices moved through
		const uint   Behind     = min(z + 1, Fog.Grid.z - 1);
		const float4 Next       = Density[uint3(Id.xy, Behind)];
		const float3 LampsNext  = Next.a > 0 ? Light[uint3(Id.xy, Behind)].rgb : Lamps; // where nothing is, light isn't known
		const float3 LampsFar   = Here.a > 0 ? (Lamps + LampsNext) * 0.5 : LampsNext;
		if (Here.a > 0)
		{
			float3 Around = Sky;
			[branch] if (Fog.SkyRays != 0)
			{
				const float4 Traced = SkyLight.SampleLevel(Linear, (float3(Id.xy, z) + 0.5) / Fog.Grid, 0);
				Around = Traced.rgb / max(Traced.a, 0.01);
			}
			Around *= Fog.SkyLight;
			[branch] if (Fog.VolumesLit != 0)
			{
				const float4 Changed = Ambient[uint3(Id.xy, z)];
				Around = Around * Changed.a + Changed.rgb;
			}

			// Exact for a cell that is even: light from its far side is dimmed by its near side
			const float Thick   = Here.a * (Far - Near);
			const float Through = exp(-Thick);
			const float Opaque  = 1 - Through;
			const float Deep    = Thick > 0.01 ? Opaque / Thick - Through : Thick * 0.5; // how far in it is seen on average, times Opaque
			Sum  += Left * Here.rgb / Here.a * ((LampsNear + Around) * Opaque + (LampsFar - LampsNear) * Deep);
			Left *= Through;
		}
		Fogged[uint3(Id.xy, z)] = float4(Sum, Left);
		Near      = Far;
		Here      = Next;
		Lamps     = LampsNext;
		LampsNear = LampsFar;
	}
}

////////////////////////////////////////////////////////////////////////////////////////////////////
#elif FOG_PASS == PASS_AIR

[[vk::binding(0, SET)]] [[vk::image_format("rgba16f")]] RWTexture3D<float4> Air;
[[vk::binding(1, SET)]] Texture3D<float> SunVisible; // FogAirSun.hlsl

// The model of the sky (Sky::Atmosphere) from the camera to each slice instead of to space
[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const GPUSceneStruct Scene = GPUScene::GPUSceneScene[0];
	const SkySettings    Sky   = Scene.Sky;

	uint3 Size;
	Air.GetDimensions(Size.x, Size.y, Size.z);
	if (any(Id.xy >= Size.xy))
	{
		return;
	}

	const float3 Ray    = FogRay(Scene.CameraCur, (Id.xy + 0.5) / Size.xy);
	const float3 Sun    = normalize(Scene.SunDirection.xyz);
	const float3 Origin = Scene.CameraCur.CameraPosition.xyz + float3(0, Sky.PlanetRadius + 2, 0);
	const float  Top    = Sky.PlanetRadius + Sky.AtmosphereHeight;

	float Scale = Sky.Exposure;
	if (Sky.MoonIlluminance > 0)
	{
		Scale = min(Scale, 2 * Sky.SunIlluminance / Sky.MoonIlluminance);
	}
	const float  Cos = dot(Ray, Sun);
	const float3 Rayleigh = Sky::PhaseRayleigh(Cos) * Sky.BetaRayleigh.xyz * Scale;
	const float3 Mie      = Sky::PhaseMie(Cos, SKY_G) * Sky.BetaMie.xyz * Scale;

	const float3 Shade = FogSkyAverage(); // in the shade of mountains the sky still lights it

	float3 Depth = 0, Sum = 0;
	float  Near  = 0;
	const uint Steps = 2;
	for (uint z = 0; z < Size.z; z++)
	{
		const float Edge = float(z + 1) / Size.z;
		const float Far  = Edge * Edge * FOG_AIR_RANGE * Scene.VolumetricFog.AirHaze; // thicker air is as air that is farther
		const float Step = (Far - Near) / Steps;
		const float Middle = (z + 0.5) / Size.z;
		const float Seen = SunVisible[uint3(Id.xy, z)] * GPUScene::CloudShadow(Scene.CameraCur.CameraPosition.xyz + Ray * (Middle * Middle * FOG_AIR_RANGE));
		for (uint i = 0; i < Steps; i++)
		{
			float3 At = Origin + Ray * (Near + (i + 0.5) * Step);
			At.y = max(At.y, Sky.PlanetRadius); // under the ground there is none
			const float  Space = max(Sky::RaySphereIntersect(At, Sun, Top).y, 0);

			const float3 Here   = Sky::AvgDensities(At, Sky) * Step;
			const float3 Around = Sky::AvgDensities(At + Sun * Space * 0.5, Sky) * Space;
			const float3 Total  = Depth + Here * 0.5 + Around;
			const float3 Lit    = exp(-(Sky.BetaRayleigh.xyz * Total.x + Sky.BetaMie.xyz * Total.y + Sky.BetaOzone.xyz * Total.z));
			const float3 Before = exp(-(Sky.BetaRayleigh.xyz * (Depth.x + Here.x * 0.5) + Sky.BetaMie.xyz * (Depth.y + Here.y * 0.5) + Sky.BetaOzone.xyz * (Depth.z + Here.z * 0.5)));
			Sum   += Lit * (Rayleigh * Here.x + Mie * Here.y) * Seen;
			Sum   += Before * (Sky.BetaRayleigh.xyz * Here.x + Sky.BetaMie.xyz * Here.y) * Shade * (1 - Seen);
			Depth += Here;
		}
		const float3 Left = exp(-(Sky.BetaRayleigh.xyz * Depth.x + Sky.BetaMie.xyz * Depth.y + Sky.BetaOzone.xyz * Depth.z));
		Air[uint3(Id.xy, z)] = float4(max(Sum, 0), dot(Left, float3(0.2126, 0.7152, 0.0722)));
		Near = Far;
	}
}
#endif

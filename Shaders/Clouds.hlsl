// Clouds, drawn with the sky behind them into a map of the upper half of what is around the camera, a few rows each
// frame. See Graphics/RenderPasses/Sky.cpp; everything reads it with GPUScene::SkyRadiance.
//
// They are a layer between two heights. Noise that the wind blows along says where they are, HCloudSettings' numbers
// how much of it counts.
#include "GPUScene.hlsli"

#define SET 2
#define PASS_NOISE  0
#define PASS_MAP    1
#define PASS_SHADOW 2

#if CLOUD_PASS == PASS_NOISE
////////////////////////////////////////////////////////////////////////////////////////////////////
// The noise, a tile made once: r billows of a cloud, g and b smaller and smaller lumps on them, a smooth

[[vk::binding(0, SET)]] [[vk::image_format("rgba8")]] RWTexture3D<float4> Output;

float3 Hash(int3 Cell, int Period)
{
	uint3 V = uint3((Cell % Period + Period) % Period) + uint3(17, 59, 131) * Period;
	V = V * 1664525u + 1013904223u; // pcg3d
	V.x += V.y * V.z; V.y += V.z * V.x; V.z += V.x * V.y;
	V ^= V >> 16u;
	V.x += V.y * V.z; V.y += V.z * V.x; V.z += V.x * V.y;
	return float3(V >> 8) / 16777216.0;
}

// 1 in the middle of lumps, 0 between them
float Lumps(float3 Position, int Period)
{
	const float3 P    = Position * Period;
	const int3   Base = int3(floor(P));
	float Nearest = 1;
	for (int i = 0; i < 27; i++)
	{
		const int3   Cell = Base + int3(i % 3, i / 3 % 3, i / 9) - 1;
		const float3 To   = Cell + Hash(Cell, Period) - P;
		Nearest = min(Nearest, dot(To, To));
	}
	return 1 - sqrt(Nearest);
}

// Gradient noise, about -0.7 to 0.7
float Smooth(float3 Position, int Period)
{
	const float3 P    = Position * Period;
	const int3   Base = int3(floor(P));
	const float3 F    = P - Base;
	const float3 W    = F * F * F * (F * (F * 6 - 15) + 10);
	float Sum = 0;
	for (int i = 0; i < 8; i++)
	{
		const int3   Corner = int3(i & 1, (i >> 1) & 1, i >> 2);
		const float3 Weight = lerp(1 - W, W, float3(Corner));
		Sum += dot(normalize(Hash(Base + Corner, Period) * 2 - 1.0001), F - Corner) * Weight.x * Weight.y * Weight.z;
	}
	return Sum;
}

[numthreads(4, 4, 4)]
void main(uint3 Id : SV_DispatchThreadID)
{
	uint3 Size;
	Output.GetDimensions(Size.x, Size.y, Size.z);
	const float3 P = (Id + 0.5) / Size;

	const float Soft   = Smooth(P, 4) + 0.5 * Smooth(P, 8) + 0.25 * Smooth(P, 16) + 0.125 * Smooth(P, 32);
	const float Large  = Lumps(P, 4) * 0.625 + Lumps(P, 8) * 0.25 + Lumps(P, 16) * 0.125;
	const float Middle = Lumps(P, 8) * 0.625 + Lumps(P, 16) * 0.25 + Lumps(P, 32) * 0.125;
	const float Small  = Lumps(P, 16) * 0.65 + Lumps(P, 32) * 0.35;
	const float Billow = saturate(0.5 + 0.75 * Soft);
	Output[Id] = float4(saturate(Large + (1 - Large) * (Billow * 1.6 - 0.6)), Middle, Small, saturate(0.5 + 0.8 * (Smooth(P, 3) + 0.5 * Smooth(P + 0.37, 6))));
}

#else
////////////////////////////////////////////////////////////////////////////////////////////////////
// The maps

struct _Params
{
	float3 Origin;   // the camera when this map was begun
	uint   FirstRow;
	float3 Sun;
	uint   Steps;
	float2 Travel;   // how far clouds have moved, metres
	uint   LightSteps;
	uint   Frame;
};
[[vk::push_constant]] _Params Params;

#if CLOUD_PASS == PASS_MAP
[[vk::binding(0, SET)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Output;
#else
[[vk::binding(0, SET)]] [[vk::image_format("r16f")]] RWTexture2D<float> Output;
#endif
[[vk::binding(1, SET)]] Texture3D<float4> Noise;
[[vk::binding(2, SET)]] SamplerState      Repeat;

#define CLOUD_REACH 90000.0 // metres; the air hides what is farther
#define HIGH_CLOUDS 8500.0  // metres, the sheet of ice

struct CloudLight
{
	float3 Sun;     // what of it arrives above them
	float3 Sky;     // from above, the average
	float3 Ground;  // from below
};

float Remap(float Value, float From, float To)
{
	return saturate((Value - From) / max(To - From, 1e-4));
}

// Extinction per metre over a place on the ground. High is 0 to 1 within the layer; Fine how much of the detail counts
float CloudDensity(GPUClouds Clouds, float2 Ground, float High, float Fine)
{
	const float2 At    = Ground - Params.Travel;
	const float3 P     = float3(At.x, High * Clouds.Thickness + Clouds.Churn, At.y);
	const float  Tile  = Clouds.Size * 4;

	// The amount of cloud differs from place to place, most when the sky is half covered
	const float  Place = Noise.SampleLevel(Repeat, float3(At.x, Clouds.Churn, At.y) / (Tile * 2.7), 0).a - 0.5;
	const float  Cover = saturate(Clouds.Coverage + Place * 2.4 * Clouds.Coverage * (1 - Clouds.Coverage));

	// Flat below, round on top; where there is less they stay lower
	const float  Top     = lerp(0.35, 1, saturate(Cover * 1.3 + Place * 0.5));
	const float  Profile = smoothstep(0, 0.12, High) * (1 - smoothstep(Top * 0.35, Top, High));
	[branch] if (Profile <= 0 || Cover <= 0)
	{
		return 0;
	}

	const float4 Shape = Noise.SampleLevel(Repeat, P / Tile, 0);
	const float  Body  = Remap(Shape.r, (1 - Shape.g) * 0.45, 1);
	const float  Full  = smoothstep(0.65, 1, Cover); // no gaps are left under an overcast sky
	float Result = Remap(lerp(Body, 0.12 + 0.88 * Body, Full) * Profile, (1 - Cover) * 0.75, 1);

	[branch] if (Result > 0 && Fine > 0)
	{
		// Heaps of heaps above, wisps below. They eat into what is thin
		const float3 Inner = P + float3(0, Clouds.Churn, 0);
		const float  Large = Noise.SampleLevel(Repeat, Inner / (Clouds.Size * 1.5), 0).g;
		const float  Small = Noise.SampleLevel(Repeat, Inner / (Clouds.Size * 0.6), 0).b;
		const float  Lumps = saturate((Large - 0.25) * 1.9) * 0.68 + saturate((Small - 0.2) * 1.7) * 0.32;
		const float  Eaten = lerp(Lumps, 1 - Lumps, saturate(High * 6));
		Result = Remap(Result, Eaten * Clouds.Detail * 0.95 * Fine * (1 - 0.85 * Full), 1);
	}
	return min(Result * lerp(2.2, 1, Full), 1) * Clouds.Density; // heavier and lighter places instead of gaps
}

// The thin ice clouds: how much of a ray straight up they take, drawn out by the wind
float HighCloudDepth(GPUClouds Clouds, float2 Ground)
{
	const float2 Place   = Ground - Params.Travel * 1.6;
	const float2 Bent    = Place + 5000 * (float2(Noise.SampleLevel(Repeat, float3(Place, 0).xzy / 70000, 0).a, Noise.SampleLevel(Repeat, float3(Place, 30000).xzy / 70000, 0).a) - 0.5);
	const float  Patches = Noise.SampleLevel(Repeat, float3(Bent.x, 11000, Bent.y) / 60000, 0).a;
	const float  Streaks = Noise.SampleLevel(Repeat, float3(Bent.x / 26000, 0.3, Bent.y / 9000), 0).a * 0.6 + Noise.SampleLevel(Repeat, float3(Bent.x / 11000, 0.7, Bent.y / 3000), 0).a * 0.4;
	return 0.9 * Clouds.High * smoothstep(1 - Clouds.High, 1.6 - Clouds.High, Patches * 0.9 + Streaks * 0.6);
}

#if CLOUD_PASS == PASS_SHADOW
// What of the sun gets through them to the plane of their bottom, around where the camera sees it
[numthreads(8, 4, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const GPUClouds Clouds = GPUScene::GPUSceneScene[0].Clouds;
	uint2 Size;
	Output.GetDimensions(Size.x, Size.y);
	const uint2 At = Id.xy + uint2(0, Params.FirstRow);
	if (any(At >= Size))
	{
		return;
	}

	const float2 Slope = Params.Sun.xz / max(Params.Sun.y, 0.05); // CloudShadowLow in Sky.cpp
	const float2 Place = Params.Origin.xz + Slope * (Clouds.Bottom - Params.Origin.y) + ((At + 0.5) / Size - 0.5) * Clouds.ShadowRange;
	const uint   Steps = 24;

	float Depth = 0;
	[branch] if (Clouds.Coverage > 0)
	{
		for (uint i = 0; i < Steps; i++)
		{
			const float High = (i + 0.5) / Steps;
			Depth += CloudDensity(Clouds, Place + Slope * (High * Clouds.Thickness), High, 1);
		}
		Depth *= Clouds.Thickness / Steps * sqrt(1 + dot(Slope, Slope));
	}
	[branch] if (Clouds.High > 0)
	{
		Depth += HighCloudDepth(Clouds, Place + Slope * (HIGH_CLOUDS - Clouds.Bottom)) / max(Params.Sun.y, 0.25);
	}
	Output[At] = exp(-Depth);
}

#else
float PhaseOf(float Cos, float G)
{
	return (1 - G * G) / (4 * PI * pow(max(1 + G * G - 2 * G * Cos, 1e-4), 1.5));
}

// Light that is scattered many times: each time half of it, less directed, that gets through more
float CloudPhase(float Depth, float Cos)
{
	float Result = 0, Amount = 1, Through = 1, G = 1;
	[unroll] for (int i = 0; i < 4; i++)
	{
		Result  += Amount * exp(-Depth * Through) * lerp(PhaseOf(Cos, 0.8 * G), PhaseOf(Cos, -0.25 * G), 0.35);
		Amount  *= 0.45;
		Through *= 0.4;
		G       *= 0.55;
	}
	return Result;
}

// The sky's model (Sky::Atmosphere): the air along a way, what it takes and what it adds
float3 AirDepth(float3 From, float3 Direction, float Length, uint Steps)
{
	float3 Sum = 0;
	for (uint i = 0; i < Steps; i++)
	{
		Sum += Sky::AvgDensities(From + Direction * ((i + 0.5) / Steps * Length), GPUScene::GPUSceneScene[0].Sky);
	}
	return Sum * Length / Steps;
}

float3 AirLeft(float3 Depth, SkySettings Air)
{
	return exp(-(Air.BetaRayleigh.xyz * Depth.x + Air.BetaMie.xyz * Depth.y + Air.BetaOzone.xyz * Depth.z));
}

float SunScale(SkySettings Air)
{
	return Air.MoonIlluminance > 0 ? min(Air.Exposure, 2 * Air.SunIlluminance / Air.MoonIlluminance) : Air.Exposure;
}

float3 SunAt(float3 Position, SkySettings Air)
{
	const float Space = max(Sky::RaySphereIntersect(Position, Params.Sun, Air.PlanetRadius + Air.AtmosphereHeight).y, 0);
	return SunScale(Air) * AirLeft(AirDepth(Position, Params.Sun, Space, 6), Air);
}

float3 AirBefore(float3 From, float3 Direction, float Distance, SkySettings Air, out float3 Left)
{
	const float  Cos  = dot(Direction, Params.Sun);
	const float3 Ray  = Sky::PhaseRayleigh(Cos) * Air.BetaRayleigh.xyz;
	const float3 Dust = Sky::PhaseMie(Cos, SKY_G) * Air.BetaMie.xyz;

	float3 Sum = 0, Depth = 0;
	const uint Steps = 5;
	for (uint i = 0; i < Steps; i++)
	{
		const float3 At   = From + Direction * ((i + 0.5) / Steps * Distance);
		const float3 Here = Sky::AvgDensities(At, Air) * Distance / Steps;
		const float  Space = max(Sky::RaySphereIntersect(At, Params.Sun, Air.PlanetRadius + Air.AtmosphereHeight).y, 0);
		Sum   += AirLeft(Depth + Here * 0.5 + AirDepth(At, Params.Sun, Space, max(Air.LightSamples, 1)), Air) * (Ray * Here.x + Dust * Here.y);
		Depth += Here;
	}
	Left = AirLeft(Depth, Air);
	return Sum * SunScale(Air);
}

groupshared CloudLight Shared;

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID, uint3 Group : SV_GroupID, uint Index : SV_GroupIndex)
{
	const GPUSceneStruct Scene  = GPUScene::GPUSceneScene[0];
	const GPUClouds      Clouds = Scene.Clouds;
	const SkySettings    Air    = Scene.Sky;

	uint2 Size;
	Output.GetDimensions(Size.x, Size.y);
	const float  Radius = Air.PlanetRadius;
	const float3 Eye    = float3(0, Radius + max(Params.Origin.y, 0) + 2, 0);
	const float  Below  = Radius + Clouds.Bottom, Above = Below + Clouds.Thickness;

	// Light that is about the same for a group
	if (Index == 0)
	{
		const float3 Middle = GPUScene::SkyMapDirection((float2(Group.xy * 8 + 4) + float2(0, Params.FirstRow)) / Size);
		const float3 Place  = Eye + Middle * min(Sky::RaySphereIntersect(Eye, Middle, Above).y, CLOUD_REACH);
		Shared.Sun = SunAt(Place, Air);

		// Of the clear sky, away from the glow around the sun
		const float2 Away = normalize(Params.Sun.xz + float2(1e-4, 0));
		float3 Sum = 0;
		Sum += Sky::Atmosphere(Params.Origin, normalize(float3(-Away.x, 1.2, -Away.y)), Params.Sun, Air, false);
		Sum += Sky::Atmosphere(Params.Origin, normalize(float3(-Away.y, 1.0, Away.x)), Params.Sun, Air, false);
		Sum += Sky::Atmosphere(Params.Origin, normalize(float3(Away.y, 1.0, -Away.x)), Params.Sun, Air, false);
		Sum += Sky::Atmosphere(Params.Origin, normalize(float3(-Away.x, 0.4, -Away.y)), Params.Sun, Air, false);
		Shared.Sky    = Sum / 4;
		Shared.Ground = 0.15 * (Shared.Sky + Shared.Sun * max(Params.Sun.y, 0) / PI * (1 - 0.8 * Clouds.Coverage));
	}
	GroupMemoryBarrierWithGroupSync();

	const uint2 At = Id.xy + uint2(0, Params.FirstRow);
	if (any(At >= Size))
	{
		return;
	}
	const float3 Ray = GPUScene::SkyMapDirection((At + 0.5) / Size);
	const float  Cos = dot(Ray, Params.Sun);

	const float3 Clear = Sky::Atmosphere(Params.Origin, Ray, Params.Sun, Air, false) - (Air.StarsBrightness > 0.01 ? Sky::ProceduralStars(Ray, Params.Sun, Air) : 0);
	float3 Light = 0;
	float  Left  = 1, Seen = 0, Distances = 0;

	const float Start = max(Sky::RaySphereIntersect(Eye, Ray, Below).y, 0);
	const float End   = min(max(Sky::RaySphereIntersect(Eye, Ray, Above).y, 0), CLOUD_REACH);
	[branch] if (Clouds.Coverage > 0 && End > Start && Eye.y < Above)
	{
		// Wide steps until there is cloud, then a step back and narrow ones
		const float Wide   = (End - Start) / Params.Steps, Narrow = Wide * 0.25;
		const float Jitter = frac(52.9829189 * frac(dot(float2(At) + 5.588238 * (Params.Frame % 64), float2(0.06711056, 0.00583715))));
		float Along = Start + Jitter * Wide;
		int   Empty = 0; // narrow steps left before wide ones again

		for (uint i = 0; i < Params.Steps * 3 && Along < End && Left > 0.01; i++)
		{
			const float3 P     = Eye + Ray * Along;
			const float  High  = (length(P) - Below) / Clouds.Thickness;
			const float  Fine  = 1 - smoothstep(0.3, 1, Along / CLOUD_REACH);
			const float2 Place = P.xz + Params.Origin.xz;
			const float  Here  = CloudDensity(Clouds, Place, High, Empty > 0 ? Fine : 0);
			if (Empty == 0)
			{
				if (Here > 0)
				{
					Along -= Wide * 0.75;
					Along  = max(Along, Start);
					Empty  = 6;
				}
				else
				{
					Along += Wide;
				}
				continue;
			}
			if (Here <= 0)
			{
				Empty--;
				Along += Narrow;
				continue;
			}
			Empty = 6;

			// How much cloud is between here and the sun, in steps that grow
			float Depth = 0;
			const float Reach = Clouds.Thickness * 1.2;
			for (uint j = 0; j < Params.LightSteps; j++)
			{
				const float  A = (j + 0.5) / Params.LightSteps;
				const float3 Q = P + Params.Sun * (A * A * Reach);
				Depth += CloudDensity(Clouds, Q.xz + Params.Origin.xz, (length(Q) - Below) / Clouds.Thickness, j < 2 ? Fine : 0) * 2 * A * Reach / Params.LightSteps;
			}

			// From the sky less the deeper, from the ground less the higher
			const float  Open = saturate(High + 0.1) * lerp(1, 0.6, Clouds.Coverage);
			const float3 Lit  = Shared.Sun * CloudPhase(Depth, Cos) + Shared.Sky * Open + Shared.Ground * saturate(1 - High * 1.5);

			const float Through = exp(-Here * Narrow);
			const float Taken   = Left * (1 - Through);
			Light     += Lit * Taken;
			Distances += Along * Taken;
			Seen      += Taken;
			Left      *= Through;
			Along     += Narrow;
		}
	}

	// Thin ice clouds far above: a sheet
	float3 Behind = Clear;
	float  Thin   = 1;
	[branch] if (Clouds.High > 0)
	{
		const float  Distance = Sky::RaySphereIntersect(Eye, Ray, Radius + HIGH_CLOUDS).y;
		const float3 P        = Eye + Ray * Distance;
		const float  Depth    = HighCloudDepth(Clouds, P.xz + Params.Origin.xz) / max(Ray.y, 0.25);
		if (Depth > 0)
		{
			float3 Hazed;
			const float3 Before = AirBefore(Eye, Ray, Distance, Air, Hazed);
			Thin   = exp(-Depth);
			Behind = Clear * Thin + (1 - Thin) * (min(Before, Clear) + Hazed * (Shared.Sun * CloudPhase(Depth * 0.5, Cos) + Shared.Sky));
		}
	}

	float3 Result = Behind;
	if (Seen > 0)
	{
		// The air before them stays, what it takes of them goes
		float3 Hazed;
		const float3 Before = min(AirBefore(Eye, Ray, Distances / Seen, Air, Hazed), Clear);
		Result = Before * Seen + Light * Hazed + Behind * Left;
	}
	Output[At] = float4(min(Result, 60000), Left * Thin);
}
#endif
#endif

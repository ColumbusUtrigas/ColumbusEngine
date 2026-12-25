#pragma once

// Volumetric fog, see Graphics/RenderPasses/VolumetricFog.cpp. Needs GPUScene.hlsli included first.
//
// A grid of cells in front of the camera: columns over the screen, slices that thicken with distance.
//   density    scattering rgb and extinction, made anew each frame
//   ambient    what volumes change of the light from all around: rgb adds to it, a is what is left of the sky's
//   light      what lamps and the sun send towards the camera there, blended over frames
//   sky        with Fog.SkyRays, the same of the sky and of what surfaces throw back, a coarser grid, blended too.
//              Without, it is the sky's average everywhere
//   fog        both summed up from the camera to the far side of each cell: light rgb, transmittance
// What is drawn reads the last one once, at its distance: FogOver.

#define FOG_BLOCK       8     // cells along each side of a block, which knows its volumes and lights
#define FOG_SKY_SCALE   2     // cells of the grid along each side of a cell of the sky's
#define FOG_NOISE_TILE  8.0   // features along the noise texture, CreateFogNoise in GPUScene.cpp
#define FOG_AIR_RANGE   64000.0
#define FOG_AIR_SLICES  24

struct GPUFogVolume // GPUScene.h, see AFogVolume
{
	float3x4 WorldToLocal; // the box is -0.5 to 0.5
	float3   Albedo;
	float    Density;
	float    Softness;
	float    NoiseAmount;
	float    NoiseSize;
	float    WindAmount;
	float    Churn;
	float    Replace;
	uint     Shape;        // FOG_VOLUME_*
	float    HeightFalloff;
	float3   Ambient;
	float    SkyLight;
};

#define FOG_VOLUME_BOX    0
#define FOG_VOLUME_SPHERE 1

struct FogBlock
{
	uint4 Volumes; // a bit for each
	uint4 Lights;
};

////////////////////////////////////////////////////////////////////////////////////////////////////
// The grid

// Distance from the camera to the near side of slice Slice, and back
float FogDistance(GPUFog Fog, float Slice)
{
	return Fog.SliceStart * (exp(Slice * Fog.SliceScale) - 1);
}

float FogSlice(GPUFog Fog, float Distance)
{
	return log(1 + Distance / Fog.SliceStart) / Fog.SliceScale;
}

float3 FogRay(GPUViewCamera Camera, float2 UV)
{
	float4 Far = mul(Camera.InverseViewProjectionMatrix, float4(ScreenUVToNDC(UV), DEVICE_DEPTH_FAR, 1));
	return normalize(Far.xyz / Far.w - Camera.CameraPosition.xyz);
}

uint FogBlockIndex(GPUFog Fog, uint3 Cell)
{
	const uint3 Blocks = (uint3(Fog.Grid) + FOG_BLOCK - 1) / FOG_BLOCK;
	const uint3 Block  = Cell / FOG_BLOCK;
	return (Block.z * Blocks.y + Block.y) * Blocks.x + Block.x;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
// Reading it

// Cubic B-spline over the screen and in depth, in eight samples. Over the screen: no squares in a halo. In depth:
// straight lines from slice to slice have a kink at each, which showed as rings where the ground cuts through mist
float4 SampleFogSmooth(Texture3D<float4> Fogged, SamplerState Linear, float2 UV, float Depth, float3 Size)
{
	const float3 Position = float3(UV, Depth) * Size - 0.5;
	const float3 F = frac(Position), Base = floor(Position) + 0.5;
	const float3 F2 = F * F, F3 = F2 * F;
	const float3 W0 = (1 - 3 * F + 3 * F2 - F3) / 6, W1 = (4 - 6 * F2 + 3 * F3) / 6, W3 = F3 / 6, W2 = 1 - W0 - W1 - W3;
	const float3 G0 = W0 + W1, G1 = W2 + W3;
	const float3 A = (Base - 1 + W1 / G0) / Size, B = (Base + 1 + W3 / G1) / Size;

	float4 Result = 0;
	[unroll] for (uint i = 0; i < 2; i++)
	{
		const float Z = i == 0 ? A.z : B.z;
		Result += ((Fogged.SampleLevel(Linear, float3(A.x, A.y, Z), 0) * G0.x + Fogged.SampleLevel(Linear, float3(B.x, A.y, Z), 0) * G1.x) * G0.y
				 + (Fogged.SampleLevel(Linear, float3(A.x, B.y, Z), 0) * G0.x + Fogged.SampleLevel(Linear, float3(B.x, B.y, Z), 0) * G1.x) * G1.y) * (i == 0 ? G0.z : G1.z);
	}
	return Result;
}

// What the fog between the camera and Distance adds, and in w what it lets through
float4 SampleFog(Texture3D<float4> Fogged, SamplerState Linear, GPUFog Fog, float2 UV, float Distance)
{
	// Cells hold what reaches their far side
	const float Slice = FogSlice(Fog, min(Distance, Fog.Range));
	const float Depth = (Slice - 0.5) / Fog.Grid.z;

	float4 Result;
	[branch] if (Fog.Smooth != 0)
	{
		Result = SampleFogSmooth(Fogged, Linear, UV, Depth, float3(Fog.Grid));
	}
	else
	{
		Result = Fogged.SampleLevel(Linear, float3(UV, Depth), 0);
	}
	return lerp(float4(0, 0, 0, 1), Result, saturate(Slice));
}

// The same of the air itself, which is what makes far mountains blue. Its slices are at squares of distances, and
// what mountains shade of it is known from rays (FogAirSun.hlsl)
float4 SampleAir(Texture3D<float4> Air, SamplerState Linear, float2 UV, float Distance)
{
	const float Slice = sqrt(saturate(Distance / FOG_AIR_RANGE)) * FOG_AIR_SLICES;
	return lerp(float4(0, 0, 0, 1), Air.SampleLevel(Linear, float3(UV, (Slice - 0.5) / FOG_AIR_SLICES), 0), saturate(Slice * Slice));
}

// Both, the fog in front of the air. Bound over what is behind: Result.rgb + Behind * Result.a
float4 FogOver(Texture3D<float4> Fogged, Texture3D<float4> Air, SamplerState Linear, GPUFog Fog, float2 UV, float Distance, bool IsSky = false)
{
	float4 Result = SampleFog(Fogged, Linear, Fog, UV, Distance);
	if (!IsSky && Fog.AirHaze > 0) // the sky's light comes through all of it already
	{
		const float4 Haze = SampleAir(Air, Linear, UV, Distance);
		Result.rgb += Haze.rgb * Result.a;
		Result.a   *= Haze.a;
	}
	return Result;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
// What it is made of

// How much of the extinction at height Height is the fog's that thins out upwards
float FogHeightDensity(GPUFog Fog, float Height)
{
	return Fog.AlbedoDensity.w * exp(clamp((Fog.HeightOffset - Height) * Fog.HeightFalloff, -20.0, 6.0));
}

// How much of it there is on the way from Height towards Up of a direction, to the end of the fog
float FogHeightDepth(GPUFog Fog, float Height, float Up)
{
	const float Reach = 20000.0;
	return FogHeightDensity(Fog, Height) * min(Reach, 1.0 / max(Fog.HeightFalloff * max(Up, 0.02), 1.0 / Reach));
}

float3 FogVolumeLocal(GPUFogVolume Volume, float3 Position)
{
	return mul(Volume.WorldToLocal, float4(Position, 1));
}

// 1 inside, fading over Softness to 0 at the edge; at least over Size metres, or the edge crawls
float FogVolumeShape(GPUFogVolume Volume, float3 Local, float Size)
{
	const float3 PerMetre = float3(length(Volume.WorldToLocal[0].xyz), length(Volume.WorldToLocal[1].xyz), length(Volume.WorldToLocal[2].xyz));
	const float3 Fade     = clamp(max(Volume.Softness * 0.5, PerMetre * Size), 0.001, 0.5);

	if (Volume.Shape == FOG_VOLUME_SPHERE)
	{
		return smoothstep(0, 1, saturate((0.5 - length(Local)) / max(Fade.x, max(Fade.y, Fade.z))));
	}
	const float3 Edges = smoothstep(0, 1, saturate((0.5 - abs(Local)) / Fade));
	return Edges.x * Edges.y * Edges.z;
}

// How much of its fog there is, 0 to 1
float FogVolumeMask(GPUFogVolume Volume, float3 Local, float Size)
{
	return FogVolumeShape(Volume, Local, Size) * exp(-Volume.HeightFalloff * saturate(Local.y + 0.5));
}

// How dense fog is at Position compared to its average, 0 to about 2. Size: metres across a wisp, Churn: m/s that its
// two layers move against each other, Cell: metres across a cell. Smaller wisps than cells are left out
float FogWisps(Texture3D<float4> Noise, SamplerState Repeat, float3 Position, float Size, float Churn, float Time, float Cell)
{
	const float3 P   = Position / Size;
	const float  Mip = log2(max(Cell / Size * (64.0 / FOG_NOISE_TILE), 1));
	const float  Up  = Time * Churn / Size;

	const float2 Bend = Noise.SampleLevel(Repeat, (P * 0.31 + float3(0.13, -0.05, 0.09) * Up) / FOG_NOISE_TILE, max(Mip - 1.7, 0)).gb - 0.5;
	const float3 Q    = P + float3(Bend.x, 0.4 * (Bend.x + Bend.y), Bend.y) * 2.4;

	const float A = Noise.SampleLevel(Repeat, (Q + float3(0.3, -0.55, 0.2) * Up) / FOG_NOISE_TILE, Mip).r;
	const float B = Noise.SampleLevel(Repeat, (Q * 2.17 + float3(-0.5, 0.35, 0.4) * Up + 3.7) / FOG_NOISE_TILE, Mip + 1.1).r;
	return saturate((A * 0.66 + B * 0.34 - 0.5) * 2.6 + 0.5) * 2;
}

// Wisps also eat into soft edges, so that no box or ball is seen
float FogVolumeExtinction(GPUFogVolume Volume, float Mask, float Wisps)
{
	return Volume.Density * lerp(Mask, saturate(Mask * 1.5 - 0.5 + Wisps * 0.5 * Mask) * Wisps, Volume.NoiseAmount);
}

// How far it is from a place inside of it to its edge along Direction, metres
float FogVolumeExit(GPUFogVolume Volume, float3 Local, float3 Direction)
{
	const float3 D = mul((float3x3)Volume.WorldToLocal, Direction);
	if (Volume.Shape == FOG_VOLUME_SPHERE)
	{
		const float A = max(dot(D, D), 1e-12), B = dot(Local, D);
		return (sqrt(max(B * B + A * (0.25 - dot(Local, Local)), 0)) - B) / A;
	}
	const float3 T = (0.5 - Local * sign(D)) / max(abs(D), 1e-6);
	return max(min(T.x, min(T.y, T.z)), 0);
}

////////////////////////////////////////////////////////////////////////////////////////////////////
// Light in it

float FogPhase(float Cos, float G)
{
	const float D = max(1 + G * G - 2 * G * Cos, 1e-4);
	return (1 - G * G) / (4 * PI * D * sqrt(D));
}

// What of a light goes towards the camera after Depth of fog on its way there: once scattered, and in thick fog
// two octaves of light scattered more often, each weaker, less sharp and reaching further (Wrenninge 2013)
float FogLightPhase(float Depth, float Cos, float G)
{
	const float Once = exp(-Depth), More = 1 - Once;
	return Once * FogPhase(Cos, G) + More * (0.5 * exp(-Depth * 0.35) * FogPhase(Cos, G * 0.5) + 0.25 * exp(-Depth * 0.12) * FogPhase(Cos, G * 0.25));
}

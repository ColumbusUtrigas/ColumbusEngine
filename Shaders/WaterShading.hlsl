#pragma pack_matrix(row_major)

// Puts water over the lit scene, see Graphics/RenderPasses/Water.cpp: the bed through the
// ripples and the water, the light the water scatters, what it reflects and the sun's glint.

#include "GPUScene.hlsli"
#include "Common.hlsli"
#include "SkyCommon.hlsli"
#include "BRDF.hlsli"
#include "SH.hlsli"
#include "Water.hlsli"

#define REFLECTION_CAPTURES_SET 3
#include "ReflectionCaptures/ReflectionCapturesCommon.hlsli"
#define SHADOW_MAP_SET 4
#include "ShadowMaps.hlsli"

[[vk::binding(0, 2)]] Texture2D<float4> SceneColour;
[[vk::binding(1, 2)]] Texture2D<float>  SceneDepth;    // the bed
[[vk::binding(2, 2)]] Texture2D<float>  FrontDepth;    // the water where there is some
[[vk::binding(3, 2)]] Texture2D<float2> FrontNormal;
[[vk::binding(4, 2)]] Texture2D<float>  FrontRoughness;
[[vk::binding(5, 2)]] Texture2D<uint>   FrontWater;
[[vk::binding(6, 2)]] Texture2D<float4> Reflections;   // incoming radiance
[[vk::binding(7, 2)]] Texture2D<float4> ReflectedRays; // w: how far the reflected ray went, -1 to the sky
[[vk::binding(8, 2)]] Texture2D<float>  SunMask;       // ray traced shadow of the bed
[[vk::binding(9, 2)]] SamplerState      LinearSampler;
[[vk::binding(10, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Output;
[[vk::binding(11, 2)]] Texture2D<float4> SceneGI;       // of the bed
[[vk::binding(12, 2)]] Texture2D<float2> SceneNormal;   // of the bed
[[vk::binding(13, 2)]] SamplerState      TexelSampler;
[[vk::binding(15, 2)]] Texture2D<float4> LevelGI;       // Textures.WaterGI

[[vk::push_constant]]
struct _Params
{
	uint2 Size;
	int   Sun; // the directional light's index, -1 without one
	uint  HasGI; // 1: SceneGI is ray traced, 2: LevelGI is there too
	uint  LightGlints;
	uint  LightFoam;
} Parameters;

#if LOCAL_LIGHTS
#include "TiledLightsCommon.hlsli"
[[vk::binding(14, 2)]] StructuredBuffer<uint> LightTiles;
[[vk::binding(0, 5)]]  RWTexture2D<float>     ShadowMasks[1000]; // ray traced, by GPULight::RTShadowMaskIndex

// Point and spot lights at P on the water: on foam, which is as diffuse as a wall, and their glints
void EvaluateLocalLights(uint2 Pixel, float3 P, float3 N, float3 V, float Roughness, float FoamShare, inout float3 Foam, inout float3 Glint)
{
	const float CameraDepth = -mul(GPUScene::GPUSceneScene[0].CameraCur.ViewMatrix, float4(P, 1)).z;
	const uint  WordCount   = GetLightTileWordCount(GPUScene::GPUSceneScene[0].LightsCount);
	const uint2 Tile        = Pixel / LightTileSize;
	const uint  TileOffset  = (Tile.x + Tile.y * GetLightTileCount(Parameters.Size).x) * WordCount;
	const bool  WantsFoam   = Parameters.LightFoam != 0 && FoamShare > 0;
	const bool  WantsGlint  = Parameters.LightGlints != 0 && FoamShare < 1;
	if (!WantsFoam && !WantsGlint)
	{
		return;
	}

	for (uint Word = 0; Word < WordCount; Word++)
	{
		uint Mask = LightTiles[TileOffset + Word];
		while (Mask != 0)
		{
			const GPULight Light = GPUScene::GPUSceneLights[Word * LightTileBits + firstbitlow(Mask)];
			Mask &= Mask - 1;
			if (Light.Type != GPULIGHT_POINT && Light.Type != GPULIGHT_SPOT)
			{
				continue;
			}

			// as in the shading pass
			const float3 ToLight  = Light.Position.xyz - P;
			const float  Distance = length(ToLight);
			const float3 L        = ToLight / max(Distance, 1e-4);
			const float  NoL      = saturate(dot(N, L));
			float Reach = saturate(1 - Distance * Distance / (Light.Range * Light.Range));
			Reach *= Reach;
			if (Light.Type == GPULIGHT_SPOT)
			{
				Reach *= smoothstep(Light.SizeOrSpotAngles.y, Light.SizeOrSpotAngles.x, saturate(dot(L, Light.Direction.xyz)));
			}
			if (Reach * NoL <= 0)
			{
				continue;
			}

			const float3 OnFoam = WantsFoam ? NoL / PI : 0;
			const float3 Shine  = WantsGlint ? EvaluateGGXLobe(N, V, L, WATER_F0.xxx, max(Roughness, 0.08)) * NoL : 0;
			if (all(OnFoam + Shine < 1e-5))
			{
				continue; // the shadow costs more
			}

			float Shadow = 1;
			if ((Light.Flags & GPULIGHT_FLAG_SHADOW) != 0)
			{
				if ((Light.Flags & GPULIGHT_FLAG_RAYTRACED_SHADOW) == 0)
				{
					Shadow = EvaluateRasterShadow(Light, P, float3(0, 1, 0), CameraDepth);
				}
				else if (Light.RTShadowMaskIndex != 0xffffffffu)
				{
					Shadow = ShadowMasks[NonUniformResourceIndex(Light.RTShadowMaskIndex)][Pixel]; // of the bed
				}
			}
			Foam  += OnFoam * Light.Color.rgb * (Reach * Shadow);
			Glint += Shine * Light.Color.rgb * (Reach * Shadow);
		}
	}
}
#endif

// How bright the caustics make the sun, filtered as the bed's colour is
float SunOnBed(float2 Uv)
{
	const float2 At     = Uv * Parameters.Size - 0.5;
	const float2 In     = frac(At);
	const float4 Bright = FrontWaterBright(FrontWater.GatherRed(TexelSampler, (floor(At) + 1) / Parameters.Size));
	return lerp(lerp(Bright.w, Bright.z, In.x), lerp(Bright.x, Bright.y, In.x), In.y);
}

struct WaterBed
{
	float3 Position;
	float2 Uv;
	uint2  Pixel;
	float  Depth; // metres of water over it, straight up
	bool   Valid; // there is one behind the surface
};

WaterBed FindBed(float2 Uv, float3 Surface, float SurfaceDepth)
{
	const uint2  Pixel  = min(uint2(saturate(Uv) * Parameters.Size), Parameters.Size - 1);
	const float  Device = SceneDepth[Pixel];
	const float3 Bed    = ReconstructWorldPositionFromDepth(Pixel, Device, Parameters.Size, GPUScene::GPUSceneScene[0].CameraCur.InverseViewProjectionMatrix);

	WaterBed Result;
	Result.Position = Bed;
	Result.Uv       = Uv;
	Result.Pixel    = Pixel;
	Result.Depth    = max(SeenWaterDepth(Surface, Bed), 0);
	Result.Valid    = IsSceneDepth(Device) && Device <= SurfaceDepth;
	return Result;
}

// What a surface that looks along N gets from the sky, over pi
float3 SkyLight(float3 N)
{
	const sh2 Red   = shDiffuseConvolution(GPUScene::GPUSceneScene[0].SkySHR);
	const sh2 Green = shDiffuseConvolution(GPUScene::GPUSceneScene[0].SkySHG);
	const sh2 Blue  = shDiffuseConvolution(GPUScene::GPUSceneScene[0].SkySHB);
	return max(float3(shUnproject(Red, N), shUnproject(Green, N), shUnproject(Blue, N)), 0) / PI;
}

// The light on the water is known by what falls on the bed under it. The side of a rock that the sun can't reach knows
// nothing of it: then the nearest water over a bed that does
bool FindBedInSun(uint2 Pixel, float3 L, out uint2 Found)
{
	static const int2 Ways[8] = { int2(0, 1), int2(1, 1), int2(-1, 1), int2(1, 0), int2(-1, 0), int2(0, -1), int2(1, -1), int2(-1, -1) };
	Found = Pixel;
	if (FrontWaterCatchesSun(FrontWater[Pixel]) || dot(NormalDecode(SceneNormal[Pixel]), L) > 0.05)
	{
		return true;
	}
	for (int Distance = 8; Distance <= 128; Distance *= 2)
	{
		for (int i = 0; i < 8; i++)
		{
			const int2 Other = (int2)Pixel + Ways[i] * Distance;
			if (all(Other >= 0) && all(Other < (int2)Parameters.Size) && FrontWater[Other] != 0 && dot(NormalDecode(SceneNormal[Other]), L) > 0.05)
			{
				Found = Other;
				return true;
			}
		}
	}
	return false;
}

// The indirect light on the water: what falls on a level surface there, not what its bed gets with every rock that stands in it
float3 WaterGI(uint2 Pixel)
{
	if (Parameters.HasGI == 2)
	{
		uint2 Texels;
		LevelGI.GetDimensions(Texels.x, Texels.y);
		const float  Scale = ceil((float)Parameters.Size.y / Texels.y); // pixels of a probe
		const float4 Light = LevelGI.SampleLevel(LinearSampler, (Pixel + 0.5) / (Scale * Texels), 0);
		if (Light.a > 1e-3)
		{
			return Light.rgb / Light.a;
		}
	}
	return SceneGI[Pixel].rgb;
}

[numthreads(8, 8, 1)]
void main(uint3 DispatchId : SV_DispatchThreadID)
{
	const uint2 Pixel = DispatchId.xy;
	if (any(Pixel >= Parameters.Size))
	{
		return;
	}

	const float4 Scene = SceneColour[Pixel];
	const uint   Water = FrontWater[Pixel];
	if (Water == 0)
	{
		Output[Pixel] = Scene;
		return;
	}

	const WaterMaterial Material  = LoadWaterMaterial(FrontWaterMaterial(Water));
	const GPUViewCamera Camera    = GPUScene::GPUSceneScene[0].CameraCur;
	const float         Depth     = FrontDepth[Pixel];
	const float3        P         = ReconstructWorldPositionFromDepth(Pixel, Depth, Parameters.Size, Camera.InverseViewProjectionMatrix);
	const float3        V         = normalize(Camera.CameraPosition.xyz - P);
	const float3        N         = NormalDecode(FrontNormal[Pixel]);
	const float         Roughness = FrontRoughness[Pixel];
	const float         NoV       = saturate(dot(N, V));

	// The bed, moved by the ripples: a tilted surface bends the view by about a quarter of its slope
	const float2 Uv  = PixelToScreenUV(Pixel, Parameters.Size);
	WaterBed     Bed = FindBed(Uv, P, Depth);
	if (Bed.Valid)
	{
		const float2 Shift    = -N.xz * 0.25 * min(Bed.Depth, 3.0);
		const float4 Clip     = mul(Camera.ViewProjectionMatrix, float4(Bed.Position + float3(Shift.x, 0, Shift.y), 1));
		if (Clip.w > 0)
		{
			const WaterBed Moved = FindBed(ClipToScreenUV(Clip), P, Depth);
			if (Moved.Valid && all(saturate(Moved.Uv) == Moved.Uv))
			{
				Bed = Moved;
			}
		}
	}

	// Light goes down to the bed and back up along the refracted view. Without a bed the water is deep.
	const float  SinRefracted  = sqrt(saturate(1 - V.y * V.y)) / WATER_IOR;
	const float  Path          = Bed.Depth * (1 + rcp(sqrt(1 - SinRefracted * SinRefracted)));
	const float3 Transmittance = Bed.Valid ? exp(-Material.Extinction * Path) : 0;

	// The light that reaches the water
	bool         HasCapture;
	const float3 CaptureLight = EvaluateReflectionCaptureRadiance(P, float3(0, 1, 0), float3(0, 1, 0), 1.0, HasCapture);
	const float3 Up           = float3(0, 1, 0);
	float3 Light = CaptureLight; // over pi, as GI
	if (Parameters.HasGI != 0 && Bed.Valid)
	{
		Light = WaterGI(Pixel);
	}
	else if (!HasCapture)
	{
		Light = SkyLight(Up);
	}

	float3 Glint  = 0;
	float3 BedSun = 1; // what the caustics make of the light on the bed
	// The light on the foam: it lies on the slopes of the waves, and those that turn from the bright
	// side of the sky are darker. What a slope sees below the horizon is dark water
	float3 Foam  = Light * min(SkyLight(N) / max(SkyLight(Up), 1e-6), 2) * (0.5 + 0.5 * saturate(N.y));
	if (Parameters.Sun >= 0)
	{
		const GPULight Sun = GPUScene::GPUSceneLights[Parameters.Sun];
		const float3   L   = Sun.Direction.xyz;
		if (L.y > 0)
		{
			float Shadow = 1;
			if ((Sun.Flags & GPULIGHT_FLAG_SHADOW) != 0)
			{
				const float CameraDepth = -mul(Camera.ViewMatrix, float4(P, 1)).z;
				[branch] if ((Sun.Flags & GPULIGHT_FLAG_RAYTRACED_SHADOW) != 0)
				{
					uint2 Lit;
					Shadow = FindBedInSun(Pixel, L, Lit) ? SunMask[Lit] : 1;
				}
				else
				{
					Shadow = EvaluateRasterShadow(Sun, P, Up, CameraDepth);
				}
			}
			if (Bed.Valid)
			{
				// only the sun's part of it: the bed is lit already
				const float  BedShadow = (Sun.Flags & GPULIGHT_FLAG_SHADOW) != 0 && (Sun.Flags & GPULIGHT_FLAG_RAYTRACED_SHADOW) != 0 ? SunMask[Bed.Pixel] : Shadow;
				const float3 FromSun   = Sun.Color.rgb * saturate(dot(NormalDecode(SceneNormal[Bed.Pixel]), L)) * BedShadow / PI;
				BedSun = 1 + FromSun / max(FromSun + Light, 1e-5) * (SunOnBed(Bed.Uv) - 1);
			}
			Light += Sun.Color.rgb * L.y * Shadow / PI;
			Foam  += Sun.Color.rgb * saturate(dot(N, L)) * Shadow / PI;

			// Where the sun glints, the reflected ray goes to it: it hit something, so the sun is hidden.
			// This also works past the reach of the shadow maps.
			const float Shine = EvaluateGGXLobe(N, V, L, WATER_F0.xxx, max(Roughness, 0.08)).x * saturate(dot(N, L));
			[branch] if (Shine > 1e-4 && ReflectedRays[Pixel].w <= 0) // white foam sends back 0.25: less than this isn't seen
			{
				Glint = Shine * Sun.Color.rgb;
			}
		}
	}

#if LOCAL_LIGHTS
	EvaluateLocalLights(Pixel, P, N, V, Roughness, FrontWaterFoam(Water), Foam, Glint);
#endif

	// What it reflects: the shared trace, or without ray tracing the captures, or the sky
	float3 Reflected = BlendReflectionRadiance(Reflections[Pixel].rgb, P, N, V, Roughness, ReflectionCapturesRuntimeRTAvailable());
	if (!ReflectionCapturesRuntimeRTAvailable() && !HasCapture)
	{
		Reflected = Sky::Atmosphere(P, reflect(-V, N), normalize(GPUScene::GPUSceneScene[0].SunDirection.xyz), GPUScene::GPUSceneScene[0].Sky, false);
	}
	const float  Fresnel    = SampleEnvBRDF(ReflectionCaptureBRDFLUT, ReflectionCaptureSampler, WATER_F0.xxx, Roughness, NoV).x;
	float3       Behind     = Bed.Valid ? SceneColour.SampleLevel(LinearSampler, Bed.Uv, 0).rgb * BedSun : 0;
	if (Depth == SceneDepth[Pixel]) // the film on a beach: wet sand is darker
	{
		Behind *= 0.6;
	}
	const float3 Body       = Material.Colour * Light;
	const float3 Clear      = lerp(Body, Behind, Transmittance) * (1 - Fresnel) + Reflected * Fresnel + Glint;
	const float3 Result     = lerp(Clear, Foam * FOAM_ALBEDO, FrontWaterFoam(Water));

	Output[Pixel] = float4(lerp(Scene.rgb, Result, FrontWaterEdge(Water)), 1);
}

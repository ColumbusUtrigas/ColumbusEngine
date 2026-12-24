#pragma pack_matrix(row_major)

#include "MaterialLayers.hlsli"

struct RayPayload
{
	float3 Colour;
	float3 Emissive;
	float  HitDistance;
	float3 Normal;
	float3 GeometricNormal;
	uint   ObjectId;
	float2 RoughnessMetallic;
	float  Alpha;
	int    ShadingMode;
	float  AlphaCutoff;
	MaterialLayers Layers; // see SetBRDFLayers
	float3 Tangent;        // surface frame the layers are in, flipped with the normal
	float3 Bitangent;
	float3 VertexNormal;
};

#define PAYLOAD_HAS_GEOMETRIC_NORMAL 1
#define PAYLOAD_HAS_ALPHA_MASK 1
#define PAYLOAD_HAS_LAYERS 1

#include "GPUScene.hlsli"
#include "RayTracingShadowVisibility.hlsli"
#include "Common.hlsli"
#include "SkyCommon.hlsli"
#include "Water.hlsli"

// TODO: remove ifdef
#ifdef RAYGEN_SHADER

#define PATH_INSTANCE_MASK (RT_INSTANCE_MASK_VISIBLE | RT_INSTANCE_MASK_WATER)
#include "CommonRayTracing.hlsli"

#define SET 2

[[vk::binding(0, SET)]] RaytracingAccelerationStructure AccelerationStructure;
[[vk::binding(1, SET)]] RWTexture2D<float4> Output;
[[vk::binding(2, SET)]] RWTexture2D<float4> History;
[[vk::binding(3, SET)]] Texture2DArray<float4> Waves;
[[vk::binding(4, SET)]] SamplerState        WaveSampler;
[[vk::binding(5, SET)]] Texture2DArray<float4> Shape; // of the ocean
[[vk::binding(6, SET)]] Texture2D<float>    BubblePattern;

// TODO: make it a cbuffer
[[vk::push_constant]]
struct _Params
{
	int RandomNumber;
	int FrameNumber;
	int Reset;
	int Bounces;
	int FirstRow; // of this strip
	int Rows;     // of the image
} Params;

static const float PATH_RAY_LENGTH = 100000.0f;
static const int   PATH_WATER_STEPS = 40; // reflections, refractions and particles on the way

// Tracing a ray without a direction can hang the GPU
bool IsRayValid(float3 Origin, float3 Direction)
{
	const float Length = dot(Direction, Direction);
	return all(isfinite(Origin)) && isfinite(Length) && abs(Length - 1) < 0.01;
}

///////////////////////////////////////////////////////////////////////////////////////////////
// Water: the reference for Water.cpp, with the same ripples and material. Rays reflect or refract at
// the surface and wander through the water, which absorbs and scatters.

float WaterFresnel(float CosFrom, float IorFrom, float IorTo)
{
	const float SinTo = IorFrom / IorTo * sqrt(saturate(1 - CosFrom * CosFrom));
	if (SinTo >= 1)
	{
		return 1; // total reflection
	}
	const float CosTo    = sqrt(1 - SinTo * SinTo);
	const float Parallel = (IorTo * CosFrom - IorFrom * CosTo) / (IorTo * CosFrom + IorFrom * CosTo);
	const float Across   = (IorFrom * CosFrom - IorTo * CosTo) / (IorFrom * CosFrom + IorTo * CosTo);
	return 0.5 * (Parallel * Parallel + Across * Across);
}

// Metres from the point under where the light of something Height above the water comes in, for a point Depth below
// it and Away to the side: where the angles are as refraction wants them
float FindRefraction(float Depth, float Height, float Away)
{
	float Near = 0, Far = Away;
	for (int i = 0; i < 20; i++)
	{
		const float Middle = 0.5 * (Near + Far);
		const float Rest   = Away - Middle;
		if (WATER_IOR * Middle * sqrt(Rest * Rest + Height * Height) < Rest * sqrt(Middle * Middle + Depth * Depth))
		{
			Near = Middle;
		}
		else
		{
			Far = Middle;
		}
	}
	return 0.5 * (Near + Far);
}

// A light at a point in the water, through a flat surface: no light patterns.
// Depth: of the point, the same for all lights; below 0 until one has needed it
RayTracedLightSample SampleLightInWater(GPULight Light, WaterMaterial Water, float3 Origin, inout float Depth, inout uint RngState)
{
	const float2 Xi = Random::UniformDistrubition2d(RngState);
	RayTracedLightSample Sample = SampleRayTracedLight(Light, Origin, Xi);
	if (!Sample.Valid || Sample.Direction.y <= 0)
	{
		return InvalidRayTracedLightSample();
	}

	if (Light.Type != GPULIGHT_DIRECTIONAL)
	{
		if (Depth < 0)
		{
			RayPayload Over;
			TraceClosestHitSkippingAlphaMask(AccelerationStructure, Over, Origin, float3(0, 1, 0), PATH_RAY_LENGTH, RAY_FLAG_FORCE_OPAQUE, true, PATH_INSTANCE_MASK);
			Depth = Over.HitDistance > 0 && Over.ShadingMode == MATERIAL_SHADING_WATER ? Over.HitDistance : PATH_RAY_LENGTH;
		}
		const float3 ToLight = Sample.Direction * Sample.Distance;
		const float  Height  = ToLight.y - Depth;
		if (Height <= 0)
		{
			return InvalidRayTracedLightSample();
		}
		const float  Away    = length(ToLight.xz);
		const float  Across  = FindRefraction(Depth, Height, Away);
		const float2 Aside   = Away > 1e-5 ? ToLight.xz / Away * Across : 0;
		const float3 Surface = Origin + float3(Aside.x, Depth, Aside.y);
		Sample = SampleRayTracedLight(Light, Surface, Xi);
		if (!Sample.Valid || Sample.Direction.y <= 0)
		{
			return InvalidRayTracedLightSample();
		}
		if (Light.Type == GPULIGHT_POINT || Light.Type == GPULIGHT_SPOT) // these fade over the whole way
		{
			Sample.Radiance *= RayTracedLightRangeAttenuation(Sample.Distance + length(Surface - Origin), Light.Range) / max(RayTracedLightRangeAttenuation(Sample.Distance, Light.Range), 1e-6);
		}
	}

	const float3 Air  = Sample.Direction;
	const float3 Down = refract(-Air, float3(0, 1, 0), 1 / WATER_IOR);
	if (!IsRayValid(Origin, Air) || !IsRayValid(Origin, Down))
	{
		return InvalidRayTracedLightSample();
	}

	RayPayload Surface;
	TraceClosestHitSkippingAlphaMask(AccelerationStructure, Surface, Origin, -Down, PATH_RAY_LENGTH, RAY_FLAG_FORCE_OPAQUE, true, PATH_INSTANCE_MASK);
	if (Surface.HitDistance <= 0 || Surface.ShadingMode != MATERIAL_SHADING_WATER)
	{
		return InvalidRayTracedLightSample();
	}

	const float3 Above = Origin - Down * Surface.HitDistance + float3(0, 0.002, 0);
	Sample.Direction = -Down;
	Sample.Radiance *= (1 - WaterFresnel(Air.y, 1, WATER_IOR)) * Air.y / -Down.y * exp(-Water.Extinction * Surface.HitDistance);
	Sample.Radiance *= TraceShadowRayWithAlphaMask(AccelerationStructure, Above, Air, Sample.Distance, RAY_FLAG_FORCE_OPAQUE, true);
	return Sample;
}

///////////////////////////////////////////////////////////////////////////////////////////////

float3 TracePath(float3 Origin, float3 Direction, int MaxBounces, inout uint RngState)
{
	float3 Radiance    = 0;
	float3 Attenuation = 1;
	RayPayload Payload;

	WaterMaterial Water = (WaterMaterial)0;
	bool InWater  = false;
	bool SunTaken = false; // the last surface has taken the sun from the light, not from the sky

	int Bounce = 0;
	for (int Step = 0; Step < PATH_WATER_STEPS + MaxBounces && Bounce <= MaxBounces; Step++)
	{
		if (!IsRayValid(Origin, Direction))
		{
			break;
		}

		TraceClosestHitSkippingAlphaMask(AccelerationStructure, Payload, Origin, Direction, PATH_RAY_LENGTH, RAY_FLAG_FORCE_OPAQUE, true, PATH_INSTANCE_MASK);
		const bool Hit = Payload.HitDistance > 0;

		if (InWater)
		{
			// How far to the next particle, for one of the three colours; weighted as if any could have been picked
			const float2 Xi       = Random::UniformDistrubition2d(RngState);
			const float  Flight   = -log(max(1 - Xi.x, 1e-7)) / Water.Extinction[min((uint)(Xi.y * 3), 2)];
			const float  Distance = Hit ? Payload.HitDistance : PATH_RAY_LENGTH;
			const float3 Left     = exp(-Water.Extinction * min(Flight, Distance));
			if (Flight < Distance)
			{
				Attenuation *= WaterScattering(Water) * Water.Extinction * Left / max(dot(Water.Extinction * Left, 1.0 / 3.0), 1e-20);
				const float Keep = min(max(Attenuation.r, max(Attenuation.g, Attenuation.b)) * 1.5, 1);
				if (Random::UniformDistrubition2d(RngState).x >= Keep)
				{
					break;
				}
				Attenuation /= Keep;

				Origin += Direction * Flight;
				float Depth = -1;
				for (uint i = 0; i < GPUScene::GetLightsCount(); i++)
				{
					const RayTracedLightSample Lit = SampleLightInWater(GPUScene::GPUSceneLights[i], Water, Origin, Depth, RngState);
					if (Lit.Valid)
					{
						Radiance += SanitizeRadiance(Attenuation * Lit.Radiance / (4 * PI));
					}
				}
				Direction = Random::RandomDirectionSphere(Random::UniformDistrubition2d(RngState));
				continue;
			}
			Attenuation *= Left / max(dot(Left, 1.0 / 3.0), 1e-20);
			if (!Hit)
			{
				break; // out below the water's edge
			}
		}

		if (!Hit)
		{
			const float3 Sun = normalize(GPUScene::GPUSceneScene[0].SunDirection.xyz);
			Radiance += SanitizeRadiance(Attenuation * (SunTaken ? Sky::Atmosphere(Origin, Direction, Sun, GPUScene::GPUSceneScene[0].Sky, false) : Payload.Colour));
			break;
		}

		const float3 HitPoint = Origin + Direction * Payload.HitDistance;

		bool Foam = false; // on the water: shaded as any surface
		if (Payload.ShadingMode == MATERIAL_SHADING_WATER)
		{
			const GPUSceneMeshCompact Mesh  = GPUScene::GPUSceneMeshes[NonUniformResourceIndex(Payload.ObjectId)];
			const bool   Below   = Payload.GeometricNormal.y < 0; // it looks at the ray
			const float  Side    = Below ? -1 : 1;
			const float3 Up      = Payload.VertexNormal * Side;
			const float2 Along   = Payload.Tangent.xz * Side;
			Water = LoadWaterMaterial(Mesh.MaterialId());
			const float  Flow    = GPUScene::LoadWater(Mesh).Flow;

			// All of the ripples: the samples of a pixel are spread over it
			const bool         Ocean     = OCEAN_SLOT(Mesh.Flags()) != 0 && GPUScene::GPUSceneScene[0].OceanBuffer != 0;
			const float2       Position  = Ocean ? Payload.Tangent.xz : HitPoint.xz;
			const float2       Dx        = float2(1e-3, 0), Dy = float2(0, 1e-3);
			const SeaState     Sea       = FindSeaState(Mesh);
			const float        Time      = GPUScene::GPUSceneScene[0].Time;
			const WaterPlace   Place     = FindWaterPlace(Mesh, Position, Ocean ? 1e6 : LAP_REACH);
			const float2       Current   = Ocean ? 0 : Place.Flows ? Place.Current : Flow != 0 && dot(Along, Along) > 1e-8 ? normalize(Along) * Flow : 0;
			const float4       Steepness = LocalSteepness(Water, Sea, Place, Position, Current, Time);
			const FlowCorners  Corners   = FindFlowCorners(Mesh, !Ocean && Place.Flows, Place, Position);
			RippleSample       Ripple    = EvaluateWaterWaves(Waves, WaveSampler, Steepness, Position, Dx, Dy, Current, abs(Flow), Corners, Ocean);
			const float3 V = -Direction;
			if (!Ocean)
			{
				Ripple.Slope += RaisedSlopeNow(Place, Position, Time) + EvaluateLapWave(Place, Sea, Position, Time).Slope;
			}
			float3 N = normalize(Up - float3(Ripple.Slope.x, 0, Ripple.Slope.y)) * Side;
			float  Covered = 0;
			if (Ocean)
			{
				const ShoreWave Shore = EvaluateShoreWave(Place, Sea, Position, Time, 0);
				Ripple.Slope += Shore.Slope;
				const OceanSurface Moved = EvaluateOceanSurface(Shape, WaveSampler, Steepness, Position, Dx, Dy, Ripple);
				N = Moved.Normal * Side;
				const float Rim = Shore.Run * smoothstep(0.1, 0.4, Sea.Height) * 0.4 * exp(-Place.Depth / 0.35);
				Covered = FoamPattern(BubblePattern, WaveSampler, saturate(max(Moved.Foam, Shore.Foam) + Rim), Position, Dx, Dy);
			}
			else if (Flow != 0)
			{
				Covered = FlowFoamPattern(BubblePattern, WaveSampler, Corners, Place.Foam * 0.95, Position, Dx, Dy, Time);
				Covered = lerp(Covered, FallFoam(BubblePattern, WaveSampler, Place, HitPoint, Up, Time, float3(1e-3, 0, 0), float3(0, 0, 1e-3)), FallShare(Place, Up, Payload.GeometricNormal)); // as WaterSurface.hlsl
			}
			if (!Below && Random::UniformDistrubition2d(RngState).x < Covered)
			{
				Foam = true;
				Payload.Colour            = FOAM_ALBEDO;
				Payload.Emissive          = 0;
				Payload.Normal            = Up; // it lies over the ripples
				Payload.RoughnessMetallic = float2(1, 0);
				Payload.Layers            = DefaultMaterialLayers();
			}
			if (!Foam)
			{
				const float3 R     = reflect(Direction, N);
				const float  Under = 0.02 - dot(R, Up * Side); // as WaterSurface.hlsl
				if (Under > 0)
				{
					N = normalize(V + normalize(R + Up * Side * Under));
				}

				const float From = Below ? WATER_IOR : 1;
				const float To   = Below ? 1 : WATER_IOR;

				if (!Below)
				{
					for (uint i = 0; i < GPUScene::GetLightsCount(); i++)
					{
						const GPULight Light = GPUScene::GPUSceneLights[i];
						const RayTracedLightSample Lit = SampleRayTracedLight(Light, HitPoint, Random::UniformDistrubition2d(RngState));
						if (Lit.Valid && dot(N, Lit.Direction) > 0)
						{
							const float3 Glint = EvaluateGGXLobe(N, V, Lit.Direction, WATER_F0.xxx, 0.08) * dot(N, Lit.Direction) * Lit.Radiance;
							if (any(Glint > 1e-5))
							{
								Radiance += SanitizeRadiance(Attenuation * Glint * TraceShadowRayWithAlphaMask(AccelerationStructure, HitPoint + float3(0, 0.002, 0), Lit.Direction, Lit.Distance, RAY_FLAG_FORCE_OPAQUE, true));
							}
						}
					}
				}

				if (Random::UniformDistrubition2d(RngState).x < WaterFresnel(saturate(dot(N, V)), From, To))
				{
					Direction = reflect(Direction, N);
					Origin    = HitPoint + Payload.GeometricNormal * 0.002;
					InWater   = Below;
				}
				else
				{
					Direction = refract(Direction, N, From / To);
					Origin    = HitPoint - Payload.GeometricNormal * 0.002;
					InWater   = !Below;
					Attenuation *= (From * From) / (To * To); // radiance is higher in the denser
				}
				SunTaken = true;
				continue;
			}
		}

		BRDFData BRDF = GetPayloadBRDF(Payload, Direction);
		Origin = HitPoint + Payload.GeometricNormal * 0.001;

		Radiance += SanitizeRadiance(Payload.Emissive * Attenuation);
		if (InWater)
		{
			float Depth = -1;
			for (uint i = 0; i < GPUScene::GetLightsCount(); i++)
			{
				const RayTracedLightSample Lit = SampleLightInWater(GPUScene::GPUSceneLights[i], Water, Origin, Depth, RngState);
				if (Lit.Valid)
				{
					Radiance += SanitizeRadiance(EvaluateRayTracedLightSample(BRDF, Lit, 1) * Attenuation);
				}
			}
		}
		else
		{
			Radiance += SanitizeRadiance(RayTraceEvaluateDirectLightingWithAlphaMask(AccelerationStructure, Origin, RngState, BRDF, true) * Attenuation);
		}

		const BRDFSample Sample = SamplePathBRDF(BRDF, RngState);
		BRDF.L    = Sample.Dir;
		Direction = Sample.Dir;

		// below the surface only through thin transmission, continuing from the back
		const float NdotL = dot(BRDF.N, BRDF.L);
		if ((NdotL <= 0.0 && BRDF.Transmission <= 0.0) || !isfinite(Sample.Pdf) || Sample.Pdf <= 1e-5 || any(isnan(Direction)) || any(isinf(Direction)))
		{
			break;
		}
		if (NdotL < 0.0)
		{
			Origin = PathOriginBehind(HitPoint, Origin, Direction);
		}

		Attenuation *= ClampPathWeight(EvaluateBRDFCos(BRDF) / Sample.Pdf, 8.0);
		Attenuation  = ClampPathWeight(Attenuation, 16.0);
		SunTaken = InWater;
		Bounce++;
	}

	return SanitizeRadiance(Radiance);
}

[shader("raygeneration")]
void RayGen()
{
	const int2 pixel = DispatchRaysIndex().xy + int2(0, Params.FirstRow);
	uint RngState = Random::Hash(Random::Hash(pixel.x) + Random::Hash(pixel.y) + (Params.RandomNumber)); // Initial seed
	const float2 PixelJitter = Random::UniformDistrubition2d(RngState);
	const float2 uv = (float2(pixel) + PixelJitter) / float2(DispatchRaysDimensions().x, Params.Rows);
	const float2 ndc = ScreenUVToNDC(uv);

	float4 DirectionCameraSpace = float4(ndc, DEVICE_DEPTH_FAR, 1);
	float4 DirectionWorldSpace = mul(GPUScene::GPUSceneScene[0].CameraCur.InverseViewProjectionMatrix, DirectionCameraSpace);
	DirectionWorldSpace /= DirectionWorldSpace.w; // perspective divide
	float3 Direction = normalize(DirectionWorldSpace.xyz - GPUScene::GPUSceneScene[0].CameraCur.CameraPosition.xyz);

	float3 Sample = TracePath(GPUScene::GPUSceneScene[0].CameraCur.CameraPosition.xyz, Direction, Params.Bounces, RngState);
	if (any(isnan(Sample)) || any(isinf(Sample)))
	{
		Sample = float3(0, 0, 0);
	}
	Sample = max(Sample, 0.0.xxx);

    float3 FinalColor = float3(0, 0, 0);

    if (Params.Reset == 1)
	{
        FinalColor = Sample;
    }

	if (Params.Reset == 0)
	{
		float3 previous = History[pixel].rgb;
		if (any(isnan(previous)) || any(isinf(previous)))
		{
			previous = float3(0, 0, 0);
		}
		previous = max(previous, 0.0.xxx);
		float factor = 1.0 / max(float(Params.FrameNumber), 1.0);
        FinalColor = lerp(previous, Sample, factor);
    }

    Output[pixel] = float4(FinalColor, 1);
}

#endif

[shader("miss")]
void Miss(inout RayPayload payload)
{
	if (IsOpaqueShadowRay())
	{
		payload.HitDistance = -1.0f;
		return;
	}

    float3 Sun = normalize(GPUScene::GPUSceneScene[0].SunDirection.xyz);
	
	payload.Colour = Sky::Atmosphere(WorldRayOrigin(), WorldRayDirection(), Sun, GPUScene::GPUSceneScene[0].Sky);
	payload.Emissive = 0.0.xxx;
	payload.HitDistance = -1.0;
}

#include "RayTracingClosestHit.hlsli"

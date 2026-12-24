// Starts occluded; only the miss shader marks the ray as lit. The cone (see GPUScene.hlsli
// MaterialCoordsRayCone) picks the alpha mip of masked casters, and reports it as texture
// streaming feedback when the pixel is one that reports. Soft shadows would allow a wider cone;
// this one stays sharp.
struct Payload
{
	float Visibility;
	float ConeWidth;  // at the origin
	float ConeSpread; // per unit of distance
	uint  Feedback;
};

#define PAYLOAD_TYPE Payload
#define TEXTURE_FEEDBACK 1

#include "../GPUScene.hlsli"

#ifdef RAYGEN_SHADER
#include "../Common.hlsli"
#include "../RayTracingLightSampling.hlsli"

#include "../TiledLightsCommon.hlsli"
#include "RTShadowCheckerboard.hlsli"

#define SET 2

// INPUTS
[[vk::binding(0, SET)]] RaytracingAccelerationStructure AccelerationStructure;
[[vk::binding(1, SET)]] Texture2D<float>  InputDepth;
[[vk::binding(2, SET)]] Texture2D         InputNormal;

// OUTPUTS
// The output array is variable-count, so it must stay the highest binding in the set.
#if FUSED
// Capacity matches RTShadowMaskDescriptorCount and deferred lighting.
[[vk::binding(3, SET)]] StructuredBuffer<uint> LightTiles;
[[vk::binding(4, SET)]] Texture2D<uint> VisBuffer; // for the material: transmissive pixels see lights behind them
[[vk::binding(5, SET)]] Texture2D<float> FrontDepth; // the nearest water's, and the scene's elsewhere
[[vk::binding(6, SET)]] Texture2D<uint> FrontWater;
[[vk::binding(7, SET)]] [[vk::image_format("r8")]] RWTexture2D<float> OutputShadows[1000];
#else
[[vk::binding(3, SET)]] Texture2D<uint> VisBuffer;
[[vk::binding(4, SET)]] Texture2D<float> FrontDepth;
[[vk::binding(5, SET)]] Texture2D<uint> FrontWater;
[[vk::binding(6, SET)]] [[vk::image_format("r8")]] RWTexture2D<float> OutputShadows[1];
#endif

[[vk::push_constant]]
struct _Params
{
	uint Random;
	uint LightId;
	uint ShadowCount;
	uint SkipUnlit;
	uint CheckerboardFrame; // ~0u: trace every pixel
	uint HasWater; // FrontWater and FrontDepth are the frame's
} Params;

// One bit per output index in each array; mirrored by RTShadowOutputModes in RayTracedShadows.cpp.
struct ShadowOutputModes
{
	uint4 PackedBits[8];       // output is an 8x4 bitmask texture
	uint4 CheckerboardBits[8]; // output is denoised, so only half its pixels are traced
};

[[vk::binding(0, 3)]] ConstantBuffer<ShadowOutputModes> OutputModes;

#if PACKED
[[vk::binding(1, 3)]] [[vk::image_format("r32ui")]] RWTexture2D<uint> PackedShadows[1000];
#endif

bool IsOutputModeBitSet(uint4 Bits[8], uint Index)
{
	return (Bits[Index / 128][(Index / 32) % 4] & (1u << (Index % 32))) != 0;
}

bool IsPackedOutput(uint Index)
{
#if PACKED
	return IsOutputModeBitSet(OutputModes.PackedBits, Index);
#else
	return false;
#endif
}

bool IsCheckerboardOutput(uint Index)
{
	return Params.CheckerboardFrame != 0xffffffffu && IsOutputModeBitSet(OutputModes.CheckerboardBits, Index);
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

// Mirrors the cases where GBufferLightingPass adds nothing for this light, so the mask value is
// never read. Range and spot cone are already rejected by SampleRayTracedLight.
// Transmissive surfaces are lit from behind too.
bool LightCanContribute(GPULight Light, float3 Origin, float3 N, bool Transmissive)
{
	switch (Light.Type)
	{
	case GPULIGHT_DIRECTIONAL:
		return Transmissive || dot(N, Light.Direction.xyz) > 0;
	case GPULIGHT_POINT:
	case GPULIGHT_SPOT:
		return Transmissive || dot(N, normalize(Light.Position.xyz - Origin)) > 0;
	case GPULIGHT_RECTANGLE:
	case GPULIGHT_DISC:
	{
		if ((Light.Flags & GPULIGHT_FLAG_TWOSIDED) != 0)
		{
			return true;
		}

		// LTC is exactly zero behind a one-sided emitter. Its horizon clipping is approximate,
		// so a light below the surface's horizon may still contribute and is not rejected.
		const float3x3 Basis = AreaLightBasis(Light);
		return dot(Origin - Light.Position.xyz, cross(Basis[0], Basis[1])) >= 0;
	}
	default:
		return true;
	}
}

float TraceLightShadow(GPULight Light, float3 Origin, float RayBias, uint RngState, uint2 Pixel)
{
	RayTracedLightSample LightSample = SampleRayTracedLight(Light, Origin, Random::UniformDistrubition2d(RngState));

	if (!LightSample.Valid)
	{
		return 0.0;
	}

	const float3 Direction = normalize(LightSample.Direction);

	RayDesc Ray;
	Ray.Origin    = Origin + Direction * RayBias;
	Ray.TMin      = 0.0;
	Ray.Direction = Direction;
	Ray.TMax      = LightSample.Distance;

	// Any intersection occludes, so stop at the first accepted one. Opaque instances skip
	// any-hit entirely; alpha-masked instances are FORCE_NO_OPAQUE and filtered in AnyHit.
	// A shadow pixel needs its casters resolved to a pixel's width at the receiver: rays to the sun
	// are parallel, so it stays; rays to a local light narrow to it.
	GPUScene::TextureFeedbackBegin(Pixel);
	Payload ShadowPayload;
	ShadowPayload.Visibility = 0.0;
	ShadowPayload.ConeWidth  = GPUScene::PixelFootprint(Origin, (float)GPUScene::GPUSceneScene[0].RenderSize.y);
	ShadowPayload.ConeSpread = Light.Type == GPULIGHT_DIRECTIONAL ? 0.0 : -ShadowPayload.ConeWidth / max(LightSample.Distance, 1e-3);
	ShadowPayload.Feedback   = GPUScene::TextureFeedbackActive() ? 1u : 0u;
	TraceRay(AccelerationStructure, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER, RT_INSTANCE_MASK_SHADOW_CASTER, 0, 0, 0, Ray, ShadowPayload);
	return ShadowPayload.Visibility;
}

// Everything one pixel needs for tracing. Off-screen pixels (padding of the packed layout, or a
// pair's partner past an odd screen edge) have Valid false.
struct ShadowPixel
{
	uint2  Pixel;
	bool   Valid;
	float  Depth;
	float3 Origin;
	float  RayBias;
	uint   RngState;
	float3 Normal;
	bool   Transmissive; // GPUMATERIAL_FLAG_TRANSMISSION
};

bool IsTransmissivePixel(uint2 Pixel)
{
	const uint Id = VisBuffer[Pixel];
	if (Id == 0) // VISBUFFER_EMPTY
	{
		return false;
	}

	const int MaterialId = GPUScene::LoadVisBufferMaterialId(Id);
	return MaterialId >= 0 && (GPUScene::GPUSceneMaterials[MaterialId].Flags() & GPUMATERIAL_FLAG_TRANSMISSION) != 0;
}

ShadowPixel LoadShadowPixel(uint2 Pixel, uint2 RenderSize)
{
	ShadowPixel P;
	P.Pixel    = Pixel;
	P.Valid    = all(Pixel < RenderSize);
	const bool OnWater = P.Valid && Params.HasWater != 0 && FrontWaterCatchesSun(FrontWater[Pixel]);
	P.Depth    = OnWater ? FrontDepth[Pixel] : P.Valid ? InputDepth[Pixel] : 0.0;
	P.Origin   = ReconstructWorldPositionFromDepth(Pixel, P.Depth, RenderSize, GPUScene::GPUSceneScene[0].CameraCur.InverseViewProjectionMatrix);
	P.RayBias  = max(0.02, 0.0002 * distance(P.Origin, GPUScene::GPUSceneScene[0].CameraCur.CameraPosition.xyz));
	P.RngState = Random::Hash(Random::Hash(Pixel.x) + Random::Hash(Pixel.y) + Params.Random);
	P.Normal   = OnWater ? float3(0, 1, 0) : P.Valid ? NormalDecode(InputNormal[Pixel].rg) : float3(0, 0, 1); // Same decode as deferred lighting.
	P.Transmissive = P.Valid && IsTransmissivePixel(Pixel);
	return P;
}

bool IsShadowPixelScene(ShadowPixel P)
{
	return P.Valid && !IsSkyDepth(P.Depth);
}

// Defines a pixel's outputs before any light writes: shadowed in R8 masks (the sky, and tiles
// without the light, stay that way), lit padding lanes in packed masks (compaction expects them).
void ClearShadowPixel(ShadowPixel P)
{
	for (uint i = 0; i < Params.ShadowCount; i++)
	{
		if (IsPackedOutput(i))
		{
			if (!P.Valid)
			{
				WriteShadow(i, P.Pixel, 1.0);
			}
		}
		else if (P.Valid)
		{
			WriteShadow(i, P.Pixel, 0.0);
		}
	}
}

// Traces one light at one pixel and writes the result; SkipUnlit leaves the cleared value.
void ShadeShadowPixel(GPULight Light, uint OutputIndex, uint LightId, ShadowPixel P)
{
	if (!IsShadowPixelScene(P))
	{
		return;
	}

	if (Params.SkipUnlit != 0 && !LightCanContribute(Light, P.Origin, P.Normal, P.Transmissive))
	{
		return;
	}

	WriteShadow(OutputIndex, P.Pixel, TraceLightShadow(Light, P.Origin, P.RayBias, Random::Hash(P.RngState + Random::Hash(LightId)), P.Pixel));
}

// One light for a thread's pixels. Without checkerboarding only A is used. With it, A is the
// pair's active pixel and B its partner: when both lie on one surface and the mask is
// checkerboarded, A's single sample is written to both; otherwise each pixel traces its own.
void ShadeShadowLight(GPULight Light, uint OutputIndex, uint LightId, ShadowPixel A, ShadowPixel B, bool HasPartner, bool Share)
{
	if (HasPartner && Share && IsCheckerboardOutput(OutputIndex))
	{
		// The sample stands for both pixels, so it is skipped only if neither can be lit.
		if (Params.SkipUnlit != 0 && !LightCanContribute(Light, A.Origin, A.Normal, A.Transmissive) && !LightCanContribute(Light, B.Origin, B.Normal, B.Transmissive))
		{
			return;
		}

		const float Visibility = TraceLightShadow(Light, A.Origin, A.RayBias, Random::Hash(A.RngState + Random::Hash(LightId)), A.Pixel);
		WriteShadow(OutputIndex, A.Pixel, Visibility);
		WriteShadow(OutputIndex, B.Pixel, Visibility);
		return;
	}

	ShadeShadowPixel(Light, OutputIndex, LightId, A);

	if (HasPartner)
	{
		ShadeShadowPixel(Light, OutputIndex, LightId, B);
	}
}

[shader("raygeneration")]
void RayGen()
{
	const uint2 RenderSize = GPUScene::GPUSceneScene[0].RenderSize;
	const uint2 Index      = DispatchRaysIndex().xy;
	const bool  HasPartner = Params.CheckerboardFrame != 0xffffffffu;

	// Checkerboarding launches one thread per pair of pixels so every lane traces: the thread's
	// pixel is the active one of its row's pair, and its partner is handled alongside.
	const uint2 PixelA = HasPartner ? uint2(Index.x * 2 + ((Index.y + Params.CheckerboardFrame) & 1), Index.y) : Index;
	const uint2 PixelB = HasPartner ? GetRTShadowCheckerboardPartner(PixelA, Params.CheckerboardFrame) : PixelA;

	const ShadowPixel A = LoadShadowPixel(PixelA, RenderSize);
	ShadowPixel B = A;
	if (HasPartner)
	{
		B = LoadShadowPixel(PixelB, RenderSize);
	}
	const bool Share = HasPartner && CanShareRTShadowSample(A.Depth, B.Depth, A.Valid && B.Valid);

#if FUSED
	ClearShadowPixel(A);
	if (HasPartner)
	{
		ClearShadowPixel(B);
	}

	if (!IsShadowPixelScene(A) && !(HasPartner && IsShadowPixelScene(B)))
	{
		return;
	}

	// A pair lies in one 2x2 block, so both pixels share a light tile.
	const uint2 TilePixel  = IsShadowPixelScene(A) ? PixelA : PixelB;
	const uint  WordCount  = GetLightTileWordCount(GPUScene::GPUSceneScene[0].LightsCount);
	const uint2 Tile       = TilePixel / LightTileSize;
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

			ShadeShadowLight(Light, Light.RTShadowMaskIndex, LightId, A, B, HasPartner, Share);
		}
	}
#else
	GPULight Light = GPUScene::GPUSceneLights[Params.LightId];
	const bool Unshadowed = (Light.Flags & GPULIGHT_FLAG_SHADOW) == 0;

	ClearShadowPixel(A);
	if (HasPartner)
	{
		ClearShadowPixel(B);
	}

	if (Unshadowed)
	{
		if (IsShadowPixelScene(A)) WriteShadow(0, PixelA, 1.0);
		if (HasPartner && IsShadowPixelScene(B)) WriteShadow(0, PixelB, 1.0);
		return;
	}

	ShadeShadowLight(Light, 0, Params.LightId, A, B, HasPartner, Share);
#endif
}
#endif

[shader("miss")]
void Miss(inout Payload payload)
{
	payload.Visibility = 1.0;
}

[shader("anyhit")]
void AnyHit(inout Payload payload, BuiltInTriangleIntersectionAttributes attrib)
{
	const float3 Barycentrics = float3(1.0f - attrib.barycentrics.x - attrib.barycentrics.y, attrib.barycentrics.x, attrib.barycentrics.y);

	GPUScene::TextureFeedbackSet(payload.Feedback != 0);
	const float ConeWidth = payload.ConeWidth + payload.ConeSpread * RayTCurrent();
	if (GPUScene::ShouldIgnoreAlphaMaskedHit(InstanceID(), PrimitiveIndex(), Barycentrics, ConeWidth, WorldRayDirection()))
	{
		IgnoreHit();
	}
}

// Never invoked (rays use SKIP_CLOSEST_HIT_SHADER); the pipeline requires a closest-hit stage.
[shader("closesthit")]
void ClosestHit(inout Payload payload, BuiltInTriangleIntersectionAttributes attrib)
{
}

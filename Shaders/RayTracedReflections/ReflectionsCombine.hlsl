#pragma pack_matrix(row_major)

// A pixel's reflection out of the rays of its neighbourhood: each one's light counts by how much of it this
// pixel's own surface would send to the eye, against how likely the ray was. So a few rays do for many
// pixels, and each keeps its own normal and roughness. There may be fewer rays than pixels, see TraceScale.

#include "../GPUScene.hlsli"
#include "../Common.hlsli"
#include "../BRDF.hlsli"
#include "ReflectionRays.hlsli"

[[vk::binding(0, 2)]] Texture2D<float>  FrontDepth;
[[vk::binding(1, 2)]] Texture2D<float2> FrontNormal;
[[vk::binding(2, 2)]] Texture2D<float>  FrontRoughness; // of the traced lobe, see GetReflectionLobe
[[vk::binding(3, 2)]] Texture2D<float4> RayLight;       // and the distance it came from
[[vk::binding(4, 2)]] Texture2D<float4> Rays;           // direction
[[vk::binding(5, 2)]] Texture2D<float>  RayPdf;         // 0: no ray here
[[vk::binding(6, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Output; // light and distance, 0 no ray found, -1 reflects nothing

[[vk::push_constant]]
struct _Params
{
	uint2 Size;       // of the picture
	uint  TraceScale; // pixels a ray, each way
	uint  OutScale;   // pixels an output texel, each way
	uint  Frame;
	uint  Rays;       // looked at for a pixel
	float Radius;     // how far away at roughness 0.5, in pixels
	float MaxRoughness;
	float Brightest;  // light a ray may bring, 0 any
	float Range;      // see CompressReflection
} Parameters;

#define ROUGHNESS_FLOOR 0.05 // sharper lobes would fall between the rays

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const uint2 OutSize = (Parameters.Size + Parameters.OutScale - 1) / Parameters.OutScale;
	if (any(Id.xy >= OutSize))
	{
		return;
	}

	const uint2 Pixel     = ReflectionPixel(Id.xy, Parameters.OutScale, Parameters.Frame, Parameters.Size);
	const float Depth     = FrontDepth[Pixel];
	const float Roughness = FrontRoughness[Pixel];
	if (IsSkyDepth(Depth) || Roughness > Parameters.MaxRoughness)
	{
		Output[Id.xy] = float4(0, 0, 0, -1);
		return;
	}

	const GPUViewCamera Camera = GPUScene::GPUSceneScene[0].CameraCur;
	const float3 P       = ReconstructWorldPositionFromDepth(Pixel, Depth, Parameters.Size, Camera.InverseViewProjectionMatrix);
	const float3 N       = NormalDecode(FrontNormal[Pixel]);
	const float3 V       = normalize(Camera.CameraPosition.xyz - P);
	const float  NoV     = max(dot(N, V), 1e-4);
	const float  R       = max(Roughness, ROUGHNESS_FLOOR);
	const float  A2      = R * R * R * R;
	const float  OffPlane = rcp(max(GPUScene::PixelFootprint(P, (float)Parameters.Size.y) * 4, 1e-5));

	// The nearest rays first: where there are fewer than pixels, the four around it
	const bool   Fewer  = Parameters.TraceScale > Parameters.OutScale;
	const float2 At     = Fewer ? ((float2)Pixel + 0.5) / Parameters.TraceScale - 0.5 : (float2)Id.xy;
	const uint   Near   = Fewer ? 4 : 1;
	const uint   Count  = Roughness > ROUGHNESS_FLOOR ? max(Parameters.Rays, Near) : Near;
	const float  Radius = Parameters.Radius * saturate(Roughness * 2) / Parameters.TraceScale;
	const float  Turn   = frac(BlueNoise2(Id.xy + uint2(11, 53)).x + Parameters.Frame * 0.61803399) * TWO_PI;
	const int2   Last   = (int2)((Parameters.Size - 1) / Parameters.TraceScale);

	float3 Light   = 0;
	float  Weights = 0;
	float  Inverse = 0; // of the distance: the sky among near things would drown them
	for (uint i = 0; i < Count; i++)
	{
		int2 Ray = (int2)floor(At) + int2(i & 1, i >> 1);
		if (i >= Near)
		{
			const float Angle = Turn + i * 2.39996323;
			Ray = (int2)round(At + float2(cos(Angle), sin(Angle)) * Radius * sqrt((i + 0.5) / Count));
		}
		Ray = clamp(Ray, 0, Last);

		const float Pdf = RayPdf[Ray];
		if (Pdf <= 0)
		{
			continue;
		}

		const uint2  From = ReflectionPixel(Ray, Parameters.TraceScale, Parameters.Frame, Parameters.Size);
		const float3 Q    = ReconstructWorldPositionFromDepth(From, FrontDepth[From], Parameters.Size, Camera.InverseViewProjectionMatrix);
		const float4 Lit  = RayLight[Ray];
		const float3 L    = normalize(Q + Rays[Ray].xyz * Lit.a - P);
		const float3 H    = normalize(L + V);
		const float  NoL  = dot(N, L);
		const float  NoH  = saturate(dot(N, H));
		if (NoL <= 0)
		{
			continue;
		}

		// GGX and Smith, no Fresnel: it is light that comes in, the shading does the rest
		const float Lobe   = NoH * NoH * (A2 - 1) + 1;
		const float Smith  = NoL * sqrt(NoV * NoV * (1 - A2) + A2) + NoV * sqrt(NoL * NoL * (1 - A2) + A2);
		const float Sent   = A2 * ONE_OVER_PI / (Lobe * Lobe) * 0.5 / Smith * NoL;
		const float Plane  = max(exp(-abs(dot(Q - P, N)) * OffPlane), 1e-4); // never nothing: thin things may have no ray of their own
		const float Weight = min(Sent / Pdf, 4) * Plane;
		if (!(Weight > 0) || any(isnan(Lit)))
		{
			continue;
		}
		const float  Capped = Parameters.Brightest > 0 ? min(1, Parameters.Brightest / max(ReflectionLuminance(Lit.rgb), 1e-6)) : 1;
		Light   += CompressReflection(Lit.rgb * Capped, Parameters.Range) * Weight;
		Inverse += Weight / max(Lit.a, 1e-3);
		Weights += Weight;
	}

	Output[Id.xy] = Weights > 0 ? float4(ExpandReflection(Light / Weights, Parameters.Range), min(Weights / Inverse, REFLECTION_SKY_DISTANCE)) : 0;
}

#pragma pack_matrix(row_major)

// The last step: a few neighbours are mixed in where ReflectionsBlend.hlsl still has noise, that is where the light
// differs a lot between rays or few frames were seen. It is not fed back, so it doesn't add up over frames.

#include "../GPUScene.hlsli"
#include "../Common.hlsli"
#include "../BRDF.hlsli"
#include "ReflectionRays.hlsli"

[[vk::binding(0, 2)]] Texture2D<float>  FrontDepth;
[[vk::binding(1, 2)]] Texture2D<float2> FrontNormal;
[[vk::binding(2, 2)]] Texture2D<float>  FrontRoughness;
[[vk::binding(3, 2)]] Texture2D<float4> Input; // light, and frames + noise
[[vk::binding(4, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Output;

[[vk::push_constant]]
struct _Params
{
	uint2 Size;
	uint  Frame;
	float Radius; // in pixels, from roughness 0.125 on
	float Range;  // see CompressReflection
	float Dark;   // darker differences than this are none
} Parameters;

#define BLUR_SAMPLES 8
#define NOISY        0.15 // less noise than this is left alone, a share of the brightness

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const uint2 Pixel = Id.xy;
	if (any(Pixel >= Parameters.Size))
	{
		return;
	}

	const float4 Centre = Input[Pixel];
	const float  Noise  = frac(Centre.a);
	Output[Pixel] = Centre;
	if (Centre.a < 1 || Noise < NOISY)
	{
		return;
	}
	const float Roughness = FrontRoughness[Pixel];
	const float Radius    = Parameters.Radius * saturate(Roughness * 8) * saturate(Noise / NOISY - 1);
	if (Radius < 1)
	{
		return;
	}

	const GPUViewCamera Camera = GPUScene::GPUSceneScene[0].CameraCur;
	const float3 P        = ReconstructWorldPositionFromDepth(Pixel, FrontDepth[Pixel], Parameters.Size, Camera.InverseViewProjectionMatrix);
	const float3 N        = NormalDecode(FrontNormal[Pixel]);
	const float  OffPlane = rcp(max(GPUScene::PixelFootprint(P, (float)Parameters.Size.y) * 4, 1e-5));
	const float  Alike    = lerp(lerp(512, 32, saturate(Roughness * 2)), 8, saturate(Noise * 2)); // ripples and bumps are all different: where it is noisy they share
	const float  Turn     = frac(BlueNoise2(Pixel + uint2(37, 5)).x + Parameters.Frame * 0.61803399) * TWO_PI;
	const float3 Light    = CompressReflection(Centre.rgb, Parameters.Range);

	float4 Others[BLUR_SAMPLES]; // light and weight
	float  Bright = ReflectionLuminance(Light);
	float  Known  = 1;
	for (uint i = 0; i < BLUR_SAMPLES; i++)
	{
		Others[i] = 0;
		const float  Angle = Turn + i * 2.39996323;
		const int2   From  = (int2)Pixel + (int2)round(float2(cos(Angle), sin(Angle)) * Radius * sqrt((i + 0.75) / BLUR_SAMPLES));
		if (any(From < 0) || any(From >= (int2)Parameters.Size))
		{
			continue;
		}
		const float4 Other = Input[From];
		if (Other.a < 1)
		{
			continue;
		}
		const float3 Q = ReconstructWorldPositionFromDepth(From, FrontDepth[From], Parameters.Size, Camera.InverseViewProjectionMatrix);
		Others[i] = float4(CompressReflection(Other.rgb, Parameters.Range),
			exp(-abs(dot(Q - P, N)) * OffPlane) * pow(saturate(dot(NormalDecode(FrontNormal[From]), N)), Alike) * min(floor(Other.a), 8)); // those seen longer know more
		Bright += ReflectionLuminance(Others[i].rgb);
		Known  += 1;
	}
	Bright /= Known;

	// A difference in brightness counts by how much noise there may be, of all of them: one that is black may well be what is wrong
	const float Differs = rcp(max(Noise * max(Bright, Parameters.Dark) * 4, 1e-6));
	float4 Sum = float4(Light, 1) * min(floor(Centre.a), 8);
	for (uint k = 0; k < BLUR_SAMPLES; k++)
	{
		Sum += float4(Others[k].rgb, 1) * (Others[k].a * exp(-abs(ReflectionLuminance(Others[k].rgb) - ReflectionLuminance(Light)) * Differs));
	}
	Output[Pixel] = float4(ExpandReflection(Sum.rgb / Sum.a, Parameters.Range), Centre.a);
}

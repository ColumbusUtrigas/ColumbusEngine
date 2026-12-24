#pragma pack_matrix(row_major)

// Blends the reflections of this frame (ReflectionsCombine.hlsl) with those of the frames before, at full size.
// There may be fewer of this frame than pixels: each pixel gets its own in turn and in between goes by the four
// around it and mostly by what it had. Last frame's are looked up twice, where the surface was and where what
// it mirrors was seen, and the more alike one counts.

#include "../GPUScene.hlsli"
#include "../Common.hlsli"
#include "../BRDF.hlsli"
#include "ReflectionRays.hlsli"

[[vk::binding(0, 2)]]  Texture2D<float4> Current; // light and distance, 0 not known, -1 reflects nothing
[[vk::binding(1, 2)]]  Texture2D<float4> History; // as Output
[[vk::binding(2, 2)]]  Texture2D<float2> Velocity;
[[vk::binding(3, 2)]]  Texture2D<float>  FrontDepth;
[[vk::binding(4, 2)]]  Texture2D<float2> FrontNormal;
[[vk::binding(5, 2)]]  Texture2D<float>  FrontRoughness;
[[vk::binding(6, 2)]]  Texture2D<float>  LastDepth;
[[vk::binding(7, 2)]]  Texture2D<float2> LastNormal;
[[vk::binding(8, 2)]]  Texture2D<float>  LastRoughness;
[[vk::binding(9, 2)]]  SamplerState      LinearSampler;
[[vk::binding(10, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Output; // light, and its frames + how noisy it still is, 0 to 0.99

[[vk::push_constant]]
struct _Params
{
	uint2 Size;     // of the picture
	uint  Scale;    // pixels a texel of Current, each way
	uint  HasHistory;
	float Frames;
	float FramesMoving;
	float Clamp;    // standard deviations of the neighbourhood that history may be off by
	float ClampMoving;
	float Range;    // see CompressReflection
	float Dark;     // darker differences than this are none
	uint  Frame;
	uint  Forget;   // history that is off counts as fewer frames
	float MaxRoughness;
	float Around;   // how far the outer texels of the neighbourhood are, in texels of Current
	float Between;  // how much a frame counts that had no ray at the pixel itself. In motion as much as any: there is little to keep
} Parameters;

float3 ToYCoCg(float3 C)   { return float3(dot(C, float3(0.25, 0.5, 0.25)), 0.5 * (C.x - C.z), dot(C, float3(-0.25, 0.5, -0.25))); }
float3 FromYCoCg(float3 C) { return float3(C.x + C.y - C.z, C.x + C.z, C.x - C.y - C.z); }

float ViewDepth(GPUViewCamera Camera, float Device)
{
	const float4x4 Inverse = Camera.InverseProjectionMatrix;
	const float4   Back    = mul(Inverse, float4(0, 0, Device, 1));
	return abs(Back.z / Back.w);
}

// Catmull-Rom in 5 reads (Jimenez 2016): a bilinear one softens the picture with every frame of motion
float3 Sharp(float2 Uv, float2 Texels)
{
	const float2 At   = Uv * Texels;
	const float2 Mid  = floor(At - 0.5) + 0.5;
	const float2 F    = At - Mid;
	const float2 W0   = F * (-0.5 + F * (1 - 0.5 * F));
	const float2 W1   = 1 + F * F * (-2.5 + 1.5 * F);
	const float2 W2   = F * (0.5 + F * (2 - 1.5 * F));
	const float2 W3   = F * F * (-0.5 + 0.5 * F);
	const float2 W12  = W1 + W2;
	const float2 Uv0  = (Mid - 1) / Texels;
	const float2 Uv3  = (Mid + 2) / Texels;
	const float2 Uv12 = (Mid + W2 / W12) / Texels;
	const float4 Sum  =
		float4(History.SampleLevel(LinearSampler, float2(Uv12.x, Uv0.y),  0).rgb, 1) * (W12.x * W0.y) +
		float4(History.SampleLevel(LinearSampler, float2(Uv0.x,  Uv12.y), 0).rgb, 1) * (W0.x  * W12.y) +
		float4(History.SampleLevel(LinearSampler, Uv12,                   0).rgb, 1) * (W12.x * W12.y) +
		float4(History.SampleLevel(LinearSampler, float2(Uv3.x,  Uv12.y), 0).rgb, 1) * (W3.x  * W12.y) +
		float4(History.SampleLevel(LinearSampler, float2(Uv12.x, Uv3.y),  0).rgb, 1) * (W12.x * W3.y);
	return max(Sum.rgb / Sum.a, 0);
}

// In how many frames this surface was seen there, 0 if it wasn't
float SeenAt(float2 Uv, uint2 Texels, float Expected, float3 N, float Roughness)
{
	if (any(Uv < 0) || any(Uv >= 1))
	{
		return 0;
	}
	const uint2  Then   = (uint2)(Uv * Texels);
	const float  Frames = floor(History[Then].a);
	const float  Device = LastDepth[Then];
	const float  Depth  = ViewDepth(GPUScene::GPUSceneScene[0].CameraPrev, Device);
	const bool   Same   = !IsSkyDepth(Device) && abs(Depth - Expected) < Expected * 0.1
		&& dot(NormalDecode(LastNormal[Then]), N) > 0.8 && abs(LastRoughness[Then] - Roughness) < 0.1;
	return Same && Frames > 0 && Frames < 1000 ? Frames : 0;
}

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const uint2 Pixel = Id.xy;
	const uint2 Size  = Parameters.Size;
	if (any(Pixel >= Size))
	{
		return;
	}

	const float Depth     = FrontDepth[Pixel];
	const float Roughness = FrontRoughness[Pixel];
	if (IsSkyDepth(Depth) || Roughness > Parameters.MaxRoughness)
	{
		Output[Pixel] = 0;
		return;
	}

	const GPUViewCamera Camera = GPUScene::GPUSceneScene[0].CameraCur;
	const GPUViewCamera Before = GPUScene::GPUSceneScene[0].CameraPrev;
	const float3 P    = ReconstructWorldPositionFromDepth(Pixel, Depth, Size, Camera.InverseViewProjectionMatrix);
	const float3 N    = NormalDecode(FrontNormal[Pixel]);
	const int2   Last = (int2)((Size - 1) / Parameters.Scale);

	// This frame's
	float4 Now = 0; // light, compressed, and distance
	bool   Own = true;
	if (Parameters.Scale == 1)
	{
		Now     = Current[Pixel];
		Now.rgb = CompressReflection(Now.rgb, Parameters.Range);
	}
	else
	{
		const float OffPlane = rcp(max(GPUScene::PixelFootprint(P, (float)Size.y) * 2, 1e-5));
		const float Alike    = lerp(512, 32, saturate(Roughness * 2)); // the sharper the lobe, the more a bent normal matters
		const int2  Corner   = (int2)floor(((float2)Pixel + 0.5) / Parameters.Scale - 0.5);
		float Weights = 0;
		float Inverse = 0; // of the distance, as in ReflectionsCombine.hlsl
		Own = false;
		for (uint i = 0; i < 4; i++)
		{
			const int2   Texel = clamp(Corner + int2(i & 1, i >> 1), 0, Last);
			const float4 Light = Current[Texel];
			if (Light.a <= 0)
			{
				continue;
			}
			const uint2  From   = ReflectionPixel(Texel, Parameters.Scale, Parameters.Frame, Size);
			const float2 Off    = abs((float2)From - (float2)Pixel);
			const float2 Near   = max(Parameters.Scale - Off, 0);
			const float3 Q      = ReconstructWorldPositionFromDepth(From, FrontDepth[From], Size, Camera.InverseViewProjectionMatrix);
			const float  Weight = (Near.x * Near.y + 1e-2)
				* (exp(-abs(dot(Q - P, N)) * OffPlane) + 1e-4)
				* (pow(saturate(dot(NormalDecode(FrontNormal[From]), N)), Alike) + 1e-3);
			Now.rgb += CompressReflection(Light.rgb, Parameters.Range) * Weight;
			Inverse += Weight / Light.a;
			Weights += Weight;
			Own      = Own || all(From == Pixel);
		}
		Now = Weights > 0 ? float4(Now.rgb / Weights, Weights / Inverse) : 0;
	}

	// What is about here this frame. The outer ones too: few rays find a small bright thing like a window at night,
	// and nine without it would say that there is none
	float3 Mean = 0, Square = 0;
	float  Known = 0;
	for (int i = 0; i < 17; i++)
	{
		const int2   Way   = i < 9 ? int2(i % 3, i / 3) - 1 : int2(round(float2(cos((i - 9) * PI / 4 + 0.4), sin((i - 9) * PI / 4 + 0.4)) * Parameters.Around));
		const float4 Texel = Current[clamp((int2)(Pixel / Parameters.Scale) + Way, 0, Last)];
		if (Texel.a > 0)
		{
			const float3 C = ToYCoCg(CompressReflection(Texel.rgb, Parameters.Range));
			Mean   += C;
			Square += C * C;
			Known  += 1;
		}
	}
	Mean /= max(Known, 1);
	const float3 Spread = sqrt(max(Square / max(Known, 1) - Mean * Mean, 0));

	// What a flat mirror shows stands still behind it. The jitter of TAA stays out: with nothing moving it is the same texel
	const float2 Uv      = (Pixel + 0.5) / Size;
	const float2 Moved   = Velocity[Pixel] * 0.5;
	const float3 Forward = normalize(P - Camera.CameraPosition.xyz);
	float4 Clip = mul(Before.ViewProjectionMatrix, float4(P + Forward * max(Now.a, 0), 1));
	Clip.xy    += (Camera.Jittering - Before.Jittering) * Clip.w;

	float4 Old = 0; // and its frames
	if (Parameters.HasHistory != 0)
	{
		const float2 UvMirrored = ClipToScreenUV(Clip);
		const float2 UvSurface  = Uv - Moved;
		const float  Expected   = ViewDepth(Camera, Depth);
		const float  OnSurface  = SeenAt(UvSurface, Size, Expected, N, Roughness);
		const float  OnMirrored = Now.a > 0 && Clip.w > 0 ? SeenAt(UvMirrored, Size, Expected, N, Roughness) : 0;
		if (OnSurface > 0)
		{
			Old = float4(CompressReflection(Sharp(UvSurface, Size), Parameters.Range), OnSurface);
		}
		if (OnMirrored > 0)
		{
			const float3 Mirrored = CompressReflection(Sharp(UvMirrored, Size), Parameters.Range);
			if (Old.a == 0 || length(ToYCoCg(Mirrored) - Mean) < length(ToYCoCg(Old.rgb) - Mean))
			{
				Old = float4(Mirrored, OnMirrored);
			}
		}
		if (any(isnan(Old)) || any(isinf(Old)))
		{
			Old = 0;
		}
	}

	if (Now.a <= 0) // no ray anywhere near
	{
		Output[Pixel] = float4(ExpandReflection(Old.rgb, Parameters.Range), Old.a);
		return;
	}

	const float Moving = saturate(length(Moved * Size));
	if (Old.a > 0)
	{
		const float3 Reach = Spread * lerp(Parameters.Clamp, Parameters.ClampMoving, Moving);
		const float3 Was   = ToYCoCg(Old.rgb);
		const float3 Kept  = clamp(Was, Mean - Reach, Mean + Reach);
		if (Parameters.Forget != 0)
		{
			// The farther off, the sooner the new light takes over. Never at once: that would let the noise through
			Old.a = max(Old.a * (0.25 + 0.75 * saturate(1 - length((Was - Kept) / max(Reach, Parameters.Dark)))), 1);
		}
		Old.rgb = max(FromYCoCg(Kept), 0);
	}

	const float  Frames = min(Old.a + 1, lerp(Parameters.Frames, Parameters.FramesMoving, Moving));
	const float3 Light  = lerp(Old.rgb, Now.rgb, Old.a > 0 ? (Own ? 1 : lerp(Parameters.Between, 1, Moving)) * rcp(Frames) : 1);
	const float  Differ = Spread.x / max(Mean.x, Parameters.Dark);
	const float  Fresh  = saturate((6 - Frames) / 4) * saturate(Differ * 10); // after few frames it isn't known yet
	const float  Noise  = max(Differ * rsqrt(Frames), Fresh * 0.5);
	Output[Pixel] = float4(ExpandReflection(Light, Parameters.Range), max(round(Frames), 1) + min(Noise, 0.96));
}

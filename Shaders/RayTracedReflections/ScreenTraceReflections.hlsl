#pragma pack_matrix(row_major)

// Reflections of what is on screen: a ray per pixel, in even steps from the pixel to the edge of the screen
// against depth only, lit by one read of last frame's picture. ScreenTraceMisses.hlsl or RayTraceReflections.hlsl
// fills in the rays that find nothing, then comes the denoiser.

#include "../GPUScene.hlsli"
#include "../Common.hlsli"
#include "../BRDF.hlsli"
#include "ReflectionRays.hlsli"

[[vk::binding(0, 2)]] Texture2D<float>  FrontDepth;
[[vk::binding(1, 2)]] Texture2D<float2> FrontNormal;
[[vk::binding(2, 2)]] Texture2D<float>  FrontRoughness; // of the traced lobe, see GetReflectionLobe
[[vk::binding(3, 2)]] Texture2D<uint>   FrontWater; // see Water.cpp
[[vk::binding(4, 2)]] Texture2D<float>  Blocks; // ScreenTraceDepth.hlsl, of the scene under the water: waves are in no ray's way
[[vk::binding(5, 2)]] Texture2D<float4> LastColour; // last frame, lit, with water, without fog
[[vk::binding(6, 2)]] SamplerState      LinearSampler;
[[vk::binding(7, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Output;
[[vk::binding(8, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> ResultDirectionDistance;
[[vk::binding(9, 2)]] [[vk::image_format("r16f")]]    RWTexture2D<float>  ResultRayPdf;

[[vk::binding(10, 2)]] Texture2D<float> SceneDepth; // of each pixel, what Blocks is of

[[vk::push_constant]]
struct _Params
{
	uint2 Size;
	uint  Frame;
	uint  HasWater; // FrontWater is the frame's
	uint  HasLast;  // LastColour is there
	float MaxRoughness;
	uint  Scale;    // pixels a ray, each way
	float LobeBias; // see RayTraceReflections.hlsl
	uint  Sure;     // rays that may have hit miss: something better than captures comes after
} Parameters;

#define LAST_BLOCKS 2   // the last mip
#define STEPS       16  // of a ray across the screen, a multiple of 4
#define THICKNESS   0.1 // how thick things on screen are taken to be, a share of their distance

// Halves the way between two steps until the ray and the scene meet. They don't where it is past the edge of something
bool FindCrossing(float3 Start, float3 Step, float Begin, float End, out float3 Hit)
{
	float Off = 0;
	for (uint i = 0; i < 6; i++)
	{
		const float  Middle = (Begin + End) * 0.5;
		const float3 At     = Start + Step * Middle;
		Off = At.z - SceneDepth[(uint2)(saturate(At.xy) * (Parameters.Size - 1))];
		if (Off < 0)
		{
			End = Middle;
		}
		else
		{
			Begin = Middle;
		}
	}
	Hit = Start + Step * End;
	const float Scene = SceneDepth[(uint2)(saturate(Hit.xy) * (Parameters.Size - 1))];
	Off = abs(Hit.z - Scene);
	return Scene > DEVICE_DEPTH_SKY_EPSILON
		&& Off < max(Scene * 0.01, abs(Step.z) * (End - Begin) * 2)
		&& length((Hit.xy - Start.xy) * Parameters.Size) > 4; // nearer it is the surface itself
}

// Where the ray goes into something: on screen from 0 to 1, and device depth
bool TraceScreen(float3 Origin, float3 Direction, float ViewDepth, float Roughness, float Offset, out float3 Hit)
{
	// A straight line on screen, and in device depth along it: from the pixel to the edge of the screen or to where
	// nothing is farther
	const float4x4 ViewProjection = GPUScene::GPUSceneScene[0].CameraCur.ViewProjectionMatrix;
	const float4   Clip0  = mul(ViewProjection, float4(Origin, 1));
	const float4   ClipD  = mul(ViewProjection, float4(Direction, 0));
	const float4   Clip1  = Clip0 + ClipD * (ClipD.w < 0 ? min(ViewDepth, 0.95 * Clip0.w / -ClipD.w) : ViewDepth);
	const float3   Start  = float3(ClipToScreenUV(Clip0), Clip0.z / Clip0.w);
	const float3   Line   = float3(ClipToScreenUV(Clip1), Clip1.z / Clip1.w) - Start;
	const float3   Edges  = (select(Line >= 0, 1.0, 0.0) - Start) / select(abs(Line) < 1e-9, 1e-9, Line);
	const float3   Step   = Line * (min(Edges.x, min(Edges.y, Edges.z)) / STEPS);
	const float    Behind = max(abs(Step.z), Start.z * THICKNESS) * 2;

	const float2 Scale = Parameters.Size * 0.25; // texels of mip 0 on screen
	const float  Wider = 8.0 * Roughness / STEPS; // mips each two steps

	float Mip  = 0;
	float Last = 0;
	Hit = 0;
	for (uint i = 0; i < STEPS; i += 4)
	{
		// Four at a time: none waits for what another reads
		const float4 Times = i + Offset + float4(0, 1, 2, 3);
		const uint   MipA  = min((uint)Mip, LAST_BLOCKS);
		const uint   MipB  = min((uint)(Mip + Wider), LAST_BLOCKS);
		const float4 Scene = float4(
			Blocks.Load(int3((Start.xy + Step.xy * Times.x) * Scale / (1u << MipA), MipA)),
			Blocks.Load(int3((Start.xy + Step.xy * Times.y) * Scale / (1u << MipA), MipA)),
			Blocks.Load(int3((Start.xy + Step.xy * Times.z) * Scale / (1u << MipB), MipB)),
			Blocks.Load(int3((Start.xy + Step.xy * Times.w) * Scale / (1u << MipB), MipB)));
		Mip += Wider * 2;

		const float4 Front = Start.z + Step.z * Times - Scene; // reverse Z: in front of the scene it is positive
		const bool4  In    = and(and(Front < 0, Front > -Behind), Scene > DEVICE_DEPTH_SKY_EPSILON);
		if (Parameters.Sure != 0)
		{
			// Behind something by however much: where did it go in? Behind the edge of a thing is no hit
			const bool4 Under = and(Front < 0, Scene > DEVICE_DEPTH_SKY_EPSILON);
			if (any(Under))
			{
				const float End = Times[Under.x ? 0 : Under.y ? 1 : Under.z ? 2 : 3];
				return FindCrossing(Start, Step, max(End - 1, 0), End, Hit);
			}
		}
		else if (any(In))
		{
			const uint  Which  = In.x ? 0 : In.y ? 1 : In.z ? 2 : 3;
			const float Before = Which == 0 ? Last : Front[Which - 1];
			Hit = Start + Step * (Times[Which] - 1 + saturate(Before / (Before - Front[Which])));
			return true;
		}
		Last = Front.w;
	}
	return false;
}

[numthreads(8, 8, 1)]
void main(uint3 DispatchId : SV_DispatchThreadID)
{
	const uint2 Ray   = DispatchId.xy;
	const uint2 Pixel = ReflectionPixel(Ray, Parameters.Scale, Parameters.Frame, Parameters.Size);
	if (any(Ray * Parameters.Scale >= Parameters.Size))
	{
		return;
	}

	const float Depth     = FrontDepth[Pixel];
	const float Roughness = FrontRoughness[Pixel];
	if (IsSkyDepth(Depth) || Roughness > Parameters.MaxRoughness)
	{
		Output[Ray]                  = float4(0, 0, 0, -1);
		ResultDirectionDistance[Ray] = float4(0, 0, 0, -1);
		ResultRayPdf[Ray]            = 0;
		return;
	}

	const GPUViewCamera Camera = GPUScene::GPUSceneScene[0].CameraCur;
	const float3 P = ReconstructWorldPositionFromDepth(Pixel, Depth, Parameters.Size, Camera.InverseViewProjectionMatrix);

	BRDFData BRDF  = (BRDFData)0;
	BRDF.N         = NormalDecode(FrontNormal[Pixel]);
	BRDF.V         = normalize(Camera.CameraPosition.xyz - P);
	BRDF.Roughness = max(Roughness, 0.001);

	const BRDFSample Sample    = SampleReflection(BRDF, ReflectionSampleSequence(Ray, Parameters.Frame) * float2(1 - Parameters.LobeBias, 1));
	const float3     Direction = Parameters.HasWater != 0 && FrontWater[Pixel] != 0 ? ReflectionOffWater(Sample.Dir) : Sample.Dir;
	const float2     Noise     = frac(BlueNoise2(Ray + uint2(23, 41)) + Parameters.Frame * float2(0.61803399, 0.75487767));

	float3 Colour = 0;
	float  Length = -1;
	float3 Hit;
	if (Parameters.HasLast != 0 && TraceScreen(P, Direction, dot(P - Camera.CameraPosition.xyz, Camera.CameraForward.xyz), Roughness, 0.5 + Noise.x, Hit))
	{
		// Where last frame's camera had it. Near the edges fewer and fewer rays count: nothing pops in and out there
		const float3 At     = ReconstructWorldPositionFromDepth(Hit.xy, Hit.z, Camera.InverseViewProjectionMatrix);
		const float2 Uv     = ClipToScreenUV(mul(GPUScene::GPUSceneScene[0].CameraPrev.ViewProjectionMatrix, float4(At, 1)));
		const float2 Border = min(min(Hit.xy, 1 - Hit.xy), min(Uv, 1 - Uv));
		if (min(Border.x, Border.y) > Noise.y * 0.05)
		{
			Colour = LastColour.SampleLevel(LinearSampler, Uv, 0).rgb;
			Colour = any(isnan(Colour)) || any(isinf(Colour)) ? 0 : max(Colour, 0);
			Length = clamp(length(At - P), 1e-3, REFLECTION_SKY_DISTANCE);
		}
	}

	Output[Ray]                  = float4(Colour, Length > 0 ? Length : REFLECTION_MISSED);
	ResultDirectionDistance[Ray] = float4(Direction, Length);
	ResultRayPdf[Ray]            = max(Sample.Pdf, 1e-6);
}

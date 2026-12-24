#pragma pack_matrix(row_major)

// What the rays of ScreenTraceReflections.hlsl see that find nothing on screen: the reflection captures, or
// the sky and the ground where there are none

#include "../GPUScene.hlsli"
#include "../Common.hlsli"
#include "../SkyCommon.hlsli"
#include "../SkyLight.hlsli"
#include "../BRDF.hlsli"
#include "ReflectionRays.hlsli"

#define REFLECTION_CAPTURES_SET 3
#include "../ReflectionCaptures/ReflectionCapturesCommon.hlsli"

[[vk::binding(0, 2)]] Texture2D<float>  FrontDepth;
[[vk::binding(1, 2)]] Texture2D<float2> FrontNormal;
[[vk::binding(2, 2)]] Texture2D<float>  FrontRoughness;
[[vk::binding(3, 2)]] Texture2D<uint>   FrontWater;
[[vk::binding(4, 2)]] Texture2D<float4> Rays; // direction
[[vk::binding(5, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Output;

[[vk::push_constant]]
struct _Params
{
	uint2 Size;
	uint  HasWater; // FrontWater is the frame's
	uint  Scale;    // pixels a ray, each way
	uint  Frame;
} Parameters;

// Where nothing is known of the surroundings: the sky, and under the horizon ground that it lights
float3 OpenSurroundings(float3 P, float3 Direction, bool SunDisc)
{
	const float3 Up     = float3(0, 1, 0);
	const float  Above  = smoothstep(-0.1, 0, Direction.y);
	const float3 Ground = Above < 1 ? 0.2 * SkyLight(Up) : 0;
	const float3 Sky    = Above > 0 ? Sky::Atmosphere(P, normalize(float3(Direction.x, max(Direction.y, 0), Direction.z)), normalize(GPUScene::GPUSceneScene[0].SunDirection.xyz), GPUScene::GPUSceneScene[0].Sky, SunDisc) : 0;
	return lerp(Ground, Sky, Above);
}

[numthreads(8, 8, 1)]
void main(uint3 DispatchId : SV_DispatchThreadID)
{
	const uint2 Ray   = DispatchId.xy;
	const uint2 Pixel = ReflectionPixel(Ray, Parameters.Scale, Parameters.Frame, Parameters.Size);
	if (any(Ray * Parameters.Scale >= Parameters.Size) || Output[Ray].a != REFLECTION_MISSED)
	{
		return;
	}

	const GPUViewCamera Camera = GPUScene::GPUSceneScene[0].CameraCur;
	const float3 P = ReconstructWorldPositionFromDepth(Pixel, FrontDepth[Pixel], Parameters.Size, Camera.InverseViewProjectionMatrix);

	// The captures are filtered for the whole lobe: along its middle, that is without noise
	bool   HasCapture;
	float3 Around = EvaluateReflectionCaptureRadiance(P, NormalDecode(FrontNormal[Pixel]), normalize(Camera.CameraPosition.xyz - P), FrontRoughness[Pixel], HasCapture);
	if (!HasCapture)
	{
		// Water adds the sun's glint itself
		Around = OpenSurroundings(P, Rays[Ray].xyz, Parameters.HasWater == 0 || FrontWater[Pixel] == 0);
	}
	Output[Ray] = float4(Around, REFLECTION_SKY_DISTANCE);
}

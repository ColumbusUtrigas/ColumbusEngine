#pragma pack_matrix(row_major)

// Contact shadows of the sun: Bend Studio's screen space shadows (BendSSS.hlsli) over the depth
// buffer, into an R8 mask the shading pass multiplies the sun's shadow by. The CPU splits the
// screen into up to 8 dispatches around the light's screen position (Lib/BendSSS/bend_sss_cpu.h),
// see ContactShadows.cpp. Sky pixels early-out and are not written.

#include "../GPUScene.hlsli"
#include "../Common.hlsli"

#define WAVE_SIZE           64
#define SAMPLE_COUNT        60
#define HARD_SHADOW_SAMPLES 4
#define FADE_OUT_SAMPLES    8

[[vk::binding(0, 2)]] Texture2D<float> Depth;
[[vk::binding(1, 2)]] [[vk::image_format("r8")]] RWTexture2D<float> Output;

[[vk::push_constant]]
struct _Params
{
	float4 LightCoordinate;   // from Bend::BuildDispatchList
	int2   WaveOffset;        // per dispatch
	float  SurfaceThickness;
	float  BilinearThreshold;
	float4 LightDirection;    // xyz toward the light, w the shadow length in world units
	float  ShadowContrast;
} Params;

// The world length toward the light, in pixels along the major axis, see BEND_SAMPLE_LIMIT
float BendSampleLimit(int2 Pixel, float DeviceDepth)
{
	const float2 RenderSize = (float2)GPUScene::GPUSceneScene[0].RenderSize;
	const float4x4 ViewProjection = GPUScene::GPUSceneScene[0].CameraCur.ViewProjectionMatrix;
	const float3 WP = ReconstructWorldPositionFromDepth((uint2)Pixel, DeviceDepth, (uint2)RenderSize, GPUScene::GPUSceneScene[0].CameraCur.InverseViewProjectionMatrix);

	const float4 A = mul(ViewProjection, float4(WP, 1));
	const float4 B = mul(ViewProjection, float4(WP + Params.LightDirection.xyz * Params.LightDirection.w, 1));
	const float2 Delta = (B.xy / max(B.w, 1e-6) - A.xy / A.w) * 0.5 * RenderSize;
	return B.w > 0 ? max(abs(Delta.x), abs(Delta.y)) : SAMPLE_COUNT;
}
#define BEND_SAMPLE_LIMIT 1

#include "BendSSS.hlsli"

[numthreads(WAVE_SIZE, 1, 1)]
void main(int3 GroupID : SV_GroupID, int GroupThreadID : SV_GroupThreadID)
{
	DispatchParameters Parameters;
	Parameters.SetDefaults();

	Parameters.LightCoordinate   = Params.LightCoordinate;
	Parameters.WaveOffset        = Params.WaveOffset;
	Parameters.SurfaceThickness  = Params.SurfaceThickness;
	Parameters.BilinearThreshold = Params.BilinearThreshold;
	Parameters.ShadowContrast    = Params.ShadowContrast;

	// reverse Z, and the sky (far depth) early-outs
	Parameters.FarDepthValue  = 0.0f;
	Parameters.NearDepthValue = 1.0f;
	Parameters.UseEarlyOut    = true;
	Parameters.DepthBounds    = float2(0.0f, 1.0f);

	Parameters.DepthTexture     = Depth;
	Parameters.DepthTextureSize = GPUScene::GPUSceneScene[0].RenderSize;
	Parameters.OutputTexture    = Output;

	WriteScreenSpaceShadow(Parameters, GroupID, GroupThreadID);
}

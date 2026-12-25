// Puts the fog over the lit scene (GLOW 0), and blurs the scene behind it (GLOW 1). See Fog.hlsli
#include "../GPUScene.hlsli"
#include "Fog.hlsli"

#define SET 2

float4 Vertex(uint Id : SV_VertexID) : SV_POSITION
{
	return float4(Id == 1 ? 3 : -1, Id == 2 ? 3 : -1, 0, 1);
}

#if !GLOW
[[vk::binding(0, SET)]] Texture2D<float>  SceneDepth;
[[vk::binding(1, SET)]] Texture3D<float4> Fogged;
[[vk::binding(2, SET)]] Texture3D<float4> Air;
[[vk::binding(3, SET)]] SamplerState      Linear;

// Blended: what is there * a + rgb. What is left of it stays in the scene's alpha, for the glow
float4 Pixel(float4 Position : SV_POSITION) : SV_TARGET
{
	const GPUSceneStruct Scene = GPUScene::GPUSceneScene[0];
	const uint2  At    = uint2(Position.xy);
	const float2 UV    = Position.xy / float2(Scene.RenderSize);
	const float  Depth = SceneDepth[At];
	const bool   IsSky = IsSkyDepth(Depth);

	const float Distance = IsSky ? Scene.VolumetricFog.Range : distance(ReconstructWorldPositionFromDepth(At, Depth, Scene.RenderSize, Scene.CameraCur.InverseViewProjectionMatrix), Scene.CameraCur.CameraPosition.xyz);
	return FogOver(Fogged, Air, Linear, Scene.VolumetricFog, UV, Distance, IsSky);
}

#else
[[vk::binding(0, SET)]] Texture2D<float4> Blurred; // the refraction pyramid: the scene, and its alpha from above
[[vk::binding(1, SET)]] SamplerState      Linear;

float4 SampleBlurred(float2 UV, float Mip)
{
	uint Width, Height, Mips;
	Blurred.GetDimensions(uint(Mip), Width, Height, Mips);
	const float2 Half = 0.5 / float2(Width, Height); // without it the texels of the coarse ones show
	return 0.25 * (Blurred.SampleLevel(Linear, UV + float2(-Half.x, -Half.y), Mip) + Blurred.SampleLevel(Linear, UV + float2(Half.x, -Half.y), Mip) +
				   Blurred.SampleLevel(Linear, UV + float2(-Half.x, Half.y), Mip) + Blurred.SampleLevel(Linear, UV + float2(Half.x, Half.y), Mip));
}

// Light that fog scatters a little arrives from beside where it left: the thicker the fog in front of a pixel the
// more of it, from further away. Blended by a
float4 Pixel(float4 Position : SV_POSITION) : SV_TARGET
{
	const GPUSceneStruct Scene = GPUScene::GPUSceneScene[0];
	const uint2  At  = uint2(Position.xy);
	const float2 UV  = Position.xy / float2(Scene.RenderSize);
	const float  Fog = 1 - Blurred.Load(int3(At, 0)).a;
	if (Fog < 0.004)
	{
		discard;
	}

	uint Width, Height, Mips;
	Blurred.GetDimensions(0, Width, Height, Mips);

	const float4 Near = SampleBlurred(UV, 2);
	const float4 Wide = SampleBlurred(UV, 4);
	const float4 Far  = SampleBlurred(UV, min(5.0, Mips - 1.0));
	const float3 Glow = lerp(Near.rgb, 0.5 * (Wide.rgb + Far.rgb), Fog);

	// What is near and clear doesn't darken the fog around it
	const float Around = 1 - lerp(Near.a, 0.5 * (Wide.a + Far.a), Fog);
	return float4(Glow, saturate(Scene.VolumetricFog.GlowStrength * Fog * saturate(Around / Fog)));
}
#endif

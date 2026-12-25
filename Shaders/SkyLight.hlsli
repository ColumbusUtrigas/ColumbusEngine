#pragma once

// Needs GPUScene.hlsli included first
#include "SH.hlsli"

// The sky towards Direction as GI sees it: smooth, without single clouds. Rays that go everywhere read no texture for it
float3 SkyRadianceSmooth(float3 Direction)
{
	const GPUSceneStruct Scene = GPUScene::GPUSceneScene[0];
	return max(float3(shUnproject(Scene.SkySHR, Direction), shUnproject(Scene.SkySHG, Direction), shUnproject(Scene.SkySHB, Direction)), 0);
}

// What a surface that looks along N gets from the sky, over pi
float3 SkyLight(float3 N)
{
	const sh2 Red   = shDiffuseConvolution(GPUScene::GPUSceneScene[0].SkySHR);
	const sh2 Green = shDiffuseConvolution(GPUScene::GPUSceneScene[0].SkySHG);
	const sh2 Blue  = shDiffuseConvolution(GPUScene::GPUSceneScene[0].SkySHB);
	return max(float3(shUnproject(Red, N), shUnproject(Green, N), shUnproject(Blue, N)), 0) / PI;
}

// What a rough surface reflects of the sky, and under the horizon of ground that it lights
float3 SkyReflection(float3 N, float3 V, float Roughness)
{
	const GPUSceneStruct Scene = GPUScene::GPUSceneScene[0];
	const float3 Direction = shRoughLobeDirection(N, V, Roughness);
	const float4 Bands     = float4(1, shRoughLobeBands(Roughness).xxx);
	const float3 Sky       = shLiftOvershoot(float3(shUnproject(Scene.SkySHR * Bands, Direction), shUnproject(Scene.SkySHG * Bands, Direction), shUnproject(Scene.SkySHB * Bands, Direction)), SkyLight(Direction));
	return lerp(0.2 * SkyLight(float3(0, 1, 0)), Sky, smoothstep(-Roughness, Roughness, Direction.y));
}

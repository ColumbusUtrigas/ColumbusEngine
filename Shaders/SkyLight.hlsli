#pragma once

// Needs GPUScene.hlsli included first
#include "SH.hlsli"

// What a surface that looks along N gets from the sky, over pi
float3 SkyLight(float3 N)
{
	const sh2 Red   = shDiffuseConvolution(GPUScene::GPUSceneScene[0].SkySHR);
	const sh2 Green = shDiffuseConvolution(GPUScene::GPUSceneScene[0].SkySHG);
	const sh2 Blue  = shDiffuseConvolution(GPUScene::GPUSceneScene[0].SkySHB);
	return max(float3(shUnproject(Red, N), shUnproject(Green, N), shUnproject(Blue, N)), 0) / PI;
}

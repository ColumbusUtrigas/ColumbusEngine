#pragma pack_matrix(row_major)

// Texture streaming feedback of the visible surfaces (see GPUScene.hlsli, StreamingSystem.h), as its
// own pass so the shading pass carries none of it: a group per 32x32 pixel block shades the block's
// 8x8 tile of this frame's rotation (IsTextureFeedbackTile), rebuilds each pixel's surface from the
// visibility buffer and reports every texture SampleMaterial would sample there, with the same
// gradients.

#define MATERIAL_SAMPLE_EXPLICIT_ONLY 1
#define TEXTURE_FEEDBACK 1

#include "GPUScene.hlsli"
#include "Common.hlsli"
#include "SH.hlsli"
#include "Lightmaps/LightmapSH.hlsli" // VisibilityBuffer.hlsli's lightmap helpers need it
#include "VisibilityBuffer.hlsli"

[[vk::binding(0, 2)]] Texture2D<uint2> VisBuffer;

void ReportTexture(int TextureId, GPUScene::MaterialCoords UV)
{
	GPUScene::WriteTextureFeedback(TextureId, UV.Ddx, UV.Ddy);
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
	const uint2 RenderSize = GPUScene::GPUSceneScene[0].RenderSize;
	const uint  Rotation   = GPUScene::GPUSceneScene[0].TextureFeedbackFrame & 15u;
	const uint2 Block      = dtid.xy / TEXTURE_FEEDBACK_TILE;
	const uint2 Pixel      = Block * (4u * TEXTURE_FEEDBACK_TILE) + uint2(Rotation & 3u, Rotation >> 2) * TEXTURE_FEEDBACK_TILE + dtid.xy % TEXTURE_FEEDBACK_TILE;

	if (any(Pixel >= RenderSize))
		return;

	GPUScene::TextureFeedbackBegin(Pixel);
	if (!GPUScene::TextureFeedbackActive())
		return;

	const uint2 Ids = VisBuffer[Pixel];
	if (Ids.x == VISBUFFER_EMPTY)
		return;

	const VisBufferSurface Surface = LoadVisBufferSurface(Ids, Pixel, float2(RenderSize));
	if (Surface.MaterialId == ~0u)
		return;

	// what SampleMaterial samples, under the same conditions
	const GPUSceneMaterialCompact Material = GPUScene::GPUSceneMaterials[NonUniformResourceIndex(Surface.MaterialId)];
	ReportTexture(Material.AlbedoId,   Surface.Uv1);
	ReportTexture(Material.EmissiveId, Surface.Uv1);
	ReportTexture(Material.NormalId,   Surface.Uv1);
	ReportTexture(Material.OrmId,      Surface.Uv1);
	if (Material.CoatWeight > 0)     ReportTexture(Material.CoatNormalId,         Surface.Uv1);
	if (Material.Anisotropy > 0)     ReportTexture(Material.AnisotropyId,         Surface.Uv1);
	if (Material.Transmission > 0)   ReportTexture(Material.TransmissionColourId, Surface.Uv1);
	if (Material.ThinFilmWeight > 0) ReportTexture(Material.ThinFilmId,           Surface.Uv1);
}

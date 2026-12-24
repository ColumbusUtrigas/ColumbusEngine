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
#define DECALS_BINDING      1
#define DECAL_TILES_BINDING 2
#include "Decals.hlsli"

[[vk::binding(0, 2)]] Texture2D<uint> VisBuffer;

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

	const uint Id = VisBuffer[Pixel];
	if (Id == VISBUFFER_EMPTY)
		return;

	const VisBufferSurface Surface = LoadVisBufferSurface(Id, Pixel, float2(RenderSize));
	if (Surface.MaterialId == ~0u)
		return;

	// what SampleMaterial samples, under the same conditions
	const GPUSceneMaterialCompact Material = GPUScene::GPUSceneMaterials[NonUniformResourceIndex(Surface.MaterialId)];
	ReportTexture(Material.AlbedoId(),   Surface.Uv1);
	ReportTexture(Material.EmissiveId(), Surface.Uv1);
	ReportTexture(Material.NormalId(),   Surface.Uv1);
	ReportTexture(Material.OrmId(),      Surface.Uv1);
	const bool Layers = (Material.Flags() & GPUMATERIAL_FLAG_LAYERS) != 0;
	if (Layers && Material.CoatWeight() > 0)     ReportTexture(Material.CoatNormalId(),         Surface.Uv1);
	if (Layers && Material.Anisotropy() > 0)     ReportTexture(Material.AnisotropyId(),         Surface.Uv1);
	if ((Material.Flags() & GPUMATERIAL_FLAG_TRANSMISSION) != 0) ReportTexture(Material.TransmissionColourId(), Surface.Uv1);
	if (Layers && Material.ThinFilmWeight() > 0) ReportTexture(Material.ThinFilmId(),           Surface.Uv1);

	// the decals over the pixel, at their own projected coordinates; the layers' textures are not
	// blended by decals
	const uint DecalsCount = GPUScene::GPUSceneScene[0].DecalsCount;
	if (DecalsCount != 0 && Surface.DecalLayers != 0)
	{
		const uint Words  = GetDecalTileWordCount(DecalsCount);
		const uint Offset = GetDecalTileOffset(Pixel, Words);
		for (uint Word = 0; Word < Words; Word++)
		{
			uint Bits = WaveActiveBitOr(DecalTiles[Offset + Word]); // as in ApplyDecals
			while (Bits != 0)
			{
				const GPUSceneDecal Decal = Decals[Word * DecalTileBits + firstbitlow(Bits)];
				Bits &= Bits - 1;

				GPUScene::MaterialCoords UV;
				if (GetDecalCoords(Decal, Surface, UV))
				{
					const GPUSceneMaterialCompact DecalMaterial = GPUScene::GPUSceneMaterials[Decal.MaterialId];
					ReportTexture(DecalMaterial.AlbedoId(),   UV);
					ReportTexture(DecalMaterial.NormalId(),   UV);
					ReportTexture(DecalMaterial.OrmId(),      UV);
					ReportTexture(DecalMaterial.EmissiveId(), UV);
				}
			}
		}
	}
}

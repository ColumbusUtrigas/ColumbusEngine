#pragma once

#include "Graphics/Mesh.h"

#include <string>

namespace Columbus
{

	// Lightmap UVs (UV2) are one layout per mesh asset in [0,1]^2, shared by all its primitives,
	// so each lightmapped instance occupies one square in a lightmap atlas.

	// Skinned meshes are never lightmapped.
	bool IsMeshSkinned(const Mesh2& Mesh);

	// True when every primitive with geometry has one UV2 per vertex.
	bool MeshHasLightmapUVs(const Mesh2& Mesh);

	// Fraction of the [0,1]^2 square covered by UV2 triangles, summed over all primitives
	// (clamped to 1; authored layouts may overlap). 0 without lightmap UVs.
	float CalculateLightmapUVCoverage(const Mesh2& Mesh);

	// Below this coverage, chart padding wastes most of each instance's square: many small
	// charts need a higher LightmapUVResolution.
	constexpr float LightmapUVLowCoverage = 0.3f;

	// Charts and packs all primitives with xatlas into one square of
	// ImportSettings.LightmapUVResolution texels, with padding sized for that resolution. When
	// the charts can't keep their padding at that size, the resolution is doubled until they
	// do and the new value is stored. Vertices are split along chart seams: every per-vertex
	// stream, including morph deltas, is remapped and indices are replaced. On failure the
	// mesh is unchanged.
	bool GenerateLightmapUVs(Mesh2& Mesh, std::string* OutError = nullptr);

}

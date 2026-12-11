#pragma once

#include "GPUScene.h"
#include "Core/Reflection.h"

#include <string>
#include <vector>

namespace Columbus
{

	struct EngineWorld;
	struct AMeshInstance;

	// Level-wide lightmap settings, saved in the .clvl.
	//
	// Each lightmapped instance gets one square of the atlas. Its side is chosen so its
	// world-space surface gets TexelsPerMetre texels per metre (times the mesh and instance
	// scales), accounting for how much of the UV2 square the mesh's charts cover. It is never
	// smaller than the mesh's LightmapUVResolution, which its chart padding was built for.
	struct HLightmapSettings
	{
		float TexelsPerMetre = 8.0f;
		int   AtlasSize = 1024; // multiple of 4, at most MaxLightmapAtlasSize
		int   Padding = 2; // texels between instance squares

		// Bake quality.
		int  SamplesPerTexel = 256; // hemisphere paths per texel
		int  Bounces = 3;           // indirect bounces after the first hit
		float IndirectClamp = 0.0f; // firefly clamp: maximum luminance of light arriving at a texel by bouncing off a surface, per sample; 0: off
		bool Denoise = true;
	};

	// Lightmap atlases store 2 x 1 tiles (L1 SH band 0 and band 1), so 2 * AtlasSize must fit a texture.
	static constexpr int MaxLightmapAtlasSize = 4096;
	int ClampLightmapAtlasSize(int AtlasSize);

	struct HLightmapInstanceLayout
	{
		u64 ThingGuid = 0;
		AMeshInstance* Instance = nullptr; // valid while the world is unchanged
		HStableMeshInstanceId MeshInstance;

		int Atlas = 0;
		int X = 0, Y = 0; // texel offset of the square in its atlas
		int Size = 0;     // side of the square in texels

		float SurfaceArea = 0.0f;    // world-space square metres
		float TexelsPerMetre = 0.0f; // achieved; above the target when clamped to the minimum size

		// Atlas UV = UV2 * ScaleOffset.xy + ScaleOffset.zw
		Vector4 ScaleOffset;
	};

	struct HLightmapLayout
	{
		int AtlasSize = 0;
		std::vector<float> AtlasOccupancy; // fraction of each atlas's texels inside instance squares
		std::vector<HLightmapInstanceLayout> Instances;
		std::vector<std::string> Warnings; // lightmapped instances left out, and why

		int GetAtlasCount() const { return (int)AtlasOccupancy.size(); }
	};

	// Packs every lightmapped mesh instance in the world into square atlases.
	HLightmapLayout BuildLightmapLayout(EngineWorld& World, const HLightmapSettings& Settings);

	// Gives each laid-out instance its atlas index and UV2 scale/offset (kept by the instance
	// and reapplied when its GPU instance is recreated), and clears them from every other
	// instance.
	void ApplyLightmapLayout(EngineWorld& World, const HLightmapLayout& Layout);

}

CREFLECT_DECLARE_STRUCT(Columbus::HLightmapSettings, 1, "EE003CF2-9C5C-4BF3-AA79-364E28E63CCE");

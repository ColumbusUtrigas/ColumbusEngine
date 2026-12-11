#pragma once

#include "Core/Asset.h"
#include "Core/Blob.h"
#include "Core/SmartPointer.h"
#include "Core/ThingRef.h"
#include "Core/Types.h"
#include "Graphics/Core/Texture.h"
#include "Math/Vector3.h"
#include "Math/Vector4.h"

#include <vector>

namespace Columbus
{
	struct AIrradianceVolume;
	struct AReflectionCaptureBox;
	struct AMeshInstance;
	struct Mesh2;
	struct EngineWorld;
	struct GPUIrradianceVolume;
	struct GPUReflectionCapture;
	class DeviceVulkan;

	static constexpr int IrradianceVolumeBakeFormatVersion = 1;
	static constexpr int ReflectionCaptureBakeFormatVersion = 1;
	static constexpr int LightmapBakeFormatVersion = 2; // 2: L1 SH (1: 9 SG lobes, no longer loaded)
	static constexpr int LightmapTileCount = 2; // must match LIGHTMAP_SH_TILES

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Serialized baked lighting (.clight)
	//
	// Only data that affects the baked payload lives here. Sampling-time parameters
	// (intensity, priority, blend distance, normal bias) belong to the authoring things
	// and flow into GPUScene directly, so they never require a rebake.

	struct HIrradianceVolumeData
	{
		ThingRef<AIrradianceVolume> Owner;

		int FormatVersion = IrradianceVolumeBakeFormatVersion;
		int ProbeCountX = 0;
		int ProbeCountY = 0;
		int ProbeCountZ = 0;
		int ProbeStride = 0;
		int RaysPerProbe = 0;
		int Bounces = 0;

		// transform the probes were baked with
		Vector3 Position;
		Vector3 Extent;

		Blob Probes;
	};

	struct HReflectionCaptureData
	{
		ThingRef<AReflectionCaptureBox> Owner;

		int FormatVersion = ReflectionCaptureBakeFormatVersion;
		int Resolution = 0;
		int SamplesPerTexel = 0;
		int Bounces = 0;

		// transform the capture was baked with
		Vector3 Position;
		Vector3 Extent;

		// BC6H cube with a full mip chain
		TextureStoredPixels Radiance;
	};

	// One baked lightmap atlas: BC6H, 2 x 1 tiles of AtlasSize texels. Tile 0 is the L1 SH
	// band 0 (RGB), tile 1 the luminance band 1 direction relative to it, in world space (see
	// Shaders/Lightmaps/LightmapSH.hlsli). 2 bytes per atlas texel.
	struct HLightmapAtlasData
	{
		int AtlasSize = 0;
		TextureStoredPixels Coefficients;
	};

	// Where one mesh instance's UV2 square lives in the atlases.
	struct HLightmapInstanceData
	{
		ThingRef<AMeshInstance> Owner;
		int Atlas = -1;
		Vector4 ScaleOffset; // atlas UV = UV2 * xy + zw
		int MeshVertexCount = 0; // regenerated lightmap UVs change it, which invalidates the entry
	};

	struct HLightmapData
	{
		int FormatVersion = LightmapBakeFormatVersion;
		int SamplesPerTexel = 0;
		int Bounces = 0;

		std::vector<HLightmapAtlasData>    Atlases;
		std::vector<HLightmapInstanceData> Instances;
	};

	struct HLevelLightingData
	{
		std::vector<HIrradianceVolumeData>  IrradianceVolumes;
		std::vector<HReflectionCaptureData> ReflectionCaptures;
		HLightmapData Lightmaps;
	};

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Baked lighting operations

	namespace BakedLighting
	{
		int ClampReflectionCaptureResolution(int Resolution);

		// validates a reflection capture payload (BC6H cube, square power-of-two, full mip
		// chain, byte size); logs and returns false on failure
		bool ValidateReflectionCaptureData(const HReflectionCaptureData& Entry);

		// reads the baked probe buffer into Data.Probes; false on failure
		bool ReadbackIrradianceProbes(SPtr<DeviceVulkan> Device, const GPUIrradianceVolume& Volume, HIrradianceVolumeData& Data);

		// reads the baked HDR cubemap (all faces and mips), compresses it to BC6H and stores
		// the result into Data.Radiance; false on failure
		bool ReadbackReflectionRadiance(SPtr<DeviceVulkan> Device, const GPUReflectionCapture& Capture, HReflectionCaptureData& Data);

		// reads a lightmap atlas texture (RGBA16F, 3 x 3 tiles of AtlasSize), compresses each
		// atlas to BC6H and stores it into Data.Coefficients; false on failure
		bool ReadbackLightmapAtlas(SPtr<DeviceVulkan> Device, Texture2* Atlas, int AtlasSize, HLightmapAtlasData& Data);

		// validates a lightmap atlas payload (BC6H, 3 x AtlasSize square, byte size)
		bool ValidateLightmapAtlasData(const HLightmapAtlasData& Atlas);

		// total vertices over the primitives of a mesh asset (lightmap entry validation)
		int CountMeshVertices(const Mesh2& Mesh);

		// creates the lightmap atlas textures and places every matching mesh instance;
		// clears all lightmaps first. Invalid atlases leave their instances unlit by lightmaps.
		void ApplyLightmaps(EngineWorld& World, const HLightmapData& Lightmaps);

		// validates entries, matches them to live things by owner guid and uploads probe
		// buffers / radiance cubemaps / lightmaps into GPUScene. invalid or unmatched entries
		// are skipped.
		void Apply(EngineWorld& World, const HLevelLightingData& LightingData);
	}
}

CREFLECT_DECLARE_STRUCT(Columbus::HIrradianceVolumeData, 1, "F23A1411-5B9C-4BFC-862A-5EA440AA5B65");
CREFLECT_DECLARE_STRUCT(Columbus::HReflectionCaptureData, 1, "C1E81966-17E1-4BA6-B745-732BFDDE8F9D");
CREFLECT_DECLARE_STRUCT(Columbus::HLightmapAtlasData, 1, "9F7C5E2B-3A41-4D8E-B6C2-71E0A4D93F15");
CREFLECT_DECLARE_STRUCT(Columbus::HLightmapInstanceData, 1, "5B2E8D61-0C7F-4A93-9E14-C83F27B65A0D");
CREFLECT_DECLARE_STRUCT(Columbus::HLightmapData, 1, "D41A6C93-8E25-47B0-A3F6-2B9E5C07D184");
CREFLECT_DECLARE_STRUCT(Columbus::HLevelLightingData, 1, "37C44FA7-4362-46B6-861C-8D3E36377314");

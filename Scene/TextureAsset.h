#pragma once

#include "Graphics/Core/Texture.h"
#include "Graphics/Vulkan/DeviceVulkan.h"

namespace Columbus
{

	// Texture asset import/cook/load helpers. Runtime texture representation stays in Graphics/Core.
	// For the asset system: reads only what the GPU needs, never the source pixels, and keeps no
	// pixels on the CPU. With bStream a streamable texture (2D with mips, MinResidentSize > 0) gets
	// only its tail mips: then Desc.Mips < Cooked.Mips and Cooked.Pixels notes where all the pixels
	// are in the file (see StreamingSystem).
	Texture2* LoadTextureAssetForRuntime(SPtr<DeviceVulkan> Device, const char* Path, bool bStream = false);
	// For the texture editor: everything, the source pixels too, so it can recook and save.
	Texture2* LoadTextureAssetForEditing(SPtr<DeviceVulkan> Device, const char* Path);
	// The first mip of a texture's always-resident tail: the largest mip no bigger than
	// MinResidentSize on its larger side. 0 when every mip stays resident (not streamable).
	u32 GetTextureTailFirstMip(const TextureStoredPixels& Cooked, int MinResidentSize);
	Texture2* ImportTextureAssetFromImage(const Image& SourceImage, const char* SourcePath);
	Texture2* ImportTextureAssetFromSource(SPtr<DeviceVulkan> Device, const char* SourcePath);
	Texture2* RebuildTextureAssetForEditor(SPtr<DeviceVulkan> Device, const Texture2& SourceAsset);
	bool RecookTextureAsset(Texture2& Texture);
	bool SaveTextureAssetToFile(const Texture2& Texture, const char* Path);

}

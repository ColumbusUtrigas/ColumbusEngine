#pragma once

#include "Graphics/Core/Texture.h"
#include "Graphics/Vulkan/DeviceVulkan.h"
#include "System/File.h"

namespace Columbus
{

	// Texture asset import/cook/load helpers. Runtime texture representation stays in Graphics/Core.
	// For the asset system: reads only what the GPU needs, never the source pixels, and keeps no
	// pixels on the CPU. All mips.
	Texture2* LoadTextureAssetForRuntime(SPtr<DeviceVulkan> Device, const char* Path);

	// A texture asset read from its file but not on the GPU yet: its fields, and the pixels from
	// FirstMip on. A streamable texture (2D with mips, MinResidentSize > 0) has only its tail mips
	// there: made from that, Desc.Mips < Cooked.Mips, and Cooked.Pixels notes where all the pixels
	// are in the file (see StreamingSystem).
	struct HTextureTail : Texture2
	{
		u32             FirstMip = 0;
		std::vector<u8> Bytes;
	};
	HTextureTail* ReadTextureTail(const char* Path, DataStream& File); // on any thread; null, logged, when it can't
	Texture2*     CreateTextureFromTail(SPtr<DeviceVulkan> Device, const char* Path, const HTextureTail& Tail);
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

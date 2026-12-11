#include "BakedLighting.h"

#include "Common/Image/Image.h"
#include "Graphics/GPUScene.h"
#include "Graphics/Mesh.h"
#include "Graphics/World.h"
#include "Graphics/Vulkan/CommandBufferVulkan.h"
#include "Graphics/Vulkan/DeviceVulkan.h"
#include "System/Log.h"

#include <cstring>
#include <cmath>

namespace Columbus::BakedLighting
{
	template <typename T>
	static T* FindThingByGuid(EngineWorld& World, u64 Guid)
	{
		auto It = World.ThingGuidToId.find(Guid);
		if (It == World.ThingGuidToId.end())
			return nullptr;

		AThing** ThingPtr = World.AllThings.Get(It->second);
		if (ThingPtr == nullptr)
			return nullptr;

		return Reflection::Cast<T>(*ThingPtr);
	}

	static bool IsPowerOfTwo(int Value)
	{
		return Value > 0 && (Value & (Value - 1)) == 0;
	}

	int ClampReflectionCaptureResolution(int Resolution)
	{
		Resolution = Math::Clamp(Resolution, 32, 512);

		int Lower = 32;
		while (Lower * 2 <= Resolution)
		{
			Lower *= 2;
		}

		const int Upper = Math::Min(Lower * 2, 512);
		return (Resolution - Lower) <= (Upper - Resolution) ? Lower : Upper;
	}

	bool ValidateReflectionCaptureData(const HReflectionCaptureData& Entry)
	{
		const TextureStoredPixels& Stored = Entry.Radiance;
		const TextureFormat Format = TextureFormatFromFriendlyName(Stored.Format);
		const ImageType Type = ImageTypeFromString(Stored.Type);
		const u64 OwnerGuid = (u64)Entry.Owner.Guid;

		if (Entry.FormatVersion != ReflectionCaptureBakeFormatVersion)
		{
			Log::Warning("Skipping reflection capture bake %llu: unsupported format version %i", OwnerGuid, Entry.FormatVersion);
			return false;
		}

		if (Type != ImageType::ImageCube)
		{
			Log::Warning("Skipping reflection capture bake %llu: expected ImageCube, got %s", OwnerGuid, Stored.Type.c_str());
			return false;
		}

		if (Format != TextureFormat::BC6H)
		{
			Log::Warning("Skipping reflection capture bake %llu: expected BC6H, got %s", OwnerGuid, Stored.Format.c_str());
			return false;
		}

		if (Stored.Width <= 0 || Stored.Height <= 0 || Stored.Width != Stored.Height || !IsPowerOfTwo(Stored.Width))
		{
			Log::Warning("Skipping reflection capture bake %llu: invalid cube dimensions %ix%i", OwnerGuid, Stored.Width, Stored.Height);
			return false;
		}

		if (Stored.Depth != 1)
		{
			Log::Warning("Skipping reflection capture bake %llu: invalid cube depth %i", OwnerGuid, Stored.Depth);
			return false;
		}

		const int ExpectedMips = (int)ImageUtils::ImageFullMipCount((u32)Stored.Width, (u32)Stored.Height, (u32)Stored.Depth);
		if (Stored.Mips != ExpectedMips)
		{
			Log::Warning("Skipping reflection capture bake %llu: invalid mip count %i, expected %i", OwnerGuid, Stored.Mips, ExpectedMips);
			return false;
		}

		if (Entry.Resolution != Stored.Width || Entry.SamplesPerTexel <= 0 || Entry.Bounces <= 0)
		{
			Log::Warning("Skipping reflection capture bake %llu: invalid bake metadata", OwnerGuid);
			return false;
		}

		u64 ExpectedBytes = 0;
		if (!TextureUtils::ValidateStoredPixelByteSize(Stored, &ExpectedBytes))
		{
			Log::Warning("Skipping reflection capture bake %llu: byte size mismatch, expected %llu got %llu",
				OwnerGuid, ExpectedBytes, Stored.Pixels.Size());
			return false;
		}

		return true;
	}

	bool ReadbackIrradianceProbes(SPtr<DeviceVulkan> Device, const GPUIrradianceVolume& Volume, HIrradianceVolumeData& Data)
	{
		if (Volume.Probes == nullptr)
			return false;

		const u64 ProbeBytes = (u64)Volume.GetTotalProbes() * sizeof(GPUIrradianceProbe);
		if (ProbeBytes == 0 || Volume.Probes->GetSize() < ProbeBytes)
			return false;

		Data.Probes.Bytes.resize((size_t)ProbeBytes);
		return Device->ReadBuffer(Volume.Probes, Data.Probes.Data(), ProbeBytes);
	}

	bool ReadbackReflectionRadiance(SPtr<DeviceVulkan> Device, const GPUReflectionCapture& Capture, HReflectionCaptureData& Data)
	{
		if (Capture.Radiance == nullptr)
			return false;

		const TextureDesc2& Desc = Capture.Radiance->GetDesc();
		if (Desc.Type != TextureType::TextureCube || Desc.Format != TextureFormat::RGBA32F)
		{
			Log::Error("Reflection capture readback failed: unexpected bake texture layout");
			return false;
		}

		Image HDR;
		HDR.AllocImage(Desc.Width, Desc.Height, 1, Desc.Mips, TextureFormat::RGBA32F, ImageType::ImageCube);
		if (HDR.Data == nullptr)
		{
			Log::Error("Reflection capture readback failed: could not allocate %ux%u cube image", Desc.Width, Desc.Height);
			return false;
		}

		const u64 ExpectedBytes = HDR.GetFullSize();

		BufferDesc ReadbackDesc;
		ReadbackDesc.HostVisible = true;
		ReadbackDesc.Size = ExpectedBytes;
		Buffer* ReadbackBuffer = Device->CreateBuffer(ReadbackDesc, nullptr);
		if (ReadbackBuffer == nullptr)
		{
			Log::Error("Reflection capture readback failed: could not allocate readback buffer (%llu bytes)", ExpectedBytes);
			return false;
		}

		SPtr<CommandBufferVulkan> CommandBuffer = Device->CreateCommandBufferShared();
		SPtr<FenceVulkan> Fence = Device->CreateFence(false);

		CommandBuffer->Begin();
		CommandBuffer->TransitionImageLayout(Capture.Radiance, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		CommandBuffer->CopyImageToBufferAllSubresources(Capture.Radiance, ReadbackBuffer);
		CommandBuffer->TransitionImageLayout(Capture.Radiance, VK_IMAGE_LAYOUT_GENERAL);
		CommandBuffer->End();

		Device->Submit(CommandBuffer.get(), Fence, 0, nullptr, 0, nullptr);
		Device->WaitForFence(Fence, UINT64_MAX);

		void* SourceData = Device->MapBuffer(ReadbackBuffer);
		memcpy(HDR.Data, SourceData, (size_t)ExpectedBytes);
		Device->UnmapBuffer(ReadbackBuffer);
		Device->DestroyBuffer(ReadbackBuffer);

		Image Compressed;
		ImageCompression::CompressionParams CompressionParams;
		CompressionParams.Format = TextureFormat::BC6H;
		if (!ImageCompression::CompressImage(HDR, Compressed, CompressionParams))
		{
			Log::Error("Reflection capture readback failed: BC6H compression failed");
			return false;
		}

		TextureUtils::StoreImagePixels(Data.Radiance, Compressed);

		u64 StoredExpectedBytes = 0;
		if (!TextureUtils::ValidateStoredPixelByteSize(Data.Radiance, &StoredExpectedBytes))
		{
			Log::Error("Reflection capture readback failed: stored byte size mismatch, expected %llu got %llu",
				StoredExpectedBytes, Data.Radiance.Pixels.Size());
			Data.Radiance = {};
			return false;
		}

		return true;
	}

	static float HalfToFloat(u16 Half)
	{
		const u32 Sign     = (Half >> 15) & 1;
		const u32 Exponent = (Half >> 10) & 0x1f;
		const u32 Mantissa = Half & 0x3ff;

		float Value;
		if (Exponent == 0)
			Value = std::ldexp((float)Mantissa, -24);
		else if (Exponent == 31)
			Value = Mantissa == 0 ? INFINITY : NAN;
		else
			Value = std::ldexp((float)(Mantissa | 0x400), (int)Exponent - 25);

		return Sign ? -Value : Value;
	}

	int CountMeshVertices(const Mesh2& Mesh)
	{
		size_t Count = 0;
		for (const MeshPrimitive& Primitive : Mesh.Primitives)
			Count += Primitive.CPU.Vertices.size();
		return (int)Count;
	}

	bool ValidateLightmapAtlasData(const HLightmapAtlasData& Atlas)
	{
		const TextureStoredPixels& Stored = Atlas.Coefficients;
		const int ExpectedWidth = Atlas.AtlasSize * LightmapTileCount;
		const int ExpectedHeight = Atlas.AtlasSize;

		if (Atlas.AtlasSize <= 0 || (Atlas.AtlasSize % 4) != 0 || Atlas.AtlasSize > MaxLightmapAtlasSize)
		{
			Log::Warning("Skipping lightmap atlas: invalid atlas size %i", Atlas.AtlasSize);
			return false;
		}

		if (TextureFormatFromFriendlyName(Stored.Format) != TextureFormat::BC6H || ImageTypeFromString(Stored.Type) != ImageType::Image2D)
		{
			Log::Warning("Skipping lightmap atlas: expected a BC6H 2D image, got %s %s", Stored.Format.c_str(), Stored.Type.c_str());
			return false;
		}

		if (Stored.Width != ExpectedWidth || Stored.Height != ExpectedHeight || Stored.Depth != 1 || Stored.Mips != 1)
		{
			Log::Warning("Skipping lightmap atlas: expected %ix%i with one mip, got %ix%i, %i mips", ExpectedWidth, ExpectedHeight, Stored.Width, Stored.Height, Stored.Mips);
			return false;
		}

		u64 ExpectedBytes = 0;
		if (!TextureUtils::ValidateStoredPixelByteSize(Stored, &ExpectedBytes))
		{
			Log::Warning("Skipping lightmap atlas: byte size mismatch, expected %llu got %llu", ExpectedBytes, Stored.Pixels.Size());
			return false;
		}

		return true;
	}

	bool ReadbackLightmapAtlas(SPtr<DeviceVulkan> Device, Texture2* Atlas, int AtlasSize, HLightmapAtlasData& Data)
	{
		if (Atlas == nullptr)
			return false;

		const TextureDesc2& Desc = Atlas->GetDesc();
		const u32 Width = (u32)AtlasSize * LightmapTileCount;
		const u32 Height = (u32)AtlasSize;
		if (Desc.Format != TextureFormat::RGBA16F || Desc.Width != Width || Desc.Height != Height || (AtlasSize % 4) != 0)
		{
			Log::Error("Lightmap readback failed: unexpected atlas texture layout");
			return false;
		}

		const u64 Bytes = (u64)Width * Height * 8;

		BufferDesc ReadbackDesc;
		ReadbackDesc.HostVisible = true;
		ReadbackDesc.Size = Bytes;
		Buffer* ReadbackBuffer = Device->CreateBuffer(ReadbackDesc, nullptr);
		if (ReadbackBuffer == nullptr)
		{
			Log::Error("Lightmap readback failed: could not allocate readback buffer (%llu bytes)", Bytes);
			return false;
		}

		SPtr<CommandBufferVulkan> CommandBuffer = Device->CreateCommandBufferShared();
		SPtr<FenceVulkan> Fence = Device->CreateFence(false);

		CommandBuffer->Begin();
		CommandBuffer->TransitionImageLayout(Atlas, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		CommandBuffer->CopyImageToBufferAllSubresources(Atlas, ReadbackBuffer);
		CommandBuffer->TransitionImageLayout(Atlas, VK_IMAGE_LAYOUT_GENERAL);
		CommandBuffer->End();

		Device->Submit(CommandBuffer.get(), Fence, 0, nullptr, 0, nullptr);
		Device->WaitForFence(Fence, UINT64_MAX);

		std::vector<u16> Pixels((size_t)Width * Height * 4);
		void* SourceData = Device->MapBuffer(ReadbackBuffer);
		memcpy(Pixels.data(), SourceData, (size_t)Bytes);
		Device->UnmapBuffer(ReadbackBuffer);
		Device->DestroyBuffer(ReadbackBuffer);

		// Both tiles are non-negative: band 0 is clamped, band 1 is stored remapped to [0, 1].
		Image Source;
		Source.AllocImage(Width, Height, 1, 1, TextureFormat::RGBA32F, ImageType::Image2D);
		float* SourcePixels = (float*)Source.Data;
		for (size_t Texel = 0; Texel < (size_t)Width * Height; Texel++)
		{
			for (int Channel = 0; Channel < 3; Channel++)
			{
				const float Value = HalfToFloat(Pixels[Texel * 4 + Channel]);
				SourcePixels[Texel * 4 + Channel] = std::isfinite(Value) ? std::max(Value, 0.0f) : 0.0f;
			}
			SourcePixels[Texel * 4 + 3] = 1.0f;
		}

		Image Final;
		ImageCompression::CompressionParams CompressionParams;
		CompressionParams.Format = TextureFormat::BC6H;
		if (!ImageCompression::CompressImage(Source, Final, CompressionParams))
		{
			Log::Error("Lightmap readback failed: BC6H compression failed");
			return false;
		}

		Data.AtlasSize = AtlasSize;
		TextureUtils::StoreImagePixels(Data.Coefficients, Final);
		return ValidateLightmapAtlasData(Data);
	}

	void ApplyLightmaps(EngineWorld& World, const HLightmapData& Lightmaps)
	{
		if (World.SceneGPU == nullptr)
			return;

		World.SceneGPU->ClearLightmapAtlases();
		for (AThing* Thing : World.AllThings)
		{
			if (AMeshInstance* Instance = Reflection::Cast<AMeshInstance>(Thing))
				Instance->SetLightmapPlacement(-1, 0, Vector4(0.0f));
		}

		if (Lightmaps.Atlases.empty())
			return;

		if (Lightmaps.FormatVersion != LightmapBakeFormatVersion)
		{
			Log::Warning("Skipping lightmaps: format version %i, this build reads version %i; rebake the level's lightmaps", Lightmaps.FormatVersion, LightmapBakeFormatVersion);
			return;
		}

		std::vector<int> AtlasSizes(Lightmaps.Atlases.size(), 0);
		for (size_t Index = 0; Index < Lightmaps.Atlases.size(); Index++)
		{
			const HLightmapAtlasData& Atlas = Lightmaps.Atlases[Index];
			if (!ValidateLightmapAtlasData(Atlas))
				continue;

			Image View;
			TextureUtils::SetBorrowedImageViewFromStoredPixels(View, Atlas.Coefficients);
			TextureDesc2 Desc;
			Desc.Usage = TextureUsage::Sampled;
			TextureUtils::SetTextureDescImageFields(Desc, View);
			Texture2* Texture = World.Device->CreateTexture(View, Desc);
			View.Data = nullptr;

			if (Texture == nullptr)
			{
				Log::Warning("Skipping lightmap atlas %i: failed to create texture", (int)Index);
				continue;
			}

			World.SceneGPU->SetLightmapAtlasTexture((int)Index, Texture, Atlas.AtlasSize);
			AtlasSizes[Index] = Atlas.AtlasSize;
		}

		int Placed = 0, Skipped = 0;
		for (const HLightmapInstanceData& Entry : Lightmaps.Instances)
		{
			AMeshInstance* Instance = FindThingByGuid<AMeshInstance>(World, (u64)Entry.Owner.Guid);
			if (Instance == nullptr || Entry.Atlas < 0 || Entry.Atlas >= (int)AtlasSizes.size() || AtlasSizes[Entry.Atlas] == 0)
			{
				Skipped++;
				continue;
			}

			const Mesh2* Mesh = Instance->Mesh.Get();
			if (Mesh == nullptr || CountMeshVertices(*Mesh) != Entry.MeshVertexCount)
			{
				Log::Warning("Skipping lightmap of '%s': its mesh changed since the bake", Instance->Name.c_str());
				Skipped++;
				continue;
			}

			Instance->SetLightmapPlacement(Entry.Atlas, AtlasSizes[Entry.Atlas], Entry.ScaleOffset);
			Placed++;
		}

		Log::Message("Applied lightmaps: %i atlas(es), %i instance(s), %i skipped", (int)Lightmaps.Atlases.size(), Placed, Skipped);
	}

	void Apply(EngineWorld& World, const HLevelLightingData& LightingData)
	{
		if (World.SceneGPU == nullptr)
			return;

		ApplyLightmaps(World, LightingData.Lightmaps);

		for (const HIrradianceVolumeData& Entry : LightingData.IrradianceVolumes)
		{
			const u64 OwnerGuid = (u64)Entry.Owner.Guid;

			if (Entry.FormatVersion != IrradianceVolumeBakeFormatVersion || Entry.ProbeStride != sizeof(GPUIrradianceProbe))
			{
				Log::Warning("Skipping irradiance volume bake %llu: unsupported format/stride", OwnerGuid);
				continue;
			}

			AIrradianceVolume* Thing = FindThingByGuid<AIrradianceVolume>(World, OwnerGuid);
			if (Thing == nullptr)
				continue;

			GPUIrradianceVolume* Volume = World.SceneGPU->IrradianceVolumes.Get(Thing->IrradianceVolumeHandle);
			if (Volume == nullptr)
				continue;

			// the probe buffer layout must match the current authoring grid, otherwise the bake is stale
			if (Entry.ProbeCountX != Volume->ProbeCountX ||
			    Entry.ProbeCountY != Volume->ProbeCountY ||
			    Entry.ProbeCountZ != Volume->ProbeCountZ)
			{
				Log::Warning("Skipping irradiance volume bake %llu: probe grid mismatch", OwnerGuid);
				continue;
			}

			const u64 ExpectedSize = (u64)Volume->GetTotalProbes() * sizeof(GPUIrradianceProbe);
			if (ExpectedSize == 0 || Entry.Probes.Size() != ExpectedSize)
			{
				Log::Warning("Skipping irradiance volume bake %llu: probe data size mismatch, expected %llu got %llu",
					OwnerGuid, ExpectedSize, Entry.Probes.Size());
				continue;
			}

			World.SceneGPU->SetIrradianceProbes(*Volume, Entry.Probes.Data(), ExpectedSize);
		}

		for (const HReflectionCaptureData& Entry : LightingData.ReflectionCaptures)
		{
			const u64 OwnerGuid = (u64)Entry.Owner.Guid;

			if (!ValidateReflectionCaptureData(Entry))
				continue;

			AReflectionCaptureBox* Thing = FindThingByGuid<AReflectionCaptureBox>(World, OwnerGuid);
			if (Thing == nullptr)
				continue;

			GPUReflectionCapture* Capture = World.SceneGPU->ReflectionCaptures.Get(Thing->ReflectionCaptureHandle);
			if (Capture == nullptr)
				continue;

			Image CubeView;
			TextureUtils::SetBorrowedImageViewFromStoredPixels(CubeView, Entry.Radiance);
			const bool bApplied = World.SceneGPU->SetReflectionRadiance(*Capture, CubeView);
			CubeView.Data = nullptr;

			if (!bApplied)
			{
				Log::Warning("Skipping reflection capture bake %llu: failed to create runtime texture", OwnerGuid);
			}
		}
	}
}

using namespace Columbus;

CREFLECT_STRUCT_BEGIN(HIrradianceVolumeData, "")
	CREFLECT_STRUCT_FIELD_THINGREF(AIrradianceVolume, Owner, "")
	CREFLECT_STRUCT_FIELD(int, FormatVersion, "")
	CREFLECT_STRUCT_FIELD(int, ProbeCountX, "")
	CREFLECT_STRUCT_FIELD(int, ProbeCountY, "")
	CREFLECT_STRUCT_FIELD(int, ProbeCountZ, "")
	CREFLECT_STRUCT_FIELD(int, ProbeStride, "")
	CREFLECT_STRUCT_FIELD(int, RaysPerProbe, "")
	CREFLECT_STRUCT_FIELD(int, Bounces, "")
	CREFLECT_STRUCT_FIELD(Vector3, Position, "Noedit")
	CREFLECT_STRUCT_FIELD(Vector3, Extent, "Noedit")
	CREFLECT_STRUCT_FIELD(Blob, Probes, "Noedit")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HReflectionCaptureData, "")
	CREFLECT_STRUCT_FIELD_THINGREF(AReflectionCaptureBox, Owner, "")
	CREFLECT_STRUCT_FIELD(int, FormatVersion, "")
	CREFLECT_STRUCT_FIELD(int, Resolution, "")
	CREFLECT_STRUCT_FIELD(int, SamplesPerTexel, "")
	CREFLECT_STRUCT_FIELD(int, Bounces, "")
	CREFLECT_STRUCT_FIELD(Vector3, Position, "Noedit")
	CREFLECT_STRUCT_FIELD(Vector3, Extent, "Noedit")
	CREFLECT_STRUCT_FIELD(TextureStoredPixels, Radiance, "Noedit")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HLightmapAtlasData, "")
	CREFLECT_STRUCT_FIELD(int, AtlasSize, "")
	CREFLECT_STRUCT_FIELD(TextureStoredPixels, Coefficients, "Noedit")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HLightmapInstanceData, "")
	CREFLECT_STRUCT_FIELD_THINGREF(AMeshInstance, Owner, "")
	CREFLECT_STRUCT_FIELD(int, Atlas, "")
	CREFLECT_STRUCT_FIELD(Vector4, ScaleOffset, "")
	CREFLECT_STRUCT_FIELD(int, MeshVertexCount, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HLightmapData, "")
	CREFLECT_STRUCT_FIELD(int, FormatVersion, "")
	CREFLECT_STRUCT_FIELD(int, SamplesPerTexel, "")
	CREFLECT_STRUCT_FIELD(int, Bounces, "")
	CREFLECT_STRUCT_FIELD_ARRAY(HLightmapAtlasData, Atlases, "")
	CREFLECT_STRUCT_FIELD_ARRAY(HLightmapInstanceData, Instances, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HLevelLightingData, "")
	CREFLECT_STRUCT_FIELD_ARRAY(HIrradianceVolumeData, IrradianceVolumes, "")
	CREFLECT_STRUCT_FIELD_ARRAY(HReflectionCaptureData, ReflectionCaptures, "")
	CREFLECT_STRUCT_FIELD(HLightmapData, Lightmaps, "")
CREFLECT_STRUCT_END()

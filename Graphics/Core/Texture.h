#pragma once

#include <Common/Image/Image.h>
#include <cstddef>
#include <string>

#include <Core/Blob.h>
#include <Graphics/Core/Types.h>
#include <Core/Reflection.h>
#include <Core/StableSparseArray.h>

namespace Columbus
{

	enum class TextureFilter2
	{
		Nearest,
		Linear,
	};

	enum class TextureAddressMode
	{
		Repeat,
		MirroredRepeat,
		ClampToEdge,
		// ClampToBorder,
	};

	struct SamplerDesc
	{
		u32 Anisotropy = 1;
		float MinLOD = 0.0f, MaxLOD = 1000.0f;
		float LodBias = 0.0f;

		bool           CompareEnable = false;
		ComparisonFunc CompareOp     = ComparisonFunc::GEqual;

		TextureAddressMode AddressU = TextureAddressMode::Repeat;
		TextureAddressMode AddressV = TextureAddressMode::Repeat;
		TextureAddressMode AddressW = TextureAddressMode::Repeat;
		TextureFilter2 MinFilter = TextureFilter2::Linear;
		TextureFilter2 MagFilter = TextureFilter2::Linear;
		TextureFilter2 MipFilter = TextureFilter2::Linear;

		static SamplerDesc Create(TextureFilter2 Filter = TextureFilter2::Linear, TextureAddressMode Address = TextureAddressMode::ClampToEdge);

		template <TextureFilter2 Filter = TextureFilter2::Linear, TextureAddressMode Address = TextureAddressMode::ClampToEdge>
		static SamplerDesc Create()
		{
			return Create(Filter, Address);
		}

		bool operator==(const SamplerDesc&) const = default;
	};

	inline SamplerDesc SamplerDesc::Create(TextureFilter2 Filter, TextureAddressMode Address)
	{
		SamplerDesc Desc;
		Desc.AddressU = Address;
		Desc.AddressV = Address;
		Desc.AddressW = Address;
		Desc.MagFilter = Filter;
		Desc.MinFilter = Filter;
		Desc.MipFilter = Filter;
		return Desc;
	}

	struct HashSamplerDesc
	{
		size_t operator()(const SamplerDesc&) const;
	};

	enum class ColourSpaceMode
	{
		Linear,
		SRGB,
	};

	enum class CompressionMode
	{
		None,
		BC1,
		BC3,
		BC5,
		BC6H,
		BC7,
	};

	enum class MipGenMode
	{
		None,
		Default,
		NormalMap,
	};

	enum class TextureType
	{
		Texture1D,
		Texture2D,
		Texture3D,
		TextureCube,
		Texture1DArray,
		Texture2DArray,
		TextureCubeArray,
	};

	enum class TextureUsage
	{
		Sampled = 1,
		Storage = 2,
		RenderTargetColor = 4,
		RenderTargetDepth = 8,

		StorageSampled = Sampled | Storage,
	};
	IMPLEMENT_ENUM_CLASS_BITOPS(TextureUsage);

	static const char* TextureTypeToString(TextureType Type)
	{
		switch (Type)
		{
		case TextureType::Texture1D:        return "Texture1D";
		case TextureType::Texture2D:        return "Texture2D";
		case TextureType::Texture3D:        return "Texture3D";
		case TextureType::TextureCube:      return "TextureCube";
		case TextureType::Texture1DArray:   return "Texture1DArray";
		case TextureType::Texture2DArray:   return "Texture2DArray";
		case TextureType::TextureCubeArray: return "TextureCubeArray";
		default:                            return "Undefined";
		}
	}

	static const char* TextureUsageToString(TextureUsage Usage)
	{
		switch (Usage)
		{
		case TextureUsage::Sampled:           return "Sampled";
		case TextureUsage::Storage:           return "Storage";
		case TextureUsage::StorageSampled:    return "StorageSampled";
		case TextureUsage::RenderTargetColor: return "RenderTargetColor";
		case TextureUsage::RenderTargetDepth: return "RenderTargetDepth";
		default:                              return "Undefined";
		}
	}

	struct TextureDesc2
	{
		// Image description
		TextureType Type = TextureType::Texture2D;
		TextureUsage Usage = TextureUsage::Sampled;
		uint32 Width = 1, Height = 1, Depth = 1;
		uint32 Mips = 1, ArrayLayers = 1;
		uint32 Samples = 1; // MSAA samples count
		TextureFormat Format {};

		bool operator==(const TextureDesc2&) const = default;
	};

	struct HashTextureDesc2
	{
		size_t operator()(const TextureDesc2&) const;
	};

	struct TextureImportSettings
	{
		ColourSpaceMode ColourSpace = ColourSpaceMode::SRGB;
		CompressionMode Compression = CompressionMode::None;
		MipGenMode MipGen = MipGenMode::Default;
		TextureAddressMode AddressMode = TextureAddressMode::Repeat;
		int MaxSize = 0;
		// Streaming (no recook): mips no larger than this, in texels on the larger side, are always
		// resident; finer ones stream in when wanted. 0 keeps every mip resident (UI, always sharp).
		int MinResidentSize = 64;
	};

	struct TextureStoredPixels
	{
		int Width = 0;
		int Height = 0;
		int Depth = 1;
		int Mips = 1;
		std::string Format;
		std::string Type;
		Blob Pixels;
	};

	class Texture2;

	// Slot of a texture in the shared bindless table, see GPUResources.
	using HGPUTexture = TStableSparseArray<Texture2*>::Handle;

	// A texture's entry in the streaming system, see StreamingSystem.
	struct HStreamedTextureState;
	using HStreamedTexture = TStableSparseArray<HStreamedTextureState*>::Handle;

	class Texture2
	{
	private:
		TextureDesc2 _Desc{};
	protected:
		Texture2(const TextureDesc2& Desc) : _Desc(Desc) {}

		u64 Size = 0;
	public:
		Texture2() = default;

		std::string SourcePath;
		TextureImportSettings ImportSettings;
		TextureStoredPixels Source;
		TextureStoredPixels Cooked;
		// Bindless slot, set by whoever added the texture to GPUResources (the asset loader for assets).
		HGPUTexture GPU;
		// Streaming entry, set by the asset loader when the texture streams.
		HStreamedTexture Streaming;

		const TextureDesc2& GetDesc() const { return _Desc; }
		u64 GetSize() const { return Size; }
		void SetDesc(const TextureDesc2& Desc) { _Desc = Desc; }

		void CopyAssetFieldsFrom(const Texture2& Other)
		{
			SourcePath = Other.SourcePath;
			ImportSettings = Other.ImportSettings;
			Source = Other.Source;
			Cooked = Other.Cooked;
		}

		virtual ~Texture2() = default;
	};

	class Sampler
	{
	private:
		SamplerDesc _Desc;
	protected:
		Sampler(const SamplerDesc& Desc) : _Desc(Desc) {}
	public:
		const SamplerDesc& GetDesc() const { return _Desc; }
	};

	// Describes a view of an existing image; no image memory is allocated.
	struct TextureViewDesc
	{
		TextureType ViewType = TextureType::Texture2D;
		u32 BaseMip = 0;
		u32 MipCount = 0; // 0 = all remaining mips
		u32 BaseLayer = 0;
		u32 LayerCount = 0; // 0 = all remaining layers
		TextureBindingFlags Aspect = TextureBindingFlags::AspectColour; // Default selects the format's aspects.

		bool operator==(const TextureViewDesc&) const = default;
	};

	// Borrowed from the source texture's view cache. The texture must outlive its views.
	class TextureView
	{
	private:
		Texture2*       Texture;
		TextureViewDesc Desc;

	protected:
		TextureView(Texture2* Texture, const TextureViewDesc& Desc) : Texture(Texture), Desc(Desc) {}
		friend class DeviceVulkan; // SwapTextureImages moves views between textures

	public:
		Texture2* GetTexture() const { return Texture; }
		const TextureViewDesc& GetDesc() const { return Desc; }
		TextureDesc2 GetTextureDesc() const;

		virtual ~TextureView() = default;
	};

	namespace TextureUtils
	{
		TextureType TextureTypeFromImageType(ImageType Type);
		ImageType ImageTypeFromTextureType(TextureType Type);

		u32 TextureLayerCount(TextureType Type, u32 ArrayLayers);
		u32 TextureLayerCount(const TextureDesc2& Desc);
		TextureDesc2 NormalizeTextureDesc(TextureDesc2 Desc);

		u32 TextureArrayLayersForImage(const Image& ImageData, u32 FallbackArrayLayers = 1);
		void SetTextureDescImageFields(TextureDesc2& Desc, const Image& ImageData, u32 FallbackArrayLayers = 1);

		void SetBorrowedImageViewFromStoredPixels(Image& ImageView, const TextureStoredPixels& Stored);
		void StoreImagePixels(TextureStoredPixels& Stored, const Image& ImageData);
		u64 ComputeStoredPixelByteSize(const TextureStoredPixels& Stored);
		bool ValidateStoredPixelByteSize(const TextureStoredPixels& Stored, u64* OutExpectedBytes = nullptr);

		bool ResolveTextureViewDesc(const TextureDesc2& Texture, TextureViewDesc& View);
		TextureDesc2 TextureViewTextureDesc(TextureDesc2 Texture, const TextureViewDesc& View);
	}

}

CREFLECT_DECLARE_ENUM(Columbus::ColourSpaceMode, "447C6FA6-6137-4E4C-BF10-4BAA90B60F7D");
CREFLECT_DECLARE_ENUM(Columbus::CompressionMode, "6D0EBE89-2F60-4AA6-9DB5-A16B71B0E1B7");
CREFLECT_DECLARE_ENUM(Columbus::MipGenMode, "0E59FBDB-98FE-4268-A08B-9F6B0C8A3B65");
CREFLECT_DECLARE_ENUM(Columbus::TextureAddressMode, "239A1AF8-0D8A-47F2-8BA1-B30DD073181D");
CREFLECT_DECLARE_STRUCT(Columbus::TextureImportSettings, 1, "D34242E8-A478-45C5-AF28-0D66C46D9C32");
CREFLECT_DECLARE_STRUCT(Columbus::TextureStoredPixels, 1, "8E3522BF-4A46-4D60-B8D6-9376801B8C11");
CREFLECT_DECLARE_STRUCT(Columbus::Texture2, 3, "1B4AF05B-674A-4B68-8C72-1B46644DA0EC");

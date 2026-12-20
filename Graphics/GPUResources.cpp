#include "GPUResources.h"
#include "Core/Assert.h"
#include "Math/MathUtil.h"
#include "System/Log.h"

#include <algorithm>
#include <cstring>

namespace Columbus
{

	static bool SameHandle(HGPUTexture A, HGPUTexture B)
	{
		return A.index == B.index && A.generation == B.generation;
	}

	static bool SameHandle(HGPUMaterial A, HGPUMaterial B)
	{
		return A.index == B.index && A.generation == B.generation;
	}

	template <typename HandleType>
	static void EraseHandle(std::vector<HandleType>& Handles, HandleType Handle)
	{
		std::erase_if(Handles, [Handle](HandleType Other) { return SameHandle(Other, Handle); });
	}

	// Set 0 layout (see the header); must match the layout reflected from GPUScene.hlsli (see
	// ReflectCompiledShaderBytecode), binding flags included: only the last array is variable.
	static constexpr u32 TextureSetSamplers = 3; // one per TextureAddressMode

	static VkDescriptorSetLayout CreateTextureSetLayout(DeviceVulkan* Device, u32 MaxTextures)
	{
		const VkDescriptorBindingFlags BindingFlags[] = {
			0,
			0,
			VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT,
		};

		const VkDescriptorSetLayoutBinding Bindings[] = {
			{ 0, VK_DESCRIPTOR_TYPE_SAMPLER,        TextureSetSamplers, VK_SHADER_STAGE_ALL, nullptr },
			{ 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,                  VK_SHADER_STAGE_ALL, nullptr },
			{ 2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  MaxTextures,        VK_SHADER_STAGE_ALL, nullptr },
		};

		VkDescriptorSetLayoutBindingFlagsCreateInfo BindingFlagsInfo{};
		BindingFlagsInfo.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
		BindingFlagsInfo.bindingCount  = (u32)std::size(BindingFlags);
		BindingFlagsInfo.pBindingFlags = BindingFlags;

		VkDescriptorSetLayoutCreateInfo LayoutInfo{};
		LayoutInfo.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		LayoutInfo.pNext        = &BindingFlagsInfo;
		LayoutInfo.bindingCount = (u32)std::size(Bindings);
		LayoutInfo.pBindings    = Bindings;

		VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
		VK_CHECK(vkCreateDescriptorSetLayout(Device->_Device, &LayoutInfo, nullptr, &Layout));
		return Layout;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Lifetime

	GPUResources::GPUResources(DeviceVulkan* InDevice) : Device(InDevice)
	{
		BufferDesc InfoDesc;
		InfoDesc.Size      = sizeof(TextureInfo);
		InfoDesc.BindFlags = BufferType::UAV;
		TextureInfoBuffer = Device->CreateBuffer(InfoDesc, TextureInfo);
		Device->SetDebugName(TextureInfoBuffer, "GPUResources.TextureInfo");

		TextureLayout = CreateTextureSetLayout(Device, MaxTextures);
		for (int Copy = 0; Copy < MaxFramesInFlight; Copy++)
		{
			TextureSets[Copy] = Device->CreateDescriptorSetUnbounded(TextureLayout, MaxTextures);
			Device->UpdateDescriptorSet(TextureSets[Copy], 1, 0, TextureInfoBuffer);
			WriteSamplers(Copy);
		}

		BufferDesc Desc;
		Desc.Size      = MaxMaterials * sizeof(GPUMaterialCompact);
		Desc.BindFlags = BufferType::UAV;
		MaterialsBuffer = Device->CreateBuffer(Desc, nullptr);
		Device->SetDebugName(MaterialsBuffer, "GPUResources.Materials");
	}

	GPUResources::~GPUResources()
	{
		for (int Copy = 0; Copy < MaxFramesInFlight; Copy++)
		{
			Device->FreeDescriptorSet(TextureSets[Copy]);
		}

		vkDestroyDescriptorSetLayout(Device->_Device, TextureLayout, nullptr);

		Device->DestroyBuffer(TextureInfoBuffer);
		Device->DestroyBuffer(MaterialsBuffer);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Textures

	HGPUTexture GPUResources::AddTexture(Texture2* Texture)
	{
		if (Texture == nullptr)
		{
			return {};
		}

		const HGPUTexture Handle = Textures.Add(Texture);
		if (Handle.index >= (u32)MaxTextures)
		{
			Log::Error("GPUResources: more than %d textures, the texture is not visible to shaders", MaxTextures);
			COLUMBUS_ASSERT_MESSAGE(false, "GPUResources: texture table is full");
			Textures.Remove(Handle);
			return {};
		}

		NewTextures.push_back(Handle);
		return Handle;
	}

	void GPUResources::UpdateTexture(HGPUTexture Handle, Texture2* Texture)
	{
		Texture2** Entry = Textures.Get(Handle);
		if (Entry == nullptr || Texture == nullptr || *Entry == Texture)
		{
			return;
		}

		*Entry = Texture;
		for (std::vector<HGPUTexture>& Swapped : SwappedTextures)
		{
			Swapped.push_back(Handle);
		}
		UpdateTextureInfo(Handle);
	}

	void GPUResources::RefreshTexture(HGPUTexture Handle)
	{
		if (!Textures.IsValid(Handle))
		{
			return;
		}

		for (std::vector<HGPUTexture>& Swapped : SwappedTextures)
		{
			EraseHandle(Swapped, Handle);
			Swapped.push_back(Handle);
		}
		UpdateTextureInfo(Handle);
	}

	void GPUResources::RemoveTexture(HGPUTexture Handle)
	{
		if (!Textures.IsValid(Handle))
		{
			return;
		}

		// the texture may be destroyed right after this: never write it again
		EraseHandle(NewTextures, Handle);
		for (std::vector<HGPUTexture>& Swapped : SwappedTextures)
		{
			EraseHandle(Swapped, Handle);
		}

		RetiredTextures.push_back({ Handle, MaxFramesInFlight + 1 });
	}

	void GPUResources::WriteTextureSlot(int Copy, HGPUTexture Handle)
	{
		Texture2** Entry = Textures.Get(Handle);
		if (Entry == nullptr)
		{
			return;
		}

		Device->UpdateDescriptorSet(TextureSets[Copy], 2, Handle.index, Device->GetDefaultTextureView(*Entry));
	}

	void GPUResources::WriteSamplers(int Copy)
	{
		static constexpr TextureAddressMode Modes[TextureSetSamplers] = {
			TextureAddressMode::Repeat, TextureAddressMode::MirroredRepeat, TextureAddressMode::ClampToEdge,
		};

		for (u32 i = 0; i < TextureSetSamplers; i++)
		{
			Device->UpdateDescriptorSet(TextureSets[Copy], 0, i, Device->GetMaterialSampler(Modes[i]));
		}
		SamplerAnisotropy[Copy] = Device->GetMaterialAnisotropy();
	}

	void GPUResources::UpdateTextureInfo(HGPUTexture Handle)
	{
		Texture2** Entry = Textures.Get(Handle);
		if (Entry == nullptr || Handle.index >= (u32)MaxTextures)
		{
			return;
		}

		const Texture2* Texture = *Entry;
		u8 Info = (u8)Texture->ImportSettings.AddressMode & TextureInfoAddressMask;
		if (Texture->GetDesc().Format == TextureFormat::BC5)
		{
			Info |= TextureInfoNormalRG;
		}

		if (TextureInfo[Handle.index] != Info)
		{
			TextureInfo[Handle.index] = Info;
			DirtyTextureInfoWords.push_back(Handle.index / 4);
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Materials

	GPUMaterialCompact GPUResources::PackMaterial(const Material& Mat) const
	{
		const auto TextureSlot = [this](const AssetRef<Texture2>& Ref) -> int
		{
			const Texture2* Texture = Ref.Get();
			return Texture != nullptr ? Slot(Texture->GPU) : InvalidSlot;
		};

		const auto Saturate = [](float Value) { return Math::Clamp(Value, 0.0f, 1.0f); };
		const auto SaturateColour = [](const Vector3& Value)
		{
			return Vector3(Math::Clamp(Value.X, 0.0f, 1.0f), Math::Clamp(Value.Y, 0.0f, 1.0f), Math::Clamp(Value.Z, 0.0f, 1.0f));
		};

		int Flags = 0;
		if (Mat.TwoSided)          Flags |= GPUMATERIAL_FLAG_TWO_SIDED;
		if (Mat.Transmission > 0)  Flags |= GPUMATERIAL_FLAG_TRANSMISSION;
		if (Mat.CoatWeight > 0 || Mat.ThinFilmWeight > 0 || Mat.Anisotropy > 0) Flags |= GPUMATERIAL_FLAG_LAYERS;
		if (Mat.GlintWeight > 0 || Mat.Retroreflectivity > 0)                    Flags |= GPUMATERIAL_FLAG_GLINTS_RETRO;

		const float ThinFilmMin = Math::Max(Mat.ThinFilmThicknessMin, 0.0f);

		const auto Byte = [&](float Value, int Shift) { return u32(Saturate(Value) * 255.0f + 0.5f) << Shift; };
		const MaterialDecalSettings& Decal = Mat.Decal;

		return GPUMaterialCompact{
			.AlbedoFactor   = Mat.AlbedoFactor,
			.EmissiveFactor = Mat.EmissiveFactor,
			.AlbedoId       = TextureSlot(Mat.Albedo),
			.NormalId       = TextureSlot(Mat.Normal),
			.OrmID          = TextureSlot(Mat.Orm),
			.EmissiveId     = TextureSlot(Mat.Emissive),
			.Roughness      = Mat.Roughness,
			.Metallic       = Mat.Metallic,
			.Flags          = Flags,
			.ShadingMode    = (int)Mat.ShadingMode,
			.AlphaCutoff    = Mat.AlphaCutoff,
			.CoatWeight        = Math::Clamp(Mat.CoatWeight, 0.0f, 1.0f),
			.CoatRoughness     = Math::Clamp(Mat.CoatRoughness, 0.0f, 1.0f),
			.Retroreflectivity = Math::Clamp(Mat.Retroreflectivity, 0.0f, 1.0f),
			.CoatColour           = SaturateColour(Mat.CoatColour),
			.OcclusionStrength    = Saturate(Mat.OcclusionStrength),
			.TransmissionColour   = SaturateColour(Mat.TransmissionColour),
			.Transmission         = Saturate(Mat.Transmission),
			.Anisotropy           = Saturate(Mat.Anisotropy),
			.AnisotropyRotation   = Mat.AnisotropyRotation,
			.ThinFilmWeight       = Saturate(Mat.ThinFilmWeight),
			.ThinFilmIOR          = Math::Max(Mat.ThinFilmIOR, 1.0f),
			.ThinFilmThicknessMin = ThinFilmMin,
			.ThinFilmThicknessMax = Math::Max(Mat.ThinFilmThicknessMax, ThinFilmMin),
			.GlintWeight          = Saturate(Mat.GlintWeight),
			.GlintDensity         = Math::Clamp(Mat.GlintDensity, 0.0f, 50.0f),
			.GlintRoughness       = Math::Clamp(Mat.GlintRoughness, 0.0001f, 1.0f),
			.AnisotropyId         = TextureSlot(Mat.AnisotropyTexture),
			.TransmissionColourId = TextureSlot(Mat.TransmissionColourTexture),
			.ThinFilmId           = TextureSlot(Mat.ThinFilmTexture),
			.CoatNormalId         = TextureSlot(Mat.CoatNormal),
			.DecalStrengths       = {
				Byte(Decal.Albedo, 0) | Byte(Decal.Normal, 8) | Byte(Decal.Roughness, 16) | Byte(Decal.Metallic, 24),
				Byte(Decal.Occlusion, 0) | Byte(Decal.Emissive, 8) | Byte(Decal.Layers, 16),
			},
			._Pad                 = {},
		};
	}

	HGPUMaterial GPUResources::AddMaterial(const Material& Mat)
	{
		const HGPUMaterial Handle = Materials.Add(PackMaterial(Mat));
		if (Handle.index >= (u32)MaxMaterials)
		{
			Log::Error("GPUResources: more than %d materials, the material is not visible to shaders", MaxMaterials);
			COLUMBUS_ASSERT_MESSAGE(false, "GPUResources: material table is full");
			Materials.Remove(Handle);
			return {};
		}

		DirtyMaterials.push_back(Handle);
		return Handle;
	}

	void GPUResources::UpdateMaterial(HGPUMaterial Handle, const Material& Mat)
	{
		GPUMaterialCompact* Entry = Materials.Get(Handle);
		if (Entry == nullptr)
		{
			return;
		}

		const GPUMaterialCompact Packed = PackMaterial(Mat);
		if (memcmp(Entry, &Packed, sizeof(Packed)) == 0)
		{
			return;
		}

		*Entry = Packed;
		DirtyMaterials.push_back(Handle);
	}

	void GPUResources::RemoveMaterial(HGPUMaterial Handle)
	{
		if (!Materials.IsValid(Handle))
		{
			return;
		}

		EraseHandle(DirtyMaterials, Handle);
		RetiredMaterials.push_back({ Handle, MaxFramesInFlight + 1 });
	}

	const GPUMaterialCompact* GPUResources::GetMaterial(HGPUMaterial Handle) const
	{
		return Materials.Get(Handle);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Slots

	int GPUResources::Slot(HGPUTexture Handle) const
	{
		return Textures.IsValid(Handle) ? (int)Handle.index : InvalidSlot;
	}

	int GPUResources::Slot(HGPUMaterial Handle) const
	{
		return Materials.IsValid(Handle) ? (int)Handle.index : InvalidSlot;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Frame

	template <typename TableType, typename HandleType>
	static void RunRetired(TableType& Table, std::vector<HandleType>& Retired)
	{
		for (size_t i = 0; i < Retired.size();)
		{
			if (--Retired[i].FramesLeft <= 0)
			{
				Table.Remove(Retired[i].Handle);
				Retired[i] = Retired.back();
				Retired.pop_back();
			}
			else
			{
				i++;
			}
		}
	}

	void GPUResources::BeginFrame()
	{
		CurrentCopy = (CurrentCopy + 1) % MaxFramesInFlight;

		// this copy was last bound MaxFramesInFlight frames ago, so the GPU is done with it
		for (HGPUTexture Handle : SwappedTextures[CurrentCopy])
		{
			WriteTextureSlot(CurrentCopy, Handle);
		}
		SwappedTextures[CurrentCopy].clear();

		if (SamplerAnisotropy[CurrentCopy] != Device->GetMaterialAnisotropy())
		{
			WriteSamplers(CurrentCopy);
		}

		RunRetired(Textures, RetiredTextures);
		RunRetired(Materials, RetiredMaterials);
	}

	void GPUResources::Flush()
	{
		for (HGPUTexture Handle : NewTextures)
		{
			for (int Copy = 0; Copy < MaxFramesInFlight; Copy++)
			{
				WriteTextureSlot(Copy, Handle);
			}
			UpdateTextureInfo(Handle);
		}
		NewTextures.clear();

		// a removed slot keeps its stale byte until reused: nothing reads it meanwhile
		std::sort(DirtyTextureInfoWords.begin(), DirtyTextureInfoWords.end());
		DirtyTextureInfoWords.erase(std::unique(DirtyTextureInfoWords.begin(), DirtyTextureInfoWords.end()), DirtyTextureInfoWords.end());
		for (u32 Word : DirtyTextureInfoWords)
		{
			Device->UploadRing.UploadBuffer(TextureInfo + Word * 4, 4, Word * 4, TextureInfoBuffer);
		}
		DirtyTextureInfoWords.clear();

		for (HGPUMaterial Handle : DirtyMaterials)
		{
			if (const GPUMaterialCompact* Entry = Materials.Get(Handle))
			{
				Device->UploadRing.UploadBuffer(Entry, sizeof(GPUMaterialCompact), Handle.index * sizeof(GPUMaterialCompact), MaterialsBuffer);
			}
		}
		DirtyMaterials.clear();
	}

}

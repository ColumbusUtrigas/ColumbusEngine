#pragma once

#include "Core/StableSparseArray.h"
#include "Graphics/Core/Texture.h"
#include "Graphics/Material.h"
#include "Graphics/Vulkan/DeviceVulkan.h"
#include <vector>

namespace Columbus
{

	// design idea:
	// GPU-visible data that is shared by every scene and every renderer on the device:
	// the bindless texture table and the material table. One instance per device, owned
	// by the device (DeviceVulkan::Resources), absent when there is no device.
	//
	// Scenes keep their own instances, lights, decals, lightmaps; renderers keep their
	// own targets. Both refer to textures and materials here by handle, and shaders get
	// the handle's slot.
	//
	// Rules:
	// - main thread only, everything goes through the API below
	// - the GPU index of an entry is its slot (the handle's sparse index), which never
	//   moves while the entry is alive; a removed slot is reused only after the GPU
	//   frames that could read it have finished
	// - whoever adds an entry removes it; the table never owns textures
	// - changes reach the GPU on Flush(); nothing is re-uploaded unless it changed

	///////////////////////////////////////////////////////////////////////////////////////////////
	// shared GPU tables

	class GPUResources
	{
	public:
		// must match Textures[] in Shaders/GPUScene.hlsli
		static constexpr int MaxTextures  = 2000;
		static constexpr int MaxMaterials = 8192;

		static constexpr int InvalidSlot = -1;

	public:
		GPUResources(DeviceVulkan* Device);
		~GPUResources();

		// Textures: the slot is the bindless index. Update swaps the texture behind a live
		// slot (streaming, video, render targets); materials using the slot follow.
		HGPUTexture AddTexture(Texture2* Texture);
		void        UpdateTexture(HGPUTexture Handle, Texture2* Texture);
		void        RemoveTexture(HGPUTexture Handle);

		// Materials: Add and Update pack the material (factors and its textures' slots) into
		// the GPU table. Call Update whenever the material data or its textures change.
		HGPUMaterial AddMaterial(const Material& Mat);
		void         UpdateMaterial(HGPUMaterial Handle, const Material& Mat);
		void         RemoveMaterial(HGPUMaterial Handle);

		// GPU index of a handle, or InvalidSlot.
		int Slot(HGPUTexture Handle) const;
		int Slot(HGPUMaterial Handle) const;

		// The packed material, or nullptr.
		const GPUMaterialCompact* GetMaterial(HGPUMaterial Handle) const;
		const TStableSparseArray<GPUMaterialCompact>& GetMaterialTable() const { return Materials; }

		// Frame boundary, called by the device: retires removed slots and applies texture
		// swaps to the descriptor set copy of the frame that starts.
		void BeginFrame();

		// Writes new slots into the descriptor sets and schedules dirty materials on the
		// upload ring. Called by every scene upload before the ring is flushed.
		void Flush();

		// What renderers bind: set 0 (bindless textures) and the materials buffer.
		VkDescriptorSet GetTextureSet(bool bCombinedSampler) const;
		Buffer*         GetMaterialsBuffer() const { return MaterialsBuffer; }

	private:
		// removed entries stay in their table until the GPU can no longer read them
		template <typename HandleType>
		struct HRetired
		{
			HandleType Handle;
			int FramesLeft;
		};

		GPUMaterialCompact PackMaterial(const Material& Mat) const;
		void WriteTextureSlot(int Copy, HGPUTexture Handle);

		DeviceVulkan* Device = nullptr;

		TStableSparseArray<Texture2*>          Textures;
		TStableSparseArray<GPUMaterialCompact> Materials; // packed copies, as uploaded

		// one descriptor set copy per frame in flight, combined and non-combined
		VkDescriptorSetLayout TextureLayout            = VK_NULL_HANDLE;
		VkDescriptorSetLayout TextureLayoutNonCombined = VK_NULL_HANDLE;
		VkDescriptorSet TextureSets           [MaxFramesInFlight]{};
		VkDescriptorSet TextureSetsNonCombined[MaxFramesInFlight]{};
		int CurrentCopy = 0;

		// new slots: written into every copy on Flush (a slot nobody reads is safe to write)
		std::vector<HGPUTexture> NewTextures;
		// swapped slots: written into copy N only when frame N starts (it may be in use before)
		std::vector<HGPUTexture> SwappedTextures[MaxFramesInFlight];

		Buffer*                   MaterialsBuffer = nullptr;
		std::vector<HGPUMaterial> DirtyMaterials;

		std::vector<HRetired<HGPUTexture>>  RetiredTextures;
		std::vector<HRetired<HGPUMaterial>> RetiredMaterials;
	};

}

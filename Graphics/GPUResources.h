#pragma once

#include "Core/StableSparseArray.h"
#include "Graphics/Core/Texture.h"
#include "Graphics/Material.h"
#include "Graphics/Vulkan/DeviceVulkan.h"
#include <string>
#include <vector>

namespace Columbus
{

	struct GPUMeshResource;
	struct MeshPrimitive;
	struct MeshImportSettings;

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
	//
	// Set 0 (must match Shaders/GPUScene.hlsli):
	// - binding 0: SamplerState[3], the material samplers by TextureAddressMode (repeat, mirror,
	//   clamp), anisotropic from r.Anisotropy (DeviceVulkan::GetMaterialSampler)
	// - binding 1: the texture info table, a byte per slot (GPUTEXTURE_INFO_*): what the shader
	//   needs to know about the texture besides its image, owned by the texture
	// - binding 2: Texture2D[MaxTextures], the bindless images (last: variable count)
	// One copy of the set per frame in flight, rewritten when its frame starts (image swaps,
	// sampler changes); the info table is one buffer, updated in command order.
	//
	// Geometry pool: one buffer of fixed size (the project's Rendering.GeometryPoolMB) holding
	// every mesh: headers, a range per LOD, deform inputs and outputs. The format, with diagrams,
	// is in Graphics/Mesh.h ("Mesh geometry format"). It is the index buffer of cluster draws (one
	// multi-draw draws clusters of any mesh), the input of BLAS builds and read through its
	// address. Never moves, so addresses into it stay valid; a freed range is reused after the
	// frames in flight. Offset 0 is never given out: in headers it means absent.
	//
	// Meshes: AddMesh puts a primitive's header, its LODs and its BLAS (BLASSystem.h) on the
	// device. Every LOD has its own range and the header says which are there, so LODs can come
	// and go one by one; for now all are loaded.

	///////////////////////////////////////////////////////////////////////////////////////////////
	// shared GPU tables

	class GPUResources
	{
	public:
		// must match Textures[] in Shaders/GPUScene.hlsli
		static constexpr int MaxTextures  = 2000;

		// texture info byte, must match GPUTEXTURE_INFO_* in Shaders/GPUScene.hlsli
		static constexpr u8 TextureInfoAddressMask = 0x3; // TextureAddressMode, the sampler index
		static constexpr u8 TextureInfoNormalRG    = 0x4; // two channel normal map (BC5): z rebuilt
		static constexpr int MaxMaterials = 8192; // records hold 16 bit ids of both, 0xFFFF for none

		static constexpr int InvalidSlot = -1;

	public:
		GPUResources(DeviceVulkan* Device);
		~GPUResources();

		// Textures: the slot is the bindless index. Update swaps the texture behind a live
		// slot (streaming, video, render targets); materials using the slot follow.
		HGPUTexture AddTexture(Texture2* Texture);
		void        UpdateTexture(HGPUTexture Handle, Texture2* Texture);
		// The texture behind the slot changed its image (DeviceVulkan::SwapTextureImages) or its
		// settings: rewrite the slot, frame by frame like UpdateTexture, and its info byte.
		void        RefreshTexture(HGPUTexture Handle);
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
		// swaps and sampler changes to the descriptor set copy of the frame that starts.
		void BeginFrame();

		// Writes new slots into the descriptor sets and schedules dirty materials and texture
		// info on the upload ring. Called by every scene upload before the ring is flushed.
		void Flush();

		// What renderers bind: set 0 (bindless textures) and the materials buffer.
		VkDescriptorSet GetTextureSet() const { return TextureSets[CurrentCopy]; }
		Buffer*         GetMaterialsBuffer() const { return MaterialsBuffer; }

		// Geometry pool. Create it once, before the first allocation. Allocate returns the
		// range's offset, InvalidGeometry when the pool is full. Upload goes through the upload
		// queue (DeviceVulkan::Uploads): what is submitted next, and BLAS builds, see the data.
		static constexpr u64 InvalidGeometry   = ~0ull;
		static constexpr u64 GeometryAlignment = 16;
		void    CreateGeometryPool(u64 Size);
		bool    HasGeometryPool() const { return GeometryBuffer != nullptr; }
		u64     AllocateGeometry(u64 Size);
		void    FreeGeometry(u64 Offset, u64 Size);
		void    UploadGeometry(u64 Offset, const void* Data, u64 Size);
		Buffer* GetGeometryBuffer() const { return GeometryBuffer; }
		u64     GetGeometryAddress() const { return GeometryAddress; } // of offset 0
		u32     GetGeometryOffset(u64 Address) const { return Address != 0 ? u32(Address - GeometryAddress) : 0; } // the pool is under 4 GB
		u64     GetGeometryCapacity() const { return GeometryCapacity; }
		u64     GetGeometryUsed() const { return GeometryUsed; }

		// Meshes. AddMesh uploads the primitive's built clusters (MeshPrimitive::Clusters) and
		// fills Mesh, whose Bounds must be set. False when the pool is full: nothing is added.
		bool AddMesh(GPUMeshResource& Mesh, const MeshPrimitive& Primitive, const MeshImportSettings& Settings, const std::string& Name);
		void RemoveMesh(GPUMeshResource& Mesh); // and resets it

		// Draws the finest LOD whole, without GPU culling, with the bound pipeline: a draw per
		// cluster, SV_VertexID the vertex in the LOD, SV_InstanceID the cluster id
		// (GPUScene::LoadClusterVertexSource).
		void DrawMesh(CommandBufferVulkan* CommandBuffer, const GPUMeshResource& Mesh) const;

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
		void WriteSamplers(int Copy);
		void UpdateTextureInfo(HGPUTexture Handle);

		DeviceVulkan* Device = nullptr;

		TStableSparseArray<Texture2*>          Textures;
		TStableSparseArray<GPUMaterialCompact> Materials; // packed copies, as uploaded

		// one descriptor set copy per frame in flight
		VkDescriptorSetLayout TextureLayout = VK_NULL_HANDLE;
		VkDescriptorSet TextureSets[MaxFramesInFlight]{};
		u32 SamplerAnisotropy[MaxFramesInFlight]{}; // what each copy's samplers were made with
		int CurrentCopy = 0;

		// a byte per slot, as uploaded; changed words go up on Flush
		Buffer*          TextureInfoBuffer = nullptr;
		u8               TextureInfo[MaxTextures]{};
		std::vector<u32> DirtyTextureInfoWords;

		// new slots: written into every copy on Flush (a slot nobody reads is safe to write)
		std::vector<HGPUTexture> NewTextures;
		// swapped slots: written into copy N only when frame N starts (it may be in use before)
		std::vector<HGPUTexture> SwappedTextures[MaxFramesInFlight];

		Buffer*                   MaterialsBuffer = nullptr;
		std::vector<HGPUMaterial> DirtyMaterials;

		std::vector<HRetired<HGPUTexture>>  RetiredTextures;
		std::vector<HRetired<HGPUMaterial>> RetiredMaterials;

		struct HGeometryRange
		{
			u64 Offset = 0;
			u64 Size   = 0;
		};

		Buffer* GeometryBuffer   = nullptr;
		u64     GeometryAddress  = 0;
		u64     GeometryCapacity = 0;
		u64     GeometryUsed     = 0;
		std::vector<HGeometryRange>          GeometryFree; // sorted, coalesced
		std::vector<HRetired<HGeometryRange>> RetiredGeometry;
	};

}

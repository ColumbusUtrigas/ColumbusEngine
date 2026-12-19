#pragma once

#include "Common/Image/Image.h"
#include "Core/AsyncIO.h"
#include "Core/StableSparseArray.h"
#include "Core/Types.h"
#include "Graphics/Core/Texture.h"

#include <memory>
#include <string>
#include <vector>

namespace Columbus
{

	class Buffer;
	class CommandBufferVulkan;
	class DeviceVulkan;
	struct FenceVulkan;

	// A pin: someone requires a texture at some detail (see StreamingSystem::PinTexture). Without a
	// texture it pins every streamed texture (PinAllTextures).
	struct HTexturePinState
	{
		HStreamedTexture Texture;
		u32              Mip = 0;
	};
	using HTexturePin = TStableSparseArray<HTexturePinState>::Handle;

	// design idea:
	// The central streaming system: whoever wants a resource at some quality says so, and this system
	// gets it there over the frames, within its budgets, reading with AsyncIO and uploading with the
	// device. One per device (DeviceVulkan::Streaming, beside GPUResources), driven once per frame
	// from the main thread (EngineWorld::EndFrame, after the frame's rendering is submitted).
	//
	// Textures, the first client. Each streamed texture has three levels:
	// - its tail, the mips no larger than its MinResidentSize: always resident (the loader reads only
	//   those), never counted as droppable, so a texture is never missing
	// - its desired mip, what would be nice: from screen feedback (below) for textures that materials
	//   use, full detail for the others (UI, decals). Desired detail is opportunistic: it is read only
	//   while it fits the budget, and is the first to go
	// - its pinned mip, what someone requires (PinTexture: a hero texture, the truck interior,
	//   prefetch). Pinned detail is read even when it does not fit, pushing desired detail out; with
	//   the hard cap, once no desired detail is left to drop, pinned detail is dropped too
	//
	// Screen feedback: the visible surfaces report from their own pass over the visibility buffer
	// (TextureFeedback.hlsl), forward transparent and shadow maps inline: for a rotating 1 in 16 of
	// 8x8 pixel tiles, how finely each texture is needed, into a buffer (one uint per bindless slot,
	// atomic max merged per wave; see WriteTextureFeedback in GPUScene.hlsli). After the frame it is
	// copied to a readback buffer and cleared in this system's command buffer, and read MaxFrames
	// later. A texture's desired mip is the finest seen over a window of updates: finer at once,
	// coarser when the window ends; one not seen for a whole window desires only its tail.
	//
	// Rays report too (GPUScene.hlsli MaterialCoordsRayCone): shadow rays for masked casters' alpha,
	// reflection rays for what they hit, both sized by a ray cone. GI and probe rays report nothing
	// and use what is resident. Shadow maps report from their own derivatives.
	//
	// Fill: spare budget, up to r.Streaming.FillPercent of it, is filled with full detail at the
	// lowest priority: only reads into free space, only while no desired or pinned read waits, one
	// mip at a time across textures (the blurriest first, then the most recently seen). Filled detail
	// is not desired: it is the first to go when anything else needs the space. The rest of the
	// budget is headroom, so desired reads start at once instead of waiting for drops.
	//
	// So: whatever fits, fits; pins take space from the rest; the soft cap (default) lets pins go
	// over the budget and reports by how much, for the designer; the hard cap never goes over.
	// Detail is added and dropped one mip at a time and evenly: the blurriest gets the next mip, the
	// largest resident mip is dropped first; unwanted detail (finer than desired and pinned) is a
	// cache, dropped only when the space is needed, least recently wanted first.
	//
	// A finer mip is read alone and added by creating an image with one more mip, copying the
	// resident mips across on the GPU and uploading the new one; dropping a mip is the same without
	// the read. The Texture2 keeps its identity, only its image is swapped
	// (DeviceVulkan::SwapTextureImages): whoever holds it follows, and its bindless slot is rewritten
	// (GPUResources::RefreshTexture). Uploads and drops each have a per-frame byte budget; the
	// replaced images are freed once the GPU is done with them, a few frames later. The work goes in
	// a command buffer of this system's own, submitted before the next frame's work on the same queue.
	class StreamingSystem
	{
	public:
		StreamingSystem(DeviceVulkan* Device);
		~StreamingSystem();

		StreamingSystem(const StreamingSystem&) = delete;
		StreamingSystem& operator=(const StreamingSystem&) = delete;

		// Whether loaders should create textures with only their tail (r.Streaming.Textures).
		static bool IsTextureStreamingEnabled();

		// For a texture its loader created with only its tail mips (Desc.Mips < Cooked.Mips); Path is
		// its asset file, where Cooked.Pixels says the pixels are. Sets Texture->Streaming.
		void RegisterTexture(Texture2* Texture, const std::string& Path);
		// Before the texture is destroyed: forgets it, cancelling its read; its pins stop counting.
		void UnregisterTexture(Texture2* Texture);

		// Requires the texture at Mip or finer (0 = full detail) until unpinned; with several pins the
		// finest wins. Does nothing for a texture that does not stream (it is always fully resident).
		HTexturePin PinTexture(Texture2* Texture, u32 Mip);
		void        UnpinTexture(HTexturePin Pin);

		// Pins every streamed texture, those registered later too: for work whose result must not
		// depend on what happens to be resident, such as a lighting bake (mip 0, full detail).
		HTexturePin PinAllTextures(u32 Mip);

		// How far a pin got: its textures, those resident at the pinned detail, and those that will
		// not get there (their read failed, or the hard cap keeps them out).
		struct HPinProgress
		{
			u32  Textures = 0;
			u32  Resident = 0;
			u32  Blocked  = 0;
			bool IsSettled() const { return Resident + Blocked >= Textures; }
		};
		HPinProgress GetPinProgress(HTexturePin Pin) const;

		// Once per frame, main thread, after the frame's GPU work is submitted. A second call in the
		// same frame (GFrameNumber) does nothing.
		void Update();

		// Screen feedback: the buffer the passes write (binding 4 of the scene set), and what the scene
		// constants carry for it (UploadGPUSceneRG).
		Buffer* GetFeedbackBuffer() const { return FeedbackBuffer; }
		void    GetFeedbackFrame(u32& OutFrame, u32& OutEnabled) const;

		// Destroys the images still waiting for the GPU; the device must be idle (shutdown, tests).
		void ReleaseRetiredImages();

		struct HTextureStats
		{
			u64 Textures        = 0; // streamed textures
			u64 Pinned          = 0; // of those, pinned finer than their tail
			u64 ResidentBytes   = 0; // their resident mips
			u64 RetiredBytes    = 0; // replaced images the GPU may still read
			u64 BudgetBytes     = 0;
			u64 OverBudgetBytes = 0;
			u64 DesiredBytes    = 0; // if every texture had its desired and pinned detail
			u64 PinnedBytes     = 0; // if every texture had just its pinned detail (and tail)
			u64 PendingReads    = 0;
			u64 OnScreen        = 0; // seen by screen feedback in the current window
			u64 CachedBytes     = 0; // resident detail finer than desired and pinned (fill, or no longer seen)
			u64 AtTarget        = 0; // textures at their desired and pinned detail
		};
		const HTextureStats& GetTextureStats() const { return Stats; }

	private:
		struct HRetiredImage
		{
			Texture2* Texture = nullptr;
			u64       Frame   = 0;
			u64       Bytes   = 0;
		};

		struct HUploadSlot
		{
			CommandBufferVulkan* CommandBuffer = nullptr;
			SPtr<FenceVulkan>    Fence;
			Buffer*              Staging = nullptr;
			u8*                  StagingMapped = nullptr;
			u64                  StagingSize = 0;
			u64                  StagingUsed = 0;
			bool                 bRecording = false;
		};

		u64  ChainBytes(const HStreamedTextureState& State, u32 FirstMip) const;
		u64  RequiredBytes() const;
		void UpdateTargets();
		void ReadFeedback();
		void RecordFeedbackCopy();
		void UpdateMaterialTextures();
		void PollReads();
		void UploadReadMips(u64 UploadBudget, u64 Budget, bool bHardCap, u64 FillLimit);
		void DropMips(u64 DropBudget, u64 Budget, bool bHardCap);
		void RequestReads(u64 Budget, bool bHardCap, u64 FillLimit);
		bool ReplaceImage(HStreamedTextureState& State, u32 NewFirstMip, const std::vector<u8>* NewMipBytes);
		HUploadSlot& BeginUploads(u64 StagingBytes);
		void SubmitUploads();
		void RetireImage(Texture2* Texture, u64 Bytes);
		void RunRetired(bool bAll);
		void UpdateStats(u64 Budget);

		DeviceVulkan* Device = nullptr;

		TStableSparseArray<HStreamedTextureState*> Textures;
		TStableSparseArray<HTexturePinState>       Pins;

		HUploadSlot Slots[3];
		int         CurrentSlot = 0;
		u64         UpdateCount = 0;
		u64         LastUpdateFrame = ~0ull;

		Buffer*    FeedbackBuffer = nullptr;
		Buffer*    FeedbackReadback[3]{};
		const u32* FeedbackMapped[3]{};
		bool       FeedbackPending[3]{};
		std::vector<u8> MaterialTextures; // per bindless slot: sampled by some material

		std::vector<HRetiredImage> Retired;
		u64 RetiredBytes = 0;
		u64 ResidentBytes = 0;

		HTextureStats Stats;
	};

	// One streamed texture (StreamingSystem's own; in the header for the handle type).
	struct HStreamedTextureState
	{
		Texture2*   Texture = nullptr;
		std::string Path;
		u64         PixelsOffset = 0; // the cooked pixels in the file
		Image       Layout;           // the full chain (no data): mip sizes and offsets
		u32         TailMip = 0;      // first mip of the always-resident tail
		u32         ResidentMip = 0;  // finest resident mip
		u32         DesiredMip = 0;   // opportunistic: what would be nice
		u32         PinnedMip = 0;    // required: the finest pin, TailMip without one
		u64         LastWantedUpdate = 0; // when its resident detail was last all desired or pinned
		u64         LastSeenUpdate   = 0; // when screen feedback last reported it
		u32         FeedbackMip = 0;      // desired by screen feedback (set at registration: tail)
		u32         WindowMip = ~0u;      // finest seen in the current feedback window

		u32 TargetMip() const { return std::min(DesiredMip, PinnedMip); }

		HIORequest       Read;            // reading mip ResidentMip - 1
		std::vector<u8>  ReadBytes;       // the read mip, waiting for upload
		bool             bReadReady = false;
		bool             bFailed = false; // a read failed: stays as it is
	};

}

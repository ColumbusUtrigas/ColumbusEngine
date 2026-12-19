#include "StreamingSystem.h"

#include "Core/Core.h"
#include "Core/CVar.h"
#include "Graphics/GPUResources.h"
#include "Graphics/Vulkan/BufferVulkan.h"
#include "Graphics/Vulkan/CommandBufferVulkan.h"
#include "Graphics/Vulkan/DeviceVulkan.h"
#include "Profiling/Profiling.h"
#include "System/Log.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

DECLARE_MEMORY_PROFILING_COUNTER(MemoryCounter_SceneTextures); // World.cpp: all loaded textures

IMPLEMENT_MEMORY_PROFILING_COUNTER("Texture Pool Used", "Streaming", MemoryCounter_StreamingTexturePool);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Texture Pool Budget", "Streaming", MemoryCounter_StreamingTextureBudget);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Texture Pool Over Budget", "Streaming", MemoryCounter_StreamingTextureOver);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Texture Pool Cached", "Streaming", MemoryCounter_StreamingTextureCached);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Texture Pool Desired", "Streaming", MemoryCounter_StreamingTextureDesired);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Texture Pool Pinned", "Streaming", MemoryCounter_StreamingTexturePinned);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Texture Images Retiring", "Streaming", MemoryCounter_StreamingTextureRetired);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Texture Upload", "Streaming", MemoryCounter_StreamingTextureUpload);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Texture Dropped", "Streaming", MemoryCounter_StreamingTextureDropped);

IMPLEMENT_COUNTING_PROFILING_COUNTER("Streamed Textures", "Streaming", Counter_StreamingTextures, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Streamed Textures Pinned", "Streaming", Counter_StreamingTexturesPinned, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Streamed Textures On Screen", "Streaming", Counter_StreamingTexturesOnScreen, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Streamed Textures At Target", "Streaming", Counter_StreamingTexturesAtTarget, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Texture Reads Pending", "Streaming", Counter_StreamingReadsPending, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Texture Mips Read", "Streaming", Counter_StreamingMipsRead, true);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Texture Mips Added", "Streaming", Counter_StreamingMipsAdded, true);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Texture Mips Dropped", "Streaming", Counter_StreamingMipsDropped, true);

namespace Columbus
{

	namespace
	{
		ConsoleVariable<bool> CVar_StreamTextures("r.Streaming.Textures", "Textures load only their small mips (Texture MinResidentSize) and stream the rest in; applies to textures loaded after the change", true);
		ConsoleVariable<int>  CVar_TexturePoolMB("r.Streaming.TexturePoolMB", "Budget for the resident mips of streamed textures, MB", 4096);
		ConsoleVariable<bool> CVar_TextureHardCap("r.Streaming.HardCap", "Pinned texture detail over the budget: true drops it too (never over), false keeps it and reports the overflow", false);
		ConsoleVariable<int>  CVar_TextureUploadMB("r.Streaming.UploadMBPerFrame", "Texture mip bytes uploaded per frame at most (a larger single mip still goes alone)", 64);
		ConsoleVariable<int>  CVar_TextureDropMB("r.Streaming.DropMBPerFrame", "Texture image bytes replaced by dropping mips per frame at most; the old images are freed a few frames later", 64);
		ConsoleVariable<int>  CVar_TextureMaxReads("r.Streaming.MaxReads", "Texture mip reads in flight at most", 32);
		ConsoleVariable<bool> CVar_TextureFill("r.Streaming.Fill", "Fill spare budget with full detail, at the lowest priority", true);
		ConsoleVariable<int>  CVar_TextureFillPercent("r.Streaming.FillPercent", "Part of the budget fill may use, percent; the rest is headroom for desired reads", 90);
		ConsoleVariable<bool> CVar_TextureFeedback("r.Streaming.Feedback", "Material textures desire the detail the screen needs (screen feedback); false: full detail", true);
		ConsoleVariable<int>  CVar_TextureFeedbackBias("r.Streaming.FeedbackBias", "Mips added to what screen feedback asks for (positive: blurrier, less memory)", 0);
		ConsoleVariable<int>  CVar_TextureFeedbackWindow("r.Streaming.FeedbackWindow", "Updates a texture's desired detail is held after it was last seen that fine", 32);
		ConsoleVariable<int>  CVar_TextureDebugPinMip("r.Streaming.DebugPinMip", "Debug: pin every DebugPinEvery-th streamed texture at this mip; -1 = off", -1);
		ConsoleVariable<int>  CVar_TextureDebugPinEvery("r.Streaming.DebugPinEvery", "Debug: which streamed textures DebugPinMip pins (every Nth)", 4);

		constexpr u64 MB = 1024ull * 1024ull;

		u64 AlignUp(u64 Value, u64 Alignment)
		{
			return (Value + Alignment - 1) / Alignment * Alignment;
		}
	}

	StreamingSystem::StreamingSystem(DeviceVulkan* InDevice) : Device(InDevice)
	{
		for (HUploadSlot& Slot : Slots)
		{
			Slot.CommandBuffer = Device->CreateCommandBuffer();
			Slot.Fence = Device->CreateFence(true);
			Device->SetDebugName(Slot.CommandBuffer, "TextureStreaming");
		}

		const u64 FeedbackBytes = (u64)GPUResources::MaxTextures * sizeof(u32);
		std::vector<u8> Zeros((size_t)FeedbackBytes, 0);
		BufferDesc Desc;
		Desc.Size = FeedbackBytes;
		Desc.BindFlags = BufferType::UAV;
		FeedbackBuffer = Device->CreateBuffer(Desc, Zeros.data());
		Device->SetDebugName(FeedbackBuffer, "TextureStreamingFeedback");
		for (int i = 0; i < (int)std::size(FeedbackReadback); i++)
		{
			BufferDesc ReadbackDesc;
			ReadbackDesc.Size = FeedbackBytes;
			ReadbackDesc.HostVisible = true;
			FeedbackReadback[i] = Device->CreateBuffer(ReadbackDesc, nullptr);
			FeedbackMapped[i] = (const u32*)Device->MapBuffer(FeedbackReadback[i]);
			Device->SetDebugName(FeedbackReadback[i], "TextureStreamingFeedbackReadback");
		}
	}

	StreamingSystem::~StreamingSystem()
	{
		// the device is idle (DeviceVulkan waits before deleting this): retired images go first,
		// while the slots' fences RunRetired waits on still exist
		for (HUploadSlot& Slot : Slots)
		{
			if (Slot.bRecording)
			{
				Slot.CommandBuffer->End();
				Slot.bRecording = false;
			}
		}
		RunRetired(true);

		for (HUploadSlot& Slot : Slots)
		{
			Device->WaitForFence(Slot.Fence, UINT64_MAX);
			if (Slot.Staging)
			{
				Device->UnmapBuffer(Slot.Staging);
				Device->DestroyBuffer(Slot.Staging);
			}
			delete Slot.CommandBuffer;
			Slot.Fence.reset();
		}

		for (Buffer* Readback : FeedbackReadback)
		{
			Device->UnmapBuffer(Readback);
			Device->DestroyBuffer(Readback);
		}
		Device->DestroyBuffer(FeedbackBuffer);

		for (HStreamedTextureState* State : Textures)
		{
			if (State->Read.IsValid())
				AsyncIO::Get().Cancel(State->Read);
			State->Texture->Streaming = {};
			delete State;
		}
	}

	bool StreamingSystem::IsTextureStreamingEnabled()
	{
		return CVar_StreamTextures.GetValue();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Registration

	void StreamingSystem::RegisterTexture(Texture2* Texture, const std::string& Path)
	{
		const TextureStoredPixels& Cooked = Texture->Cooked;
		const u32 ResidentMips = Texture->GetDesc().Mips;
		if (!Cooked.Pixels.IsInFile() || ResidentMips >= (u32)Cooked.Mips)
			return;

		HStreamedTextureState* State = new HStreamedTextureState();
		State->Texture      = Texture;
		State->Path         = Path;
		State->PixelsOffset = Cooked.Pixels.FileOffset;
		TextureUtils::SetBorrowedImageViewFromStoredPixels(State->Layout, Cooked);
		State->Layout.Data  = nullptr;
		State->Layout.Exist = false;
		State->TailMip      = (u32)Cooked.Mips - ResidentMips;
		State->ResidentMip  = State->TailMip;
		State->DesiredMip   = State->TailMip;
		State->PinnedMip    = State->TailMip;
		State->FeedbackMip  = State->TailMip;
		State->LastWantedUpdate = UpdateCount;

		Texture->Streaming = Textures.Add(State);
		ResidentBytes += ChainBytes(*State, State->ResidentMip);
	}

	void StreamingSystem::UnregisterTexture(Texture2* Texture)
	{
		HStreamedTextureState** Entry = Textures.Get(Texture->Streaming);
		if (Entry == nullptr)
			return;

		HStreamedTextureState* State = *Entry;
		if (State->Read.IsValid())
			AsyncIO::Get().Cancel(State->Read);
		ResidentBytes -= ChainBytes(*State, State->ResidentMip);

		Textures.Remove(Texture->Streaming);
		Texture->Streaming = {};
		delete State;
	}

	HTexturePin StreamingSystem::PinTexture(Texture2* Texture, u32 Mip)
	{
		if (Texture == nullptr || !Textures.IsValid(Texture->Streaming))
			return {};
		return Pins.Add(HTexturePinState{ Texture->Streaming, Mip });
	}

	void StreamingSystem::UnpinTexture(HTexturePin Pin)
	{
		if (Pins.IsValid(Pin))
			Pins.Remove(Pin);
	}

	HTexturePin StreamingSystem::PinAllTextures(u32 Mip)
	{
		return Pins.Add(HTexturePinState{ HStreamedTexture{}, Mip });
	}

	StreamingSystem::HPinProgress StreamingSystem::GetPinProgress(HTexturePin Pin) const
	{
		HPinProgress Progress;
		const HTexturePinState* PinState = Pins.Get(Pin);
		if (PinState == nullptr)
			return Progress;

		// With the hard cap a pinned mip is read only while all pinned detail fits the budget: one
		// whose next mip does not fit will not get there (unless other pins go away).
		const u64  Budget   = (u64)std::max(0, CVar_TexturePoolMB.GetValue()) * MB;
		const bool bHardCap = CVar_TextureHardCap.GetValue();
		const u64  Required = bHardCap ? RequiredBytes() : 0;
		auto Count = [&](const HStreamedTextureState& State)
		{
			Progress.Textures++;
			if (State.ResidentMip <= std::min(PinState->Mip, State.TailMip))
				Progress.Resident++;
			else if (State.bFailed)
				Progress.Blocked++;
			else if (bHardCap && !State.Read.IsValid() && !State.bReadReady && Required + State.Layout.GetSize(State.ResidentMip - 1) > Budget)
				Progress.Blocked++;
		};
		if (Textures.IsValid(PinState->Texture))
			Count(**Textures.Get(PinState->Texture));
		else
			for (size_t i = 0; i < Textures.Size(); i++)
				Count(*Textures.Data()[i]);
		return Progress;
	}

	u64 StreamingSystem::ChainBytes(const HStreamedTextureState& State, u32 FirstMip) const
	{
		u64 Bytes = 0;
		for (u32 Mip = FirstMip; Mip < State.Layout.MipMaps; Mip++)
			Bytes += State.Layout.GetSize(Mip);
		return Bytes;
	}

	// The resident bytes that are pinned (with the tail): what only the hard cap may drop.
	u64 StreamingSystem::RequiredBytes() const
	{
		u64 Bytes = 0;
		for (size_t i = 0; i < Textures.Size(); i++)
		{
			const HStreamedTextureState* State = Textures.Data()[i];
			Bytes += ChainBytes(*State, std::max(State->ResidentMip, State->PinnedMip));
		}
		return Bytes;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// The frame

	void StreamingSystem::Update()
	{
		if (LastUpdateFrame == GFrameNumber)
			return;
		LastUpdateFrame = GFrameNumber;
		UpdateCount++;

		RunRetired(false);
		SetProfilingMemory(MemoryCounter_StreamingTextureUpload, 0);
		SetProfilingMemory(MemoryCounter_StreamingTextureDropped, 0);

		const u64  Budget   = (u64)std::max(0, CVar_TexturePoolMB.GetValue()) * MB;
		const bool bHardCap = CVar_TextureHardCap.GetValue();

		ReadFeedback();
		UpdateTargets();
		PollReads();
		const u64 FillLimit = CVar_TextureFill.GetValue() ? Budget / 100 * (u64)std::clamp(CVar_TextureFillPercent.GetValue(), 0, 100) : 0;
		UploadReadMips((u64)std::max(1, CVar_TextureUploadMB.GetValue()) * MB, Budget, bHardCap, FillLimit);
		DropMips((u64)std::max(1, CVar_TextureDropMB.GetValue()) * MB, Budget, bHardCap);
		RequestReads(Budget, bHardCap, FillLimit);
		RecordFeedbackCopy();
		SubmitUploads();
		UpdateStats(Budget);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Screen feedback

	void StreamingSystem::GetFeedbackFrame(u32& OutFrame, u32& OutEnabled) const
	{
		OutFrame   = (u32)GFrameNumber;
		OutEnabled = CVar_TextureFeedback.GetValue() && Textures.Size() > 0 ? 1u : 0u;
	}

	// The slot about to be recorded was submitted MaxFrames updates ago with the copy of that
	// frame's feedback: once its fence is signalled the values are in its readback buffer.
	void StreamingSystem::ReadFeedback()
	{
		const bool bWindowEnds = UpdateCount % (u64)std::max(1, CVar_TextureFeedbackWindow.GetValue()) == 0;
		const int  Bias = CVar_TextureFeedbackBias.GetValue();

		const u32* Values = nullptr;
		if (FeedbackPending[CurrentSlot])
		{
			Device->WaitForFence(Slots[CurrentSlot].Fence, UINT64_MAX);
			Values = FeedbackMapped[CurrentSlot];
			FeedbackPending[CurrentSlot] = false;
		}

		for (HStreamedTextureState* State : Textures)
		{
			const int Slot = Device->Resources ? Device->Resources->Slot(State->Texture->GPU) : GPUResources::InvalidSlot;
			const u32 Encoded = Values != nullptr && Slot >= 0 && Slot < GPUResources::MaxTextures ? Values[Slot] : 0;
			if (Encoded != 0)
			{
				// the mip the hardware picks: log2 of the texture's texels per pixel, at full size
				const float Log2Texels = (float)Encoded / 32.0f - 8.0f;
				const float Log2Size   = std::log2((float)std::max(State->Layout.Width, State->Layout.Height));
				const int   Mip        = (int)std::floor(Log2Size - Log2Texels) + Bias;
				const u32   Clamped    = (u32)std::clamp(Mip, 0, (int)State->TailMip);
				State->LastSeenUpdate = UpdateCount;
				State->WindowMip   = std::min(State->WindowMip, Clamped);
				State->FeedbackMip = std::min(State->FeedbackMip, Clamped); // finer at once
			}
			if (bWindowEnds)
			{
				// coarser only once a whole window has not needed it finer
				State->FeedbackMip = std::min(State->WindowMip, State->TailMip);
				State->WindowMip   = ~0u;
			}
		}
	}

	// After the frame's passes wrote it: copy the feedback to this slot's readback buffer and clear
	// it for the next frame, in this system's command buffer (submitted after the frame's work).
	void StreamingSystem::RecordFeedbackCopy()
	{
		HUploadSlot& Slot = BeginUploads(0);
		const VkCommandBuffer Cmd = Slot.CommandBuffer->_CmdBuf;
		const VkBuffer Feedback = static_cast<BufferVulkan*>(FeedbackBuffer)->_Buffer;
		const VkBuffer Readback = static_cast<BufferVulkan*>(FeedbackReadback[CurrentSlot])->_Buffer;
		const VkDeviceSize Bytes = (VkDeviceSize)GPUResources::MaxTextures * sizeof(u32);

		VkMemoryBarrier Barrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
		Barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
		Barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(Cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &Barrier, 0, nullptr, 0, nullptr);

		const VkBufferCopy Copy{ 0, 0, Bytes };
		vkCmdCopyBuffer(Cmd, Feedback, Readback, 1, &Copy);

		Barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		Barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(Cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &Barrier, 0, nullptr, 0, nullptr);
		vkCmdFillBuffer(Cmd, Feedback, 0, Bytes, 0);

		Barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		Barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
		vkCmdPipelineBarrier(Cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &Barrier, 0, nullptr, 0, nullptr);

		FeedbackPending[CurrentSlot] = true;
	}

	// Which bindless slots follow screen feedback: those materials sample in the passes that report.
	// The rest (UI, decals, sky) are read where nothing reports, and desire full detail.
	void StreamingSystem::UpdateMaterialTextures()
	{
		MaterialTextures.assign(GPUResources::MaxTextures, 0);
		if (Device->Resources == nullptr)
			return;

		const TStableSparseArray<GPUMaterialCompact>& Materials = Device->Resources->GetMaterialTable();
		auto Mark = [this](int Slot)
		{
			if (Slot >= 0 && Slot < GPUResources::MaxTextures)
				MaterialTextures[Slot] = 1;
		};
		for (size_t i = 0; i < Materials.Size(); i++)
		{
			const GPUMaterialCompact& Material = Materials.Data()[i];
			Mark(Material.AlbedoId);
			Mark(Material.NormalId);
			Mark(Material.OrmID);
			Mark(Material.EmissiveId);
			Mark(Material.AnisotropyId);
			Mark(Material.TransmissionColourId);
			Mark(Material.ThinFilmId);
			Mark(Material.CoatNormalId);
		}
	}

	void StreamingSystem::UpdateTargets()
	{
		const bool bFeedback = CVar_TextureFeedback.GetValue();
		if (bFeedback && (UpdateCount % 8 == 1 || MaterialTextures.empty()))
			UpdateMaterialTextures();

		for (HStreamedTextureState* State : Textures)
		{
			const int  Slot = Device->Resources ? Device->Resources->Slot(State->Texture->GPU) : GPUResources::InvalidSlot;
			const bool bMaterial = Slot >= 0 && Slot < (int)MaterialTextures.size() && MaterialTextures[Slot] == 1;
			State->DesiredMip = bFeedback && bMaterial ? State->FeedbackMip : 0;

			State->PinnedMip  = State->TailMip;
		}

		for (const HTexturePinState& Pin : Pins)
		{
			if (HStreamedTextureState** Entry = Textures.Get(Pin.Texture))
				(*Entry)->PinnedMip = std::min((*Entry)->PinnedMip, Pin.Mip);
			else if (!Textures.IsValid(Pin.Texture)) // PinAllTextures
				for (HStreamedTextureState* State : Textures)
					State->PinnedMip = std::min(State->PinnedMip, Pin.Mip);
		}

		const int DebugPinMip   = CVar_TextureDebugPinMip.GetValue();
		const int DebugPinEvery = std::max(1, CVar_TextureDebugPinEvery.GetValue());
		if (DebugPinMip >= 0)
		{
			for (size_t i = 0; i < Textures.Size(); i += DebugPinEvery)
			{
				HStreamedTextureState* State = Textures.Data()[i];
				State->PinnedMip = std::min(State->PinnedMip, (u32)DebugPinMip);
			}
		}

		for (HStreamedTextureState* State : Textures)
		{
			if (State->ResidentMip >= State->TargetMip())
				State->LastWantedUpdate = UpdateCount; // every resident mip is desired or pinned
		}
	}

	void StreamingSystem::PollReads()
	{
		AsyncIO& IO = AsyncIO::Get();
		for (HStreamedTextureState* State : Textures)
		{
			if (!State->Read.IsValid())
				continue;

			switch (IO.GetStatus(State->Read))
			{
			case EIOStatus::Done:
				IO.TakeBytes(State->Read, State->ReadBytes);
				State->Read = {};
				State->bReadReady = true;
				AddProfilingCount(Counter_StreamingMipsRead, 1);
				break;
			case EIOStatus::Failed:
			case EIOStatus::None:
				Log::Warning("Texture streaming: couldn't read %s (%s); it keeps its resident mips", State->Path.c_str(), IO.GetError(State->Read).c_str());
				IO.Cancel(State->Read);
				State->Read = {};
				State->bFailed = true;
				break;
			default:
				break;
			}
		}
	}

	// Whether the next mip to read is pinned detail (required) rather than desired detail.
	static bool IsNextMipPinned(const HStreamedTextureState* State)
	{
		return State->ResidentMip > State->PinnedMip;
	}

	// Whether the next mip to read is desired or pinned; otherwise it is fill.
	static bool IsNextMipWanted(const HStreamedTextureState* State)
	{
		return State->ResidentMip > State->TargetMip();
	}

	// Read first: pinned detail, then desired, the furthest from its target first, then the
	// blurriest; then fill, the lowest resident resolution first, then the most recently seen.
	static bool IsReadFirst(const HStreamedTextureState* A, const HStreamedTextureState* B)
	{
		const bool PinnedA = IsNextMipPinned(A);
		const bool PinnedB = IsNextMipPinned(B);
		if (PinnedA != PinnedB)
			return PinnedA;
		const bool WantedA = IsNextMipWanted(A);
		const bool WantedB = IsNextMipWanted(B);
		if (WantedA != WantedB)
			return WantedA;
		if (WantedA)
		{
			const u32 DeficitA = A->ResidentMip - A->TargetMip();
			const u32 DeficitB = B->ResidentMip - B->TargetMip();
			if (DeficitA != DeficitB)
				return DeficitA > DeficitB;
			return A->ResidentMip > B->ResidentMip;
		}
		const u32 SizeA = std::max(A->Layout.Width, A->Layout.Height) >> A->ResidentMip;
		const u32 SizeB = std::max(B->Layout.Width, B->Layout.Height) >> B->ResidentMip;
		if (SizeA != SizeB)
			return SizeA < SizeB;
		return A->LastSeenUpdate > B->LastSeenUpdate;
	}

	// Resident bytes nobody wants (finer than desired and pinned): a cache, free space for reads.
	static u64 UnwantedBytes(const HStreamedTextureState& State)
	{
		u64 Bytes = 0;
		for (u32 Mip = State.ResidentMip; Mip < State.TargetMip(); Mip++)
			Bytes += State.Layout.GetSize(Mip);
		return Bytes;
	}

	void StreamingSystem::UploadReadMips(u64 UploadBudget, u64 Budget, bool bHardCap, u64 FillLimit)
	{
		std::vector<HStreamedTextureState*> Ready;
		for (HStreamedTextureState* State : Textures)
		{
			if (!State->bReadReady)
				continue;
			const u32 Mip = State->ResidentMip - 1;
			const bool bStillWanted = IsNextMipWanted(State) || FillLimit > 0;
			if (!bStillWanted || State->ReadBytes.size() != State->Layout.GetSize(Mip))
			{
				// wanted no more since it was asked for, or the read came back short
				State->ReadBytes = {};
				State->bReadReady = false;
				continue;
			}
			Ready.push_back(State);
		}
		if (Ready.empty())
			return;
		std::sort(Ready.begin(), Ready.end(), IsReadFirst);

		// What still fits, as when it was read (the budget may have been lowered since): desired
		// detail within the budget, counting unwanted detail as free; pinned detail always, or with
		// the hard cap within the budget counting only pinned detail; fill within the fill limit,
		// counting everything.
		u64 Resident = ResidentBytes;
		u64 Used = ResidentBytes;
		for (const HStreamedTextureState* State : Textures)
			Used -= UnwantedBytes(*State);
		u64 Required = RequiredBytes();

		std::vector<HStreamedTextureState*> Uploads;
		u64 StagingBytes = 0;
		for (HStreamedTextureState* State : Ready)
		{
			const u64 Bytes = State->ReadBytes.size();
			const bool bPinned = IsNextMipPinned(State);
			const bool bFill   = !IsNextMipWanted(State);
			const bool bFits   = bFill ? Resident + Bytes <= FillLimit : bPinned ? (!bHardCap || Required + Bytes <= Budget) : Used + Bytes <= Budget;
			const bool bInFrame = Uploads.empty() || StagingBytes + AlignUp(Bytes, 16) <= UploadBudget;
			if (!bFits)
			{
				State->ReadBytes = {}; // read again once it fits
				State->bReadReady = false;
				continue;
			}
			if (!bInFrame)
				continue; // next frame

			Uploads.push_back(State);
			StagingBytes += AlignUp(Bytes, 16);
			Resident += Bytes;
			Used += bFill ? 0 : Bytes;
			Required += bPinned ? Bytes : 0;
		}
		if (Uploads.empty())
			return;

		BeginUploads(StagingBytes);
		u64 Uploaded = 0;
		for (HStreamedTextureState* State : Uploads)
		{
			if (ReplaceImage(*State, State->ResidentMip - 1, &State->ReadBytes))
			{
				Uploaded += State->ReadBytes.size();
				AddProfilingCount(Counter_StreamingMipsAdded, 1);
			}
			State->ReadBytes = {};
			State->bReadReady = false;
		}
		SetProfilingMemory(MemoryCounter_StreamingTextureUpload, Uploaded);
	}

	void StreamingSystem::DropMips(u64 DropBudget, u64 Budget, bool bHardCap)
	{
		if (ResidentBytes <= Budget)
			return; // under budget nothing is dropped: unwanted detail stays as a cache

		// In order: unwanted detail (fill, or no longer seen), least recently seen first; desired detail; with the hard cap,
		// pinned detail. Within the last two the largest resident mip goes first, so detail drops evenly.
		std::vector<HStreamedTextureState*> Unwanted, Desired, Pinned;
		for (HStreamedTextureState* State : Textures)
		{
			if (State->ResidentMip >= State->TailMip || State->Read.IsValid() || State->bReadReady)
				continue;
			if (State->ResidentMip < State->TargetMip())
				Unwanted.push_back(State);
			else if (State->ResidentMip < State->PinnedMip)
				Desired.push_back(State);
			else if (bHardCap)
				Pinned.push_back(State);
		}
		auto LargestFirst = [](const HStreamedTextureState* A, const HStreamedTextureState* B)
		{
			const u64 SizeA = A->Layout.GetSize(A->ResidentMip);
			const u64 SizeB = B->Layout.GetSize(B->ResidentMip);
			if (SizeA != SizeB)
				return SizeA > SizeB;
			return A->LastWantedUpdate < B->LastWantedUpdate;
		};
		std::sort(Unwanted.begin(), Unwanted.end(), [&](const HStreamedTextureState* A, const HStreamedTextureState* B)
		{
			if (A->LastSeenUpdate != B->LastSeenUpdate)
				return A->LastSeenUpdate < B->LastSeenUpdate;
			if (A->LastWantedUpdate != B->LastWantedUpdate)
				return A->LastWantedUpdate < B->LastWantedUpdate;
			return LargestFirst(A, B);
		});
		std::sort(Desired.begin(), Desired.end(), LargestFirst);
		std::sort(Pinned.begin(), Pinned.end(), LargestFirst);

		// the per-frame limit counts the images replaced (freed a few frames later); at least one
		u64 Replaced = 0;
		for (std::vector<HStreamedTextureState*>* List : { &Unwanted, &Desired, &Pinned })
		{
			for (HStreamedTextureState* State : *List)
			{
				const u64 OldBytes = ChainBytes(*State, State->ResidentMip);
				if (ResidentBytes <= Budget || (Replaced > 0 && Replaced + OldBytes > DropBudget))
				{
					SetProfilingMemory(MemoryCounter_StreamingTextureDropped, Replaced);
					return;
				}
				if (ReplaceImage(*State, State->ResidentMip + 1, nullptr))
				{
					Replaced += OldBytes;
					AddProfilingCount(Counter_StreamingMipsDropped, 1);
				}
			}
		}
		SetProfilingMemory(MemoryCounter_StreamingTextureDropped, Replaced);
	}

	void StreamingSystem::RequestReads(u64 Budget, bool bHardCap, u64 FillLimit)
	{
		const u32 MaxReads     = (u32)std::max(1, CVar_TextureMaxReads.GetValue());
		const u32 MaxFillReads = std::max(1u, MaxReads / 4); // so fill never fills the IO queue

		// what the reads in flight will add, and the space they can use (see UploadReadMips)
		u32 Pending = 0;
		u32 PendingFill = 0;
		u64 Resident = ResidentBytes;
		u64 Used = ResidentBytes;
		u64 Required = RequiredBytes();
		std::vector<HStreamedTextureState*> Candidates, Fill;
		for (HStreamedTextureState* State : Textures)
		{
			Used -= UnwantedBytes(*State);
			if (State->Read.IsValid() || State->bReadReady)
			{
				const u64 Bytes = State->Layout.GetSize(State->ResidentMip - 1);
				const bool bFill = !IsNextMipWanted(State);
				Pending++;
				PendingFill += bFill ? 1 : 0;
				Resident += Bytes;
				Used += bFill ? 0 : Bytes;
				Required += IsNextMipPinned(State) ? Bytes : 0;
			}
			else if (!State->bFailed && IsNextMipWanted(State))
			{
				Candidates.push_back(State);
			}
			else if (!State->bFailed && FillLimit > 0 && State->ResidentMip > 0)
			{
				Fill.push_back(State);
			}
		}
		std::sort(Candidates.begin(), Candidates.end(), IsReadFirst);

		auto Request = [&](HStreamedTextureState* State, u32 Mip, u64 Bytes)
		{
			State->Read = AsyncIO::Get().Request(State->Path, EIOPriority::Background, State->PixelsOffset + State->Layout.GetOffset(0, Mip), Bytes);
			Pending++;
			Resident += Bytes;
		};

		bool bWantedWaiting = false;
		for (HStreamedTextureState* State : Candidates)
		{
			const u32 Mip = State->ResidentMip - 1;
			const u64 Bytes = State->Layout.GetSize(Mip);
			const bool bPinned = IsNextMipPinned(State);
			const bool bFits = bPinned ? (!bHardCap || Required + Bytes <= Budget) : Used + Bytes <= Budget;
			if (!bFits)
				continue; // a smaller mip further down may still fit
			if (Pending >= MaxReads)
			{
				bWantedWaiting = true;
				break;
			}

			Request(State, Mip, Bytes);
			Used += Bytes;
			Required += bPinned ? Bytes : 0;
		}

		// Fill: only into free space below the fill limit, and only while nothing wanted waits
		if (bWantedWaiting || Fill.empty() || Resident >= FillLimit)
			return;
		std::sort(Fill.begin(), Fill.end(), IsReadFirst);
		for (HStreamedTextureState* State : Fill)
		{
			if (Pending >= MaxReads || PendingFill >= MaxFillReads)
				break;
			const u32 Mip = State->ResidentMip - 1;
			const u64 Bytes = State->Layout.GetSize(Mip);
			if (Resident + Bytes > FillLimit)
				continue;
			Request(State, Mip, Bytes);
			PendingFill++;
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Images

	// Gives the texture an image of mips NewFirstMip.. of its full chain: the mips it shares with the
	// resident ones are copied on the GPU, the one new mip (when adding) comes from NewMipBytes.
	bool StreamingSystem::ReplaceImage(HStreamedTextureState& State, u32 NewFirstMip, const std::vector<u8>* NewMipBytes)
	{
		Texture2* Texture = State.Texture;
		const Image& Layout = State.Layout;
		const u32 OldFirstMip = State.ResidentMip;
		const u32 SharedFirst = std::max(OldFirstMip, NewFirstMip);

		TextureDesc2 Desc = Texture->GetDesc();
		Desc.Width  = std::max(1u, Layout.Width >> NewFirstMip);
		Desc.Height = std::max(1u, Layout.Height >> NewFirstMip);
		Desc.Mips   = Layout.MipMaps - NewFirstMip;
		Texture2* NewImage = Device->CreateTexture(Desc);
		if (NewImage == nullptr)
			return false;
		Device->SetDebugName(NewImage, std::filesystem::path(State.Path).filename().string().c_str());

		HUploadSlot& Slot = BeginUploads(0);
		CommandBufferVulkan* Cmd = Slot.CommandBuffer;
		Cmd->TransitionImageLayout(NewImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		Cmd->TransitionImageLayout(Texture, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

		TextureViewDesc SrcRange;
		SrcRange.BaseMip  = SharedFirst - OldFirstMip;
		SrcRange.MipCount = Layout.MipMaps - SharedFirst;
		TextureViewDesc DstRange;
		DstRange.BaseMip  = SharedFirst - NewFirstMip;
		DstRange.MipCount = SrcRange.MipCount;
		const iVector3 SharedSize((int)std::max(1u, Layout.Width >> SharedFirst), (int)std::max(1u, Layout.Height >> SharedFirst), 1);
		Cmd->CopyImage(Texture, NewImage, iVector3(0), iVector3(0), SharedSize, SrcRange, DstRange);

		if (NewMipBytes != nullptr)
		{
			const u64 Bytes = NewMipBytes->size();
			COLUMBUS_ASSERT(Slot.StagingUsed + Bytes <= Slot.StagingSize);
			memcpy(Slot.StagingMapped + Slot.StagingUsed, NewMipBytes->data(), (size_t)Bytes);
			Cmd->CopyBufferToImageMip(Slot.Staging, Slot.StagingUsed, NewImage, 0);
			Slot.StagingUsed += AlignUp(Bytes, 16);
		}

		Cmd->TransitionImageLayout(NewImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		Cmd->TransitionImageLayout(Texture, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

		// the texture takes the new image; the old one leaves in NewImage once the GPU is done with it
		const u64 OldImageSize = Texture->GetSize();
		Device->SwapTextureImages(Texture, NewImage);
		RemoveProfilingMemory(MemoryCounter_SceneTextures, OldImageSize);
		AddProfilingMemory(MemoryCounter_SceneTextures, Texture->GetSize());

		const u64 OldBytes = ChainBytes(State, OldFirstMip);
		const u64 NewBytes = ChainBytes(State, NewFirstMip);
		RetireImage(NewImage, OldBytes);
		ResidentBytes = ResidentBytes - OldBytes + NewBytes;
		State.ResidentMip = NewFirstMip;

		if (Device->Resources)
			Device->Resources->RefreshTexture(Texture->GPU);
		return true;
	}

	StreamingSystem::HUploadSlot& StreamingSystem::BeginUploads(u64 StagingBytes)
	{
		HUploadSlot& Slot = Slots[CurrentSlot];
		if (!Slot.bRecording)
		{
			// this slot's last submission, MaxFramesInFlight updates ago, is done before reuse
			Device->WaitForFence(Slot.Fence, UINT64_MAX);
			Device->ResetFence(Slot.Fence);
			Slot.StagingUsed = 0;

			if (StagingBytes > Slot.StagingSize)
			{
				if (Slot.Staging)
				{
					Device->UnmapBuffer(Slot.Staging);
					Device->DestroyBuffer(Slot.Staging);
				}
				BufferDesc Desc;
				Desc.HostVisible = true;
				Desc.Size = std::max<u64>(AlignUp(StagingBytes, MB), 4 * MB);
				Slot.Staging = Device->CreateBuffer(Desc, nullptr);
				Slot.StagingMapped = (u8*)Device->MapBuffer(Slot.Staging);
				Slot.StagingSize = Desc.Size;
				Device->SetDebugName(Slot.Staging, "TextureStreamingStaging");
			}

			Slot.CommandBuffer->Reset();
			Slot.CommandBuffer->Begin();
			Slot.CommandBuffer->BeginDebugMarker("Texture Streaming");
			Slot.bRecording = true;
		}
		COLUMBUS_ASSERT(Slot.StagingUsed + StagingBytes <= Slot.StagingSize); // staging is sized by the first call of the update
		return Slot;
	}

	void StreamingSystem::SubmitUploads()
	{
		HUploadSlot& Slot = Slots[CurrentSlot];
		if (!Slot.bRecording)
			return;

		Slot.CommandBuffer->EndDebugMarker();
		Slot.CommandBuffer->End();
		Device->Submit(Slot.CommandBuffer, Slot.Fence, 0, nullptr, 0, nullptr);
		Slot.bRecording = false;
		CurrentSlot = (CurrentSlot + 1) % (int)std::size(Slots);
	}

	void StreamingSystem::RetireImage(Texture2* Texture, u64 Bytes)
	{
		Retired.push_back({ Texture, UpdateCount, Bytes });
		RetiredBytes += Bytes;
	}

	// A replaced image is read by the frames already submitted, by the descriptor set copies until
	// each is rewritten at its frame's start, and by the copy that replaced it: all of that is done
	// MaxFramesInFlight + 1 frames later, and every upload slot's fence then covers the copy.
	void StreamingSystem::RunRetired(bool bAll)
	{
		if (Retired.empty())
			return;

		bool bWaited = false;
		size_t Kept = 0;
		for (size_t i = 0; i < Retired.size(); i++)
		{
			HRetiredImage& Entry = Retired[i];
			if (bAll || UpdateCount - Entry.Frame > (u64)MaxFramesInFlight + 1)
			{
				if (!bWaited)
				{
					for (HUploadSlot& Slot : Slots)
						if (!Slot.bRecording)
							Device->WaitForFence(Slot.Fence, UINT64_MAX);
					bWaited = true;
				}
				Device->DestroyTexture(Entry.Texture);
				delete Entry.Texture;
				RetiredBytes -= Entry.Bytes;
			}
			else
			{
				Retired[Kept++] = Entry;
			}
		}
		Retired.resize(Kept);
	}

	void StreamingSystem::ReleaseRetiredImages()
	{
		RunRetired(true);
	}

	void StreamingSystem::UpdateStats(u64 Budget)
	{
		Stats = HTextureStats();
		Stats.Textures        = Textures.Size();
		Stats.ResidentBytes   = ResidentBytes;
		Stats.RetiredBytes    = RetiredBytes;
		Stats.BudgetBytes     = Budget;
		Stats.OverBudgetBytes = ResidentBytes > Budget ? ResidentBytes - Budget : 0;
		for (HStreamedTextureState* State : Textures)
		{
			Stats.DesiredBytes += ChainBytes(*State, State->TargetMip());
			Stats.PinnedBytes  += ChainBytes(*State, State->PinnedMip);
			Stats.Pinned       += State->PinnedMip < State->TailMip ? 1 : 0;
			Stats.PendingReads += (State->Read.IsValid() || State->bReadReady) ? 1 : 0;
			Stats.AtTarget     += State->ResidentMip <= State->TargetMip() ? 1 : 0; // fill may go finer
			Stats.OnScreen     += State->FeedbackMip < State->TailMip ? 1 : 0;
			Stats.CachedBytes  += UnwantedBytes(*State);
		}

		SetProfilingMemory(MemoryCounter_StreamingTexturePool, Stats.ResidentBytes);
		SetProfilingMemory(MemoryCounter_StreamingTextureBudget, Stats.BudgetBytes);
		SetProfilingMemory(MemoryCounter_StreamingTextureOver, Stats.OverBudgetBytes);
		SetProfilingMemory(MemoryCounter_StreamingTextureDesired, Stats.DesiredBytes);
		SetProfilingMemory(MemoryCounter_StreamingTexturePinned, Stats.PinnedBytes);
		SetProfilingMemory(MemoryCounter_StreamingTextureRetired, Stats.RetiredBytes);
		SetProfilingCount(Counter_StreamingTextures, Stats.Textures);
		SetProfilingCount(Counter_StreamingTexturesPinned, Stats.Pinned);
		SetProfilingCount(Counter_StreamingTexturesAtTarget, Stats.AtTarget);
		SetProfilingCount(Counter_StreamingTexturesOnScreen, Stats.OnScreen);
		SetProfilingMemory(MemoryCounter_StreamingTextureCached, Stats.CachedBytes);
		SetProfilingCount(Counter_StreamingReadsPending, Stats.PendingReads);
	}

}

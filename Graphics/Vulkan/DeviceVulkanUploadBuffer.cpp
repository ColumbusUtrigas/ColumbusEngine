#include "DeviceVulkan.h"
#include "Profiling/Profiling.h"
#include "Counters.h"

#include <algorithm>

IMPLEMENT_MEMORY_PROFILING_COUNTER("Upload Staging", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, MemoryCounter_Vulkan_UploadStaging);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Uploaded", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, MemoryCounter_Vulkan_Uploaded);

IMPLEMENT_COUNTING_PROFILING_COUNTER("Uploads", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_Uploads, true);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Upload Batches", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_UploadBatches, true);

namespace Columbus
{

	void HUploadQueue::Init(DeviceVulkan* InDevice)
	{
		Device = InDevice;
		for (int i = 0; i < KeptChunks; i++)
			CreateChunk(ChunkSize);
	}

	void HUploadQueue::Shutdown()
	{
		WaitIdle();
		while (!Chunks.empty())
			DestroyChunk(Chunks.size() - 1);
		for (std::unique_ptr<HBatch>& Batch : FreeBatches)
		{
			delete Batch->CommandBuffer;
			if (Batch->Queries != VK_NULL_HANDLE)
				vkDestroyQueryPool(Device->_Device, Batch->Queries, nullptr);
		}
		FreeBatches.clear();
		Device->DestroyBuffer(Scratch);
		Scratch = nullptr;
		Device  = nullptr;
	}

	void HUploadQueue::BeginFrame()
	{
		SetProfilingMemory(MemoryCounter_Vulkan_Uploaded, 0);

		// the frame MaxFramesInFlight ago
		Frame++;
		u64& FrameBatch = FrameBatches[Frame % MaxFramesInFlight];
		Wait(FrameBatch);
		FrameBatch = Submitted;
		Poll();

		// memory a burst needed
		for (size_t i = Chunks.size(); i-- > 0 && Chunks.size() > KeptChunks;)
		{
			if (Chunks[i]->LastBatch <= Completed && Frame - Chunks[i]->LastFrame > IdleFrames)
				DestroyChunk(i);
		}
		if (Scratch != nullptr && ScratchBatch <= Completed && Frame - ScratchFrame > IdleFrames)
		{
			Device->DestroyBuffer(Scratch);
			Scratch = nullptr;
		}
	}

	// ---- Staging memory

	HUploadQueue::HChunk& HUploadQueue::CreateChunk(u64 Size)
	{
		HChunk& Chunk = *Chunks.emplace_back(std::make_unique<HChunk>());
		BufferDesc Desc(Size, BufferType::Array, true);
		Desc.HostVisible = true;
		Desc.Alignment   = 256;
		Chunk.Staging = Device->CreateBuffer(Desc, nullptr);
		Chunk.Mapped  = (u8*)Device->MapBuffer(Chunk.Staging);
		Chunk.Address = Device->GetBufferDeviceAddress(Chunk.Staging);
		Chunk.Size    = Size;
		Device->SetDebugName(Chunk.Staging, "UploadStaging");
		AddProfilingMemory(MemoryCounter_Vulkan_UploadStaging, Size);
		StagingSize += Size;
		return Chunk;
	}

	void HUploadQueue::DestroyChunk(size_t Index)
	{
		HChunk& Chunk = *Chunks[Index];
		RemoveProfilingMemory(MemoryCounter_Vulkan_UploadStaging, Chunk.Size);
		StagingSize -= Chunk.Size;
		Device->UnmapBuffer(Chunk.Staging);
		Device->DestroyBuffer(Chunk.Staging);
		Chunks.erase(Chunks.begin() + Index);
	}

	HUploadQueue::HChunk& HUploadQueue::FindChunk(u64 Size, u64 Alignment)
	{
		while (true)
		{
			Poll();
			HChunk* Unused = nullptr;
			for (std::unique_ptr<HChunk>& Chunk : Chunks)
			{
				// partly used ones first: the others can go when idle
				if (Chunk->LastBatch <= Completed)
					Chunk->Used = 0;
				if (AlignUp(Chunk->Used, Alignment) + Size > Chunk->Size || (Chunk->Size > ChunkSize && Size <= ChunkSize))
					continue;
				if (Chunk->Used > 0)
					return *Chunk;
				if (Unused == nullptr)
					Unused = Chunk.get();
			}
			if (Unused != nullptr)
				return *Unused;

			// within the limit, unless the open batch alone is over it
			const u64 Wanted = std::max(Size, ChunkSize);
			for (size_t i = Chunks.size(); i-- > 0 && StagingSize + Wanted > MaxStaging;)
			{
				if (Chunks[i]->Used == 0 && Chunks[i]->Size != ChunkSize)
					DestroyChunk(i);
			}
			if (StagingSize + Wanted <= MaxStaging || InFlight.empty())
				return CreateChunk(Wanted);
			Wait(InFlight.front()->Id);
		}
	}

	HUploadQueue::HStaging HUploadQueue::Stage(u64 Size, u64 Alignment)
	{
		// a full batch: let the GPU start on it
		if (Current != nullptr && Current->Staged > 0 && Current->Staged + Size > ChunkSize)
			Flush();

		HBatch& Batch = Open();
		HChunk& Chunk = FindChunk(Size, Alignment);
		const u64 Offset = AlignUp(Chunk.Used, Alignment);
		Chunk.Used      = Offset + Size;
		Chunk.LastBatch = Batch.Id;
		Chunk.LastFrame = Frame;
		Batch.Staged   += Size;

		AddProfilingMemory(MemoryCounter_Vulkan_Uploaded, Size);
		AddProfilingCount(CountingCounter_Vulkan_Uploads, 1);
		return { Chunk.Staging, Offset, Chunk.Address + Offset, Chunk.Mapped + Offset };
	}

	// ---- What is recorded

	void* HUploadQueue::MapBuffer(Buffer* Dst, u64 DstOffset, u64 Size)
	{
		COLUMBUS_ASSERT(Size > 0);
		const HStaging Staging = Stage(Size, 16);
		HBatch& Batch = *Current;
		const VkBuffer Target = static_cast<BufferVulkan*>(Dst)->_Buffer;

		// over what this batch has written: in order
		auto [Written, bNew] = Batch.Written.try_emplace(Target, DstOffset, DstOffset + Size);
		if (!bNew)
		{
			auto& [First, Last] = Written->second;
			if (DstOffset < Last && First < DstOffset + Size)
			{
				Barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
				Batch.Written.clear();
				Batch.Written.try_emplace(Target, DstOffset, DstOffset + Size);
			}
			else
			{
				First = std::min(First, DstOffset);
				Last  = std::max(Last, DstOffset + Size);
			}
		}

		Batch.CommandBuffer->CopyBuffer(Staging.Memory, Dst, Staging.Offset, DstOffset, Size);
		Use(Target);
		return Staging.Mapped;
	}

	void HUploadQueue::UploadBuffer(Buffer* Dst, u64 DstOffset, const void* Data, u64 Size)
	{
		if (Size > 0)
			memcpy(MapBuffer(Dst, DstOffset, Size), Data, Size);
	}

	CommandBufferVulkan* HUploadQueue::GetCommandBuffer()
	{
		return Open().CommandBuffer;
	}

	void HUploadQueue::BuildBLAS(AccelerationStructureVulkan* Structure, const VkAccelerationStructureBuildGeometryInfoKHR& Info, const VkAccelerationStructureGeometryKHR& Geometry, u32 Primitives, u64 ScratchSize)
	{
		HBatch& Batch = Open();
		Use(Structure->_Handle);
		Batch.Builds.push_back({ Structure, Info, Geometry, Primitives, ScratchSize });
	}

	void HUploadQueue::Barrier(VkPipelineStageFlags SrcStages, VkAccessFlags SrcAccess, VkPipelineStageFlags DstStages, VkAccessFlags DstAccess)
	{
		VkMemoryBarrier MemoryBarrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
		MemoryBarrier.srcAccessMask = SrcAccess;
		MemoryBarrier.dstAccessMask = DstAccess;
		vkCmdPipelineBarrier(Current->CommandBuffer->_CmdBuf, SrcStages, DstStages, 0, 1, &MemoryBarrier, 0, nullptr, 0, nullptr);
	}

	void HUploadQueue::RecordBuilds(HBatch& Batch)
	{
		PROFILE_SCOPE("Record BLAS builds", Geometry);
		PROFILE_TEXT("%zu", Batch.Builds.size());
		constexpr u64 Alignment = 256; // the most a device can ask for
		const VkCommandBuffer Cmd = Batch.CommandBuffer->_CmdBuf;

		u64 Largest = 0;
		for (const HBuild& Build : Batch.Builds)
			Largest = std::max(Largest, AlignUp(Build.ScratchSize, Alignment));
		if (Scratch == nullptr || Scratch->GetDesc().Size < Largest)
		{
			Wait(ScratchBatch); // batches before may still build in it
			Device->DestroyBuffer(Scratch);
			BufferDesc Desc(std::max(Largest, MinScratch), BufferType::UAV, true);
			Desc.Alignment = Alignment;
			Scratch = Device->CreateBuffer(Desc, nullptr);
			Device->SetDebugName(Scratch, "BLASBuildScratch");
		}
		ScratchBatch = Batch.Id;
		ScratchFrame = Frame;

		std::vector<VkAccelerationStructureBuildGeometryInfoKHR>     Infos;
		std::vector<VkAccelerationStructureBuildRangeInfoKHR>        Ranges(Batch.Builds.size());
		std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> RangePointers;
		std::vector<VkAccelerationStructureKHR>                      Compactable;

		for (size_t First = 0; First < Batch.Builds.size();)
		{
			// as many as the scratch memory holds, side by side
			Infos.clear();
			RangePointers.clear();
			size_t Next = First;
			for (u64 Used = 0; Next < Batch.Builds.size(); Next++)
			{
				HBuild& Build = Batch.Builds[Next];
				if (Used + Build.ScratchSize > Scratch->GetDesc().Size)
					break;

				Build.Info.pGeometries               = &Build.Geometry;
				Build.Info.scratchData.deviceAddress = Scratch->GetDeviceAddress() + Used;
				Used += AlignUp(Build.ScratchSize, Alignment);
				Ranges[Next].primitiveCount = Build.Primitives;
				Infos.push_back(Build.Info);
				RangePointers.push_back(&Ranges[Next]);

				if (Build.Info.flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR)
				{
					Compactable.push_back(Build.Structure->_Handle);
					Batch.Compactable.push_back(Build.Structure);
				}
			}

			// after the copies, and after the builds that used the scratch memory before (earlier batches too)
			Barrier(VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
				VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
				VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
				VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
			Device->VkFunctions.vkCmdBuildAccelerationStructures(Cmd, (u32)Infos.size(), Infos.data(), RangePointers.data());
			First = Next;
		}
		Batch.Builds.clear();

		// the size each really needs, read in Reclaim
		if (Compactable.empty())
			return;
		const u32 Count = (u32)Compactable.size();
		if (Batch.QueryCapacity < Count)
		{
			if (Batch.Queries != VK_NULL_HANDLE)
				vkDestroyQueryPool(Device->_Device, Batch.Queries, nullptr);
			Batch.QueryCapacity = std::max(Count, 256u);
			VkQueryPoolCreateInfo Info{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
			Info.queryType  = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
			Info.queryCount = Batch.QueryCapacity;
			VK_CHECK(vkCreateQueryPool(Device->_Device, &Info, nullptr, &Batch.Queries));
		}
		Barrier(VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
			VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
		vkCmdResetQueryPool(Cmd, Batch.Queries, 0, Count);
		Device->VkFunctions.vkCmdWriteAccelerationStructuresProperties(Cmd, Count, Compactable.data(),
			VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, Batch.Queries, 0);
	}

	// ---- Batches

	HUploadQueue::HBatch& HUploadQueue::Open()
	{
		if (Current != nullptr)
			return *Current;

		Poll();
		if (FreeBatches.empty())
		{
			auto Batch = std::make_unique<HBatch>();
			Batch->CommandBuffer = Device->CreateCommandBuffer();
			Batch->CommandBuffer->Trace = &Device->UploadTrace;
			Batch->Fence         = Device->CreateFence(false);
			Device->SetDebugName(Batch->CommandBuffer, "Uploads");
			FreeBatches.push_back(std::move(Batch));
		}
		Current = std::move(FreeBatches.back());
		FreeBatches.pop_back();

		Current->Id = Submitted + 1;
		Current->CommandBuffer->Reset();
		Current->CommandBuffer->Begin();
		Current->CommandBuffer->BeginDebugMarker("Uploads", EProfileColour::Streaming);
		// frames before may still read what is overwritten
		Barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
		return *Current;
	}

	void HUploadQueue::Flush()
	{
		if (Current == nullptr)
			return;

		PROFILE_SCOPE("Submit uploads", Streaming);
		if (!Current->Builds.empty())
			RecordBuilds(*Current);

		const bool bRayTracing = Device->SupportsRayTracing(); // builds and compaction copies
		Barrier(VK_PIPELINE_STAGE_TRANSFER_BIT | (bRayTracing ? VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR : 0),
			VK_ACCESS_TRANSFER_WRITE_BIT | (bRayTracing ? VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR : 0),
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
		Current->CommandBuffer->EndDebugMarker();
		Current->CommandBuffer->End();

		HBatch& Batch = *InFlight.emplace_back(std::move(Current)); // none is open now: Submit flushes
		Submitted = Batch.Id;
		Device->Submit(Batch.CommandBuffer, Batch.Fence, 0, nullptr, 0, nullptr);
		AddProfilingCount(CountingCounter_Vulkan_UploadBatches, 1);
	}

	// The oldest batch is done
	void HUploadQueue::Reclaim()
	{
		std::unique_ptr<HBatch> Batch = std::move(InFlight.front());
		InFlight.pop_front();
		Completed = Batch->Id;

		if (!Batch->Compactable.empty())
		{
			std::vector<u64> Sizes(Batch->Compactable.size(), 0);
			if (vkGetQueryPoolResults(Device->_Device, Batch->Queries, 0, (u32)Sizes.size(), Sizes.size() * sizeof(u64), Sizes.data(), sizeof(u64), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
				Sizes.assign(Sizes.size(), ~0ull); // stay as they are
			for (size_t i = 0; i < Sizes.size(); i++)
				Batch->Compactable[i]->_CompactedSize = Sizes[i];
			Batch->Compactable.clear();
		}

		Device->ResetFence(Batch->Fence);
		Batch->Objects.clear();
		Batch->Written.clear();
		Batch->Staged = 0;
		FreeBatches.push_back(std::move(Batch));
	}

	void HUploadQueue::Poll()
	{
		while (!InFlight.empty() && vkGetFenceStatus(Device->_Device, InFlight.front()->Fence->_Fence) == VK_SUCCESS)
			Reclaim();
	}

	void HUploadQueue::Wait(u64 Batch)
	{
		if (Current != nullptr && Current->Id <= Batch)
			Flush();
		while (Completed < Batch && !InFlight.empty())
		{
			PROFILE_SCOPE("Wait for uploads", Wait);
			Device->WaitForFence(InFlight.front()->Fence, UINT64_MAX);
			Reclaim();
		}
	}

	void HUploadQueue::WaitIdle()
	{
		Flush();
		Wait(Submitted);
	}

	void HUploadQueue::WaitForObject(u64 Object)
	{
		if (Current != nullptr && Current->Objects.contains(Object))
			return Wait(Current->Id);
		for (size_t i = InFlight.size(); i-- > 0;)
		{
			if (InFlight[i]->Objects.contains(Object))
				return Wait(InFlight[i]->Id);
		}
	}

}

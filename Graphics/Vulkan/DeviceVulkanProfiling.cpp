#include "DeviceVulkan.h"

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#ifdef TRACY_ENABLE
	#define TRACY_VK_USE_SYMBOL_TABLE // vulkan-1 has no extension functions to link
	#include <tracy/TracyVulkan.hpp>
#endif

namespace Columbus
{

	void GPUProfilerVulkan::Init()
	{
		for (int i = 0; i < MaxFramesInFlight; i++)
		{
			QueryPoolDesc Desc {
				.Type = QueryPoolType::Timestamp,
				.Count = TimestampQueryCount
			};

			Pools[i] = Device->CreateQueryPool(Desc);
		}
	}

	void GPUProfilerVulkan::Shutdown()
	{
		for (int i = 0; i < MaxFramesInFlight; i++)
		{
			Device->DestroyQueryPool(Pools[i]);
		}
	}

	void GPUProfilerVulkan::BeginFrame()
	{
		// Device->ResetQueryPool(Pools[CurrentFrame], 0, TimestampQueryCount);
		CurrentTimestampQuery[CurrentFrame] = 0;
		CurrentMeasurement[CurrentFrame] = 0;
		WasReset = false;
	}

	void GPUProfilerVulkan::EndFrame()
	{
		int LastFrame = (CurrentFrame + MaxFramesInFlight - 1) % MaxFramesInFlight;
		CurrentFrame++;
		CurrentFrame %= MaxFramesInFlight;

		for (const auto& Sample : ReadFrameTimings(LastFrame))
			Sample.Counter->Time += Sample.Milliseconds;
	}

	std::vector<GPUProfilerVulkan::CounterTiming> GPUProfilerVulkan::ReadFrameTimings(int FrameIndex) const
	{
		COLUMBUS_ASSERT(FrameIndex >= 0 && FrameIndex < MaxFramesInFlight);
		std::vector<CounterTiming> Result;
		const int QueryCount = CurrentTimestampQuery[FrameIndex].load();
		if (QueryCount == 0) return Result;
		u64 Data[TimestampQueryCount];
		Device->ReadQueryPoolTimestamps(Pools[FrameIndex], 0, QueryCount, Data, sizeof(Data));
		for (int i = 0; i < CurrentMeasurement[FrameIndex]; ++i)
		{
			const Measurement& Sample = Measurements[FrameIndex][i];
			const double Nanoseconds = double(Data[Sample.EndTimestampId] - Data[Sample.StartTimestampId]) * Device->_DeviceProperties.properties.limits.timestampPeriod;
			Result.push_back({Sample.Counter, Nanoseconds / 1000000.0});
		}
		return Result;
	}

	void GPUProfilerVulkan::Reset(CommandBufferVulkan* CommandBuffer)
	{
		if (!WasReset)
		{
			CommandBuffer->ResetQueryPool(Pools[CurrentFrame], 0, TimestampQueryCount);
		}
		WasReset = true;
	}

	void GPUProfilerVulkan::BeginProfileCounter(ProfileMarkerGPU& Scoped, CommandBufferVulkan* CommandBuffer)
	{
		Scoped.Id = CurrentMeasurement[CurrentFrame]++;
		Measurement& Sample = Measurements[CurrentFrame][Scoped.Id];
		Sample.Counter = Scoped.Counter;

		Sample.StartTimestampId = CurrentTimestampQuery[CurrentFrame]++;
		COLUMBUS_ASSERT(Sample.StartTimestampId < TimestampQueryCount);
		CommandBuffer->WriteTimestamp(Pools[CurrentFrame], Sample.StartTimestampId);
	}

	void GPUProfilerVulkan::EndProfileConter(ProfileMarkerGPU& Scoped, CommandBufferVulkan* CommandBuffer)
	{
		Measurement& Sample = Measurements[CurrentFrame][Scoped.Id];

		Sample.EndTimestampId = CurrentTimestampQuery[CurrentFrame]++;
		COLUMBUS_ASSERT(Sample.EndTimestampId < TimestampQueryCount);
		CommandBuffer->WriteTimestamp(Pools[CurrentFrame], Sample.EndTimestampId);
	}

	ProfileMarkerScopedGPU::ProfileMarkerScopedGPU(ProfileCounterGPU* Counter, GPUProfilerVulkan* Profiler, CommandBufferVulkan* CommandBuffer) :
		ProfileMarkerGPU(Counter), Profiler(Profiler), CommandBuffer(CommandBuffer)
	{
		Profiler->BeginProfileCounter(*this, CommandBuffer);
	}

	ProfileMarkerScopedGPU::~ProfileMarkerScopedGPU()
	{
		Profiler->EndProfileConter(*this, CommandBuffer);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Tracy

#ifdef TRACY_ENABLE
	// Tracy takes a colour only with a source location that stays: one per name and colour, never
	// freed, as its thread may still read them while the program ends.
	static const tracy::SourceLocationData* GetScopeSource(const char* Name, EProfileColour Colour)
	{
		struct HSource
		{
			std::string Name;
			tracy::SourceLocationData Data;
		};
		static std::mutex Mutex;
		static auto& Sources = *new std::unordered_map<std::string, std::unique_ptr<HSource>>();

		std::lock_guard Lock(Mutex);
		std::unique_ptr<HSource>& Source = Sources[std::string(Name) + '#' + std::to_string((u32)Colour)];
		if (Source == nullptr)
		{
			Source = std::make_unique<HSource>();
			Source->Name = Name;
			Source->Data = { Source->Name.c_str(), "", __FILE__, (uint32_t)__LINE__, (uint32_t)Colour };
		}
		return &Source->Data;
	}

	void HGPUTrace::Init(const char* Name, VkInstance Instance, VkPhysicalDevice PhysicalDevice, VkDevice Device)
	{
		tracy::VkCtx* Ctx = TracyVkContextHostCalibrated(Instance, PhysicalDevice, Device, vkGetInstanceProcAddr, vkGetDeviceProcAddr);
		TracyVkContextName(Ctx, Name, (uint16_t)strlen(Name));
		Context = Ctx;
	}

	void HGPUTrace::Shutdown()
	{
		if (Context != nullptr)
			TracyVkDestroy((tracy::VkCtx*)Context);
		Context = nullptr;
	}

	void HGPUTrace::BeginFrame()
	{
		if (Context == nullptr)
			return;

		// Without a viewer, this resets every query: wait until no frame in flight writes them
		FramesDisconnected = IsProfilerConnected() ? 0 : FramesDisconnected + 1;
		if (FramesDisconnected == 0 || FramesDisconnected > MaxFramesInFlight)
			static_cast<tracy::VkCtx*>(Context)->Collect(VK_NULL_HANDLE);
	}

	void HGPUTrace::BeginScope(CommandBufferVulkan& CommandBuffer, const char* Name, EProfileColour Colour)
	{
		// Also when connecting between a marker's begin and end: the two stay paired
		if (Context == nullptr || (CommandBuffer.TraceScopes.empty() && !IsProfilerConnected()))
			return;
		CommandBuffer.TraceScopes.push_back(new tracy::VkCtxScope((tracy::VkCtx*)Context, GetScopeSource(Name, Colour), CommandBuffer._CmdBuf, true));
	}

	void HGPUTrace::EndScope(CommandBufferVulkan& CommandBuffer)
	{
		delete (tracy::VkCtxScope*)CommandBuffer.TraceScopes.back();
		CommandBuffer.TraceScopes.pop_back();
	}
#else
	void HGPUTrace::Init(const char*, VkInstance, VkPhysicalDevice, VkDevice) {}
	void HGPUTrace::Shutdown() {}
	void HGPUTrace::BeginFrame() {}
	void HGPUTrace::BeginScope(CommandBufferVulkan&, const char*, EProfileColour) {}
	void HGPUTrace::EndScope(CommandBufferVulkan&) {}
#endif

}

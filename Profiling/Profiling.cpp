#include <Profiling/Profiling.h>
#include <Math/MathUtil.h>
#include <Core/Platform.h>
#include <System/Log.h>

#include <string.h>
#include <vector>
#include <unordered_map>
#include <string_view>
#include <string>
#include <chrono>
#include <thread>

#ifdef PLATFORM_WINDOWS
	#include <windows.h>
#endif

namespace Columbus
{

	template <typename T>
	std::vector<T*>& GetCounterList()
	{
		static std::vector<T*> List;
		return List;
	}

	template <typename T>
	std::vector<const char*>& GetCategoriesList()
	{
		static std::vector<const char*> List;
		return List;
	}

	template <typename T>
	void AddCategoryToCategoriesList(const char* Category)
	{
		auto& Categories = GetCategoriesList<T>();
		for (const char* Cat : Categories)
		{
			if (strcmp(Category, Cat) == 0)
				return;
		}

		Categories.push_back(Category);
	}

	template <typename T>
	std::vector<T*>& GetCategoryList(const char* Category)
	{
		static std::unordered_map<std::string_view, std::vector<T*>> Map;
		if (!Map.contains(Category))
		{
			Map[Category] = {};
		}

		return Map[Category];
	}

	ProfileCounterCPU::ProfileCounterCPU(const char* Text, const char* Category, bool bThreaded) : Text(Text), Category(Category), bThreaded(bThreaded)
	{
		Time = 0;
		LastTime = 0;
		Id = (int)GetCounterList<ProfileCounterCPU>().size();
		GetCounterList<ProfileCounterCPU>().push_back(this);
		GetCategoryList<ProfileCounterCPU>(Category).push_back(this);
		AddCategoryToCategoriesList<ProfileCounterCPU>(Category);
	}

	ProfileCounterMemory::ProfileCounterMemory(const char* Text, const char* Category) : Text(Text), Category(Category)
	{
		Memory = 0;
		Id = (int)GetCounterList<ProfileCounterMemory>().size();
		GetCounterList<ProfileCounterMemory>().push_back(this);
		GetCategoryList<ProfileCounterMemory>(Category).push_back(this);
		AddCategoryToCategoriesList<ProfileCounterMemory>(Category);
 	}

	ProfileCounterGPU::ProfileCounterGPU(const char* Text, const char* Category) : Text(Text), Category(Category)
	{
		Time = 0;
		LastTime = 0;
		Id = (int)GetCounterList<ProfileCounterGPU>().size();
		GetCounterList<ProfileCounterGPU>().push_back(this);
		GetCategoryList<ProfileCounterGPU>(Category).push_back(this);
		AddCategoryToCategoriesList<ProfileCounterGPU>(Category);
	}

	ProfileCounterCounting::ProfileCounterCounting(const char* Text, const char* Category, const bool ResetEveryFrame)
		: Text(Text), Category(Category), ResetEveryFrame(ResetEveryFrame)
	{
		Count = 0;
		Id = (int)GetCounterList<ProfileCounterCounting>().size();
		GetCounterList<ProfileCounterCounting>().push_back(this);
		GetCategoryList<ProfileCounterCounting>(Category).push_back(this);
		AddCategoryToCategoriesList<ProfileCounterCounting>(Category);
	}

	ProfileMarkerScopedCPU::ProfileMarkerScopedCPU(ProfileCounterCPU& Marker) : Marker(Marker)
	{
		Prof.Reset();
	}

	ProfileMarkerScopedCPU::~ProfileMarkerScopedCPU()
	{
		const double Milliseconds = Prof.Elapsed() * 1000;
		if (Marker.bThreaded)
			Marker.Latest.store(Milliseconds, std::memory_order_relaxed);
		else
			AddProfilingTime(Marker, Milliseconds);
	}

	void SetProfilingThreadName(const char* Name, int Group)
	{
#ifdef PLATFORM_WINDOWS
		SetThreadDescription(GetCurrentThread(), std::wstring(Name, Name + strlen(Name)).c_str());
#endif
#ifdef TRACY_ENABLE
		tracy::SetThreadNameWithHint(Name, Group);
#endif
	}

	bool IsProfilerConnected()
	{
#ifdef TRACY_ENABLE
		return TracyIsConnected;
#else
		return false;
#endif
	}

	void WaitForProfiler()
	{
#ifdef TRACY_ENABLE
		Log::Initialization("Waiting for tracy-profiler to connect...");
		while (!IsProfilerConnected())
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
#else
		Log::Warning("Built without Tracy (COLUMBUS_TRACY)");
#endif
	}

	void ResetProfiling()
	{
		for (ProfileCounterCPU* Counter : GetCounterList<ProfileCounterCPU>())
		{
			if (Counter->bThreaded)
			{
				// the latest from its thread, for this frame and the last
				Counter->LastTime = Counter->Time = Counter->Latest.load(std::memory_order_relaxed);
				continue;
			}
			Counter->LastTime = Counter->Time.exchange(0.0, std::memory_order_relaxed);
		}

		for (ProfileCounterGPU* Counter : GetCounterList<ProfileCounterGPU>())
		{
			Counter->LastTime = Counter->Time;
			Counter->Time = 0.0;
		}

		for (ProfileCounterCounting* Counter : GetCounterList<ProfileCounterCounting>())
		{
			if (Counter->ResetEveryFrame)
			{
				Counter->Count = 0;
			}
		}
	}

	void AddProfilingMemory(ProfileCounterMemory& Counter, u64 Bytes)
	{
		Counter.Memory += Bytes;
	}

	void RemoveProfilingMemory(ProfileCounterMemory& Counter, u64 Bytes)
	{
		Counter.Memory -= Bytes;
	}

	void SetProfilingMemory(ProfileCounterMemory& Counter, u64 Bytes)
	{
		Counter.Memory = Bytes;
	}

	void SetProfilingTime(ProfileCounterCPU& Counter, double Milliseconds)
	{
		if (Counter.bThreaded)
			Counter.Latest.store(Milliseconds, std::memory_order_relaxed);
		else
			Counter.Time = Milliseconds;
	}

	void AddProfilingTime(ProfileCounterCPU& Counter, double Milliseconds)
	{
		Counter.Time.fetch_add(Milliseconds, std::memory_order_relaxed);
	}

	void AddProfilingCount(ProfileCounterCounting& Counter, u64 Count)
	{
		Counter.Count.fetch_add(Count, std::memory_order_relaxed);
	}

	void RemoveProfilingCount(ProfileCounterCounting& Counter, u64 Count)
	{
		Counter.Count.fetch_sub(Count, std::memory_order_relaxed);
	}

	void SetProfilingCount(ProfileCounterCounting& Counter, u64 Count)
	{
		Counter.Count.store(Count, std::memory_order_relaxed);
	}

	std::span<const char*> GetProfilerCategoryListCPU()
	{
		return GetCategoriesList<ProfileCounterCPU>();
	}

	std::span<ProfileCounterCPU*> GetProfilerCategoryCPU(const char* Category)
	{
		return GetCategoryList<ProfileCounterCPU>(Category);
	}

	std::span<const char*> GetProfilerCategoryListMemory()
	{
		return GetCategoriesList<ProfileCounterMemory>();
	}

	std::span<ProfileCounterMemory*> GetProfilerCategoryMemory(const char* Category)
	{
		return GetCategoryList<ProfileCounterMemory>(Category);
 	}

	std::span<const char*> GetProfilerCategoryListGPU()
	{
		return GetCategoriesList<ProfileCounterGPU>();
	}

	std::span<ProfileCounterGPU*> GetProfilerCategoryGPU(const char* Category)
	{
		return GetCategoryList<ProfileCounterGPU>(Category);
	}

	std::span<const char*> GetProfilerCategoryListCounting()
	{
		return GetCategoriesList<ProfileCounterCounting>();
	}

	std::span<ProfileCounterCounting*> GetProfilerCategoryCounting(const char* Category)
	{
		return GetCategoryList<ProfileCounterCounting>(Category);
	}

}

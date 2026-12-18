#pragma once

#include <Core/Types.h>
#include <Core/Timer.h>
#include <atomic>
#include <span>

// Pastes after expanding, so COLUMBUS_UNIQUE_NAME(Marker) is Marker123 rather than Marker__LINE__.
// Scoped-marker macros use it so several can live in one scope.
#define COLUMBUS_CONCAT_IMPL(A, B) A##B
#define COLUMBUS_CONCAT(A, B) COLUMBUS_CONCAT_IMPL(A, B)
#define COLUMBUS_UNIQUE_NAME(Prefix) COLUMBUS_CONCAT(Prefix, __LINE__)

namespace Columbus
{

	// to be used with a macro, should be statically initialised.
	// A threaded one (IMPLEMENT_THREAD_CPU_PROFILING_COUNTER) is for threads other than the main one,
	// which don't run in its frames: each measurement replaces the last (Latest, atomic), and each
	// frame shows the latest there is.
	struct ProfileCounterCPU
	{
		int Id;
		double Time;
		double LastTime;
		const char* Text;
		const char* Category;
		const bool bThreaded;
		std::atomic<double> Latest = 0.0;

		ProfileCounterCPU(const char* Text, const char* Category, bool bThreaded = false);
	};

	// to be used with a macro, should be statically initialised
	struct ProfileCounterMemory
	{
		int Id;
		u64 Memory;
		const char* Text;
		const char* Category;

		ProfileCounterMemory(const char* Text, const char* Category);
	};

	// to be used with a macro, should be statically initialised
	// doesn't measure GPU time by itself
	// it's just a data holder, data is written to here from GPUProfiler
	struct ProfileCounterGPU
	{
		int Id;
		double Time;
		double LastTime;
		const char* Text;
		const char* Category;

		ProfileCounterGPU(const char* Text, const char* Category);
	};

	// to be used with a macro, should be statically initialised
	// Atomic: any thread can count
	struct ProfileCounterCounting
	{
		int Id;
		std::atomic<u64> Count;

		const char* Text;
		const char* Category;
		const bool ResetEveryFrame;

		ProfileCounterCounting(const char* Text, const char* Category, const bool ResetEveryFrame);
	};

	struct ProfileMarkerScopedCPU
	{
		ProfileCounterCPU& Marker;
		Timer Prof;

		ProfileMarkerScopedCPU(ProfileCounterCPU& Marker);
		~ProfileMarkerScopedCPU();
	};
 
	#define DECLARE_CPU_PROFILING_COUNTER(counter) extern Columbus::ProfileCounterCPU counter;
	#define IMPLEMENT_CPU_PROFILING_COUNTER(text, category, counter) Columbus::ProfileCounterCPU counter (text, category);
	#define IMPLEMENT_THREAD_CPU_PROFILING_COUNTER(text, category, counter) Columbus::ProfileCounterCPU counter (text, category, true);

	#define DECLARE_MEMORY_PROFILING_COUNTER(counter) extern Columbus::ProfileCounterMemory counter;
	#define IMPLEMENT_MEMORY_PROFILING_COUNTER(text, category, counter) Columbus::ProfileCounterMemory counter (text, category);

	#define DECLARE_GPU_PROFILING_COUNTER(counter) extern Columbus::ProfileCounterGPU counter;
	#define IMPLEMENT_GPU_PROFILING_COUNTER(text, category, counter) Columbus::ProfileCounterGPU counter (text, category);

	#define DECLARE_COUNTING_PROFILING_COUNTER(counter) extern Columbus::ProfileCounterCounting counter;
	#define IMPLEMENT_COUNTING_PROFILING_COUNTER(text, category, counter, resetEveryFrame) Columbus::ProfileCounterCounting counter (text, category, resetEveryFrame);

	#define PROFILE_CPU(counter) Columbus::ProfileMarkerScopedCPU COLUMBUS_UNIQUE_NAME(MarkerCPU)(counter);
	// #define PROFILE_GPU(counter) // TODO: use ProfileMarkerScopedGPU

	void AddProfilingMemory(ProfileCounterMemory& Counter, u64 Bytes);
	void RemoveProfilingMemory(ProfileCounterMemory& Counter, u64 Bytes);
	void SetProfilingMemory(ProfileCounterMemory& Counter, u64 Bytes);

	void AddProfilingCount(ProfileCounterCounting& Counter, u64 Count);
	void RemoveProfilingCount(ProfileCounterCounting& Counter, u64 Count);
	void SetProfilingCount(ProfileCounterCounting& Counter, u64 Count);

	// Times a threaded counter's measurement, from its thread
	void SetProfilingTime(ProfileCounterCPU& Counter, double Milliseconds);

	// call it once per frame
 	void ResetProfiling();
 
	std::span<const char*>        GetProfilerCategoryListCPU();
	std::span<ProfileCounterCPU*> GetProfilerCategoryCPU(const char* Category);

	std::span<const char*>           GetProfilerCategoryListMemory();
	std::span<ProfileCounterMemory*> GetProfilerCategoryMemory(const char* Category);

	std::span<const char*>        GetProfilerCategoryListGPU();
	std::span<ProfileCounterGPU*> GetProfilerCategoryGPU(const char* Category);

	std::span<const char*>             GetProfilerCategoryListCounting();
	std::span<ProfileCounterCounting*> GetProfilerCategoryCounting(const char* Category);

}

#pragma once

#include <Core/Types.h>
#include <Core/Timer.h>
#include <atomic>
#include <span>

#ifdef TRACY_ENABLE
	#include <tracy/Tracy.hpp>
#endif

// Two ways to see where time goes, with the same markers:
//   - counters: a time per frame in the engine's own stats (editor and game) and CLI profiles
//   - Tracy, a separate program (Lib/CMakeLists.txt): each run on a timeline, per thread and on the
//     GPU, live or saved. Costs nothing much until tracy-profiler.exe connects.
//
//   PROFILE_CPU(Counter, Shadows);          the scope, in both
//   PROFILE_SCOPE("Pack records", Geometry);  the scope, in Tracy only. For steps that need no
//                                           counter. One per scope; the name is a literal
//   PROFILE_SCOPE_DYNAMIC(Pass.Name, Pass.Colour);  the same with a name (copied) and a colour
//                                           known only when running
//   PROFILE_TEXT("%s", Path.c_str());       more about this run of the PROFILE_SCOPE before it
//   PROFILE_PLOT("GPU memory MB", X);       a value over time
//
// Colours say which system it is (EProfileColour). On the GPU, debug markers are the scopes, so every
// render graph pass and marker group is one. A pass has the colour of the group it is in, on the CPU
// that records it too: RENDER_GRAPH_SCOPED_MARKER, or RENDER_GRAPH_SCOPED_COLOUR without a group.
// Tasks have scopes from TaskSystem, log messages show up too.
//
// To see a load or anything else at the start, run with -waitforprofiler.

// Pastes after expanding, so COLUMBUS_UNIQUE_NAME(Marker) is Marker123 rather than Marker__LINE__.
// Scoped-marker macros use it so several can live in one scope.
#define COLUMBUS_CONCAT_IMPL(A, B) A##B
#define COLUMBUS_CONCAT(A, B) COLUMBUS_CONCAT_IMPL(A, B)
#define COLUMBUS_UNIQUE_NAME(Prefix) COLUMBUS_CONCAT(Prefix, __LINE__)

namespace Columbus
{

	// What a scope belongs to, 0xRRGGBB. The same on the CPU, the GPU and in RenderDoc
	enum class EProfileColour : u32
	{
		Frame       = 0x64748B, // the frame itself and what has no system of its own
		World       = 0x4A78B0, // things and the game
		Simulation  = 0x5FA83C, // physics, animation, particles
		Audio       = 0xA58BD0,
		UI          = 0x8A9A3B,

		Geometry    = 0x2F80ED, // scene upload, culling, visibility buffer, acceleration structures
		Shadows     = 0x7C4DFF,
		Shading     = 0xE08A1E, // lights, decals, the shading pass
		GI          = 0xC9A227,
		Reflections = 0x12A5A5,
		Atmosphere  = 0x5BB8E8, // sky, fog, transparency
		PostProcess = 0xC2559D,

		Streaming   = 0x2E9E5B, // and uploads
		Loading     = 0x9C6B3F, // and cooking
		Wait        = 0x3F444C, // nothing to do until something else is done
		Stall       = 0xE5273B, // fine while loading, a hitch in a frame: pipelines, shader files, idling the GPU
	};

	// to be used with a macro, should be statically initialised.
	// Tasks can measure too: the time of all threads adds up, which can be more than the frame's.
	// A threaded one (IMPLEMENT_THREAD_CPU_PROFILING_COUNTER) is for threads other than the main one,
	// which don't run in its frames: each measurement replaces the last (Latest, atomic), and each
	// frame shows the latest there is.
	struct ProfileCounterCPU
	{
		int Id;
		std::atomic<double> Time;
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
		std::atomic<u64> Memory;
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

#ifdef TRACY_ENABLE
	#define PROFILE_CPU(counter, colour) \
		static const tracy::SourceLocationData COLUMBUS_UNIQUE_NAME(MarkerSource){ (counter).Text, TracyFunction, TracyFile, (uint32_t)TracyLine, (uint32_t)Columbus::EProfileColour::colour }; \
		tracy::ScopedZone COLUMBUS_UNIQUE_NAME(MarkerZone)(&COLUMBUS_UNIQUE_NAME(MarkerSource)); \
		Columbus::ProfileMarkerScopedCPU COLUMBUS_UNIQUE_NAME(MarkerCPU)(counter);
	#define PROFILE_SCOPE(name, colour)         ZoneScopedNC(name, (uint32_t)Columbus::EProfileColour::colour)
	#define PROFILE_SCOPE_DYNAMIC(name, colour) ZoneTransientNC(___tracy_scoped_zone, (name), (uint32_t)(colour), true)
	#define PROFILE_TEXT(...)                   ZoneTextF(__VA_ARGS__)
	#define PROFILE_PLOT(name, value)           TracyPlot(name, (double)(value))
	#define PROFILE_FRAME()                     FrameMark
#else
	#define PROFILE_CPU(counter, colour) Columbus::ProfileMarkerScopedCPU COLUMBUS_UNIQUE_NAME(MarkerCPU)(counter);
	#define PROFILE_SCOPE(name, colour)
	#define PROFILE_SCOPE_DYNAMIC(name, colour)
	#define PROFILE_TEXT(...)
	#define PROFILE_PLOT(name, value)
	#define PROFILE_FRAME()
#endif
	// #define PROFILE_GPU(counter) // TODO: use ProfileMarkerScopedGPU

	void AddProfilingMemory(ProfileCounterMemory& Counter, u64 Bytes);
	void RemoveProfilingMemory(ProfileCounterMemory& Counter, u64 Bytes);
	void SetProfilingMemory(ProfileCounterMemory& Counter, u64 Bytes);

	void AddProfilingCount(ProfileCounterCounting& Counter, u64 Count);
	void RemoveProfilingCount(ProfileCounterCounting& Counter, u64 Count);
	void SetProfilingCount(ProfileCounterCounting& Counter, u64 Count);

	// Times a threaded counter's measurement, from its thread
	void SetProfilingTime(ProfileCounterCPU& Counter, double Milliseconds);
	// Adds to this frame's time, from any thread; not for threaded counters
	void AddProfilingTime(ProfileCounterCPU& Counter, double Milliseconds);

	// This thread's name, in debuggers and Tracy, which lists threads by Group: main -1, task workers
	// from 1, others from 1000
	void SetProfilingThreadName(const char* Name, int Group = 0);

	// Is Tracy's viewer connected; false in builds without it
	bool IsProfilerConnected();
	// Returns when it is, at once in builds without it
	void WaitForProfiler();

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

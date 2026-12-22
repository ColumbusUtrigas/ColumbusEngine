#pragma once

#include <functional>
#include <string>
#include <vector>

namespace Columbus
{

	bool IsRunningWithDebugger();

	// Another program started from this one (such as the editor's standalone play). It runs on its own:
	// destroying this lets it run; Stop ends it.
	class HChildProcess
	{
	public:
		HChildProcess() = default;
		HChildProcess(const HChildProcess&) = delete;
		HChildProcess& operator=(const HChildProcess&) = delete;
		~HChildProcess();

		// Each argument reaches the program as one argument, whatever it contains. False when it did not start.
		bool Start(const std::string& Executable, const std::vector<std::string>& Arguments, const std::string& WorkingDirectory);
		bool IsRunning();
		// Asks it to close (its windows), and ends it if it has not after TimeoutMs.
		void Stop(int TimeoutMs = 3000);

	private:
		void* Handle = nullptr; // Windows: the process handle
		int Pid = 0;
	};

	// Runs a line of the system's command shell and waits for it, without a console window. OnLine (may be
	// empty) gets each line it prints, errors too. Its exit code; -1 when it didn't start.
	int RunCommand(const std::string& Command, const std::function<void(const std::string&)>& OnLine = {});

	#define USE_SIMD_EXTENSIONS 1

	#if defined(_WIN32)
		#define PLATFORM_WINDOWS 1
	#elif defined(__linux)
		#define PLATFORM_LINUX 1
	#else
		#error Unsupported platform.
	#endif

	#if defined(_MSC_VER)
		#define COMPLLER_MSVC 1
		#define DEBUGBREAK if (IsRunningWithDebugger()) __debugbreak
	#elif defined(__GNUC__)
		#define COMPILER_GCC 1
		#define DEBUGBREAK if (IsRunningWithDebugger()) __builtin_trap
	#elif defined(__clang__)
		#define COMPILER_CLANG 1
		#define DEBUGBREAK if (IsRunningWithDebugger()) __builtin_trap
	#else
		#error Unsupported compiler.
	#endif

	#if defined(PLATFORM_WINDOWS)
		#define FORCEINLINE __forceinline
	#else
		#define FORCEINLINE __attribute__((always_inline))
	#endif

	#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || \
		defined(__i386) || defined(__i486__) || defined(__i486) ||  \
		defined(i386) || defined(__ia64__) || defined(__x86_64__)
		#define COLUMBUS_X86_OR_X64_CPU 1
	#else
		#define COLUMBUS_X86_OR_X64_CPU 0
	#endif

	#if (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) || COLUMBUS_X86_OR_X64_CPU
		#define COLUMBUS_LITTLE_ENDIAN 1
	#else
		#define COLUMBUS_LITTLE_ENDIAN 0
	#endif

}

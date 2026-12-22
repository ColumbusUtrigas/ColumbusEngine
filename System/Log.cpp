#include <System/Log.h>
#include "Profiling/Profiling.h"
#include <Core/Stacktrace.h>
#include <Core/Platform.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <mutex>
#include <thread>

#ifdef PLATFORM_WINDOWS
	#include <windows.h>
#endif

namespace Columbus
{

	std::vector<Log::Msg> g_LogBuffer;
	FILE* g_LogFile = nullptr;

	enum Color
	{
		Color_White,
		Color_Cyan,
		Color_Green,
		Color_Yellow,
		Color_Red,
		Color_Purple
	};

	static void SetConsoleColor(Color C)
	{
		#ifdef PLATFORM_WINDOWS
			HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);

			int Mode = 0;

			switch (C)
			{
			case Color_White: Mode = FOREGROUND_RED | FOREGROUND_BLUE | FOREGROUND_GREEN; break;
			case Color_Cyan: Mode = FOREGROUND_BLUE | FOREGROUND_GREEN; break;
			case Color_Green: Mode = FOREGROUND_GREEN; break;
			case Color_Yellow: Mode = FOREGROUND_RED | FOREGROUND_GREEN; break;
			case Color_Red: Mode = FOREGROUND_RED; break;
			case Color_Purple: Mode = FOREGROUND_RED | FOREGROUND_BLUE; break;
			}

			SetConsoleTextAttribute(hConsole, Mode | FOREGROUND_INTENSITY);
		#else
			switch (C)
			{
			case Color_White:  printf("\x1b[37;1m"); break;
			case Color_Cyan:   printf("\x1b[36;1m"); break;
			case Color_Green:  printf("\x1b[32;1m"); break;
			case Color_Yellow: printf("\x1b[33;1m"); break;
			case Color_Red:    printf("\x1b[31;1m"); break;
			case Color_Purple: printf("\x1b[35;1m"); break;
			}
		#endif
	}

	// False in a program without a console whose output isn't redirected
	static bool HasOutput(FILE* Stream)
	{
#ifdef PLATFORM_WINDOWS
		return _fileno(Stream) >= 0;
#else
		return true;
#endif
	}

	void Log::AttachTerminal()
	{
#ifdef PLATFORM_WINDOWS
		const bool bOutput = HasOutput(stdout);
		const bool bErrors = HasOutput(stderr);
		if (bOutput && bErrors)
			return;

		const char* Target = AttachConsole(ATTACH_PARENT_PROCESS) ? "CONOUT$" : "NUL";
		FILE* File = nullptr;
		if (!bOutput)
			freopen_s(&File, Target, "w", stdout);
		if (!bErrors)
			freopen_s(&File, Target, "w", stderr);
#endif
	}

	// Any thread may log. Console and file output happen at once, under the lock; the message
	// buffer is only changed on the main thread, which GetData's callers iterate without a lock,
	// so messages from other threads wait in g_PendingMessages until the main thread asks for them.
	static std::recursive_mutex g_LogMutex;
	static std::vector<Log::Msg> g_PendingMessages;
	static const std::thread::id g_MainThread = std::this_thread::get_id(); // static init runs on the main thread

	static void WriteLog(const char* Prefix, Color PrefixColor, Log::Type Type, const char* Fmt, va_list Args)
	{
		va_list ArgsCopy;
		va_copy(ArgsCopy, Args);
		const int Size = vsnprintf(nullptr, 0, Fmt, Args) + 1;
		std::string Text(Size > 0 ? Size : 1, ' ');
		vsnprintf(&Text.front(), Text.size(), Fmt, ArgsCopy);
		va_end(ArgsCopy);
		Text.resize(strlen(Text.c_str()));

#ifdef TRACY_ENABLE
		const tracy::MessageSeverity Severity = Type == Log::Type_Fatal ? tracy::MessageSeverity::Fatal
			: Type == Log::Type_Error ? tracy::MessageSeverity::Error
			: Type == Log::Type_Warning ? tracy::MessageSeverity::Warning : tracy::MessageSeverity::Info;
		TracyLogString(Severity, 0, 0, std::min<size_t>(Text.size(), 60000), Text.c_str()); // Tracy asserts from 64 KB
#endif

		std::lock_guard<std::recursive_mutex> Lock(g_LogMutex);

		if (HasOutput(stdout))
		{
			SetConsoleColor(PrefixColor);
			printf("%s", Prefix);
			SetConsoleColor(Color_White);
			printf("%s\n", Text.c_str());
		}

		if (g_LogFile == nullptr)
		{
			g_LogFile = fopen("EngineLog.txt", "wt");
			if (g_LogFile != nullptr)
			{
				time_t CurrentTime = time(NULL);
				fprintf(g_LogFile, "ColumbusEngine Log, %s\n", ctime(&CurrentTime));
			}
		}
		if (g_LogFile != nullptr)
		{
			fprintf(g_LogFile, "%s%s\n", Prefix, Text.c_str());
			fflush(g_LogFile);
		}

		std::vector<Log::Msg>& Buffer = std::this_thread::get_id() == g_MainThread ? g_LogBuffer : g_PendingMessages;
		Buffer.push_back(Log::Msg{ std::move(Text), Type });
	}

#define Log(Prefix, PrefixColor, Type) \
	va_list Args; \
	va_start(Args, Fmt); \
	WriteLog(Prefix, PrefixColor, Type, Fmt, Args); \
	va_end(Args);

	void Log::Initialization(const char* Fmt, ...)
	{
		Log("[INITIALIZATION]: ", Color_Cyan, Type_Initialization);
	}
	
	void Log::Success(const char* Fmt, ...)
	{
		Log("[SUCCESS]: ", Color_Green, Type_Success);
	}
	
	void Log::Message(const char* Fmt, ...)
	{
		Log("[INFO]: ", Color_White, Type_Message);
	}
	
	void Log::Warning(const char* Fmt, ...)
	{
		Log("[WARNING]: ", Color_Yellow, Type_Warning);
	}
	
	void Log::Error(const char* Fmt, ...)
	{
		Log("[ERROR]: ", Color_Red, Type_Error);
	}
	
	void Log::Fatal(const char* Fmt, ...)
	{
		Log("[FATAL]: ", Color_Purple, Type_Fatal);

		Crash_ProcessCustom();

		// fallback
		WriteStacktraceToLog();
		exit(1);
	}

	void Log::Command(const char* Fmt, ...)
	{
		Log("> ", Color_Cyan, Type_Command);
	}

	void Log::_InternalStack(const char *Fmt, ...)
	{
		Log("[STACKTRACE]: ", Color_Purple, Type_Message);
	}

	std::vector<Log::Msg>& Log::GetData()
	{
		if (std::this_thread::get_id() == g_MainThread)
		{
			std::lock_guard<std::recursive_mutex> Lock(g_LogMutex);
			for (Msg& Pending : g_PendingMessages)
				g_LogBuffer.push_back(std::move(Pending));
			g_PendingMessages.clear();
		}
		return g_LogBuffer;
	}

	std::string Log::GetDataAsString()
	{
		// Called by the crash handler on any thread: reads both lists without moving messages.
		std::lock_guard<std::recursive_mutex> Lock(g_LogMutex);

		std::string result;
		result.reserve(256 * 1024); // reserve 256KB for the log string

		auto AppendMessage = [&result](const Msg& msg)
		{
			const char* typeStr = "Unknown";
			switch (msg.type)
			{
			case Type_Initialization: typeStr = "Init";    break;
			case Type_Success:        typeStr = "Success"; break;
			case Type_Message:        typeStr = "Message"; break;
			case Type_Warning:        typeStr = "Warning"; break;
			case Type_Error:          typeStr = "Error";   break;
			case Type_Fatal:          typeStr = "Fatal";   break;
			case Type_Command:        typeStr = "Command"; break;
			}

			result += "[";
			result += typeStr;
			result += "] ";
			result += msg.text;
			result += '\n';
		};

		for (const Msg& msg : g_LogBuffer)
			AppendMessage(msg);
		for (const Msg& msg : g_PendingMessages)
			AppendMessage(msg);

		return result;
	}

}



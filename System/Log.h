#pragma once

#include <vector>
#include <string>

namespace Columbus
{

	class Log
	{
	public:
		enum Type
		{
			Type_Initialization,
			Type_Success,
			Type_Message,
			Type_Warning,
			Type_Error,
			Type_Fatal,
			Type_Command // a console line as typed
		};

		struct Msg
		{
			std::string text;
			Type type;
		};
	public:
		static void Initialization(const char* Fmt, ...);
		static void Success(const char* Fmt, ...);
		static void Message(const char* Fmt, ...);
		static void Warning(const char* Fmt, ...);
		static void Error(const char* Fmt, ...);
		static void Fatal(const char* Fmt, ...);
		static void Command(const char* Fmt, ...);
		static void _InternalStack(const char* Fmt, ...);

		// For command-line use of a program that has no console: prints to the terminal it was started
		// from, unless its output is redirected already. Without a terminal its output goes nowhere, but
		// stdout and stderr are open either way.
		static void AttachTerminal();

		// Main thread only: also takes in messages logged on other threads since the last call.
		static std::vector<Msg>& GetData();
		static std::string GetDataAsString();
	};

}



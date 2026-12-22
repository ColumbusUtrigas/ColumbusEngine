#include "Core/Platform.h"
#include <windows.h>

namespace Columbus
{

	bool IsRunningWithDebugger()
	{
		return IsDebuggerPresent() == TRUE;
	}

	static std::wstring WidenUTF8(const std::string& Text)
	{
		if (Text.empty())
			return std::wstring();
		const int Length = MultiByteToWideChar(CP_UTF8, 0, Text.data(), (int)Text.size(), nullptr, 0);
		std::wstring Result(Length, L'\0');
		MultiByteToWideChar(CP_UTF8, 0, Text.data(), (int)Text.size(), Result.data(), Length);
		return Result;
	}

	// As CommandLineToArgvW and the C runtime split it back: quoted, with backslashes before a quote doubled.
	static void AppendQuotedArgument(std::wstring& CommandLine, const std::wstring& Argument)
	{
		if (!CommandLine.empty())
			CommandLine += L' ';
		if (!Argument.empty() && Argument.find_first_of(L" \t\n\v\"") == std::wstring::npos)
		{
			CommandLine += Argument;
			return;
		}

		CommandLine += L'"';
		size_t Backslashes = 0;
		for (wchar_t Char : Argument)
		{
			if (Char == L'\\')
			{
				Backslashes++;
				continue;
			}
			CommandLine.append(Char == L'"' ? Backslashes * 2 + 1 : Backslashes, L'\\');
			Backslashes = 0;
			CommandLine += Char;
		}
		CommandLine.append(Backslashes * 2, L'\\');
		CommandLine += L'"';
	}

	HChildProcess::~HChildProcess()
	{
		if (Handle != nullptr)
			CloseHandle((HANDLE)Handle);
	}

	bool HChildProcess::Start(const std::string& Executable, const std::vector<std::string>& Arguments, const std::string& WorkingDirectory)
	{
		if (Handle != nullptr)
		{
			CloseHandle((HANDLE)Handle);
			Handle = nullptr;
		}

		const std::wstring Program = WidenUTF8(Executable);
		std::wstring CommandLine;
		AppendQuotedArgument(CommandLine, Program);
		for (const std::string& Argument : Arguments)
			AppendQuotedArgument(CommandLine, WidenUTF8(Argument));
		const std::wstring Directory = WidenUTF8(WorkingDirectory);

		STARTUPINFOW Startup{};
		Startup.cb = sizeof(Startup);
		PROCESS_INFORMATION Info{};
		if (!CreateProcessW(Program.c_str(), CommandLine.data(), nullptr, nullptr, FALSE, 0, nullptr,
			Directory.empty() ? nullptr : Directory.c_str(), &Startup, &Info))
		{
			return false;
		}

		CloseHandle(Info.hThread);
		Handle = Info.hProcess;
		Pid = (int)Info.dwProcessId;
		return true;
	}

	bool HChildProcess::IsRunning()
	{
		return Handle != nullptr && WaitForSingleObject((HANDLE)Handle, 0) == WAIT_TIMEOUT;
	}

	void HChildProcess::Stop(int TimeoutMs)
	{
		if (!IsRunning())
			return;

		EnumWindows([](HWND Window, LPARAM Param) -> BOOL
		{
			DWORD WindowPid = 0;
			GetWindowThreadProcessId(Window, &WindowPid);
			if (WindowPid == (DWORD)Param && IsWindowVisible(Window))
				PostMessageW(Window, WM_CLOSE, 0, 0);
			return TRUE;
		}, (LPARAM)Pid);

		if (WaitForSingleObject((HANDLE)Handle, (DWORD)TimeoutMs) == WAIT_TIMEOUT)
		{
			TerminateProcess((HANDLE)Handle, 1);
			WaitForSingleObject((HANDLE)Handle, 1000);
		}
	}

	int RunCommand(const std::string& Command, const std::function<void(const std::string&)>& OnLine)
	{
		SECURITY_ATTRIBUTES Inherited{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
		HANDLE Read = nullptr, Write = nullptr;
		if (!CreatePipe(&Read, &Write, &Inherited, 0))
			return -1;
		SetHandleInformation(Read, HANDLE_FLAG_INHERIT, 0);

		// /s: only the outer quotes are taken off
		std::wstring CommandLine = L"cmd.exe /d /s /c \"" + WidenUTF8(Command) + L"\"";
		STARTUPINFOW Startup{};
		Startup.cb         = sizeof(Startup);
		Startup.dwFlags    = STARTF_USESTDHANDLES;
		Startup.hStdOutput = Write;
		Startup.hStdError  = Write;
		PROCESS_INFORMATION Info{};
		const BOOL bStarted = CreateProcessW(nullptr, CommandLine.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &Startup, &Info);
		CloseHandle(Write); // the command has its own: reading ends when it is done
		if (!bStarted)
		{
			CloseHandle(Read);
			return -1;
		}

		const auto Print = [&OnLine](std::string& Line)
		{
			if (!Line.empty() && Line.back() == '\r')
				Line.pop_back();
			if (OnLine)
				OnLine(Line);
			Line.clear();
		};

		std::string Line;
		char  Buffer[4096];
		DWORD Size = 0;
		while (ReadFile(Read, Buffer, sizeof(Buffer), &Size, nullptr) && Size > 0)
		{
			for (DWORD i = 0; i < Size; i++)
			{
				if (Buffer[i] == '\n')
					Print(Line);
				else
					Line += Buffer[i];
			}
		}
		if (!Line.empty())
			Print(Line);

		DWORD ExitCode = (DWORD)-1;
		WaitForSingleObject(Info.hProcess, INFINITE);
		GetExitCodeProcess(Info.hProcess, &ExitCode);
		CloseHandle(Info.hThread);
		CloseHandle(Info.hProcess);
		CloseHandle(Read);
		return (int)ExitCode;
	}

}
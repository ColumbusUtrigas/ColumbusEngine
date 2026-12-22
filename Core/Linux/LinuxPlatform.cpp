#include "Core/Platform.h"
#include <sys/types.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>
#include <time.h>

namespace Columbus
{

	bool IsRunningWithDebugger()
	{
		static int underDebugger = 0;

		static bool isCheckedAlready = false;
		if (!isCheckedAlready)
		{
			if (ptrace(PTRACE_TRACEME, 0, 1, 0) < 0)
				underDebugger = 1;
			else ptrace(PTRACE_DETACH, 0, 1, 0);

			isCheckedAlready = true;
		}

		return underDebugger == 1;
	}

	HChildProcess::~HChildProcess()
	{
		IsRunning(); // reaps it if it has exited
	}

	bool HChildProcess::Start(const std::string& Executable, const std::vector<std::string>& Arguments, const std::string& WorkingDirectory)
	{
		std::vector<char*> Argv;
		Argv.push_back(const_cast<char*>(Executable.c_str()));
		for (const std::string& Argument : Arguments)
			Argv.push_back(const_cast<char*>(Argument.c_str()));
		Argv.push_back(nullptr);

		const pid_t Child = fork();
		if (Child < 0)
			return false;
		if (Child == 0)
		{
			if (!WorkingDirectory.empty() && chdir(WorkingDirectory.c_str()) != 0)
				_exit(127);
			execv(Executable.c_str(), Argv.data());
			_exit(127);
		}

		Pid = (int)Child;
		return true;
	}

	bool HChildProcess::IsRunning()
	{
		if (Pid <= 0)
			return false;
		int Status = 0;
		if (waitpid((pid_t)Pid, &Status, WNOHANG) == 0)
			return true;
		Pid = 0;
		return false;
	}

	void HChildProcess::Stop(int TimeoutMs)
	{
		if (!IsRunning())
			return;

		kill((pid_t)Pid, SIGTERM);
		for (int Waited = 0; Waited < TimeoutMs && IsRunning(); Waited += 10)
		{
			const timespec Sleep{ 0, 10 * 1000 * 1000 };
			nanosleep(&Sleep, nullptr);
		}
		if (IsRunning())
		{
			kill((pid_t)Pid, SIGKILL);
			waitpid((pid_t)Pid, nullptr, 0);
			Pid = 0;
		}
	}

	int RunCommand(const std::string& Command, const std::function<void(const std::string&)>& OnLine)
	{
		FILE* Pipe = popen(("(" + Command + ") 2>&1").c_str(), "r");
		if (Pipe == nullptr)
			return -1;

		std::string Line;
		for (int Char = fgetc(Pipe); Char != EOF; Char = fgetc(Pipe))
		{
			if (Char != '\n')
			{
				Line += (char)Char;
				continue;
			}
			if (OnLine)
				OnLine(Line);
			Line.clear();
		}
		if (!Line.empty() && OnLine)
			OnLine(Line);

		const int Status = pclose(Pipe);
		return WIFEXITED(Status) ? WEXITSTATUS(Status) : -1;
	}

}

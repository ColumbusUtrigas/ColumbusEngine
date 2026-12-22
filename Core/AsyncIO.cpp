#include "Core/AsyncIO.h"
#include "Profiling/Profiling.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>

namespace Columbus
{

	AsyncIO& AsyncIO::Get()
	{
		static AsyncIO Instance;
		return Instance;
	}

	AsyncIO::AsyncIO()
	{
		Thread = std::thread(&AsyncIO::Run, this);
	}

	AsyncIO::~AsyncIO()
	{
		{
			std::lock_guard Lock(Mutex);
			bQuit = true;
			for (auto& Queue : Queues)
				Queue.clear();
		}
		WorkReady.notify_all();
		if (Thread.joinable())
			Thread.join();
		for (const auto& [Id, State] : Requests)
			TaskSystem::Get().Cancel(State->Task);
	}

	HIORequest AsyncIO::Request(const std::string& Path, EIOPriority Priority, u64 Offset, u64 Size)
	{
		auto State = std::make_shared<HRequestState>();
		State->Path   = Path;
		State->Offset = Offset;
		State->Size   = Size;
		return Add(std::move(State), Priority);
	}

	HIORequest AsyncIO::Request(const std::string& Path, EIOPriority Priority, ReadFn Read)
	{
		auto State = std::make_shared<HRequestState>();
		State->Path   = Path;
		State->Reader = std::move(Read);
		return Add(std::move(State), Priority);
	}

	HIORequest AsyncIO::Add(std::shared_ptr<HRequestState> State, EIOPriority Priority)
	{
		{
			std::lock_guard Lock(Mutex);
			State->Id = NextId++;
			Requests[State->Id] = State;
			Queues[(int)Priority].push_back(State);
		}
		WorkReady.notify_one();
		return HIORequest{ State->Id };
	}

	EIOStatus AsyncIO::GetStatus(HIORequest Request) const
	{
		std::lock_guard Lock(Mutex);
		auto It = Requests.find(Request.Id);
		return It != Requests.end() ? It->second->Status : EIOStatus::None;
	}

	std::string AsyncIO::GetError(HIORequest Request) const
	{
		std::lock_guard Lock(Mutex);
		auto It = Requests.find(Request.Id);
		return It != Requests.end() ? It->second->Error : std::string();
	}

	bool AsyncIO::TakeBytes(HIORequest Request, std::vector<u8>& Out)
	{
		std::lock_guard Lock(Mutex);
		auto It = Requests.find(Request.Id);
		if (It == Requests.end() || It->second->Status != EIOStatus::Done)
			return false;

		Out = std::move(It->second->Bytes);
		Requests.erase(It);
		return true;
	}

	HTask AsyncIO::GetTask(HIORequest Request)
	{
		std::lock_guard Lock(Mutex);
		auto It = Requests.find(Request.Id);
		if (It == Requests.end() || It->second->Status == EIOStatus::Done || It->second->Status == EIOStatus::Failed)
			return {};
		if (!It->second->Task.IsValid())
			It->second->Task = TaskSystem::Get().MakeEvent("Read file");
		return It->second->Task;
	}

	void AsyncIO::Cancel(HIORequest Request)
	{
		// The task system is called without the lock: dropped tasks may own requests
		HTask Task;
		{
			std::lock_guard Lock(Mutex);
			auto It = Requests.find(Request.Id);
			if (It == Requests.end())
				return;

			// A queued request stays in its queue, marked; the thread skips it
			It->second->bCancelled = true;
			Task = It->second->Task;
			Requests.erase(It);
			WorkDone.notify_all();
		}
		TaskSystem::Get().Cancel(Task);
	}

	void AsyncIO::Wait(HIORequest Request)
	{
		std::unique_lock Lock(Mutex);
		if (auto It = Requests.find(Request.Id); It != Requests.end() && It->second->Status == EIOStatus::Pending)
		{
			for (auto& Queue : Queues)
				std::erase(Queue, It->second);
			Queues[0].push_front(It->second);
		}
		WorkDone.wait(Lock, [&]
		{
			auto It = Requests.find(Request.Id);
			return It == Requests.end() || (It->second->Status != EIOStatus::Pending && It->second->Status != EIOStatus::Reading);
		});
	}

	void AsyncIO::SetPaused(bool bInPaused)
	{
		{
			std::lock_guard Lock(Mutex);
			bPaused = bInPaused;
		}
		WorkReady.notify_one();
	}

	u64 AsyncIO::GetCompletionIndex(HIORequest Request) const
	{
		std::lock_guard Lock(Mutex);
		auto It = Requests.find(Request.Id);
		return It != Requests.end() ? It->second->CompletionIndex : 0;
	}

	void AsyncIO::Run()
	{
		SetProfilingThreadName("File reads", 1000);

		std::unique_lock Lock(Mutex);
		while (true)
		{
			// The first live request of the most urgent queue
			std::shared_ptr<HRequestState> Next;
			WorkReady.wait(Lock, [&]
			{
				if (bQuit)
					return true;
				if (bPaused)
					return false;
				for (auto& Queue : Queues)
				{
					while (!Queue.empty() && Queue.front()->bCancelled)
						Queue.pop_front();
					if (!Queue.empty())
						return true;
				}
				return false;
			});
			if (bQuit)
				return;

			for (auto& Queue : Queues)
			{
				if (!Queue.empty())
				{
					Next = std::move(Queue.front());
					Queue.pop_front();
					break;
				}
			}

			Next->Status = EIOStatus::Reading;
			const std::string Path   = Next->Path;
			const u64         Offset = Next->Offset;
			const u64         Size   = Next->Size;
			ReadFn            Reader = std::move(Next->Reader);

			// Read without the lock: new requests and polling go on meanwhile
			Lock.unlock();
			std::vector<u8> Bytes;
			std::string     Error;
			bool            bRead = false;
			if (Reader)
			{
				PROFILE_SCOPE("Read file", Loading);
				PROFILE_TEXT("%s", Path.c_str());
				bRead = Reader(Path, Error);
				Reader = {}; // it may own what it read into
			}
			else
			{
				bRead = Read(Path, Offset, Size, Bytes, Error);
			}
			Lock.lock();

			if (!Next->bCancelled)
			{
				Next->Status          = bRead ? EIOStatus::Done : EIOStatus::Failed;
				Next->Bytes           = std::move(Bytes);
				Next->Error           = std::move(Error);
				Next->CompletionIndex = ++Completed;
			}
			const HTask Task = Next->bCancelled ? HTask{} : Next->Task;
			WorkDone.notify_all();

			if (Task.IsValid())
			{
				Lock.unlock();
				TaskSystem::Get().Signal(Task);
				Lock.lock();
			}
		}
	}

	bool AsyncIO::Read(const std::string& Path, u64 Offset, u64 RequestedSize, std::vector<u8>& OutBytes, std::string& OutError)
	{
		PROFILE_SCOPE("Read file", Loading);
		PROFILE_TEXT("%s", Path.c_str());
		std::FILE* File = nullptr;
#ifdef _WIN32
		// Asset paths are narrow (the ANSI code page), as DataStream opens them
		fopen_s(&File, Path.c_str(), "rb");
#else
		File = std::fopen(Path.c_str(), "rb");
#endif
		if (File == nullptr)
		{
			OutError = "Couldn't open " + Path;
			return false;
		}

#ifdef _WIN32
		_fseeki64(File, 0, SEEK_END);
		const u64 FileSize = (u64)_ftelli64(File);
#else
		fseeko(File, 0, SEEK_END);
		const u64 FileSize = (u64)ftello(File);
#endif

		if (Offset > FileSize)
		{
			std::fclose(File);
			OutError = "Reading past the end of " + Path;
			return false;
		}

		const u64 Size = std::min(RequestedSize, FileSize - Offset);
#ifdef _WIN32
		_fseeki64(File, (long long)Offset, SEEK_SET);
#else
		fseeko(File, (off_t)Offset, SEEK_SET);
#endif

		OutBytes.resize(Size);
		const size_t Read = Size > 0 ? std::fread(OutBytes.data(), 1, Size, File) : 0;
		std::fclose(File);

		if (Read != Size)
		{
			OutBytes.clear();
			OutError = "Couldn't read " + Path;
			return false;
		}
		return true;
	}

}

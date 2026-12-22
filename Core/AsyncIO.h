#pragma once

#include "Core/Tasks.h"
#include "Core/Types.h"

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// Asynchronous file reads: one thread reads what any system asks for, by priority, and the asker
// polls for the result. There are no callbacks on the IO thread, so the rules stay simple:
//
//   HIORequest Request = AsyncIO::Get().Request(Path, EIOPriority::Load);
//   ...each frame...
//   if (AsyncIO::Get().GetStatus(Request) == EIOStatus::Done)
//       AsyncIO::Get().TakeBytes(Request, Bytes); // the request is gone after this
//
// or a task goes on with the bytes on a worker (Core/Tasks.h):
//
//   TaskSystem::Get().Launch("Decode", [Request] { ...TakeBytes... }, { AsyncIO::Get().GetTask(Request) });
//
// A request is kept until its bytes are taken or it is cancelled; Cancel also drops a finished or
// failed one. Handles are never reused, so a stale handle is safe: its status is None. One thread
// is enough: the disk serialises the reads anyway. Any thread may call this; the asset system and
// audio do from the main thread.

namespace Columbus
{

	enum class EIOPriority : u8
	{
		Stream,     // audio refills: late means a gap you hear
		Load,       // assets and levels being loaded
		Background, // thumbnails, prefetching

		Count
	};

	enum class EIOStatus : u8
	{
		None,      // no such request: never made, taken, or cancelled
		Pending,   // queued
		Reading,
		Done,      // the bytes are ready to take
		Failed,    // GetError says why
	};

	struct HIORequest
	{
		u64 Id = 0; // 0 is no request

		bool IsValid() const { return Id != 0; }
		bool operator==(const HIORequest&) const = default;
	};

	class AsyncIO
	{
	public:
		// Reads to the end of the file
		static constexpr u64 WholeFile = ~0ull;

		// The engine's IO thread, started on first use.
		static AsyncIO& Get();

		AsyncIO();
		~AsyncIO(); // cancels what is queued, finishes the read in progress and joins the thread

		AsyncIO(const AsyncIO&) = delete;
		AsyncIO& operator=(const AsyncIO&) = delete;

		// Reads Size bytes from Offset of the file (fewer when the file ends first: streaming reads
		// past the end get what is left). Requests of a priority are read in the order they came.
		HIORequest Request(const std::string& Path, EIOPriority Priority, u64 Offset = 0, u64 Size = WholeFile);

		// Reads with a function of the asker's on the IO thread, for what isn't one range: a file's
		// header and then what that points at. It keeps what it reads itself (there are no bytes to
		// take: TakeBytes gives none and ends the request) and is quick with the rest: others wait.
		// False fails the request, with what it put in OutError.
		using ReadFn = std::function<bool(const std::string& Path, std::string& OutError)>;
		HIORequest Request(const std::string& Path, EIOPriority Priority, ReadFn Read);

		EIOStatus   GetStatus(HIORequest Request) const;
		std::string GetError(HIORequest Request) const;

		// Moves a finished request's bytes into Out and forgets the request. False, leaving Out
		// alone, unless the request is Done.
		bool TakeBytes(HIORequest Request, std::vector<u8>& Out);

		// A task of TaskSystem::Get() that is done when the request is Done or Failed, for tasks to wait
		// for. Cancelling the request cancels it, and so what waits for it.
		HTask GetTask(HIORequest Request);

		// Forgets the request: a queued one is never read, a read in progress is discarded.
		void Cancel(HIORequest Request);

		// Blocks until the request is no longer queued or being read (synchronous fallbacks). It is
		// read next.
		void Wait(HIORequest Request);

		// Holds the queue: nothing new starts reading while paused (tests, measuring).
		void SetPaused(bool bPaused);

		// Requests finished so far, in all; with GetCompletionIndex, the order they finished in (tests).
		u64 GetCompletionIndex(HIORequest Request) const;

	private:
		struct HRequestState
		{
			u64             Id = 0;
			std::string     Path;
			u64             Offset = 0;
			u64             Size = WholeFile;
			ReadFn          Reader; // instead of the range
			EIOStatus       Status = EIOStatus::Pending;
			bool            bCancelled = false; // while being read: discarded when the read ends
			std::vector<u8> Bytes;
			std::string     Error;
			u64             CompletionIndex = 0;
			HTask           Task; // GetTask's event
		};

		void Run();
		HIORequest Add(std::shared_ptr<HRequestState> State, EIOPriority Priority);
		static bool Read(const std::string& Path, u64 Offset, u64 Size, std::vector<u8>& OutBytes, std::string& OutError);

		mutable std::mutex      Mutex;
		std::condition_variable WorkReady;  // the IO thread waits for requests
		std::condition_variable WorkDone;   // Wait waits for reads to end

		std::unordered_map<u64, std::shared_ptr<HRequestState>> Requests;
		std::deque<std::shared_ptr<HRequestState>>             Queues[(int)EIOPriority::Count];
		u64  NextId = 1;
		u64  Completed = 0;
		bool bPaused = false;
		bool bQuit = false;

		std::thread Thread;
	};

}

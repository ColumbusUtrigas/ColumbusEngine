#pragma once

#include "Core/Types.h"
#include "Profiling/Profiling.h"

#include <array>
#include <condition_variable>
#include <deque>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>

// Tasks: functions that run on a fixed set of worker threads, shared by the whole engine.
//
//   TaskSystem& Tasks = TaskSystem::Get();
//
//   Tasks.ParallelFor("Cull", Count, 64, [&](u32 Begin, u32 End) { ... }); // returns when done
//
//   HTask Decode = Tasks.Launch("Decode", [Job] { ... }, {}, ETaskPriority::Load);
//   HTask Finish = Tasks.LaunchOnMain("Finish", [Job] { ... }, { Decode });
//
// A task starts once every task it waits for is done. Results are handed over by a task that waits
// for the work, on the main thread when they go into the world, the asset system or the GPU:
//
//   main     Launch ─────────────────────────────── RunMainTasks: Finish ──
//                  \                               /
//   worker          Decode ───────────────────────
//
// Rules for what runs in a task:
//   - it touches what it was handed, nothing else. The world, the asset system (AssetRef), GPU calls
//     and uploads, CVars and ImGui belong to the main thread. Logging and profiling counters are fine
//   - it doesn't block on files, the GPU or long held locks: it ends, and another task goes on.
//     AsyncIO::GetTask is a task that is done when a read is
//   - its name is a string literal: records and tools keep the pointer. Its colour is the system it
//     works for, as for any profiling scope (EProfileColour)
//
// A handle is an id that is never reused. A task is forgotten when it ends, so a handle to no known
// task counts as done, and handles need no cleaning up.

namespace Columbus
{

	enum class ETaskPriority : u8
	{
		Frame,      // the frame waits for it
		Load,       // somebody waits for it, for longer than a frame: assets, levels
		Background, // nobody does: thumbnails, indexing

		Count
	};

	struct HTask
	{
		u64 Id = 0; // 0 is no task, which is done

		bool IsValid() const { return Id != 0; }
		bool operator==(const HTask&) const = default;
	};

	// One run, recorded between BeginCapture and EndCapture. Times are nanoseconds of the steady clock.
	struct HTaskRecord
	{
		u64              Id = 0;
		u64              Parent = 0;  // the task that launched it, 0: none did
		std::vector<u64> WaitedFor;   // as launched, also those that were done
		const char*      Name = "";
		EProfileColour   Colour = EProfileColour::Frame;
		ETaskPriority    Priority = ETaskPriority::Frame;
		int              Thread = 0;  // MainThread, OtherThread or a worker's index
		u64              LaunchTime = 0;
		u64              StartTime = 0;
		u64              EndTime = 0;

		static constexpr int MainThread  = -1;
		static constexpr int OtherThread = -2; // one that waited for the task and ran it
	};

	// design idea:
	// One lock guards all state, and queues are plain: a deque per priority, for the workers and for
	// the main thread. That holds while tasks take tens of microseconds or more, which they should.
	//
	// Workers take the most urgent task there is. Load and Background tasks may only occupy a part of
	// the workers, so there is always one for the frame: a long load doesn't delay it.
	//
	// Whoever waits for a task helps: it runs what the task needs and nobody has started. So waiting
	// inside tasks (nested ParallelFor) can't run out of workers.
	class TaskSystem
	{
	public:
		using TaskFn  = std::function<void()>;
		using RangeFn = std::function<void(u32 Begin, u32 End)>;

		// The engine's, started by InitializeEngine. CVar tasks.Workers sets the number of workers.
		static TaskSystem& Get();
		static bool        IsMainThread();

		explicit TaskSystem(int Workers = 0); // 0: GetDefaultWorkerCount
		~TaskSystem(); // drops what hasn't started, finishes what has

		TaskSystem(const TaskSystem&) = delete;
		TaskSystem& operator=(const TaskSystem&) = delete;

		// Any thread may launch, tasks too.
		HTask Launch(const char* Name, TaskFn Fn, std::span<const HTask> WaitsFor,
			ETaskPriority Priority = ETaskPriority::Frame, EProfileColour Colour = EProfileColour::Frame);
		HTask Launch(const char* Name, TaskFn Fn, std::initializer_list<HTask> WaitsFor = {},
			ETaskPriority Priority = ETaskPriority::Frame, EProfileColour Colour = EProfileColour::Frame);

		// Runs on the main thread, in RunMainTasks or while that waits for it.
		HTask LaunchOnMain(const char* Name, TaskFn Fn, std::span<const HTask> WaitsFor,
			ETaskPriority Priority = ETaskPriority::Frame, EProfileColour Colour = EProfileColour::Frame);
		HTask LaunchOnMain(const char* Name, TaskFn Fn, std::initializer_list<HTask> WaitsFor = {},
			ETaskPriority Priority = ETaskPriority::Frame, EProfileColour Colour = EProfileColour::Frame);

		// Calls Fn for ranges of BatchSize that cover [0, Count), on the workers and here, and returns
		// when all are done. A batch should take long enough to be worth handing over, tens of
		// microseconds; a single one just runs here. Has the priority of the task it's called from.
		void ParallelFor(const char* Name, u32 Count, u32 BatchSize, const RangeFn& Fn, EProfileColour Colour = EProfileColour::Frame);

		// A task without a function: done when signalled, for work that isn't a task itself.
		HTask MakeEvent(const char* Name);
		void  Signal(HTask Event);

		bool IsDone(HTask Task) const; // also when it was cancelled

		// Returns when the task is done, running what it needs meanwhile. Not for a task to wait for
		// itself, or for one that waits for it.
		void Wait(HTask Task);

		// Drops the task if it hasn't started, and everything that waits for it, also if it has: a
		// cancelled result is never handed over. True if the task will not run. Tasks launched later
		// to wait for a cancelled one do run, as for any done.
		bool Cancel(HTask Task);

		// Main thread, once a frame (EngineWorld::BeginFrame): starts LaunchOnMain tasks until the budget
		// is used, at least one. The rest stay for the next frame.
		void RunMainTasks(double BudgetMilliseconds);
		// As above, with the budget and the number of workers from the CVars.
		void RunMainTasks();

		int  GetWorkerCount() const;
		// Main thread; 0: the default. Ones too many end after their task. The engine's follows its CVar.
		void SetWorkerCount(int Workers);
		static int GetDefaultWorkerCount(); // two logical cores are left for the main and the audio and IO threads

		void                     BeginCapture();
		std::vector<HTaskRecord> EndCapture(); // in the order they ended

	private:
		enum class EStatus : u8 { Waiting, Ready, Running };

		struct HTaskState
		{
			HTaskRecord      Record;
			TaskFn           Fn;
			EStatus          Status = EStatus::Waiting;
			bool             bMain = false;
			bool             bEvent = false;
			u32              Pending = 0;      // tasks it waits for that aren't done
			std::vector<u64> Dependents;
			u64              WaitingOn = 0;    // while running: the task it is in Wait for
		};
		using HStatePtr = std::shared_ptr<HTaskState>;
		using HLock     = std::unique_lock<std::mutex>;

		struct HWorker
		{
			std::thread Thread;
			bool        bAlive = false;
		};

		// Holds the lock while tasks are made ready, and wakes workers for them once it has let go.
		// Woken with the lock held they would queue for it and start one after another.
		struct HReadyLock
		{
			explicit HReadyLock(TaskSystem& System) : System(System), Lock(System.Mutex) {}
			~HReadyLock() { System.UnlockAndWake(Lock); }

			TaskSystem& System;
			HLock       Lock;
		};
		void UnlockAndWake(HLock& Lock);

		// all with the lock held; functions are destroyed without it, as they may own anything
		HTask     Add(const char* Name, TaskFn&& Fn, std::span<const HTask> WaitsFor, ETaskPriority Priority, EProfileColour Colour, bool bMain, bool bEvent);
		HTaskState* Find(u64 Id) const;
		void      MakeReady(HTaskState& State);
		void      Finish(HTaskState& State);
		void      Drop(u64 Id, std::vector<TaskFn>& OutDropped);
		void      RunTask(HLock& Lock, HStatePtr State, int Thread);
		HStatePtr TakeForWorker();
		HStatePtr TakeForMain();
		HStatePtr FindRunnable(u64 Id, bool bMainThread, std::vector<u64>& Visited) const;
		HStatePtr PopReady(std::deque<u64>& Queue);
		bool      MayRun(ETaskPriority Priority) const;
		void      RunWorker(int Index);

		mutable std::mutex      Mutex;
		std::condition_variable WorkReady; // workers wait for tasks
		std::condition_variable Changed;   // Wait waits for its task to end or for something to help with
		int                     Waiters = 0;
		u32                     Wakes = 0; // workers to wake at the next UnlockAndWake

		std::unordered_map<u64, HStatePtr> Tasks; // all that aren't done
		std::array<std::deque<u64>, (size_t)ETaskPriority::Count> WorkerQueues; // started or dropped ids stay in and are skipped
		std::array<std::deque<u64>, (size_t)ETaskPriority::Count> MainQueues;
		std::array<int, (size_t)ETaskPriority::Count>             RunningOnWorkers{};
		u64  NextId = 1;
		bool bQuit = false;

		std::vector<std::unique_ptr<HWorker>> Workers;
		int WorkerCount = 0;

		bool                     bCapturing = false;
		std::vector<HTaskRecord> Records;
	};

}

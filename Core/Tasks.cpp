#include "Core/Tasks.h"

#include "Core/Assert.h"
#include "Core/CVar.h"
#include "Profiling/Profiling.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <utility>

namespace Columbus
{

	ConsoleVariable<int> CVar_TaskWorkers("tasks.Workers",
		"Worker threads that run the engine's tasks; 0: two fewer than there are logical cores", 0);
	ConsoleVariable<float> CVar_TaskMainBudget("tasks.MainBudget",
		"Milliseconds per frame for finished work handed back to the main thread; at least one task runs", 2.0f);

	IMPLEMENT_COUNTING_PROFILING_COUNTER("Tasks Run", "Tasks", CountingCounter_TasksRun, true);
	IMPLEMENT_CPU_PROFILING_COUNTER("Worker Time", "Tasks", CounterTaskWorkers); // all workers together
	IMPLEMENT_CPU_PROFILING_COUNTER("Main Thread Tasks", "Tasks", CounterTaskMain);

	static const std::thread::id GMainThread = std::this_thread::get_id(); // static init runs on the main thread

	// What this thread runs now, of any task system
	struct HCurrentTask
	{
		const TaskSystem* System = nullptr;
		u64               Id = 0;
		ETaskPriority     Priority = ETaskPriority::Frame;
		int               Thread = HTaskRecord::OtherThread;
	};
	static thread_local HCurrentTask GCurrentTask;

	static u64 GetTime()
	{
		return (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Workers

	TaskSystem& TaskSystem::Get()
	{
		static TaskSystem Instance;
		return Instance;
	}

	bool TaskSystem::IsMainThread()
	{
		return std::this_thread::get_id() == GMainThread;
	}

	TaskSystem::TaskSystem(int Workers)
	{
		SetWorkerCount(Workers);
	}

	TaskSystem::~TaskSystem()
	{
		std::vector<TaskFn> Dropped;
		{
			std::lock_guard Lock(Mutex);
			bQuit = true;
			std::vector<u64> Ids;
			for (const auto& [Id, State] : Tasks)
				Ids.push_back(Id);
			for (u64 Id : Ids)
				Drop(Id, Dropped);
		}
		WorkReady.notify_all();
		for (auto& Worker : Workers)
		{
			if (Worker->Thread.joinable())
				Worker->Thread.join();
		}
	}

	int TaskSystem::GetDefaultWorkerCount()
	{
		return std::max((int)std::thread::hardware_concurrency() - 2, 1);
	}

	int TaskSystem::GetWorkerCount() const
	{
		std::lock_guard Lock(Mutex);
		return WorkerCount;
	}

	void TaskSystem::SetWorkerCount(int Count)
	{
		if (Count <= 0)
			Count = GetDefaultWorkerCount();
		{
			std::lock_guard Lock(Mutex);
			WorkerCount = std::min(Count, 256);
			while ((int)Workers.size() < WorkerCount)
				Workers.push_back(std::make_unique<HWorker>());
			for (int i = 0; i < WorkerCount; i++)
			{
				HWorker& Worker = *Workers[i];
				if (Worker.bAlive)
					continue;
				if (Worker.Thread.joinable())
					Worker.Thread.join(); // it has let go of the lock for good
				Worker.bAlive = true;
				Worker.Thread = std::thread(&TaskSystem::RunWorker, this, i);
			}
		}
		WorkReady.notify_all();
	}

	void TaskSystem::RunWorker(int Index)
	{
		SetProfilingThreadName(("Task worker " + std::to_string(Index)).c_str(), 1 + Index); // listed in order

		HLock Lock(Mutex);
		while (true)
		{
			HStatePtr State;
			WorkReady.wait(Lock, [&]
			{
				if (bQuit || Index >= WorkerCount)
					return true;
				State = TakeForWorker();
				return State != nullptr;
			});
			if (State == nullptr)
			{
				Workers[Index]->bAlive = false;
				WorkReady.notify_one(); // in case this wake up was for a task
				return;
			}

			// A launch wakes one worker, which may have been this one on its way to another task
			if (std::any_of(WorkerQueues.begin(), WorkerQueues.end(), [](const std::deque<u64>& Queue) { return !Queue.empty(); }))
				Wakes = std::max(Wakes, 1u);

			const ETaskPriority Priority = State->Record.Priority;
			RunningOnWorkers[(size_t)Priority]++;
			RunTask(Lock, std::move(State), Index);
			RunningOnWorkers[(size_t)Priority]--;
		}
	}

	bool TaskSystem::MayRun(ETaskPriority Priority) const
	{
		if (Priority == ETaskPriority::Frame)
			return true;

		const int Background = RunningOnWorkers[(size_t)ETaskPriority::Background];
		const int Long       = RunningOnWorkers[(size_t)ETaskPriority::Load] + Background;
		const int LongLimit  = std::max(WorkerCount - std::max(WorkerCount / 4, 1), 1);
		if (Priority == ETaskPriority::Background && Background >= std::max(LongLimit / 2, 1))
			return false;
		return Long < LongLimit;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Launching and ending, with the lock held

	TaskSystem::HTaskState* TaskSystem::Find(u64 Id) const
	{
		const auto It = Tasks.find(Id);
		return It != Tasks.end() ? It->second.get() : nullptr;
	}

	HTask TaskSystem::Add(const char* Name, TaskFn&& Fn, std::span<const HTask> WaitsFor, ETaskPriority Priority, EProfileColour Colour, bool bMain, bool bEvent)
	{
		HStatePtr State = std::make_shared<HTaskState>();
		HTaskRecord& Record = State->Record;
		Record.Id         = NextId++;
		Record.Parent     = GCurrentTask.System == this ? GCurrentTask.Id : 0;
		Record.Name       = Name;
		Record.Colour     = Colour;
		Record.Priority   = Priority;
		Record.LaunchTime = GetTime();
		State->Fn     = std::move(Fn);
		State->bMain  = bMain;
		State->bEvent = bEvent;

		for (HTask Other : WaitsFor)
		{
			if (!Other.IsValid())
				continue;
			Record.WaitedFor.push_back(Other.Id);
			if (HTaskState* OtherState = Find(Other.Id))
			{
				OtherState->Dependents.push_back(Record.Id);
				State->Pending++;
			}
		}

		Tasks[Record.Id] = State;
		if (State->Pending == 0 && !bEvent)
			MakeReady(*State);
		return HTask{ Record.Id };
	}

	void TaskSystem::UnlockAndWake(HLock& Lock)
	{
		const u32  Count = std::exchange(Wakes, 0);
		const bool bAll  = Count >= (u32)WorkerCount;
		Lock.unlock();

		if (bAll && Count > 0)
			WorkReady.notify_all();
		else
			for (u32 i = 0; i < Count; i++)
				WorkReady.notify_one();
	}

	void TaskSystem::MakeReady(HTaskState& State)
	{
		State.Status = EStatus::Ready;
		(State.bMain ? MainQueues : WorkerQueues)[(size_t)State.Record.Priority].push_back(State.Record.Id);
		if (!State.bMain)
			Wakes++;
		if (Waiters > 0)
			Changed.notify_all();
	}

	void TaskSystem::Finish(HTaskState& State)
	{
		const std::vector<u64> Dependents = std::move(State.Dependents);
		Tasks.erase(State.Record.Id); // the caller holds the state
		for (u64 Id : Dependents)
		{
			HTaskState* Dependent = Find(Id);
			if (Dependent != nullptr && --Dependent->Pending == 0)
				MakeReady(*Dependent);
		}
		if (Waiters > 0)
			Changed.notify_all();
	}

	void TaskSystem::Drop(u64 Id, std::vector<TaskFn>& OutDropped)
	{
		std::vector<u64> Stack{ Id };
		while (!Stack.empty())
		{
			HTaskState* State = Find(Stack.back());
			Stack.pop_back();
			if (State == nullptr)
				continue;

			Stack.insert(Stack.end(), State->Dependents.begin(), State->Dependents.end());
			State->Dependents.clear();
			if (State->Status != EStatus::Running)
			{
				OutDropped.push_back(std::move(State->Fn));
				Tasks.erase(State->Record.Id);
			}
		}
		if (Waiters > 0)
			Changed.notify_all();
	}

	void TaskSystem::RunTask(HLock& Lock, HStatePtr State, int Thread)
	{
		State->Status = EStatus::Running;
		TaskFn Fn = std::move(State->Fn);
		UnlockAndWake(Lock);

		const HCurrentTask Previous = GCurrentTask;
		GCurrentTask = { this, State->Record.Id, State->Record.Priority, Thread };
		State->Record.Thread    = Thread;
		State->Record.StartTime = GetTime();
		{
			PROFILE_SCOPE_DYNAMIC(State->Record.Name, State->Record.Colour);
			PROFILE_TEXT("task %llu", (unsigned long long)State->Record.Id);
			if (State->Record.Parent != 0)
				PROFILE_TEXT("launched by %llu", (unsigned long long)State->Record.Parent);
			for (u64 Id : State->Record.WaitedFor)
				PROFILE_TEXT("waited for %llu", (unsigned long long)Id);
			Fn();
			Fn = nullptr; // what it owns goes before anyone hears that it is done
		}
		State->Record.EndTime = GetTime();
		GCurrentTask = Previous;

		AddProfilingCount(CountingCounter_TasksRun, 1);
		if (Thread >= 0)
			AddProfilingTime(CounterTaskWorkers, (State->Record.EndTime - State->Record.StartTime) * 1e-6);

		Lock.lock();
		if (bCapturing)
			Records.push_back(State->Record);
		Finish(*State);
		if (Wakes > 0)
		{
			UnlockAndWake(Lock);
			Lock.lock();
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Picking the next task, with the lock held

	TaskSystem::HStatePtr TaskSystem::PopReady(std::deque<u64>& Queue)
	{
		while (!Queue.empty())
		{
			const auto It = Tasks.find(Queue.front());
			Queue.pop_front();
			if (It != Tasks.end() && It->second->Status == EStatus::Ready)
				return It->second;
		}
		return nullptr;
	}

	TaskSystem::HStatePtr TaskSystem::TakeForWorker()
	{
		for (size_t Priority = 0; Priority < WorkerQueues.size(); Priority++)
		{
			if (!MayRun((ETaskPriority)Priority))
				continue;
			if (HStatePtr State = PopReady(WorkerQueues[Priority]))
				return State;
		}
		return nullptr;
	}

	TaskSystem::HStatePtr TaskSystem::TakeForMain()
	{
		for (std::deque<u64>& Queue : MainQueues)
		{
			if (HStatePtr State = PopReady(Queue))
				return State;
		}
		return nullptr;
	}

	// The task, or one it needs, that this thread could start
	TaskSystem::HStatePtr TaskSystem::FindRunnable(u64 Id, bool bMainThread, std::vector<u64>& Visited) const
	{
		const auto It = Tasks.find(Id);
		if (It == Tasks.end() || std::find(Visited.begin(), Visited.end(), Id) != Visited.end())
			return nullptr;
		Visited.push_back(Id);

		const HTaskState& State = *It->second;
		if (State.Status == EStatus::Ready)
			return !State.bMain || bMainThread ? It->second : nullptr;
		if (State.Status == EStatus::Running)
			return FindRunnable(State.WaitingOn, bMainThread, Visited);

		for (u64 Other : State.Record.WaitedFor)
		{
			if (HStatePtr Found = FindRunnable(Other, bMainThread, Visited))
				return Found;
		}
		return nullptr;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Interface

	HTask TaskSystem::Launch(const char* Name, TaskFn Fn, std::span<const HTask> WaitsFor, ETaskPriority Priority, EProfileColour Colour)
	{
		COLUMBUS_ASSERT(Fn != nullptr);
		HReadyLock Lock(*this);
		return bQuit ? HTask{} : Add(Name, std::move(Fn), WaitsFor, Priority, Colour, false, false);
	}

	HTask TaskSystem::Launch(const char* Name, TaskFn Fn, std::initializer_list<HTask> WaitsFor, ETaskPriority Priority, EProfileColour Colour)
	{
		return Launch(Name, std::move(Fn), std::span<const HTask>(WaitsFor.begin(), WaitsFor.size()), Priority, Colour);
	}

	HTask TaskSystem::LaunchOnMain(const char* Name, TaskFn Fn, std::span<const HTask> WaitsFor, ETaskPriority Priority, EProfileColour Colour)
	{
		COLUMBUS_ASSERT(Fn != nullptr);
		HReadyLock Lock(*this);
		return bQuit ? HTask{} : Add(Name, std::move(Fn), WaitsFor, Priority, Colour, true, false);
	}

	HTask TaskSystem::LaunchOnMain(const char* Name, TaskFn Fn, std::initializer_list<HTask> WaitsFor, ETaskPriority Priority, EProfileColour Colour)
	{
		return LaunchOnMain(Name, std::move(Fn), std::span<const HTask>(WaitsFor.begin(), WaitsFor.size()), Priority, Colour);
	}

	HTask TaskSystem::MakeEvent(const char* Name)
	{
		std::lock_guard Lock(Mutex);
		return bQuit ? HTask{} : Add(Name, {}, {}, ETaskPriority::Frame, EProfileColour::Wait, false, true);
	}

	void TaskSystem::Signal(HTask Event)
	{
		HReadyLock Lock(*this);
		const auto It = Tasks.find(Event.Id);
		if (It == Tasks.end())
			return; // cancelled
		const HStatePtr State = It->second;
		COLUMBUS_ASSERT_MESSAGE(State->bEvent, "Only events are signalled");
		Finish(*State);
	}

	bool TaskSystem::IsDone(HTask Task) const
	{
		std::lock_guard Lock(Mutex);
		return Find(Task.Id) == nullptr;
	}

	void TaskSystem::Wait(HTask Task)
	{
		const bool bInTask = GCurrentTask.System == this && GCurrentTask.Id != 0;
		COLUMBUS_ASSERT_MESSAGE(!bInTask || GCurrentTask.Id != Task.Id, "A task waits for itself");

		const bool bMainThread = IsMainThread();
		const int  Thread      = GCurrentTask.System == this && GCurrentTask.Thread >= 0 ? GCurrentTask.Thread
			: bMainThread ? HTaskRecord::MainThread : HTaskRecord::OtherThread;

		HLock Lock(Mutex);
		HTaskState* Current = bInTask ? Find(GCurrentTask.Id) : nullptr;
		if (Current != nullptr && Find(Task.Id) != nullptr)
		{
			Current->WaitingOn = Task.Id; // who waits for this task can now help with that one
			if (Waiters > 0)
				Changed.notify_all();
		}

		std::vector<u64> Visited;
		while (Find(Task.Id) != nullptr)
		{
			Visited.clear();
			if (HStatePtr State = FindRunnable(Task.Id, bMainThread, Visited))
			{
				RunTask(Lock, std::move(State), Thread);
				continue;
			}
			PROFILE_SCOPE("Wait for task", Wait);
			PROFILE_TEXT("%llu", (unsigned long long)Task.Id);
			Waiters++;
			Changed.wait(Lock);
			Waiters--;
		}

		if (Current != nullptr)
			Current->WaitingOn = 0;
	}

	bool TaskSystem::Cancel(HTask Task)
	{
		std::vector<TaskFn> Dropped; // destroyed after the lock
		std::lock_guard Lock(Mutex);
		const HTaskState* State = Find(Task.Id);
		if (State == nullptr)
			return false;
		const bool bStarted = State->Status == EStatus::Running;
		Drop(Task.Id, Dropped);
		return !bStarted;
	}

	void TaskSystem::ParallelFor(const char* Name, u32 Count, u32 BatchSize, const RangeFn& Fn, EProfileColour Colour)
	{
		if (Count == 0)
			return;

		BatchSize = std::max(BatchSize, 1u);
		const u32 Batches = (Count - 1) / BatchSize + 1;
		if (Batches == 1)
		{
			Fn(0, Count);
			return;
		}

		// Outlives this call: helpers may look at it when there is nothing left to do. Fn doesn't,
		// but is only called for a batch, and those are waited for.
		struct HLoop
		{
			std::atomic<u32> Next = 0;
			std::atomic<u32> Finished = 0;
		};
		auto Loop = std::make_shared<HLoop>();
		auto Work = [Loop, Batches, BatchSize, Count, Colour, Function = &Fn]
		{
			for (u32 Batch; (Batch = Loop->Next.fetch_add(1)) < Batches;)
			{
				{
					PROFILE_SCOPE_DYNAMIC("Batch", Colour);
					const u32 Begin = Batch * BatchSize;
					const u32 End   = Begin + std::min(BatchSize, Count - Begin);
					PROFILE_TEXT("%u to %u", Begin, End);
					(*Function)(Begin, End);
				}
				if (Loop->Finished.fetch_add(1) + 1 == Batches)
					Loop->Finished.notify_all();
			}
		};

		const ETaskPriority Priority = GCurrentTask.System == this && GCurrentTask.Id != 0 ? GCurrentTask.Priority : ETaskPriority::Frame;
		std::vector<HTask> Helpers;
		HTaskRecord Record; // this thread's share
		{
			HReadyLock Lock(*this);
			const u32 HelperCount = bQuit ? 0 : std::min((u32)WorkerCount, Batches - 1);
			Helpers.reserve(HelperCount);
			for (u32 i = 0; i < HelperCount; i++)
				Helpers.push_back(Add(Name, Work, {}, Priority, Colour, false, false));

			if (bCapturing)
			{
				Record.Id         = NextId++;
				Record.Parent     = GCurrentTask.System == this ? GCurrentTask.Id : 0;
				Record.Name       = Name;
				Record.Colour     = Colour;
				Record.Priority   = Priority;
				Record.Thread     = GCurrentTask.System == this && GCurrentTask.Thread >= 0 ? GCurrentTask.Thread
					: IsMainThread() ? HTaskRecord::MainThread : HTaskRecord::OtherThread;
				Record.LaunchTime = Record.StartTime = GetTime();
			}
		}

		{
			PROFILE_SCOPE_DYNAMIC(Name, Colour);
			PROFILE_TEXT("%u in batches of %u", Count, BatchSize);
			Work();
		}

		// No batch is left to start: helpers that haven't aren't needed
		std::vector<TaskFn> Dropped;
		{
			std::lock_guard Lock(Mutex);
			for (HTask Helper : Helpers)
			{
				const HTaskState* State = Find(Helper.Id);
				if (State != nullptr && State->Status != EStatus::Running)
					Drop(Helper.Id, Dropped);
			}
		}

		for (u32 Finished; (Finished = Loop->Finished.load()) != Batches;)
		{
			PROFILE_SCOPE("Wait for batches", Wait);
			Loop->Finished.wait(Finished);
		}

		if (Record.Id != 0)
		{
			Record.EndTime = GetTime();
			std::lock_guard Lock(Mutex);
			if (bCapturing)
				Records.push_back(std::move(Record));
		}
	}

	void TaskSystem::RunMainTasks(double BudgetMilliseconds)
	{
		COLUMBUS_ASSERT(IsMainThread());
		PROFILE_CPU(CounterTaskMain, World);

		const u64 End = GetTime() + (u64)(std::max(BudgetMilliseconds, 0.0) * 1e6);
		HLock Lock(Mutex);
		while (HStatePtr State = TakeForMain())
		{
			RunTask(Lock, std::move(State), HTaskRecord::MainThread);
			if (GetTime() >= End)
				break;
		}
	}

	void TaskSystem::RunMainTasks()
	{
		const int Workers = CVar_TaskWorkers.GetValue() > 0 ? CVar_TaskWorkers.GetValue() : GetDefaultWorkerCount();
		if (std::min(Workers, 256) != GetWorkerCount())
			SetWorkerCount(Workers);
		RunMainTasks(CVar_TaskMainBudget.GetValue());
	}

	void TaskSystem::BeginCapture()
	{
		std::lock_guard Lock(Mutex);
		bCapturing = true;
		Records.clear();
	}

	std::vector<HTaskRecord> TaskSystem::EndCapture()
	{
		std::lock_guard Lock(Mutex);
		bCapturing = false;
		return std::exchange(Records, {});
	}

}

#include "TestFramework.h"

#include "Core/AsyncIO.h"
#include "Core/Tasks.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <memory>
#include <numeric>
#include <thread>
#include <vector>

using namespace Columbus;

namespace
{

	void SleepMs(int Milliseconds)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(Milliseconds));
	}

	template <typename T>
	bool WaitUntil(const T& Condition, double Seconds = 5.0)
	{
		const auto End = std::chrono::steady_clock::now() + std::chrono::duration<double>(Seconds);
		while (!Condition())
		{
			if (std::chrono::steady_clock::now() > End)
				return false;
			std::this_thread::yield();
		}
		return true;
	}

	// Holds workers until opened
	struct HGate
	{
		std::atomic<int>  Inside = 0;
		std::atomic<bool> bOpen = false;

		TaskSystem::TaskFn Fn() { return [this] { Inside++; while (!bOpen) SleepMs(1); }; }
	};

}

// A diamond, many times: B and C after A, D after both
TEST_CASE(Tasks, RunAfterWhatTheyWaitFor)
{
	TaskSystem Tasks(4);
	std::atomic<int> Wrong = 0;
	std::vector<HTask> Last;
	for (int i = 0; i < 2000; i++)
	{
		auto Step = std::make_shared<std::atomic<int>>(0);
		const HTask A = Tasks.Launch("A", [=, &Wrong] { if (Step->fetch_add(1) != 0) Wrong++; });
		const HTask B = Tasks.Launch("B", [=, &Wrong] { if (Step->fetch_add(10) % 10 != 1) Wrong++; }, { A });
		const HTask C = Tasks.Launch("C", [=, &Wrong] { if (Step->fetch_add(10) % 10 != 1) Wrong++; }, { A });
		Last.push_back(Tasks.Launch("D", [=, &Wrong] { if (Step->load() != 21) Wrong++; Step->store(100); }, { B, C }));
	}
	for (HTask Task : Last)
		Tasks.Wait(Task);
	CHECK(Wrong == 0);
	CHECK(Tasks.IsDone(Last.back()) && Tasks.IsDone(HTask{}));
}

TEST_CASE(Tasks, ParallelForCoversEverythingOnce)
{
	TaskSystem Tasks(6);
	for (u32 Count : { 0u, 1u, 63u, 64u, 65u, 1000u, 100000u })
	{
		std::vector<std::atomic<int>> Seen(Count);
		std::atomic<bool> bSizes = true;
		Tasks.ParallelFor("Loop", Count, 64, [&](u32 Begin, u32 End)
		{
			if (Begin >= End || End - Begin > 64)
				bSizes = false;
			for (u32 i = Begin; i < End; i++)
				Seen[i]++;
		});
		CHECK(bSizes);
		CHECK(std::all_of(Seen.begin(), Seen.end(), [](const std::atomic<int>& Value) { return Value == 1; }));
	}
}

// More loops inside loops than there are workers, which would run out of them if waiting slept
TEST_CASE(Tasks, NestedWaitsDoNotRunOutOfWorkers)
{
	for (int Workers : { 1, 2, 8 })
	{
		TaskSystem Tasks(Workers);
		std::atomic<u64> Sum = 0;
		Tasks.ParallelFor("Outer", 32, 1, [&](u32 Begin, u32)
		{
			Tasks.ParallelFor("Middle", 8, 1, [&](u32, u32)
			{
				const HTask First  = Tasks.Launch("First", [&] { Sum++; });
				const HTask Second = Tasks.Launch("Second", [&] { Sum++; }, { First }, ETaskPriority::Background);
				Tasks.Wait(Second);
				Tasks.ParallelFor("Inner", 100, 10, [&](u32 B, u32 E) { Sum += E - B; });
			});
		});
		CHECK(Sum == 32 * 8 * 102);
	}
}

TEST_CASE(Tasks, MainThreadTasksAndBudget)
{
	TaskSystem Tasks(2);
	const std::thread::id Main = std::this_thread::get_id();
	std::atomic<int> Ran = 0, Elsewhere = 0;
	auto Count = [&] { Ran++; if (std::this_thread::get_id() != Main) Elsewhere++; };

	const HTask Work = Tasks.Launch("Work", [] {});
	const HTask Done = Tasks.LaunchOnMain("Done", Count, { Work });
	Tasks.Wait(Work);
	SleepMs(5);
	CHECK_MSG(Ran == 0, "only when the main thread asks");
	Tasks.RunMainTasks(1000.0);
	CHECK(Ran == 1 && Tasks.IsDone(Done));

	// over budget: one at a time
	for (int i = 0; i < 3; i++)
		Tasks.LaunchOnMain("Slow", [&] { Count(); SleepMs(2); });
	Tasks.RunMainTasks(0.0);
	CHECK(Ran == 2);
	Tasks.RunMainTasks(1000.0);
	CHECK(Ran == 4);

	// a worker waits for a main task while the main thread waits for the worker
	const HTask Outer = Tasks.Launch("Outer", [&] { Tasks.Wait(Tasks.LaunchOnMain("Inner", Count)); });
	Tasks.Wait(Outer);
	CHECK(Ran == 5 && Elsewhere == 0);
}

TEST_CASE(Tasks, CancelDropsTheTaskAndWhatFollows)
{
	TaskSystem Tasks(1);
	HGate Gate;
	std::atomic<int> Ran = 0;
	const HTask Running = Tasks.Launch("Gate", Gate.Fn());
	const HTask AfterRunning = Tasks.Launch("After", [&] { Ran++; }, { Running });
	REQUIRE(WaitUntil([&] { return Gate.Inside == 1; }));

	auto Owned = std::make_shared<int>(1);
	const HTask Queued   = Tasks.Launch("Queued", [&, Owned] { Ran++; });
	const HTask Follower = Tasks.LaunchOnMain("Follower", [&, Owned] { Ran++; }, { Queued });
	const HTask Other    = Tasks.Launch("Other", [&] { Ran += 100; });
	CHECK(Owned.use_count() == 3);
	CHECK(Tasks.Cancel(Queued));
	CHECK(Tasks.IsDone(Queued) && Tasks.IsDone(Follower));
	CHECK_MSG(Owned.use_count() == 1, "what cancelled tasks own is let go");
	CHECK(!Tasks.Cancel(Queued));

	CHECK_MSG(!Tasks.Cancel(Running), "a started one goes on");
	CHECK_MSG(Tasks.IsDone(AfterRunning) && !Tasks.IsDone(Running), "what follows it doesn't");
	Gate.bOpen = true;
	Tasks.Wait(Running);
	Tasks.Wait(Other);
	Tasks.RunMainTasks(1000.0);
	CHECK(Ran == 100);
}

// Loads that fill all the workers they may leave some for the frame, and background work less
TEST_CASE(Tasks, LongTasksLeaveWorkersForTheFrame)
{
	TaskSystem Tasks(8);
	HGate Background, Load;
	std::vector<HTask> Long;
	for (int i = 0; i < 16; i++)
		Long.push_back(Tasks.Launch("Background", Background.Fn(), {}, ETaskPriority::Background));
	REQUIRE(WaitUntil([&] { return Background.Inside == 3; }));
	for (int i = 0; i < 16; i++)
		Long.push_back(Tasks.Launch("Load", Load.Fn(), {}, ETaskPriority::Load));
	REQUIRE(WaitUntil([&] { return Load.Inside == 3; }));
	SleepMs(5);
	CHECK(Background.Inside == 3 && Load.Inside == 3);

	std::atomic<bool> bFrame = false;
	Tasks.Launch("Frame", [&] { bFrame = true; });
	CHECK(WaitUntil([&] { return bFrame.load(); }));

	Background.bOpen = Load.bOpen = true;
	for (HTask Task : Long)
		Tasks.Wait(Task);
	CHECK(Background.Inside == 16 && Load.Inside == 16);
}

TEST_CASE(Tasks, ShutdownDropsWhatIsQueued)
{
	std::atomic<int> Started = 0, Ended = 0, Dropped = 0;
	{
		TaskSystem Tasks(2);
		for (int i = 0; i < 2; i++)
		{
			// until the system shuts down, when launching gives nothing: both workers are busy till then
			Tasks.Launch("Running", [&]
			{
				Started++;
				while (Tasks.Launch("Late", [&] { Dropped++; }).IsValid())
					SleepMs(1);
				Ended++;
			});
		}
		REQUIRE(WaitUntil([&] { return Started == 2; }));
		HTask Previous;
		for (int i = 0; i < 100; i++)
			Previous = Tasks.Launch("Queued", [&] { Dropped++; }, { Previous });
		Tasks.LaunchOnMain("Main", [&] { Dropped++; });
		Tasks.MakeEvent("Never signalled");
	}
	CHECK(Ended == 2 && Dropped == 0);
}

TEST_CASE(Tasks, WorkerCountChangesWhileRunning)
{
	TaskSystem Tasks(4);
	std::atomic<int> Ran = 0;
	std::vector<HTask> All;
	for (int Count : { 1, 8, 2, 6, 1, 4 })
	{
		for (int i = 0; i < 500; i++)
			All.push_back(Tasks.Launch("Task", [&] { Ran++; }, {}, ETaskPriority(i % 3)));
		Tasks.SetWorkerCount(Count);
		CHECK(Tasks.GetWorkerCount() == Count);
	}
	// without helping: the workers alone get there
	CHECK(WaitUntil([&] { return Ran == 3000; }));
	for (HTask Task : All)
		Tasks.Wait(Task);
}

TEST_CASE(Tasks, CaptureNamesParentsAndThreads)
{
	TaskSystem Tasks(2);
	Tasks.Wait(Tasks.Launch("Before", [] {}));
	Tasks.BeginCapture();
	HTask Child;
	const HTask Parent = Tasks.Launch("Parent", [&] { Child = Tasks.Launch("Child", [] { SleepMs(1); }); });
	Tasks.Wait(Parent);
	const HTask After = Tasks.LaunchOnMain("After", [] {}, { Parent, Child });
	Tasks.Wait(After);
	const std::vector<HTaskRecord> Records = Tasks.EndCapture();

	REQUIRE(Records.size() == 3);
	auto Get = [&](HTask Task) { return *std::find_if(Records.begin(), Records.end(), [&](const HTaskRecord& Record) { return Record.Id == Task.Id; }); };
	CHECK(Get(Parent).Parent == 0 && std::string(Get(Parent).Name) == "Parent");
	CHECK(Get(Child).Parent == Parent.Id);
	CHECK(Get(After).Thread == HTaskRecord::MainThread && Get(After).WaitedFor == std::vector<u64>({ Parent.Id, Child.Id }));
	for (const HTaskRecord& Record : Records)
		CHECK(Record.LaunchTime <= Record.StartTime && Record.StartTime <= Record.EndTime);
	CHECK(Get(Child).EndTime - Get(Child).StartTime >= 900000);
	CHECK(Get(After).StartTime >= Get(Child).EndTime);
}

// A task goes on when a read ends; a cancelled read takes it along
TEST_CASE(Tasks, FollowFileReads)
{
	const std::filesystem::path Path = Testing::GetTempDirectory() / "TaskRead.bin";
	std::ofstream(Path, std::ios::binary) << "tasks";

	AsyncIO IO;
	TaskSystem& Tasks = TaskSystem::Get();
	IO.SetPaused(true);

	std::string Text;
	EIOStatus   Missing = EIOStatus::None;
	std::atomic<int> Ran = 0;
	const HIORequest Read      = IO.Request(Path.string(), EIOPriority::Load);
	const HIORequest Bad       = IO.Request(Path.string() + ".missing", EIOPriority::Load);
	const HIORequest Cancelled = IO.Request(Path.string(), EIOPriority::Load);
	const HTask First  = Tasks.Launch("Take", [&] { std::vector<u8> Bytes; IO.TakeBytes(Read, Bytes); Text.assign(Bytes.begin(), Bytes.end()); }, { IO.GetTask(Read) });
	const HTask Second = Tasks.Launch("Failed", [&] { Missing = IO.GetStatus(Bad); }, { IO.GetTask(Bad) });
	const HTask Third  = Tasks.Launch("Never", [&] { Ran++; }, { IO.GetTask(Cancelled) });
	CHECK(!Tasks.IsDone(First));
	IO.Cancel(Cancelled);
	CHECK(Tasks.IsDone(Third));

	IO.SetPaused(false);
	Tasks.Wait(First);
	Tasks.Wait(Second);
	CHECK(Text == "tasks");
	CHECK(Missing == EIOStatus::Failed && Ran == 0);
	CHECK(IO.GetTask(Bad) == HTask{});
}

// What handing work over costs: EngineTests --suite TaskBench. Prints, and only fails on something absurd
COLUMBUS_TEST_CASE_IMPL(TaskBench, Overhead, true)
{
	TaskSystem Tasks;
	auto Now = [] { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
	auto Median = [](std::vector<double>& Values) { std::sort(Values.begin(), Values.end()); return Values[Values.size() / 2]; };
	std::printf("%d workers\n", Tasks.GetWorkerCount());

	std::vector<double> Empty, One;
	for (int i = 0; i < 2000; i++)
	{
		if (i % 10 == 0)
			SleepMs(1); // workers asleep, as at the start of a frame's work
		double Start = Now();
		Tasks.ParallelFor("Empty", 16, 1, [](u32, u32) {});
		Empty.push_back(Now() - Start);
		Start = Now();
		Tasks.Wait(Tasks.Launch("One", [] {}));
		One.push_back(Now() - Start);
	}
	std::printf("ParallelFor of 16 empty batches %.1f us, launch and wait %.1f us\n", Median(Empty), Median(One));

	const double Start = Now();
	HTask Last;
	for (int i = 0; i < 100000; i++)
		Last = Tasks.Launch("Small", [] {});
	Tasks.Wait(Last);
	std::printf("100000 empty tasks %.2f us each\n", (Now() - Start) / 100000.0);

	// how it scales: ~0.65 ms of work, as the shadow caster culling
	std::vector<float> Values(65536, 1.5f);
	auto Work = [&](u32 Begin, u32 End) { for (u32 i = Begin; i < End; i++) for (int k = 0; k < 4; k++) Values[i] = std::sqrt(Values[i] * 1.01f + 0.1f); };
	for (u32 Batch : { 65536u, 8192u, 2048u, 512u })
	{
		// workers asleep before it, or just busy
		std::vector<double> Asleep, Awake;
		for (int i = 0; i < 200; i++)
		{
			if (i % 2 == 0)
				SleepMs(1);
			const double Begin = Now();
			Tasks.ParallelFor("Work", (u32)Values.size(), Batch, Work);
			(i % 2 == 0 ? Asleep : Awake).push_back(Now() - Begin);
		}
		std::printf("%u batches: %.0f us, %.0f us right after another\n", 65536u / Batch, Median(Asleep), Median(Awake));
	}
	CHECK(Median(Empty) < 1000.0);
}

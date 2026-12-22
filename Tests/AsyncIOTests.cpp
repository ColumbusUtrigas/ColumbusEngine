#include "TestFramework.h"

#include "Audio/AudioAssets.h"
#include "Core/Asset.h"
#include "Core/AsyncIO.h"
#include "Core/Tasks.h"
#include "System/File.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace Columbus;

namespace
{

	std::vector<u8> MakeBytes(size_t Count, u8 Seed)
	{
		std::vector<u8> Bytes(Count);
		for (size_t i = 0; i < Count; i++)
			Bytes[i] = u8(i * 7 + Seed);
		return Bytes;
	}

	std::string WriteBytes(const std::filesystem::path& Path, const std::vector<u8>& Bytes)
	{
		std::filesystem::create_directories(Path.parent_path());
		std::ofstream(Path, std::ios::binary).write(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
		return Path.string();
	}

	void WriteText(const std::filesystem::path& Path, const std::string& Text)
	{
		std::filesystem::create_directories(Path.parent_path());
		std::ofstream(Path, std::ios::binary) << Text;
	}

	// A mono 16-bit WAV holding Frames samples of Value
	void WriteWav(const std::filesystem::path& Path, i16 Value, u32 Frames)
	{
		std::vector<u8> Bytes;
		auto Put32 = [&](u32 V) { for (int i = 0; i < 4; i++) Bytes.push_back(u8(V >> (i * 8))); };
		auto Put16 = [&](u16 V) { Bytes.push_back(u8(V)); Bytes.push_back(u8(V >> 8)); };
		auto PutTag = [&](const char* Tag) { Bytes.insert(Bytes.end(), Tag, Tag + 4); };

		PutTag("RIFF"); Put32(36 + Frames * 2); PutTag("WAVE");
		PutTag("fmt "); Put32(16); Put16(1); Put16(1); Put32(48000); Put32(96000); Put16(2); Put16(16);
		PutTag("data"); Put32(Frames * 2);
		for (u32 i = 0; i < Frames; i++)
			Put16((u16)Value);
		WriteBytes(Path, Bytes);
	}

	bool WaitUntil(const std::function<bool()>& Condition, double Seconds = 5.0)
	{
		const auto End = std::chrono::steady_clock::now() + std::chrono::duration<double>(Seconds);
		while (!Condition())
		{
			if (std::chrono::steady_clock::now() > End)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return true;
	}

	// Points the asset system at a Data folder of the test's own, with a Sound loader that touches no
	// AudioSystem, and puts back what was there. Without bStages sounds load from their path.
	struct HScopedAssetData
	{
		std::filesystem::path Root;
		std::string           PreviousDataPath;
		decltype(AssetSystem::AssetLoaders)           PreviousLoaders;
		decltype(AssetSystem::AssetLoaderFunctions)   PreviousFunctions;
		decltype(AssetSystem::AssetUnloaderFunctions) PreviousUnloaders;

		explicit HScopedAssetData(const char* Name, bool bStages = true)
		{
			AssetSystem& Assets = AssetSystem::Get();
			const Reflection::Struct* SoundType = Reflection::FindStruct<Sound>();

			Root = Testing::GetTempDirectory() / Name;
			std::filesystem::remove_all(Root);
			std::filesystem::create_directories(Root);
			PreviousDataPath = Assets.DataPath;
			Assets.DataPath  = Root.string();

			PreviousLoaders   = Assets.AssetLoaders;
			PreviousFunctions = Assets.AssetLoaderFunctions;
			PreviousUnloaders = Assets.AssetUnloaderFunctions;

			Assets.AssetLoaders.erase(SoundType);
			if (bStages)
				Assets.AssetLoaders[SoundType].Make = [](const char* Path, DataStream& File)
				{
					return MakeAssetObject(File.GetType() == DataStreamType::Memory ? LoadSoundAssetFromMemory(Path, File.Memory, File.MemorySize) : LoadSoundAsset(Path));
				};
			else
				Assets.AssetLoaderFunctions[SoundType] = [](const char* Path, void*) -> void* { return LoadSoundAsset(Path); };
			Assets.AssetUnloaderFunctions[SoundType] = [](void* Asset) { delete static_cast<Sound*>(Asset); };
		}

		~HScopedAssetData()
		{
			AssetSystem& Assets = AssetSystem::Get();
			Assets.DataPath = PreviousDataPath;

			Assets.AssetLoaders           = PreviousLoaders;
			Assets.AssetLoaderFunctions   = PreviousFunctions;
			Assets.AssetUnloaderFunctions = PreviousUnloaders;
		}

		// Updates the asset system until Ref has loaded (or failed)
		template <typename T>
		bool FinishLoading(const AssetRef<T>& Ref)
		{
			return WaitUntil([&] { AssetSystem::Get().Update(); return !Ref.IsLoading(); });
		}
	};

}

///////////////////////////////////////////////////////////////////////////////////////////////////
// The IO thread

TEST_CASE(AsyncIO, ReadsFilesAndRanges)
{
	AsyncIO IO;
	const std::vector<u8> Bytes = MakeBytes(1000, 3);
	const std::string Path = WriteBytes(Testing::GetTempDirectory() / "AsyncIO/File.bin", Bytes);

	const HIORequest Whole  = IO.Request(Path, EIOPriority::Load);
	const HIORequest Range  = IO.Request(Path, EIOPriority::Load, 100, 50);
	const HIORequest Tail   = IO.Request(Path, EIOPriority::Load, 990, 100);
	const HIORequest Beyond = IO.Request(Path, EIOPriority::Load, 2000, 10);
	for (HIORequest Request : { Whole, Range, Tail, Beyond })
		IO.Wait(Request);

	std::vector<u8> Out;
	REQUIRE(IO.GetStatus(Whole) == EIOStatus::Done);
	REQUIRE(IO.TakeBytes(Whole, Out));
	CHECK(Out == Bytes);
	CHECK_MSG(IO.GetStatus(Whole) == EIOStatus::None, "taken requests are gone");
	CHECK(!IO.TakeBytes(Whole, Out));

	REQUIRE(IO.TakeBytes(Range, Out));
	CHECK(Out == std::vector<u8>(Bytes.begin() + 100, Bytes.begin() + 150));

	REQUIRE(IO.TakeBytes(Tail, Out));
	CHECK_MSG(Out == std::vector<u8>(Bytes.begin() + 990, Bytes.end()), "a range past the end gets what is left");

	CHECK(IO.GetStatus(Beyond) == EIOStatus::Failed);
	CHECK(!IO.GetError(Beyond).empty());
	IO.Cancel(Beyond);
	CHECK(IO.GetStatus(Beyond) == EIOStatus::None);
}

TEST_CASE(AsyncIO, MissingFilesFail)
{
	AsyncIO IO;
	const HIORequest Request = IO.Request((Testing::GetTempDirectory() / "AsyncIO/Missing.bin").string(), EIOPriority::Load);
	IO.Wait(Request);
	CHECK(IO.GetStatus(Request) == EIOStatus::Failed);
	CHECK(IO.GetError(Request).find("Missing.bin") != std::string::npos);

	std::vector<u8> Out;
	CHECK(!IO.TakeBytes(Request, Out));
	CHECK(IO.GetStatus(HIORequest{}) == EIOStatus::None);
}

TEST_CASE(AsyncIO, ReadsTheMostUrgentFirst)
{
	AsyncIO IO;
	const std::string Path = WriteBytes(Testing::GetTempDirectory() / "AsyncIO/Order.bin", MakeBytes(64, 1));

	IO.SetPaused(true);
	const HIORequest Background = IO.Request(Path, EIOPriority::Background);
	const HIORequest Load1      = IO.Request(Path, EIOPriority::Load);
	const HIORequest Stream     = IO.Request(Path, EIOPriority::Stream);
	const HIORequest Load2      = IO.Request(Path, EIOPriority::Load);
	CHECK_MSG(IO.GetStatus(Stream) == EIOStatus::Pending, "nothing is read while paused");
	IO.SetPaused(false);

	// not with Wait, which reads what it waits for next
	REQUIRE(WaitUntil([&] { return IO.GetStatus(Background) == EIOStatus::Done && IO.GetStatus(Load2) == EIOStatus::Done; }));

	CHECK(IO.GetCompletionIndex(Stream) < IO.GetCompletionIndex(Load1));
	CHECK_MSG(IO.GetCompletionIndex(Load1) < IO.GetCompletionIndex(Load2), "in order within a priority");
	CHECK(IO.GetCompletionIndex(Load2) < IO.GetCompletionIndex(Background));
}

TEST_CASE(AsyncIO, CancelledRequestsAreNotRead)
{
	AsyncIO IO;
	const std::string Path = WriteBytes(Testing::GetTempDirectory() / "AsyncIO/Cancel.bin", MakeBytes(64, 2));

	IO.SetPaused(true);
	const HIORequest Cancelled = IO.Request(Path, EIOPriority::Load);
	const HIORequest Kept      = IO.Request(Path, EIOPriority::Load);
	IO.Cancel(Cancelled);
	CHECK(IO.GetStatus(Cancelled) == EIOStatus::None);
	IO.Wait(Cancelled); // returns at once: there is nothing to wait for
	IO.SetPaused(false);

	IO.Wait(Kept);
	CHECK(IO.GetCompletionIndex(Kept) == 1);
	CHECK(IO.GetStatus(Cancelled) == EIOStatus::None);
}

TEST_CASE(AsyncIO, ManyRequestsInFlight)
{
	AsyncIO IO;
	std::vector<std::vector<u8>> Files;
	std::vector<std::string>     Paths;
	for (int i = 0; i < 16; i++)
	{
		Files.push_back(MakeBytes(4096 + i * 100, u8(i)));
		Paths.push_back(WriteBytes(Testing::GetTempDirectory() / ("AsyncIO/Many" + std::to_string(i) + ".bin"), Files.back()));
	}

	std::vector<HIORequest> Requests;
	for (int i = 0; i < 256; i++)
		Requests.push_back(IO.Request(Paths[i % 16], (EIOPriority)(i % 3), 0, AsyncIO::WholeFile));

	bool bAllRight = true;
	for (int i = 0; i < 256; i++)
	{
		IO.Wait(Requests[i]);
		std::vector<u8> Out;
		bAllRight = bAllRight && IO.TakeBytes(Requests[i], Out) && Out == Files[i % 16];
	}
	CHECK(bAllRight);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Assets loading in the background

TEST_CASE(AsyncIO, AssetsLoadInTheBackground)
{
	HScopedAssetData Data("AsyncAssets");
	WriteWav(Data.Root / "Step.wav", 1234, 480);
	WriteText(Data.Root / "Step.csnd", R"({
	"0_type_guid": "26F098D7-DB05-41F2-B255-B9D0FC85FC1A",
	"0_version": 2,
	"Clips": [ { "Clip": "D8CFCF19-4688-4039-BC40-81C4B796C254===Step.wav", "Weight": 1.0 } ],
	"MaxInstances": 3
})");

	// A reflected JSON asset, made from its bytes
	AssetRef<SoundEvent> Event("Step.csnd");
	Event.LoadAsync();
	CHECK(Event.IsLoading());
	CHECK_MSG(!Event.IsValid(), "nothing until Update makes it");
	CHECK(AssetSystem::Get().GetLoadingCount() == 1);

	int Notified = 0;
	Event.Subscribe(&Notified, [&](SoundEvent*) { Notified++; });

	REQUIRE(Data.FinishLoading(Event));
	REQUIRE(Event.IsValid());
	CHECK(Event->MaxInstances == 3);
	CHECK_MSG(Notified == 1, "subscribers hear it has loaded");
	REQUIRE(Event->Clips.size() == 1);
	CHECK_MSG(Event->Clips[0].Clip.IsValid(), "its references load with it");
	Event.Unsubscribe(&Notified);

	// A type with a loader of its own
	AssetRef<Sound> Clip("Step.wav");
	Clip.Resolve(); // shared with the event's: loaded already
	CHECK(Clip.IsValid() && !Clip.IsLoading());

	Event.Unload();
	Clip.Unload();
	CHECK(!AssetSystem::Get().HasPath("Step.wav"));

	AssetRef<Sound> Fresh("Step.wav");
	Fresh.LoadAsync();
	REQUIRE(Data.FinishLoading(Fresh));
	REQUIRE(Fresh.IsValid());
	CHECK(Fresh->SampleRate == 48000 && Fresh->GetFrameCount() == 480 && Fresh->GetSamples()[10] == 1234);
}

TEST_CASE(AsyncIO, ResolveWaitsForALoadInTheBackground)
{
	HScopedAssetData Data("AsyncAssetsWait");
	WriteWav(Data.Root / "Wait.wav", 99, 4800);

	AssetRef<Sound> Background("Wait.wav");
	Background.LoadAsync();
	REQUIRE(Background.IsLoading());

	AssetRef<Sound> Now("Wait.wav");
	Now.Resolve();
	CHECK_MSG(Now.IsValid(), "resolving waits for the read and makes it");
	CHECK_MSG(Background.IsValid() && !Background.IsLoading(), "for every reference to it");
	CHECK(AssetSystem::Get().GetLoadingCount() == 0);
}

TEST_CASE(AsyncIO, AssetsNobodyWantsStopLoading)
{
	HScopedAssetData Data("AsyncAssetsDrop");
	WriteWav(Data.Root / "Drop.wav", 5, 480);

	AsyncIO::Get().SetPaused(true);
	{
		AssetRef<Sound> Clip("Drop.wav");
		Clip.LoadAsync();
		CHECK(AssetSystem::Get().GetLoadingCount() == 1);
	}
	AsyncIO::Get().SetPaused(false);

	CHECK_MSG(AssetSystem::Get().GetLoadingCount() == 0 && !AssetSystem::Get().HasPath("Drop.wav"), "the last reference going cancels the load");
	AssetSystem::Get().Update();
}

TEST_CASE(AsyncIO, FailedLoadsLeaveTheReferenceEmpty)
{
	HScopedAssetData Data("AsyncAssetsFail");

	AssetRef<Sound> Missing("Missing.wav");
	Missing.LoadAsync();
	REQUIRE(Data.FinishLoading(Missing));
	CHECK(!Missing.IsValid());
	CHECK(AssetSystem::Get().GetLoadingCount() == 0);

	// Once the file is there, resolving tries again
	WriteWav(Data.Root / "Missing.wav", 7, 480);
	AssetRef<Sound> Again("Missing.wav");
	Again.Resolve();
	CHECK(Again.IsValid());
}

TEST_CASE(AsyncIO, TypesWithALoaderFunctionLoadInUpdate)
{
	HScopedAssetData Data("AsyncAssetsPath", false);
	WriteWav(Data.Root / "Path.wav", 11, 480);

	AssetRef<Sound> Clip("Path.wav");
	Clip.LoadAsync();
	CHECK(Clip.IsLoading());
	CHECK_MSG(!Clip.Record->LoadRequest.IsValid(), "nothing to read for it in the background");

	AssetSystem::Get().Update();
	CHECK(Clip.IsValid() && !Clip.IsLoading());
}

// An event with a clip, both loading in stages of the test's own
TEST_CASE(AsyncIO, AssetsFinishAfterWhatTheyReferTo)
{
	HScopedAssetData Data("AsyncAssetsStages");
	AssetSystem& Assets = AssetSystem::Get();
	WriteWav(Data.Root / "A.wav", 1, 480);
	WriteText(Data.Root / "A.csnd", R"({ "0_type_guid": "26F098D7-DB05-41F2-B255-B9D0FC85FC1A", "0_version": 2,
	"Clips": [ { "Clip": "D8CFCF19-4688-4039-BC40-81C4B796C254===A.wav", "Weight": 1.0 }, { "Clip": "D8CFCF19-4688-4039-BC40-81C4B796C254===None.wav", "Weight": 1.0 } ] })");

	std::vector<std::string> Finished;
	std::atomic<int> MadeOnMain = 0;
	const auto MakeSound = Assets.AssetLoaders[Reflection::FindStruct<Sound>()].Make;
	Assets.AssetLoaders[Reflection::FindStruct<Sound>()].Make = [&, MakeSound](const char* Path, DataStream& File)
	{
		MadeOnMain += TaskSystem::IsMainThread() ? 1 : 0;
		return MakeSound(Path, File);
	};
	Assets.AssetLoaders[Reflection::FindStruct<Sound>()].Finish = [&](const char*, AssetObject Object, void*) { Finished.push_back("Clip"); return Object.release(); };
	bool bClipThere = false;
	Assets.AssetLoaders[Reflection::FindStruct<SoundEvent>()].Finish = [&](const char*, AssetObject Object, void*)
	{
		Finished.push_back("Event");
		bClipThere = static_cast<SoundEvent*>(Object.get())->Clips[0].Clip.IsValid();
		return Object.release();
	};

	const std::vector<std::string> Order = { "Clip", "Event" };
	{
		AssetRef<SoundEvent> Event("A.csnd");
		Event.LoadAsync();
		// one thing per update
		REQUIRE(WaitUntil([&] { Assets.Update(0.0); return !Event.IsLoading(); }));
		CHECK(Event.IsValid() && bClipThere);
		CHECK(Finished == Order);
		CHECK_MSG(MadeOnMain == 0, "made by a worker");
		CHECK_MSG(!Event->Clips[1].Clip.IsValid(), "one that isn't there doesn't hold the rest");
	}
	CHECK_MSG(Assets.LoadedAssets.empty() || (!Assets.HasPath("A.csnd") && !Assets.HasPath("A.wav") && !Assets.HasPath("None.wav")), "all let go");

	// The same when waited for, and when loaded at once
	for (const bool bAsync : { true, false })
	{
		Finished.clear();
		bClipThere = false;
		AssetRef<SoundEvent> Event("A.csnd");
		if (bAsync)
			Event.LoadAsync();
		Event.Resolve();
		CHECK(Event.IsValid() && bClipThere);
		CHECK(Finished == Order);
	}

	// Dropped at each point on the way
	for (int Updates = 0; Updates < 6; Updates++)
	{
		{
			AssetRef<SoundEvent> Event("A.csnd");
			Event.LoadAsync();
			for (int i = 0; i < Updates; i++)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
				Assets.Update(0.0);
			}
		}
		CHECK(!Assets.HasPath("A.csnd") && !Assets.HasPath("A.wav") && Assets.GetLoadingCount() == 0);
	}
}

// Copies of a reference to a loading asset don't wait for it
TEST_CASE(AsyncIO, CopiesOfLoadingReferencesShareTheLoad)
{
	HScopedAssetData Data("AsyncAssetsCopy");
	WriteWav(Data.Root / "Copy.wav", 5, 480);

	AsyncIO::Get().SetPaused(true);
	AssetRef<Sound> First("Copy.wav");
	First.LoadAsync();
	AssetRef<Sound> Second = First; // with the reads paused, waiting would hang
	CHECK(Second.IsLoading() && Second.Record == First.Record);
	First.Unload();
	CHECK(Second.IsLoading());
	AsyncIO::Get().SetPaused(false);

	REQUIRE(Data.FinishLoading(Second));
	CHECK(Second.IsValid());
}

TEST_CASE(AsyncIO, ReadsWithAFunction)
{
	AsyncIO IO;
	const std::string Path = WriteBytes(Testing::GetTempDirectory() / "AsyncIO/Function.bin", MakeBytes(100, 1));

	u64 Size = 0;
	const HIORequest Good = IO.Request(Path, EIOPriority::Load, [&](const std::string& File, std::string&) { Size = std::filesystem::file_size(File); return true; });
	const HIORequest Bad  = IO.Request(Path, EIOPriority::Load, [](const std::string&, std::string& OutError) { OutError = "no"; return false; });
	IO.Wait(Good);
	IO.Wait(Bad);
	CHECK(Size == 100 && IO.GetStatus(Good) == EIOStatus::Done);
	CHECK(IO.GetStatus(Bad) == EIOStatus::Failed && IO.GetError(Bad) == "no");
}

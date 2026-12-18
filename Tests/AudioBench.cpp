#include "TestFramework.h"

#include "Audio/AudioAssets.h"
#include "Audio/AudioOcclusion.h"
#include "Audio/AudioSystem.h"
#include "Core/Asset.h"
#include "Core/AsyncIO.h"
#include "Graphics/World.h"
#include "Profiling/Profiling.h"
#include "Scene/Project.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>

#include <btBulletDynamicsCommon.h>

// Audio benchmarks: numbers to read, not checks. Explicit, so they run only when asked:
//   EngineTests --suite AudioBench
//   EngineTests --filter AudioBench.Mixer
// Occlusion needs a project with a level to cast in:
//   set COLUMBUS_BENCH_PROJECT=<project folder> && set COLUMBUS_BENCH_LEVEL=Levels/01_office/01_office.clvl
// Latency opens the real output device and plays silence on it.

DECLARE_COUNTING_PROFILING_COUNTER(CountCounter_Audio_StreamUnderruns);

using namespace Columbus;

namespace
{

	using Clock = std::chrono::steady_clock;

	double SecondsSince(Clock::time_point Start)
	{
		return std::chrono::duration<double>(Clock::now() - Start).count();
	}

	double Median(std::vector<double> Values)
	{
		if (Values.empty())
			return 0.0;
		std::sort(Values.begin(), Values.end());
		return Values[Values.size() / 2];
	}

	double Max(const std::vector<double>& Values)
	{
		return Values.empty() ? 0.0 : *std::max_element(Values.begin(), Values.end());
	}

	bool WaitFor(const std::function<bool()>& Condition, double Seconds = 10.0)
	{
		const auto Start = Clock::now();
		while (!Condition())
		{
			if (SecondsSince(Start) > Seconds)
				return false;
			std::this_thread::sleep_for(std::chrono::microseconds(100));
		}
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Sounds

	// Music-like content (a few drifting tones and some noise), so Vorbis has real work to decode
	i16 BenchSample(u64 Frame, u32 Channel, u32 SampleRate, u32& Noise)
	{
		Noise = Noise * 1664525u + 1013904223u;
		const double T = double(Frame) / SampleRate;
		const double Tones = 0.20 * sin(2.0 * 3.14159265 * (220.0 + Channel * 3.0) * T + 2.0 * sin(T * 1.7))
			+ 0.15 * sin(2.0 * 3.14159265 * 331.0 * T * (1.0 + 0.002 * sin(T * 5.0)))
			+ 0.10 * sin(2.0 * 3.14159265 * 1250.0 * T) * sin(T * 3.1);
		const double White = (double((Noise >> 9) & 0xFFFF) / 32768.0 - 1.0) * 0.08;
		return i16(std::clamp((Tones + White) * 32767.0, -32768.0, 32767.0));
	}

	// A sound decoded in memory: plain PCM, the voice reads it directly
	AssetRef<Sound> MakePCM(u32 Channels, double Seconds, bool bSilent = false)
	{
		static int Counter = 0;
		Sound* Asset = new Sound();
		Asset->SampleRate = AudioSystem::SampleRate;
		Asset->Channels   = Channels;
		const u64 Frames  = u64(Seconds * Asset->SampleRate);
		Asset->Samples.Bytes.resize(Frames * Channels * sizeof(i16));

		i16* Samples = reinterpret_cast<i16*>(Asset->Samples.Data());
		u32 Noise = 12345;
		for (u64 Frame = 0; Frame < Frames; Frame++)
			for (u32 Channel = 0; Channel < Channels; Channel++)
				Samples[Frame * Channels + Channel] = bSilent ? 0 : BenchSample(Frame, Channel, Asset->SampleRate, Noise);

		return AssetSystem::Get().RegisterAssetRef(Asset, "AudioBench/PCM" + std::to_string(Counter++));
	}

	void PutU16(std::vector<u8>& Out, u16 Value) { Out.push_back(u8(Value)); Out.push_back(u8(Value >> 8)); }
	void PutU32(std::vector<u8>& Out, u32 Value) { PutU16(Out, u16(Value)); PutU16(Out, u16(Value >> 16)); }

	std::filesystem::path BenchFolder()
	{
		const std::filesystem::path Folder = Testing::GetTempDirectory() / "AudioBench";
		std::filesystem::create_directories(Folder);
		return Folder;
	}

	std::string WriteSourceWav(u32 SampleRate, u16 Channels, double Seconds)
	{
		const std::filesystem::path Path = BenchFolder() / ("Source" + std::to_string(Channels) + ".wav");
		if (std::filesystem::exists(Path))
			return Path.string();

		const u32 Frames = u32(Seconds * SampleRate);
		std::vector<u8> Out;
		Out.insert(Out.end(), { 'R', 'I', 'F', 'F' });
		PutU32(Out, 36 + Frames * Channels * 2);
		Out.insert(Out.end(), { 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ' });
		PutU32(Out, 16);
		PutU16(Out, 1);
		PutU16(Out, Channels);
		PutU32(Out, SampleRate);
		PutU32(Out, SampleRate * Channels * 2);
		PutU16(Out, u16(Channels * 2));
		PutU16(Out, 16);
		Out.insert(Out.end(), { 'd', 'a', 't', 'a' });
		PutU32(Out, Frames * Channels * 2);
		u32 Noise = 777;
		for (u32 Frame = 0; Frame < Frames; Frame++)
			for (u16 Channel = 0; Channel < Channels; Channel++)
				PutU16(Out, u16(BenchSample(Frame, Channel, SampleRate, Noise)));

		std::ofstream(Path, std::ios::binary).write(reinterpret_cast<const char*>(Out.data()), Out.size());
		return Path.string();
	}

	// A 10 second, 48 kHz source imported in Format and saved as a .cas, loaded with LoadMode
	AssetRef<Sound> MakeImported(ESoundFormat Format, ESoundLoadMode LoadMode, u16 Channels)
	{
		static int Counter = 0;
		SoundImportSettings Settings;
		Settings.Format   = Format;
		Settings.LoadMode = LoadMode;

		std::unique_ptr<Sound> Imported(ImportSoundFromSource(WriteSourceWav(48000, Channels, 10.0).c_str(), &Settings));
		if (Imported == nullptr)
			return {};

		const std::string Name = "Clip" + std::to_string(Counter++) + ".cas";
		const std::string Path = (BenchFolder() / Name).string();
		if (!SaveSoundAsset(*Imported, Path.c_str()))
			return {};

		Sound* Loaded = LoadSoundAsset(Path.c_str());
		if (Loaded == nullptr)
			return {};
		return AssetSystem::Get().RegisterAssetRef(Loaded, "AudioBench/" + Name);
	}

	AssetRef<SoundEvent> MakeEvent(const AssetRef<Sound>& Clip, u32 MaxInstances)
	{
		static int Counter = 0;
		SoundEvent* Event = new SoundEvent();
		Event->Clips.emplace_back();
		Event->Clips.back().Clip = Clip;
		Event->MaxInstances = MaxInstances;
		Event->LimitMode    = ESoundLimitMode::StealOldest;
		return AssetSystem::Get().RegisterAssetRef(Event, "AudioBench/Event" + std::to_string(Counter++));
	}

	const char* FormatName(const AssetRef<Sound>& Ref)
	{
		const Sound& Clip = *Ref.Get();
		const char* Format = Clip.Format == ESoundFormat::Vorbis ? "Vorbis" : Clip.Format == ESoundFormat::ADPCM ? "ADPCM" : "PCM";
		static char Text[64];
		snprintf(Text, sizeof(Text), "%s %s %s", Format, Clip.Channels == 1 ? "mono" : "stereo",
			Clip.IsStreamed() ? "streamed" : Clip.IsEncoded() ? "encoded in memory" : "decoded");
		return Text;
	}

	// Renders Frames in device-sized blocks, waiting (untimed) before each for decoded voices to
	// have data. Seconds spent in Render only.
	double TimeRender(AudioSystem& Audio, u32 Frames, const std::vector<HSoundHandle>* WaitOn = nullptr)
	{
		std::vector<float> Out(AudioMixer::BlockFrames * 2);
		double Seconds = 0.0;
		for (u32 Done = 0; Done < Frames; Done += AudioMixer::BlockFrames)
		{
			if (WaitOn != nullptr)
			{
				WaitFor([&]
				{
					for (HSoundHandle Handle : *WaitOn)
						if (Audio.GetBufferedTime(Handle) < 0.02)
							return false;
					return true;
				});
			}

			const auto Start = Clock::now();
			Audio.Render(Out.data(), AudioMixer::BlockFrames);
			Seconds += SecondsSince(Start);
		}
		return Seconds;
	}

}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Mixer: the audio thread's cost per voice

TEST_CASE_EXPLICIT(AudioBench, Mixer)
{
	const AssetRef<Sound> Mono   = MakePCM(1, 10.0);
	const AssetRef<Sound> Stereo = MakePCM(2, 10.0);
	const AssetRef<Sound> Ring   = MakeImported(ESoundFormat::ADPCM, ESoundLoadMode::CompressedInMemory, 1);
	REQUIRE(Ring.IsValid() && Ring->IsEncoded());

	struct HVariant
	{
		const char* Name;
		const AssetRef<Sound>* Clip;
		bool  bSpatial;
		float Pitch;
		float LowPassHz;
		float Occlusion;
		bool  bReverb;
	};
	const HVariant Variants[] = {
		{ "PCM mono, 2D",                          &Mono,   false, 1.0f,  0.0f,    0.0f, false },
		{ "PCM stereo, 2D",                        &Stereo, false, 1.0f,  0.0f,    0.0f, false },
		{ "PCM mono, pitched 1.37",                &Mono,   false, 1.37f, 0.0f,    0.0f, false },
		{ "PCM mono, low-pass",                    &Mono,   false, 1.0f,  2000.0f, 0.0f, false },
		{ "PCM mono, 3D, reverb send",             &Mono,   true,  1.0f,  0.0f,    0.0f, true  },
		{ "PCM mono, 3D, low-pass + occluded",     &Mono,   true,  1.0f,  2000.0f, 0.5f, true  },
		{ "ADPCM ring (decoded as it plays), 2D",  &Ring,   false, 1.0f,  0.0f,    0.0f, false },
	};

	const u32 Frames = AudioSystem::SampleRate; // a second of audio per measure
	const double FrameNs = 1e9 / AudioSystem::SampleRate;

	std::printf("\nMixer: one second of audio rendered per count, offline on this thread (the audio thread's work)\n");
	std::printf("  %-40s %10s %10s %10s %14s %12s\n", "variant", "voices", "ms/s", "load %", "ns/voice-frame", "voices/core");

	for (const HVariant& Variant : Variants)
	{
		double BaseSeconds = 0.0;
		for (u32 Count : { 0u, 64u, 256u, 1024u })
		{
			// Ring voices read a decoded ring: no more than the stream thread can fill (Decode bench)
			if (Variant.Clip == &Ring && Count > 64)
				break;

			AudioSystem Audio(false);
			if (Variant.bReverb)
			{
				HAudioReverbSettings Reverb;
				Reverb.Level = 1.0f;
				Audio.SetReverb(Reverb);
			}

			HAudioListener Listener;
			Audio.SetListener(Listener);

			std::vector<HSoundHandle> Handles;
			for (u32 i = 0; i < Count; i++)
			{
				HSoundPlayback Playback;
				Playback.bLoop      = true;
				Playback.bSpatial   = Variant.bSpatial;
				Playback.Pitch      = Variant.Pitch;
				Playback.Volume     = 1.0f / 64.0f;
				Playback.bOcclusion = Variant.Occlusion > 0.0f;
				Playback.MaxDistance = 100.0f;
				HSoundPlay Play;
				Play.StartTime = float(i % 97) * 0.1f;
				Play.LowPassHz = Variant.LowPassHz;
				Play.Position  = Vector3(float(i % 13) - 6.0f, 0.0f, -2.0f - float(i % 7));
				const HSoundHandle Handle = Audio.Play(*Variant.Clip, Playback, Play);
				if (Variant.Occlusion > 0.0f)
					Audio.SetOcclusion(Handle, Variant.Occlusion, Variant.Occlusion);
				Handles.push_back(Handle);
			}
			Audio.Update();

			const bool bRing = Variant.Clip == &Ring;
			TimeRender(Audio, AudioMixer::BlockFrames * 8, bRing ? &Handles : nullptr); // warm up
			const double Seconds = TimeRender(Audio, Frames, bRing ? &Handles : nullptr);
			CHECK(Audio.GetPlayingCount() == Count);

			if (Count == 0)
			{
				BaseSeconds = Seconds;
				std::printf("  %-40s %10u %10.3f %10.2f %14s %12s\n", Variant.Name, Count, Seconds * 1000.0, Seconds * 100.0, "-", "-");
				continue;
			}

			const double PerVoiceFrame = (Seconds - BaseSeconds) * 1e9 / (double(Count) * Frames);
			std::printf("  %-40s %10u %10.3f %10.2f %14.2f %12.0f\n", Variant.Name, Count, Seconds * 1000.0, Seconds * 100.0, PerVoiceFrame, FrameNs / PerVoiceFrame);
		}
	}
	std::printf("  ms/s: milliseconds to mix a second; load %%: of one core. voices/core: at 100%%, before anything else on that thread\n");
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Starting sounds: the main thread's cost of Play and of the Update that starts them

TEST_CASE_EXPLICIT(AudioBench, Start)
{
	const AssetRef<Sound> PCM            = MakePCM(1, 2.0);
	const AssetRef<Sound> ADPCMInMemory  = MakeImported(ESoundFormat::ADPCM, ESoundLoadMode::CompressedInMemory, 1);
	const AssetRef<Sound> VorbisInMemory = MakeImported(ESoundFormat::Vorbis, ESoundLoadMode::CompressedInMemory, 2);
	const AssetRef<Sound> PCMStreamed    = MakeImported(ESoundFormat::PCM, ESoundLoadMode::Streamed, 2);
	const AssetRef<Sound> VorbisStreamed = MakeImported(ESoundFormat::Vorbis, ESoundLoadMode::Streamed, 2);
	REQUIRE(ADPCMInMemory.IsValid() && VorbisInMemory.IsValid() && PCMStreamed.IsValid() && VorbisStreamed.IsValid());

	const AssetRef<SoundEvent> Unlimited = MakeEvent(PCM, 0);
	const AssetRef<SoundEvent> Limited   = MakeEvent(PCM, 16);

	struct HKind
	{
		std::string Name;
		std::function<HSoundHandle(AudioSystem&, u32)> Play;
	};
	auto PlayClip = [](const AssetRef<Sound>& Clip)
	{
		return [&Clip](AudioSystem& Audio, u32 i)
		{
			HSoundPlayback Playback;
			Playback.bSpatial = true;
			HSoundPlay Play;
			Play.Position = Vector3(float(i % 10), 0, -5);
			return Audio.Play(Clip, Playback, Play);
		};
	};
	auto PlayEvent = [](const AssetRef<SoundEvent>& Event)
	{
		return [&Event](AudioSystem& Audio, u32 i)
		{
			HSoundPlay Play;
			Play.Position = Vector3(float(i % 10), 0, -5);
			return Audio.Play(Event, Play);
		};
	};
	const HKind Kinds[] = {
		{ std::string(FormatName(PCM)),            PlayClip(PCM) },
		{ "event of it, no limit",                   PlayEvent(Unlimited) },
		{ "event of it, limit 16 (steals)",          PlayEvent(Limited) },
		{ std::string(FormatName(ADPCMInMemory)),  PlayClip(ADPCMInMemory) },
		{ std::string(FormatName(VorbisInMemory)), PlayClip(VorbisInMemory) },
		{ std::string(FormatName(PCMStreamed)),    PlayClip(PCMStreamed) },
		{ std::string(FormatName(VorbisStreamed)), PlayClip(VorbisStreamed) },
	};

	std::printf("\nStart: N sounds played in one frame, then the Update that starts them (main thread)\n");
	std::printf("  %-34s %6s %12s %12s %12s %12s\n", "sound", "N", "Play med us", "Play max us", "Play tot ms", "Update ms");

	for (const HKind& Kind : Kinds)
	{
		for (u32 Count : { 1u, 16u, 128u, 1024u })
		{
			AudioSystem Audio(false);

			// One first, so the first-ever costs (allocator, file handles) aren't in the burst
			Kind.Play(Audio, 0);
			Audio.Update();

			std::vector<double> Times;
			Times.reserve(Count);
			const auto BurstStart = Clock::now();
			for (u32 i = 0; i < Count; i++)
			{
				const auto Start = Clock::now();
				Kind.Play(Audio, i);
				Times.push_back(SecondsSince(Start) * 1e6);
			}
			const double PlayTotal = SecondsSince(BurstStart);

			const auto UpdateStart = Clock::now();
			Audio.Update();
			const double UpdateSeconds = SecondsSince(UpdateStart);

			std::printf("  %-34s %6u %12.2f %12.2f %12.3f %12.3f\n", Kind.Name.c_str(), Count, Median(Times), Max(Times), PlayTotal * 1000.0, UpdateSeconds * 1000.0);

			Audio.StopAll();
			Audio.Update();
		}
	}
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Decoding: what the one stream thread keeps up with

TEST_CASE_EXPLICIT(AudioBench, Decode)
{
	struct HClip
	{
		AssetRef<Sound> Clip;
	};
	std::vector<HClip> Clips = {
		{ MakeImported(ESoundFormat::ADPCM,  ESoundLoadMode::CompressedInMemory, 2) },
		{ MakeImported(ESoundFormat::Vorbis, ESoundLoadMode::CompressedInMemory, 1) },
		{ MakeImported(ESoundFormat::Vorbis, ESoundLoadMode::CompressedInMemory, 2) },
		{ MakeImported(ESoundFormat::PCM,    ESoundLoadMode::Streamed, 2) },
		{ MakeImported(ESoundFormat::Vorbis, ESoundLoadMode::Streamed, 2) },
	};
	for (const HClip& Clip : Clips)
		REQUIRE(Clip.Clip.IsValid() && Clip.Clip->IsEncoded());

	// The codec alone: a whole sound decoded on this thread, as the stream thread decodes it
	std::printf("\nDecode: the codec alone, a 10 s sound decoded whole on one thread\n");
	std::printf("  %-34s %12s %16s\n", "sound", "ms", "x realtime/core");
	for (const HClip& Clip : Clips)
	{
		std::vector<i16> Out;
		DecodeSoundToPCM(*Clip.Clip.Get(), Out); // warm
		const auto Start = Clock::now();
		CHECK(DecodeSoundToPCM(*Clip.Clip.Get(), Out));
		const double Seconds = SecondsSince(Start);
		std::printf("  %-34s %12.2f %16.0f\n", FormatName(Clip.Clip), Seconds * 1000.0, Clip.Clip->GetDuration() / Seconds);
	}

	// The IO thread: what streamed sounds wait on to start. Chunks of a streamed sound's file, as it reads them
	{
		const AssetRef<Sound>& Streamed = Clips[3].Clip;
		const u64 FileSize = std::filesystem::file_size(Streamed->FilePath);
		std::printf("\nIO: 64 KB reads of a %.1f MB file on the IO thread (each opens the file)\n", FileSize / 1048576.0);
		for (u32 Count : { 16u, 256u })
		{
			std::vector<HIORequest> Requests;
			const auto Start = Clock::now();
			for (u32 i = 0; i < Count; i++)
				Requests.push_back(AsyncIO::Get().Request(Streamed->FilePath, EIOPriority::Stream, (u64(i) * 65536) % (FileSize - 65536), 65536));
			const bool bDone = WaitFor([&]
			{
				for (HIORequest Request : Requests)
				{
					const EIOStatus Status = AsyncIO::Get().GetStatus(Request);
					if (Status == EIOStatus::Pending || Status == EIOStatus::Reading)
						return false;
				}
				return true;
			});
			const double Seconds = SecondsSince(Start);
			CHECK(bDone);
			std::vector<u8> Bytes;
			for (HIORequest Request : Requests)
				AsyncIO::Get().TakeBytes(Request, Bytes);
			std::printf("  %4u reads: %8.2f ms, %.3f ms a read\n", Count, Seconds * 1000.0, Seconds * 1000.0 / Count);
		}
	}

	// Real time: N voices mixed as the device would, a block every 10.7 ms, counting underruns
	std::printf("\nDecode in real time: N voices played for 3 s at the device's pace; blocks that underran\n");
	std::printf("  %-34s %6s %16s %18s %16s\n", "sound", "N", "underruns <0.2s", "ms silent/voice", "underruns after");
	for (const HClip& Clip : Clips)
	{
		for (u32 Count : { 16u, 64u, 256u, 512u, 1024u })
		{
			AudioSystem Audio(false);
			for (u32 i = 0; i < Count; i++)
			{
				HSoundPlayback Playback;
				Playback.bLoop  = true;
				Playback.Volume = 1.0f / 64.0f;
				HSoundPlay Play;
				Play.StartTime = float(i) * 0.037f;
				Audio.Play(Clip.Clip, Playback, Play);
			}

			const u64 UnderrunsBefore = CountCounter_Audio_StreamUnderruns.Count.load();
			Audio.Update();

			std::vector<float> Out(AudioMixer::BlockFrames * 2);
			const double BlockSeconds = double(AudioMixer::BlockFrames) / AudioSystem::SampleRate;
			const u32 Blocks = u32(3.0 / BlockSeconds);
			const u32 StartBlocks = u32(0.2 / BlockSeconds);
			u64 AtStart = 0;
			const auto Start = Clock::now();
			for (u32 Block = 0; Block < Blocks; Block++)
			{
				std::this_thread::sleep_until(Start + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(Block * BlockSeconds)));
				Audio.Render(Out.data(), AudioMixer::BlockFrames);
				if (Block % 2 == 0)
					Audio.Update(); // a frame every ~21 ms
				if (Block + 1 == StartBlocks)
					AtStart = CountCounter_Audio_StreamUnderruns.Count.load() - UnderrunsBefore;
			}
			const u64 Total = CountCounter_Audio_StreamUnderruns.Count.load() - UnderrunsBefore;
			std::printf("  %-34s %6u %16llu %18.1f %16llu\n", FormatName(Clip.Clip), Count, (unsigned long long)AtStart, AtStart * BlockSeconds * 1000.0 / Count, (unsigned long long)(Total - AtStart));
			if (Total - AtStart > Count)
				break; // past what it holds
		}
	}
	std::printf("  a voice's underrun is a block (up to 10.7 ms) of it silent; counted per voice\n");
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Update: the main thread's cost a frame for sounds playing

TEST_CASE_EXPLICIT(AudioBench, Update)
{
	const AssetRef<Sound> Clip = MakePCM(1, 5.0, true);

	std::printf("\nUpdate: a frame's AudioSystem::Update with N spatial sounds (main thread)\n");
	std::printf("  %-28s %6s %12s %12s\n", "", "N", "median ms", "max ms");
	for (bool bMoving : { false, true })
	{
		for (u32 Count : { 128u, 1024u, 4096u })
		{
			AudioSystem Audio(false);
			std::vector<HSoundHandle> Handles;
			for (u32 i = 0; i < Count; i++)
			{
				HSoundPlayback Playback;
				Playback.bLoop    = true;
				Playback.bSpatial = true;
				Playback.Doppler  = 1.0f;
				Playback.AirAbsorption = 1.0f;
				HSoundPlay Play;
				Play.Position = Vector3(float(i % 32), 0, -float(i / 32));
				Handles.push_back(Audio.Play(Clip, Playback, Play));
			}
			Audio.Update(1.0f / 60.0f);

			std::vector<float> Out(AudioMixer::BlockFrames * 2);
			std::vector<double> Times;
			for (u32 Frame = 0; Frame < 60; Frame++)
			{
				HAudioListener Listener;
				Listener.Position = Vector3(0, 0, bMoving ? Frame * 0.1f : 0.0f);
				Audio.SetListener(Listener);
				if (bMoving)
				{
					for (u32 i = 0; i < Count; i++)
						Audio.SetPosition(Handles[i], Vector3(float(i % 32) + Frame * 0.05f, 0, -float(i / 32)));
				}

				const auto Start = Clock::now();
				Audio.Update(1.0f / 60.0f);
				Times.push_back(SecondsSince(Start) * 1000.0);
				Audio.Render(Out.data(), AudioMixer::BlockFrames); // takes the frame's commands
			}
			std::printf("  %-28s %6u %12.3f %12.3f\n", bMoving ? "listener and sounds moving" : "nothing moving", Count, Median(Times), Max(Times));
		}
	}
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Occlusion: rays in a real level

TEST_CASE_EXPLICIT(AudioBench, Occlusion)
{
#pragma warning(suppress: 4996)
	const char* ProjectDir = std::getenv("COLUMBUS_BENCH_PROJECT");
#pragma warning(suppress: 4996)
	const char* LevelPath = std::getenv("COLUMBUS_BENCH_LEVEL");
	if (ProjectDir == nullptr || LevelPath == nullptr)
	{
		std::printf("COLUMBUS_BENCH_PROJECT and COLUMBUS_BENCH_LEVEL aren't set: no level to cast in\n");
		return;
	}

	EngineWorld& World = Testing::GetTestWorld();
	const std::string DataPath = (std::filesystem::path(ProjectDir) / "Data").string();
	const std::string OldDataPath = GCurrentProject->DataPath;
	GCurrentProject->DataPath = DataPath;
	AssetSystem::Get().DataPath = DataPath;

	std::ifstream File(std::filesystem::path(DataPath) / LevelPath);
	const std::string Text((std::istreambuf_iterator<char>(File)), std::istreambuf_iterator<char>());
	HLevel* Level = Text.empty() ? nullptr : World.ReloadLevel(Text, EWorldType::Game, LevelPath);
	CHECK(Level != nullptr);
	if (Level != nullptr)
	{
		World.Physics.mWorld->updateAabbs(); // no physics step here

		// Pairs of points at head height around the level's meshes, 3 to 20 m apart
		std::vector<Vector3> Points;
		for (AThing* Thing : World.AllThings)
		{
			if (Reflection::Cast<AMeshInstance>(Thing))
				Points.push_back(Thing->GetWorldTransform().Position + Vector3(0, 1.5f, 0));
		}
		std::vector<std::pair<Vector3, Vector3>> Pairs;
		for (size_t i = 0; i < Points.size() && Pairs.size() < 1000; i += 3)
			for (size_t j = i + 1; j < Points.size() && Pairs.size() < 1000; j += 7)
			{
				const float Distance = (Points[i] - Points[j]).Length();
				if (Distance >= 3.0f && Distance <= 20.0f)
					Pairs.emplace_back(Points[i], Points[j]);
			}

		std::printf("\nOcclusion: %s, %d bodies, %zu listener-sound pairs 3-20 m apart\n", LevelPath, World.Physics.mWorld->getNumCollisionObjects(), Pairs.size());
		std::printf("  %-26s %14s %14s %16s\n", "", "us per sound", "us per ray", "occluded");
		for (float Radius : { 0.0f, 0.5f })
		{
			for (int Pass = 0; Pass < 2; Pass++) // the first warms the caches
			{
				u32 Occluded = 0;
				const auto Start = Clock::now();
				for (const auto& [Listener, Source] : Pairs)
					Occluded += AudioOcclusion::ComputeDirect(World, Listener, Source, Radius) > 0.0f ? 1 : 0;
				const double Us = SecondsSince(Start) * 1e6 / Pairs.size();
				if (Pass == 1)
					std::printf("  %-26s %14.2f %14.2f %12u/%zu\n", Radius == 0.0f ? "radius 0 (1 ray)" : "radius 0.5 (5 rays)", Us, Us / (Radius == 0.0f ? 1 : 5), Occluded, Pairs.size());
			}
		}
		std::printf("  a frame casts for up to Project AudioOcclusion.MaxSoundsPerFrame sounds, plus every sound started that frame\n");
	}

	CloseCurrentLevelDocument();
	World.ClearWorld();
	delete Level;
	World.WorldType = EWorldType::Editor;
	GCurrentProject->DataPath = OldDataPath;
	AssetSystem::Get().DataPath = OldDataPath;
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Latency: on the real device, silent

TEST_CASE_EXPLICIT(AudioBench, Latency)
{
	const AssetRef<Sound> Silence = MakePCM(1, 3.0, true);

	AudioSystem Audio(true);

	SDL_AudioSpec Spec{};
	int DeviceFrames = 0;
	if (SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &Spec, &DeviceFrames))
		std::printf("\nLatency: default output device %d Hz, %d channels, buffer %d frames (%.1f ms); audio driver %s\n",
			Spec.freq, Spec.channels, DeviceFrames, 1000.0 * DeviceFrames / std::max(Spec.freq, 1), SDL_GetCurrentAudioDriver());
	else
		std::printf("\nLatency: no device format: %s\n", SDL_GetError());

	// How often the callback mixes, and how much: a looping sound's playhead as it moves
	{
		HSoundPlayback Playback;
		Playback.bLoop = true;
		const HSoundHandle Handle = Audio.Play(Silence, Playback);
		Audio.Update();
		REQUIRE(WaitFor([&] { return Audio.GetPlaybackTime(Handle) > 0.0; }, 2.0));

		std::vector<double> Intervals, Advances;
		double LastTime = Audio.GetPlaybackTime(Handle);
		auto LastChange = Clock::now();
		const auto Start = Clock::now();
		while (SecondsSince(Start) < 2.0)
		{
			const double Time = Audio.GetPlaybackTime(Handle);
			if (Time != LastTime)
			{
				// The callback mixes its blocks back to back: changes within a millisecond are one callback
				const double Since = SecondsSince(LastChange) * 1000.0;
				double Advance = Time - LastTime;
				if (Advance < 0.0)
					Advance += Silence->GetDuration();
				if (Since > 1.0 || Advances.empty())
				{
					Intervals.push_back(Since);
					Advances.push_back(Advance * 1000.0);
				}
				else
				{
					Advances.back() += Advance * 1000.0;
				}
				LastTime = Time;
				LastChange = Clock::now();
			}
			std::this_thread::yield();
		}
		Audio.Stop(Handle);
		Audio.Update();
		std::printf("  callback: every %.1f ms (median, max %.1f), mixing %.1f ms of audio each\n", Median(Intervals), Max(Intervals), Median(Advances));
	}

	// Update to mixed: from the Update that starts a sound to the callback that mixed its first block
	std::vector<double> Latencies;
	for (int i = 0; i < 40; i++)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(7 + (i * 13) % 31)); // somewhere in the callback's cycle
		const HSoundHandle Handle = Audio.Play(Silence);
		const auto Start = Clock::now();
		Audio.Update();
		if (!WaitFor([&] { return Audio.GetPlaybackTime(Handle) > 0.0; }, 2.0))
			break;
		Latencies.push_back(SecondsSince(Start) * 1000.0);
		Audio.Stop(Handle);
		Audio.Update();
	}
	std::sort(Latencies.begin(), Latencies.end());
	if (!Latencies.empty())
		std::printf("  Update -> mixed: min %.1f, median %.1f, max %.1f ms (%zu plays)\n", Latencies.front(), Median(Latencies), Latencies.back(), Latencies.size());
	std::printf("  then heard after what is queued ahead of it: SDL's stream and the device buffer above, and the OS mixer\n");
	std::printf("  a Play in the frame waits for that frame's end (EndFrame's Update) first\n");
}

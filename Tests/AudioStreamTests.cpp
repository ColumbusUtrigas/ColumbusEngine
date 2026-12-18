#include "TestFramework.h"

#include "Audio/AudioAssets.h"
#include "Audio/AudioSystem.h"
#include "Core/Asset.h"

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

using namespace Columbus;

// Sound import (formats, load modes, resampling) and plays decoded as they go. A sound kept
// encoded in memory or streamed from its .cas must mix exactly as the same .cas decompressed on
// load: from its start, from a start time, and round a loop. Audio without a device mixes when the
// test renders; the stream thread decodes meanwhile, so each render waits for enough first.

namespace
{

	bool WaitFor(const std::function<bool()>& Condition, double Seconds = 10.0)
	{
		const auto End = std::chrono::steady_clock::now() + std::chrono::duration<double>(Seconds);
		while (!Condition())
		{
			if (std::chrono::steady_clock::now() > End)
				return false;
			std::this_thread::sleep_for(std::chrono::microseconds(200));
		}
		return true;
	}

	void PutU16(std::vector<u8>& Out, u16 Value) { Out.push_back(u8(Value)); Out.push_back(u8(Value >> 8)); }
	void PutU32(std::vector<u8>& Out, u32 Value) { PutU16(Out, u16(Value)); PutU16(Out, u16(Value >> 16)); }

	std::filesystem::path TestFolder()
	{
		const std::filesystem::path Folder = Testing::GetTempDirectory() / "SoundImport";
		std::filesystem::create_directories(Folder);
		return Folder;
	}

	// A 16-bit .wav source of Frames frames of a tone, different in each channel
	std::string WriteToneWav(const char* Name, u32 SampleRate, u16 Channels, u32 Frames)
	{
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
		for (u32 Frame = 0; Frame < Frames; Frame++)
			for (u16 Channel = 0; Channel < Channels; Channel++)
				PutU16(Out, u16(i16(12000.0 * sin(Frame * (0.03 + Channel * 0.011)) + 3000.0 * sin(Frame * 0.0021))));

		const std::filesystem::path Path = TestFolder() / Name;
		std::ofstream(Path, std::ios::binary).write(reinterpret_cast<const char*>(Out.data()), Out.size());
		return Path.string();
	}

	SoundImportSettings MakeSettings(ESoundFormat Format, ESoundLoadMode LoadMode)
	{
		SoundImportSettings Settings;
		Settings.Format   = Format;
		Settings.LoadMode = LoadMode;
		return Settings;
	}

	// Imports Source as a .cas named Name, and loads it into the asset system
	AssetRef<Sound> ImportClip(const std::string& Source, const char* Name, const SoundImportSettings* Settings)
	{
		static int Counter = 0;
		std::unique_ptr<Sound> Imported(ImportSoundFromSource(Source.c_str(), Settings));
		if (Imported == nullptr)
			return {};

		const std::string Path = (TestFolder() / Name).string();
		if (!SaveSoundAsset(*Imported, Path.c_str()))
			return {};

		Sound* Loaded = LoadSoundAsset(Path.c_str());
		if (Loaded == nullptr)
			return {};
		return AssetSystem::Get().RegisterAssetRef(Loaded, "SoundImportTests/" + std::to_string(Counter++) + Name);
	}

	// The same .cas loaded with another load mode
	AssetRef<Sound> LoadAs(const AssetRef<Sound>& Clip, ESoundLoadMode LoadMode)
	{
		static int Counter = 0;
		std::unique_ptr<Sound> Copy(LoadSoundAsset(Clip->FilePath.c_str()));
		if (Copy == nullptr)
			return {};
		Copy->ImportSettings.LoadMode = LoadMode;
		if (!PrepareSoundForPlayback(*Copy))
			return {};
		return AssetSystem::Get().RegisterAssetRef(Copy.release(), "SoundImportTests/As" + std::to_string(Counter++));
	}

	// Renders Frames, waiting before each block for a sound decoded as it goes to have it
	std::vector<float> RenderWaiting(AudioSystem& Audio, HSoundHandle Handle, u32 Frames, bool* bStarved = nullptr)
	{
		std::vector<float> Out(Frames * 2);
		for (u32 Done = 0; Done < Frames; )
		{
			const u32 Count = std::min(Frames - Done, 256u);
			const bool bReady = WaitFor([&] { return !Audio.IsPlaying(Handle) || Audio.GetBufferedTime(Handle) >= 0.02; });
			if (!bReady && bStarved != nullptr)
				*bStarved = true;
			Audio.Render(Out.data() + Done * 2, Count);
			Done += Count;
		}
		return Out;
	}

	float MaxDifference(const std::vector<float>& A, const std::vector<float>& B)
	{
		float Max = A.size() == B.size() ? 0.0f : 1.0f;
		for (size_t i = 0; i < std::min(A.size(), B.size()); i++)
			Max = std::max(Max, fabsf(A[i] - B[i]));
		return Max;
	}

	struct HPlayResult
	{
		std::vector<float> Out;
		double Time     = 0.0;
		bool   bPlaying = false;
		bool   bStarved = false;
	};

	HPlayResult PlayAndRender(const AssetRef<Sound>& Clip, const HSoundPlayback& Playback, const HSoundPlay& Play, u32 Frames)
	{
		HPlayResult Result;
		AudioSystem Audio(false);
		const HSoundHandle Handle = Audio.Play(Clip, Playback, Play);
		Audio.Update();
		Result.Out = RenderWaiting(Audio, Handle, Frames, &Result.bStarved);
		Audio.Update();
		Result.Time     = Audio.GetPlaybackTime(Handle);
		Result.bPlaying = Audio.IsPlaying(Handle);
		return Result;
	}

	// Plays Clip decompressed on load, kept in memory, and streamed, the same three ways, and
	// checks they mix the same. Tolerance: round a loop a decoded sound wraps its cursor and one
	// decoded as it goes counts on, so they round apart by a hair.
	void CheckLoadModesAgree(const AssetRef<Sound>& Clip)
	{
		AssetRef<Sound> Decoded  = LoadAs(Clip, ESoundLoadMode::DecompressOnLoad);
		AssetRef<Sound> InMemory = LoadAs(Clip, ESoundLoadMode::CompressedInMemory);
		AssetRef<Sound> Streamed = LoadAs(Clip, ESoundLoadMode::Streamed);
		REQUIRE(Decoded.IsValid() && InMemory.IsValid() && Streamed.IsValid());
		CHECK(!Decoded->IsEncoded() && Streamed->IsStreamed());
		CHECK_MSG(InMemory->IsEncoded() == (Clip->Format != ESoundFormat::PCM), "PCM in memory is just decoded");

		const float Duration = (float)Clip->GetDuration();
		struct HCase { float Start; bool bLoop; float Pitch; u32 Frames; };
		const HCase Cases[] = {
			{ 0.0f, false, 1.0f, u32((Duration + 0.1f) * 48000) },  // to the end and past it
			{ Duration * 0.55f, false, 1.0f, 24000 },                // from a start time
			{ Duration - 0.3f, true, 1.37f, 48000 },                 // round a loop, pitched
		};
		for (const HCase& Case : Cases)
		{
			HSoundPlayback Playback;
			Playback.bLoop = Case.bLoop;
			Playback.Pitch = Case.Pitch;
			HSoundPlay Play;
			Play.StartTime = Case.Start;

			const HPlayResult Reference = PlayAndRender(Decoded, Playback, Play, Case.Frames);
			for (const AssetRef<Sound>* Other : { &InMemory, &Streamed })
			{
				const HPlayResult Result = PlayAndRender(*Other, Playback, Play, Case.Frames);
				const float Max = MaxDifference(Reference.Out, Result.Out);
				if (Max >= 1e-5f)
					std::printf("  %s from %.3f s%s: differs by %g\n", (*Other)->IsStreamed() ? "streamed" : "in memory", Case.Start, Case.bLoop ? ", looping" : "", Max);
				CHECK(Max < 1e-5f);
				CHECK(!Result.bStarved);
				CHECK(Result.bPlaying == Reference.bPlaying);
				CHECK(fabs(Result.Time - Reference.Time) < 1e-6);
			}
		}
	}

	// Signal to noise of B against A, in dB
	double SignalToNoise(const std::vector<i16>& A, const std::vector<i16>& B)
	{
		double Signal = 0.0, Noise = 0.0;
		for (size_t i = 0; i < std::min(A.size(), B.size()); i++)
		{
			Signal += double(A[i]) * A[i];
			Noise  += double(A[i] - B[i]) * (A[i] - B[i]);
		}
		return 10.0 * log10(Signal / std::max(Noise, 1.0));
	}

	std::vector<i16> DecodeSource(const std::string& Path)
	{
		Sound Source;
		DecodeSoundFile(Path.c_str(), Source);
		return std::vector<i16>(Source.GetSamples(), Source.GetSamples() + Source.GetFrameCount() * Source.Channels);
	}

}

TEST_CASE(Audio, ImportDefaultsByLength)
{
	const SoundImportSettings Short = GetDefaultSoundImportSettings(3.0);
	const SoundImportSettings Long  = GetDefaultSoundImportSettings(15.0);
	CHECK(Short.Format == ESoundFormat::ADPCM && Short.LoadMode == ESoundLoadMode::CompressedInMemory);
	CHECK(Long.Format == ESoundFormat::Vorbis && Long.LoadMode == ESoundLoadMode::Streamed);

	const std::string Source = WriteToneWav("Defaults.wav", 44100, 1, 44100);
	AssetRef<Sound> Clip = ImportClip(Source, "Defaults.cas", nullptr);
	REQUIRE(Clip.IsValid());
	CHECK(Clip->Format == ESoundFormat::ADPCM && Clip->IsEncoded() && !Clip->IsStreamed());
	CHECK_MSG(Clip->GetLoadedSize() < 44100 * 2 / 3, "a quarter of PCM, about");
	CHECK_MSG(Clip->Source.IsInFile(), "the source stays in the file");

	std::unique_ptr<Sound> Raw(LoadSoundAsset(Source.c_str()));
	REQUIRE(Raw != nullptr);
	CHECK_MSG(!Raw->IsEncoded() && Raw->GetFrameCount() == 44100, "a sound file in Data is decoded on load");
}

TEST_CASE(Audio, ImportsPCMAndPlaysItEveryWay)
{
	const std::string Source = WriteToneWav("Pcm.wav", 44100, 2, 44100 * 2);
	const SoundImportSettings Settings = MakeSettings(ESoundFormat::PCM, ESoundLoadMode::Streamed);
	AssetRef<Sound> Clip = ImportClip(Source, "Pcm.cas", &Settings);
	REQUIRE(Clip.IsValid() && Clip->IsStreamed());
	CHECK(Clip->GetLoadedSize() == 0);

	std::vector<i16> Decoded;
	REQUIRE(DecodeSoundToPCM(*Clip.Get(), Decoded));
	CHECK_MSG(Decoded == DecodeSource(Source), "PCM is the source as it is");
	CheckLoadModesAgree(Clip);
}

TEST_CASE(Audio, ImportsADPCMAndPlaysItEveryWay)
{
	const std::string Source = WriteToneWav("Adpcm.wav", 44100, 2, 44100 * 2 + 77);
	const SoundImportSettings Settings = MakeSettings(ESoundFormat::ADPCM, ESoundLoadMode::CompressedInMemory);
	AssetRef<Sound> Clip = ImportClip(Source, "Adpcm.cas", &Settings);
	REQUIRE(Clip.IsValid() && Clip->IsEncoded());
	CHECK(Clip->GetFrameCount() == 44100 * 2 + 77);

	std::vector<i16> Decoded;
	REQUIRE(DecodeSoundToPCM(*Clip.Get(), Decoded));
	const double Quality = SignalToNoise(DecodeSource(Source), Decoded);
	std::printf("  ADPCM: %.1f dB signal to noise\n", Quality);
	CHECK(Quality > 30.0);
	CheckLoadModesAgree(Clip);
}

TEST_CASE(Audio, ImportsVorbisAndPlaysItEveryWay)
{
	const std::string Source = WriteToneWav("Vorbis.wav", 44100, 2, 44100 * 3 + 123);
	SoundImportSettings Settings = MakeSettings(ESoundFormat::Vorbis, ESoundLoadMode::Streamed);
	Settings.Quality = 0.6f;
	AssetRef<Sound> Clip = ImportClip(Source, "Vorbis.cas", &Settings);
	REQUIRE(Clip.IsValid() && Clip->IsStreamed());
	CHECK(Clip->GetFrameCount() == 44100 * 3 + 123);
	CHECK(!Clip->SeekTable.empty());

	std::vector<i16> Decoded;
	REQUIRE(DecodeSoundToPCM(*Clip.Get(), Decoded));
	CHECK(Decoded.size() == (44100 * 3 + 123) * 2);
	const double Quality = SignalToNoise(DecodeSource(Source), Decoded);
	std::printf("  Vorbis: %.1f dB signal to noise, %.1f KB for %.1f MB of PCM\n", Quality, Clip->Data.GetStoredSize() / 1024.0, Decoded.size() * 2 / (1024.0 * 1024.0));
	CHECK(Quality > 20.0);
	CheckLoadModesAgree(Clip);
}

TEST_CASE(Audio, ImportResamplesAndMixesToMono)
{
	const std::string Source = WriteToneWav("Rate.wav", 96000, 2, 96000);
	SoundImportSettings Settings = MakeSettings(ESoundFormat::PCM, ESoundLoadMode::DecompressOnLoad);
	Settings.MaxSampleRate = 32000;
	Settings.bForceMono    = true;
	AssetRef<Sound> Clip = ImportClip(Source, "Rate.cas", &Settings);
	REQUIRE(Clip.IsValid());
	CHECK(Clip->SampleRate == 32000 && Clip->Channels == 1);
	CHECK(std::abs((long long)Clip->GetFrameCount() - 32000) <= 64);
	CHECK(fabs(Clip->GetDuration() - 1.0) < 0.002);

	Settings.MaxSampleRate = 192000;
	AssetRef<Sound> Kept = ImportClip(Source, "RateKept.cas", &Settings);
	REQUIRE(Kept.IsValid());
	CHECK_MSG(Kept->SampleRate == 96000, "never resampled up");
}

TEST_CASE(Audio, ReimportsFromTheSourceItKeeps)
{
	const std::string Source = WriteToneWav("Again.wav", 44100, 1, 44100);
	const SoundImportSettings Settings = MakeSettings(ESoundFormat::ADPCM, ESoundLoadMode::CompressedInMemory);
	AssetRef<Sound> Clip = ImportClip(Source, "Again.cas", &Settings);
	REQUIRE(Clip.IsValid());

	// The source file goes: the .cas has its own
	std::filesystem::remove(Source);
	SoundImportSettings Vorbis = MakeSettings(ESoundFormat::Vorbis, ESoundLoadMode::Streamed);
	std::unique_ptr<Sound> Again(ReimportSound(*Clip.Get(), Vorbis));
	REQUIRE(Again != nullptr);
	CHECK(Again->Format == ESoundFormat::Vorbis && Again->ImportSettings.LoadMode == ESoundLoadMode::Streamed);
	CHECK(Again->GetFrameCount() == 44100 && Again->Settings.Volume == Clip->Settings.Volume);
	CHECK_MSG(Again->IsEncoded() && !Again->IsStreamed(), "plays from memory until saved");

	// Saved and loaded, the source goes along
	const std::string Path = (TestFolder() / "Again2.cas").string();
	REQUIRE(SaveSoundAsset(*Again, Path.c_str()));
	std::unique_ptr<Sound> Loaded(LoadSoundAsset(Path.c_str()));
	REQUIRE(Loaded != nullptr);
	CHECK(Loaded->IsStreamed() && Loaded->Source.GetStoredSize() == Clip->Source.GetStoredSize());

	// A loaded sound saves whole: its blobs are read from its own file first
	Loaded->Settings.Volume = 0.5f;
	REQUIRE(SaveSoundAsset(*Loaded, Path.c_str()));
	std::unique_ptr<Sound> Resaved(LoadSoundAsset(Path.c_str()));
	REQUIRE(Resaved != nullptr);
	CHECK(Resaved->Settings.Volume == 0.5f && Resaved->Source.GetStoredSize() == Clip->Source.GetStoredSize());
	std::vector<i16> A, B;
	CHECK(DecodeSoundToPCM(*Again, A) && DecodeSoundToPCM(*Resaved, B) && A == B);
}

TEST_CASE(Audio, StreamsStarveSilentlyAndCatchUp)
{
	const std::string Source = WriteToneWav("Starve.wav", 48000, 1, 48000 * 2);
	const SoundImportSettings Settings = MakeSettings(ESoundFormat::PCM, ESoundLoadMode::Streamed);
	AssetRef<Sound> Streamed = ImportClip(Source, "Starve.cas", &Settings);
	REQUIRE(Streamed.IsValid() && Streamed->IsStreamed());

	AudioSystem Audio(false);
	Audio.PauseStreaming(true);
	const HSoundHandle Handle = Audio.Play(Streamed);
	Audio.Update();

	std::vector<float> Starved(4096 * 2);
	Audio.Render(Starved.data(), 4096);
	CHECK_MSG(std::all_of(Starved.begin(), Starved.end(), [](float Value) { return Value == 0.0f; }), "silent while nothing is read");
	CHECK(Audio.IsPlaying(Handle) && Audio.GetPlaybackTime(Handle) == 0.0 && Audio.GetBufferedTime(Handle) == 0.0);

	Audio.PauseStreaming(false);
	REQUIRE(WaitFor([&] { return Audio.GetBufferedTime(Handle) >= 0.1; }));
	const std::vector<float> Playing = RenderWaiting(Audio, Handle, 4800);
	CHECK_MSG(Playing[200] != 0.0f, "plays from its start once the data is in");
	CHECK(fabs(Audio.GetPlaybackTime(Handle) - 0.1) < 0.001);

	// Stopping a starved sound doesn't wait for its data
	Audio.PauseStreaming(true);
	std::vector<float> Rest(48000 * 2);
	Audio.Render(Rest.data(), 48000); // plays out what is read, then starves
	Audio.Stop(Handle);
	Audio.Update();
	Audio.Render(Rest.data(), 1024);
	Audio.Update();
	Audio.Update();
	CHECK(Audio.GetPlayingCount() == 0);
	Audio.PauseStreaming(false);
}

// Importing real sound files with their defaults, then every load mode against decoding on load:
//   set COLUMBUS_TEST_SOUND_DIR=<folder> && EngineTests --filter Audio.ImportsSoundFiles
TEST_CASE_EXPLICIT(Audio, ImportsSoundFiles)
{
#pragma warning(suppress: 4996)
	const char* Folder = std::getenv("COLUMBUS_TEST_SOUND_DIR");
	if (Folder == nullptr)
	{
		std::printf("COLUMBUS_TEST_SOUND_DIR isn't set: nothing to import\n");
		return;
	}

	int Files = 0;
	for (const auto& Entry : std::filesystem::directory_iterator(Folder))
	{
		const std::string Extension = Entry.path().extension().string();
		if (Extension != ".ogg" && Extension != ".mp3" && Extension != ".wav")
			continue;

		const auto Start = std::chrono::steady_clock::now();
		AssetRef<Sound> Clip = ImportClip(Entry.path().string(), (Entry.path().stem().string() + ".cas").c_str(), nullptr);
		const double Seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - Start).count();
		REQUIRE(Clip.IsValid());
		Files++;

		std::printf("%s: %.1f s of audio, %s %s, %.2f MB source, %.2f MB stored, imported in %.1f s\n", Entry.path().filename().string().c_str(),
			Clip->GetDuration(), Clip->Format == ESoundFormat::Vorbis ? "Vorbis" : Clip->Format == ESoundFormat::ADPCM ? "ADPCM" : "PCM",
			Clip->IsStreamed() ? "streamed" : "in memory", Clip->Source.GetStoredSize() / 1048576.0, Clip->Data.GetStoredSize() / 1048576.0, Seconds);
		CheckLoadModesAgree(Clip);
	}
	CHECK(Files > 0);
}

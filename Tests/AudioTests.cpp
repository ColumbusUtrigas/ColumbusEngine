#include "TestFramework.h"

#include "Audio/AudioAssets.h"
#include "Audio/AudioSystem.h"
#include "Audio/SoundEmitter.h"
#include "Core/Asset.h"
#include "Core/Serialisation.h"
#include "Graphics/World.h"
#include "Physics/Rigidbody.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace Columbus;

// Audio without a device: AudioSystem(false) mixes only when Render is called, on the test thread,
// which then plays the part of the audio thread.

namespace
{

	bool Near(float A, float B, float Tolerance = 0.002f) { return fabsf(A - B) < Tolerance; }

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Sounds

	void PutU16(std::vector<u8>& Out, u16 Value) { Out.push_back(u8(Value)); Out.push_back(u8(Value >> 8)); }
	void PutU32(std::vector<u8>& Out, u32 Value) { PutU16(Out, u16(Value)); PutU16(Out, u16(Value >> 16)); }

	// A .wav file in memory. Extensible writes WAVE_FORMAT_EXTENSIBLE with Format as its sub-format.
	std::vector<u8> MakeWav(u16 Format, u16 Channels, u32 SampleRate, u16 Bits, const std::vector<u8>& Data, bool bExtensible = false)
	{
		const u32 FormatSize = bExtensible ? 40 : 16;
		const u16 BlockAlign = u16(Channels * Bits / 8);

		std::vector<u8> Out;
		Out.insert(Out.end(), { 'R', 'I', 'F', 'F' });
		PutU32(Out, u32(4 + 8 + FormatSize + 8 + Data.size()));
		Out.insert(Out.end(), { 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ' });
		PutU32(Out, FormatSize);
		PutU16(Out, bExtensible ? 0xFFFE : Format);
		PutU16(Out, Channels);
		PutU32(Out, SampleRate);
		PutU32(Out, SampleRate * BlockAlign);
		PutU16(Out, BlockAlign);
		PutU16(Out, Bits);

		if (bExtensible)
		{
			PutU16(Out, 22);     // extension size
			PutU16(Out, Bits);   // valid bits
			PutU32(Out, 0);      // channel mask
			PutU16(Out, Format); // sub-format GUID: the format code, then the fixed rest
			Out.insert(Out.end(), { 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 });
		}

		// An unknown chunk before the data, which decoding must skip
		Out.insert(Out.end(), { 'L', 'I', 'S', 'T' });
		PutU32(Out, 3);
		Out.insert(Out.end(), { 1, 2, 3, 0 }); // odd size, padded

		Out.insert(Out.end(), { 'd', 'a', 't', 'a' });
		PutU32(Out, u32(Data.size()));
		Out.insert(Out.end(), Data.begin(), Data.end());
		return Out;
	}

	std::vector<u8> Pcm16(std::initializer_list<i16> Samples)
	{
		std::vector<u8> Out;
		for (i16 Sample : Samples)
			PutU16(Out, u16(Sample));
		return Out;
	}

	bool Decode(const std::vector<u8>& Bytes, Sound& Out)
	{
		return DecodeSoundMemory(Bytes.data(), Bytes.size(), "test.wav", Out);
	}

	// A sound in the asset system holding Value in every sample, or alternating +Value and -Value.
	AssetRef<Sound> MakeSound(u32 SampleRate, u32 Channels, u64 Frames, i16 Value, bool bAlternate = false)
	{
		static int Counter = 0;
		char Path[64];
		snprintf(Path, sizeof(Path), "AudioTests/Sound%d", Counter++);

		Sound* Asset = new Sound();
		Asset->SampleRate = SampleRate;
		Asset->Channels   = Channels;
		Asset->Samples.Bytes.resize(Frames * Channels * sizeof(i16));

		i16* Samples = reinterpret_cast<i16*>(Asset->Samples.Data());
		for (u64 i = 0; i < Frames * Channels; i++)
		{
			const bool bNegative = bAlternate && ((i / Channels) % 2 == 1);
			Samples[i] = bNegative ? i16(-Value) : Value;
		}

		return AssetSystem::Get().RegisterAssetRef(Asset, Path);
	}

	// An event in the asset system playing Clips (each a second long, unless given)
	AssetRef<SoundEvent> MakeEvent(std::vector<AssetRef<Sound>> Clips, ESoundPickMode PickMode = ESoundPickMode::Random)
	{
		static int Counter = 0;
		SoundEvent* Event = new SoundEvent();
		Event->PickMode = PickMode;
		for (AssetRef<Sound>& Clip : Clips)
		{
			Event->Clips.emplace_back();
			Event->Clips.back().Clip = std::move(Clip);
		}
		return AssetSystem::Get().RegisterAssetRef(Event, "AudioTests/Event" + std::to_string(Counter++));
	}

	int PickedClip(const AudioSystem& Audio, HSoundHandle Handle, const SoundEvent& Event)
	{
		for (int i = 0; i < (int)Event.Clips.size(); i++)
			if (Audio.GetSound(Handle) == Event.Clips[i].Clip.Get())
				return i;
		return -1;
	}

	std::vector<float> Render(AudioSystem& Audio, u32 Frames)
	{
		std::vector<float> Out(Frames * 2);
		Audio.Render(Out.data(), Frames);
		return Out;
	}

	float PeakOf(const std::vector<float>& Samples, size_t First = 0)
	{
		float Peak = 0.0f;
		for (size_t i = First; i < Samples.size(); i++)
			Peak = std::max(Peak, fabsf(Samples[i]));
		return Peak;
	}

}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Data

TEST_CASE(Audio, DecodesWavFormats)
{
	Sound Pcm;
	REQUIRE(Decode(MakeWav(1, 1, 22050, 16, Pcm16({ 0, 1000, -1000, 32767 })), Pcm));
	CHECK(Pcm.SampleRate == 22050 && Pcm.Channels == 1 && Pcm.GetFrameCount() == 4);
	CHECK(Pcm.GetSamples()[1] == 1000 && Pcm.GetSamples()[2] == -1000 && Pcm.GetSamples()[3] == 32767);

	Sound Unsigned8;
	REQUIRE(Decode(MakeWav(1, 1, 8000, 8, { 128, 255, 0 }), Unsigned8));
	CHECK(Unsigned8.GetSamples()[0] == 0 && Unsigned8.GetSamples()[1] == 32512 && Unsigned8.GetSamples()[2] == -32768);

	Sound Bits24;
	REQUIRE(Decode(MakeWav(1, 1, 48000, 24, { 0x56, 0x34, 0x12 }), Bits24));
	CHECK(Bits24.GetSamples()[0] == 0x1234);

	std::vector<u8> FloatData(8);
	const float FloatSamples[2] = { 0.5f, -0.5f };
	memcpy(FloatData.data(), FloatSamples, sizeof(FloatSamples));
	Sound Float;
	REQUIRE(Decode(MakeWav(3, 2, 44100, 32, FloatData), Float));
	CHECK(Float.Channels == 2 && Float.GetFrameCount() == 1);
	CHECK(Float.GetSamples()[0] == 16384 && Float.GetSamples()[1] == -16384);

	Sound Quad;
	REQUIRE(Decode(MakeWav(1, 4, 48000, 16, Pcm16({ 1, 2, 3, 4, 5, 6, 7, 8 })), Quad));
	CHECK_MSG(Quad.Channels == 2 && Quad.GetFrameCount() == 2, "wider sounds keep their first two channels");
	CHECK(Quad.GetSamples()[0] == 1 && Quad.GetSamples()[1] == 2 && Quad.GetSamples()[2] == 5 && Quad.GetSamples()[3] == 6);

	Sound Extensible;
	REQUIRE(Decode(MakeWav(1, 1, 48000, 16, Pcm16({ 7, 8 }), true), Extensible));
	CHECK(Extensible.GetFrameCount() == 2 && Extensible.GetSamples()[1] == 8);
}

TEST_CASE(Audio, DecodesMSADPCM)
{
	// One mono block: predictor 0 (coefficients 256, 0), delta 16, samples 100 then 200, then
	// codes 0x10: +1 * 16 and +0. Expanded: 200, 100, then 100 + 16 = 116 and 116.
	std::vector<u8> Block = { 0 };
	PutU16(Block, 16);
	PutU16(Block, 100);
	PutU16(Block, 200);
	Block.push_back(0x10);

	std::vector<u8> Wav = MakeWav(2, 1, 22050, 4, Block);
	Wav[32] = u8(Block.size()); // block align, which MakeWav computes for PCM

	Sound Asset;
	REQUIRE(Decode(Wav, Asset));
	REQUIRE(Asset.GetFrameCount() == 4);
	CHECK(Asset.GetSamples()[0] == 200 && Asset.GetSamples()[1] == 100);
	CHECK(Asset.GetSamples()[2] == 116 && Asset.GetSamples()[3] == 116);
}

TEST_CASE(Audio, RejectsInvalidSounds)
{
	Sound Asset;
	const std::vector<u8> Garbage = { 'n', 'o', 'p', 'e', 0, 1, 2, 3 };
	CHECK(!Decode(Garbage, Asset));

	std::vector<u8> NoData = MakeWav(1, 1, 48000, 16, {});
	CHECK_MSG(!Decode(NoData, Asset), "a sound without samples is not valid");

	CHECK(!Decode(MakeWav(1, 1, 48000, 12, Pcm16({ 1 })), Asset));
}

TEST_CASE(Audio, SoundAssetRoundTrip)
{
	const std::filesystem::path Directory = Testing::GetTempDirectory() / "AudioRoundTrip";
	std::filesystem::create_directories(Directory);

	const std::filesystem::path WavPath = Directory / "tone.wav";
	{
		const std::vector<u8> Wav = MakeWav(1, 2, 44100, 16, Pcm16({ 1, -1, 2, -2, 3, -3 }));
		std::ofstream(WavPath, std::ios::binary).write(reinterpret_cast<const char*>(Wav.data()), Wav.size());
	}

	SoundImportSettings Settings;
	Settings.Format   = ESoundFormat::PCM;
	Settings.LoadMode = ESoundLoadMode::DecompressOnLoad;
	std::unique_ptr<Sound> Imported(ImportSoundFromSource(WavPath.string().c_str(), &Settings));
	REQUIRE(Imported != nullptr);
	Imported->Settings.Volume = 0.25f;

	const std::filesystem::path CasPath = Directory / "tone.cas";
	REQUIRE(SaveSoundAsset(*Imported, CasPath.string().c_str()));

	std::unique_ptr<Sound> Loaded(LoadSoundAsset(CasPath.string().c_str()));
	REQUIRE(Loaded != nullptr);
	CHECK(Loaded->SampleRate == 44100 && Loaded->Channels == 2 && Loaded->GetFrameCount() == 3);
	CHECK(Loaded->Settings.Volume == 0.25f);
	CHECK(Loaded->Samples.Bytes == Imported->Samples.Bytes);
	CHECK(!Loaded->SourcePath.empty());
	CHECK_MSG(Loaded->Source.IsInFile() && Loaded->Source.GetStoredSize() == std::filesystem::file_size(WavPath), "the source is kept, and left in the file");

	std::unique_ptr<Sound> Raw(LoadSoundAsset(WavPath.string().c_str()));
	REQUIRE_MSG(Raw != nullptr, "source files in Data load as they are");
	CHECK(Raw->Samples.Bytes == Imported->Samples.Bytes);
}

TEST_CASE(Audio, SoundEventRoundTrip)
{
	const std::filesystem::path Directory = Testing::GetTempDirectory() / "AudioRoundTrip";
	std::filesystem::create_directories(Directory);

	SoundEvent Event;
	Event.Clips.resize(2);
	Event.Clips[0].Clip.Path   = "Audio/Footsteps/Step1.wav";
	Event.Clips[1].Clip.Path   = "Audio/Footsteps/Step2.wav";
	Event.Clips[1].Weight      = 3.0f;
	Event.PickMode             = ESoundPickMode::Sequential;
	Event.VolumeVariation      = 2.0f;
	Event.MaxInstances         = 4;
	Event.LimitMode            = ESoundLimitMode::Refuse;
	Event.Cooldown             = 0.1f;
	Event.Playback.Bus         = EAudioBus::Ambience;
	Event.Playback.Volume      = 0.5f;
	Event.Playback.bLoop       = true;
	Event.Playback.bSpatial    = true;
	Event.Playback.MaxDistance = 12.0f;

	const std::filesystem::path EventPath = Directory / "step.csnd";
	REQUIRE(SaveSoundEventAsset(Event, EventPath.string().c_str()));

	std::ifstream File(EventPath);
	nlohmann::json Json = nlohmann::json::parse(File, nullptr, false);
	REQUIRE(Json.is_object());

	SoundEvent Loaded;
	Reflection_DeserialiseStructJson(Loaded, Json);
	REQUIRE(Loaded.Clips.size() == 2);
	CHECK(Loaded.Clips[0].Clip.Path == Event.Clips[0].Clip.Path && Loaded.Clips[1].Clip.Path == Event.Clips[1].Clip.Path);
	CHECK(Loaded.Clips[0].Weight == 1.0f && Loaded.Clips[1].Weight == 3.0f);
	CHECK(Loaded.PickMode == ESoundPickMode::Sequential && Loaded.VolumeVariation == 2.0f);
	CHECK(Loaded.MaxInstances == 4 && Loaded.LimitMode == ESoundLimitMode::Refuse && Loaded.Cooldown == 0.1f);
	CHECK(Loaded.Playback.Bus == EAudioBus::Ambience && Loaded.Playback.Volume == 0.5f);
	CHECK(Loaded.Playback.bLoop && Loaded.Playback.bSpatial && Loaded.Playback.MaxDistance == 12.0f);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Mixing

///////////////////////////////////////////////////////////////////////////////////////////////////
// Events

TEST_CASE(Audio, EventsPickTheirClips)
{
	AudioSystem Audio(false);
	Audio.SetRandomSeed(7);
	const auto MakeClips = [] { return std::vector<AssetRef<Sound>>{ MakeSound(48000, 1, 4800, 1000), MakeSound(48000, 1, 4800, 1000), MakeSound(48000, 1, 4800, 1000) }; };

	// Sequential goes round in order
	AssetRef<SoundEvent> Sequential = MakeEvent(MakeClips(), ESoundPickMode::Sequential);
	for (int i = 0; i < 6; i++)
		CHECK(PickedClip(Audio, Audio.Play(Sequential), *Sequential.Get()) == i % 3);

	// RandomNoRepeat never plays the same clip twice in a row, and plays them all
	AssetRef<SoundEvent> NoRepeat = MakeEvent(MakeClips(), ESoundPickMode::RandomNoRepeat);
	int Last = -1, Counts[3] = {};
	bool bRepeated = false;
	for (int i = 0; i < 300; i++)
	{
		const int Pick = PickedClip(Audio, Audio.Play(NoRepeat), *NoRepeat.Get());
		REQUIRE(Pick >= 0);
		bRepeated = bRepeated || Pick == Last;
		Counts[Pick]++;
		Last = Pick;
	}
	CHECK(!bRepeated);
	CHECK(Counts[0] > 50 && Counts[1] > 50 && Counts[2] > 50);

	// Random follows the weights; a weight of 0 never plays
	AssetRef<SoundEvent> Weighted = MakeEvent(MakeClips(), ESoundPickMode::Random);
	Weighted->Clips[0].Weight = 3.0f;
	Weighted->Clips[1].Weight = 1.0f;
	Weighted->Clips[2].Weight = 0.0f;
	int WeightedCounts[3] = {};
	for (int i = 0; i < 4000; i++)
		WeightedCounts[std::max(PickedClip(Audio, Audio.Play(Weighted), *Weighted.Get()), 0)]++;
	CHECK(WeightedCounts[2] == 0);
	CHECK_MSG(WeightedCounts[0] > 2700 && WeightedCounts[0] < 3300, "about three quarters");

	// Clips that aren't loaded are skipped; with none, nothing plays
	AssetRef<SoundEvent> Empty = MakeEvent({});
	Empty->Clips.emplace_back();
	Empty->Clips.back().Clip.Path = "AudioTests/Missing.wav";
	CHECK(!Audio.IsPlaying(Audio.Play(Empty)));

	Audio.StopAll();
	Audio.Update();
}

TEST_CASE(Audio, EventsVaryEachPlay)
{
	AudioSystem Audio(false);
	Audio.SetRandomSeed(3);
	AssetRef<SoundEvent> Event = MakeEvent({ MakeSound(48000, 1, 48000, 16384) });
	Event->VolumeVariation = 6.0f;
	Event->PitchVariation  = 2.0f;

	// Pitch shows as the playhead's speed; volume as the level
	float MinPitch = 10.0f, MaxPitch = 0.0f, MinLevel = 10.0f, MaxLevel = 0.0f;
	for (int i = 0; i < 40; i++)
	{
		const HSoundHandle Handle = Audio.Play(Event);
		Audio.Update();
		const std::vector<float> Out = Render(Audio, 4800);
		const float Pitch = (float)Audio.GetPlaybackTime(Handle) / 0.1f;
		MinPitch = std::min(MinPitch, Pitch);
		MaxPitch = std::max(MaxPitch, Pitch);
		MinLevel = std::min(MinLevel, Out[2 * 4000]);
		MaxLevel = std::max(MaxLevel, Out[2 * 4000]);
		Audio.Stop(Handle);
		Audio.Update();
		Render(Audio, 512);
	}

	const float Semitone = powf(2.0f, 1.0f / 12.0f);
	CHECK(MinPitch >= 1.0f / (Semitone * Semitone) - 0.01f && MaxPitch <= Semitone * Semitone + 0.01f);
	CHECK_MSG(MinPitch < 0.95f && MaxPitch > 1.05f, "spread over the range");

	const float Full = 0.5f; // a 2D sound plays at its volume in both channels
	CHECK(MaxLevel <= Full + 0.01f && MinLevel >= Full * 0.5f - 0.01f); // 6 dB is half
	CHECK(MinLevel < Full * 0.8f);
}

TEST_CASE(Audio, EventsKeepToTheirLimitAndCooldown)
{
	AudioSystem Audio(false);
	AssetRef<SoundEvent> Event = MakeEvent({ MakeSound(48000, 1, 48000, 1000) });
	Event->MaxInstances = 2;

	const HSoundHandle First  = Audio.Play(Event);
	const HSoundHandle Second = Audio.Play(Event);
	const HSoundHandle Third  = Audio.Play(Event);
	CHECK_MSG(!Audio.IsPlaying(First) && Audio.IsPlaying(Second) && Audio.IsPlaying(Third), "the oldest is stolen");

	Event->LimitMode = ESoundLimitMode::Refuse;
	const HSoundHandle Fourth = Audio.Play(Event);
	CHECK_MSG(!Audio.IsPlaying(Fourth) && Audio.IsPlaying(Second) && Audio.IsPlaying(Third), "refused at the limit");

	Audio.Stop(Second);
	CHECK_MSG(Audio.IsPlaying(Audio.Play(Event)), "stopped instances don't count");

	Audio.StopAll();
	Audio.Update();

	Event->MaxInstances = 0;
	Event->Cooldown     = 10.0f;
	Event->Runtime      = {};
	CHECK(Audio.IsPlaying(Audio.Play(Event)));
	CHECK_MSG(!Audio.IsPlaying(Audio.Play(Event)), "within the cooldown");
	Event->Runtime.LastPlayTime -= 11.0;
	CHECK_MSG(Audio.IsPlaying(Audio.Play(Event)), "after it");

	Audio.StopAll();
	Audio.Update();
}

TEST_CASE(Audio, StartsPartWayAndReportsItsPlaybackTime)
{
	AudioSystem Audio(false);
	AssetRef<Sound> Clip = MakeSound(AudioSystem::SampleRate, 1, AudioSystem::SampleRate, 16384); // a second

	HSoundPlay Play;
	Play.StartTime = 0.5f;
	const HSoundHandle Handle = Audio.Play(Clip, {}, Play);
	Audio.Update();
	CHECK(Near((float)Audio.GetPlaybackTime(Handle), 0.5f));

	Render(Audio, 4800);
	CHECK_MSG(Near((float)Audio.GetPlaybackTime(Handle), 0.6f), "the playhead moves as it mixes");

	Render(Audio, 19200 + 512);
	Audio.Update();
	CHECK_MSG(!Audio.IsPlaying(Handle), "half a second is left from the start time");
	CHECK(Audio.GetPlaybackTime(Handle) == 0.0);

	// A looping sound starts within it, however far the start time is
	HSoundPlayback Loop;
	Loop.bLoop = true;
	Play.StartTime = 2.25f;
	const HSoundHandle Looping = Audio.Play(Clip, Loop, Play);
	Audio.Update();
	CHECK(Near((float)Audio.GetPlaybackTime(Looping), 0.25f));
}

TEST_CASE(Audio, PlaysToTheEndAndFrees)
{
	AudioSystem Audio(false);
	AssetRef<Sound> Clip = MakeSound(AudioSystem::SampleRate, 1, 1000, 16384);

	const HSoundHandle Handle = Audio.Play(Clip);
	CHECK(Audio.IsPlaying(Handle));
	Audio.Update();

	const std::vector<float> First = Render(Audio, 512);
	CHECK(Near(First[200], 0.5f) && Near(First[201], 0.5f));

	const std::vector<float> Second = Render(Audio, 1024);
	CHECK_MSG(Near(Second[2 * 400], 0.5f), "frame 912 still plays");
	CHECK_MSG(PeakOf(Second, 2 * 600) == 0.0f, "silent after the last frame");

	Audio.Update();
	CHECK(!Audio.IsPlaying(Handle));
	CHECK(Audio.GetPlayingCount() == 0);
}

TEST_CASE(Audio, ResamplesFromTheSoundsRate)
{
	AudioSystem Audio(false);
	AssetRef<Sound> Clip = MakeSound(AudioSystem::SampleRate / 2, 1, 100, 16384);

	Audio.Play(Clip);
	Audio.Update();

	const std::vector<float> Out = Render(Audio, 512);
	CHECK_MSG(Near(Out[2 * 190], 0.5f), "100 frames at half the rate last 200 output frames");
	CHECK(PeakOf(Out, 2 * 202) == 0.0f);
}

TEST_CASE(Audio, BusesSetVolumePauseAndLowPass)
{
	AudioSystem Audio(false);
	AssetRef<Sound> Clip = MakeSound(AudioSystem::SampleRate, 1, 4800, 16384);

	HSoundPlayback Loop;
	Loop.bLoop = true;
	Audio.Play(Clip, Loop);
	Audio.SetBusVolume(EAudioBus::SFX, 0.5f);
	Audio.Update();
	Render(Audio, 512); // the volume ramps over a block

	CHECK(Near(Render(Audio, 64)[10], 0.25f));

	Audio.SetBusPaused(EAudioBus::SFX, true);
	Audio.Update();
	CHECK(PeakOf(Render(Audio, 256)) == 0.0f);

	Audio.SetBusPaused(EAudioBus::SFX, false);
	Audio.SetBusVolume(EAudioBus::Master, 0.0f);
	Audio.Update();
	Render(Audio, 512);
	CHECK_MSG(PeakOf(Render(Audio, 256)) == 0.0f, "Master scales every bus");

	// The highest frequency there is, mostly removed by a low cutoff
	AudioSystem Filtered(false);
	AssetRef<Sound> Buzz = MakeSound(AudioSystem::SampleRate, 1, 4800, 16384, true);
	Filtered.Play(Buzz, Loop);
	Filtered.Update();
	CHECK(PeakOf(Render(Filtered, 256)) > 0.49f);

	Filtered.SetBusLowPass(EAudioBus::SFX, 200.0f);
	Filtered.Update();
	Render(Filtered, 1024);
	CHECK(PeakOf(Render(Filtered, 256)) < 0.05f);
}

TEST_CASE(Audio, StopFadesAndHandlesGoStale)
{
	AudioSystem Audio(false);
	AssetRef<Sound> Clip = MakeSound(AudioSystem::SampleRate, 1, 4800, 16384);

	HSoundPlayback Loop;
	Loop.bLoop = true;
	const HSoundHandle Handle = Audio.Play(Clip, Loop);
	Audio.Update();
	Render(Audio, 256);

	Audio.Stop(Handle, 0.01f);
	CHECK_MSG(!Audio.IsPlaying(Handle), "stale as soon as it is stopped");
	Audio.SetVolume(Handle, 2.0f); // does nothing
	Audio.Update();

	const std::vector<float> Fade = Render(Audio, 1024);
	CHECK_MSG(Fade[2 * 100] > 0.0f && Fade[2 * 100] < 0.5f, "fading over 480 frames");
	CHECK(PeakOf(Fade, 2 * 500) == 0.0f);

	Audio.Update();
	CHECK(Audio.GetPlayingCount() == 0);

	// A new sound may reuse the slot; the stale handle must not reach it
	const HSoundHandle Next = Audio.Play(Clip, Loop);
	Audio.Stop(Handle);
	CHECK(Audio.IsPlaying(Next));
	CHECK(!Audio.IsPlaying(HSoundHandle{}));
}

TEST_CASE(Audio, CommandsKeepTheirOrderAcrossUnappliedBatches)
{
	AudioSystem Audio(false);
	AssetRef<Sound> Clip = MakeSound(AudioSystem::SampleRate, 1, 4800, 16384);

	// Three frames' commands before the audio thread runs once: they join one batch, in order
	Audio.Play(Clip);
	Audio.SetBusVolume(EAudioBus::SFX, 0.0f);
	Audio.Update();
	Audio.SetBusVolume(EAudioBus::SFX, 0.3f);
	Audio.Update();
	Audio.SetBusVolume(EAudioBus::SFX, 1.0f);
	Audio.Update();

	Render(Audio, 512);
	CHECK(Near(Render(Audio, 64)[10], 0.5f));
}

TEST_CASE(Audio, SpatialSoundsPanAndAttenuate)
{
	AudioSystem Audio(false);
	AssetRef<Sound> Clip = MakeSound(AudioSystem::SampleRate, 1, 4800, 16384);

	HSoundPlayback Spatial;
	Spatial.bSpatial    = true;
	Spatial.MinDistance = 1.0f;
	Spatial.MaxDistance = 30.0f;

	HSoundPlay Right;
	Right.Position = Vector3(1, 0, 0); // the default listener looks down -Z, so +X is its right

	const HSoundHandle Handle = Audio.Play(Clip, Spatial, Right);
	Audio.Update();
	std::vector<float> Out = Render(Audio, 64);
	CHECK_MSG(Near(Out[21], 0.5f) && Near(Out[20], 0.0f), "fully right, at MinDistance");

	// Ahead at 10 units: centred, inverse distance faded toward MaxDistance
	Audio.SetPosition(Handle, Vector3(0, 0, -10));
	Audio.Update();
	Render(Audio, 512);
	Out = Render(Audio, 64);
	const float Expected = 0.5f * cosf(3.14159265f * 0.25f) * (1.0f / 10.0f) * (20.0f / 29.0f);
	CHECK(Near(Out[20], Expected, 0.0005f) && Near(Out[21], Expected, 0.0005f));

	Audio.SetPosition(Handle, Vector3(0, 0, -40));
	Audio.Update();
	Render(Audio, 512);
	CHECK_MSG(PeakOf(Render(Audio, 64)) == 0.0f, "silent beyond MaxDistance");
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// With the world: asset loading and things. In the World suite, which has the shared test world.

namespace
{

	void WriteFile(const std::filesystem::path& Path, const std::string& Text)
	{
		std::filesystem::create_directories(Path.parent_path());
		std::ofstream(Path, std::ios::binary) << Text;
	}

	void WriteWav(const std::filesystem::path& Path, i16 Value, u32 Frames)
	{
		std::vector<u8> Data;
		for (u32 i = 0; i < Frames; i++)
			PutU16(Data, u16(Value));

		const std::vector<u8> Wav = MakeWav(1, 1, AudioSystem::SampleRate, 16, Data);
		std::filesystem::create_directories(Path.parent_path());
		std::ofstream(Path, std::ios::binary).write(reinterpret_cast<const char*>(Wav.data()), Wav.size());
	}

}

TEST_CASE(World, AudioReloadWhilePlayingRetiresTheOldSound)
{
	EngineWorld& World = Testing::GetTestWorld();
	const std::filesystem::path Data = AssetSystem::Get().DataPath;
	WriteWav(Data / "AudioTests/Reload.wav", 16384, 4800);

	{
		AssetRef<Sound> Clip("AudioTests/Reload.wav");
		Clip.Resolve();
		REQUIRE(Clip.IsValid());
		const Sound* Old = Clip.Get();

		HSoundPlayback Loop;
		Loop.bLoop = true;
		const HSoundHandle Handle = World.Audio.Play(Clip, Loop);
		World.Audio.Update();
		std::vector<float> Out(512 * 2);
		World.Audio.Render(Out.data(), 512);

		WriteWav(Data / "AudioTests/Reload.wav", 8192, 4800);
		REQUIRE(AssetSystem::Get().ReloadAsset("AudioTests/Reload.wav"));
		CHECK(Clip.Get() != Old);
		CHECK_MSG(!World.Audio.IsPlaying(Handle), "the old sound's voice stops");

		World.Audio.Update();
		World.Audio.Render(Out.data(), 512);
		World.Audio.Update();
		CHECK(World.Audio.GetPlayingCount() == 0);

		World.Audio.Play(Clip);
		World.Audio.Update();
		World.Audio.Render(Out.data(), 64);
		CHECK_MSG(Near(Out[20], 0.25f), "the reloaded sound plays");
		World.Audio.StopAll();
	}

	// Let the stopped voices finish, freeing the retired sound
	std::vector<float> Out(1024 * 2);
	World.Audio.Update();
	World.Audio.Render(Out.data(), 1024);
	World.Audio.Update();
	CHECK(World.Audio.GetPlayingCount() == 0);
}

TEST_CASE(World, SoundEmitterPlaysItsEventInGameWorlds)
{
	EngineWorld& World = Testing::GetTestWorld();
	World.ClearWorld();
	World.Audio.Update();

	const std::filesystem::path Data = AssetSystem::Get().DataPath;
	WriteWav(Data / "AudioTests/Emitter.wav", 16384, 4800);
	WriteFile(Data / "AudioTests/Emitter.csnd", R"({
	"0_type_guid": "26F098D7-DB05-41F2-B255-B9D0FC85FC1A",
	"0_version": 2,
	"Clips": [ { "Clip": "D8CFCF19-4688-4039-BC40-81C4B796C254===AudioTests/Emitter.wav", "Weight": 1.0 } ],
	"Playback": { "Bus": "Ambience", "Volume": 1.0, "Pitch": 1.0, "bLoop": true, "bSpatial": true, "MinDistance": 2.0, "MaxDistance": 20.0 }
})");

	AssetRef<SoundEvent> Event("AudioTests/Emitter.csnd");
	Event.Resolve();
	REQUIRE(Event.IsValid());
	REQUIRE(Event->Clips.size() == 1);
	CHECK_MSG(Event->Clips[0].Clip.IsValid(), "clips in the list load with the event");
	CHECK(Event->Playback.Bus == EAudioBus::Ambience && Event->Playback.bLoop && Event->Playback.MinDistance == 2.0f);

	auto AddEmitter = [&]()
	{
		ASoundEmitter* Emitter = new ASoundEmitter();
		Emitter->World = &World;
		Emitter->Name  = "Emitter";
		Emitter->Guid  = HGuid();
		Emitter->Event = Event;
		return World.AddThing(Emitter);
	};

	const HStableThingId EditorEmitter = AddEmitter();
	CHECK_MSG(World.Audio.GetPlayingCount() == 0, "editor worlds don't auto-play");
	World.DeleteThing(EditorEmitter);

	World.WorldType = EWorldType::Game;
	const HStableThingId GameEmitter = AddEmitter();
	World.WorldType = EWorldType::Editor;
	CHECK(World.Audio.GetPlayingCount() == 1);

	World.DeleteThing(GameEmitter);
	World.Audio.Update();
	std::vector<float> Out(1024 * 2);
	World.Audio.Render(Out.data(), 1024);
	World.Audio.Update();
	CHECK_MSG(World.Audio.GetPlayingCount() == 0, "destroying the emitter stops its sound");
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// DSP: low-pass, distance curves, air absorption, Doppler, reverb

TEST_CASE(Audio, SoundsLowPass)
{
	AudioSystem Audio(false);
	AssetRef<Sound> Highs = MakeSound(AudioSystem::SampleRate, 1, 48000, 16384, true); // all at Nyquist
	AssetRef<Sound> Flat  = MakeSound(AudioSystem::SampleRate, 1, 48000, 16384);

	HSoundPlay Muffled;
	Muffled.LowPassHz = 1000.0f;
	const HSoundHandle High = Audio.Play(Highs, {}, Muffled);
	Audio.Update();
	Render(Audio, 512);
	CHECK_MSG(PeakOf(Render(Audio, 512)) < 0.005f, "highs are gone");

	Audio.SetLowPass(High, 0.0f);
	Audio.Update();
	Render(Audio, 512); // eases off over a block
	CHECK_MSG(Near(PeakOf(Render(Audio, 512)), 0.5f), "and back when it's off");
	Audio.Stop(High);

	const HSoundHandle Low = Audio.Play(Flat, {}, Muffled);
	Audio.Update();
	Render(Audio, 1024);
	std::vector<float> Out = Render(Audio, 64);
	CHECK_MSG(Near(Out[20], 0.5f) && Near(Out[21], 0.5f), "lows pass as they are");
	Audio.Stop(Low);
}

TEST_CASE(Audio, DistanceCurvesAndAirAbsorption)
{
	AssetRef<Sound> Flat  = MakeSound(AudioSystem::SampleRate, 1, 48000, 16384);
	AssetRef<Sound> Highs = MakeSound(AudioSystem::SampleRate, 1, 48000, 16384, true);

	// Ahead, halfway between MinDistance and MaxDistance
	const auto LevelAt = [](const AssetRef<Sound>& Clip, ESoundAttenuation Curve, float AirAbsorption)
	{
		AudioSystem Audio(false);
		HSoundPlayback Playback;
		Playback.bSpatial      = true;
		Playback.MinDistance   = 1.0f;
		Playback.MaxDistance   = 100.0f;
		Playback.Attenuation   = Curve;
		Playback.AirAbsorption = AirAbsorption;
		HSoundPlay Play;
		Play.Position = Vector3(0, 0, -50.5f);
		Audio.Play(Clip, Playback, Play);
		Audio.Update();
		Render(Audio, 2048);
		return PeakOf(Render(Audio, 512)) / (0.5f * cosf(3.14159265f * 0.25f));
	};

	CHECK(Near(LevelAt(Flat, ESoundAttenuation::Linear, 0.0f), 0.5f));
	CHECK(Near(LevelAt(Flat, ESoundAttenuation::LinearSquared, 0.0f), 0.25f));
	CHECK(Near(LevelAt(Flat, ESoundAttenuation::Inverse, 0.0f), 0.5f / 50.5f));
	CHECK_MSG(Near(LevelAt(Flat, ESoundAttenuation::Linear, 1.0f), 0.5f), "air takes the highs, not the level");

	const float Dry = LevelAt(Highs, ESoundAttenuation::Linear, 0.0f);
	const float Air = LevelAt(Highs, ESoundAttenuation::Linear, 1.0f);
	CHECK(Near(Dry, 0.5f));
	CHECK_MSG(Air < Dry * 0.25f, "50 m of air muffles");
}

TEST_CASE(Audio, DopplerShiftsMovingSounds)
{
	AudioSystem Audio(false);
	AssetRef<Sound> Clip = MakeSound(AudioSystem::SampleRate, 1, 48000 * 10, 16384);

	HSoundPlayback Playback;
	Playback.bSpatial    = true;
	Playback.MaxDistance = 200.0f;
	HSoundPlay Play;
	Play.Position = Vector3(0, 0, -20);

	// How fast it plays over a second, from now
	const auto MeasureRate = [&](HSoundHandle Handle)
	{
		Render(Audio, 512); // the pitch ramps over a block
		const double Start = Audio.GetPlaybackTime(Handle);
		Render(Audio, 48000);
		return Audio.GetPlaybackTime(Handle) - Start;
	};

	const HSoundHandle Handle = Audio.Play(Clip, Playback, Play);
	Audio.Update(0.1f);
	CHECK_MSG(fabs(MeasureRate(Handle) - 1.0) < 0.001, "still: as it is");

	// Toward the listener at a tenth of the speed of sound
	Audio.SetPosition(Handle, Vector3(0, 0, -20 + 3.43f));
	Audio.Update(0.1f);
	CHECK(fabs(MeasureRate(Handle) - 343.0 / (343.0 - 34.3)) < 0.002);

	// The listener chasing it away as fast: no shift
	HAudioListener Listener;
	Listener.Position = Vector3(0, 0, 3.43f);
	Audio.SetListener(Listener);
	Audio.SetPosition(Handle, Vector3(0, 0, -20 + 3.43f * 2));
	Audio.Update(0.1f);
	CHECK(fabs(MeasureRate(Handle) - 1.0) < 0.002);

	// A jump is no speed
	Audio.SetPosition(Handle, Vector3(0, 0, -150));
	Audio.Update(0.1f);
	CHECK(fabs(MeasureRate(Handle) - 1.0) < 0.002);
}

TEST_CASE(Audio, ReverbRingsOnFromWorldBuses)
{
	AssetRef<Sound> Clip = MakeSound(AudioSystem::SampleRate, 1, 4800, 16384);

	// The peak after the sound has ended
	const auto TailOf = [&](HAudioReverbSettings Reverb, EAudioBus Bus, float Send)
	{
		AudioSystem Audio(false);
		Audio.SetReverb(Reverb);
		HSoundPlayback Playback;
		Playback.Bus        = Bus;
		Playback.ReverbSend = Send;
		Audio.Play(Clip, Playback);
		Audio.Update();
		Render(Audio, 4800 + 512);
		Audio.Update();
		CHECK(Audio.GetPlayingCount() == 0);
		return PeakOf(Render(Audio, 4800));
	};

	HAudioReverbSettings Hall;
	Hall.Level = 1.0f;
	Hall.Size  = 0.8f;

	CHECK_MSG(TailOf(Hall, EAudioBus::SFX, 1.0f) > 0.005f, "the hall rings on");
	CHECK_MSG(TailOf({}, EAudioBus::SFX, 1.0f) == 0.0f, "no reverb set: dry");
	CHECK_MSG(TailOf(Hall, EAudioBus::SFX, 0.0f) == 0.0f, "a sound that sends nothing");
	CHECK_MSG(TailOf(Hall, EAudioBus::Music, 1.0f) == 0.0f, "music isn't in the room");
	CHECK_MSG(TailOf(Hall, EAudioBus::UI, 1.0f) == 0.0f, "nor is the UI");
}

TEST_CASE(World, ReverbVolumesBlendAtTheListener)
{
	EngineWorld& World = Testing::GetTestWorld();
	World.ClearWorld();

	auto AddVolume = [&](Vector3 Position, float Size, float Priority, float Level, float RoomSize, bool bInfinite = false)
	{
		AReverbVolume* Volume = new AReverbVolume();
		Volume->World           = &World;
		Volume->Name            = "Reverb";
		Volume->Guid            = HGuid();
		Volume->Trans.Position  = Position;
		Volume->Trans.Scale     = Vector3(Size, Size, Size);
		Volume->Priority        = Priority;
		Volume->BlendRadius     = 2.0f;
		Volume->bInfiniteExtent = bInfinite;
		Volume->Reverb.Level    = Level;
		Volume->Reverb.Size     = RoomSize;
		return World.AddThing(Volume);
	};

	const auto ReverbAt = [&](Vector3 Point)
	{
		World.MainView.CameraCur.Pos = Point;
		World.EndFrame();
		return World.Audio.GetReverb();
	};

	const HStableThingId Hall = AddVolume(Vector3(0, 0, 0), 40.0f, 0.0f, 0.2f, 0.9f);
	const HStableThingId Room = AddVolume(Vector3(10, 0, 0), 4.0f, 1.0f, 0.6f, 0.2f);

	HAudioReverbSettings Reverb = ReverbAt(Vector3(-10, 0, 0));
	CHECK_MSG(Near(Reverb.Level, 0.2f) && Near(Reverb.Size, 0.9f), "in the hall");

	Reverb = ReverbAt(Vector3(10, 0, 0));
	CHECK_MSG(Near(Reverb.Level, 0.6f) && Near(Reverb.Size, 0.2f), "the room inside it wins");

	Reverb = ReverbAt(Vector3(13, 0, 0)); // a metre out of the room, its radius is 2
	CHECK_MSG(Near(Reverb.Level, 0.4f) && Near(Reverb.Size, 0.55f), "halfway out of the room");

	Reverb = ReverbAt(Vector3(21, 0, 0)); // a metre out of the hall
	CHECK_MSG(Near(Reverb.Level, 0.1f) && Near(Reverb.Size, 0.9f), "fading into nothing keeps the hall's sound");

	CHECK_MSG(ReverbAt(Vector3(100, 0, 0)).Level == 0.0f, "outside: dry");

	World.DeleteThing(Room);
	World.DeleteThing(Hall);
	CHECK(ReverbAt(Vector3(10, 0, 0)).Level == 0.0f);
	World.MainView.CameraCur.Pos = Vector3(0, 0, 5);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Occlusion: the audio side (SetOcclusion), then the world's pass

TEST_CASE(Audio, OcclusionMufflesFromTheFirstSample)
{
	AssetRef<Sound> Flat  = MakeSound(AudioSystem::SampleRate, 1, 48000, 16384);
	AssetRef<Sound> Highs = MakeSound(AudioSystem::SampleRate, 1, 48000, 16384, true);

	HSoundPlayback Playback;
	Playback.bSpatial      = true;
	Playback.MinDistance   = 10.0f; // full volume where it is
	Playback.AirAbsorption = 0.0f;
	HSoundPlay Ahead;
	Ahead.Position = Vector3(0, 0, -5);
	const float Clear = 0.5f * cosf(3.14159265f * 0.25f);

	// Set in the frame it is played, before Update starts it: heard occluded at once
	const auto Play = [&](const AssetRef<Sound>& Clip, float Direct, float Reverb, u32 SettleFrames)
	{
		AudioSystem Audio(false);
		const HSoundHandle Handle = Audio.Play(Clip, Playback, Ahead);
		if (Direct >= 0.0f)
			Audio.SetOcclusion(Handle, Direct, Reverb);
		Audio.Update();
		Render(Audio, SettleFrames);
		return Render(Audio, 512);
	};

	CHECK(Near(Play(Flat, -1.0f, 0.0f, 0)[20], Clear));
	CHECK_MSG(Near(Play(Flat, 1.0f, 1.0f, 0)[400], Clear * powf(10.0f, -12.0f / 20.0f), 0.01f), "fully occluded: 12 dB down from the start (once its low-pass has risen)");
	CHECK_MSG(Near(Play(Flat, 0.5f, 0.5f, 1024)[20], Clear * powf(10.0f, -6.0f / 20.0f)), "half: 6 dB");
	CHECK_MSG(PeakOf(Play(Highs, 1.0f, 1.0f, 1024)) < Clear * 0.25f * 0.05f, "and muffled");

	// A sound it doesn't apply to
	Playback.bOcclusion = false;
	CHECK(Near(Play(Flat, 1.0f, 1.0f, 0)[20], Clear));
}

TEST_CASE(Audio, ObstructionLeavesTheReverb)
{
	AssetRef<Sound> Clip = MakeSound(AudioSystem::SampleRate, 1, 4800, 16384);

	// The reverb's tail once the sound has ended
	const auto TailOf = [&](float Direct, float Reverb)
	{
		AudioSystem Audio(false);
		HAudioReverbSettings Hall;
		Hall.Level = 1.0f;
		Audio.SetReverb(Hall);
		HSoundPlayback Playback;
		Playback.bSpatial      = true;
		Playback.MinDistance   = 10.0f;
		Playback.AirAbsorption = 0.0f;
		HSoundPlay Play;
		Play.Position = Vector3(0, 0, -5);
		const HSoundHandle Handle = Audio.Play(Clip, Playback, Play);
		Audio.SetOcclusion(Handle, Direct, Reverb);
		Audio.Update();
		Render(Audio, 4800 + 512);
		return PeakOf(Render(Audio, 2400));
	};

	const float Open = TailOf(0.0f, 0.0f);
	CHECK(Open > 0.001f);
	CHECK_MSG(Near(TailOf(1.0f, 0.0f), Open, Open * 0.001f), "obstructed: the room's reverb as it was");
	CHECK_MSG(Near(TailOf(1.0f, 1.0f), Open * powf(10.0f, -12.0f / 20.0f), Open * 0.05f), "occluded: the reverb too");
}

TEST_CASE(Audio, OcclusionListsSpatialSoundsAndStartsInUpdate)
{
	AudioSystem Audio(false);
	AssetRef<Sound> Clip = MakeSound(AudioSystem::SampleRate, 1, 48000, 16384);

	HSoundPlayback Spatial;
	Spatial.bSpatial = true;
	HSoundPlayback NotOccluded = Spatial;
	NotOccluded.bOcclusion = false;

	HSoundPlay Play;
	Play.Position = Vector3(1, 2, 3);
	const HSoundHandle A = Audio.Play(Clip, Spatial, Play);
	Audio.Play(Clip, NotOccluded, Play);
	Audio.Play(Clip); // 2D

	std::vector<HOcclusionVoice> Voices;
	Audio.GetOcclusionVoices(Voices);
	REQUIRE(Voices.size() == 1);
	CHECK(Voices[0].bFirst && Voices[0].Position.Y == 2.0f);
	Audio.SetOcclusion(A, 0.5f, 0.0f);
	Audio.GetOcclusionVoices(Voices);
	CHECK(!Voices[0].bFirst);

	// Stopped in the frame it was played: never heard
	const HSoundHandle Gone = Audio.Play(Clip);
	Audio.Stop(Gone);
	CHECK(!Audio.IsPlaying(Gone));
	Audio.StopAll();
	Audio.Update();
	CHECK(Audio.GetPlayingCount() == 0);
	CHECK(PeakOf(Render(Audio, 512)) == 0.0f);
}

namespace
{

	// A wall across -Z: Size is its half width and height
	Rigidbody* AddWall(EngineWorld& World, float Z, u32 Layers, float Size = 4.0f, Vector3 Offset = Vector3(0, 0, 0))
	{
		Rigidbody* Body = new Rigidbody(new btBoxShape(btVector3(Size, Size, 0.1f)));
		Transform Trans;
		Trans.Position = Vector3(0, 0, Z) + Offset;
		Body->SetTransform(Trans);
		Body->SetMotionType(ECollisionMotionType::Static);
		Body->SetCollisionFilter({ Layers, ECollisionLayer::All });
		World.Physics.AddRigidbody(Body);
		return Body;
	}

	void RemoveWalls(EngineWorld& World, std::vector<Rigidbody*>& Walls)
	{
		for (Rigidbody* Body : Walls)
		{
			World.Physics.RemoveRigidbody(Body);
			delete Body->mRigidbody->getCollisionShape();
			delete Body;
		}
		Walls.clear();
	}

}

TEST_CASE(World, OcclusionCastsThroughWhatBlocksSound)
{
	EngineWorld& World = Testing::GetTestWorld();
	World.ClearWorld();

	const Vector3 Listener(0, 0, 0), Source(0, 0, -10);
	const u32 Blocks = ECollisionLayer::World | ECollisionLayer::Sound;
	std::vector<Rigidbody*> Walls;

	CHECK(AudioOcclusion::ComputeDirect(World, Listener, Source, 0.0f) == 0.0f);

	// Bodies that aren't meshes let nothing through
	Walls.push_back(AddWall(World, -5, Blocks));
	CHECK(AudioOcclusion::ComputeDirect(World, Listener, Source, 0.0f) == 1.0f);
	RemoveWalls(World, Walls);

	// A post in the way: one ray, all of it; with a radius, the disc's rays pass it by
	Walls.push_back(AddWall(World, -5, Blocks, 0.15f));
	CHECK(AudioOcclusion::ComputeDirect(World, Listener, Source, 0.0f) == 1.0f);
	CHECK(Near(AudioOcclusion::ComputeDirect(World, Listener, Source, 0.5f), 1.0f / 5.0f));
	RemoveWalls(World, Walls);

	Walls.push_back(AddWall(World, -5, ECollisionLayer::Dynamic));
	CHECK_MSG(AudioOcclusion::ComputeDirect(World, Listener, Source, 0.0f) == 0.0f, "a prop doesn't block sound");
	RemoveWalls(World, Walls);
}

TEST_CASE(World, OcclusionPassSetsSoundsEachFrame)
{
	EngineWorld& World = Testing::GetTestWorld();
	World.ClearWorld();
	World.Audio.Update();
	World.MainView.CameraCur.Pos = Vector3(0, 0, 0);

	std::vector<Rigidbody*> Walls = { AddWall(World, -5, ECollisionLayer::World | ECollisionLayer::Sound) };
	AssetRef<Sound> Clip = MakeSound(AudioSystem::SampleRate, 1, 48000, 16384);
	HSoundPlayback Spatial;
	Spatial.bSpatial = true;
	Spatial.bLoop    = true;
	HSoundPlay Play;
	Play.Position = Vector3(0, 0, -10);

	const HSoundHandle Handle = World.Audio.Play(Clip, Spatial, Play);
	World.EndFrame();
	auto Sounds = World.AudioOcclusionPass.GetDebugSounds();
	REQUIRE(Sounds.size() == 1);
	CHECK_MSG(Sounds[0].Direct == 1.0f, "set in the frame it starts");
	CHECK_MSG(Sounds[0].Reverb == 1.0f, "no rooms: its reverb is occluded too");

	auto AddRoom = [&](Vector3 Position, float Size)
	{
		AReverbVolume* Room = new AReverbVolume();
		Room->World          = &World;
		Room->Name           = "Room";
		Room->Guid           = HGuid();
		Room->Trans.Position = Position;
		Room->Trans.Scale    = Vector3(Size, Size, Size);
		const HStableThingId Added = World.AddThing(Room);
		World.Audio.Update();
		World.Update(1.0f); // a frame of a second: the easing has reached it
		World.EndFrame();
		return Added;
	};

	// Both in one room, a wall between: obstruction, the room's reverb as it was
	const HStableThingId Hall = AddRoom(Vector3(0, 0, -5), 30);
	Sounds = World.AudioOcclusionPass.GetDebugSounds();
	REQUIRE(Sounds.size() == 1);
	CHECK(Sounds[0].Direct == 1.0f);
	CHECK_MSG(Near(Sounds[0].Reverb, 0.0f, 0.01f), "the same room: obstruction");

	// Smaller rooms of higher priority inside it, one each
	World.DeleteThing(Hall);
	AddRoom(Vector3(0, 0, 0), 8);
	AddRoom(Vector3(0, 0, -10), 8);
	Sounds = World.AudioOcclusionPass.GetDebugSounds();
	REQUIRE(Sounds.size() == 1);
	CHECK_MSG(Near(Sounds[0].Reverb, 1.0f, 0.01f), "another room: its reverb is occluded too");

	World.Audio.Stop(Handle);
	RemoveWalls(World, Walls);
	World.ClearWorld();
	World.Audio.Update();
	World.MainView.CameraCur.Pos = Vector3(0, 0, 5);
}

#pragma once

#include "Core/Asset.h"
#include "Core/Blob.h"
#include "Core/Reflection.h"
#include "Core/Types.h"
#include "Profiling/Profiling.h"

#include <memory>
#include <string>
#include <vector>

DECLARE_MEMORY_PROFILING_COUNTER(MemoryCounter_Sounds);

// Audio data: the sound asset (decoded samples), the sound event (how a sound plays, authored),
// and the buses they play on. The runtime that plays them is AudioMixer (mixing, audio thread)
// and AudioSystem (the game's interface).

namespace Columbus
{

	class AudioSystem;

	// The mixer's buses. Every bus but Master mixes into Master. The game sets their volume, pause
	// and low-pass as it needs (AudioSystem::SetBusVolume and others): settings menus, pause screens.
	enum class EAudioBus
	{
		Master,
		Music,
		SFX,
		Ambience,
		Voice,
		UI,

		Count
	};

	const char* GetAudioBusName(EAudioBus Bus);

	// Settings of a sound asset that apply as it plays (import settings are SoundImportSettings).
	struct SoundSettings
	{
		float Volume = 1.0f; // applied to every play of the sound
	};

	// How a sound's audio is stored in its asset.
	enum class ESoundFormat
	{
		PCM,    // 16-bit samples as they are
		ADPCM,  // Microsoft ADPCM: 4 bits a sample, a quarter of PCM; cheap to decode, a little hiss
		Vorbis, // Ogg Vorbis at a quality: the smallest, and the most work to decode
	};

	// How a sound's audio is held while it is loaded.
	enum class ESoundLoadMode
	{
		DecompressOnLoad,   // decoded to PCM when it loads: no work as it plays, the most memory
		CompressedInMemory, // kept as stored, decoded as each play goes (PCM: the same as DecompressOnLoad)
		Streamed,           // left in the asset's file and read as each play goes: long music and ambience
	};

	// How a sound is imported: what its source becomes in the asset. Changing them imports it again,
	// from the source it keeps (Sound::Source).
	struct SoundImportSettings
	{
		ESoundFormat   Format        = ESoundFormat::ADPCM;
		float          Quality       = 0.4f; // Vorbis: 0 is the smallest, 1 the best
		ESoundLoadMode LoadMode      = ESoundLoadMode::CompressedInMemory;
		u32            MaxSampleRate = 0;     // resampled down to this when the source's is higher; 0 keeps it
		bool           bForceMono    = false; // one channel: spatial sounds are played as mono anyway
	};

	// What an import does by default with a sound this long: ADPCM in memory, or Vorbis streamed
	// from 15 seconds on (music, ambience, long dialogue).
	SoundImportSettings GetDefaultSoundImportSettings(double Seconds);

	// Vorbis: where to start reading to decode from a frame: a page's offset in the data and the
	// frame its last packet ends at.
	struct HSoundSeekPoint
	{
		u32 Frame  = 0;
		u32 Offset = 0;
	};

	// A sound's audio as plays decode it as they go: in memory (Memory), or in a file (Path, from
	// Offset). Shared by the sound and its plays, so a play outlives a sound unloaded under it.
	struct HSoundData
	{
		ESoundFormat Format     = ESoundFormat::PCM;
		u32          SampleRate = 0;
		u32          Channels   = 0;
		u64          FrameCount = 0;
		u32          BlockAlign = 0; // PCM: bytes a frame; ADPCM: bytes a block
		std::vector<HSoundSeekPoint> SeekTable;

		std::vector<u8> Memory;  // in memory
		std::string     Path;    // or streamed from this file
		u64             Offset = 0;
		u64             Size   = 0; // of the data, in memory or in the file

		bool IsStreamed() const { return !Path.empty(); }
	};

	// A sound asset (.cas). Like a texture it holds its source, the file it was imported from, and
	// what that became (the cooked audio): import decodes the source, resamples it, and encodes it
	// as its import settings say. The source is needed only to import it again; it stays in the
	// file (a deferred blob) and cooking a game drops it. The cooked audio is loaded as its load
	// mode says: decoded (Samples), or kept encoded for plays to decode as they go (Encoded).
	//
	// A .wav, .ogg or .mp3 in Data is a sound too, decoded when it loads, with no settings.
	struct Sound
	{
		std::string         SourcePath; // relative to DataSrc when imported from there
		SoundSettings       Settings;
		SoundImportSettings ImportSettings;
		Blob                Source; // the source file as it was; deferred

		// The cooked audio
		ESoundFormat Format     = ESoundFormat::PCM;
		u32          SampleRate = 0;
		u32          Channels   = 0; // 1 or 2
		u32          FrameCount = 0;
		u32          BlockAlign = 0; // ADPCM: bytes a block
		std::vector<HSoundSeekPoint> SeekTable; // Vorbis
		Blob         Data; // deferred

		// Loaded, not saved
		std::string                       FilePath; // the asset's file, when loaded from one
		Blob                              Samples;  // decoded: interleaved 16-bit PCM
		std::shared_ptr<const HSoundData> Encoded;  // or kept encoded

		Sound()
		{
			Source.bDeferred = true;
			Data.bDeferred   = true;
		}

		bool       IsEncoded()     const { return Encoded != nullptr; }
		bool       IsStreamed()    const { return Encoded != nullptr && Encoded->IsStreamed(); }
		u64        GetFrameCount() const { return Encoded != nullptr ? Encoded->FrameCount : Channels > 0 ? Samples.Size() / (sizeof(i16) * Channels) : 0; }
		const i16* GetSamples()    const { return reinterpret_cast<const i16*>(Samples.Data()); }
		double     GetDuration()   const { return SampleRate > 0 ? double(GetFrameCount()) / SampleRate : 0.0; }
		bool       IsValid()       const { return SampleRate > 0 && (Channels == 1 || Channels == 2) && GetFrameCount() > 0; }

		// Memory it holds loaded: samples and encoded audio in memory
		u64 GetLoadedSize() const { return Samples.Size() + (Encoded != nullptr ? Encoded->Memory.size() : 0); }
	};

	// How a spatial sound fades between its MinDistance (full volume) and MaxDistance (silent).
	enum class ESoundAttenuation
	{
		Inverse,       // as sound does: halves with each doubling of distance, then tapers to silence
		Linear,        // evenly
		LinearSquared, // slow to start, quick near the end
	};

	// How a sound plays: what an event authors, and what playing a sound without an event takes.
	struct HSoundPlayback
	{
		EAudioBus Bus    = EAudioBus::SFX;
		float     Volume = 1.0f;
		float     Pitch  = 1.0f; // playback rate: 2 is an octave up and twice as fast
		bool      bLoop  = false;

		// Spatial sounds are panned and attenuated from the listener: full volume up to
		// MinDistance, silent from MaxDistance. Stereo sounds are mixed to mono first.
		bool              bSpatial     = false;
		float             MinDistance  = 1.0f;
		float             MaxDistance  = 30.0f;
		ESoundAttenuation Attenuation  = ESoundAttenuation::Inverse;
		float             AirAbsorption = 1.0f; // spatial: highs lost with distance; 1 is a tenth of the bandwidth per 100 m
		float             Doppler      = 1.0f;  // spatial: pitch shift from movement; 1 is as real, 0 is off

		// How much goes to the reverb of where the listener is (reverb volumes); the bus's send
		// scales it too (none from Music and UI by default)
		float ReverbSend = 1.0f;

		// Spatial: muffled by what is between it and the listener (the world's occlusion pass,
		// AudioSystem::SetOcclusion). Fully occluded it is OcclusionVolume dB quieter and low-passed
		// at OcclusionLowPassHz; partly, in between.
		bool  bOcclusion         = true;
		float OcclusionVolume    = -12.0f; // dB
		float OcclusionLowPassHz = 800.0f;
		float OcclusionRadius    = 0.0f;   // m: its size. 0 is one ray to it; more, also rays to a disc this wide around it
		float OcclusionEasing    = 0.15f;  // s: how fast it follows changes (its first is at once)
	};

	// The reverb of a place: what reverb volumes set, blended where the listener is.
	struct HAudioReverbSettings
	{
		float Level    = 0.0f; // how loud the reverb is; 0 is none
		float Size     = 0.5f; // the room: how long the reverb rings
		float Damping  = 0.5f; // how quickly the highs die away: soft rooms damp, tiled ones don't
		float Width    = 1.0f; // stereo spread

		void BlendWith(const HAudioReverbSettings& Other, float Factor);
	};

	// How an event chooses which of its clips plays.
	enum class ESoundPickMode
	{
		Random,         // by weight
		RandomNoRepeat, // by weight, never the clip played last (footsteps, impacts)
		Sequential,     // in order, round and round (weights ignored)
	};

	// What playing an event at its MaxInstances does.
	enum class ESoundLimitMode
	{
		StealOldest, // the oldest instance fades out quickly and the new one plays
		Refuse,      // the new one doesn't play
	};

	struct HSoundEventClip
	{
		AssetRef<Sound> Clip;
		float           Weight = 1.0f; // chance against the others' weights; 0 never plays
	};

	// What an event remembers between plays, shared by everything playing it. Not saved.
	struct HSoundEventRuntime
	{
		int    LastPick = -1;       // the clip played last
		double LastPlayTime = -1e9; // AudioSystem clock, seconds, for the cooldown
	};

	// An authored sound event (.csnd, reflected JSON). Game code and things reference events, not
	// sounds, so how something sounds is changed in data: which clips, how one is picked, how much
	// each play varies, and how many may play at once. Game parameters (a truck's RPM) stay in game
	// code, through SetVolume and SetPitch on the handle.
	struct SoundEvent
	{
		std::vector<HSoundEventClip> Clips;
		ESoundPickMode               PickMode = ESoundPickMode::RandomNoRepeat;
		HSoundPlayback               Playback;

		// Each play, at random: up to VolumeVariation decibels quieter, and up to PitchVariation
		// semitones higher or lower
		float VolumeVariation = 0.0f;
		float PitchVariation  = 0.0f;

		// At most MaxInstances play at once (0: any number), and a play within Cooldown seconds of
		// the last is refused (0: none).
		u32             MaxInstances = 0;
		ESoundLimitMode LimitMode    = ESoundLimitMode::StealOldest;
		float           Cooldown     = 0.0f;

		mutable HSoundEventRuntime Runtime; // changes as it plays, however the event is held

		// The first clip that is loaded, for tools that show one
		const Sound* GetFirstSound() const;
	};

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Decoding and loading

	// Decodes a .wav (PCM 8/16/24/32-bit, float, MS ADPCM), .ogg or .mp3, told apart by contents.
	// Keeps the first two channels of anything wider. False, with an error, when it can't.
	bool DecodeSoundFile(const char* Path, Sound& Out);
	bool DecodeSoundMemory(const u8* Data, u64 Size, const char* Name, Sound& Out);

	// A sound's cooked audio decoded to interleaved 16-bit PCM, wherever it is (Samples, Encoded, or
	// still in its file): tools that show it, and DecompressOnLoad.
	bool DecodeSoundToPCM(const Sound& Clip, std::vector<i16>& Out);

	// Microsoft ADPCM: encodes interleaved PCM into blocks of BlockAlign bytes (the last one padded),
	// and decodes them, FrameCount frames.
	u32  GetADPCMFramesPerBlock(u32 BlockAlign, u32 Channels);
	void EncodeMSADPCM(const i16* Samples, u64 FrameCount, u32 Channels, u32 BlockAlign, std::vector<u8>& Out);
	bool DecodeMSADPCMData(const u8* Data, u64 Size, u32 Channels, u32 BlockAlign, u64 FrameCount, std::vector<i16>& Out);

	// A cooked .cas sound, or a source file decoded as it is. Null, with an error, on failure.
	Sound* LoadSoundAsset(const char* Path);
	// The same from the file's bytes (read in the background); Path names it and gives its kind (.cas or not).
	Sound* LoadSoundAssetFromMemory(const char* Path, const u8* Data, u64 Size);

	// Writes a sound as a .cas. Its deferred blobs are read from its file first (FilePath), so a
	// loaded sound saves whole, to its own file too.
	bool SaveSoundAsset(const Sound& Asset, const char* Path);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Import (Audio/SoundImport.cpp: the editor and tools; the game never imports)

	// A new sound asset from a source file, its SourcePath relative to DataSrc when inside it, with
	// Settings or the defaults for its length.
	Sound* ImportSoundFromSource(const char* SourcePath, const SoundImportSettings* Settings = nullptr);

	// A new sound cooked again from Asset's source with Settings (keeping its other settings): from
	// the source it keeps, or from its SourcePath when it keeps none. It plays from memory until
	// saved and loaded again. Null, with an error, when there is no source or it can't be encoded.
	Sound* ReimportSound(const Sound& Asset, const SoundImportSettings& Settings);

	// Makes a sound's cooked audio playable as its load mode says: from its file (Data in the file,
	// FilePath), or from memory when it has just been cooked. Loading and importing do it.
	bool PrepareSoundForPlayback(Sound& Asset, const u8* FileBytes = nullptr, u64 FileSize = 0);

	// Writes an event as the reflected JSON it loads from (.csnd).
	bool SaveSoundEventAsset(const SoundEvent& Event, const char* Path);

	// Asset loaders of Sound and SoundEvent. A sound being unloaded goes to Audio (RetireSound),
	// which stops what plays it and deletes it once the audio thread is done with it.
	void RegisterAudioAssetLoaders(AssetSystem& Assets, AudioSystem& Audio);

	// Called by an AudioSystem going away: if sounds went to it, they are deleted right away from now on.
	void ReleaseAudioAssetLoaders(const AudioSystem& Audio);

	// Deletes a sound the asset system no longer holds, keeping the memory counter in step.
	void DestroySoundAsset(Sound* Asset);

}

CREFLECT_DECLARE_ENUM(Columbus::EAudioBus, "4B793E06-73B0-4EB2-9191-575DCD6F96E9");
CREFLECT_DECLARE_STRUCT(Columbus::SoundSettings, 1, "0DC78392-0BD9-4AAD-AA7E-EDCB742B7081");
CREFLECT_DECLARE_ENUM(Columbus::ESoundFormat, "3B1C8E52-7A44-4C69-9F0E-61D2A8B47C15");
CREFLECT_DECLARE_ENUM(Columbus::ESoundLoadMode, "C7A2F913-58D0-4E6B-B3A1-0E9D4F26B8C4");
CREFLECT_DECLARE_STRUCT(Columbus::SoundImportSettings, 1, "8E4D2B71-3C95-4A0F-8B62-D17E5A90C3F8");
CREFLECT_DECLARE_STRUCT_NATIVE(Columbus::HSoundSeekPoint, 1, "1F6A93C4-E2B8-4D57-A0C3-7B8E5D2F1A64");
CREFLECT_DECLARE_STRUCT(Columbus::Sound, 3, "D8CFCF19-4688-4039-BC40-81C4B796C254");
CREFLECT_DECLARE_ENUM(Columbus::ESoundAttenuation, "8AEC513D-4C09-4FC5-AADD-7511676DD8F6");
CREFLECT_DECLARE_STRUCT(Columbus::HSoundPlayback, 1, "503F6568-58B7-4076-B4B2-49EF10F71310");
CREFLECT_DECLARE_STRUCT(Columbus::HAudioReverbSettings, 1, "CDA56949-E3F1-4A4C-BA62-3EE7FC3A65A8");
CREFLECT_DECLARE_ENUM(Columbus::ESoundPickMode, "5C2E4E0B-0B6A-4F0F-9C59-2F4C2E8E4A11");
CREFLECT_DECLARE_ENUM(Columbus::ESoundLimitMode, "9A0B7C61-3E25-4C8D-8F57-6D1E0B9A2C34");
CREFLECT_DECLARE_STRUCT(Columbus::HSoundEventClip, 1, "E2B5D1A4-7C38-4F96-A0E1-3B8D6C2F9A57");
CREFLECT_DECLARE_STRUCT(Columbus::SoundEvent, 2, "26F098D7-DB05-41F2-B255-B9D0FC85FC1A");

#pragma once

#include "Audio/AudioAssets.h"
#include "Audio/AudioMixer.h"
#include "Audio/AudioStream.h"
#include "Core/StableSparseArray.h"
#include "Math/Vector3.h"

#include <chrono>
#include <memory>
#include <random>
#include <vector>

// The game's interface to audio, on the main thread. Sounds play through handles:
//
//   HSoundHandle Hum = World.Audio.Play(HumEvent, { .Position = Lamp });   // events, from data
//   World.Audio.Play(ClickSound, { .Bus = EAudioBus::UI });                  // a sound, as given
//   World.Audio.SetPosition(Hum, NewPosition);
//   World.Audio.Stop(Hum, 0.5f);
//
// One-shots can ignore the handle. Whoever starts a loop keeps its handle and stops it (a thing in
// OnDestroy, the Game in its destructor); ClearWorld stops everything that is left. Buses are the
// game's to drive: volumes from its settings, pausing and low-passing for its pause menu.
//
// Calls record commands, sent to the audio thread once a frame by Update (EngineWorld::EndFrame).

namespace Columbus
{

	struct HSoundVoiceRecord;
	struct HSilentOutput;

	// A playing sound, from AudioSystem::Play. Becomes stale when the sound ends or is stopped;
	// a stale or empty handle is safe to use: calls do nothing and IsPlaying is false.
	using HSoundHandle = TStableSparseArray<HSoundVoiceRecord*>::Handle;

	// What a single play adds to an event: where it plays, and scales of the event's volume and pitch.
	struct HSoundPlay
	{
		Vector3 Position;
		float   Volume    = 1.0f;
		float   Pitch     = 1.0f;
		float   StartTime = 0.0f; // seconds into the sound (previews seeking, resuming music)
		float   LowPassHz = 0.0f; // muffles it (behind a wall, through a radio); 0 is off
	};

	// A playing sound for the world's occlusion pass (AudioSystem::GetOcclusionVoices)
	struct HOcclusionVoice
	{
		HSoundHandle Handle;
		Vector3      Position;
		float        Radius = 0.0f; // HSoundPlayback::OcclusionRadius
		float        Easing = 0.0f; // HSoundPlayback::OcclusionEasing
		bool         bFirst = false; // no occlusion set yet: it starts this frame, and is heard with what is set now
	};

	struct HAudioListener
	{
		Vector3 Position;
		Vector3 Forward = Vector3(0, 0, -1);
		Vector3 Up      = Vector3(0, 1, 0);
	};

	class AudioSystem
	{
	public:
		static constexpr u32 SampleRate = 48000;

		// Without playback (tests, tools) there is no device and nothing mixes unless Render is called.
		explicit AudioSystem(bool bEnablePlayback = true);
		~AudioSystem();

		AudioSystem(const AudioSystem&) = delete;
		AudioSystem& operator=(const AudioSystem&) = delete;

		///////////////////////////////////////////////////////////////////////////////////////////
		// Playing

		// Plays an event as it is authored, with Params for this play: picks one of its clips, varies
		// volume and pitch, and keeps to its instance limit and cooldown. An empty handle when it
		// doesn't play (not loaded, no clip to pick, refused by the limit or the cooldown).
		HSoundHandle Play(const AssetRef<SoundEvent>& Event, const HSoundPlay& Params = {});

		// Plays a sound without an event, for tools and one-offs such as UI clicks.
		HSoundHandle Play(const AssetRef<Sound>& Clip, const HSoundPlayback& Playback = {}, const HSoundPlay& Params = {});

		// Fades out over FadeOut seconds (a few milliseconds at least, against clicks). The handle is
		// stale from now on, while the sound fades.
		void Stop(HSoundHandle Handle, float FadeOut = 0.0f);
		void StopAll(float FadeOut = 0.0f);

		bool IsPlaying(HSoundHandle Handle) const;
		// Seconds into the sound as last mixed (a block or so ahead of what is heard); 0 when not playing.
		double GetPlaybackTime(HSoundHandle Handle) const;
		// The sound it plays (which clip an event picked); null when not playing.
		const Sound* GetSound(HSoundHandle Handle) const;
		// A sound decoded as it plays (Sound::IsEncoded): seconds decoded ahead of the playhead, 0
		// while it starts or starves. Infinite for one decoded to its end, and for decoded sounds.
		double GetBufferedTime(HSoundHandle Handle) const;

		void SetPosition(HSoundHandle Handle, const Vector3& Position);
		void SetVolume(HSoundHandle Handle, float Volume);   // HSoundPlay::Volume
		void SetPitch(HSoundHandle Handle, float Pitch);     // HSoundPlay::Pitch
		void SetLowPass(HSoundHandle Handle, float CutoffHz); // HSoundPlay::LowPassHz

		// How much is between a spatial sound and the listener, 0 (nothing) to 1: Direct muffles what
		// comes straight to the listener, Reverb what it sends to the reverb (sharing a room: 0). Its
		// event's occlusion settings say how that sounds. The world's occlusion pass sets it; the
		// first value a sound gets applies at once, later ones over a block.
		void SetOcclusion(HSoundHandle Handle, float Direct, float Reverb);

		// The sounds occlusion applies to: spatial, playing, HSoundPlayback::bOcclusion.
		void GetOcclusionVoices(std::vector<HOcclusionVoice>& OutVoices) const;

		u32 GetPlayingCount() const { return (u32)Playing.Size(); }

		// Events pick clips and vary at random; a seed makes that repeatable (tests).
		void SetRandomSeed(u32 Seed) { Random.seed(Seed); }

		// Holds the stream thread, so sounds decoded as they play run dry (tests).
		void PauseStreaming(bool bPaused) { Streamer.SetPaused(bPaused); }

		///////////////////////////////////////////////////////////////////////////////////////////
		// Buses

		void  SetBusVolume(EAudioBus Bus, float Volume);
		float GetBusVolume(EAudioBus Bus) const { return Buses[(int)Bus].Volume; }

		// A paused bus holds its sounds where they are, silent.
		void SetBusPaused(EAudioBus Bus, bool bPaused);
		bool IsBusPaused(EAudioBus Bus) const { return Buses[(int)Bus].bPaused; }

		// One-pole low-pass at CutoffHz; 0 turns it off.
		void  SetBusLowPass(EAudioBus Bus, float CutoffHz);
		float GetBusLowPass(EAudioBus Bus) const { return Buses[(int)Bus].LowPassHz; }

		// Scales what the bus's sounds send to the reverb: 1 for the world's buses, 0 for Music and UI.
		void  SetBusReverbSend(EAudioBus Bus, float Send);
		float GetBusReverbSend(EAudioBus Bus) const { return Buses[(int)Bus].ReverbSend; }

		///////////////////////////////////////////////////////////////////////////////////////////
		// Environment

		// The reverb where the listener is; the world sets it from reverb volumes each frame. It
		// eases to new settings over about 50 ms.
		void SetReverb(const HAudioReverbSettings& Settings);
		const HAudioReverbSettings& GetReverb() const { return Reverb; }

		///////////////////////////////////////////////////////////////////////////////////////////
		// Frame

		void SetListener(const HAudioListener& InListener) { Listener = InListener; }
		const HAudioListener& GetListener() const { return Listener; }

		// Once a frame: frees what finished, starts what was played this frame, follows the listener
		// with spatial sounds and sends the frame's commands to the audio thread. Sounds start
		// here, not in Play, so that what the frame sets on them (occlusion) is in from their first
		// sample. DeltaTime is the frame's, for the speeds of the listener and of sounds (Doppler);
		// 0 leaves them as they were.
		void Update(float DeltaTime = 0.0f);

		// Without playback only: mixes Frames interleaved stereo frames into Out on this thread,
		// as the device would. For tests and offline rendering.
		void Render(float* Out, u32 Frames);

		// The Sound unloader (RegisterAudioAssetLoaders): what plays Clip stops, and Clip is deleted
		// once the audio thread no longer reads it. Only a reload unloads a sound that is playing.
		void RetireSound(Sound* Clip);

	private:
		struct HPendingFree
		{
			HAudioVoice* Voice;
			u64          AfterBatch;
		};

		struct HVoiceParams
		{
			float GainL = 0.0f, GainR = 0.0f;
			float Send      = 0.0f;
			float Pitch     = 1.0f;
			float LowPassHz = 0.0f;
			float DirectLowPassHz = 0.0f;
		};

		HSoundHandle StartVoice(const AssetRef<Sound>& Clip, const HSoundPlayback& Playback, const HSoundPlay& Params);
		HVoiceParams ComputeVoiceParams(const HSoundVoiceRecord& Record) const;
		void UpdateVelocities(float DeltaTime);
		void StartPending();
		void SendVoiceParams(HSoundVoiceRecord& Record, bool bForce);
		HSoundVoiceRecord* Find(HSoundHandle Handle) const;
		void SendBus(EAudioBus Bus);
		double GetTime() const; // seconds since construction: event cooldowns
		void CollectFinished();
		void FreeRetired();
		void DeleteVoice(HAudioVoice* Voice);

		AudioMixer                   Mixer;
		AudioStreamer                Streamer;
		std::unique_ptr<AudioDevice> Device;
		std::unique_ptr<HSilentOutput> Silent; // playback wanted, but no device could be opened
		HAudioListener               Listener;
		Vector3                      ListenerVelocity;
		Vector3                      LastListenerPosition;
		bool                         bListenerMoved = false; // LastListenerPosition is from a frame before
		HAudioBusParams              Buses[(int)EAudioBus::Count];
		HAudioReverbSettings         Reverb;

		TStableSparseArray<HSoundVoiceRecord*> Playing; // every voice until the audio thread finishes it
		std::vector<HPendingFree>              PendingFree;
		std::vector<Sound*>                    Retired;

		std::mt19937                          Random;
		std::chrono::steady_clock::time_point StartTime;
		u64                                   NextSequence = 0;
	};

}

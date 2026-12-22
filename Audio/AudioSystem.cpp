#include "Audio/AudioSystem.h"

#include "Core/Assert.h"
#include "Math/MathUtil.h"
#include "Profiling/Profiling.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>

IMPLEMENT_CPU_PROFILING_COUNTER("Update", "Audio", CpuCounter_Audio_Update);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Sounds playing", "Audio", CountCounter_Audio_Playing, true);

namespace Columbus
{

	// The main thread's side of a voice: what it plays and how, and what it last sent.
	struct HSoundVoiceRecord
	{
		HAudioVoice*    Voice = nullptr;
		AssetRef<Sound> Clip;           // keeps the samples loaded while the voice plays
		const Sound*    Data  = nullptr; // what the voice reads: Clip's object when it started (a reload replaces it)

		HSoundPlayback Playback;
		HSoundPlay     Params;

		const SoundEvent* Event    = nullptr; // the event it plays for, to count its instances; never read
		u64               Sequence = 0;       // order of starting, oldest first

		// Doppler: its speed, from how it moved between frames
		Vector3 Velocity;
		Vector3 LastPosition;
		bool    bMoved = false; // LastPosition is from a frame before

		float SentGainL     = 0.0f;
		float SentGainR     = 0.0f;
		float SentSend      = 0.0f;
		float SentPitch     = 1.0f;
		float SentLowPassHz = 0.0f;
		float SentDirectLowPassHz = 0.0f;
		bool  bStarted      = false; // its Start is sent (Update): until then it can go without the mixer knowing
		bool  bStopped      = false;

		// SetOcclusion
		float OcclusionDirect = 0.0f;
		float OcclusionReverb = 0.0f;
		bool  bHasOcclusion   = false;
	};

	static constexpr float MinPitch      = 0.01f;
	static constexpr float StealFadeOut  = 0.05f;  // an instance stolen by a newer one
	static constexpr float Pi            = 3.14159265358979f;
	static constexpr float SpeedOfSound  = 343.0f; // m/s
	static constexpr float TeleportSpeed = 200.0f; // m/s: faster than this between frames is a jump, not movement
	static constexpr float VelocityEase  = 0.1f;   // seconds: frame-to-frame speeds are smoothed over about this
	static constexpr float NoLowPassHz   = 20000.0f;

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Silent output: with playback wanted but no device, time still passes for the sounds

	struct HSilentOutput
	{
		std::chrono::steady_clock::time_point Last = std::chrono::steady_clock::now();
		std::vector<float> Buffer;
	};

	AudioSystem::AudioSystem(bool bEnablePlayback) : Mixer(SampleRate), Random(std::random_device{}()), StartTime(std::chrono::steady_clock::now())
	{
		PROFILE_SCOPE("Start audio", Loading);
		// Music and UI aren't in the world: they don't reach its reverb
		for (EAudioBus Bus : { EAudioBus::Music, EAudioBus::UI })
		{
			Buses[(int)Bus].ReverbSend = 0.0f;
			SendBus(Bus);
		}

		if (!bEnablePlayback)
			return;

		Device = std::make_unique<AudioDevice>(Mixer);
		if (!Device->IsOpen())
		{
			Device.reset();
			Silent = std::make_unique<HSilentOutput>();
		}
	}

	AudioSystem::~AudioSystem()
	{
		Device.reset(); // no audio thread from here on
		ReleaseAudioAssetLoaders(*this);

		for (HSoundVoiceRecord* Record : Playing)
		{
			DeleteVoice(Record->Voice);
			delete Record;
		}

		for (const HPendingFree& Pending : PendingFree)
		{
			DeleteVoice(Pending.Voice);
		}

		for (Sound* Clip : Retired)
		{
			DestroySoundAsset(Clip);
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Playing

	double AudioSystem::GetTime() const
	{
		return std::chrono::duration<double>(std::chrono::steady_clock::now() - StartTime).count();
	}

	// Which of the event's clips plays next; -1 when none can (none loaded, or all weighted 0).
	static int PickSoundEventClip(const SoundEvent& Event, std::mt19937& Random)
	{
		const int Count = (int)Event.Clips.size();
		const auto IsPlayable = [&](int Index)
		{
			const Sound* Clip = Event.Clips[Index].Clip.Get();
			return Clip != nullptr && Clip->IsValid();
		};

		if (Event.PickMode == ESoundPickMode::Sequential)
		{
			for (int Step = 1; Step <= Count; Step++)
			{
				const int Index = (Event.Runtime.LastPick + Step) % Count;
				if (Index >= 0 && IsPlayable(Index))
					return Index;
			}
			return -1;
		}

		const auto IsCandidate = [&](int Index) { return IsPlayable(Index) && Event.Clips[Index].Weight > 0.0f; };

		int Candidates = 0;
		for (int Index = 0; Index < Count; Index++)
			Candidates += IsCandidate(Index) ? 1 : 0;

		// Not the last one again, unless it is the only one
		const int Skip = Event.PickMode == ESoundPickMode::RandomNoRepeat && Candidates > 1 ? Event.Runtime.LastPick : -1;

		float Total = 0.0f;
		int   Last  = -1;
		for (int Index = 0; Index < Count; Index++)
		{
			if (Index != Skip && IsCandidate(Index))
			{
				Total += Event.Clips[Index].Weight;
				Last = Index;
			}
		}
		if (Last < 0)
			return -1;

		float Choice = std::uniform_real_distribution<float>(0.0f, Total)(Random);
		for (int Index = 0; Index < Count; Index++)
		{
			if (Index != Skip && IsCandidate(Index))
			{
				Choice -= Event.Clips[Index].Weight;
				if (Choice < 0.0f)
					return Index;
			}
		}
		return Last; // rounding
	}

	HSoundHandle AudioSystem::Play(const AssetRef<SoundEvent>& Event, const HSoundPlay& Params)
	{
		const SoundEvent* EventData = Event.Get();
		if (EventData == nullptr)
			return {};

		const double Now = GetTime();
		if (EventData->Cooldown > 0.0f && Now - EventData->Runtime.LastPlayTime < EventData->Cooldown)
			return {};

		// Its instances, oldest first, for the limit
		std::vector<std::pair<u64, HSoundHandle>> Instances;
		if (EventData->MaxInstances > 0)
		{
			for (size_t i = 0; i < Playing.Size(); i++)
			{
				const HSoundHandle Handle = Playing.GetHandleAtDenseIndex(i);
				if (const HSoundVoiceRecord* Record = Find(Handle); Record != nullptr && Record->Event == EventData)
					Instances.emplace_back(Record->Sequence, Handle);
			}
			if (Instances.size() >= EventData->MaxInstances && EventData->LimitMode == ESoundLimitMode::Refuse)
				return {};
		}

		const int Pick = PickSoundEventClip(*EventData, Random);
		if (Pick < 0)
			return {};

		if (EventData->MaxInstances > 0 && Instances.size() >= EventData->MaxInstances)
		{
			std::sort(Instances.begin(), Instances.end(), [](const auto& A, const auto& B) { return A.first < B.first; });
			const size_t Steal = Instances.size() - EventData->MaxInstances + 1;
			for (size_t i = 0; i < Steal; i++)
				Stop(Instances[i].second, StealFadeOut);
		}

		// This play's variation: quieter by up to VolumeVariation dB, detuned by up to PitchVariation semitones
		HSoundPlayback Playback = EventData->Playback;
		const float Decibels  = std::uniform_real_distribution<float>(0.0f, std::max(EventData->VolumeVariation, 0.0f))(Random);
		const float Semitones = std::uniform_real_distribution<float>(-std::max(EventData->PitchVariation, 0.0f), std::max(EventData->PitchVariation, 0.0f))(Random);
		Playback.Volume *= powf(10.0f, -Decibels / 20.0f);
		Playback.Pitch  *= powf(2.0f, Semitones / 12.0f);

		const HSoundHandle Handle = StartVoice(EventData->Clips[Pick].Clip, Playback, Params);
		if (HSoundVoiceRecord* Record = Find(Handle))
		{
			Record->Event = EventData;
			EventData->Runtime.LastPick     = Pick;
			EventData->Runtime.LastPlayTime = Now;
		}
		return Handle;
	}

	HSoundHandle AudioSystem::Play(const AssetRef<Sound>& Clip, const HSoundPlayback& Playback, const HSoundPlay& Params)
	{
		return StartVoice(Clip, Playback, Params);
	}

	HSoundHandle AudioSystem::StartVoice(const AssetRef<Sound>& Clip, const HSoundPlayback& Playback, const HSoundPlay& Params)
	{
		const Sound* Data = Clip.Get();
		if (Data == nullptr || !Data->IsValid())
			return {};

		HAudioVoice* Voice = new HAudioVoice();
		Voice->Samples    = Data->IsEncoded() ? nullptr : Data->GetSamples();
		Voice->FrameCount = Data->GetFrameCount();
		Voice->Channels   = Data->Channels;
		Voice->RateRatio  = double(Data->SampleRate) / double(SampleRate);
		Voice->Bus        = Playback.Bus;
		Voice->bLoop      = Playback.bLoop;
		Voice->bDownmix   = Playback.bSpatial && Data->Channels == 2;

		const double StartFrame = std::max((double)Params.StartTime, 0.0) * Data->SampleRate;
		Voice->Cursor = Playback.bLoop ? fmod(StartFrame, (double)Voice->FrameCount) : std::min(StartFrame, (double)Voice->FrameCount);
		Voice->PlayedFrame.store((u64)Voice->Cursor, std::memory_order_relaxed);

		// Encoded: decoded as it plays, into a ring whose timeline starts where it starts
		if (Data->IsEncoded())
			Voice->Stream = Streamer.Open(Data->Encoded, (u64)Voice->Cursor, Playback.bLoop);

		HSoundVoiceRecord* Record = new HSoundVoiceRecord();
		Record->Voice    = Voice;
		Record->Clip     = Clip;
		Record->Data     = Data;
		Record->Playback = Playback;
		Record->Params   = Params;
		Record->Sequence = NextSequence++;

		Record->LastPosition = Params.Position;

		// Started by Update, with what the frame sets on it by then
		return Playing.Add(Record);
	}

	void AudioSystem::StartPending()
	{
		for (size_t i = Playing.Size(); i-- > 0; )
		{
			HSoundVoiceRecord* Record = Playing[i];
			if (Record->bStarted)
				continue;

			// Stopped in the frame it was played: the mixer never had it
			if (Record->bStopped)
			{
				DeleteVoice(Record->Voice);
				Playing.Remove(Playing.GetHandleAtDenseIndex(i));
				delete Record;
				continue;
			}

			const HVoiceParams Sent = ComputeVoiceParams(*Record);
			Record->SentGainL           = Sent.GainL;
			Record->SentGainR           = Sent.GainR;
			Record->SentSend            = Sent.Send;
			Record->SentPitch           = Sent.Pitch;
			Record->SentLowPassHz       = Sent.LowPassHz;
			Record->SentDirectLowPassHz = Sent.DirectLowPassHz;
			Record->bStarted            = true;

			HAudioCommand Start;
			Start.Type            = EAudioCommand::Start;
			Start.Voice           = Record->Voice;
			Start.GainL           = Sent.GainL;
			Start.GainR           = Sent.GainR;
			Start.Send            = Sent.Send;
			Start.Pitch           = Sent.Pitch;
			Start.LowPassHz       = Sent.LowPassHz;
			Start.DirectLowPassHz = Sent.DirectLowPassHz;
			Mixer.Push(Start);
		}
	}

	HSoundVoiceRecord* AudioSystem::Find(HSoundHandle Handle) const
	{
		HSoundVoiceRecord* const* Record = Playing.Get(Handle);
		return Record != nullptr && !(*Record)->bStopped ? *Record : nullptr;
	}

	void AudioSystem::Stop(HSoundHandle Handle, float FadeOut)
	{
		HSoundVoiceRecord* Record = Find(Handle);
		if (Record == nullptr)
			return;

		Record->bStopped = true;
		if (!Record->bStarted)
			return; // Update frees it

		HAudioCommand Stop;
		Stop.Type  = EAudioCommand::Stop;
		Stop.Voice = Record->Voice;
		Stop.Fade  = FadeOut;
		Mixer.Push(Stop);
	}

	void AudioSystem::StopAll(float FadeOut)
	{
		for (size_t i = 0; i < Playing.Size(); i++)
		{
			Stop(Playing.GetHandleAtDenseIndex(i), FadeOut);
		}
	}

	bool AudioSystem::IsPlaying(HSoundHandle Handle) const
	{
		return Find(Handle) != nullptr;
	}

	const Sound* AudioSystem::GetSound(HSoundHandle Handle) const
	{
		const HSoundVoiceRecord* Record = Find(Handle);
		return Record != nullptr ? Record->Data : nullptr;
	}

	double AudioSystem::GetPlaybackTime(HSoundHandle Handle) const
	{
		const HSoundVoiceRecord* Record = Find(Handle);
		if (Record == nullptr)
			return 0.0;

		const HAudioVoice& Voice = *Record->Voice;
		const u64 Frame = Voice.PlayedFrame.load(std::memory_order_relaxed);
		return double(Voice.bLoop ? Frame % Voice.FrameCount : std::min(Frame, Voice.FrameCount)) / Record->Data->SampleRate;
	}

	double AudioSystem::GetBufferedTime(HSoundHandle Handle) const
	{
		const HSoundVoiceRecord* Record = Find(Handle);
		if (Record == nullptr)
			return 0.0;

		const HAudioStreamRing* Ring = Record->Voice->Stream;
		if (Ring == nullptr || Ring->End.load(std::memory_order_acquire) != ~0ull)
			return std::numeric_limits<double>::infinity();

		const u64 Played  = Record->Voice->PlayedFrame.load(std::memory_order_relaxed);
		const u64 Written = Ring->Written.load(std::memory_order_acquire);
		return Written > Played ? double(Written - Played) / Record->Data->SampleRate : 0.0;
	}

	void AudioSystem::SetPosition(HSoundHandle Handle, const Vector3& Position)
	{
		if (HSoundVoiceRecord* Record = Find(Handle))
			Record->Params.Position = Position;
	}

	void AudioSystem::SetVolume(HSoundHandle Handle, float Volume)
	{
		if (HSoundVoiceRecord* Record = Find(Handle))
			Record->Params.Volume = Volume;
	}

	void AudioSystem::SetPitch(HSoundHandle Handle, float Pitch)
	{
		if (HSoundVoiceRecord* Record = Find(Handle))
			Record->Params.Pitch = Pitch;
	}

	void AudioSystem::SetLowPass(HSoundHandle Handle, float CutoffHz)
	{
		if (HSoundVoiceRecord* Record = Find(Handle))
			Record->Params.LowPassHz = std::max(CutoffHz, 0.0f);
	}

	void AudioSystem::SetOcclusion(HSoundHandle Handle, float Direct, float Reverb)
	{
		if (HSoundVoiceRecord* Record = Find(Handle))
		{
			Record->OcclusionDirect = Math::Clamp(Direct, 0.0f, 1.0f);
			Record->OcclusionReverb = Math::Clamp(Reverb, 0.0f, 1.0f);
			Record->bHasOcclusion   = true;
		}
	}

	void AudioSystem::GetOcclusionVoices(std::vector<HOcclusionVoice>& OutVoices) const
	{
		OutVoices.clear();
		for (size_t i = 0; i < Playing.Size(); i++)
		{
			const HSoundVoiceRecord* Record = *Playing.Get(Playing.GetHandleAtDenseIndex(i));
			if (Record->bStopped || !Record->Playback.bSpatial || !Record->Playback.bOcclusion)
				continue;

			HOcclusionVoice& Voice = OutVoices.emplace_back();
			Voice.Handle   = Playing.GetHandleAtDenseIndex(i);
			Voice.Position = Record->Params.Position;
			Voice.Radius   = std::max(Record->Playback.OcclusionRadius, 0.0f);
			Voice.Easing   = std::max(Record->Playback.OcclusionEasing, 0.0f);
			Voice.bFirst   = !Record->bHasOcclusion;
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Voice parameters

	// 1 at MinDistance down to 0 at MaxDistance, along the curve.
	static float GetDistanceAttenuation(const HSoundPlayback& Playback, float Distance)
	{
		const float MinDistance = std::max(Playback.MinDistance, 0.001f);
		const float MaxDistance = std::max(Playback.MaxDistance, MinDistance + 0.001f);
		if (Distance <= MinDistance)
			return 1.0f;
		if (Distance >= MaxDistance)
			return 0.0f;

		const float Remaining = (MaxDistance - Distance) / (MaxDistance - MinDistance); // 1 to 0
		switch (Playback.Attenuation)
		{
		case ESoundAttenuation::Linear:        return Remaining;
		case ESoundAttenuation::LinearSquared: return Remaining * Remaining;
		default:                               return (MinDistance / Distance) * Remaining; // inverse distance, tapered to silence
		}
	}

	// Gains (volume; for spatial sounds distance attenuation and equal-power panning), the reverb
	// send, pitch (with Doppler) and the low-pass (the play's, and air absorption).
	AudioSystem::HVoiceParams AudioSystem::ComputeVoiceParams(const HSoundVoiceRecord& Record) const
	{
		const HSoundPlayback& Playback = Record.Playback;
		const float Volume = std::max(Record.Data->Settings.Volume * Playback.Volume * Record.Params.Volume, 0.0f);
		const float Send   = Volume * std::max(Playback.ReverbSend, 0.0f);

		HVoiceParams Out;
		Out.Pitch     = std::max(Playback.Pitch * Record.Params.Pitch, MinPitch);
		Out.LowPassHz = Record.Params.LowPassHz > 0.0f && Record.Params.LowPassHz < NoLowPassHz ? Record.Params.LowPassHz : 0.0f;

		if (!Playback.bSpatial)
		{
			Out.GainL = Out.GainR = Volume;
			Out.Send = Send;
			return Out;
		}

		const Vector3 ToSound     = Record.Params.Position - Listener.Position;
		const float   Distance    = ToSound.Length();
		const float   Attenuation = GetDistanceAttenuation(Playback, Distance);

		float Pan = 0.0f;
		if (Distance > 0.0001f)
		{
			const Vector3 Direction = ToSound / Distance;
			const Vector3 Right = Vector3::Normalize(Vector3::Cross(Listener.Forward, Listener.Up));
			Pan = Math::Clamp(Vector3::Dot(Direction, Right), -1.0f, 1.0f);

			// Doppler: the listener moving toward the sound raises its pitch, the sound moving away lowers it
			if (Playback.Doppler > 0.0f)
			{
				const float Limit    = SpeedOfSound * 0.5f;
				const float Toward   = Math::Clamp(Vector3::Dot(ListenerVelocity, Direction) * Playback.Doppler, -Limit, Limit);
				const float Away     = Math::Clamp(Vector3::Dot(Record.Velocity, Direction) * Playback.Doppler, -Limit, Limit);
				Out.Pitch = std::max(Out.Pitch * Math::Clamp((SpeedOfSound + Toward) / (SpeedOfSound + Away), 0.5f, 2.0f), MinPitch);
			}
		}

		const float Angle = (Pan + 1.0f) * Pi * 0.25f;
		Out.GainL = cosf(Angle) * Volume * Attenuation;
		Out.GainR = sinf(Angle) * Volume * Attenuation;

		// The reverb fades slower than the sound itself, so far sounds are wetter
		Out.Send = Send * sqrtf(Attenuation);

		// Air absorption: a tenth of the bandwidth per 100 m at 1
		if (Playback.AirAbsorption > 0.0f)
		{
			const float AirHz = NoLowPassHz * powf(10.0f, -Playback.AirAbsorption * Distance / 100.0f);
			if (AirHz < NoLowPassHz * 0.95f)
				Out.LowPassHz = Out.LowPassHz > 0.0f ? std::min(Out.LowPassHz, AirHz) : AirHz;
		}

		// Occlusion: quieter by up to OcclusionVolume dB, and what comes straight is low-passed down
		// to OcclusionLowPassHz (evenly in pitch, so half occluded is halfway in octaves)
		if (Playback.bOcclusion && Record.bHasOcclusion)
		{
			const float Decibels = std::min(Playback.OcclusionVolume, 0.0f);
			const float Direct   = powf(10.0f, Decibels * Record.OcclusionDirect / 20.0f);
			Out.GainL *= Direct;
			Out.GainR *= Direct;
			Out.Send  *= powf(10.0f, Decibels * Record.OcclusionReverb / 20.0f);

			const float CutoffHz = Math::Clamp(Playback.OcclusionLowPassHz, 20.0f, NoLowPassHz);
			const float DirectHz = NoLowPassHz * powf(CutoffHz / NoLowPassHz, Record.OcclusionDirect);
			if (DirectHz < NoLowPassHz * 0.95f)
				Out.DirectLowPassHz = DirectHz;
		}
		return Out;
	}

	void AudioSystem::SendVoiceParams(HSoundVoiceRecord& Record, bool bForce)
	{
		const HVoiceParams Params = ComputeVoiceParams(Record);

		const auto CutoffChanged = [](float Now, float Sent)
		{
			return (Now > 0.0f) != (Sent > 0.0f) || fabsf(Now - Sent) > Sent * 0.01f;
		};

		const float Epsilon  = 0.0001f;
		const bool  bChanged = fabsf(Params.GainL - Record.SentGainL) > Epsilon || fabsf(Params.GainR - Record.SentGainR) > Epsilon ||
			fabsf(Params.Send - Record.SentSend) > Epsilon || fabsf(Params.Pitch - Record.SentPitch) > Epsilon ||
			CutoffChanged(Params.LowPassHz, Record.SentLowPassHz) || CutoffChanged(Params.DirectLowPassHz, Record.SentDirectLowPassHz);
		if (!bChanged && !bForce)
			return;

		Record.SentGainL     = Params.GainL;
		Record.SentGainR     = Params.GainR;
		Record.SentSend      = Params.Send;
		Record.SentPitch     = Params.Pitch;
		Record.SentLowPassHz = Params.LowPassHz;
		Record.SentDirectLowPassHz = Params.DirectLowPassHz;

		HAudioCommand Command;
		Command.Type      = EAudioCommand::SetVoice;
		Command.Voice     = Record.Voice;
		Command.GainL     = Params.GainL;
		Command.GainR     = Params.GainR;
		Command.Send      = Params.Send;
		Command.Pitch     = Params.Pitch;
		Command.LowPassHz = Params.LowPassHz;
		Command.DirectLowPassHz = Params.DirectLowPassHz;
		Mixer.Push(Command);
	}

	// Speeds of the listener and of spatial sounds, from how far they moved this frame: smoothed,
	// and a jump (a teleport, a new level) is no speed at all.
	void AudioSystem::UpdateVelocities(float DeltaTime)
	{
		const auto Follow = [DeltaTime](Vector3& Velocity, Vector3& LastPosition, bool& bMoved, const Vector3& Position)
		{
			if (DeltaTime <= 0.0f)
				return;

			Vector3 Measured = bMoved ? (Position - LastPosition) / DeltaTime : Vector3(0, 0, 0);
			if (Measured.Length() > TeleportSpeed)
			{
				Measured = Vector3(0, 0, 0);
				Velocity = Vector3(0, 0, 0);
			}

			Velocity     = Velocity + (Measured - Velocity) * std::min(DeltaTime / VelocityEase, 1.0f);
			LastPosition = Position;
			bMoved       = true;
		};

		Follow(ListenerVelocity, LastListenerPosition, bListenerMoved, Listener.Position);
		for (HSoundVoiceRecord* Record : Playing)
		{
			if (!Record->bStopped && Record->Playback.bSpatial)
				Follow(Record->Velocity, Record->LastPosition, Record->bMoved, Record->Params.Position);
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Environment

	void AudioSystem::SetReverb(const HAudioReverbSettings& Settings)
	{
		const HAudioReverbSettings& Was = Reverb;
		if (Settings.Level == Was.Level && Settings.Size == Was.Size && Settings.Damping == Was.Damping && Settings.Width == Was.Width)
			return;

		Reverb = Settings;

		HAudioCommand Command;
		Command.Type   = EAudioCommand::SetReverb;
		Command.Reverb = Settings;
		Mixer.Push(Command);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Buses

	void AudioSystem::SendBus(EAudioBus Bus)
	{
		HAudioCommand Command;
		Command.Type      = EAudioCommand::SetBus;
		Command.Bus       = Bus;
		Command.BusParams = Buses[(int)Bus];
		Mixer.Push(Command);
	}

	void AudioSystem::SetBusVolume(EAudioBus Bus, float Volume)
	{
		Buses[(int)Bus].Volume = std::max(Volume, 0.0f);
		SendBus(Bus);
	}

	void AudioSystem::SetBusPaused(EAudioBus Bus, bool bPaused)
	{
		Buses[(int)Bus].bPaused = bPaused;
		SendBus(Bus);
	}

	void AudioSystem::SetBusLowPass(EAudioBus Bus, float CutoffHz)
	{
		Buses[(int)Bus].LowPassHz = std::max(CutoffHz, 0.0f);
		SendBus(Bus);
	}

	void AudioSystem::SetBusReverbSend(EAudioBus Bus, float Send)
	{
		Buses[(int)Bus].ReverbSend = std::max(Send, 0.0f);
		SendBus(Bus);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Frame

	void AudioSystem::Update(float DeltaTime)
	{
		PROFILE_CPU(CpuCounter_Audio_Update, Audio);
		CollectFinished();
		UpdateVelocities(DeltaTime);
		StartPending();
		SetProfilingCount(CountCounter_Audio_Playing, Playing.Size());

		for (HSoundVoiceRecord* Record : Playing)
		{
			if (!Record->bStopped)
				SendVoiceParams(*Record, false);
		}

		Mixer.Submit();

		// Voices whose last commands the audio thread has applied
		const u64 Consumed = Mixer.GetConsumedBatch();
		std::erase_if(PendingFree, [this, Consumed](const HPendingFree& Pending)
		{
			if (Consumed < Pending.AfterBatch)
				return false;

			DeleteVoice(Pending.Voice);
			return true;
		});

		FreeRetired();

		if (Silent != nullptr)
		{
			// No device: mix the time that passed, into nothing, so sounds still end
			const auto  Now     = std::chrono::steady_clock::now();
			const float Seconds = std::min(std::chrono::duration<float>(Now - Silent->Last).count(), 0.25f);
			const u32   Frames  = u32(Seconds * SampleRate);
			Silent->Last = Now;

			Silent->Buffer.resize((size_t)Frames * AudioMixer::OutputChannels);
			Mixer.Render(Silent->Buffer.data(), Frames);
		}
	}

	void AudioSystem::Render(float* Out, u32 Frames)
	{
		COLUMBUS_ASSERT_MESSAGE(Device == nullptr, "AudioSystem::Render: the device mixes when there is one");
		if (Device != nullptr)
			return;

		Mixer.Render(Out, Frames);
	}

	void AudioSystem::DeleteVoice(HAudioVoice* Voice)
	{
		Streamer.Close(Voice->Stream);
		delete Voice;
	}

	// Records of voices the audio thread is done with; their voices wait in PendingFree.
	void AudioSystem::CollectFinished()
	{
		for (size_t i = Playing.Size(); i-- > 0; )
		{
			HSoundVoiceRecord* Record = Playing[i];
			if (!Record->Voice->bFinished.load(std::memory_order_acquire))
				continue;

			PendingFree.push_back({ Record->Voice, Mixer.GetFreeVoiceAfter() });
			Playing.Remove(Playing.GetHandleAtDenseIndex(i));
			delete Record; // releases the sound, which may unload it
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Sound lifetime

	void AudioSystem::RetireSound(Sound* Clip)
	{
		bool bPlaying = false;
		for (size_t i = 0; i < Playing.Size(); i++)
		{
			if (Playing[i]->Data != Clip)
				continue;

			bPlaying = true;
			Stop(Playing.GetHandleAtDenseIndex(i));
		}

		if (!bPlaying)
		{
			DestroySoundAsset(Clip);
			return;
		}

		Retired.push_back(Clip);
	}

	void AudioSystem::FreeRetired()
	{
		std::erase_if(Retired, [this](Sound* Clip)
		{
			for (HSoundVoiceRecord* Record : Playing)
			{
				if (Record->Data == Clip)
					return false;
			}

			DestroySoundAsset(Clip);
			return true;
		});
	}

}

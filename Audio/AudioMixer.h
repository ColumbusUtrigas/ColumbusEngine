#pragma once

#include "Audio/AudioAssets.h"
#include "Core/Types.h"

#include <atomic>
#include <memory>
#include <vector>

struct SDL_AudioStream;

// The audio backend: voices mixed into buses on the audio thread, and the output device.
//
// Threading. The main thread owns every allocation: it makes voices and command batches, and frees
// them. It records commands into a batch during the frame and publishes it with Submit. The audio
// thread takes the published batch, applies it in order and gives it back; it never locks,
// allocates or frees. Nothing is dropped and nothing is bounded:
//   - a batch the audio thread hasn't taken yet is taken back by the next Submit and the new
//     commands are appended to it, so order holds and commands only wait;
//   - voices are an intrusive list, so any number can play;
//   - what the audio thread reports is a flag on each voice (bFinished), not a queue to overflow.
// A finished voice may still be named by a batch the audio thread hasn't applied, so the main
// thread frees it only once GetConsumedBatch() reaches the batch it noted (GetFreeVoiceAfter).
//
// Signal flow. A voice is read (interpolated at its pitch) and low-passed (the play's, air), then
// added, mono, to its bus's reverb send at its send level, and low-passed again (occlusion: what
// comes straight to the listener) into its bus at its gains. Each bus low-passes and scales both;
// the sends feed one reverb (Freeverb: eight combs and four all-passes a side), whose output joins
// the buses in Master.

namespace Columbus
{

	// An encoded voice's decoded frames: the stream thread (AudioStreamer) fills it ahead of the
	// audio thread, which reads it. Frames are numbered along the voice's own timeline, from the
	// frame it started at, and a loop counts on past its end, so the voice's cursor indexes it
	// directly. A frame is in the ring from when Written passes it until Read does. Reading ahead
	// of Written is an underrun: the voice is silent and holds its place, it never waits.
	struct HAudioStreamRing
	{
		u64                    Capacity = 0; // frames, a power of two
		u64                    Mask     = 0;
		u32                    Channels = 0; // 1 or 2
		std::unique_ptr<i16[]> Samples;      // Capacity * Channels

		std::atomic<u64> Written = 0;     // stream thread: frames before it are in
		std::atomic<u64> Read    = 0;     // audio thread: frames before it are no longer needed
		std::atomic<u64> End     = ~0ull; // stream thread: the timeline ends here (all written)

		const i16* GetFrame(u64 Frame) const { return Samples.get() + (Frame & Mask) * Channels; }
	};

	// One playing sound. Made by the main thread and given to the mixer by a Start command; from
	// then until bFinished only the audio thread touches it, apart from reading the constants.
	struct HAudioVoice
	{
		// Constants, set before Start
		const i16*        Samples    = nullptr; // a sound in memory
		HAudioStreamRing* Stream     = nullptr; // or one decoded as it plays: Samples is null
		u64               FrameCount = 0;
		u32        Channels   = 0;
		double     RateRatio  = 1.0; // sound rate / output rate
		EAudioBus  Bus        = EAudioBus::SFX;
		bool       bLoop      = false;
		bool       bDownmix   = false; // stereo played spatially: mixed to mono before the gains

		// Audio thread state. Gains, the reverb send, pitch and the low-pass ramp to what is set over
		// RampFrames, all together.
		double Cursor      = 0.0; // in frames of the sound (streamed: of its timeline); the main thread may set where it starts
		float  GainL       = 0.0f, GainR = 0.0f;
		float  Send        = 0.0f; // to the reverb
		float  Pitch       = 1.0f;
		float  LowPass     = 1.0f; // the low-pass's coefficient: 1 passes the sound as it is
		float  DirectLowPass = 1.0f; // a second one, on what goes to the bus only (occlusion), not the reverb send
		float  TargetGainL = 0.0f, TargetGainR = 0.0f, TargetSend = 0.0f, TargetPitch = 1.0f, TargetLowPass = 1.0f, TargetDirectLowPass = 1.0f;
		float  StepL       = 0.0f, StepR = 0.0f, StepSend = 0.0f, StepPitch = 0.0f, StepLowPass = 0.0f, StepDirectLowPass = 0.0f; // per frame while ramping
		u32    RampFrames  = 0;
		bool   bStopping   = false; // finishes when its ramp to silence ends
		float  Filter[4]   = {};    // the low-pass's two poles, left and right
		float  DirectFilter[4] = {};

		HAudioVoice* Prev = nullptr;
		HAudioVoice* Next = nullptr;

		// Set by the audio thread once the voice is out of its list and no longer read
		std::atomic<bool> bFinished = false;
		// The frame of the sound mixed last, published after every block (playheads, tools)
		std::atomic<u64> PlayedFrame = 0;
	};

	struct HAudioBusParams
	{
		float Volume     = 1.0f;
		bool  bPaused    = false; // its voices hold their place and are silent
		float LowPassHz  = 0.0f;  // one-pole low-pass cutoff; 0 is off
		float ReverbSend = 1.0f;  // scales what its voices send to the reverb
	};

	enum class EAudioCommand : u8
	{
		Start,     // Voice, GainL, GainR, Send, Pitch, LowPassHz, DirectLowPassHz: starts with them
		SetVoice,  // Voice, GainL, GainR, Send, Pitch, LowPassHz, DirectLowPassHz: ramps to them over a block
		Stop,      // Voice, Fade (seconds): ramps to silence, then finishes
		SetBus,    // Bus, BusParams
		SetReverb, // Reverb: eases to it
	};

	struct HAudioCommand
	{
		EAudioCommand        Type  = EAudioCommand::SetBus;
		HAudioVoice*         Voice = nullptr;
		float                GainL = 0.0f, GainR = 0.0f;
		float                Send  = 0.0f;
		float                Pitch = 1.0f;
		float                LowPassHz = 0.0f;       // 0 is off
		float                DirectLowPassHz = 0.0f; // 0 is off
		float                Fade  = 0.0f;
		EAudioBus            Bus   = EAudioBus::Master;
		HAudioBusParams      BusParams;
		HAudioReverbSettings Reverb;
	};

	class AudioMixer
	{
	public:
		static constexpr u32 OutputChannels = 2;
		static constexpr u32 BlockFrames    = 512; // mixed at a time; also the ramp of SetVoice

		explicit AudioMixer(u32 SampleRate);
		~AudioMixer();

		AudioMixer(const AudioMixer&) = delete;
		AudioMixer& operator=(const AudioMixer&) = delete;

		u32 GetSampleRate() const { return SampleRate; }

		// Main thread
		void Push(const HAudioCommand& Command);
		void Submit();
		u64  GetConsumedBatch() const { return ConsumedBatch.load(std::memory_order_acquire); }
		// What GetConsumedBatch must reach before a voice seen finished now can be freed: the last
		// published batch, or the one being recorded when it has commands.
		u64  GetFreeVoiceAfter() const { return Recording->Commands.empty() ? SubmittedBatch : SubmittedBatch + 1; }

		// Audio thread (the main thread when there is no device): applies the published commands,
		// then mixes Frames interleaved stereo frames into Out.
		void Render(float* Out, u32 Frames);

	private:
		struct HCommandBatch
		{
			std::vector<HAudioCommand> Commands;
			u64            Id       = 0;
			HCommandBatch* NextFree = nullptr;
		};

		struct HBusState
		{
			HAudioBusParams Params;
			float Volume      = 1.0f; // current, ramping to Params.Volume
			float Send        = 1.0f; // current, ramping to Params.ReverbSend
			float LowPassCoef = 0.0f; // 0 is off
			float LowPassL    = 0.0f, LowPassR = 0.0f, LowPassSend = 0.0f;
		};

		struct HReverb;

		HCommandBatch* TakeFreeBatch();
		void ApplyCommands();
		void Apply(const HAudioCommand& Command);
		void RenderBlock(float* Out, u32 Frames);
		bool MixVoice(HAudioVoice& Voice, float* Bus, float* Send, u32 Frames);
		bool MixStreamVoice(HAudioVoice& Voice, float* Bus, float* Send, u32 Frames);
		void FinishVoice(HAudioVoice& Voice);
		void ProcessSend(HBusState& Bus, float* Send, float* ReverbIn, u32 Frames, bool bApplyVolume);
		void ProcessBus(HBusState& Bus, float* Samples, u32 Frames);
		float GetLowPassCoef(float CutoffHz) const;

		const u32 SampleRate;

		// Main thread
		HCommandBatch* Recording      = nullptr;
		HCommandBatch* FreeBatches    = nullptr;
		u64            SubmittedBatch = 0;

		// Between the threads
		std::atomic<HCommandBatch*> Published     = nullptr; // main sets, audio takes
		std::atomic<HCommandBatch*> Returned      = nullptr; // audio pushes, main takes all
		std::atomic<u64>            ConsumedBatch = 0;

		// Audio thread
		bool                     bRendered = false;
		HAudioVoice*             Voices = nullptr;
		HBusState                Buses[(int)EAudioBus::Count];
		std::vector<float>       BusSamples;  // a stereo block per bus, allocated up front
		std::vector<float>       SendSamples; // a mono block per bus: what its voices send to the reverb
		std::vector<float>       ReverbInput; // a mono block
		std::unique_ptr<HReverb> Reverb;
	};

	// The default playback device, pulling from a mixer on SDL's audio thread.
	class AudioDevice
	{
	public:
		// Plays Mixer, which must outlive the device. IsOpen is false when no device could be opened.
		explicit AudioDevice(AudioMixer& Mixer);
		~AudioDevice();

		AudioDevice(const AudioDevice&) = delete;
		AudioDevice& operator=(const AudioDevice&) = delete;

		bool IsOpen() const { return Stream != nullptr; }

	private:
		static void Callback(void* UserData, SDL_AudioStream* Stream, int AdditionalAmount, int TotalAmount);

		AudioMixer&        Mixer;
		SDL_AudioStream*   Stream = nullptr;
		std::vector<float> Buffer; // one block, allocated up front
	};

}

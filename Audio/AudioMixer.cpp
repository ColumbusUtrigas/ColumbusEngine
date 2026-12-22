#include "Audio/AudioMixer.h"

#include "Core/Assert.h"
#include "Core/Timer.h"
#include "Profiling/Profiling.h"
#include "System/Log.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>

#if defined(_M_X64) || defined(__x86_64__)
	#include <xmmintrin.h>
	#define COLUMBUS_AUDIO_FLUSH_DENORMALS 1
#endif

// The audio thread's: each the latest of its callbacks
IMPLEMENT_THREAD_CPU_PROFILING_COUNTER("Mixer callback", "AudioThread", CpuCounter_Audio_MixerCallback);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Mixer load %", "AudioThread", CountCounter_Audio_MixerLoad, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Voices mixed", "AudioThread", CountCounter_Audio_VoicesMixed, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Stream underrun blocks (total)", "AudioThread", CountCounter_Audio_StreamUnderruns, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Commands sent", "Audio", CountCounter_Audio_Commands, true);

namespace Columbus
{

	static constexpr u32   MinStopFadeFrames = 64; // even an immediate stop ramps, so it doesn't click
	static constexpr float SampleScale       = 1.0f / 32768.0f;
	static constexpr float Pi                = 3.14159265358979f;
	static constexpr float ReverbEase        = 0.2f; // of the way to new reverb settings a block: ~50 ms

	// Passes most of the signal unchanged and bends only what goes over 0.8 toward 1.
	static float SoftClip(float Value)
	{
		const float Magnitude = fabsf(Value);
		if (Magnitude <= 0.8f)
			return Value;

		return copysignf(0.8f + 0.2f * tanhf((Magnitude - 0.8f) / 0.2f), Value);
	}

	// Filters' and the reverb's feedback decays into denormals, which are slow: flushed to zero
	// while mixing.
	struct HScopedFlushDenormals
	{
#if COLUMBUS_AUDIO_FLUSH_DENORMALS
		unsigned int Saved = _mm_getcsr();
		HScopedFlushDenormals()  { _mm_setcsr(Saved | 0x8040); } // flush to zero, denormals are zero
		~HScopedFlushDenormals() { _mm_setcsr(Saved); }
#endif
	};

	static void SetRamp(HAudioVoice& Voice, float GainL, float GainR, float Send, float Pitch, float LowPass, float DirectLowPass, u32 Frames)
	{
		Voice.TargetGainL         = GainL;
		Voice.TargetGainR         = GainR;
		Voice.TargetSend          = Send;
		Voice.TargetPitch         = Pitch;
		Voice.TargetLowPass       = LowPass;
		Voice.TargetDirectLowPass = DirectLowPass;
		Voice.StepL               = (GainL   - Voice.GainL)   / float(Frames);
		Voice.StepR               = (GainR   - Voice.GainR)   / float(Frames);
		Voice.StepSend            = (Send    - Voice.Send)    / float(Frames);
		Voice.StepPitch           = (Pitch   - Voice.Pitch)   / float(Frames);
		Voice.StepLowPass         = (LowPass - Voice.LowPass) / float(Frames);
		Voice.StepDirectLowPass   = (DirectLowPass - Voice.DirectLowPass) / float(Frames);
		Voice.RampFrames          = Frames;
	}

	// Two one-pole low-passes, 12 dB an octave, on a frame. Off (a coefficient of 1), they follow the
	// sound, so turning on doesn't jump.
	static inline void LowPassFrame(float Coef, float* State, float& Left, float& Right)
	{
		if (Coef < 1.0f)
		{
			State[0] += Coef * (Left  - State[0]);
			State[1] += Coef * (State[0] - State[1]);
			State[2] += Coef * (Right - State[2]);
			State[3] += Coef * (State[2] - State[3]);
			Left  = State[1];
			Right = State[3];
		}
		else
		{
			State[0] = State[1] = Left;
			State[2] = State[3] = Right;
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Reverb: Freeverb (Jezar at Dreampoint, public domain). Eight parallel low-passed combs into
	// four all-passes in series, a side; the right side's delays are a little longer, for width.

	struct AudioMixer::HReverb
	{
		struct HComb
		{
			std::vector<float> Buffer;
			u32   Index = 0;
			float Store = 0.0f;

			float Process(float Input, float Feedback, float Damp)
			{
				const float Output = Buffer[Index];
				Store = Output * (1.0f - Damp) + Store * Damp;
				Buffer[Index] = Input + Store * Feedback;
				if (++Index == Buffer.size())
					Index = 0;
				return Output;
			}
		};

		struct HAllPass
		{
			std::vector<float> Buffer;
			u32 Index = 0;

			float Process(float Input)
			{
				const float Delayed = Buffer[Index];
				Buffer[Index] = Input + Delayed * 0.5f;
				if (++Index == Buffer.size())
					Index = 0;
				return Delayed - Input;
			}
		};

		static constexpr u32   CombTuning[8]    = { 1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617 }; // at 44.1 kHz
		static constexpr u32   AllPassTuning[4] = { 556, 441, 341, 225 };
		static constexpr u32   StereoSpread     = 23;
		static constexpr float InputGain        = 0.015f;

		HComb    Combs[2][8];
		HAllPass AllPasses[2][4];

		HAudioReverbSettings Target;
		float Feedback = 0.84f, Damp = 0.2f, Wet = 0.0f, Width = 1.0f; // current, easing to Target
		bool  bCleared = true;

		explicit HReverb(u32 SampleRate)
		{
			const double Scale = SampleRate / 44100.0;
			for (u32 Side = 0; Side < 2; Side++)
			{
				for (u32 i = 0; i < 8; i++)
					Combs[Side][i].Buffer.resize(std::max<u32>(1, u32((CombTuning[i] + Side * StereoSpread) * Scale)));
				for (u32 i = 0; i < 4; i++)
					AllPasses[Side][i].Buffer.resize(std::max<u32>(1, u32((AllPassTuning[i] + Side * StereoSpread) * Scale)));
			}
			Target.Level = 0.0f;
		}

		void Clear()
		{
			for (u32 Side = 0; Side < 2; Side++)
			{
				for (HComb& Comb : Combs[Side])
				{
					std::fill(Comb.Buffer.begin(), Comb.Buffer.end(), 0.0f);
					Comb.Store = 0.0f;
				}
				for (HAllPass& AllPass : AllPasses[Side])
					std::fill(AllPass.Buffer.begin(), AllPass.Buffer.end(), 0.0f);
			}
		}

		// Adds the reverb of In (mono) to Out (stereo).
		void Process(const float* In, float* Out, u32 Frames)
		{
			const float TargetWet = std::clamp(Target.Level, 0.0f, 1.0f);
			if (Wet < 0.0001f && TargetWet == 0.0f)
			{
				// Silent: what rings in the delays is dropped, so it doesn't come back with the next room
				Wet = 0.0f;
				if (!bCleared)
					Clear();
				bCleared = true;
				return;
			}
			bCleared = false;

			Feedback += (std::clamp(Target.Size, 0.0f, 1.0f) * 0.28f + 0.7f - Feedback) * ReverbEase;
			Damp     += (std::clamp(Target.Damping, 0.0f, 1.0f) * 0.4f - Damp) * ReverbEase;
			Width    += (std::clamp(Target.Width, 0.0f, 1.0f) - Width) * ReverbEase;

			const float StartWet = Wet;
			Wet += (TargetWet - Wet) * ReverbEase;
			const float WetStep = (Wet - StartWet) / float(Frames);

			for (u32 i = 0; i < Frames; i++)
			{
				const float Input = In[i] * InputGain;
				float Left = 0.0f, Right = 0.0f;
				for (u32 c = 0; c < 8; c++)
				{
					Left  += Combs[0][c].Process(Input, Feedback, Damp);
					Right += Combs[1][c].Process(Input, Feedback, Damp);
				}
				for (u32 a = 0; a < 4; a++)
				{
					Left  = AllPasses[0][a].Process(Left);
					Right = AllPasses[1][a].Process(Right);
				}

				const float FrameWet = StartWet + WetStep * float(i + 1);
				const float Wet1 = FrameWet * (Width * 0.5f + 0.5f);
				const float Wet2 = FrameWet * ((1.0f - Width) * 0.5f);
				Out[i * 2 + 0] += Left * Wet1 + Right * Wet2;
				Out[i * 2 + 1] += Right * Wet1 + Left * Wet2;
			}
		}
	};

	AudioMixer::AudioMixer(u32 InSampleRate) : SampleRate(InSampleRate)
	{
		COLUMBUS_ASSERT_MESSAGE(InSampleRate > 0, "AudioMixer: invalid sample rate");

		Recording = new HCommandBatch();
		BusSamples.resize((size_t)EAudioBus::Count * BlockFrames * OutputChannels);
		SendSamples.resize((size_t)EAudioBus::Count * BlockFrames);
		ReverbInput.resize(BlockFrames);
		Reverb = std::make_unique<HReverb>(SampleRate);
	}

	AudioMixer::~AudioMixer()
	{
		auto DeleteList = [](HCommandBatch* Batch)
		{
			while (Batch != nullptr)
			{
				HCommandBatch* Next = Batch->NextFree;
				delete Batch;
				Batch = Next;
			}
		};

		delete Recording;
		delete Published.exchange(nullptr);
		DeleteList(Returned.exchange(nullptr));
		DeleteList(FreeBatches);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Main thread: recording and publishing commands

	AudioMixer::HCommandBatch* AudioMixer::TakeFreeBatch()
	{
		// Batches the audio thread gave back
		HCommandBatch* Batch = Returned.exchange(nullptr, std::memory_order_acquire);
		while (Batch != nullptr)
		{
			HCommandBatch* Next = Batch->NextFree;
			Batch->Commands.clear();
			Batch->NextFree = FreeBatches;
			FreeBatches = Batch;
			Batch = Next;
		}

		if (FreeBatches == nullptr)
			return new HCommandBatch();

		HCommandBatch* Free = FreeBatches;
		FreeBatches = Free->NextFree;
		Free->NextFree = nullptr;
		return Free;
	}

	void AudioMixer::Push(const HAudioCommand& Command)
	{
		Recording->Commands.push_back(Command);
	}

	void AudioMixer::Submit()
	{
		if (Recording->Commands.empty())
			return;

		AddProfilingCount(CountCounter_Audio_Commands, Recording->Commands.size());
		Recording->Id = ++SubmittedBatch;

		HCommandBatch* NotTaken = Published.exchange(nullptr, std::memory_order_acq_rel);
		if (NotTaken != nullptr)
		{
			// The audio thread hasn't applied the last batch yet: append to it, keeping the order
			NotTaken->Commands.insert(NotTaken->Commands.end(), Recording->Commands.begin(), Recording->Commands.end());
			NotTaken->Id = Recording->Id;
			Recording->Commands.clear();
			Published.store(NotTaken, std::memory_order_release);
			return;
		}

		Published.store(Recording, std::memory_order_release);
		Recording = TakeFreeBatch();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Audio thread: applying commands

	void AudioMixer::ApplyCommands()
	{
		HCommandBatch* Batch = Published.exchange(nullptr, std::memory_order_acquire);
		if (Batch == nullptr)
			return;

		for (const HAudioCommand& Command : Batch->Commands)
		{
			Apply(Command);
		}

		ConsumedBatch.store(Batch->Id, std::memory_order_release);

		HCommandBatch* Head = Returned.load(std::memory_order_relaxed);
		do
		{
			Batch->NextFree = Head;
		} while (!Returned.compare_exchange_weak(Head, Batch, std::memory_order_release, std::memory_order_relaxed));
	}

	// A one-pole low-pass's coefficient for CutoffHz: 1 (passes all) when off or above the audible.
	float AudioMixer::GetLowPassCoef(float CutoffHz) const
	{
		if (CutoffHz <= 0.0f || CutoffHz >= 20000.0f || CutoffHz >= SampleRate * 0.45f)
			return 1.0f;
		return 1.0f - expf(-2.0f * Pi * CutoffHz / SampleRate);
	}

	void AudioMixer::Apply(const HAudioCommand& Command)
	{
		if (Command.Type == EAudioCommand::SetBus)
		{
			HBusState& Bus = Buses[(int)Command.Bus];
			Bus.Params = Command.BusParams;
			if (!bRendered)
			{
				// Set up before anything plays: from the start, not ramped to
				Bus.Volume = Bus.Params.Volume;
				Bus.Send   = Bus.Params.ReverbSend;
			}

			const float Coef = GetLowPassCoef(Command.BusParams.LowPassHz);
			Bus.LowPassCoef = Coef < 1.0f ? Coef : 0.0f;
			return;
		}

		if (Command.Type == EAudioCommand::SetReverb)
		{
			Reverb->Target = Command.Reverb;
			return;
		}

		HAudioVoice& Voice = *Command.Voice;

		// A voice that ended on its own can still get the commands sent before the main thread knew
		if (Voice.bFinished.load(std::memory_order_relaxed))
			return;

		switch (Command.Type)
		{
		case EAudioCommand::Start:
			Voice.GainL   = Voice.TargetGainL   = Command.GainL;
			Voice.GainR   = Voice.TargetGainR   = Command.GainR;
			Voice.Send    = Voice.TargetSend    = Command.Send;
			Voice.Pitch   = Voice.TargetPitch   = Command.Pitch;
			Voice.LowPass = Voice.TargetLowPass = GetLowPassCoef(Command.LowPassHz);
			Voice.DirectLowPass = Voice.TargetDirectLowPass = GetLowPassCoef(Command.DirectLowPassHz);

			Voice.Prev = nullptr;
			Voice.Next = Voices;
			if (Voices != nullptr)
				Voices->Prev = &Voice;
			Voices = &Voice;
			break;

		case EAudioCommand::SetVoice:
			if (!Voice.bStopping)
				SetRamp(Voice, Command.GainL, Command.GainR, Command.Send, Command.Pitch, GetLowPassCoef(Command.LowPassHz), GetLowPassCoef(Command.DirectLowPassHz), BlockFrames);
			break;

		case EAudioCommand::Stop:
			if (!Voice.bStopping)
			{
				const u32 FadeFrames = std::max(MinStopFadeFrames, u32(std::max(Command.Fade, 0.0f) * SampleRate));
				SetRamp(Voice, 0.0f, 0.0f, 0.0f, Voice.Pitch, Voice.LowPass, Voice.DirectLowPass, FadeFrames);
				Voice.bStopping = true;
			}
			break;

		default:
			break;
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Audio thread: mixing

	void AudioMixer::Render(float* Out, u32 Frames)
	{
		HScopedFlushDenormals FlushDenormals;

		ApplyCommands();
		bRendered = true;

		while (Frames > 0)
		{
			const u32 Count = std::min(Frames, BlockFrames);
			RenderBlock(Out, Count);

			Out    += Count * OutputChannels;
			Frames -= Count;
		}
	}

	void AudioMixer::RenderBlock(float* Out, u32 Frames)
	{
		const u32 BusStride = BlockFrames * OutputChannels;
		auto GetBusSamples  = [&](EAudioBus Bus) { return BusSamples.data() + (size_t)Bus * BusStride; };
		auto GetSendSamples = [&](EAudioBus Bus) { return SendSamples.data() + (size_t)Bus * BlockFrames; };

		std::fill(BusSamples.begin(), BusSamples.end(), 0.0f);
		std::fill(SendSamples.begin(), SendSamples.end(), 0.0f);
		std::fill(ReverbInput.begin(), ReverbInput.end(), 0.0f);

		const bool bMasterPaused = Buses[(int)EAudioBus::Master].Params.bPaused;
		u32 Mixed = 0;
		for (HAudioVoice* Voice = Voices; Voice != nullptr; )
		{
			HAudioVoice* Next = Voice->Next;

			const bool bPaused = bMasterPaused || Buses[(int)Voice->Bus].Params.bPaused;
			if (!bPaused)
			{
				Mixed++;
				float* Bus  = GetBusSamples(Voice->Bus);
				float* Send = GetSendSamples(Voice->Bus);
				const bool bPlaying = Voice->Stream != nullptr ? MixStreamVoice(*Voice, Bus, Send, Frames) : MixVoice(*Voice, Bus, Send, Frames);
				if (bPlaying)
					Voice->PlayedFrame.store((u64)Voice->Cursor, std::memory_order_relaxed);
				else
					FinishVoice(*Voice);
			}

			Voice = Next;
		}
		SetProfilingCount(CountCounter_Audio_VoicesMixed, Mixed);

		float* Master = GetBusSamples(EAudioBus::Master);
		for (int Bus = 0; Bus < (int)EAudioBus::Count; Bus++)
		{
			if (Bus == (int)EAudioBus::Master)
				continue;

			// The send first: it ramps the bus's volume from where ProcessBus starts it
			ProcessSend(Buses[Bus], GetSendSamples((EAudioBus)Bus), ReverbInput.data(), Frames, true);

			float* Samples = GetBusSamples((EAudioBus)Bus);
			ProcessBus(Buses[Bus], Samples, Frames);

			for (u32 i = 0; i < Frames * OutputChannels; i++)
			{
				Master[i] += Samples[i];
			}
		}

		// Master's own voices send without its volume, which comes after, on the reverb too
		ProcessSend(Buses[(int)EAudioBus::Master], GetSendSamples(EAudioBus::Master), ReverbInput.data(), Frames, false);
		Reverb->Process(ReverbInput.data(), Master, Frames);

		ProcessBus(Buses[(int)EAudioBus::Master], Master, Frames);

		for (u32 i = 0; i < Frames * OutputChannels; i++)
		{
			Out[i] = SoftClip(Master[i]);
		}
	}

	// A frame of a voice once read: ramps, the low-pass, then into its bus and its reverb send.
	// False when a stop's fade has ended.
	static inline bool OutputVoiceFrame(HAudioVoice& Voice, float Left, float Right, float* Bus, float* Send, u32 i)
	{
		if (Voice.bDownmix)
		{
			Left = Right = (Left + Right) * 0.5f;
		}

		if (Voice.RampFrames > 0)
		{
			Voice.GainL   += Voice.StepL;
			Voice.GainR   += Voice.StepR;
			Voice.Send    += Voice.StepSend;
			Voice.Pitch   += Voice.StepPitch;
			Voice.LowPass += Voice.StepLowPass;
			Voice.DirectLowPass += Voice.StepDirectLowPass;

			if (--Voice.RampFrames == 0)
			{
				Voice.GainL   = Voice.TargetGainL;
				Voice.GainR   = Voice.TargetGainR;
				Voice.Send    = Voice.TargetSend;
				Voice.Pitch   = Voice.TargetPitch;
				Voice.LowPass = Voice.TargetLowPass;
				Voice.DirectLowPass = Voice.TargetDirectLowPass;

				if (Voice.bStopping)
					return false;
			}
		}

		// The play's and the air's low-pass on all of it; then occlusion's on what comes straight to the
		// listener only, as the room's reverb reaches it another way
		LowPassFrame(Voice.LowPass, Voice.Filter, Left, Right);
		if (Voice.Send > 0.0f)
			Send[i] += (Left + Right) * (0.5f * SampleScale) * Voice.Send;

		LowPassFrame(Voice.DirectLowPass, Voice.DirectFilter, Left, Right);
		Bus[i * 2 + 0] += Left  * SampleScale * Voice.GainL;
		Bus[i * 2 + 1] += Right * SampleScale * Voice.GainR;
		return true;
	}

	// Adds Frames of the voice to Bus and Send. False when the voice has ended.
	bool AudioMixer::MixVoice(HAudioVoice& Voice, float* Bus, float* Send, u32 Frames)
	{
		const i16* Samples    = Voice.Samples;
		const u64  FrameCount = Voice.FrameCount;

		for (u32 i = 0; i < Frames; i++)
		{
			if (Voice.Cursor >= (double)FrameCount)
			{
				if (!Voice.bLoop)
					return false;

				Voice.Cursor = fmod(Voice.Cursor, (double)FrameCount);
			}

			// Linear interpolation between the two frames around the cursor
			const u64   Frame0 = (u64)Voice.Cursor;
			const u64   Next   = Frame0 + 1;
			const u64   Frame1 = Next < FrameCount ? Next : (Voice.bLoop ? 0 : Frame0);
			const float T      = float(Voice.Cursor - (double)Frame0);

			float Left, Right;
			if (Voice.Channels == 1)
			{
				const float A = Samples[Frame0];
				const float B = Samples[Frame1];
				Left = Right = A + (B - A) * T;
			}
			else
			{
				const i16* A = Samples + Frame0 * 2;
				const i16* B = Samples + Frame1 * 2;
				Left  = A[0] + (B[0] - A[0]) * T;
				Right = A[1] + (B[1] - A[1]) * T;
			}

			if (!OutputVoiceFrame(Voice, Left, Right, Bus, Send, i))
				return false;

			Voice.Cursor += Voice.RateRatio * Voice.Pitch;
		}

		return true;
	}

	// MixVoice for a voice decoded as it plays: reads its ring, and on an underrun stays silent where it is.
	bool AudioMixer::MixStreamVoice(HAudioVoice& Voice, float* Bus, float* Send, u32 Frames)
	{
		HAudioStreamRing& Ring = *Voice.Stream;

		// End before Written: once End is seen, everything before it is too
		const u64 End     = Ring.End.load(std::memory_order_acquire);
		const u64 Written = Ring.Written.load(std::memory_order_acquire);

		for (u32 i = 0; i < Frames; i++)
		{
			const u64 Frame0 = (u64)Voice.Cursor;
			if (Frame0 >= End)
				return false;

			const u64 Frame1 = Frame0 + 1 < End ? Frame0 + 1 : Frame0;
			if (Frame1 >= Written)
			{
				// Underrun: the rest of the block is silent. Stopping doesn't wait for data.
				if (Voice.bStopping)
					return false;
				AddProfilingCount(CountCounter_Audio_StreamUnderruns, 1);
				break;
			}

			const float T = float(Voice.Cursor - (double)Frame0);
			const i16*  A = Ring.GetFrame(Frame0);
			const i16*  B = Ring.GetFrame(Frame1);

			float Left, Right;
			if (Ring.Channels == 1)
			{
				Left = Right = A[0] + (B[0] - A[0]) * T;
			}
			else
			{
				Left  = A[0] + (B[0] - A[0]) * T;
				Right = A[1] + (B[1] - A[1]) * T;
			}

			if (!OutputVoiceFrame(Voice, Left, Right, Bus, Send, i))
				return false;

			Voice.Cursor += Voice.RateRatio * Voice.Pitch;
		}

		Ring.Read.store((u64)Voice.Cursor, std::memory_order_release);
		return true;
	}

	void AudioMixer::FinishVoice(HAudioVoice& Voice)
	{
		if (Voice.Prev != nullptr)
			Voice.Prev->Next = Voice.Next;
		else
			Voices = Voice.Next;

		if (Voice.Next != nullptr)
			Voice.Next->Prev = Voice.Prev;

		Voice.Prev = Voice.Next = nullptr;
		Voice.bFinished.store(true, std::memory_order_release);
	}

	// A bus's reverb send: its low-pass, its volume (ramping as ProcessBus will) and its send level,
	// added to ReverbIn.
	void AudioMixer::ProcessSend(HBusState& Bus, float* Send, float* ReverbIn, u32 Frames, bool bApplyVolume)
	{
		const float StartVolume = bApplyVolume ? Bus.Volume : 1.0f;
		const float VolumeStep  = bApplyVolume ? (Bus.Params.Volume - StartVolume) / float(Frames) : 0.0f;
		const float StartSend   = Bus.Send;
		const float SendStep    = (Bus.Params.ReverbSend - StartSend) / float(Frames);
		const float Coef        = Bus.LowPassCoef;

		for (u32 i = 0; i < Frames; i++)
		{
			Bus.LowPassSend = Coef > 0.0f ? Bus.LowPassSend + Coef * (Send[i] - Bus.LowPassSend) : Send[i];

			const float Volume = (StartVolume + VolumeStep * float(i + 1)) * (StartSend + SendStep * float(i + 1));
			ReverbIn[i] += Bus.LowPassSend * Volume;
		}

		Bus.Send = Bus.Params.ReverbSend;
	}

	// The bus's low-pass, then its volume, ramping from the last block's to the one set.
	void AudioMixer::ProcessBus(HBusState& Bus, float* Samples, u32 Frames)
	{
		const float StartVolume = Bus.Volume;
		const float VolumeStep  = (Bus.Params.Volume - StartVolume) / float(Frames);
		const float Coef        = Bus.LowPassCoef;

		for (u32 i = 0; i < Frames; i++)
		{
			float& Left  = Samples[i * 2 + 0];
			float& Right = Samples[i * 2 + 1];

			// Off, the filter follows the signal, so turning it on doesn't jump
			Bus.LowPassL = Coef > 0.0f ? Bus.LowPassL + Coef * (Left  - Bus.LowPassL) : Left;
			Bus.LowPassR = Coef > 0.0f ? Bus.LowPassR + Coef * (Right - Bus.LowPassR) : Right;

			const float Volume = StartVolume + VolumeStep * float(i + 1);
			Left  = Bus.LowPassL * Volume;
			Right = Bus.LowPassR * Volume;
		}

		Bus.Volume = Bus.Params.Volume;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Output device

	AudioDevice::AudioDevice(AudioMixer& InMixer) : Mixer(InMixer)
	{
		Buffer.resize(AudioMixer::BlockFrames * AudioMixer::OutputChannels);

		Log::Initialization("Audio initialization");

		// About 21 ms at 48 kHz
		SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "1024");
		if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
		{
			Log::Error("Audio: %s", SDL_GetError());
			return;
		}

		const SDL_AudioSpec Spec{ SDL_AUDIO_F32, (int)AudioMixer::OutputChannels, (int)Mixer.GetSampleRate() };
		Stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &Spec, &AudioDevice::Callback, this);
		if (Stream == nullptr)
		{
			Log::Error("Audio: no playback device could be opened: %s", SDL_GetError());
			SDL_QuitSubSystem(SDL_INIT_AUDIO);
			return;
		}

		SDL_ResumeAudioStreamDevice(Stream);
		Log::Initialization("Audio initialized: %s, %u Hz", SDL_GetCurrentAudioDriver(), Mixer.GetSampleRate());
	}

	AudioDevice::~AudioDevice()
	{
		if (Stream == nullptr)
			return;

		SDL_DestroyAudioStream(Stream); // closes the device once its callback has returned
		SDL_QuitSubSystem(SDL_INIT_AUDIO);
	}

	// SDL asks for AdditionalAmount more bytes, on its audio thread
	void AudioDevice::Callback(void* UserData, SDL_AudioStream* Stream, int AdditionalAmount, int)
	{
		AudioDevice& Device = *static_cast<AudioDevice*>(UserData);

		const u32 FrameSize = sizeof(float) * AudioMixer::OutputChannels;
		u32 Frames = AdditionalAmount > 0 ? (u32(AdditionalAmount) + FrameSize - 1) / FrameSize : 0;
		if (Frames == 0)
			return;

		static thread_local bool bNamed = false;
		if (!bNamed)
		{
			SetProfilingThreadName("Audio mixer", 1001);
			bNamed = true;
		}
		PROFILE_SCOPE("Mix audio", Audio);
		PROFILE_TEXT("%u frames", Frames);

		// Its time, and its load: that time against how long what it made plays for
		Timer CallbackTimer;
		const double PlaysMs = 1000.0 * Frames / Device.Mixer.GetSampleRate();
		while (Frames > 0)
		{
			const u32 Count = std::min(Frames, AudioMixer::BlockFrames);
			Device.Mixer.Render(Device.Buffer.data(), Count);
			SDL_PutAudioStreamData(Stream, Device.Buffer.data(), int(Count * FrameSize));
			Frames -= Count;
		}
		const double TookMs = CallbackTimer.Elapsed() * 1000.0;
		SetProfilingTime(CpuCounter_Audio_MixerCallback, TookMs);
		SetProfilingCount(CountCounter_Audio_MixerLoad, u64(100.0 * TookMs / PlaysMs + 0.5));
	}

}

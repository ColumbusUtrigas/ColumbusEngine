#include "Audio/AudioStream.h"

#include "Core/AsyncIO.h"
#include "Core/Timer.h"
#include "Profiling/Profiling.h"
#include "System/Log.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>
#include <deque>

// Declarations only: AudioAssets.cpp compiles it
#define STB_VORBIS_HEADER_ONLY
#include <stb_vorbis.c>

#undef L
#undef C
#undef R

IMPLEMENT_THREAD_CPU_PROFILING_COUNTER("Decode pass", "AudioThread", CpuCounter_Audio_Decode);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Streams", "AudioThread", CountCounter_Audio_Streams, false);

namespace Columbus
{

	static constexpr u64 ReadChunk          = 64 * 1024;  // bytes a read
	static constexpr u64 ReadAhead          = 256 * 1024; // bytes read but not decoded, at most (with reads in flight)
	static constexpr u64 StreamedRingFrames = 32768;      // 0.68 s at 48 kHz: rides out slow reads
	static constexpr u64 InMemoryRingFrames = 16384;
	static constexpr u64 PrimeFrames        = 2048;       // decoded when a play of a sound in memory starts
	static constexpr u64 PCMChunkFrames     = 4096;
	static constexpr u64 VorbisPacketFrames = 8192;       // the most one Vorbis packet gives
	static constexpr u64 VorbisSeekLead     = 8192;       // a Vorbis seek starts on a page ending at least this before the frame

	// Vorbis output as stb_vorbis converts it when it decodes a whole sound (FAST_SCALED_FLOAT_TO_INT),
	// so a play decoded as it goes and the same sound decoded on load agree to the sample
	static i16 VorbisSampleToI16(float Value)
	{
		const float Magic  = 1.5f * (1 << 8) + 0.5f / (1 << 15);
		const int   Addend = ((150 - 15) << 23) + (1 << 22);

		const float Shifted = Value + Magic;
		int Bits;
		memcpy(&Bits, &Shifted, sizeof(Bits));
		return (i16)std::clamp(Bits - Addend, -32768, 32767);
	}

	struct AudioStreamer::HStream
	{
		HAudioStreamRing Ring;

		std::shared_ptr<const HSoundData> Data;
		bool bLoop    = false;
		bool bStarted = false;
		bool bEnded   = false;

		u64 StartFrame  = 0; // where it starts in the sound
		u64 SkipTo      = 0; // decoded frames before this are dropped (seeking)
		u64 SourceFrame = 0; // the frame of the sound decoded next (PCM, ADPCM)
		u64 Written     = 0; // Ring.Written as this thread has it
		u64 PassStart   = 0; // Written when it last started from a frame: a loop round that gives nothing ends it

		// Input, by offset in the data: decoded up to DataPos. A streamed sound has the data from
		// InputBase on in Input, and reads more from NextRead
		u64                    DataPos   = 0;
		u64                    InputBase = 0;
		std::vector<u8>        Input;
		u64                    NextRead  = 0;
		std::deque<HIORequest> Reads; // in flight, in data order

		stb_vorbis*      Vorbis      = nullptr;
		u64              PendingSeek = 0; // Vorbis: where to go once the headers are read (0: on from them)
		std::vector<i16> Block;           // ADPCM: a decoded block

		~HStream()
		{
			CancelReads();
			if (Vorbis != nullptr)
				stb_vorbis_close(Vorbis);
		}

		void CancelReads()
		{
			for (HIORequest Request : Reads)
				AsyncIO::Get().Cancel(Request);
			Reads.clear();
		}

		u64 GetRoom() const
		{
			return Ring.Read.load(std::memory_order_acquire) + Ring.Capacity - Written;
		}

		u64 GetMaxPacketFrames() const
		{
			switch (Data->Format)
			{
			case ESoundFormat::ADPCM:  return GetADPCMFramesPerBlock(Data->BlockAlign, Data->Channels);
			case ESoundFormat::Vorbis: return VorbisPacketFrames;
			default:                   return PCMChunkFrames;
			}
		}

		void Finish()
		{
			bEnded = true;
			CancelReads();
			Ring.End.store(Written, std::memory_order_release);
		}

		///////////////////////////////////////////////////////////////////////////////////////////
		// Input

		const u8* GetInput(u64& Available) const
		{
			if (!Data->IsStreamed())
			{
				const u64 Position = std::min<u64>(DataPos, Data->Memory.size());
				Available = Data->Memory.size() - Position;
				return Data->Memory.data() + Position;
			}
			Available = InputBase + Input.size() - DataPos;
			return Input.data() + (DataPos - InputBase);
		}

		bool IsInputEnded() const
		{
			return !Data->IsStreamed() || (NextRead >= Data->Size && Reads.empty());
		}

		void SeekInput(u64 Offset)
		{
			CancelReads();
			DataPos   = Offset;
			InputBase = Offset;
			NextRead  = Offset;
			Input.clear();
		}

		// Takes finished reads and starts new ones. False when a read failed.
		bool UpdateReads(bool& bWork)
		{
			if (!Data->IsStreamed())
				return true;

			AsyncIO& IO = AsyncIO::Get();
			while (!Reads.empty())
			{
				const EIOStatus Status = IO.GetStatus(Reads.front());
				if (Status == EIOStatus::Pending || Status == EIOStatus::Reading)
					break;

				std::vector<u8> Bytes;
				if (!IO.TakeBytes(Reads.front(), Bytes))
				{
					Log::Error("Couldn't stream %s: %s", Data->Path.c_str(), IO.GetError(Reads.front()).c_str());
					IO.Cancel(Reads.front());
					Reads.pop_front();
					return false;
				}
				Reads.pop_front();

				// What was decoded goes
				Input.erase(Input.begin(), Input.begin() + (DataPos - InputBase));
				InputBase = DataPos;
				Input.insert(Input.end(), Bytes.begin(), Bytes.end());
				bWork = true;
			}

			while (Reads.size() < 2 && NextRead < Data->Size && (InputBase + Input.size() - DataPos) + Reads.size() * ReadChunk < ReadAhead)
			{
				const u64 Size = std::min(ReadChunk, Data->Size - NextRead);
				Reads.push_back(IO.Request(Data->Path, EIOPriority::Stream, Data->Offset + NextRead, Size));
				NextRead += Size;
				bWork = true;
			}
			return true;
		}

		///////////////////////////////////////////////////////////////////////////////////////////
		// Decoding

		// Adds Frames decoded frames, the first being frame First of the sound, to the ring, but
		// those before SkipTo. Sample(Frame, Channel) reads them.
		template <typename SampleFn>
		void Emit(u64 First, u64 Frames, SampleFn&& Sample)
		{
			const u64 Skip     = SkipTo > First ? std::min(Frames, SkipTo - First) : 0;
			const u32 Channels = Ring.Channels;
			for (u64 Frame = Skip; Frame < Frames; Frame++)
			{
				i16* Destination = Ring.Samples.get() + (Written & Ring.Mask) * Channels;
				for (u32 Channel = 0; Channel < Channels; Channel++)
					Destination[Channel] = Sample(Frame, Channel);
				Written++;
			}
			Ring.Written.store(Written, std::memory_order_release);
		}

		// Decodes from frame Frame of the sound on: when it starts, and when a loop goes round.
		bool Restart(u64 Frame)
		{
			const HSoundData& Sound = *Data;
			SkipTo    = Frame;
			PassStart = Written;
			if (Frame >= Sound.FrameCount)
				return false;

			switch (Sound.Format)
			{
			case ESoundFormat::PCM:
				SeekInput(Frame * Sound.BlockAlign);
				SourceFrame = Frame;
				return true;

			case ESoundFormat::ADPCM:
			{
				const u64 FramesPerBlock = GetADPCMFramesPerBlock(Sound.BlockAlign, Sound.Channels);
				const u64 BlockIndex     = Frame / FramesPerBlock;
				SeekInput(BlockIndex * Sound.BlockAlign);
				SourceFrame = BlockIndex * FramesPerBlock;
				return true;
			}

			case ESoundFormat::Vorbis:
				// The headers first, then on from them or from a page well before the frame: the
				// decoder knows where it is again at the end of that page, and what is before it goes
				if (Vorbis != nullptr)
					stb_vorbis_close(Vorbis);
				Vorbis = nullptr;
				SeekInput(0);
				PendingSeek = 0;
				for (const HSoundSeekPoint& Point : Sound.SeekTable)
				{
					if (Point.Frame + VorbisSeekLead > Frame)
						break;
					PendingSeek = Point.Offset;
				}
				return true;
			}
			return false;
		}

		// One decode step into the ring, which has room for it. 1: something was decoded (or input
		// used), 0: needs more input, -1: the sound is decoded to its end.
		int Decode()
		{
			PROFILE_SCOPE("Decode packet", Audio);
			const HSoundData& Sound = *Data;
			u64 Available = 0;
			const u8*  In     = GetInput(Available);
			const bool bEnded = IsInputEnded();

			switch (Sound.Format)
			{
			case ESoundFormat::PCM:
			{
				if (SourceFrame >= Sound.FrameCount)
					return -1;
				const u64 Frames = std::min({ Available / Sound.BlockAlign, PCMChunkFrames, Sound.FrameCount - SourceFrame });
				if (Frames == 0)
					return bEnded ? -1 : 0;

				const u32 Channels = Sound.Channels;
				Emit(SourceFrame, Frames, [&](u64 Frame, u32 Channel)
				{
					i16 Value;
					memcpy(&Value, In + (Frame * Channels + Channel) * sizeof(i16), sizeof(i16));
					return Value;
				});
				SourceFrame += Frames;
				DataPos     += Frames * Sound.BlockAlign;
				return 1;
			}

			case ESoundFormat::ADPCM:
			{
				if (SourceFrame >= Sound.FrameCount)
					return -1;
				if (Available < Sound.BlockAlign)
					return bEnded ? -1 : 0;

				const u64 FramesPerBlock = GetADPCMFramesPerBlock(Sound.BlockAlign, Sound.Channels);
				const u64 Frames         = std::min(FramesPerBlock, Sound.FrameCount - SourceFrame);
				if (!DecodeMSADPCMData(In, Sound.BlockAlign, Sound.Channels, Sound.BlockAlign, Frames, Block))
					return -1;

				const u32 Channels = Sound.Channels;
				Emit(SourceFrame, Frames, [&](u64 Frame, u32 Channel) { return Block[Frame * Channels + Channel]; });
				SourceFrame += FramesPerBlock;
				DataPos     += Sound.BlockAlign;
				return 1;
			}

			case ESoundFormat::Vorbis:
			{
				if (Available == 0)
					return bEnded ? -1 : 0;

				if (Vorbis == nullptr)
				{
					int Used = 0, Error = 0;
					Vorbis = stb_vorbis_open_pushdata(In, (int)std::min<u64>(Available, INT_MAX), &Used, &Error, nullptr);
					if (Vorbis == nullptr)
					{
						if (Error == VORBIS_need_more_data && !bEnded)
							return 0;
						Log::Error("Couldn't decode %s: Vorbis error %d", Sound.IsStreamed() ? Sound.Path.c_str() : "a sound", Error);
						return -1;
					}
					DataPos += (u64)Used;
					if (PendingSeek > DataPos)
					{
						stb_vorbis_flush_pushdata(Vorbis);
						SeekInput(PendingSeek);
					}
					PendingSeek = 0;
					return 1;
				}

				int     DecodedChannels = 0;
				float** Output = nullptr;
				int     Frames = 0;
				const int Used = stb_vorbis_decode_frame_pushdata(Vorbis, In, (int)std::min<u64>(Available, INT_MAX), &DecodedChannels, &Output, &Frames);
				if (Used == 0 && Frames == 0)
					return bEnded ? -1 : 0;

				DataPos += (u64)Used;
				if (Frames > 0)
				{
					// Where these are: known from the end of the first page decoded; before that
					// (after a seek) they are dropped
					const int Offset = stb_vorbis_get_sample_offset(Vorbis);
					if (Offset >= Frames)
					{
						Emit(u64(Offset - Frames), (u64)Frames, [&](u64 Frame, u32 Channel)
						{
							return VorbisSampleToI16(Output[std::min<int>(Channel, DecodedChannels - 1)][Frame]);
						});
					}
				}
				return 1;
			}
			}
			return -1;
		}

		// Reads and decodes while the ring has room, at most about Budget frames. True when it did anything.
		bool Service(u64 Budget = ~0ull)
		{
			if (bEnded)
				return false;

			if (!bStarted)
			{
				bStarted = true;
				if (!Restart(StartFrame))
				{
					Finish();
					return true;
				}
			}

			bool bWork = false;
			if (!UpdateReads(bWork))
			{
				Finish();
				return true;
			}

			const u64 Before = Written;
			while (GetRoom() >= GetMaxPacketFrames() && Written - Before < Budget)
			{
				const int Result = Decode();
				if (Result == 0)
					break;

				bWork = true;
				if (Result > 0)
					continue;

				// The end: round again (unless the last time round gave nothing), or the end of the play
				if (!bLoop || Written == PassStart || !Restart(0))
				{
					Finish();
					break;
				}
				UpdateReads(bWork);
			}
			return bWork;
		}
	};

	AudioStreamer::AudioStreamer()
	{
		Thread = std::thread(&AudioStreamer::Run, this);
	}

	AudioStreamer::~AudioStreamer()
	{
		{
			std::lock_guard Lock(Mutex);
			bQuit = true;
		}
		Wake.notify_all();
		if (Thread.joinable())
			Thread.join();
	}

	HAudioStreamRing* AudioStreamer::Open(std::shared_ptr<const HSoundData> Data, u64 StartFrame, bool bLoop)
	{
		const bool bStreamed = Data->IsStreamed();

		auto Stream = std::make_unique<HStream>();
		Stream->Ring.Capacity = bStreamed ? StreamedRingFrames : InMemoryRingFrames;
		Stream->Ring.Mask     = Stream->Ring.Capacity - 1;
		Stream->Ring.Channels = Data->Channels;
		Stream->Ring.Samples  = std::make_unique<i16[]>(Stream->Ring.Capacity * Data->Channels);
		Stream->Ring.Written  = StartFrame;
		Stream->Ring.Read     = StartFrame;
		Stream->Data          = std::move(Data);
		Stream->bLoop         = bLoop;
		Stream->StartFrame    = StartFrame;
		Stream->Written       = StartFrame;

		// In memory: its start decoded now, so it is heard at once
		if (!bStreamed)
			Stream->Service(PrimeFrames);

		HAudioStreamRing* Ring = &Stream->Ring;
		{
			std::lock_guard Lock(Mutex);
			Opened.push_back(std::move(Stream));
		}
		Wake.notify_one();
		return Ring;
	}

	void AudioStreamer::Close(HAudioStreamRing* Ring)
	{
		if (Ring == nullptr)
			return;

		std::lock_guard Lock(Mutex);
		auto It = std::find_if(Opened.begin(), Opened.end(), [Ring](const auto& Stream) { return &Stream->Ring == Ring; });
		if (It != Opened.end())
			Opened.erase(It); // never taken by the thread
		else
			Closed.push_back(Ring);
	}

	void AudioStreamer::SetPaused(bool bInPaused)
	{
		{
			std::lock_guard Lock(Mutex);
			bPaused = bInPaused;
		}
		Wake.notify_one();
	}

	void AudioStreamer::Run()
	{
		SetProfilingThreadName("Audio decode", 1001);

		std::vector<std::unique_ptr<HStream>> Streams; // this thread's
		bool bWork = false;

		while (true)
		{
			bool bHeld = false;
			{
				std::unique_lock Lock(Mutex);
				auto HasNews = [&] { return bQuit || !Opened.empty() || !Closed.empty(); };
				if (Streams.empty())
					Wake.wait(Lock, HasNews);
				else if (!bWork)
					Wake.wait_for(Lock, std::chrono::milliseconds(2), HasNews); // reads in flight, rings full: look again soon

				if (bQuit)
					break;

				for (auto& Stream : Opened)
					Streams.push_back(std::move(Stream));
				Opened.clear();

				for (HAudioStreamRing* Ring : Closed)
					std::erase_if(Streams, [Ring](const auto& Stream) { return &Stream->Ring == Ring; });
				Closed.clear();

				bHeld = bPaused;
			}

			bWork = false;
			if (bHeld)
				continue;

			// The decode thread's latest pass over its streams, timed when it did something
			Timer PassTimer;
			for (auto& Stream : Streams)
				bWork = Stream->Service() || bWork;
			SetProfilingCount(CountCounter_Audio_Streams, Streams.size());
			if (bWork)
				SetProfilingTime(CpuCounter_Audio_Decode, PassTimer.Elapsed() * 1000.0);
		}
	}

}

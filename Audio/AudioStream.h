#pragma once

#include "Audio/AudioAssets.h"
#include "Audio/AudioMixer.h"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// Plays of encoded sounds (Sound::Encoded: ADPCM or Vorbis kept compressed in memory, or any
// format streamed). One thread keeps every such play's ring (HAudioStreamRing) decoded ahead of
// the audio thread. A streamed sound's data is read from its .cas in chunks through AsyncIO, at
// EIOPriority::Stream so streams go before asset loads; a sound in memory is decoded from there.
// The thread works only while a ring has room, so a paused or starved play costs nothing.
//
// Seeking (a play's StartTime) decodes from the block (ADPCM, PCM) or page (Vorbis, from the seek
// table) before the frame and drops what comes before it. A loop decodes again from the start.
// The audio thread never waits on any of this: a ring that runs dry is an underrun, heard as a gap.
// A sound in memory is decoded a little on the main thread when its play starts, so it is heard at
// once.
//
// Main thread: Open when a voice starts, Close once the audio thread is done with the voice.

namespace Columbus
{

	class AudioStreamer
	{
	public:
		AudioStreamer();
		~AudioStreamer();

		AudioStreamer(const AudioStreamer&) = delete;
		AudioStreamer& operator=(const AudioStreamer&) = delete;

		// Starts decoding Data from StartFrame (a frame of the sound); the ring the voice reads,
		// whose timeline starts at StartFrame.
		HAudioStreamRing* Open(std::shared_ptr<const HSoundData> Data, u64 StartFrame, bool bLoop);

		// The voice no longer reads the ring: decoding stops, and the ring is freed on the stream thread.
		void Close(HAudioStreamRing* Ring);

		// Holds the stream thread, so rings run dry (tests).
		void SetPaused(bool bPaused);

	private:
		struct HStream;

		void Run();

		std::mutex              Mutex;
		std::condition_variable Wake;
		std::vector<std::unique_ptr<HStream>> Opened; // not yet taken by the stream thread
		std::vector<HAudioStreamRing*>        Closed; // to be freed by the stream thread
		bool bPaused = false;
		bool bQuit   = false;

		std::thread Thread;
	};

}

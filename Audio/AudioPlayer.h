#pragma once

#include <Audio/AudioMixer.h>

struct SDL_AudioStream;

namespace Columbus
{

	// Plays the mixer on the default playback device: SDL pulls from it on its audio thread.
	class AudioPlayer
	{
	public:
		AudioPlayer(uint16 Channels, uint32 Frequency, AudioMixer* Mixer);
		~AudioPlayer();

		void Play();
		void Stop();

	private:
		SDL_AudioStream* Stream = nullptr; // null when no device could be opened
	};

}

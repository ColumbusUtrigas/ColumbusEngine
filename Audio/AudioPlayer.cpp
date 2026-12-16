#include <Audio/AudioPlayer.h>
#include <System/Log.h>
#include <Core/Assert.h>
#include <SDL3/SDL.h>
#include <cstring>
#include <vector>

namespace Columbus
{

	// Fills Size frames from the mixer, at its speed
	static void MixFrames(AudioMixer* Mixer, Sound::Frame* Data, uint32 Size)
	{
		const float Speed = Mixer->GetSpeed();
		if (Speed == 0.0f)
		{
			memset(Data, 0, Size * sizeof(Sound::Frame));
			return;
		}

		if (Speed == 1.0f)
		{
			Mixer->Update(Data, Size);
			return;
		}

		// Resampled: Size * Speed frames from the mixer, and one more to interpolate towards
		static std::vector<Sound::Frame> Frames;
		const uint32 Needed = static_cast<uint32>(Size * Speed) + 2;
		if (Frames.size() < Needed)
			Frames.resize(Needed);
		memset(Frames.data(), 0, Needed * sizeof(Sound::Frame));
		Mixer->Update(Frames.data(), static_cast<uint32>(Size * Speed));

		const float Step = 1.0f / Speed;
		for (uint32 i = 0; i < Size; i++)
		{
			const uint32 Left  = static_cast<uint32>(i * Speed);
			const uint32 Right = Left + 1;
			const float S = fmodf(Step * i, Speed);
			Data[i].L = int16(Math::Mix(float(Frames[Left].L), float(Frames[Right].L), S));
			Data[i].R = int16(Math::Mix(float(Frames[Left].R), float(Frames[Right].R), S));
		}
	}

	// SDL asks for AdditionalAmount more bytes on its audio thread
	static void SDLCALL AudioStreamCallback(void* UserData, SDL_AudioStream* Stream, int AdditionalAmount, int TotalAmount)
	{
		const uint32 Size = static_cast<uint32>(AdditionalAmount > 0 ? AdditionalAmount : 0) / sizeof(Sound::Frame);
		if (Size == 0)
			return;

		static std::vector<Sound::Frame> Buffer;
		if (Buffer.size() < Size)
			Buffer.resize(Size);
		MixFrames(static_cast<AudioMixer*>(UserData), Buffer.data(), Size);
		SDL_PutAudioStreamData(Stream, Buffer.data(), static_cast<int>(Size * sizeof(Sound::Frame)));
	}

	AudioPlayer::AudioPlayer(uint16 Channels, uint32 Frequency, AudioMixer* Mixer)
	{
		Log::Initialization("Audio system initialization");
		COLUMBUS_ASSERT_MESSAGE(Channels == 2, "AudioPlayer::AudioPlayer(): the mixer gives stereo frames")
		COLUMBUS_ASSERT_MESSAGE(Frequency > 0, "AudioPlayer::AudioPlayer(): Invalid frequency")
		COLUMBUS_ASSERT_MESSAGE(Mixer, "AudioPlayer::AudioPlayer(): Invalid mixer")

		// About 23 ms at 44.1 kHz, as before
		SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "1024");
		if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
		{
			Log::Error("Audio: %s", SDL_GetError());
			return;
		}

		const SDL_AudioSpec Spec{ SDL_AUDIO_S16, static_cast<int>(Channels), static_cast<int>(Frequency) };
		Stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &Spec, AudioStreamCallback, Mixer);
		if (Stream == nullptr)
		{
			Log::Error("Audio: no playback device could be opened: %s", SDL_GetError());
			return;
		}

		const int AudioDriversCount = SDL_GetNumAudioDrivers();
		Log::Initialization("Audio drivers count: %i", AudioDriversCount);
		for (int i = 0; i < AudioDriversCount; i++)
			Log::Initialization("Audio driver (%i): %s", i + 1, SDL_GetAudioDriver(i));
		Log::Initialization("Current audio driver: %s", SDL_GetCurrentAudioDriver());

		int PlaybackCount = 0;
		if (SDL_AudioDeviceID* Devices = SDL_GetAudioPlaybackDevices(&PlaybackCount))
		{
			Log::Initialization("Audio playback devices count: %i", PlaybackCount);
			for (int i = 0; i < PlaybackCount; i++)
			{
				const char* Name = SDL_GetAudioDeviceName(Devices[i]);
				Log::Initialization("Audio playback device name (%i): %s", i + 1, Name != nullptr ? Name : "");
			}
			SDL_free(Devices);
		}

		Log::Initialization("Audio system initialized");
	}

	void AudioPlayer::Play()
	{
		if (Stream != nullptr)
			SDL_ResumeAudioStreamDevice(Stream);
	}

	void AudioPlayer::Stop()
	{
		if (Stream != nullptr)
			SDL_PauseAudioStreamDevice(Stream);
	}

	AudioPlayer::~AudioPlayer()
	{
		if (Stream != nullptr)
			SDL_DestroyAudioStream(Stream); // also closes the device, after its callback returns
	}

}

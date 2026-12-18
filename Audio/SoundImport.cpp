#include "Audio/AudioAssets.h"

#include "Core/Asset.h"
#include "System/Log.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_stdinc.h>
#include <vorbis/vorbisenc.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>

// Sound import: a source file becomes a sound asset's cooked audio. The source is kept in the asset
// as the file it was (Sound::Source), so importing again with other settings needs nothing else.
// Only the editor and tools import; the game never references this file, so it never links the
// Vorbis encoder.

namespace Columbus
{

	static constexpr double StreamFromSeconds = 15.0;
	static constexpr u32    ADPCMBlockBytes   = 512; // a channel's share of a block: 1012 frames

	SoundImportSettings GetDefaultSoundImportSettings(double Seconds)
	{
		SoundImportSettings Settings;
		if (Seconds >= StreamFromSeconds)
		{
			Settings.Format   = ESoundFormat::Vorbis;
			Settings.LoadMode = ESoundLoadMode::Streamed;
		}
		else
		{
			Settings.Format   = ESoundFormat::ADPCM;
			Settings.LoadMode = ESoundLoadMode::CompressedInMemory;
		}
		return Settings;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Conversion

	static void MixToMono(Sound& Clip)
	{
		if (Clip.Channels != 2)
			return;

		const u64  Frames = Clip.GetFrameCount();
		const i16* Stereo = Clip.GetSamples();
		std::vector<u8> Mono(Frames * sizeof(i16));
		i16* Out = reinterpret_cast<i16*>(Mono.data());
		for (u64 Frame = 0; Frame < Frames; Frame++)
			Out[Frame] = i16((int(Stereo[Frame * 2]) + int(Stereo[Frame * 2 + 1])) / 2);

		Clip.Samples.Bytes = std::move(Mono);
		Clip.Channels      = 1;
	}

	// SDL's resampler (a windowed sinc)
	static bool Resample(Sound& Clip, u32 Rate)
	{
		const SDL_AudioSpec From{ SDL_AUDIO_S16, (int)Clip.Channels, (int)Clip.SampleRate };
		const SDL_AudioSpec To{ SDL_AUDIO_S16, (int)Clip.Channels, (int)Rate };
		if (Clip.Samples.Size() > (u64)INT_MAX)
			return false;

		Uint8* Converted = nullptr;
		int    Length    = 0;
		if (!SDL_ConvertAudioSamples(&From, Clip.Samples.Data(), (int)Clip.Samples.Size(), &To, &Converted, &Length))
		{
			Log::Error("Couldn't resample a sound to %u Hz: %s", Rate, SDL_GetError());
			return false;
		}

		Clip.Samples.Bytes.assign(Converted, Converted + Length);
		Clip.SampleRate = Rate;
		SDL_free(Converted);
		return true;
	}

	// Ogg Vorbis at a quality, and where each page starts: the seek table
	static bool EncodeVorbis(const Sound& Clip, float Quality, std::vector<u8>& Out, std::vector<HSoundSeekPoint>& SeekTable)
	{
		vorbis_info Info;
		vorbis_info_init(&Info);
		if (vorbis_encode_init_vbr(&Info, (long)Clip.Channels, (long)Clip.SampleRate, std::clamp(Quality, 0.0f, 1.0f)) != 0)
		{
			vorbis_info_clear(&Info);
			Log::Error("Vorbis can't encode %u channels at %u Hz", Clip.Channels, Clip.SampleRate);
			return false;
		}

		vorbis_comment Comment;
		vorbis_comment_init(&Comment);
		vorbis_comment_add_tag(&Comment, "ENCODER", "Columbus Engine");

		vorbis_dsp_state State;
		vorbis_block     Block;
		vorbis_analysis_init(&State, &Info);
		vorbis_block_init(&State, &Block);

		ogg_stream_state Stream;
		ogg_stream_init(&Stream, (int)std::random_device{}());

		auto WritePage = [&](const ogg_page& Page)
		{
			const ogg_int64_t Granule = ogg_page_granulepos(&Page);
			if (Granule >= 0)
				SeekTable.push_back({ (u32)Granule, (u32)Out.size() });
			Out.insert(Out.end(), Page.header, Page.header + Page.header_len);
			Out.insert(Out.end(), Page.body, Page.body + Page.body_len);
		};

		// The headers, on pages of their own: the audio starts on a fresh page
		ogg_packet Header, CommentHeader, CodeHeader;
		vorbis_analysis_headerout(&State, &Comment, &Header, &CommentHeader, &CodeHeader);
		ogg_stream_packetin(&Stream, &Header);
		ogg_stream_packetin(&Stream, &CommentHeader);
		ogg_stream_packetin(&Stream, &CodeHeader);

		ogg_page Page;
		while (ogg_stream_flush(&Stream, &Page) != 0)
		{
			Out.insert(Out.end(), Page.header, Page.header + Page.header_len);
			Out.insert(Out.end(), Page.body, Page.body + Page.body_len);
		}

		const u64  Frames   = Clip.GetFrameCount();
		const u32  Channels = Clip.Channels;
		const i16* Samples  = Clip.GetSamples();
		for (u64 First = 0; ; First += 1024)
		{
			const u64 Count = std::min<u64>(1024, Frames - std::min(First, Frames));
			if (Count > 0)
			{
				float** Buffer = vorbis_analysis_buffer(&State, (int)Count);
				for (u64 Frame = 0; Frame < Count; Frame++)
					for (u32 Channel = 0; Channel < Channels; Channel++)
						Buffer[Channel][Frame] = Samples[(First + Frame) * Channels + Channel] / 32768.0f;
			}
			vorbis_analysis_wrote(&State, (int)Count); // 0: the end

			while (vorbis_analysis_blockout(&State, &Block) == 1)
			{
				vorbis_analysis(&Block, nullptr);
				vorbis_bitrate_addblock(&Block);

				ogg_packet Packet;
				while (vorbis_bitrate_flushpacket(&State, &Packet))
				{
					ogg_stream_packetin(&Stream, &Packet);
					while (ogg_stream_pageout(&Stream, &Page) != 0)
						WritePage(Page);
				}
			}
			if (Count == 0)
				break;
		}
		while (ogg_stream_flush(&Stream, &Page) != 0)
			WritePage(Page);

		ogg_stream_clear(&Stream);
		vorbis_block_clear(&Block);
		vorbis_dsp_clear(&State);
		vorbis_comment_clear(&Comment);
		vorbis_info_clear(&Info);
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Cooking

	// Cooks Asset's source (in Source.Bytes) with its ImportSettings
	static bool CookSound(Sound& Asset)
	{
		const std::string Name = Asset.SourcePath.empty() ? std::string("sound") : Asset.SourcePath;
		Sound Decoded;
		if (!DecodeSoundMemory(Asset.Source.Data(), Asset.Source.Size(), Name.c_str(), Decoded))
			return false;

		const SoundImportSettings& Settings = Asset.ImportSettings;
		if (Settings.bForceMono)
			MixToMono(Decoded);
		if (Settings.MaxSampleRate > 0 && Decoded.SampleRate > Settings.MaxSampleRate && !Resample(Decoded, Settings.MaxSampleRate))
			return false;

		Asset.Format     = Settings.Format;
		Asset.SampleRate = Decoded.SampleRate;
		Asset.Channels   = Decoded.Channels;
		Asset.FrameCount = (u32)Decoded.GetFrameCount();
		Asset.BlockAlign = 0;
		Asset.SeekTable.clear();
		Asset.Data.Clear();

		switch (Settings.Format)
		{
		case ESoundFormat::PCM:
			Asset.Data.Bytes = Decoded.Samples.Bytes;
			break;

		case ESoundFormat::ADPCM:
			Asset.BlockAlign = ADPCMBlockBytes * Asset.Channels;
			EncodeMSADPCM(Decoded.GetSamples(), Asset.FrameCount, Asset.Channels, Asset.BlockAlign, Asset.Data.Bytes);
			break;

		case ESoundFormat::Vorbis:
			if (!EncodeVorbis(Decoded, Settings.Quality, Asset.Data.Bytes, Asset.SeekTable))
				return false;
			break;
		}

		return PrepareSoundForPlayback(Asset);
	}

	static std::string MakeSourcePathRelative(const char* SourcePath)
	{
		std::string Path = SourcePath;
		std::replace(Path.begin(), Path.end(), '\\', '/');

		AssetSystem& Assets = AssetSystem::Get();
		if (!Assets.SourceDataPath.empty() && Assets.IsPathInSourceFolder(Path))
			Path = Assets.MakePathRelativeToSourceFolder(Path);
		return Path;
	}

	static bool ReadFile(const std::string& Path, std::vector<u8>& Out)
	{
		std::ifstream Stream(Path, std::ios::binary | std::ios::ate);
		if (!Stream.is_open())
			return false;
		const std::streamoff Size = Stream.tellg();
		if (Size <= 0)
			return false;
		Out.resize((size_t)Size);
		Stream.seekg(0);
		return (bool)Stream.read(reinterpret_cast<char*>(Out.data()), Size);
	}

	Sound* ImportSoundFromSource(const char* SourcePath, const SoundImportSettings* Settings)
	{
		Sound* Asset = new Sound();
		Asset->SourcePath = MakeSourcePathRelative(SourcePath);
		if (!ReadFile(SourcePath, Asset->Source.Bytes))
		{
			Log::Error("Couldn't read sound %s", SourcePath);
			delete Asset;
			return nullptr;
		}

		if (Settings != nullptr)
		{
			Asset->ImportSettings = *Settings;
		}
		else
		{
			// The defaults for its length
			Sound Probe;
			if (!DecodeSoundMemory(Asset->Source.Data(), Asset->Source.Size(), SourcePath, Probe))
			{
				delete Asset;
				return nullptr;
			}
			Asset->ImportSettings = GetDefaultSoundImportSettings(Probe.GetDuration());
		}

		if (!CookSound(*Asset))
		{
			Log::Error("Couldn't import sound %s", SourcePath);
			delete Asset;
			return nullptr;
		}
		return Asset;
	}

	Sound* ReimportSound(const Sound& Asset, const SoundImportSettings& Settings)
	{
		Sound* New = new Sound();
		New->SourcePath     = Asset.SourcePath;
		New->Settings       = Asset.Settings;
		New->ImportSettings = Settings;
		New->Source         = Asset.Source;

		// The source it keeps, or else the file it came from
		bool bSource = !New->Source.IsInFile() ? !New->Source.Bytes.empty() : New->Source.LoadFromFile(Asset.FilePath.c_str());
		if (!bSource && !Asset.SourcePath.empty())
		{
			std::filesystem::path Path = Asset.SourcePath;
			if (Path.is_relative() && !AssetSystem::Get().SourceDataPath.empty())
				Path = std::filesystem::path(AssetSystem::Get().SourceDataPath) / Path;
			New->Source.Clear();
			bSource = ReadFile(Path.string(), New->Source.Bytes);
		}
		if (!bSource)
		{
			Log::Error("Couldn't import %s again: it keeps no source, and %s can't be read", Asset.FilePath.c_str(), Asset.SourcePath.c_str());
			delete New;
			return nullptr;
		}

		if (!CookSound(*New))
		{
			Log::Error("Couldn't import %s again", Asset.FilePath.c_str());
			delete New;
			return nullptr;
		}
		return New;
	}

}

#include "Audio/AudioAssets.h"
#include "Audio/AudioSystem.h"

#include "Core/Serialisation.h"
#include "System/Log.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#define MINIMP3_IMPLEMENTATION
#include <minimp3.h>
#include <stb_vorbis.c>

// stb_vorbis leaves its channel-mix macros defined
#undef L
#undef C
#undef R

IMPLEMENT_MEMORY_PROFILING_COUNTER("Sounds", "SceneMemory", MemoryCounter_Sounds);

namespace Columbus
{

	void HAudioReverbSettings::BlendWith(const HAudioReverbSettings& Other, float Factor)
	{
		Level   += (Other.Level   - Level)   * Factor;
		Size    += (Other.Size    - Size)    * Factor;
		Damping += (Other.Damping - Damping) * Factor;
		Width   += (Other.Width   - Width)   * Factor;
	}

	const char* GetAudioBusName(EAudioBus Bus)
	{
		switch (Bus)
		{
		case EAudioBus::Master:   return "Master";
		case EAudioBus::Music:    return "Music";
		case EAudioBus::SFX:      return "SFX";
		case EAudioBus::Ambience: return "Ambience";
		case EAudioBus::Voice:    return "Voice";
		case EAudioBus::UI:       return "UI";
		default:                  return "Unknown";
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Sample storage

	static i16 FloatToSample(float Value)
	{
		return (i16)std::lround(std::clamp(Value, -1.0f, 1.0f) * 32767.0f);
	}

	// Stores FrameCount interleaved frames of SourceChannels, keeping the first two channels.
	// ReadSample(Index) gives the 16-bit sample at an index into the interleaved source.
	template <typename ReadSampleFn>
	static void StoreFrames(Sound& Out, u32 SampleRate, u32 SourceChannels, u64 FrameCount, ReadSampleFn&& ReadSample)
	{
		const u32 Channels = std::min(SourceChannels, 2u);

		Out.SampleRate = SampleRate;
		Out.Channels   = Channels;
		Out.Samples.Bytes.resize(FrameCount * Channels * sizeof(i16));

		i16* Destination = reinterpret_cast<i16*>(Out.Samples.Data());
		for (u64 Frame = 0; Frame < FrameCount; Frame++)
		{
			for (u32 Channel = 0; Channel < Channels; Channel++)
			{
				Destination[Frame * Channels + Channel] = ReadSample(Frame * SourceChannels + Channel);
			}
		}
	}

	static bool ReadWholeFile(const char* Path, std::vector<u8>& Out)
	{
		std::ifstream Stream(Path, std::ios::binary | std::ios::ate);
		if (!Stream.is_open())
			return false;

		const std::streamoff Size = Stream.tellg();
		if (Size < 0)
			return false;

		Out.resize((size_t)Size);
		Stream.seekg(0);
		return Size == 0 || (bool)Stream.read(reinterpret_cast<char*>(Out.data()), Size);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// WAV

	static u16 ReadU16(const u8* P) { return u16(P[0] | (P[1] << 8)); }
	static u32 ReadU32(const u8* P) { return u32(P[0]) | (u32(P[1]) << 8) | (u32(P[2]) << 16) | (u32(P[3]) << 24); }

	enum : u16
	{
		WaveFormatPCM        = 1,
		WaveFormatMSADPCM    = 2,
		WaveFormatFloat      = 3,
		WaveFormatExtensible = 0xFFFE,
	};

	struct HWavFormat
	{
		u16 Format     = 0;
		u16 Channels   = 0;
		u32 SampleRate = 0;
		u16 BlockAlign = 0;
		u16 Bits       = 0;
	};

	// Microsoft ADPCM: blocks of a header per channel (predictor, delta, two samples) and then
	// 4-bit codes, high nibble first, alternating channels in stereo.
	static bool DecodeMSADPCM(const HWavFormat& Format, const u8* Data, u64 Size, std::vector<i16>& Out)
	{
		static const int AdaptationTable[16] = { 230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230 };
		static const int Coefficient1[7]     = { 256, 512, 0, 192, 240, 460, 392 };
		static const int Coefficient2[7]     = { 0, -256, 0, 64, 0, -208, -232 };

		const u32 Channels   = Format.Channels;
		const u32 HeaderSize = 7 * Channels;
		if (Channels < 1 || Channels > 2 || Format.BlockAlign <= HeaderSize)
			return false;

		struct HChannelState
		{
			int C1 = 0, C2 = 0;
			int Delta   = 0;
			int Sample1 = 0;
			int Sample2 = 0;
		};

		auto Expand = [](HChannelState& State, u8 Nibble) -> i16
		{
			const int Signed    = (Nibble & 8) ? int(Nibble) - 16 : int(Nibble);
			const int Predicted = (State.Sample1 * State.C1 + State.Sample2 * State.C2) / 256 + Signed * State.Delta;
			const int Sample    = std::clamp(Predicted, -32768, 32767);

			State.Sample2 = State.Sample1;
			State.Sample1 = Sample;
			State.Delta   = std::max(AdaptationTable[Nibble] * State.Delta / 256, 16);
			return (i16)Sample;
		};

		for (u64 BlockStart = 0; BlockStart + HeaderSize <= Size; BlockStart += Format.BlockAlign)
		{
			const u8* Block    = Data + BlockStart;
			const u64 BlockEnd = std::min<u64>(BlockStart + Format.BlockAlign, Size);

			HChannelState States[2];
			for (u32 c = 0; c < Channels; c++)
			{
				const u8 Predictor = std::min<u8>(Block[c], 6);
				States[c].C1      = Coefficient1[Predictor];
				States[c].C2      = Coefficient2[Predictor];
				States[c].Delta   = (i16)ReadU16(Block + Channels     + c * 2);
				States[c].Sample1 = (i16)ReadU16(Block + Channels * 3 + c * 2);
				States[c].Sample2 = (i16)ReadU16(Block + Channels * 5 + c * 2);
			}

			for (u32 c = 0; c < Channels; c++) Out.push_back((i16)States[c].Sample2);
			for (u32 c = 0; c < Channels; c++) Out.push_back((i16)States[c].Sample1);

			u32 Channel = 0;
			for (u64 i = BlockStart + HeaderSize; i < BlockEnd; i++)
			{
				const u8 Byte = Data[i];
				Out.push_back(Expand(States[Channel], Byte >> 4));  Channel = (Channel + 1) % Channels;
				Out.push_back(Expand(States[Channel], Byte & 0xF)); Channel = (Channel + 1) % Channels;
			}
		}

		return true;
	}

	static bool DecodeWav(const u8* Data, u64 Size, const char* Name, Sound& Out)
	{
		const u8* FormatChunk = nullptr;
		u64 FormatSize = 0;
		const u8* SampleData = nullptr;
		u64 SampleSize = 0;

		for (u64 Offset = 12; Offset + 8 <= Size; )
		{
			const u8* Chunk     = Data + Offset;
			const u64 ChunkSize = ReadU32(Chunk + 4);
			const u64 BodySize  = std::min<u64>(ChunkSize, Size - Offset - 8);

			if (memcmp(Chunk, "fmt ", 4) == 0)
			{
				FormatChunk = Chunk + 8;
				FormatSize  = BodySize;
			}
			else if (memcmp(Chunk, "data", 4) == 0)
			{
				SampleData = Chunk + 8;
				SampleSize = BodySize;
			}

			Offset += 8 + ChunkSize + (ChunkSize & 1);
		}

		if (FormatChunk == nullptr || FormatSize < 16 || SampleData == nullptr)
		{
			Log::Error("%s: not a valid .wav file (no fmt or data chunk)", Name);
			return false;
		}

		HWavFormat Format;
		Format.Format     = ReadU16(FormatChunk);
		Format.Channels   = ReadU16(FormatChunk + 2);
		Format.SampleRate = ReadU32(FormatChunk + 4);
		Format.BlockAlign = ReadU16(FormatChunk + 12);
		Format.Bits       = ReadU16(FormatChunk + 14);

		// WAVE_FORMAT_EXTENSIBLE: the sub-format GUID starts with the format code
		if (Format.Format == WaveFormatExtensible && FormatSize >= 26)
			Format.Format = ReadU16(FormatChunk + 24);

		if (Format.Channels == 0 || Format.SampleRate == 0)
		{
			Log::Error("%s: .wav file without channels or sample rate", Name);
			return false;
		}

		const u32 Channels = Format.Channels;

		if (Format.Format == WaveFormatMSADPCM)
		{
			std::vector<i16> Decoded;
			if (!DecodeMSADPCM(Format, SampleData, SampleSize, Decoded))
			{
				Log::Error("%s: unsupported MS ADPCM layout (%u channels, block %u)", Name, Channels, Format.BlockAlign);
				return false;
			}

			StoreFrames(Out, Format.SampleRate, Channels, Decoded.size() / Channels, [&](u64 i) { return Decoded[i]; });
			return true;
		}

		const u32 BytesPerSample = Format.Bits / 8;
		const bool bPCM   = Format.Format == WaveFormatPCM && (Format.Bits == 8 || Format.Bits == 16 || Format.Bits == 24 || Format.Bits == 32);
		const bool bFloat = Format.Format == WaveFormatFloat && Format.Bits == 32;
		if (!bPCM && !bFloat)
		{
			Log::Error("%s: unsupported .wav format %u with %u bits", Name, Format.Format, Format.Bits);
			return false;
		}

		const u64 FrameCount = SampleSize / (BytesPerSample * Channels);
		StoreFrames(Out, Format.SampleRate, Channels, FrameCount, [&](u64 i) -> i16
		{
			const u8* P = SampleData + i * BytesPerSample;

			if (bFloat)
			{
				float Value;
				memcpy(&Value, P, sizeof(float));
				return FloatToSample(Value);
			}

			switch (Format.Bits)
			{
			case 8:  return i16((int(P[0]) - 128) << 8); // unsigned
			case 16: return (i16)ReadU16(P);
			case 24: return (i16)ReadU16(P + 1);         // the two high bytes
			default: return (i16)ReadU16(P + 2);
			}
		});

		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// OGG Vorbis, MP3

	static bool DecodeOgg(const u8* Data, u64 Size, const char* Name, Sound& Out)
	{
		if (Size > INT_MAX)
		{
			Log::Error("%s: .ogg file too large", Name);
			return false;
		}

		int Channels = 0;
		int SampleRate = 0;
		short* Decoded = nullptr;
		const int FrameCount = stb_vorbis_decode_memory(Data, (int)Size, &Channels, &SampleRate, &Decoded);
		if (FrameCount < 0 || Decoded == nullptr || Channels <= 0)
		{
			Log::Error("%s: could not decode .ogg file", Name);
			free(Decoded);
			return false;
		}

		StoreFrames(Out, (u32)SampleRate, (u32)Channels, (u64)FrameCount, [&](u64 i) { return (i16)Decoded[i]; });
		free(Decoded);
		return true;
	}

	static bool DecodeMp3(const u8* Data, u64 Size, const char* Name, Sound& Out)
	{
		mp3dec_t Decoder;
		mp3dec_init(&Decoder);

		std::vector<i16> Decoded;
		i16 FrameSamples[MINIMP3_MAX_SAMPLES_PER_FRAME];
		int Channels = 0;
		int SampleRate = 0;

		for (u64 Offset = 0; Offset < Size; )
		{
			mp3dec_frame_info_t Info{};
			const int Remaining = (int)std::min<u64>(Size - Offset, INT_MAX);
			const int Samples   = mp3dec_decode_frame(&Decoder, Data + Offset, Remaining, FrameSamples, &Info);
			if (Info.frame_bytes == 0)
				break;

			Offset += Info.frame_bytes;
			if (Samples == 0)
				continue; // skipped data such as ID3 tags

			if (Channels == 0)
			{
				Channels   = Info.channels;
				SampleRate = Info.hz;
			}

			if (Info.channels == Channels)
				Decoded.insert(Decoded.end(), FrameSamples, FrameSamples + Samples * Channels);
		}

		if (Channels == 0 || Decoded.empty())
		{
			Log::Error("%s: could not decode .mp3 file", Name);
			return false;
		}

		StoreFrames(Out, (u32)SampleRate, (u32)Channels, Decoded.size() / Channels, [&](u64 i) { return Decoded[i]; });
		return true;
	}

	static bool IsMp3(const u8* Data, u64 Size)
	{
		if (Size >= 3 && memcmp(Data, "ID3", 3) == 0)
			return true;

		return Size >= 2 && Data[0] == 0xFF && (Data[1] & 0xE0) == 0xE0; // frame sync
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Decoding

	bool DecodeSoundMemory(const u8* Data, u64 Size, const char* Name, Sound& Out)
	{
		Out.SampleRate = 0;
		Out.Channels   = 0;
		Out.Samples.Clear();

		bool bDecoded = false;
		if (Size >= 12 && memcmp(Data, "RIFF", 4) == 0 && memcmp(Data + 8, "WAVE", 4) == 0)
		{
			bDecoded = DecodeWav(Data, Size, Name, Out);
		}
		else if (Size >= 4 && memcmp(Data, "OggS", 4) == 0)
		{
			bDecoded = DecodeOgg(Data, Size, Name, Out);
		}
		else if (IsMp3(Data, Size))
		{
			bDecoded = DecodeMp3(Data, Size, Name, Out);
		}
		else
		{
			Log::Error("%s: not a .wav, .ogg or .mp3 file", Name);
		}

		if (bDecoded && !Out.IsValid())
		{
			Log::Error("%s: the sound has no samples", Name);
			return false;
		}

		return bDecoded;
	}

	bool DecodeSoundFile(const char* Path, Sound& Out)
	{
		std::vector<u8> Bytes;
		if (!ReadWholeFile(Path, Bytes))
		{
			Log::Error("Couldn't read sound %s", Path);
			return false;
		}

		return DecodeSoundMemory(Bytes.data(), Bytes.size(), Path, Out);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Microsoft ADPCM

	static const int ADPCMAdaptation[16]   = { 230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230 };
	static const int ADPCMCoefficient1[7] = { 256, 512, 0, 192, 240, 460, 392 };
	static const int ADPCMCoefficient2[7] = { 0, -256, 0, 64, 0, -208, -232 };

	u32 GetADPCMFramesPerBlock(u32 BlockAlign, u32 Channels)
	{
		return Channels > 0 && BlockAlign > 7 * Channels ? (BlockAlign - 7 * Channels) * 2 / Channels + 2 : 0;
	}

	bool DecodeMSADPCMData(const u8* Data, u64 Size, u32 Channels, u32 BlockAlign, u64 FrameCount, std::vector<i16>& Out)
	{
		HWavFormat Format;
		Format.Channels   = (u16)Channels;
		Format.BlockAlign = (u16)BlockAlign;
		Out.clear();
		if (!DecodeMSADPCM(Format, Data, Size, Out))
			return false;
		Out.resize(std::min<u64>(Out.size(), FrameCount * Channels));
		return Out.size() == FrameCount * Channels;
	}

	// One channel of a block: its predictor and first delta, and the codes of its samples, as the
	// decoder (DecodeMSADPCM) will expand them. Returns the squared error.
	static double EncodeADPCMChannel(const i16* Samples, u32 Stride, u32 Count, int Predictor, int Delta, u8* Codes)
	{
		const int C1 = ADPCMCoefficient1[Predictor];
		const int C2 = ADPCMCoefficient2[Predictor];
		int Sample2 = Samples[0];
		int Sample1 = Samples[Stride];
		double Error = 0.0;

		for (u32 i = 2; i < Count; i++)
		{
			const int Target    = Samples[i * Stride];
			const int Predicted = (Sample1 * C1 + Sample2 * C2) / 256;
			const int Difference = Target - Predicted;
			int Code = (Difference >= 0 ? Difference + Delta / 2 : Difference - Delta / 2) / Delta;
			Code = std::clamp(Code, -8, 7);

			const int Sample = std::clamp(Predicted + Code * Delta, -32768, 32767);
			const u8  Nibble = u8(Code & 0xF);
			Error += double(Target - Sample) * double(Target - Sample);

			Sample2 = Sample1;
			Sample1 = Sample;
			Delta   = std::max(ADPCMAdaptation[Nibble] * Delta / 256, 16);
			if (Codes != nullptr)
				Codes[i - 2] = Nibble;
		}
		return Error;
	}

	void EncodeMSADPCM(const i16* Samples, u64 FrameCount, u32 Channels, u32 BlockAlign, std::vector<u8>& Out)
	{
		const u32 FramesPerBlock = GetADPCMFramesPerBlock(BlockAlign, Channels);
		const u64 Blocks = (FrameCount + FramesPerBlock - 1) / FramesPerBlock;
		Out.assign(Blocks * BlockAlign, 0);

		std::vector<i16> Padded((size_t)FramesPerBlock * Channels);
		std::vector<u8>  Codes[2] = { std::vector<u8>(FramesPerBlock), std::vector<u8>(FramesPerBlock) };

		for (u64 Block = 0; Block < Blocks; Block++)
		{
			// The block's frames; past the end, silence
			const u64 First = Block * FramesPerBlock;
			const u64 Count = std::min<u64>(FramesPerBlock, FrameCount - First);
			std::fill(Padded.begin(), Padded.end(), i16(0));
			std::copy(Samples + First * Channels, Samples + (First + Count) * Channels, Padded.begin());

			u8* Header = Out.data() + Block * BlockAlign;
			for (u32 Channel = 0; Channel < Channels; Channel++)
			{
				const i16* ChannelSamples = Padded.data() + Channel;

				// The first delta from how much the start moves; then the predictor that fits best
				int Movement = 0;
				for (u32 i = 1; i < std::min<u32>(FramesPerBlock, 16); i++)
					Movement += abs(ChannelSamples[i * Channels] - ChannelSamples[(i - 1) * Channels]);
				const int Delta = std::max(Movement / 16, 16);

				int    Best = 0;
				double BestError = 1e300;
				for (int Predictor = 0; Predictor < 7; Predictor++)
				{
					const double Error = EncodeADPCMChannel(ChannelSamples, Channels, FramesPerBlock, Predictor, Delta, nullptr);
					if (Error < BestError)
					{
						BestError = Error;
						Best      = Predictor;
					}
				}
				EncodeADPCMChannel(ChannelSamples, Channels, FramesPerBlock, Best, Delta, Codes[Channel].data());

				auto Put16 = [](u8* At, int Value) { At[0] = u8(Value); At[1] = u8(Value >> 8); };
				Header[Channel] = u8(Best);
				Put16(Header + Channels     + Channel * 2, Delta);
				Put16(Header + Channels * 3 + Channel * 2, ChannelSamples[Channels]); // Sample1: the second frame
				Put16(Header + Channels * 5 + Channel * 2, ChannelSamples[0]);        // Sample2: the first
			}

			// Codes, high nibble first, alternating channels in stereo
			u8* Body = Header + 7 * Channels;
			u64 Nibble = 0;
			for (u32 Frame = 0; Frame < FramesPerBlock - 2; Frame++)
			{
				for (u32 Channel = 0; Channel < Channels; Channel++, Nibble++)
				{
					const u8 Code = Codes[Channel][Frame];
					Body[Nibble / 2] |= (Nibble % 2 == 0) ? u8(Code << 4) : Code;
				}
			}
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Loading

	static bool DecodeEncodedData(ESoundFormat Format, const u8* Data, u64 Size, u32 Channels, u32 BlockAlign, u64 FrameCount, std::vector<i16>& Out)
	{
		switch (Format)
		{
		case ESoundFormat::PCM:
			if (Size < FrameCount * Channels * sizeof(i16))
				return false;
			Out.resize(FrameCount * Channels);
			memcpy(Out.data(), Data, Out.size() * sizeof(i16));
			return true;

		case ESoundFormat::ADPCM:
			return DecodeMSADPCMData(Data, Size, Channels, BlockAlign, FrameCount, Out);

		case ESoundFormat::Vorbis:
		{
			if (Size > INT_MAX)
				return false;
			int DecodedChannels = 0, Rate = 0;
			short* Decoded = nullptr;
			const int Frames = stb_vorbis_decode_memory(Data, (int)Size, &DecodedChannels, &Rate, &Decoded);
			if (Frames < 0 || Decoded == nullptr || (u32)DecodedChannels != Channels)
			{
				free(Decoded);
				return false;
			}
			Out.assign(Decoded, Decoded + std::min<u64>((u64)Frames, FrameCount) * Channels);
			free(Decoded);
			return true;
		}
		}
		return false;
	}

	bool DecodeSoundToPCM(const Sound& Clip, std::vector<i16>& Out)
	{
		if (!Clip.IsEncoded())
		{
			Out.assign(Clip.GetSamples(), Clip.GetSamples() + Clip.GetFrameCount() * Clip.Channels);
			return true;
		}

		const HSoundData& Data = *Clip.Encoded;
		std::vector<u8> Read;
		const u8* Bytes = Data.Memory.data();
		if (Data.IsStreamed())
		{
			Blob Range;
			Range.FileOffset = Data.Offset;
			Range.FileSize   = Data.Size;
			if (!Range.LoadFromFile(Data.Path.c_str()))
				return false;
			Read  = std::move(Range.Bytes);
			Bytes = Read.data();
		}
		return DecodeEncodedData(Data.Format, Bytes, Data.Size, Data.Channels, Data.BlockAlign, Data.FrameCount, Out);
	}

	bool PrepareSoundForPlayback(Sound& Asset, const u8* FileBytes, u64 FileSize)
	{
		Asset.Samples.Clear();
		Asset.Encoded.reset();

		const bool bInFile = Asset.Data.IsInFile();
		if (Asset.FrameCount == 0 || Asset.SampleRate == 0 || (Asset.Channels != 1 && Asset.Channels != 2) || (!bInFile && Asset.Data.Empty()))
			return false;
		if (Asset.Format == ESoundFormat::ADPCM && GetADPCMFramesPerBlock(Asset.BlockAlign, Asset.Channels) == 0)
			return false;

		auto Encoded = std::make_shared<HSoundData>();
		Encoded->Format     = Asset.Format;
		Encoded->SampleRate = Asset.SampleRate;
		Encoded->Channels   = Asset.Channels;
		Encoded->FrameCount = Asset.FrameCount;
		Encoded->BlockAlign = Asset.Format == ESoundFormat::PCM ? Asset.Channels * 2 : Asset.BlockAlign;
		Encoded->SeekTable  = Asset.SeekTable;
		Encoded->Offset     = Asset.Data.FileOffset;
		Encoded->Size       = Asset.Data.FileSize;

		// Streamed from its file; just cooked, it plays from memory until saved
		if (Asset.ImportSettings.LoadMode == ESoundLoadMode::Streamed && bInFile)
		{
			Encoded->Path = Asset.FilePath;
			Asset.Encoded = std::move(Encoded);
			return true;
		}

		// In memory: the data read, its blob still noted as in the file
		Blob Read = Asset.Data;
		const bool bRead = !bInFile || (FileBytes != nullptr ? Read.LoadFromFile(FileBytes, FileSize) : Read.LoadFromFile(Asset.FilePath.c_str()));
		if (!bRead)
			return false;
		Encoded->Memory = std::move(Read.Bytes);
		Encoded->Offset = 0;
		Encoded->Size   = Encoded->Memory.size();

		const bool bDecode = Asset.ImportSettings.LoadMode == ESoundLoadMode::DecompressOnLoad || Asset.Format == ESoundFormat::PCM;
		if (!bDecode)
		{
			Asset.Encoded = std::move(Encoded);
			return true;
		}

		std::vector<i16> Decoded;
		if (!DecodeEncodedData(Asset.Format, Encoded->Memory.data(), Encoded->Memory.size(), Asset.Channels, Encoded->BlockAlign, Asset.FrameCount, Decoded) || Decoded.size() != (u64)Asset.FrameCount * Asset.Channels)
			return false;
		Asset.Samples.Bytes.resize(Decoded.size() * sizeof(i16));
		memcpy(Asset.Samples.Data(), Decoded.data(), Asset.Samples.Size());
		return true;
	}

	static bool IsCookedSoundPath(const char* Path)
	{
		std::string Extension = std::filesystem::path(Path).extension().string();
		std::transform(Extension.begin(), Extension.end(), Extension.begin(), [](unsigned char Character) { return (char)tolower(Character); });
		return Extension == ".cas";
	}

	// A sound file in Data: decoded, and described as the PCM it became
	static Sound* LoadSoundFile(const char* Path, const u8* Data, u64 Size)
	{
		Sound* Asset = new Sound();
		if (!DecodeSoundMemory(Data, Size, Path, *Asset))
		{
			delete Asset;
			return nullptr;
		}
		Asset->Format     = ESoundFormat::PCM;
		Asset->FrameCount = (u32)Asset->GetFrameCount();
		Asset->ImportSettings.Format   = ESoundFormat::PCM;
		Asset->ImportSettings.LoadMode = ESoundLoadMode::DecompressOnLoad;
		return Asset;
	}

	Sound* LoadSoundAsset(const char* Path)
	{
		if (!IsCookedSoundPath(Path))
		{
			std::vector<u8> Bytes;
			if (!ReadWholeFile(Path, Bytes))
			{
				Log::Error("Couldn't read sound %s", Path);
				return nullptr;
			}
			return LoadSoundFile(Path, Bytes.data(), Bytes.size());
		}

		// The file but its deferred blobs: the source is never read, the data as its mode says
		Sound* Asset = new Sound();
		Asset->FilePath = Path;
		bool bRead = false;
		{
			DataStream Stream = DataStream::CreateFromFile(Path, "rb");
			bRead = Stream.IsValid() && Reflection_DeserialiseStructBinary(Stream, *Asset);
		}
		if (!bRead || !PrepareSoundForPlayback(*Asset))
		{
			Log::Error("Couldn't load sound asset %s", Path);
			delete Asset;
			return nullptr;
		}
		return Asset;
	}

	Sound* LoadSoundAssetFromMemory(const char* Path, const u8* Data, u64 Size)
	{
		if (!IsCookedSoundPath(Path))
			return LoadSoundFile(Path, Data, Size);

		Sound* Asset = new Sound();
		Asset->FilePath = Path;
		DataStream Stream = DataStream::CreateFromMemory(const_cast<u8*>(Data), Size);
		if (!Stream.IsValid() || !Reflection_DeserialiseStructBinary(Stream, *Asset) || !PrepareSoundForPlayback(*Asset, Data, Size))
		{
			Log::Error("Couldn't load sound asset %s", Path);
			delete Asset;
			return nullptr;
		}
		return Asset;
	}

	bool SaveSoundAsset(const Sound& Asset, const char* Path)
	{
		// Whole: its blobs out of its file first, which may be the one written
		Sound Copy = Asset;
		const char* From = Asset.FilePath.c_str();
		if ((Copy.Source.IsInFile() && !Copy.Source.LoadFromFile(From)) || (Copy.Data.IsInFile() && !Copy.Data.LoadFromFile(From)))
		{
			Log::Error("Couldn't save sound %s: its data couldn't be read from %s", Path, From);
			return false;
		}

		DataStream Stream = DataStream::CreateFromFile(Path, "wb");
		if (!Stream.IsValid())
			return false;

		return Reflection_SerialiseStructBinary(Stream, Copy);
	}

	const Sound* SoundEvent::GetFirstSound() const
	{
		for (const HSoundEventClip& Entry : Clips)
		{
			if (Entry.Clip.IsValid())
				return Entry.Clip.Get();
		}
		return nullptr;
	}

	bool SaveSoundEventAsset(const SoundEvent& Event, const char* Path)
	{
		nlohmann::json Json;
		Reflection_SerialiseStructJson(const_cast<SoundEvent&>(Event), Json);

		std::ofstream File(Path, std::ios::binary | std::ios::trunc);
		if (!File)
		{
			Log::Error("Couldn't write sound event %s", Path);
			return false;
		}
		File << Json.dump(4) << '\n';
		return (bool)File;
	}

	void DestroySoundAsset(Sound* Asset)
	{
		if (Asset == nullptr)
			return;

		RemoveProfilingMemory(MemoryCounter_Sounds, Asset->GetLoadedSize());
		delete Asset;
	}

	// Where unloaded sounds go; the asset system is global and may outlive it
	static AudioSystem* GSoundRetirer = nullptr;

	void RegisterAudioAssetLoaders(AssetSystem& Assets, AudioSystem& Audio)
	{
		const Reflection::Struct* SoundType = Reflection::FindStruct<Sound>();
		GSoundRetirer = &Audio;

		Assets.AssetLoaderFunctions[SoundType] = [](const char* Path, void*) -> void*
		{
			Sound* Asset = LoadSoundAsset(Path);
			if (Asset != nullptr)
				AddProfilingMemory(MemoryCounter_Sounds, Asset->GetLoadedSize());
			return Asset;
		};
		Assets.AssetMemoryLoaderFunctions[SoundType] = [](const char* Path, const u8* Data, u64 Size) -> void*
		{
			Sound* Asset = LoadSoundAssetFromMemory(Path, Data, Size);
			if (Asset != nullptr)
				AddProfilingMemory(MemoryCounter_Sounds, Asset->GetLoadedSize());
			return Asset;
		};
		Assets.AssetUnloaderFunctions[SoundType] = [](void* Asset)
		{
			if (GSoundRetirer != nullptr)
				GSoundRetirer->RetireSound(static_cast<Sound*>(Asset));
			else
				DestroySoundAsset(static_cast<Sound*>(Asset));
		};
		Assets.AssetExtensions[SoundType] = "cas,wav,ogg,mp3";

		// Events load as plain reflected structs
		Assets.AssetExtensions[Reflection::FindStruct<SoundEvent>()] = "csnd";
	}

	void ReleaseAudioAssetLoaders(const AudioSystem& Audio)
	{
		if (GSoundRetirer == &Audio)
			GSoundRetirer = nullptr;
	}

}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Reflection

using namespace Columbus;

CREFLECT_ENUM_BEGIN(EAudioBus, "")
	CREFLECT_ENUM_FIELD(EAudioBus::Master,   0)
	CREFLECT_ENUM_FIELD(EAudioBus::Music,    1)
	CREFLECT_ENUM_FIELD(EAudioBus::SFX,      2)
	CREFLECT_ENUM_FIELD(EAudioBus::Ambience, 3)
	CREFLECT_ENUM_FIELD(EAudioBus::Voice,    4)
	CREFLECT_ENUM_FIELD(EAudioBus::UI,       5)
CREFLECT_ENUM_END()

CREFLECT_STRUCT_BEGIN(SoundSettings, "")
	CREFLECT_STRUCT_FIELD(float, Volume, "Min(0) Tooltip(Scales every play of the sound: 1 is as it is)")
CREFLECT_STRUCT_END()

CREFLECT_ENUM_BEGIN(ESoundFormat, "")
	CREFLECT_ENUM_FIELD(ESoundFormat::PCM,    0)
	CREFLECT_ENUM_FIELD(ESoundFormat::ADPCM,  1)
	CREFLECT_ENUM_FIELD(ESoundFormat::Vorbis, 2)
CREFLECT_ENUM_END()

CREFLECT_ENUM_BEGIN(ESoundLoadMode, "")
	CREFLECT_ENUM_FIELD(ESoundLoadMode::DecompressOnLoad,   0)
	CREFLECT_ENUM_FIELD(ESoundLoadMode::CompressedInMemory, 1)
	CREFLECT_ENUM_FIELD(ESoundLoadMode::Streamed,           2)
CREFLECT_ENUM_END()

CREFLECT_STRUCT_BEGIN(SoundImportSettings, "")
	CREFLECT_STRUCT_FIELD(ESoundFormat,   Format,        "Tooltip(PCM as it is; ADPCM a quarter of the size, with a little hiss; Vorbis the smallest, the most work to decode)")
	CREFLECT_STRUCT_FIELD(float,          Quality,       "SliderMin(0) SliderMax(1) Min(0) Max(1) Tooltip(Vorbis: 0 is the smallest, 1 the best; 0.4 is about 128 kbps for stereo music)")
	CREFLECT_STRUCT_FIELD(ESoundLoadMode, LoadMode,      "Tooltip(DecompressOnLoad: decoded when it loads. CompressedInMemory: kept as stored, decoded as it plays. Streamed: read from disk as it plays, for long music and ambience)")
	CREFLECT_STRUCT_FIELD(u32,            MaxSampleRate, "Min(0) Units(Hz) Tooltip(Resampled down to this when the source's rate is higher; 0 keeps it)")
	CREFLECT_STRUCT_FIELD(bool,           bForceMono,    "Tooltip(Mixed down to one channel: half the size; spatial sounds are played as mono anyway)")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HSoundSeekPoint, "")
	CREFLECT_STRUCT_FIELD(u32, Frame,  "")
	CREFLECT_STRUCT_FIELD(u32, Offset, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(Sound, "")
	CREFLECT_STRUCT_FIELD(std::string,         SourcePath,     "Noedit")
	CREFLECT_STRUCT_FIELD(SoundSettings,       Settings,       "")
	CREFLECT_STRUCT_FIELD(SoundImportSettings, ImportSettings, "")
	CREFLECT_STRUCT_FIELD(Blob,                Source,         "Hidden")
	CREFLECT_STRUCT_FIELD(ESoundFormat,        Format,         "Noedit")
	CREFLECT_STRUCT_FIELD(u32,                 SampleRate,     "Noedit")
	CREFLECT_STRUCT_FIELD(u32,                 Channels,       "Noedit")
	CREFLECT_STRUCT_FIELD(u32,                 FrameCount,     "Noedit")
	CREFLECT_STRUCT_FIELD(u32,                 BlockAlign,     "Hidden")
	CREFLECT_STRUCT_FIELD_ARRAY(HSoundSeekPoint, SeekTable,    "Hidden")
	CREFLECT_STRUCT_FIELD(Blob,                Data,           "Hidden")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HSoundPlayback, "")
	CREFLECT_STRUCT_FIELD(EAudioBus, Bus,    "Tooltip(The mixer bus it plays on: its volume, pause and low-pass apply)")
	CREFLECT_STRUCT_FIELD(float,     Volume, "Min(0) Tooltip(1 is as the sound is)")
	CREFLECT_STRUCT_FIELD(float,     Pitch,  "Min(0.01) Tooltip(Playback rate: 2 is an octave up and twice as fast)")
	CREFLECT_STRUCT_FIELD(bool,      bLoop,  "Tooltip(The picked clip repeats until stopped)")

	CREFLECT_STRUCT_FIELD(bool,  bSpatial,    "Tooltip(Panned and attenuated from the listener; stereo is mixed to mono)")
	CREFLECT_STRUCT_FIELD(float, MinDistance, "Min(0) Units(m) Tooltip(Full volume up to this distance)")
	CREFLECT_STRUCT_FIELD(float, MaxDistance, "Min(0) Units(m) Tooltip(Silent from this distance)")
	CREFLECT_STRUCT_FIELD(ESoundAttenuation, Attenuation, "Tooltip(How it fades from MinDistance to MaxDistance)")
	CREFLECT_STRUCT_FIELD(float, AirAbsorption, "Min(0) SliderMin(0) SliderMax(4) Tooltip(Spatial: highs lost with distance, as in air. 1 keeps a tenth of the bandwidth at 100 m; 0 is off)")
	CREFLECT_STRUCT_FIELD(float, Doppler,       "Min(0) SliderMin(0) SliderMax(2) Tooltip(Spatial: pitch shift as it and the listener move. 1 is as real; 0 is off)")
	CREFLECT_STRUCT_FIELD(float, ReverbSend,    "Min(0) SliderMin(0) SliderMax(1) Tooltip(How much goes to the reverb of where the listener is (reverb volumes). The bus's send scales it too)")
	CREFLECT_STRUCT_FIELD(bool,  bOcclusion,         "Tooltip(Spatial: muffled by walls and doors between it and the listener)")
	CREFLECT_STRUCT_FIELD(float, OcclusionVolume,    "Max(0) SliderMin(-40) SliderMax(0) Units(dB) Tooltip(How much quieter it is fully occluded)")
	CREFLECT_STRUCT_FIELD(float, OcclusionLowPassHz, "Min(20) SliderMin(100) SliderMax(5000) Units(Hz) Tooltip(Its low-pass fully occluded: lower is more muffled)")
	CREFLECT_STRUCT_FIELD(float, OcclusionRadius,    "Min(0) SliderMin(0) SliderMax(5) Units(m) Tooltip(The size of what makes it. 0: one ray to it, all or nothing. More: also rays to a disc this wide around it, so it is partly occluded at the edge of a doorway)")
	CREFLECT_STRUCT_FIELD(float, OcclusionEasing,    "Min(0) SliderMin(0) SliderMax(1) Units(s) Tooltip(How fast it follows changes in occlusion. The first is at once)")
CREFLECT_STRUCT_END()

CREFLECT_ENUM_BEGIN(ESoundAttenuation, "")
	CREFLECT_ENUM_FIELD(ESoundAttenuation::Inverse,       0)
	CREFLECT_ENUM_FIELD(ESoundAttenuation::Linear,        1)
	CREFLECT_ENUM_FIELD(ESoundAttenuation::LinearSquared, 2)
CREFLECT_ENUM_END()

CREFLECT_STRUCT_BEGIN(HAudioReverbSettings, "")
	CREFLECT_STRUCT_FIELD(float, Level,   "Min(0) Max(1) SliderMin(0) SliderMax(1) Tooltip(How loud the reverb is; 0 is none)")
	CREFLECT_STRUCT_FIELD(float, Size,    "Min(0) Max(1) SliderMin(0) SliderMax(1) Tooltip(The room: how long the reverb rings, from a closet to a hall)")
	CREFLECT_STRUCT_FIELD(float, Damping, "Min(0) Max(1) SliderMin(0) SliderMax(1) Tooltip(How quickly the highs die away: soft, furnished rooms damp; tiled and concrete ones don't)")
	CREFLECT_STRUCT_FIELD(float, Width,   "Min(0) Max(1) SliderMin(0) SliderMax(1) Tooltip(Stereo spread of the reverb)")
CREFLECT_STRUCT_END()

CREFLECT_ENUM_BEGIN(ESoundPickMode, "")
	CREFLECT_ENUM_FIELD(ESoundPickMode::Random,         0)
	CREFLECT_ENUM_FIELD(ESoundPickMode::RandomNoRepeat, 1)
	CREFLECT_ENUM_FIELD(ESoundPickMode::Sequential,     2)
CREFLECT_ENUM_END()

CREFLECT_ENUM_BEGIN(ESoundLimitMode, "")
	CREFLECT_ENUM_FIELD(ESoundLimitMode::StealOldest, 0)
	CREFLECT_ENUM_FIELD(ESoundLimitMode::Refuse,      1)
CREFLECT_ENUM_END()

CREFLECT_STRUCT_BEGIN(HSoundEventClip, "")
	CREFLECT_STRUCT_FIELD_ASSETREF(Sound, Clip, "")
	CREFLECT_STRUCT_FIELD(float, Weight, "SliderMin(0) SliderMax(5) Min(0) Tooltip(Chance against the other clips' weights; 0 never plays)")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(SoundEvent, "")
	CREFLECT_STRUCT_FIELD_ARRAY(HSoundEventClip, Clips, "")
	CREFLECT_STRUCT_FIELD(ESoundPickMode, PickMode, "Tooltip(Random by weight; RandomNoRepeat never plays the last clip again; Sequential goes round in order)")
	CREFLECT_STRUCT_FIELD(HSoundPlayback, Playback, "")
	CREFLECT_STRUCT_FIELD(float, VolumeVariation, "SliderMin(0) SliderMax(12) Min(0) Units(dB) Tooltip(Each play is up to this much quieter, at random)")
	CREFLECT_STRUCT_FIELD(float, PitchVariation, "SliderMin(0) SliderMax(12) Min(0) Units(st) Tooltip(Each play is up to this many semitones higher or lower, at random)")
	CREFLECT_STRUCT_FIELD(u32, MaxInstances, "Min(0) Tooltip(At most this many play at once; 0 is any number)")
	CREFLECT_STRUCT_FIELD(ESoundLimitMode, LimitMode, "Tooltip(At Max Instances: StealOldest fades the oldest out for the new one; Refuse doesn't play the new one)")
	CREFLECT_STRUCT_FIELD(float, Cooldown, "Min(0) Units(s) Tooltip(A play this soon after the last one is refused; 0 is none)")
CREFLECT_STRUCT_END()

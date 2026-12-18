#include "Core/Blob.h"

#include <cstdio>
#include <cstring>

namespace Columbus
{

	bool Blob::LoadFromFile(const u8* FileBytes, u64 FileBytesSize)
	{
		if (!IsInFile())
			return true;
		if (FileBytes == nullptr || FileOffset + FileSize > FileBytesSize)
			return false;

		Bytes.assign(FileBytes + FileOffset, FileBytes + FileOffset + FileSize);
		FileSize = 0;
		return true;
	}

	bool Blob::LoadFromFile(const char* Path)
	{
		if (!IsInFile())
			return true;

		std::FILE* File = nullptr;
#ifdef _WIN32
		fopen_s(&File, Path, "rb");
#else
		File = std::fopen(Path, "rb");
#endif
		if (File == nullptr)
			return false;

		std::vector<u8> Read(FileSize);
#ifdef _WIN32
		const bool bSeek = _fseeki64(File, (long long)FileOffset, SEEK_SET) == 0;
#else
		const bool bSeek = fseeko(File, (off_t)FileOffset, SEEK_SET) == 0;
#endif
		const bool bRead = bSeek && std::fread(Read.data(), 1, Read.size(), File) == Read.size();
		std::fclose(File);
		if (!bRead)
			return false;

		Bytes    = std::move(Read);
		FileSize = 0;
		return true;
	}

}

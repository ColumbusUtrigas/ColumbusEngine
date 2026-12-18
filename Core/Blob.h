#pragma once

#include <vector>

#include "Core/Types.h"
#include "Core/Reflection.h"

namespace Columbus
{

	// Bytes in an asset. A binary-serialised blob is read with its asset unless it is deferred: one
	// whose owner sets bDeferred before reading it is left in the file, and only where it is there is
	// noted (FileOffset, FileSize), for the owner to read when it needs the bytes, or ranges of them
	// as it goes (streaming). An asset's source data, needed only to import it again, is one; a
	// streamed sound's audio is another.
	struct Blob
	{
		std::vector<u8> Bytes;

		bool bDeferred  = false; // set by the owner: binary reading leaves the bytes in the file
		u64  FileOffset = 0;     // a deferred blob read: where its bytes are in the file
		u64  FileSize   = 0;     // and how many; 0 once they are in Bytes

		// Its bytes are in the file, not in Bytes
		bool IsInFile() const { return FileSize > 0 && Bytes.empty(); }

		// Its size, in Bytes or in the file
		u64 GetStoredSize() const { return IsInFile() ? FileSize : Bytes.size(); }

		// Reads a deferred blob's bytes from the file it was read from (whole, as FileBytes, or by path).
		bool LoadFromFile(const u8* FileBytes, u64 FileBytesSize);
		bool LoadFromFile(const char* Path);

		void Clear()
		{
			Bytes.clear();
			FileOffset = 0;
			FileSize   = 0;
		}

		bool Empty() const
		{
			return Bytes.empty();
		}

		u64 Size() const
		{
			return Bytes.size();
		}

		u8* Data()
		{
			return Bytes.empty() ? nullptr : Bytes.data();
		}

		const u8* Data() const
		{
			return Bytes.empty() ? nullptr : Bytes.data();
		}
	};

}

CREFLECT_DECLARE_STRUCT(Columbus::Blob, 1, "6F7357B3-20F7-4D36-92B7-9FC44EBD2A61");

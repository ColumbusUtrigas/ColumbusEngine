#pragma once

#include "Core/Types.h"

#include <span>
#include <string_view>

namespace Columbus::Embedded
{

	// A file compiled into the binary by embed_files() (CommonFunctions.cmake).
	struct HFile
	{
		const char* Path; // relative to the embedded folder, with forward slashes, such as "Fonts/Inter-Regular.ttf"
		const u8* Data;   // followed by a zero byte, so text can be read as a C string
		size_t Size;      // without that zero byte
	};

	// The engine's Resources/ folder (UI fonts and icons). Defined in the generated EmbeddedEngineFiles.cpp.
	std::span<const HFile> GetEngineFiles();

	// An engine resource by path, or nullptr.
	const HFile* FindEngineFile(std::string_view Path);

}

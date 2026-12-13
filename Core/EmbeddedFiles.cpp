#include "Core/EmbeddedFiles.h"

namespace Columbus::Embedded
{

	const HFile* FindEngineFile(std::string_view Path)
	{
		for (const HFile& File : GetEngineFiles())
		{
			if (Path == File.Path)
				return &File;
		}
		return nullptr;
	}

}

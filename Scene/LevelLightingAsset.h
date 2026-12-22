#pragma once

#include "Core/Asset.h"
#include "Graphics/BakedLighting.h"

#include <filesystem>
#include <string>

namespace Columbus
{
	std::string MakeDefaultLevelLightingDataPath(const AssetSystem& Assets, const std::filesystem::path& LevelPath);
	HLevelLightingData* LoadLevelLightingDataAssetFromFile(const char* Path);
	HLevelLightingData* ReadLevelLightingDataAsset(const char* Path, DataStream& File); // on any thread
	bool SaveLevelLightingDataAssetToFile(const HLevelLightingData& Data, const char* Path);
	AssetRef<HLevelLightingData> EnsureLevelLightingDataAsset(AssetSystem& Assets, const char* LevelPath, AssetRef<HLevelLightingData> LightingData);
}

#pragma once

// Asset thumbnails in the editor. They live in the asset index (Intermediate/AssetIndex.db, see
// Scene/AssetIndex.h) as JPEGs, so they survive restarts and are shared with the CLI:
// - textures are made by the index's worker thread from their stored source pixels;
// - meshes, materials and small levels (prefabs) are made here, one at a time, in an offscreen
//   preview whose image is read back a few frames later, so nothing waits for the GPU.
// A thumbnail is remade when its asset, or anything it uses, changes. What is on screen goes first.

#include "Editor/EditorViewport.h"
#include "Scene/AssetIndex.h"

#include "Lib/imgui/imgui.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Columbus
{

	struct EngineWorld;

	class HAssetThumbnails
	{
	public:
		HAssetThumbnails();
		~HAssetThumbnails();

		// Once per frame before the UI: follows the open project and the index's changes, finishes
		// a thumbnail whose image is back from the GPU and starts the next one.
		void Update(EngineWorld& World, const HAssetIndexer& Indexer);
		// Renders the thumbnail being made, if any; chain it like the other renders of a frame.
		VkSemaphore Render(VkSemaphore WaitSemaphore);
		// Before the device goes away, with the GPU idle: stores a capture still on its way back.
		void Destroy();

		// The asset's thumbnail for ImGui, or null while it has none (yet). Asking marks it as on
		// screen, which puts a missing thumbnail first in line.
		ImTextureID Get(const std::string& Path);
		// The UI thread's connection to the asset index, for facts; null while no project is open.
		HAssetIndex* GetIndex();

		// Levels with more things than this are not rendered for their thumbnail (it would load all
		// they use): the level editor captures its view when such a level is saved (CaptureView),
		// and that picture stays the level's thumbnail.
		static constexpr int MaxLevelThingsForThumbnail = 64;
		// Reads Image back from Graph, the frame's graph about to be executed; a few frames later its
		// middle square becomes the thumbnail of the asset at Path. One capture at a time.
		void CaptureView(const std::string& Path, RenderGraph& Graph, RenderGraphTextureRef Image);

	private:
		struct HJob;
		struct HCachedThumbnail
		{
			Texture2*   Texture = nullptr;
			i64         Key = -1;
			bool        bFetched = false; // read from the index since it last changed
			bool        bNone = false;    // the index has no image for it
			u64         LastUsedFrame = 0;
		};

		void OpenProject(const std::string& DataPath, const std::string& DatabasePath);
		void FetchFromIndex(const std::string& Path, HCachedThumbnail& Cached);
		void ReleaseCached(HCachedThumbnail& Cached);
		void TrimCache();

		bool StartNextJob(EngineWorld& World);
		void FinishJob();
		void EndJob();

		SPtr<DeviceVulkan> Device;
		std::string        DataPath;
		HAssetIndex        Index;
		u64                Frame = 0;
		u64                SeenGeneration = ~0ull;
		u64                SeenThumbnailGeneration = ~0ull;
		u64                RetryOpenFrame = 0;

		std::unordered_map<std::string, HCachedThumbnail> Cache;
		std::unordered_set<std::string>                   OnScreen;         // asked for since the last Update
		std::unordered_set<std::string>                   OnScreenLastFrame;

		std::vector<HAssetThumbnailWork> Work; // assets needing a GPU thumbnail, refreshed now and then
		u64                              WorkFetchedFrame = 0;
		bool                             bWorkStale = true;

		HPreviewViewport      Preview;
		Buffer*               Staging = nullptr;
		std::unique_ptr<HJob> Job;

		struct HViewCapture
		{
			std::string   Path;
			Buffer*       Readback = nullptr;
			int           Width = 0;
			int           Height = 0;
			TextureFormat Format = {};
			u64           Frame = 0;
		};
		HViewCapture Capture;
		void FinishCapture();
	};

}

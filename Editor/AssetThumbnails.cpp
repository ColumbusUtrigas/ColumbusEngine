#include "Editor/AssetThumbnails.h"
#include "Profiling/Profiling.h"
#include "Editor/AssetEditors.h"

#include "Animation/Skeleton.h"
#include "Common/Float/Float.h"
#include "Graphics/DebugUI.h"
#include "Graphics/Material.h"
#include "Graphics/World.h"
#include "Scene/Project.h"

#include <Lib/STB/stb_image.h>

#include <algorithm>
#include <cmath>

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Settings

	static constexpr int    ThumbnailWarmupFrames   = 4;  // rendered before the one read back, so temporal effects settle
	static constexpr u64    ThumbnailReadbackDelay  = MaxFramesInFlight + 1;
	static constexpr size_t ThumbnailCacheSize      = 768; // GPU textures kept for drawing
	static constexpr int    ThumbnailFetchesPerFrame = 8;
	static constexpr u64    ThumbnailRetryOpenFrames = 300;
	static constexpr u64    ThumbnailWorkRefreshFrames = 120;
	static constexpr int    MaxNestedLevelDepth      = 4;

	// A read back image as 8-bit sRGB RGBA: display-ready 8-bit colour, or half floats before tonemapping
	static bool ReadbackToRgba(DeviceVulkan& Device, Buffer* Readback, TextureFormat Format, int Width, int Height, std::vector<u8>& OutRgba)
	{
		std::vector<u8> Bytes;
		if (!ReadReadbackBuffer(Device, Readback, Bytes))
			return false;

		const size_t PixelCount = (size_t)Width * Height;
		OutRgba.resize(PixelCount * 4);
		if ((Format == TextureFormat::RGBA8 || Format == TextureFormat::RGBA8SRGB || Format == TextureFormat::BGRA8 || Format == TextureFormat::BGRA8SRGB) && Bytes.size() >= PixelCount * 4)
		{
			const bool bBgra = Format == TextureFormat::BGRA8 || Format == TextureFormat::BGRA8SRGB;
			for (size_t i = 0; i < PixelCount; i++)
			{
				OutRgba[i * 4 + 0] = Bytes[i * 4 + (bBgra ? 2 : 0)];
				OutRgba[i * 4 + 1] = Bytes[i * 4 + 1];
				OutRgba[i * 4 + 2] = Bytes[i * 4 + (bBgra ? 0 : 2)];
				OutRgba[i * 4 + 3] = 255;
			}
			return true;
		}
		if (Format == TextureFormat::RGBA16F && Bytes.size() >= PixelCount * 8)
		{
			for (size_t i = 0; i < PixelCount * 4; i++)
			{
				Float16 Half;
				std::memcpy(&Half.u, Bytes.data() + i * 2, 2);
				const float Linear = std::clamp(Float16to32(Half).f, 0.0f, 1.0f);
				OutRgba[i] = (i % 4) == 3 ? 255 : (u8)std::lround(std::pow(Linear, 1.0f / 2.2f) * 255.0f);
			}
			return true;
		}

		Log::Warning("Asset thumbnails: unsupported image format %d", (int)Format);
		return false;
	}

	struct HAssetThumbnails::HJob
	{
		HAssetThumbnailWork Item;

		// Held until the image is back, so nothing the GPU draws is unloaded under it
		std::vector<AssetRef<Mesh2>>    Meshes;
		std::vector<AssetRef<Material>> Materials;
		std::vector<AssetRef<HLevel>>   Levels;
		std::vector<HPreviewMeshInstance> Instances;

		Vector3 Target;
		float   NearPlane = 0.01f;
		float   FarPlane = 100.0f;

		int           FramesRendered = 0;
		u64           CaptureFrame = 0; // the frame read back, 0 before
		TextureFormat CaptureFormat = {};
		int           CaptureWidth = 0;
		int           CaptureHeight = 0;
	};

	HAssetThumbnails::HAssetThumbnails() = default;
	HAssetThumbnails::~HAssetThumbnails() = default;

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Drawing

	ImTextureID HAssetThumbnails::Get(const std::string& Path)
	{
		HCachedThumbnail& Cached = Cache[Path];
		Cached.LastUsedFrame = Frame;
		OnScreen.insert(Path);
		return Cached.Texture != nullptr ? DebugUI::GetTextureImageId(Cached.Texture) : ImTextureID{};
	}

	HAssetIndex* HAssetThumbnails::GetIndex()
	{
		return Index.IsOpen() ? &Index : nullptr;
	}

	void HAssetThumbnails::FetchFromIndex(const std::string& Path, HCachedThumbnail& Cached)
	{
		Cached.bFetched = true;

		// An outdated thumbnail stays in the index until its remake replaces it, so it shows meanwhile
		HAssetThumbnail Thumbnail;
		if (!Index.GetThumbnail(Path, Thumbnail) || Thumbnail.Image.empty())
		{
			ReleaseCached(Cached);
			Cached.bNone = true;
			return;
		}
		if (Cached.Texture != nullptr && Cached.Key == Thumbnail.Key)
			return;

		int Width = 0, Height = 0, Channels = 0;
		stbi_uc* Pixels = stbi_load_from_memory(Thumbnail.Image.data(), (int)Thumbnail.Image.size(), &Width, &Height, &Channels, 4);
		if (Pixels == nullptr)
		{
			Cached.bNone = true;
			return;
		}

		TextureDesc2 Desc;
		Desc.Width = (u32)Width;
		Desc.Height = (u32)Height;
		Desc.Format = TextureFormat::RGBA8SRGB; // the stored colours are sRGB, as the UI shows them
		Texture2* Texture = Device->CreateTexture(Desc);
		Device->UploadTextureMipData(Texture, 0, 0, Pixels);
		stbi_image_free(Pixels);

		ReleaseCached(Cached);
		Cached.Texture = Texture;
		Cached.Key = Thumbnail.Key;
		Cached.bNone = false;
	}

	void HAssetThumbnails::ReleaseCached(HCachedThumbnail& Cached)
	{
		if (Cached.Texture != nullptr)
		{
			DebugUI::ReleaseTextureWidget(Cached.Texture);
			Device->DestroyTextureDeferred(Cached.Texture);
		}
		Cached.Texture = nullptr;
		Cached.Key = -1;
	}

	// Drops the least recently drawn thumbnails beyond the cache size (never one drawn this frame or the last)
	void HAssetThumbnails::TrimCache()
	{
		if (Cache.size() <= ThumbnailCacheSize)
			return;

		std::vector<std::pair<u64, std::string>> Unused;
		for (const auto& [Path, Cached] : Cache)
			if (Cached.LastUsedFrame + 1 < Frame)
				Unused.emplace_back(Cached.LastUsedFrame, Path);
		std::sort(Unused.begin(), Unused.end());

		const size_t Target = ThumbnailCacheSize * 3 / 4;
		for (size_t i = 0; i < Unused.size() && Cache.size() > Target; i++)
		{
			auto Found = Cache.find(Unused[i].second);
			ReleaseCached(Found->second);
			Cache.erase(Found);
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Frame

	void HAssetThumbnails::OpenProject(const std::string& InDataPath, const std::string& DatabasePath)
	{
		EndJob();
		for (auto& [Path, Cached] : Cache)
			ReleaseCached(Cached);
		Cache.clear();
		Work.clear();
		bWorkStale = true;

		DataPath = InDataPath;
		if (!Index.Open(DataPath, DatabasePath))
			Log::Error("Asset thumbnails: %s", Index.GetError().c_str());
	}

	void HAssetThumbnails::Update(EngineWorld& World, const HAssetIndexer& Indexer)
	{
		PROFILE_SCOPE("Thumbnails", UI);
		Frame++;
		Device = World.Device;
		OnScreenLastFrame.swap(OnScreen);
		OnScreen.clear();

		if (GCurrentProject == nullptr)
			return;

		// The indexer makes the database: open it after the indexer's first scan, retrying now and then
		const HAssetIndexer::HStatus Status = Indexer.GetStatus();
		if (GCurrentProject->DataPath != DataPath || (!Index.IsOpen() && Frame >= RetryOpenFrame))
		{
			if (Status.ScansDone == 0)
				return;
			OpenProject(GCurrentProject->DataPath, HAssetIndex::GetDefaultDatabasePath(GCurrentProject->BasePath));
			if (!Index.IsOpen())
				RetryOpenFrame = Frame + ThumbnailRetryOpenFrames;
		}
		if (!Index.IsOpen())
			return;

		// After the index changed, thumbnails are read again as they are drawn (an unchanged one is not decoded)
		if (Status.Generation != SeenGeneration || Status.ThumbnailGeneration != SeenThumbnailGeneration)
		{
			for (auto& [Path, Cached] : Cache)
				Cached.bFetched = false;
			if (Status.Generation != SeenGeneration)
				bWorkStale = true;
			SeenGeneration = Status.Generation;
			SeenThumbnailGeneration = Status.ThumbnailGeneration;
		}

		int Fetches = 0;
		for (const std::string& Path : OnScreenLastFrame)
		{
			HCachedThumbnail& Cached = Cache[Path];
			if (!Cached.bFetched && Fetches++ < ThumbnailFetchesPerFrame)
				FetchFromIndex(Path, Cached);
		}
		TrimCache();

		if (Capture.Readback != nullptr && Frame - Capture.Frame >= ThumbnailReadbackDelay)
			FinishCapture();

		// GPU thumbnails, one at a time
		if (Job && Job->CaptureFrame != 0 && Frame - Job->CaptureFrame >= ThumbnailReadbackDelay)
			FinishJob();
		if (!Job)
			StartNextJob(World);
		if (Job && Job->CaptureFrame == 0)
		{
			Preview.BeginFrame();
			Preview.SetOrbitCamera(Job->Target, Job->NearPlane, Job->FarPlane);
		}
	}

	VkSemaphore HAssetThumbnails::Render(VkSemaphore WaitSemaphore)
	{
		if (!Job || Job->CaptureFrame != 0 || !Preview.IsInitialised())
			return WaitSemaphore;

		const bool bCapture = Job->FramesRendered == ThumbnailWarmupFrames;
		Preview.ReadbackBuffer = bCapture ? Staging : nullptr;
		const VkSemaphore Finished = Preview.Render(WaitSemaphore);
		Preview.ReadbackBuffer = nullptr;
		Job->FramesRendered++;

		if (bCapture && Preview.Texture != nullptr)
		{
			const TextureDesc2& Desc = Preview.Texture->GetDesc();
			Job->CaptureFrame = Frame;
			Job->CaptureFormat = Desc.Format;
			Job->CaptureWidth = (int)Desc.Width;
			Job->CaptureHeight = (int)Desc.Height;
		}
		return Finished;
	}

	void HAssetThumbnails::Destroy()
	{
		EndJob();
		for (auto& [Path, Cached] : Cache)
			ReleaseCached(Cached);
		Cache.clear();
		if (Capture.Readback != nullptr)
			FinishCapture(); // a level saved just before closing: the GPU is idle, so its image is there
		if (Staging != nullptr)
		{
			Device->DestroyBuffer(Staging);
			delete Staging;
			Staging = nullptr;
		}
		Preview.Destroy();
		Index.Close();
		DataPath.clear();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Making thumbnails

	namespace
	{
		template <typename T>
		AssetRef<T> LoadThumbnailAsset(const std::string& Path)
		{
			AssetRef<T> Ref(Path);
			AssetSystem::Get().ResolveRef(Ref);
			return Ref;
		}

		// Bind pose and default morph weights, as a mesh thing shows them
		void GetRestPose(Mesh2& Mesh, std::vector<Matrix>& Skins, std::vector<float>& Morphs)
		{
			Skins.clear();
			if (const Skeleton* SkeletonAsset = Mesh.Skeleton.Get())
				Skins.resize(SkeletonAsset->Joints.size(), Matrix(1.0f));
			Morphs.resize(Mesh.Morphs.size());
			for (size_t i = 0; i < Mesh.Morphs.size(); i++)
				Morphs[i] = Mesh.Morphs[i].DefaultWeight;
		}

		// A level asset's things are not in a world, so nothing has updated their transforms' matrices
		Matrix GetLocalMatrix(const AThing& Thing)
		{
			Transform Local = Thing.Trans;
			Local.Update();
			return Local.GetMatrix();
		}

		Matrix GetLevelMatrix(const AThing& Thing)
		{
			Matrix Result = GetLocalMatrix(Thing);
			for (const AThing* Parent = Thing.Parent; Parent != nullptr; Parent = Parent->Parent)
				Result = GetLocalMatrix(*Parent) * Result;
			return Result;
		}

		void AddToBounds(Box& Bounds, bool& bHasBounds, const Box& Added)
		{
			Bounds = bHasBounds ? Box(Vector3::Min(Bounds.Min, Added.Min), Vector3::Max(Bounds.Max, Added.Max)) : Added;
			bHasBounds = true;
		}
	}

	bool HAssetThumbnails::StartNextJob(EngineWorld& World)
	{
		if (bWorkStale || (Work.empty() && Frame - WorkFetchedFrame > ThumbnailWorkRefreshFrames))
		{
			if (!Index.FindThumbnailWork({ "Mesh2", "Material", "HLevel" }, 256, Work))
				Work.clear();
			WorkFetchedFrame = Frame;
			bWorkStale = false;
		}
		if (Work.empty())
			return false;

		// What is on screen first
		auto Next = std::find_if(Work.begin(), Work.end(), [this](const HAssetThumbnailWork& Item) { return OnScreenLastFrame.contains(Item.Path); });
		if (Next == Work.end())
			Next = Work.begin();

		Job = std::make_unique<HJob>();
		Job->Item = *Next;
		Work.erase(Next);

		if (!Preview.IsInitialised())
		{
			Preview.Initialise(World.Device);
			Preview.AddDefaultMaterial(Vector4(0.8f, 0.8f, 0.8f, 1.0f), 0.7f);
			Preview.AddKeyLight();
			Preview.RequestedSize = iVector2(HAssetIndex::ThumbnailSize, HAssetIndex::ThumbnailSize);

			BufferDesc Desc;
			Desc.HostVisible = true;
			Desc.CpuAccess = BufferCpuAccess::Read;
			Desc.Size = (u64)HAssetIndex::ThumbnailSize * HAssetIndex::ThumbnailSize * 8; // up to 8 bytes per pixel
			Staging = World.Device->CreateBuffer(Desc, nullptr);
		}

		Box Bounds;
		bool bHasBounds = false;
		std::vector<Matrix> Skins;
		std::vector<float> Morphs;
		auto AddMesh = [&](Mesh2& Mesh, const Matrix& Transform, const std::vector<AssetRef<Material>>* Overrides)
		{
			if (Mesh.Primitives.empty())
				return;
			GetRestPose(Mesh, Skins, Morphs);
			HPreviewMeshInstance Instance = Preview.AddMesh(Mesh, Skins, Morphs, Transform);
			if (Overrides != nullptr)
			{
				for (size_t i = 0; i < Instance.PrimitiveMaterials.size() && i < Overrides->size(); i++)
					if ((*Overrides)[i].IsValid())
						Instance.PrimitiveMaterials[i] = (*Overrides)[i]->GPU;
				Preview.UpdateMesh(Instance, Skins, Morphs);
			}
			Job->Instances.push_back(std::move(Instance));
			AddToBounds(Bounds, bHasBounds, Mesh.BoundingBox.CalcTransformedBox(Transform));
		};

		const std::string& Type = Job->Item.Type;
		if (Type == "Mesh2")
		{
			AssetRef<Mesh2> Mesh = LoadThumbnailAsset<Mesh2>(Job->Item.Path);
			if (Mesh.IsValid())
				AddMesh(*Mesh.Get(), Matrix(1.0f), nullptr);
			Job->Meshes.push_back(std::move(Mesh));
		}
		else if (Type == "Material")
		{
			AssetRef<Material> MaterialAsset = LoadThumbnailAsset<Material>(Job->Item.Path);
			AssetRef<Mesh2> Sphere = GetMaterialPreviewSphere(World);
			if (MaterialAsset.IsValid() && Sphere.IsValid())
			{
				const std::vector<AssetRef<Material>> Overrides(Sphere->Primitives.size(), MaterialAsset);
				AddMesh(*Sphere.Get(), Matrix(1.0f), &Overrides);
			}
			Job->Materials.push_back(std::move(MaterialAsset));
			Job->Meshes.push_back(std::move(Sphere));
		}
		else if (Type == "HLevel")
		{
			// Prefabs and small levels: their meshes, through nested levels. Big levels keep the view
			// captured when they were last saved in the editor (CaptureView), or their icon.
			std::vector<HAssetIndexFact> Facts;
			Index.GetFacts(Job->Item.Path, Facts);
			const auto Things = std::find_if(Facts.begin(), Facts.end(), [](const HAssetIndexFact& Fact) { return Fact.Key == "Things"; });
			HAssetThumbnail Captured;
			if ((Things == Facts.end() || Things->Number > MaxLevelThingsForThumbnail) && Index.GetThumbnail(Job->Item.Path, Captured) && Captured.Width > 0)
			{
				if (!Index.PutThumbnail(Job->Item.Path, Job->Item.Key, Captured.Width, Captured.Height, Captured.Image))
					Log::Error("Asset thumbnails: %s", Index.GetError().c_str());
				Cache[Job->Item.Path].bFetched = false;
				EndJob();
				return false;
			}
			if (Things != Facts.end() && Things->Number <= MaxLevelThingsForThumbnail)
			{
				std::function<void(HLevel&, const Matrix&, int)> AddLevel = [&](HLevel& Level, const Matrix& Transform, int Depth)
				{
					for (AThing* Thing : Level.Things)
					{
						const Matrix ThingTransform = Transform * GetLevelMatrix(*Thing);
						if (AMeshInstance* MeshThing = Reflection::Cast<AMeshInstance>(Thing); MeshThing && MeshThing->Mesh.IsValid())
							AddMesh(*MeshThing->Mesh.Get(), ThingTransform, &MeshThing->Materials);
						else if (ALevelThing* Nested = Reflection::Cast<ALevelThing>(Thing); Nested && Nested->LevelAsset.IsValid() && Depth < MaxNestedLevelDepth)
							AddLevel(*Nested->LevelAsset.Get(), ThingTransform, Depth + 1);
					}
				};

				AssetRef<HLevel> Level = LoadThumbnailAsset<HLevel>(Job->Item.Path);
				if (Level.IsValid())
					AddLevel(*Level.Get(), Matrix(1.0f), 0);
				Job->Levels.push_back(std::move(Level));
			}
		}

		if (!bHasBounds)
		{
			// Nothing to draw: remembered as no thumbnail until the asset or what it uses changes
			Index.PutThumbnail(Job->Item.Path, Job->Item.Key, 0, 0, {});
			Cache[Job->Item.Path].bFetched = false;
			EndJob();
			return false;
		}

		// Frame the bounding sphere for the orbit camera's 50 degree field of view
		const Vector3 Size = Bounds.Max - Bounds.Min;
		const float Radius = std::max(0.5f * Size.Length(), 0.001f);
		const float Distance = Radius / std::sin(Math::Radians(25.0f)) * 1.05f;
		Job->Target = (Bounds.Min + Bounds.Max) * 0.5f;
		Job->NearPlane = std::max(Distance - Radius * 2.0f, Distance * 0.01f);
		Job->FarPlane = Distance + Radius * 2.0f;
		Preview.Orbit.Yaw = 35.0f;
		Preview.Orbit.Pitch = -25.0f;
		Preview.Orbit.Distance = Distance;
		return true;
	}

	void HAssetThumbnails::FinishJob()
	{
		const int Width = Job->CaptureWidth;
		const int Height = Job->CaptureHeight;
		std::vector<u8> Rgba;
		const bool bRead = ReadbackToRgba(*Device, Staging, Job->CaptureFormat, Width, Height, Rgba);

		std::vector<u8> Image;
		int ImageWidth = 0, ImageHeight = 0;
		if (bRead)
			HAssetIndex::EncodeThumbnail(Rgba.data(), Width, Height, HAssetIndex::ThumbnailSize, Image, ImageWidth, ImageHeight);
		if (!Index.PutThumbnail(Job->Item.Path, Job->Item.Key, ImageWidth, ImageHeight, Image))
			Log::Error("Asset thumbnails: %s", Index.GetError().c_str());
		Cache[Job->Item.Path].bFetched = false;
		EndJob();
	}

	void HAssetThumbnails::CaptureView(const std::string& Path, RenderGraph& Graph, RenderGraphTextureRef Image)
	{
		if (Device == nullptr || !Index.IsOpen() || Capture.Readback != nullptr || Image == -1)
			return;

		const TextureDesc2 Desc = Graph.GetTextureDesc(Image);
		const TextureFormat F = Desc.Format;
		if (F != TextureFormat::RGBA8 && F != TextureFormat::RGBA8SRGB && F != TextureFormat::BGRA8 && F != TextureFormat::BGRA8SRGB && F != TextureFormat::RGBA16F)
			return; // ReadbackToRgba reads these
		BufferDesc ReadbackDesc;
		ReadbackDesc.HostVisible = true;
		ReadbackDesc.CpuAccess = BufferCpuAccess::Read;
		ReadbackDesc.Size = (u64)Desc.Width * Desc.Height * (Desc.Format == TextureFormat::RGBA16F ? 8 : 4);

		Capture = HViewCapture{ Path, Device->CreateBuffer(ReadbackDesc, nullptr), (int)Desc.Width, (int)Desc.Height, Desc.Format, Frame };
		ReadbackTexturePass(Graph, Image, Capture.Readback);
	}

	// The middle square of the view, kept with whatever key the level has: the next thumbnail job for
	// it (FindThumbnailWork) stores it again under the level's current key rather than rendering it.
	void HAssetThumbnails::FinishCapture()
	{
		std::vector<u8> Rgba;
		if (ReadbackToRgba(*Device, Capture.Readback, Capture.Format, Capture.Width, Capture.Height, Rgba))
		{
			const int Side = std::min(Capture.Width, Capture.Height);
			const int X0 = (Capture.Width - Side) / 2;
			const int Y0 = (Capture.Height - Side) / 2;
			std::vector<u8> Square((size_t)Side * Side * 4);
			for (int Y = 0; Y < Side; Y++)
				std::memcpy(&Square[(size_t)Y * Side * 4], &Rgba[((size_t)(Y0 + Y) * Capture.Width + X0) * 4], (size_t)Side * 4);

			std::vector<u8> Image;
			int ImageWidth = 0, ImageHeight = 0;
			if (HAssetIndex::EncodeThumbnail(Square.data(), Side, Side, HAssetIndex::ThumbnailSize, Image, ImageWidth, ImageHeight)
				&& !Index.PutThumbnail(Capture.Path, 0, ImageWidth, ImageHeight, Image))
				Log::Error("Asset thumbnails: %s", Index.GetError().c_str());
			Cache[Capture.Path].bFetched = false;
			bWorkStale = true;
		}

		Device->DestroyBuffer(Capture.Readback);
		delete Capture.Readback;
		Capture = {};
	}

	void HAssetThumbnails::EndJob()
	{
		if (!Job)
			return;
		for (HPreviewMeshInstance& Instance : Job->Instances)
			Preview.RemoveMesh(Instance);
		Job.reset(); // releases the assets; GPU resources of unused ones are destroyed frames later
	}

}

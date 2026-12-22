#pragma once

#include "Core/Reflection.h"
#include "Core/Assert.h"
#include "Core/AsyncIO.h"

#include <string>
#include <string_view>
#include <unordered_map>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <vector>

// system description:
// 
// AssetRef is a shared immutable resource, it can refernce any reflected type and types like textures, sounds, levels
// AssetRef helps to manage lifetime of an asset, its loading and unloading, and can be used in the editor UI
// 
// AssetSystem provides a central hub for resolving references and holding resources
// AssetSystem should not be used directly as much as possible, use AssetRef instead
// By default, AssetSystem will treat any asset as a serialised struct, but you can register custom loaders and unloaders for specific types (like textures and sounds)
//
// Loading goes in stages, described per type (AssetLoader), so that most of it runs off the main thread:
//
//   read      the IO thread reads the file (AsyncIO)
//   make      a worker makes the asset from it (Core/Tasks.h), touching nothing else
//   wait      for the assets it refers to, which load the same way, each started here
//   finish    the main thread gives it what it shares: GPU slots and memory
//
// AssetRef::LoadAsync starts that and returns; AssetSystem::Update takes the main thread's part, once a
// frame and within a budget. Then Get() returns the asset and the record's subscribers are told: a
// loaded asset is a complete one, with everything it refers to.
//
// AssetRef::Resolve does the same stages at once, where it's called. On an asset that is still loading
// it waits for that, first in line. A type with a loader function instead (AssetLoaderFn) loads from
// its path, all on the main thread.

namespace Columbus
{

	struct AssetSystem;
	struct DataStream;
	template <typename T> struct AssetRef;

	struct AssetSubscriber
	{
		void* Owner = nullptr;
		std::function<void(void* Asset)> Callback;
	};

	// An object of any type that knows how to delete itself
	using AssetObject = std::unique_ptr<void, std::function<void(void*)>>;

	template <typename T>
	AssetObject MakeAssetObject(T* Object)
	{
		return AssetObject(Object, [](void* Data) { delete static_cast<T*>(Data); });
	}

	using AssetTime        = std::chrono::steady_clock::time_point;
	using AssetReferenceFn = std::function<void(AssetRef<void>& Ref, const Reflection::Struct* Type)>;

	// How a type is loaded, see above.
	struct AssetLoader
	{
		// Files with this extension only (".cas"); the others go to AssetLoaderFunctions. Empty: all.
		std::string Extension;

		// Makes an object of the asset's type (or one derived from it, or anything with References and
		// Finish) from its file, with the paths of
		// what it refers to not resolved. Null, logged, when it can't. On a worker: it touches nothing shared.
		// Empty: the type is a reflected struct saved as JSON.
		std::function<AssetObject(const char* Path, DataStream& File)> Make;

		// Make wants a part of a large file: it gets the file itself, on the IO thread, instead of the
		// whole of it in memory on a worker. It should do little more than read.
		bool bReadsParts = false;

		// Calls Fn for each asset the object refers to. Empty: those in its reflected fields; needed
		// when Make gives something else than the asset's type.
		std::function<void(void* Object, const AssetReferenceFn& Fn)> References;

		// Main thread, with what the object refers to loaded, before Finish: a part of the work for an
		// asset that takes long to finish, until about End. Called again, in later frames, until it
		// returns true. Empty: Finish does it all.
		std::function<bool(void* Object, AssetTime End)> Step;

		// Main thread, with what the object refers to loaded: returns the asset, the object itself
		// (released) or one made from it. Null when it can't. Empty: the object is the asset.
		// Previous as for AssetSystem::AssetLoaderFn.
		std::function<void*(const char* Path, AssetObject Object, void* Previous)> Finish;
	};

	// Of an asset loading in the background, shared with the tasks that work on it
	struct AssetLoad
	{
		AssetObject     Object{ nullptr, nullptr }; // made
		EIOPriority     Priority = EIOPriority::Load;

		// main thread
		HTask                            Task;      // done when the asset is made; none: loaded from its path
		bool                             bReferencesStarted = false;
		bool                             bFinishing = false; // being made on the main thread
		std::vector<struct AssetRecord*> WaitsFor;  // of what it refers to, what was still loading
	};

	struct AssetRecord
	{
		std::string Path;
		const Reflection::Struct* Type = nullptr;
		void* Asset = nullptr;
		std::atomic<int> RefCount = 0; // workers copy references of loaded assets

		// Loading in the background (AssetRef::LoadAsync): Asset is null until Update makes it
		bool       bLoading = false;
		HIORequest LoadRequest; // the read of its file; none for types loaded from their path
		std::shared_ptr<AssetLoad> Load;

		std::vector<AssetRecord*> Dependencies;
		std::vector<AssetRecord*> Dependents;
		std::vector<AssetSubscriber> Subscribers;
	};

	template <typename T>
	struct AssetRef
	{
		std::string Path;
		AssetRecord* Record = nullptr;

		AssetRef()
		{
		}

		AssetRef(std::string_view P) : Path(P)
		{
		}

		AssetRef(const AssetRef<T>& Other)
		{
			*this = Other;
		}

		AssetRef(AssetRef<T>&& Other) noexcept
		{
			Path = std::move(Other.Path);
			Record = Other.Record;

			Other.Record = nullptr;
			Other.Path.clear();
		}

		AssetRef<T>& operator=(const AssetRef<T>& Other)
		{
			if (this == &Other)
			{
				return *this;
			}

			Unload();
			Path = Other.Path;

			if (Other.Record != nullptr && Other.Record->Path == Path)
			{
				// The same record, also when it is still loading
				Record = Other.Record;
				Record->RefCount++;
			}
			else if (Other.Record != nullptr)
			{
				Resolve(); // the path was changed since
			}

			return *this;
		}

		AssetRef<T>& operator=(AssetRef<T>&& Other) noexcept
		{
			if (this == &Other)
			{
				return *this;
			}

			Unload();

			Path = std::move(Other.Path);
			Record = Other.Record;

			Other.Record = nullptr;
			Other.Path.clear();

			return *this;
		}

		T* Get()
		{
			return Record != nullptr ? static_cast<T*>(Record->Asset) : nullptr;
		}

		const T* Get() const
		{
			return Record != nullptr ? static_cast<const T*>(Record->Asset) : nullptr;
		}

		T* operator->()
		{
			return Get();
		}

		const T* operator->() const
		{
			return Get();
		}

		operator bool() const
		{
			return IsValid();
		}

		bool IsValid() const
		{
			return Get() != nullptr;
		}

		~AssetRef()
		{
			Unload();
		}

		void Resolve()
		{
			AssetSystem::Get().ResolveRef(*this);
		}

		void Unload()
		{
			AssetSystem::Get().UnloadRef(*this);
		}

		// Starts loading in the background, if not loaded yet: Get() is null until it is loaded.
		void LoadAsync(EIOPriority Priority = EIOPriority::Load)
		{
			AssetSystem::Get().LoadRefAsync(*this, Priority);
		}

		bool IsLoading() const
		{
			return Record != nullptr && Record->bLoading;
		}

		void Subscribe(void* Owner, std::function<void(T* Asset)> Callback)
		{
			AssetSystem::Get().Subscribe(*this, Owner, [Callback = std::move(Callback)](void* Asset)
			{
				Callback(static_cast<T*>(Asset));
			});
		}

		void Unsubscribe(void* Owner)
		{
			AssetSystem::Get().Unsubscribe(*this, Owner);
		}

		const char* GetTypeGuid() const
		{
			return Reflection::FindTypeGuid<T>();
		}
	};


	// paths in the asset system are relative to the project data path
	struct AssetSystem
	{
		static AssetSystem& Get()
		{
			static AssetSystem Instance;
			return Instance;
		}

	public:
		// public asset manipulation API

		bool IsPathInSourceFolder(const std::string& Path) const;
		bool IsPathInBakedFolder(const std::string& Path) const;
		std::string MakePathRelativeToSourceFolder(const std::string& Path) const;
		std::string MakePathRelativeToBakedFolder(const std::string& Path) const;

	public:
		// a bit more internal asset resolution functions

		template <typename T>
		void ResolveRef(AssetRef<T>& Ref)
		{
			AssetRef<void>& BaseRef = reinterpret_cast<AssetRef<void>&>(Ref);

			ResolveRef(BaseRef, Reflection::FindStruct<T>());
		}

		void ResolveRef(AssetRef<void>& Ref, const Reflection::Struct* Type);

		bool HasPath(const std::string& Path)
		{
			return LoadedAssets.contains(Path);
		}

		template <typename T>
		AssetRef<T> GetRefByPath(const std::string& Path)
		{
			if (!HasPath(Path))
			{
				Log::Error("Trying to GetRefByPath for a non existing path %s", Path.c_str());
				return {};
			}

			AssetRecord* Data = LoadedAssets[Path].get();
			if (Data->Type != Reflection::FindStruct<T>())
			{
				Log::Error("Trying to GetRefByPath using the wrong type %s for an asset with path %s and type %s",
					Reflection::FindStruct<T>()->Name,
					Path.c_str(),
					Data->Type->Name);
				return {};
			}

			AssetRef<T> Ref(Path);
			Ref.Resolve();
			return Ref;
		}

		template <typename T>
		void UnloadRef(Columbus::AssetRef<T>& Ref)
		{
			UnloadRef(reinterpret_cast<AssetRef<void>&>(Ref));
		}

		void UnloadRef(AssetRef<void>& Ref);

		template <typename T>
		void LoadRefAsync(AssetRef<T>& Ref, EIOPriority Priority)
		{
			LoadRefAsync(reinterpret_cast<AssetRef<void>&>(Ref), Reflection::FindStruct<T>(), Priority);
		}

		void LoadRefAsync(AssetRef<void>& Ref, const Reflection::Struct* Type, EIOPriority Priority);

		// Once a frame on the main thread: takes the main thread's part of what loads in the background,
		// for at most this long, but at least one asset (CVar assets.MainBudget). The rest stay for the
		// next frame.
		void Update();
		void Update(double BudgetMilliseconds);
		static double GetMainBudget(); // milliseconds, from the CVar

		// Assets loading in the background
		u32 GetLoadingCount() const { return (u32)Loading.size(); }

		template <typename T>
		T* LoadAssetRaw(const std::string& Path)
		{
			return static_cast<T*>(LoadAssetRaw(Path, Reflection::FindStruct<T>()));
		}

		void* LoadAssetRaw(const std::string& Path, const Reflection::Struct* Type);
		void UnloadAssetRaw(void* Asset);

		bool ReloadAsset(const std::string& Path);

		void ResolveStructAssetReferences(const Reflection::Struct* Struct, void* Object, AssetRecord* OwnerRecord = nullptr);

		template <typename T>
		void Subscribe(AssetRef<T>& Ref, void* Owner, std::function<void(void* Asset)> Callback)
		{
			if (Ref.Record == nullptr && !Ref.Path.empty())
			{
				ResolveRef(Ref);
			}

			Subscribe(reinterpret_cast<AssetRef<void>&>(Ref), Owner, std::move(Callback));
		}

		void Subscribe(AssetRef<void>& Ref, void* Owner, std::function<void(void* Asset)> Callback);

		template <typename T>
		void Unsubscribe(AssetRef<T>& Ref, void* Owner)
		{
			Unsubscribe(reinterpret_cast<AssetRef<void>&>(Ref), Owner);
		}

		void Unsubscribe(AssetRef<void>& Ref, void* Owner);
		void UnsubscribeAllOwnedBy(void* Owner);
	private:
		// By owner, the records it is among the subscribers of; a record with subscribers stays loaded
		std::unordered_multimap<void*, AssetRecord*> SubscribedRecords;
	public:

		// register ref from raw data
		template <typename T>
		AssetRef<T> RegisterAssetRef(T* Asset, const std::string& Path)
		{
			if (LoadedAssets.contains(Path))
			{
				// if hit this, it means asset with the same name gets registered twice
				COLUMBUS_ASSERT(false);
				return {};
			}

			// register
			std::unique_ptr<AssetRecord> Record = std::make_unique<AssetRecord>();
			Record->Path = Path;
			Record->Type = Reflection::FindStruct<T>();
			Record->Asset = Asset;
			Record->RefCount = 1;
			AssetRecord* RecordPtr = Record.get();

			LoadedAssets[Path] = std::move(Record);
			RecordByAsset[Asset] = RecordPtr;
			ResolveStructAssetReferences(RecordPtr->Type, Asset, RecordPtr);

			AssetRef<T> Ref;
			Ref.Record = RecordPtr;
			Ref.Path = Path;

			return Ref;
		}

	public:
		// Previous is the object being replaced when the asset is reloaded, nullptr on a first load.
		// It stays alive until the loader returns and is destroyed with the unloader afterwards, so
		// a loader can hand over what should keep its identity (e.g. GPU slots) on success.
		using AssetLoaderFn = std::function<void* (const char* Path, void* Previous)>;
		using AssetUnloaderFn = std::function<void(void* Asset)>;

		std::unordered_map<const Reflection::Struct*, const char*>     AssetExtensions; // for asset picker
		std::unordered_map<const Reflection::Struct*, AssetLoader>     AssetLoaders; // none, and no function: a reflected JSON struct
		std::unordered_map<const Reflection::Struct*, AssetLoaderFn>   AssetLoaderFunctions;
		std::unordered_map<const Reflection::Struct*, AssetUnloaderFn> AssetUnloaderFunctions;

		std::string SourceDataPath; // path to the source data folder, used for relative paths
		std::string DataPath; // baked data path

	public:
		// DATA
		std::unordered_map<std::string, std::unique_ptr<AssetRecord>> LoadedAssets;
		std::unordered_map<void*, AssetRecord*> RecordByAsset; // reverse lookup for asset record by pointer
		std::vector<AssetRecord*> Loading; // records loading in the background, in the order asked for

	private:
		void* LoadAssetObject(const std::string& Path, const Reflection::Struct* Type, void* Previous);
		// The type's loader for the file, null when it goes to the functions
		const AssetLoader* FindLoader(const std::string& Path, const Reflection::Struct* Type) const;
		std::string        GetRealPath(const std::string& Path) const;
		// Takes a loading record on as far as it goes: true once it isn't loading any more. With bWait
		// it gets there now, else it stops at about End.
		bool FinishLoad(AssetRecord* Record, bool bWait, AssetTime End = AssetTime::max());
	};

	// Keeps every asset loaded at its creation loaded until it is destroyed, so that what is unloaded
	// and loaded again meanwhile is found loaded instead of being read again: a world that replaces
	// all its things (EngineWorld::ReloadLevel) keeps its meshes, textures and prefabs.
	class HAssetKeepAlive
	{
	public:
		HAssetKeepAlive();
		~HAssetKeepAlive();

		HAssetKeepAlive(const HAssetKeepAlive&) = delete;
		HAssetKeepAlive& operator=(const HAssetKeepAlive&) = delete;

	private:
		std::vector<AssetRecord*> Records;
	};


}

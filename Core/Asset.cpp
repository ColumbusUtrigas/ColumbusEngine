#include "Asset.h"
#include "Core/CVar.h"
#include "Profiling/Profiling.h"
#include "System/Log.h"
#include "Serialisation.h"
#include "System/File.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <queue>

#include "Stacktrace.h"

namespace Columbus
{
	ConsoleVariable<float> CVar_AssetMainBudget(
		"assets.MainBudget",
		"Milliseconds per frame the main thread spends finishing assets that load in the background",
		2.0f);

	static void LinkDependency(AssetRecord* Owner, AssetRecord* Dependency)
	{
		if (Owner == nullptr || Dependency == nullptr || Owner == Dependency)
			return;

		if (std::find(Owner->Dependencies.begin(), Owner->Dependencies.end(), Dependency) == Owner->Dependencies.end())
		{
			Owner->Dependencies.push_back(Dependency);
		}

		if (std::find(Dependency->Dependents.begin(), Dependency->Dependents.end(), Owner) == Dependency->Dependents.end())
		{
			Dependency->Dependents.push_back(Owner);
		}
	}

	static void UnlinkDependencies(AssetRecord* Owner)
	{
		if (Owner == nullptr)
			return;

		for (AssetRecord* Dependency : Owner->Dependencies)
		{
			if (Dependency == nullptr)
				continue;

			auto It = std::remove(Dependency->Dependents.begin(), Dependency->Dependents.end(), Owner);
			Dependency->Dependents.erase(It, Dependency->Dependents.end());
		}

		Owner->Dependencies.clear();
	}

	static void NotifySubscribers(AssetRecord* Record)
	{
		if (Record == nullptr)
			return;

		const std::vector<AssetSubscriber> Subscribers = Record->Subscribers;
		for (const AssetSubscriber& Subscriber : Subscribers)
		{
			if (Subscriber.Callback)
			{
				Subscriber.Callback(Record->Asset);
			}
		}
	}

	static void NotifyDependentsRecursive(AssetRecord* Root)
	{
		if (Root == nullptr)
			return;

		std::unordered_map<AssetRecord*, bool> Visited;
		std::queue<AssetRecord*> Queue;
		Visited[Root] = true;
		Queue.push(Root);

		while (!Queue.empty())
		{
			AssetRecord* Current = Queue.front();
			Queue.pop();

			if (Current != Root)
			{
				NotifySubscribers(Current);
			}

			for (AssetRecord* Dependent : Current->Dependents)
			{
				if (Dependent == nullptr || Visited.contains(Dependent))
					continue;

				Visited[Dependent] = true;
				Queue.push(Dependent);
			}
		}
	}

	static bool ReadAll(DataStream& File, std::vector<u8>& OutBytes)
	{
		OutBytes.resize(File.GetSize() - File.Tell());
		return OutBytes.empty() || File.ReadBytes(OutBytes.data(), OutBytes.size());
	}

	// A type without a loader: a reflected struct, saved as JSON
	static AssetObject MakePlainStructAsset(const char* Path, DataStream& File, const Reflection::Struct* Type)
	{
		PROFILE_SCOPE("Parse asset", Loading);
		PROFILE_TEXT("%s", Path);
		std::vector<u8> Bytes;
		ReadAll(File, Bytes);
		nlohmann::json json = nlohmann::json::parse(Bytes.begin(), Bytes.end(), nullptr, false);

		if (!json.is_object() || !json["0_type_guid"].is_string())
		{
			Log::Error("Couldn't load asset, %s of type %s: not a reflected JSON object", Path, Type->Name);
			return { nullptr, nullptr };
		}

		std::string Guid = json["0_type_guid"];
		if (Guid != Type->Guid)
		{
			Log::Error("Asset type mismatch for %s: expected %s, got %s", Path, Type->Guid, Guid.c_str());
			return { nullptr, nullptr };
		}

		void* Asset = Type->Constructor();
		HMissingFields Missing;
		Reflection_DeserialiseStructJson((char*)Asset, Type, json, &Missing);
		Missing.Report(Path);
		return AssetObject(Asset, Type->Destructor);
	}

	// Calls Fn(AssetRef<void>&, const Reflection::Struct* Type) for each reference in the object
	template <typename TFn>
	static void ForEachAssetRef(const Reflection::Struct* Struct, void* Object, const TFn& Fn)
	{
		if (Struct == nullptr || Object == nullptr)
			return;

		const auto Visit = [&Fn](const Reflection::Field& Field, char* Data)
		{
			if (Field.Type == Reflection::FieldType::AssetRef)
				Fn(*(AssetRef<void>*)Data, Reflection::FindStructByGuid(Field.Typeguid));
			else if (Field.Type == Reflection::FieldType::Struct && Field.Struct != nullptr && !Field.Struct->IsNativeBinary)
				ForEachAssetRef(Field.Struct, Data, Fn);
		};

		for (const auto& Field : Struct->Fields)
		{
			char* FieldData = (char*)Object + Field.Offset;
			if (Field.Type != Reflection::FieldType::Array)
			{
				Visit(Field, FieldData);
				continue;
			}

			const int ElementSize = Field.Array != nullptr ? Field.Array->ElementField.Size : 0;
			if (ElementSize <= 0)
				continue;

			std::vector<char>* ArrayData = (std::vector<char>*)FieldData;
			const size_t ElementCount = ArrayData->size() / ElementSize;
			for (size_t ElementIndex = 0; ElementIndex < ElementCount; ElementIndex++)
				Visit(Field.Array->ElementField, ArrayData->data() + ElementIndex * ElementSize);
		}
	}

	// Whether a loading record waits for another, also through others
	static bool WaitsForRecord(const AssetRecord* Record, const AssetRecord* Other)
	{
		if (Record == Other)
			return true;
		if (!Record->bLoading || Record->Load == nullptr)
			return false;
		return std::any_of(Record->Load->WaitsFor.begin(), Record->Load->WaitsFor.end(), [Other](const AssetRecord* Next) { return WaitsForRecord(Next, Other); });
	}

	static void DestroyAssetObject(AssetSystem& Assets, AssetRecord* Record, void* Asset)
	{
		if (Record == nullptr || Asset == nullptr)
			return;

		auto ReverseIt = Assets.RecordByAsset.find(Asset);
		if (ReverseIt != Assets.RecordByAsset.end() && ReverseIt->second == Record)
		{
			Assets.RecordByAsset.erase(ReverseIt);
		}

		if (Assets.AssetUnloaderFunctions.contains(Record->Type))
		{
			Assets.AssetUnloaderFunctions[Record->Type](Asset);
		}
		else
		{
			Record->Type->Destructor(Asset);
		}
	}

	static void TryDestroyRecord(AssetSystem& Assets, AssetRecord* Record)
	{
		if (Record == nullptr)
			return;

		if (Record->RefCount > 0 || !Record->Subscribers.empty())
			return;

		// Nobody waits for it any more: what hasn't started of its loading is not needed. What a worker
		// is making is dropped when that is done
		if (Record->bLoading)
		{
			AsyncIO::Get().Cancel(Record->LoadRequest);
			TaskSystem::Get().Cancel(Record->Load->Task);
			Record->bLoading = false;
			Assets.Loading.erase(std::remove(Assets.Loading.begin(), Assets.Loading.end(), Record), Assets.Loading.end());
		}

		UnlinkDependencies(Record);
		DestroyAssetObject(Assets, Record, Record->Asset);
		const std::unique_ptr<AssetRecord> Removed = std::move(Assets.LoadedAssets[Record->Path]);
		Assets.LoadedAssets.erase(Record->Path);
		// its load goes last: it may hold the last references to others
	}

	static bool is_subpath(const std::filesystem::path& path, const std::filesystem::path& base)
	{
		const auto mismatch_pair = std::mismatch(path.begin(), path.end(), base.begin(), base.end());
		return mismatch_pair.second == base.end();
	}

	bool AssetSystem::IsPathInSourceFolder(const std::string& Path) const
	{
		return is_subpath(Path, SourceDataPath);
	}

	bool AssetSystem::IsPathInBakedFolder(const std::string& Path) const
	{
		return is_subpath(Path, DataPath);
	}

	std::string AssetSystem::MakePathRelativeToSourceFolder(const std::string& Path) const
	{
		std::string r = std::filesystem::relative(Path, SourceDataPath).string();
		std::replace(r.begin(), r.end(), '\\', '/');
		return r;
	}

	std::string AssetSystem::MakePathRelativeToBakedFolder(const std::string& Path) const
	{
		std::string r = std::filesystem::relative(Path, DataPath).string();
		std::replace(r.begin(), r.end(), '\\', '/');
		return r;
	}

	void AssetSystem::ResolveRef(AssetRef<void>& Ref, const Reflection::Struct* Type)
	{
		assert(std::filesystem::path(Ref.Path).is_absolute() == false);

		if (Ref.Path.empty())
		{
			Ref.Record = nullptr;
			return;
		}

		if (LoadedAssets.contains(Ref.Path))
		{
			AssetRecord* Data = LoadedAssets[Ref.Path].get();

			if (Ref.Record == Data)
			{
				if (Data->bLoading)
					FinishLoad(Data, true); // loading in the background: wait for it
				return; // already loaded
			}
		}

		AssetRecord* RecordToUnload = Ref.Record;

		LoadAssetRaw(Ref.Path, Type);
		Ref.Record = LoadedAssets.contains(Ref.Path) ? LoadedAssets[Ref.Path].get() : nullptr;
		if (RecordToUnload != nullptr)
		{
			RecordToUnload->RefCount--;
			TryDestroyRecord(*this, RecordToUnload);
		}
	}

	void* AssetSystem::LoadAssetRaw(const std::string& Path, const Reflection::Struct* Type)
	{
		if (Path.empty())
		{
			Log::Warning("Asset reference is empty in %s", Type->Name);
			return nullptr;
		}

		if (!LoadedAssets.contains(Path))
		{
			std::unique_ptr<AssetRecord> NewRecord = std::make_unique<AssetRecord>();
			NewRecord->Path = Path;
			NewRecord->Type = Type;
			AssetRecord* Record = NewRecord.get();

			LoadedAssets[Path] = std::move(NewRecord);

			void* Asset = LoadAssetObject(Path, Type, nullptr);
			if (Asset == nullptr)
			{
				LoadedAssets.erase(Path);
				return nullptr;
			}

			Record->Asset = Asset;
			RecordByAsset[Asset] = Record;
			ResolveStructAssetReferences(Type, Asset, Record);
		}

		AssetRecord* Data = LoadedAssets[Path].get();
		if (Type != Data->Type)
		{
			Log::Error("Asset type mismatch for %s: expected %s, got %s", Path.c_str(), Data->Type->Name, Type->Name);
			return nullptr;
		}

		if (Data->bLoading)
		{
			FinishLoad(Data, true); // loading in the background: wait for it
		}
		else if (Data->Asset == nullptr)
		{
			// A background load failed: try again, now
			if (void* Asset = LoadAssetObject(Path, Type, nullptr))
			{
				Data->Asset = Asset;
				RecordByAsset[Asset] = Data;
				ResolveStructAssetReferences(Type, Asset, Data);
			}
		}

		Data->RefCount++;

		return Data->Asset;
	}

	void* AssetSystem::LoadAssetObject(const std::string& Path, const Reflection::Struct* Type, void* Previous)
	{
		PROFILE_SCOPE("Load asset", Loading);
		PROFILE_TEXT("%s", Path.c_str());
		const std::string RealPath = GetRealPath(Path);

		const AssetLoader* Loader = FindLoader(Path, Type);
		if (Loader == nullptr && AssetLoaderFunctions.contains(Type))
			return AssetLoaderFunctions[Type](RealPath.c_str(), Previous); // the type's own loader

		DataStream File = DataStream::CreateFromFile(RealPath.c_str(), "rb");
		if (!File.IsValid())
		{
			Log::Error("Couldn't load asset, %s of type %s", RealPath.c_str(), Type->Name);
			return nullptr;
		}

		AssetObject Object = Loader != nullptr && Loader->Make ? Loader->Make(RealPath.c_str(), File) : MakePlainStructAsset(RealPath.c_str(), File, Type);
		if (Object == nullptr)
			return nullptr;
		if (Loader == nullptr || !Loader->Finish)
			return Object.release(); // the caller resolves what it refers to

		if (Loader->References)
			Loader->References(Object.get(), [this](AssetRef<void>& Ref, const Reflection::Struct* RefType) { ResolveRef(Ref, RefType); });
		else
			ResolveStructAssetReferences(Type, Object.get());
		while (Loader->Step && !Loader->Step(Object.get(), AssetTime::max())) {}
		return Loader->Finish(RealPath.c_str(), std::move(Object), Previous);
	}

	const AssetLoader* AssetSystem::FindLoader(const std::string& Path, const Reflection::Struct* Type) const
	{
		const auto It = AssetLoaders.find(Type);
		if (It == AssetLoaders.end())
			return nullptr;
		if (It->second.Extension.empty())
			return &It->second;

		std::string Extension = std::filesystem::path(Path).extension().string();
		std::transform(Extension.begin(), Extension.end(), Extension.begin(), [](char C) { return (char)tolower((unsigned char)C); });
		return Extension == It->second.Extension ? &It->second : nullptr;
	}

	std::string AssetSystem::GetRealPath(const std::string& Path) const
	{
		std::string RealPath = (std::filesystem::path(DataPath) / Path).string();
		std::replace(RealPath.begin(), RealPath.end(), '\\', '/');
		return RealPath;
	}

	void AssetSystem::UnloadRef(AssetRef<void>& Ref)
	{
		// By record, not asset: a record loading in the background has no asset yet
		if (AssetRecord* Record = Ref.Record)
		{
			Ref.Record = nullptr;
			Record->RefCount--;
			TryDestroyRecord(*this, Record);
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Loading in the background

	void AssetSystem::LoadRefAsync(AssetRef<void>& Ref, const Reflection::Struct* Type, EIOPriority Priority)
	{
		if (Ref.Path.empty())
			return;

		AssetRecord* Previous = Ref.Record;
		auto It = LoadedAssets.find(Ref.Path);
		if (It != LoadedAssets.end())
		{
			// Loaded or loading already: share it
			AssetRecord* Data = It->second.get();
			if (Data == Previous)
				return;
			if (Data->Type != Type)
			{
				Log::Error("Asset type mismatch for %s: expected %s, got %s", Ref.Path.c_str(), Data->Type->Name, Type->Name);
				return;
			}
			Data->RefCount++;
			Ref.Record = Data;
		}
		else
		{
			std::unique_ptr<AssetRecord> NewRecord = std::make_unique<AssetRecord>();
			NewRecord->Path     = Ref.Path;
			NewRecord->Type     = Type;
			NewRecord->RefCount = 1;
			NewRecord->bLoading = true;

			NewRecord->Load     = std::make_shared<AssetLoad>();
			NewRecord->Load->Priority = Priority;

			AsyncIO&          IO       = AsyncIO::Get();
			TaskSystem&       Tasks    = TaskSystem::Get();
			const std::string RealPath = GetRealPath(Ref.Path);
			std::shared_ptr<AssetLoad> Load = NewRecord->Load;

			const AssetLoader* Loader = FindLoader(Ref.Path, Type);
			if (Loader != nullptr && Loader->bReadsParts)
			{
				NewRecord->LoadRequest = IO.Request(RealPath, Priority, [Load, Make = Loader->Make](const std::string& Path, std::string& OutError)
				{
					DataStream File = DataStream::CreateFromFile(Path.c_str(), "rb");
					if (File.IsValid())
						Load->Object = Make(Path.c_str(), File);
					else
						OutError = "Couldn't open " + Path;
					return Load->Object != nullptr;
				});
				Load->Task = IO.GetTask(NewRecord->LoadRequest);
			}
			else if (Loader != nullptr || !AssetLoaderFunctions.contains(Type))
			{
				const HIORequest Request = IO.Request(RealPath, Priority);
				NewRecord->LoadRequest = Request;

				Load->Task = Tasks.Launch("Make asset", [Load, Request, RealPath, Type, Make = Loader != nullptr ? Loader->Make : nullptr]() mutable
				{
					std::vector<u8> Bytes;
					if (AsyncIO::Get().TakeBytes(Request, Bytes)) // else FinishLoad reports it
					{
						DataStream File = DataStream::CreateFromMemory(Bytes.data(), Bytes.size());
						Load->Object = Make ? Make(RealPath.c_str(), File) : MakePlainStructAsset(RealPath.c_str(), File, Type);
					}
					Load.reset(); // from here on it is the main thread's
				}, { IO.GetTask(Request) }, Priority == EIOPriority::Background ? ETaskPriority::Background : ETaskPriority::Load, EProfileColour::Loading);
			}
			// otherwise from its path, in Update

			Ref.Record = NewRecord.get();
			Loading.push_back(NewRecord.get());
			LoadedAssets[Ref.Path] = std::move(NewRecord);
		}

		if (Previous != nullptr)
		{
			Previous->RefCount--;
			TryDestroyRecord(*this, Previous);
		}
	}

	bool AssetSystem::FinishLoad(AssetRecord* Record, bool bWait, AssetTime End)
	{
		if (Record == nullptr || !Record->bLoading)
			return true;

		// ---- read and made

		const std::shared_ptr<AssetLoad> Load = Record->Load;
		if (Load->bFinishing)
			return true; // asked for by what it refers to itself: nothing to wait for
		const AssetLoader* Loader = FindLoader(Record->Path, Record->Type);
		AsyncIO& IO = AsyncIO::Get();
		if (!TaskSystem::Get().IsDone(Load->Task))
		{
			if (!bWait)
				return false;
			PROFILE_SCOPE("Wait for asset", Stall);
			PROFILE_TEXT("%s", Record->Path.c_str());
			IO.Wait(Record->LoadRequest); // moves it to the front
			TaskSystem::Get().Wait(Load->Task);
		}

		// ---- what it refers to

		if (Load->Object != nullptr && !Load->bReferencesStarted)
		{
			PROFILE_SCOPE("Start references", Loading);
			Load->bReferencesStarted = true;
			const auto Start = [&](AssetRef<void>& Ref, const Reflection::Struct* Type)
			{
				LoadRefAsync(Ref, Type, Load->Priority);

				// not for one that waits for this: assets may refer to each other
				if (Ref.Record != nullptr && Ref.Record->bLoading && !WaitsForRecord(Ref.Record, Record))
					Load->WaitsFor.push_back(Ref.Record);
			};
			if (Loader != nullptr && Loader->References)
			{
				Loader->References(Load->Object.get(), Start); // the asset's own ones are linked when it is made
			}
			else
			{
				ForEachAssetRef(Record->Type, Load->Object.get(), [&](AssetRef<void>& Ref, const Reflection::Struct* Type)
				{
					Start(Ref, Type);
					LinkDependency(Record, Ref.Record);
				});
			}
		}

		for (AssetRecord* Other : Load->WaitsFor)
		{
			if (!FinishLoad(Other, bWait, End))
				return false;
		}
		Load->WaitsFor.clear();

		// ---- the asset

		Load->bFinishing = true;
		if (Load->Object != nullptr && Loader != nullptr && Loader->Step)
		{
			bool bDone = false;
			do
				bDone = Loader->Step(Load->Object.get(), End);
			while (!bDone && bWait);
			if (!bDone)
			{
				Load->bFinishing = false;
				return false;
			}
		}
		PROFILE_SCOPE("Finish asset", Loading);
		PROFILE_TEXT("%s", Record->Path.c_str());
		const std::string RealPath = GetRealPath(Record->Path);
		const bool        bLinked  = Load->Object != nullptr && !(Loader != nullptr && Loader->References);
		void*             Asset    = nullptr;

		if (Load->Object != nullptr)
		{
			Asset = Loader != nullptr && Loader->Finish ? Loader->Finish(RealPath.c_str(), std::move(Load->Object), nullptr) : Load->Object.release();
		}
		else if (!Record->LoadRequest.IsValid())
		{
			Asset = LoadAssetObject(Record->Path, Record->Type, nullptr);
		}
		else if (const std::string Error = IO.GetError(Record->LoadRequest); !Error.empty())
		{
			Log::Error("Couldn't load asset %s: %s", Record->Path.c_str(), Error.c_str());
		}
		IO.Cancel(Record->LoadRequest); // forgets it, if it is still there

		Record->bLoading    = false;
		Record->LoadRequest = {};
		Record->Load        = nullptr;
		Loading.erase(std::remove(Loading.begin(), Loading.end(), Record), Loading.end());

		// A failed load leaves the record empty; resolving it again tries once more
		if (Asset == nullptr)
			return true;

		Record->Asset = Asset;
		RecordByAsset[Asset] = Record;
		if (!bLinked)
			ResolveStructAssetReferences(Record->Type, Asset, Record);
		NotifySubscribers(Record);
		return true;
	}

	void AssetSystem::Update()
	{
		Update(GetMainBudget());
	}

	double AssetSystem::GetMainBudget()
	{
		return CVar_AssetMainBudget.GetValue();
	}

	void AssetSystem::Update(double BudgetMilliseconds)
	{
		if (Loading.empty())
			return;

		PROFILE_SCOPE("Finish background loads", Loading);
		PROFILE_TEXT("%zu loading", Loading.size());
		const AssetTime End = std::chrono::steady_clock::now() + std::chrono::duration_cast<AssetTime::duration>(std::chrono::duration<double, std::milli>(BudgetMilliseconds));

		// By path: finishing an asset may load or unload others (what it refers to, its subscribers),
		// which changes Loading. Again while something got done: others waited for it
		bool bAgain = true;
		while (bAgain)
		{
			bAgain = false;
			std::vector<std::string> Ready;
			for (AssetRecord* Record : Loading)
			{
				const AssetLoad& Load = *Record->Load;
				const bool bWaits = std::any_of(Load.WaitsFor.begin(), Load.WaitsFor.end(), [](const AssetRecord* Other) { return Other->bLoading; });
				if (!bWaits && TaskSystem::Get().IsDone(Load.Task))
					Ready.push_back(Record->Path);
			}

			for (const std::string& Path : Ready)
			{
				auto It = LoadedAssets.find(Path);
				if (It == LoadedAssets.end() || !It->second->bLoading)
					continue;

				bAgain |= FinishLoad(It->second.get(), false, End);
				if (std::chrono::steady_clock::now() >= End)
					return;
			}
		}
	}

	void AssetSystem::UnloadAssetRaw(void* Asset)
	{
		if (!Asset)
			return;

		if (!RecordByAsset.contains(Asset))
			return;

		AssetRecord* Record = RecordByAsset[Asset];
		Record->RefCount--;
		TryDestroyRecord(*this, Record);
	}

	HAssetKeepAlive::HAssetKeepAlive()
	{
		for (auto& [Path, Record] : AssetSystem::Get().LoadedAssets)
		{
			if (Record->Asset != nullptr)
			{
				Record->RefCount++;
				Records.push_back(Record.get());
			}
		}
	}

	HAssetKeepAlive::~HAssetKeepAlive()
	{
		for (AssetRecord* Record : Records)
		{
			Record->RefCount--;
			TryDestroyRecord(AssetSystem::Get(), Record);
		}
	}

	bool AssetSystem::ReloadAsset(const std::string& Path)
	{
		PROFILE_SCOPE("Reload asset", Loading);
		PROFILE_TEXT("%s", Path.c_str());
		auto It = LoadedAssets.find(Path);
		if (It == LoadedAssets.end())
			return false;

		AssetRecord* Record = It->second.get();
		if (Record == nullptr || Record->Type == nullptr)
			return false;

		// Reloading what is still loading: finish that first
		if (Record->bLoading)
			FinishLoad(Record, true);

		void* NewAsset = LoadAssetObject(Path, Record->Type, Record->Asset);
		if (NewAsset == nullptr)
			return false;

		void* OldAsset = Record->Asset;

		UnlinkDependencies(Record);
		Record->Asset = NewAsset;
		RecordByAsset[NewAsset] = Record;
		ResolveStructAssetReferences(Record->Type, NewAsset, Record);

		DestroyAssetObject(*this, Record, OldAsset);

		NotifySubscribers(Record);
		NotifyDependentsRecursive(Record);
		return true;
	}

	void AssetSystem::Subscribe(AssetRef<void>& Ref, void* Owner, std::function<void(void* Asset)> Callback)
	{
		if (Owner == nullptr || !Callback)
			return;

		if (Ref.Record == nullptr)
			return;

		Ref.Record->Subscribers.push_back(AssetSubscriber{ Owner, std::move(Callback) });
		SubscribedRecords.emplace(Owner, Ref.Record);
	}

	void AssetSystem::Unsubscribe(AssetRef<void>& Ref, void* Owner)
	{
		if (Ref.Record == nullptr || Owner == nullptr)
			return;

		std::erase_if(Ref.Record->Subscribers, [Owner](const AssetSubscriber& Subscriber) { return Subscriber.Owner == Owner; });
		const auto [Begin, End] = SubscribedRecords.equal_range(Owner);
		for (auto It = Begin; It != End;)
			It = It->second == Ref.Record ? SubscribedRecords.erase(It) : std::next(It);
		TryDestroyRecord(*this, Ref.Record);
	}

	void AssetSystem::UnsubscribeAllOwnedBy(void* Owner)
	{
		const auto [Begin, End] = SubscribedRecords.equal_range(Owner);
		if (Begin == End)
			return;

		std::vector<AssetRecord*> Records;
		for (auto It = Begin; It != End; ++It)
		{
			if (std::find(Records.begin(), Records.end(), It->second) == Records.end())
				Records.push_back(It->second);
		}
		SubscribedRecords.erase(Begin, End);

		for (AssetRecord* Record : Records)
		{
			std::erase_if(Record->Subscribers, [Owner](const AssetSubscriber& Subscriber) { return Subscriber.Owner == Owner; });
			TryDestroyRecord(*this, Record);
		}
	}

	void AssetSystem::ResolveStructAssetReferences(const Reflection::Struct* Struct, void* Object, AssetRecord* OwnerRecord)
	{
		ForEachAssetRef(Struct, Object, [&](AssetRef<void>& Ref, const Reflection::Struct* Type)
		{
			ResolveRef(Ref, Type);
			LinkDependency(OwnerRecord, Ref.Record);
		});
	}

}

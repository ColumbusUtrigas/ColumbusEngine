#include "Asset.h"
#include "Profiling/Profiling.h"
#include "System/Log.h"
#include "Serialisation.h"

#include <filesystem>
#include <fstream>
#include <queue>

#include "Stacktrace.h"

namespace Columbus
{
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

	static void* MakePlainStructAsset(const std::string& RealPath, const Reflection::Struct* Type, nlohmann::json& json)
	{
		if (!json.is_object() || !json["0_type_guid"].is_string())
		{
			Log::Error("Couldn't load asset, %s of type %s: not a reflected JSON object", RealPath.c_str(), Type->Name);
			return nullptr;
		}

		std::string Guid = json["0_type_guid"];
		if (Guid != Type->Guid)
		{
			Log::Error("Asset type mismatch for %s: expected %s, got %s", RealPath.c_str(), Type->Guid, Guid.c_str());
			return nullptr;
		}

		void* Asset = Type->Constructor();
		Reflection_DeserialiseStructJson((char*)Asset, Type, json);
		return Asset;
	}

	static void* LoadPlainStructAsset(const std::string& RealPath, const Reflection::Struct* Type)
	{
		std::ifstream fs(RealPath);
		if (!fs.is_open())
		{
			Log::Error("Couldn't load asset, %s of type %s", RealPath.c_str(), Type->Name);
			return nullptr;
		}

		PROFILE_SCOPE("Parse asset", Loading);
		nlohmann::json json = nlohmann::json::parse(fs, nullptr, false);
		return MakePlainStructAsset(RealPath, Type, json);
	}

	static void* LoadPlainStructAssetFromMemory(const std::string& RealPath, const Reflection::Struct* Type, const u8* Data, u64 Size)
	{
		PROFILE_SCOPE("Parse asset", Loading);
		PROFILE_TEXT("%s", RealPath.c_str());
		nlohmann::json json = nlohmann::json::parse(Data, Data + Size, nullptr, false);
		return MakePlainStructAsset(RealPath, Type, json);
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

		// Nobody waits for it any more: its read is not needed
		if (Record->bLoading)
		{
			AsyncIO::Get().Cancel(Record->LoadRequest);
			Assets.Loading.erase(std::remove(Assets.Loading.begin(), Assets.Loading.end(), Record), Assets.Loading.end());
		}

		UnlinkDependencies(Record);
		DestroyAssetObject(Assets, Record, Record->Asset);
		Assets.LoadedAssets.erase(Record->Path);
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
			UnloadAssetRaw(RecordToUnload->Asset);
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
		std::string RealPath = (std::filesystem::path(DataPath) / Path).string();
		std::replace(RealPath.begin(), RealPath.end(), '\\', '/');

		if (AssetLoaderFunctions.contains(Type))
			return AssetLoaderFunctions[Type](RealPath.c_str(), Previous); // the type's own loader
		return LoadPlainStructAsset(RealPath, Type);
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

			// From bytes when the type can be made from them; otherwise from its path, in Update
			const bool bFromBytes = AssetMemoryLoaderFunctions.contains(Type) || !AssetLoaderFunctions.contains(Type);
			if (bFromBytes)
			{
				std::string RealPath = (std::filesystem::path(DataPath) / Ref.Path).string();
				std::replace(RealPath.begin(), RealPath.end(), '\\', '/');
				NewRecord->LoadRequest = AsyncIO::Get().Request(RealPath, Priority);
			}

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

	bool AssetSystem::FinishLoad(AssetRecord* Record, bool bWait)
	{
		if (Record == nullptr || !Record->bLoading)
			return true;

		std::string RealPath = (std::filesystem::path(DataPath) / Record->Path).string();
		std::replace(RealPath.begin(), RealPath.end(), '\\', '/');

		void* Asset = nullptr;
		if (Record->LoadRequest.IsValid())
		{
			AsyncIO& IO = AsyncIO::Get();
			if (bWait)
				IO.Wait(Record->LoadRequest);

			const EIOStatus Status = IO.GetStatus(Record->LoadRequest);
			if (Status == EIOStatus::Pending || Status == EIOStatus::Reading)
				return false;

			std::vector<u8> Bytes;
			if (IO.TakeBytes(Record->LoadRequest, Bytes))
			{
				PROFILE_SCOPE("Make asset", Loading);
				PROFILE_TEXT("%s", RealPath.c_str());
				if (AssetMemoryLoaderFunctions.contains(Record->Type))
					Asset = AssetMemoryLoaderFunctions[Record->Type](RealPath.c_str(), Bytes.data(), Bytes.size());
				else
					Asset = LoadPlainStructAssetFromMemory(RealPath, Record->Type, Bytes.data(), Bytes.size());
			}
			else
			{
				Log::Error("Couldn't load asset %s: %s", Record->Path.c_str(), IO.GetError(Record->LoadRequest).c_str());
				IO.Cancel(Record->LoadRequest);
			}
		}
		else
		{
			Asset = LoadAssetObject(Record->Path, Record->Type, nullptr);
		}

		Record->bLoading    = false;
		Record->LoadRequest = {};
		Loading.erase(std::remove(Loading.begin(), Loading.end(), Record), Loading.end());

		// A failed load leaves the record empty; resolving it again tries once more
		if (Asset == nullptr)
			return true;

		Record->Asset = Asset;
		RecordByAsset[Asset] = Record;
		ResolveStructAssetReferences(Record->Type, Asset, Record);
		NotifySubscribers(Record);
		return true;
	}

	void AssetSystem::Update()
	{
		PROFILE_SCOPE("Finish background loads", Loading);
		if (Loading.empty())
			return;

		// What has been read, by path: making an asset may load or unload others (its references,
		// subscribers), which changes Loading
		std::vector<std::string> Ready;
		for (AssetRecord* Record : Loading)
		{
			const EIOStatus Status = Record->LoadRequest.IsValid() ? AsyncIO::Get().GetStatus(Record->LoadRequest) : EIOStatus::Done;
			if (Status != EIOStatus::Pending && Status != EIOStatus::Reading)
				Ready.push_back(Record->Path);
		}

		for (const std::string& Path : Ready)
		{
			auto It = LoadedAssets.find(Path);
			if (It != LoadedAssets.end() && It->second->bLoading)
				FinishLoad(It->second.get(), false);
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
	}

	void AssetSystem::Unsubscribe(AssetRef<void>& Ref, void* Owner)
	{
		if (Ref.Record == nullptr || Owner == nullptr)
			return;

		auto& Subscribers = Ref.Record->Subscribers;
		auto It = std::remove_if(Subscribers.begin(), Subscribers.end(), [Owner](const AssetSubscriber& Subscriber)
		{
			return Subscriber.Owner == Owner;
		});
		Subscribers.erase(It, Subscribers.end());
		TryDestroyRecord(*this, Ref.Record);
	}

	void AssetSystem::UnsubscribeAllOwnedBy(void* Owner)
	{
		if (Owner == nullptr)
			return;

		std::vector<AssetRecord*> RecordsToDestroy;
		for (auto& [Path, RecordPtr] : LoadedAssets)
		{
			auto& Subscribers = RecordPtr->Subscribers;
			auto It = std::remove_if(Subscribers.begin(), Subscribers.end(), [Owner](const AssetSubscriber& Subscriber)
			{
				return Subscriber.Owner == Owner;
			});

			if (It != Subscribers.end())
			{
				Subscribers.erase(It, Subscribers.end());
				RecordsToDestroy.push_back(RecordPtr.get());
			}
		}

		for (AssetRecord* Record : RecordsToDestroy)
		{
			TryDestroyRecord(*this, Record);
		}
	}

	void AssetSystem::ResolveStructAssetReferences(const Reflection::Struct* Struct, void* Object, AssetRecord* OwnerRecord)
	{
		if (Struct == nullptr || Object == nullptr)
			return;

		for (const auto& Field : Struct->Fields)
		{
			char* FieldData = (char*)Object + Field.Offset;

			if (Field.Type == Reflection::FieldType::AssetRef)
			{
				AssetRef<void>* Ref = (AssetRef<void>*)FieldData;
				ResolveRef(*Ref, Reflection::FindStructByGuid(Field.Typeguid));
				if (OwnerRecord != nullptr && Ref->Record != nullptr)
				{
					LinkDependency(OwnerRecord, Ref->Record);
				}
			}
			else if (Field.Type == Reflection::FieldType::Struct && Field.Struct != nullptr && !Field.Struct->IsNativeBinary)
			{
				ResolveStructAssetReferences(Field.Struct, FieldData, OwnerRecord);
			}
			else if (Field.Type == Reflection::FieldType::Array && Field.Array != nullptr)
			{
				std::vector<char>* ArrayData = (std::vector<char>*)FieldData;
				const int ElementSize = Field.Array->ElementField.Size;
				if (ElementSize <= 0)
					continue;

				const size_t ElementCount = ArrayData->size() / ElementSize;
				for (size_t ElementIndex = 0; ElementIndex < ElementCount; ElementIndex++)
				{
					char* ElementData = ArrayData->data() + ElementIndex * ElementSize;
					const Reflection::Field& ElementField = Field.Array->ElementField;

					if (ElementField.Type == Reflection::FieldType::AssetRef)
					{
						AssetRef<void>* Ref = (AssetRef<void>*)ElementData;
						ResolveRef(*Ref, Reflection::FindStructByGuid(ElementField.Typeguid));
						if (OwnerRecord != nullptr && Ref->Record != nullptr)
						{
							LinkDependency(OwnerRecord, Ref->Record);
						}
					}
					else if (ElementField.Type == Reflection::FieldType::Struct && ElementField.Struct != nullptr && !ElementField.Struct->IsNativeBinary)
					{
						ResolveStructAssetReferences(ElementField.Struct, ElementData, OwnerRecord);
					}
				}
			}
		}
	}

}

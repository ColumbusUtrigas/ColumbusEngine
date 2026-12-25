#include "World.h"
#include "Profiling/Profiling.h"

#include <Math/Quaternion.h>
#include <Animation/AnimationAsset.h>
#include <Animation/AnimPreview.h>
#include <Core/Tasks.h>
#include <Audio/SoundEmitter.h>
#include <Core/Serialisation.h>
#include <Scene/Project.h>
#include <Scene/TextureAsset.h>
#include <Graphics/StreamingSystem.h>
#include <Scene/MeshAsset.h>
#include <Scene/LevelLightingAsset.h>
#include <Scene/ThingsPhysics.h>
#include <Graphics/RenderGraph.h>
#include <Graphics/GPUResources.h>
#include <Graphics/RenderPasses/RenderPasses.h>

#include <limits.h>
#include "Common/Float/Float.h"
#include <float.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iomanip>
#include <fstream>
#include <unordered_set>
#include <utility>

IMPLEMENT_MEMORY_PROFILING_COUNTER("Textures", "SceneMemory", MemoryCounter_SceneTextures);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Ray casts", "Physics", CountCounter_Physics_RayCasts, true);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Ray hits", "Physics", CountCounter_Physics_RayHits, true);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Meshes", "SceneMemory", MemoryCounter_SceneMeshes);
IMPLEMENT_MEMORY_PROFILING_COUNTER("BLAS", "SceneMemory", MemoryCounter_SceneBLAS);
IMPLEMENT_MEMORY_PROFILING_COUNTER("TLAS", "SceneMemory", MemoryCounter_SceneTLAS);

IMPLEMENT_CPU_PROFILING_COUNTER("Transforms Update", "SceneCPU", CpuCounter_SceneTransformUpdate);

namespace Columbus
{

	// TODO: figure out a better way
	static void EnforcePhysicsThingTypesLinkage()
	{
		Reflection::EnforceTypeLinkage<AInvisibleWall>();
		Reflection::EnforceTypeLinkage<AConstraint>();
		Reflection::EnforceTypeLinkage<AFixedConstraint>();
		Reflection::EnforceTypeLinkage<APointConstraint>();
		Reflection::EnforceTypeLinkage<ASliderConstraint>();
		Reflection::EnforceTypeLinkage<AHingeConstraint>();
		Reflection::EnforceTypeLinkage<AConeTwistConstraint>();
	}

	static void EnforceAnimationThingTypesLinkage()
	{
		Reflection::EnforceTypeLinkage<AAnimPreview>();
	}

	static void EnforceAudioThingTypesLinkage()
	{
		Reflection::EnforceTypeLinkage<ASoundEmitter>();
	}

	static void EnforceFoliageThingTypesLinkage()
	{
		Reflection::EnforceTypeLinkage<AFoliageVolume>();
	}

	// An asset something refers to, to load it
	struct HAssetReference
	{
		AssetRef<void>            Ref;
		const Reflection::Struct* Type = nullptr;
	};

	// What a level file has, read on any thread, and how far the main thread is with it. See Loading levels
	struct HLevelFile
	{
		// As saved: made of the file alone, with no assets loaded and no world
		struct HSavedThing
		{
			AThing* Thing      = nullptr; // null when taken into the level, or of an unknown type
			u64     ParentGuid = 0;
		};

		std::string                  Path;
		std::vector<HAssetReference> References;      // all of the level's, kept loaded until it has them itself
		std::string                  DefaultLighting; // next to the level, if it's there
		std::unique_ptr<HLevel>      Level;           // its settings and instance template, then its things
		std::vector<HSavedThing>     Things;
		size_t                       NextThing = 0;
		std::vector<u64>             ParentGuids;     // of the level's things
		bool                         bHasSettings = false; // the level's settings have their assets
		Vector3                      Offset;               // see HLevelLoad

		~HLevelFile();
	};
	static std::unique_ptr<HLevelFile> ReadLevelFile(const AssetSystem& Assets, const char* Path, DataStream& Stream);
	static bool CreateLevelThings(EngineWorld* World, HLevelFile& File, AssetTime End);

	EngineWorld::EngineWorld(SPtr<DeviceVulkan> InDevice, bool EnableAudioPlayback) : Assets(AssetSystem::Get()), Audio(EnableAudioPlayback), Device(InDevice)
	{
		PROFILE_SCOPE("Create world", Loading);
		EnforcePhysicsThingTypesLinkage();
		EnforceAnimationThingTypesLinkage();
		EnforceAudioThingTypesLinkage();
		EnforceFoliageThingTypesLinkage();

		Physics.SetGravity(Vector3(0, -9.81f, 0));

		// asset handling callbacks
		{
			RegisterAnimationAssetLoaders(Assets);

			RegisterAudioAssetLoaders(Assets, Audio);
			RegisterFoliageAssetLoaders(Assets);
			RegisterWaterAssetLoaders(Assets, Device.get());

			// A texture made for its asset: counted, in the bindless table, and streaming when only its tail is there
			const auto AddTexture = [this](Texture2* tex, const char* Path, void* Previous) -> void*
			{
				if (!tex)
					return nullptr;
				AddProfilingMemory(MemoryCounter_SceneTextures, tex->GetSize());

				// a reload keeps the bindless slot, so materials sampling it follow without repacking
				if (Texture2* Old = static_cast<Texture2*>(Previous))
				{
					tex->GPU = Old->GPU;
					Old->GPU = {};
					Device->Resources->UpdateTexture(tex->GPU, tex);
				}
				else
				{
					tex->GPU = Device->Resources->AddTexture(tex);
				}

				// loaded with only its tail mips: the rest stream in
				if (Device->Streaming != nullptr && StreamingSystem::IsTextureStreamingEnabled() && tex->GetDesc().Mips < (u32)tex->Cooked.Mips)
					Device->Streaming->RegisterTexture(tex, Path);
				return tex;
			};
			Assets.AssetLoaderFunctions[Reflection::FindStruct<Texture2>()] = [this, AddTexture](const char* Path, void* Previous) -> void*
			{
				PROFILE_SCOPE("Create texture", Loading);
				return AddTexture(LoadTextureAssetForRuntime(Device, Path), Path, Previous); // a source file
			};
			AssetLoader& TextureLoader = Assets.AssetLoaders[Reflection::FindStruct<Texture2>()];
			TextureLoader.Extension   = ".cas";
			TextureLoader.bReadsParts = true;
			TextureLoader.Make = [](const char* Path, DataStream& File) -> AssetObject
			{
				return MakeAssetObject(ReadTextureTail(Path, File));
			};
			TextureLoader.Finish = [this, AddTexture](const char* Path, AssetObject Object, void* Previous) -> void*
			{
				PROFILE_SCOPE("Create texture", Loading);
				const HTextureTail& Tail = *static_cast<const HTextureTail*>(Object.get());
				// without streaming all of it is needed
				const bool bStream = Device->Streaming != nullptr && StreamingSystem::IsTextureStreamingEnabled();
				Texture2* tex = bStream || Tail.FirstMip == 0 ? CreateTextureFromTail(Device, Path, Tail) : LoadTextureAssetForRuntime(Device, Path);
				return AddTexture(tex, Path, Previous);
			};
			Assets.AssetUnloaderFunctions[Reflection::FindStruct<Texture2>()] = [this](void* Asset)
			{
				Texture2* Texture = static_cast<Texture2*>(Asset);
				if (Device->Streaming)
					Device->Streaming->UnregisterTexture(Texture);
				Device->Resources->RemoveTexture(Texture->GPU);
				RemoveProfilingMemory(MemoryCounter_SceneTextures, Texture->GetSize());
				Device->DestroyTextureDeferred(Texture);
			};

			Assets.AssetExtensions[Reflection::FindStruct<Texture2>()] = "cas,dds,png,jpg,jpeg,exr,hdr,tiff,tga,bmp";

			// read as any reflected struct, its textures loaded with it
			Assets.AssetLoaders[Reflection::FindStruct<Material>()].Finish = [this](const char*, AssetObject Object, void* Previous) -> void*
			{
				Material* Mat = static_cast<Material*>(Object.release());

				// a reload keeps the material slot, so meshes drawing it follow
				if (Material* Old = static_cast<Material*>(Previous))
				{
					Mat->GPU = Old->GPU;
					Old->GPU = {};
					Device->Resources->UpdateMaterial(Mat->GPU, *Mat);
				}
				else
				{
					Mat->GPU = Device->Resources->AddMaterial(*Mat);
				}
				return Mat;
			};
			Assets.AssetUnloaderFunctions[Reflection::FindStruct<Material>()] = [this](void* Asset)
			{
				Material* Mat = static_cast<Material*>(Asset);
				Device->Resources->RemoveMaterial(Mat->GPU);
				delete Mat;
			};
			Assets.AssetExtensions[Reflection::FindStruct<Material>()] = "mat";

			Assets.AssetUnloaderFunctions[Reflection::FindStruct<Mesh2>()] = [this](void* Asset)
			{
				Mesh2* mesh = static_cast<Mesh2*>(Asset);
				DestroyMeshRuntimeResources(mesh);
				delete mesh;
			};
			Assets.AssetLoaderFunctions[Reflection::FindStruct<Mesh2>()] = [this](const char* Path, void*) -> void*
			{
				Mesh2* Mesh = LoadMeshAssetFromFile(Path); // a source file
				if (Mesh == nullptr)
					return nullptr;

				Assets.ResolveStructAssetReferences(Reflection::FindStruct<Mesh2>(), Mesh);
				BuildMeshRuntimeResources(Mesh, std::filesystem::path(Path).filename().string());
				return Mesh;
			};
			AssetLoader& MeshLoader = Assets.AssetLoaders[Reflection::FindStruct<Mesh2>()];
			MeshLoader.Extension = ".cas";
			MeshLoader.Make = [](const char* Path, DataStream& File) -> AssetObject
			{
				Mesh2* Mesh = ReadMeshAsset(Path, File);
				if (Mesh != nullptr)
					PrepareMeshRuntimeData(*Mesh);
				return MakeAssetObject(Mesh);
			};
			MeshLoader.Finish = [this](const char* Path, AssetObject Object, void*) -> void*
			{
				PROFILE_SCOPE("Create mesh resources", Loading);
				Mesh2* Mesh = static_cast<Mesh2*>(Object.release());
				UploadMeshRuntimeResources(Mesh, std::filesystem::path(Path).filename().string());
				return Mesh;
			};
			Assets.AssetExtensions[Reflection::FindStruct<Mesh2>()] = "cas,obj";

			// Prefabs, instantiated by ALevelThing. Levels for the world itself load with LoadLevelCLVL
			// and LoadLevelAsync, in the same steps
			AssetLoader& LevelLoader = Assets.AssetLoaders[Reflection::FindStruct<HLevel>()];
			LevelLoader.Make = [this](const char* Path, DataStream& File)
			{
				return MakeAssetObject(ReadLevelFile(Assets, Path, File).release());
			};
			LevelLoader.References = [](void* Object, const AssetReferenceFn& Fn)
			{
				for (HAssetReference& Reference : static_cast<HLevelFile*>(Object)->References)
					Fn(Reference.Ref, Reference.Type);
			};
			LevelLoader.Step = [this](void* Object, AssetTime End)
			{
				return CreateLevelThings(this, *static_cast<HLevelFile*>(Object), End);
			};
			LevelLoader.Finish = [](const char*, AssetObject Object, void*) -> void*
			{
				return static_cast<HLevelFile*>(Object.get())->Level.release();
			};
			Assets.AssetUnloaderFunctions[Reflection::FindStruct<HLevel>()] = [this](void* Asset)
			{
				// the prefab's own things, never in the world
				HLevel* Level = static_cast<HLevel*>(Asset);
				for (AThing* Thing : Level->Things)
					delete Thing;
				delete Level;
			};
			Assets.AssetExtensions[Reflection::FindStruct<HLevel>()] = "clvl";

			Assets.AssetLoaders[Reflection::FindStruct<HLevelLightingData>()].Make = [](const char* Path, DataStream& File)
			{
				return MakeAssetObject(ReadLevelLightingDataAsset(Path, File));
			};
			Assets.AssetUnloaderFunctions[Reflection::FindStruct<HLevelLightingData>()] = [](void* Asset)
			{
				delete static_cast<HLevelLightingData*>(Asset);
			};
			Assets.AssetExtensions[Reflection::FindStruct<HLevelLightingData>()] = "clight";
		}

		SceneGPU = SPtr<GPUScene>(GPUScene::CreateGPUScene(Device), [this](GPUScene* Scene)
		{
			GPUScene::DestroyGPUScene(Scene, Device);
		});

		if (Device->SupportsRayTracing())
		{
			AddProfilingMemory(MemoryCounter_SceneTLAS, SceneGPU->TLAS->GetSize());
		}

		// What an AWater without a mesh or a material uses. Here and not with the first one, so that a
		// level that saved their names finds them however it is loaded.
		const auto MakeDefault = [this]<typename T>(AssetRef<T>& Ref, const char* Name, auto&& Make)
		{
			Ref = Assets.HasPath(Name) ? Assets.GetRefByPath<T>(Name) : Make(Name);
		};
		MakeDefault(DefaultWaterMesh, "Mesh.__DefaultWater", [this](const char* Name)
		{
			CPUMeshResource Square;
			Square.Vertices = { Vector3(-5, 0, -5), Vector3(5, 0, -5), Vector3(5, 0, 5), Vector3(-5, 0, 5) };
			Square.Normals  = { Vector3(0, 1, 0), Vector3(0, 1, 0), Vector3(0, 1, 0), Vector3(0, 1, 0) };
			Square.UV1      = { Vector2(0, 1), Vector2(1, 1), Vector2(1, 0), Vector2(0, 0) };
			Square.Indices  = { 0, 2, 1, 0, 3, 2 };
			return LoadMesh(std::span<CPUMeshResource>(&Square, 1), Name);
		});
		MakeDefault(DefaultWaterMaterial, "Material.__DefaultWater", [this](const char* Name)
		{
			Material* Water = new Material();
			Water->ShadingMode = MaterialShadingMode::Water;
			Water->GPU         = Device->Resources->AddMaterial(*Water);
			return Assets.RegisterAssetRef<Material>(Water, Name);
		});
	}

	static ALevelThing* CreateLevelInstanceRootFromTemplate(EngineWorld* World, AssetRef<HLevel> LevelAsset, bool bFallbackToGeneric)
	{
		LevelAsset.Resolve();

		HLevel* SourceLevel = LevelAsset.Get();
		if (SourceLevel == nullptr)
		{
			Log::Error("Couldn't create level instance for %s", LevelAsset.Path.c_str());
			return nullptr;
		}

		const ALevelThing* Template = SourceLevel->InstanceTemplate;
		ALevelThing* LevelInstance = nullptr;

		if (Template != nullptr)
		{
			const Reflection::Struct* TemplateType = Template->GetTypeVirtual();
			if (TemplateType != nullptr && Reflection::HasParentType(TemplateType, Reflection::FindStruct<ALevelThing>()))
			{
				if (TemplateType->Instantiate)
				{
					LevelInstance = (ALevelThing*)TemplateType->Instantiate((void*)Template);
				}

				if (LevelInstance == nullptr && TemplateType->Constructor)
				{
					Log::Warning("[TypedPrefab] Template type %s cannot instantiate by copy; using default constructor", TemplateType->Name);
					LevelInstance = (ALevelThing*)TemplateType->Constructor();
				}
			}
			else
			{
				Log::Error("[TypedPrefab] Invalid InstanceTemplate type for %s", LevelAsset.Path.c_str());
			}
		}

		if (LevelInstance == nullptr && bFallbackToGeneric)
		{
			LevelInstance = new ALevelThing();
		}
		else if (LevelInstance == nullptr)
		{
			return nullptr;
		}

		LevelInstance->World = World;
		LevelInstance->Parent = nullptr;
		LevelInstance->Children.clear();
		LevelInstance->LevelCopy = nullptr;
		LevelInstance->PreviousAssetPath.clear();
		LevelInstance->StableId = {};
		LevelInstance->Guid = HGuid();
		LevelInstance->bTransientThing = false;
		LevelInstance->bRenderStateDirty = true;
		LevelInstance->bTransformDirty = true;
		LevelInstance->LevelAsset = LevelAsset;

		return LevelInstance;
	}

	static void CopyLevelInstancePlacementState(ALevelThing* Dst, const ALevelThing* Src)
	{
		Dst->Guid = Src->Guid;
		Dst->Name = Src->Name;
		Dst->Trans = Src->Trans;
		Dst->LevelAsset = Src->LevelAsset;
		Dst->Parent = Src->Parent;
		Dst->Children = Src->Children;
		Dst->bTransientThing = Src->bTransientThing;
		Dst->bTransformDirty = true;
		Dst->bRenderStateDirty = true;

		if (Dst->Parent != nullptr)
		{
			for (AThing*& Child : Dst->Parent->Children)
			{
				if (Child == Src)
					Child = Dst;
			}
		}

		for (AThing* Child : Dst->Children)
		{
			if (Child != nullptr && Child->Parent == Src)
				Child->Parent = Dst;
		}
	}

	static AThing* RecreateLevelInstanceFromTemplate(EngineWorld* World, AThing* Thing)
	{
		ALevelThing* LoadedInstance = Reflection::Cast<ALevelThing>(Thing);
		if (LoadedInstance == nullptr)
			return Thing;

		// This can load the referenced prefab level asset.
		LoadedInstance->LevelAsset.Resolve();
		HLevel* SourceLevel = LoadedInstance->LevelAsset.Get();
		if (SourceLevel == nullptr || SourceLevel->InstanceTemplate == nullptr)
			return Thing;

		ALevelThing* TemplateInstance = CreateLevelInstanceRootFromTemplate(World, LoadedInstance->LevelAsset, true);
		assert(TemplateInstance != nullptr);

		CopyLevelInstancePlacementState(TemplateInstance, LoadedInstance);
		delete LoadedInstance;
		return TemplateInstance;
	}

	// Explicit prefab placement path: creates a level-instance root from the asset template,
	// then ALevelThing::OnCreate instantiates the asset's child things.
	ALevelThing* EngineWorld::AddLevelInstance(AssetRef<HLevel> LevelAsset)
	{
		ALevelThing* LevelInstance = CreateLevelInstanceRootFromTemplate(this, LevelAsset, true);
		if (LevelInstance == nullptr)
			return nullptr;

		LevelInstance->OnLoad();
		AddThing(LevelInstance, false, true);

		return LevelInstance;
	}

	// Without its assets, on any thread
	static ALevelThing* ReadLevelInstanceTemplate(nlohmann::json& Json, HMissingFields* Missing)
	{
		if (!Json.contains("InstanceTemplate") || Json["InstanceTemplate"].is_null())
			return nullptr;

		nlohmann::json& TemplateJson = Json["InstanceTemplate"];
		if (!TemplateJson.contains("0_type_guid"))
		{
			Log::Error("Level InstanceTemplate is missing 0_type_guid");
			return nullptr;
		}

		std::string Guid = TemplateJson["0_type_guid"];
		const Reflection::Struct* Type = Reflection::FindStructByGuid(Guid.c_str());
		if (Type == nullptr)
		{
			Log::Error("Level InstanceTemplate type GUID is unknown: %s", Guid.c_str());
			return nullptr;
		}

		if (!Reflection::HasParentType(Type, Reflection::FindStruct<ALevelThing>()))
		{
			Log::Error("Level InstanceTemplate type %s is not an ALevelThing", Type->Name);
			return nullptr;
		}

		ALevelThing* Template = (ALevelThing*)Type->Constructor();
		Reflection_DeserialiseStructJson((char*)Template, Type, TemplateJson, Missing);
		return Template;
	}

	static void SerialiseLevelInstanceTemplate(const HLevel& Level, nlohmann::json& Json)
	{
		if (Level.InstanceTemplate == nullptr)
			return;

		nlohmann::json TemplateJson;
		Reflection_SerialiseStructJson<ALevelThing>(*Level.InstanceTemplate, TemplateJson);
		Json["InstanceTemplate"] = TemplateJson;
	}

	void WriteWorldTileLayers(const std::vector<HWorldTileLayer>& Layers, nlohmann::json& LevelJson)
	{
		LevelJson.erase("TileLayers");
		for (const HWorldTileLayer& Layer : Layers)
		{
			nlohmann::json LayerJson;
			Reflection_SerialiseStructJson(const_cast<HWorldTileLayer&>(Layer), LayerJson);
			LevelJson["TileLayers"].push_back(std::move(LayerJson));
		}
	}

	std::vector<HWorldTileLayer> ReadWorldTileLayers(nlohmann::json& LevelJson)
	{
		std::vector<HWorldTileLayer> Layers;
		if (!LevelJson.contains("TileLayers") || !LevelJson["TileLayers"].is_array())
			return Layers;
		for (nlohmann::json& LayerJson : LevelJson["TileLayers"])
		{
			HWorldTileLayer Layer;
			Reflection_DeserialiseStructJson(Layer, LayerJson);
			if (Layer.Name.empty() || !(Layer.TileSize >= 1.0f))
			{
				Log::Error("A tile layer needs a name and a tile size of a metre or more: '%s', %g", Layer.Name.c_str(), Layer.TileSize);
				continue;
			}
			Layers.push_back(std::move(Layer));
		}
		return Layers;
	}

	HLevel::~HLevel()
	{
		delete InstanceTemplate;
		InstanceTemplate = nullptr;
	}

	// A level's saved form of one thing. Typed prefab instances save as ALevelThing (placement only).
	static void SerialiseThingJson(AThing* Thing, nlohmann::json& Json)
	{
		if (ALevelThing* LevelThing = Reflection::Cast<ALevelThing>(Thing))
		{
			Reflection_SerialiseStructJson((char*)LevelThing, Reflection::FindStruct<ALevelThing>(), Json);
		}
		else
		{
			Reflection_SerialiseStructJson<AThing>(*Thing, Json);
		}
		Json["1_Guid"] = (u64)Thing->Guid;
		if (Thing->Parent != nullptr)
			Json["1_Parent"] = (u64)Thing->Parent->Guid;
	}

	// Inverse of SerialiseThingJson in two parts. First the thing with its saved fields, on any thread:
	// no assets loaded, and no world.
	static AThing* ReadThingJson(nlohmann::json& Json, HMissingFields* Missing = nullptr)
	{
		AThing* NewThing = Reflection_DeserialiseStructJson_NewInstance<AThing>(Json, Missing);
		if (NewThing == nullptr)
		{
			const std::string Type = Json.contains("0_type_guid") && Json["0_type_guid"].is_string() ? Json["0_type_guid"].get<std::string>() : "(none)";
			const std::string Name = Json.contains("Name") && Json["Name"].is_string() ? Json["Name"].get<std::string>() : "";
			Log::Error("Thing %s has type %s, which this program doesn't have; it is left out", Name.c_str(), Type.c_str());
			return nullptr;
		}

		if (Json.contains("1_Guid") && Json["1_Guid"].is_number_unsigned())
		{
			NewThing->Guid = (u64)Json["1_Guid"].get<u64>();
		}
		else
		{
			Log::Warning("Thing %s doesn't have a valid Guid, generating new one", NewThing->Name.c_str());
		}
		return NewThing;
	}

	// Then its assets, on the main thread; prefab instances are rebuilt from their asset's template.
	static AThing* LoadReadThing(EngineWorld* World, AThing* Thing)
	{
		PROFILE_SCOPE("Create thing", Loading);
		PROFILE_TEXT("%s (%s)", Thing->Name.c_str(), Thing->GetTypeVirtual()->Name);

		Thing->World = World;
		Thing = RecreateLevelInstanceFromTemplate(World, Thing);
		Thing->World = World;
		Thing->OnLoad();
		return Thing;
	}

	static AThing* DeserialiseThingJson(EngineWorld* World, nlohmann::json& Json)
	{
		AThing* Thing = ReadThingJson(Json);
		return Thing != nullptr ? LoadReadThing(World, Thing) : nullptr;
	}

	u64 EngineWorld::GetSerialisedThingParent(const std::string& Text)
	{
		const nlohmann::json Json = nlohmann::json::parse(Text, nullptr, false);
		if (!Json.is_object() || !Json.contains("1_Parent") || !Json["1_Parent"].is_number_unsigned())
			return 0;
		return Json["1_Parent"].get<u64>();
	}

	std::string EngineWorld::SerialiseThing(AThing* Thing) const
	{
		nlohmann::json Json;
		SerialiseThingJson(Thing, Json);
		return Json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
	}

	// Parses SerialiseThing output; false, with an error, unless it names a constructible thing type.
	static bool ParseThingJson(const std::string& Text, nlohmann::json& Json)
	{
		Json = nlohmann::json::parse(Text, nullptr, false);
		if (Json.is_discarded() || !Json.is_object() || !Json.contains("0_type_guid") || !Json["0_type_guid"].is_string())
		{
			Log::Error("Thing JSON is invalid or has no type GUID");
			return false;
		}

		const std::string TypeGuid = Json["0_type_guid"].get<std::string>();
		const Reflection::Struct* Type = Reflection::FindStructByGuid(TypeGuid.c_str());
		if (Type == nullptr || Type->Constructor == nullptr || !Reflection::HasParentType(Type, Reflection::FindStruct<AThing>()))
		{
			Log::Error("Thing JSON type GUID is not a constructible thing type: %s", TypeGuid.c_str());
			return false;
		}
		return true;
	}

	AThing* EngineWorld::DeserialiseThing(const std::string& Text)
	{
		nlohmann::json Json;
		if (!ParseThingJson(Text, Json))
			return nullptr;

		return DeserialiseThingJson(this, Json);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Loading levels

	HLevelFile::~HLevelFile()
	{
		// only what wasn't handed over: things that were never in the world
		for (const HSavedThing& Saved : Things)
			delete Saved.Thing;
		if (Level != nullptr)
		{
			for (AThing* Thing : Level->Things)
				delete Thing;
		}
	}

	// The assets that saved things and settings refer to, each once: strings as Serialisation.h writes
	// them, "type GUID===path". References to things look the same but for the type.
	static void CollectLevelReferences(const nlohmann::json& Json, std::vector<HAssetReference>& Out, std::unordered_set<std::string>& Known)
	{
		if (Json.is_structured())
		{
			for (const nlohmann::json& Child : Json)
				CollectLevelReferences(Child, Out, Known);
			return;
		}
		if (!Json.is_string())
			return;

		const std::string& Text = Json.get_ref<const std::string&>();
		const size_t Separator = Text.find("===");
		if (Separator == std::string::npos || Separator + 3 == Text.size())
			return;

		const Reflection::Struct* Type = Reflection::FindStructByGuid(Text.substr(0, Separator).c_str());
		if (Type == nullptr || Reflection::HasParentType(Type, Reflection::FindStruct<AThing>()) || !Known.insert(Text).second)
			return;
		HAssetReference& Reference = Out.emplace_back();
		Reference.Type     = Type;
		Reference.Ref.Path = Text.substr(Separator + 3);
	}

	// All that a level's file has, on any thread. LevelPath (may be empty) finds the default
	// lighting data and names the level in messages. Null, logged, when it isn't one.
	static std::unique_ptr<HLevelFile> MakeLevelFile(const AssetSystem& Assets, nlohmann::json&& Json, const std::filesystem::path& LevelPath)
	{
		if (!Json.is_object())
		{
			Log::Error("Level text is not valid JSON (%s)", LevelPath.empty() ? "no path" : LevelPath.string().c_str());
			return nullptr;
		}

		std::unique_ptr<HLevelFile> File = std::make_unique<HLevelFile>();
		File->Path = LevelPath.string();

		std::unordered_set<std::string> Known;
		CollectLevelReferences(Json, File->References, Known);

		if (!LevelPath.empty())
		{
			const std::string Lighting = MakeDefaultLevelLightingDataPath(Assets, LevelPath);
			if (std::filesystem::exists(std::filesystem::path(Assets.DataPath) / Lighting))
				File->DefaultLighting = Lighting;
		}

		HMissingFields Missing;
		File->Level = std::make_unique<HLevel>();
		Reflection_DeserialiseStructJson(*File->Level, Json, &Missing);
		File->Level->InstanceTemplate = ReadLevelInstanceTemplate(Json, &Missing);
		File->Level->TileLayers       = ReadWorldTileLayers(Json);
		if (Json.contains("TilesOf") && Json["TilesOf"].is_string())
			File->Level->TilesOf = Json["TilesOf"].get<std::string>();

		if (Json.contains("things"))
		{
			nlohmann::json& Things = Json["things"];
			std::mutex MissingMutex;
			File->Things.resize(Things.size());
			TaskSystem::Get().ParallelFor("Read things", (u32)Things.size(), 64, [&](u32 Begin, u32 End)
			{
				HMissingFields BatchMissing;
				for (u32 i = Begin; i < End; i++)
				{
					nlohmann::json& Saved = Things[i];
					File->Things[i].Thing = ReadThingJson(Saved, &BatchMissing);
					if (Saved.contains("1_Parent") && Saved["1_Parent"].is_number_unsigned())
						File->Things[i].ParentGuid = Saved["1_Parent"].get<u64>();
				}
				std::lock_guard Lock(MissingMutex);
				Missing.Add(BatchMissing);
			}, EProfileColour::Loading);
		}
		Missing.Report(File->Path.empty() ? "Level text" : File->Path);

		// A big level's JSON takes a while to free
		auto Old = std::make_shared<nlohmann::json>(std::move(Json));
		TaskSystem::Get().Launch("Free level file", [Old]() mutable { Old.reset(); }, {}, ETaskPriority::Background, EProfileColour::Loading);
		return File;
	}

	static std::unique_ptr<HLevelFile> ReadLevelFile(const AssetSystem& Assets, const char* Path, DataStream& Stream)
	{
		PROFILE_SCOPE("Parse level", Loading);
		PROFILE_TEXT("%s", Path);
		std::vector<u8> Bytes(Stream.GetSize());
		if (!Bytes.empty() && !Stream.ReadBytes(Bytes.data(), Bytes.size()))
			Bytes.clear();
		return MakeLevelFile(Assets, nlohmann::json::parse(Bytes.begin(), Bytes.end(), nullptr, false), Path);
	}

	// Makes the file's level one of World, but not added to it: gives its settings their assets, then its
	// things until about End. True once all have them. Assets that aren't loaded yet, are.
	static bool CreateLevelThings(EngineWorld* World, HLevelFile& File, AssetTime End)
	{
		PROFILE_SCOPE("Create level", Loading);
		PROFILE_TEXT("%s", File.Path.c_str());
		HLevel* Level = File.Level.get();

		if (!File.bHasSettings)
		{
			File.bHasSettings = true;
			Level->World = World;
			if (Level->InstanceTemplate != nullptr)
			{
				Level->InstanceTemplate->World = World;
				World->Assets.ResolveStructAssetReferences(Level->InstanceTemplate->GetTypeVirtual(), Level->InstanceTemplate);
			}
			if (Level->LightingData.Path.empty())
				Level->LightingData.Path = File.DefaultLighting;
			World->Assets.ResolveStructAssetReferences(Reflection::FindStruct<HLevel>(), Level);
		}

		// The saved things; level instances are rebased from their prefab asset templates
		while (File.NextThing < File.Things.size())
		{
			HLevelFile::HSavedThing& Saved = File.Things[File.NextThing++];
			if (AThing* Thing = std::exchange(Saved.Thing, nullptr)) // else its children are placed at the top level
			{
				Level->Things.push_back(LoadReadThing(World, Thing));
				File.ParentGuids.push_back(Saved.ParentGuid);
			}
			if (File.NextThing < File.Things.size() && std::chrono::steady_clock::now() >= End)
				return false;
		}

		// The hierarchy, from each thing's parent link; children in level order.
		std::unordered_map<u64, AThing*> ThingsByGuid;
		for (AThing* Thing : Level->Things)
			ThingsByGuid[(u64)Thing->Guid] = Thing;
		for (size_t i = 0; i < Level->Things.size(); i++)
		{
			if (File.ParentGuids[i] == 0)
				continue;

			AThing* Thing = Level->Things[i];
			auto ParentIt = ThingsByGuid.find(File.ParentGuids[i]);
			if (ParentIt == ThingsByGuid.end() || ParentIt->second == Thing || ParentIt->second->IsChildOf(Thing))
			{
				Log::Warning("Thing %s has a parent that is not in level %s; it is placed at the top level", Thing->Name.c_str(), File.Path.c_str());
				continue;
			}
			Thing->Parent = ParentIt->second;
			ParentIt->second->Children.push_back(Thing);
		}

		if (File.Offset != Vector3())
		{
			for (AThing* Thing : Level->Things)
				Thing->OnOffset(File.Offset);
		}
		if (!Level->bPhysics)
		{
			for (AThing* Thing : Level->Things)
				Thing->SetPhysicsEnabled(false);
		}
		return true;
	}

	struct HLevelLoad::HFile
	{
		std::unique_ptr<HLevelFile> Level;
	};

	HLevelLoad::HLevelLoad(EngineWorld& InWorld, const std::string& InPath, EIOPriority InPriority)
		: Path(InPath), World(InWorld), Priority(InPriority), File(std::make_shared<HFile>())
	{
		std::filesystem::path LevelPath = Path;
		if (!LevelPath.is_absolute() && !World.Assets.IsPathInBakedFolder(Path))
			LevelPath = std::filesystem::path(World.Assets.DataPath) / LevelPath; // relative to the project's data

		Request = AsyncIO::Get().Request(LevelPath.string(), Priority);
		Task = TaskSystem::Get().Launch("Make level file", [File = File, Request = Request, &Assets = std::as_const(World.Assets), LevelPath = LevelPath.string()]() mutable
		{
			std::vector<u8> Bytes;
			if (AsyncIO::Get().TakeBytes(Request, Bytes))
			{
				DataStream Stream = DataStream::CreateFromMemory(Bytes.data(), Bytes.size());
				File->Level = ReadLevelFile(Assets, LevelPath.c_str(), Stream);
			}
			File.reset(); // from here on it is the main thread's
		}, { AsyncIO::Get().GetTask(Request) }, Priority == EIOPriority::Background ? ETaskPriority::Background : ETaskPriority::Load, EProfileColour::Loading);
	}

	HLevelLoad::~HLevelLoad()
	{
		Cancel();
	}

	void HLevelLoad::Cancel()
	{
		AsyncIO::Get().Cancel(Request);
		if (!TaskSystem::Get().Cancel(Task) && Stage == EStage::Prepare)
			TaskSystem::Get().Wait(Task); // working on the things
		File = nullptr;
		if (Stage != EStage::Applied)
			Stage = EStage::Failed;
	}

	float HLevelLoad::GetProgress() const
	{
		switch (Stage)
		{
		case EStage::Assets:
			return 0.05f + 0.75f * (float)LoadedAssets / (float)std::max<size_t>(File->Level->References.size(), 1);
		case EStage::Things:
			return 0.8f + 0.15f * (float)File->Level->NextThing / (float)std::max<size_t>(File->Level->Things.size(), 1);
		case EStage::Prepare:
			return 0.95f;
		case EStage::Ready:
		case EStage::Applied:
			return 1.0f;
		default:
			return 0.0f;
		}
	}

	void HLevelLoad::Update(AssetTime End)
	{
		if (Stage == EStage::File)
		{
			if (!TaskSystem::Get().IsDone(Task))
				return;
			if (File->Level == nullptr)
			{
				Log::Error("Couldn't load level %s: %s", Path.c_str(), AsyncIO::Get().GetError(Request).c_str());
				Cancel();
				return;
			}

			File->Level->Offset          = Offset;
			File->Level->Level->bPhysics = bPhysics;
			File->Level->Level->bPart    = bPart;

			PROFILE_SCOPE("Start references", Loading);
			for (HAssetReference& Reference : File->Level->References)
				World.Assets.LoadRefAsync(Reference.Ref, Reference.Type, Priority);
			Stage = EStage::Assets;
		}

		if (Stage == EStage::Assets)
		{
			std::vector<HAssetReference>& References = File->Level->References;
			while (LoadedAssets < References.size() && !References[LoadedAssets].Ref.IsLoading())
				LoadedAssets++;
			if (LoadedAssets < References.size())
				return;
			Stage = EStage::Things;
		}

		if (Stage == EStage::Things && CreateLevelThings(&World, *File->Level, End))
		{
			Task = TaskSystem::Get().Launch("Prepare level", [Level = File->Level->Level.get()] { EngineWorld::PrepareThings(Level->Things); }, {},
				Priority == EIOPriority::Background ? ETaskPriority::Background : ETaskPriority::Load, EProfileColour::Loading);
			Stage = EStage::Prepare;
		}

		if (Stage == EStage::Prepare && TaskSystem::Get().IsDone(Task))
			Stage = EStage::Ready;
	}

	HLevel* HLevelLoad::Take()
	{
		if (Stage == EStage::File)
		{
			AsyncIO::Get().Wait(Request);
			TaskSystem::Get().Wait(Task);
			Update(AssetTime::max());
		}
		while (Stage == EStage::Assets)
		{
			// All that is there, then wait for one that isn't: the workers go on with the others
			World.Assets.Update(1e9);
			Update(AssetTime::max());
			if (Stage == EStage::Assets)
			{
				HAssetReference& Next = File->Level->References[LoadedAssets];
				World.Assets.ResolveRef(Next.Ref, Next.Type);
			}
		}
		while (Stage == EStage::Things)
			Update(AssetTime::max());
		if (Stage == EStage::Prepare)
		{
			TaskSystem::Get().Wait(Task);
			Stage = EStage::Ready;
		}
		if (Stage != EStage::Ready)
			return nullptr;

		HLevel* Level = File->Level->Level.release();
		File  = nullptr;
		Stage = EStage::Applied;
		return Level;
	}

	std::shared_ptr<HLevelLoad> EngineWorld::LoadLevelAsync(const std::string& Path, EIOPriority Priority)
	{
		std::shared_ptr<HLevelLoad> Load = std::make_shared<HLevelLoad>(*this, Path, Priority);
		LevelLoads.push_back(Load);
		return Load;
	}

	HLevel* EngineWorld::ApplyLevel(HLevelLoad& Load)
	{
		PROFILE_SCOPE("Apply level", Loading);
		PROFILE_TEXT("%s", Load.Path.c_str());
		HLevel* Level = Load.Take();
		if (Level != nullptr)
			AddLevel(Level);
		return Level;
	}

	void EngineWorld::CancelLevelLoads()
	{
		for (const std::weak_ptr<HLevelLoad>& Load : LevelLoads)
		{
			if (const std::shared_ptr<HLevelLoad> Alive = Load.lock())
				Alive->Cancel();
		}
		LevelLoads.clear();
	}

	void EngineWorld::UpdateLoading()
	{
		// One budget for all: assets first, the levels wait for them
		std::vector<std::shared_ptr<HLevelLoad>> Active;
		std::erase_if(LevelLoads, [&](const std::weak_ptr<HLevelLoad>& Weak)
		{
			std::shared_ptr<HLevelLoad> Load = Weak.lock();
			if (Load == nullptr || Load->IsReady() || Load->HasFailed() || Load->Stage == HLevelLoad::EStage::Applied)
				return true;
			Active.push_back(std::move(Load));
			return false;
		});

		double Budget = AssetSystem::GetMainBudget();
		for (const auto& Load : Active)
			Budget = std::max(Budget, Load->MainBudget);

		const AssetTime End = std::chrono::steady_clock::now() + std::chrono::duration_cast<AssetTime::duration>(std::chrono::duration<double, std::milli>(Budget));
		Assets.Update(Budget);
		for (const auto& Load : Active)
			Load->Update(End);
	}

	HLevel* EngineWorld::LoadLevelCLVL(const char* Path)
	{
		PROFILE_SCOPE("Load level", Loading);
		PROFILE_TEXT("%s", Path);
		HLevelLoad Load(*this, Path, EIOPriority::Load);
		HLevel* Level = Load.Take();
		if (Level == nullptr)
			Log::Fatal("Couldn't load scene, %s", Path);
		return Level;
	}

	HLevel* EngineWorld::LoadLevelFromString(const std::string& Text, const char* Path)
	{
		const std::unique_ptr<HLevelFile> File = MakeLevelFile(Assets, nlohmann::json::parse(Text, nullptr, false), Path != nullptr ? Path : "");
		if (File == nullptr)
			return nullptr;

		while (!CreateLevelThings(this, *File, AssetTime::max())) {}
		return File->Level.release();
	}

	HLevel* EngineWorld::ReloadLevel(const std::string& LevelText, EWorldType Type, const char* Path)
	{
		PROFILE_SCOPE("Reload level", Loading);
		HAssetKeepAlive KeepAssets;

		ClearWorld();
		WorldType = Type;

		HLevel* Level = LoadLevelFromString(LevelText, Path);
		if (Level == nullptr)
			return nullptr;

		AddLevel(Level);
		if (Level->InstanceTemplate != nullptr)
		{
			Level->InstanceTemplate->World = this;
			ResolveThingThingReferences(Level->InstanceTemplate);
		}
		return Level;
	}

	void EngineWorld::ClearWorld()
	{
		PROFILE_SCOPE("Clear world", Loading);
		if (SceneGPU != nullptr)
		{
			SceneGPU->ResetHistory = true;
		}

		Audio.StopAll();

		while (AllThings.Size() > 0)
		{
			DeleteThing(AllThings[0]->StableId);
		}

		LightingBake.Reset(*this);
		FoliageCapture.Reset(*this);
		WaterBake.Reset(*this);
	}

	static nlohmann::json MakeLevelJson(const HLevel& Metadata, const std::vector<AThing*>& Things)
	{
		nlohmann::json Json;
		Reflection_SerialiseStructJson(const_cast<HLevel&>(Metadata), Json);
		SerialiseLevelInstanceTemplate(Metadata, Json);
		WriteWorldTileLayers(Metadata.TileLayers, Json);
		if (!Metadata.TilesOf.empty())
			Json["TilesOf"] = Metadata.TilesOf;
		Json["things"] = nlohmann::json::array();
		for (AThing* Thing : Things)
		{
			nlohmann::json ThingJson;
			SerialiseThingJson(Thing, ThingJson);
			Json["things"].push_back(std::move(ThingJson));
		}
		return Json;
	}

	bool SaveLevelFile(const char* Path, const HLevel& Metadata, const std::vector<AThing*>& Things)
	{
		const nlohmann::json Json = MakeLevelJson(Metadata, Things);

		std::error_code Error;
		if (!std::filesystem::path(Path).parent_path().empty())
			std::filesystem::create_directories(std::filesystem::path(Path).parent_path(), Error);
		std::ofstream Stream(Path);
		Stream << std::setw(4) << Json;
		Stream.close();
		return !Stream.fail();
	}

	// The settings a saved world level has: SourceMetadata's, with LightingData. Its instance template is borrowed.
	static void MakeWorldLevelMetadata(HLevel& LevelMetadata, const AssetRef<HLevelLightingData>& LightingData, const HLevel* SourceMetadata)
	{
		LevelMetadata.LightingData = LightingData;
		if (SourceMetadata != nullptr)
		{
			LevelMetadata.Lightmaps = SourceMetadata->Lightmaps;
			LevelMetadata.InstanceTemplate = SourceMetadata->InstanceTemplate;
			LevelMetadata.Folders = SourceMetadata->Folders;
			LevelMetadata.OpenFolders = SourceMetadata->OpenFolders;
			LevelMetadata.TileLayers = SourceMetadata->TileLayers;
			LevelMetadata.TilesOf = SourceMetadata->TilesOf;
		}
	}

	std::vector<AThing*> EngineWorld::GetSavedThings()
	{
		std::vector<AThing*> Things;
		for (AThing* Thing : AllThings)
		{
			if (!Thing->bTransientThing && !Thing->bPart)
				Things.push_back(Thing);
		}
		return Things;
	}

	std::string EngineWorld::SaveWorldLevelToString(AssetRef<HLevelLightingData> LightingData, const HLevel* SourceMetadata)
	{
		HLevel LevelMetadata;
		MakeWorldLevelMetadata(LevelMetadata, LightingData, SourceMetadata);
		const nlohmann::json Json = MakeLevelJson(LevelMetadata, GetSavedThings());
		LevelMetadata.InstanceTemplate = nullptr; // borrowed
		return Json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
	}

	void EngineWorld::SaveWorldLevel(const char* Path, AssetRef<HLevelLightingData> LightingData, const HLevel* SourceMetadata)
	{
		HLevel LevelMetadata;
		MakeWorldLevelMetadata(LevelMetadata, LightingData, SourceMetadata);
		SaveLevelFile(Path, LevelMetadata, GetSavedThings());
		LevelMetadata.InstanceTemplate = nullptr; // borrowed

		if (LightingData.IsValid())
		{
			const std::string LightingPath = (std::filesystem::path(Assets.DataPath) / LightingData.Path).string();
			SaveLevelLightingDataAssetToFile(*LightingData.Get(), LightingPath.c_str());
		}

		Log::Message("Saved level to %s", Path);
	}

	void EngineWorld::PrepareThings(std::span<AThing* const> Things)
	{
		TaskSystem::Get().ParallelFor("Prepare things", (u32)Things.size(), 16, [Things](u32 Begin, u32 End)
		{
			for (AThing* Thing : Things.subspan(Begin, End - Begin))
			{
				if (!Thing->bPrepared)
				{
					Thing->OnPrepareAsync();
					Thing->bPrepared = true;
				}
			}
		}, EProfileColour::Loading);
	}

	void EngineWorld::AddLevelThings(HLevel* Level)
	{
		PROFILE_SCOPE("Add level", Loading);
		PROFILE_TEXT("%zu things", (size_t)Level->Things.size());

		for (AThing* Thing : Level->Things)
		{
			Thing->World = this;
			Thing->bPart = Level->bPart;
		}
		PrepareThings(Level->Things); // what a load in the background hasn't

		Level->ThingIds.clear();
		Level->ThingIds.reserve(Level->Things.size());
		for (AThing* Thing : Level->Things)
			Level->ThingIds.push_back(AddThing(Thing, false, false));

		if (!Level->bPart)
		{
			for (AThing* Thing : Level->Things)
			{
				if (Thing->GetTypeVirtual()->bHasThingRefs && Reflection::Cast<ALevelThing>(Thing) == nullptr)
					ResolveThingThingReferences(Thing);
			}
		}

		{
			PROFILE_SCOPE("Create things", Loading);
			for (AThing* Thing : Level->Things)
			{
				Thing->OnCreate();
				TrackVolume(Thing);
			}
		}
	}

	void EngineWorld::AddLevel(HLevel* Level)
	{
		AddLevelThings(Level);
		if (Level->bPart)
			RefreshThingReferences(); // the level's, and those that were waiting for it

		// Once all are created: updating a thing updates the things below it, which may come later in the level.
		{
			PROFILE_SCOPE("Update render states", Loading);
			const std::unordered_set<const AThing*> LevelThings(Level->Things.begin(), Level->Things.end());
			for (AThing* Thing : Level->Things)
			{
				if (!LevelThings.contains(Thing->Parent))
					Thing->OnUpdateRenderState();
			}
		}

		ApplyLevelLightingData(Level->LightingData);
	}

	void EngineWorld::ApplyLevelLightingData(AssetRef<HLevelLightingData> LightingData)
	{
		PROFILE_SCOPE("Apply level lighting", Loading);
		if (LightingData.IsValid())
		{
			BakedLighting::Apply(*this, *LightingData.Get());
		}
	}

	bool EngineWorld::BakeLighting(const HLightingBakeRequest& Request, std::string* OutError)
	{
		PROFILE_SCOPE("Bake lighting", GI);
		if (!LightingBake.Start(*this, Request, OutError))
			return false;

		while (LightingBake.IsActive())
		{
			Device->BeginFrame();
			RenderGraph Graph(Device, SceneGPU);
			UploadGPUSceneRG(Graph, MainView, nullptr);
			LightingBake.AddPasses(Graph, *this);

			RenderGraphExecuteParameters Parameters{};
			Parameters.DefaultViewportSize = MainView.RenderSize;
			Parameters.WaitSemaphore = VK_NULL_HANDLE;
			Graph.Execute(Parameters);
			Device->QueueWaitIdle();
			LightingBake.PostExecute(*this);
			Device->EndFrame();

			// No frame loop here: advance the frame, so texture streaming reads what the bake
			// waits for (it pins every texture at full detail)
			GFrameNumber++;
			if (Device->Streaming)
				Device->Streaming->Update();
		}

		if (!LightingBake.GetLastError().empty())
		{
			if (OutError)
				*OutError = LightingBake.GetLastError();
			return false;
		}
		return true;
	}

	AThing* EngineWorld::FindThingByGuid(u64 Guid)
	{
		auto It = ThingGuidToId.find(Guid);
		if (It == ThingGuidToId.end() || !AllThings.IsValid(It->second))
			return nullptr;

		AThing** ppThing = AllThings.Get(It->second);
		return ppThing ? *ppThing : nullptr;
	}

	struct HRuntimeThingRef
	{
		HGuid Guid;
		AThing* Thing = nullptr;
	};

	static const ALevelThing* FindOwningLevelThing(const AThing* Thing)
	{
		for (const AThing* Parent = Thing; Parent != nullptr; Parent = Parent->Parent)
		{
			if (Reflection::HasParentType(Parent->GetTypeVirtual(), Reflection::FindStruct<ALevelThing>()))
				return static_cast<const ALevelThing*>(Parent);
		}

		return nullptr;
	}

	static bool IsAllowedToReferenceTransientThing(const AThing* OwnerThing, const AThing* TargetThing)
	{
		if (TargetThing == nullptr || !TargetThing->bTransientThing)
			return true;

		const ALevelThing* OwnerLevelThing = FindOwningLevelThing(OwnerThing);
		const ALevelThing* TargetLevelThing = FindOwningLevelThing(TargetThing);
		return OwnerLevelThing != nullptr && OwnerLevelThing == TargetLevelThing;
	}

	static void ResolveThingThingReferenceField(EngineWorld* World, AThing* OwnerThing, HRuntimeThingRef* Ref, const Reflection::Field& Field, const std::string& FieldPath)
	{
		AThing* TargetThing = Ref->Thing;
		if (TargetThing == nullptr)
		{
			if (!Ref->Guid.IsValid())
				return;

			auto It = World->ThingGuidToId.find(Ref->Guid);
			if (It == World->ThingGuidToId.end() || !World->AllThings.IsValid(It->second))
			{
				Log::Error("Thing %s field %s has a reference to a non-existing thing with Guid %llu", OwnerThing->Name.c_str(), FieldPath.c_str(), (u64)Ref->Guid);
				return;
			}

			AThing** ppThing = World->AllThings.Get(It->second);
			TargetThing = ppThing ? *ppThing : nullptr;
		}

		if (TargetThing == nullptr)
		{
			Log::Error("Thing %s field %s has a reference to a null thing with Guid %llu", OwnerThing->Name.c_str(), FieldPath.c_str(), (u64)Ref->Guid);
			return;
		}

		const Reflection::Struct* ExpectedType = Reflection::FindStructByGuid(Field.Typeguid);
		if (ExpectedType == nullptr)
		{
			Log::Error("Thing %s field %s has an unknown ThingRef type GUID %s", OwnerThing->Name.c_str(), FieldPath.c_str(), Field.Typeguid ? Field.Typeguid : "<null>");
			return;
		}

		const Reflection::Struct* ActualType = TargetThing->GetTypeVirtual();
		if (!Reflection::HasParentType(ActualType, ExpectedType))
		{
			Log::Error("Thing %s field %s has a reference to %s with wrong type %s, expected %s", OwnerThing->Name.c_str(),
				FieldPath.c_str(), TargetThing->Name.c_str(), ActualType ? ActualType->Name : "<null>", ExpectedType->Name);
			Ref->Thing = nullptr;
			return;
		}

		if (!IsAllowedToReferenceTransientThing(OwnerThing, TargetThing))
		{
			Log::Error("Thing %s field %s cannot reference transient prefab child %s directly", OwnerThing->Name.c_str(),
				FieldPath.c_str(), TargetThing->Name.c_str());
			Ref->Thing = nullptr;
			return;
		}

		Ref->Thing = TargetThing;
	}

	static void ResolveThingThingReferencesInField(EngineWorld* World, AThing* OwnerThing, char* FieldData, const Reflection::Field& Field, const std::string& FieldPath)
	{
		if (Field.Type == Reflection::FieldType::ThingRef)
		{
			ResolveThingThingReferenceField(World, OwnerThing, (HRuntimeThingRef*)FieldData, Field, FieldPath);
			return;
		}

		if (Field.Type == Reflection::FieldType::Struct && Field.Struct != nullptr && !Field.Struct->IsNativeBinary)
		{
			for (const Reflection::Field& StructField : Field.Struct->Fields)
			{
				ResolveThingThingReferencesInField(World, OwnerThing, FieldData + StructField.Offset, StructField, FieldPath + "." + StructField.Name);
			}
			return;
		}

		if (Field.Type == Reflection::FieldType::Array && Field.Array != nullptr)
		{
			std::vector<char>* ArrayData = (std::vector<char>*)FieldData;
			const Reflection::Field& ElementField = Field.Array->ElementField;
			const int ElementSize = ElementField.Size;
			if (ElementSize <= 0)
				return;

			const size_t ElementCount = ArrayData->size() / ElementSize;
			for (size_t ElementIndex = 0; ElementIndex < ElementCount; ElementIndex++)
			{
				char* ElementData = ArrayData->data() + ElementIndex * ElementSize;
				ResolveThingThingReferencesInField(World, OwnerThing, ElementData + ElementField.Offset, ElementField,
					FieldPath + "[" + std::to_string(ElementIndex) + "]");
			}
		}
	}

	void EngineWorld::ResolveThingThingReferences(AThing* Thing)
	{
		if (!Thing->GetTypeVirtual()->bHasThingRefs)
			return;

		for (const Reflection::Field& Field : Thing->GetTypeVirtual()->Fields)
		{
			ResolveThingThingReferencesInField(this, Thing, (char*)Thing + Field.Offset, Field, Field.Name);
		}
	}

	// Rebinds by GUID quietly: a missing target is an expected state here, not a load error.
	static void RebindThingReferencesInField(EngineWorld* World, AThing* OwnerThing, char* FieldData, const Reflection::Field& Field)
	{
		if (Field.Type == Reflection::FieldType::ThingRef)
		{
			HRuntimeThingRef* Ref = (HRuntimeThingRef*)FieldData;
			AThing* Target = Ref->Guid.IsValid() ? World->FindThingByGuid(Ref->Guid) : nullptr;
			const Reflection::Struct* ExpectedType = Reflection::FindStructByGuid(Field.Typeguid);
			const bool bValidTarget = Target != nullptr && ExpectedType != nullptr
				&& Reflection::HasParentType(Target->GetTypeVirtual(), ExpectedType)
				&& IsAllowedToReferenceTransientThing(OwnerThing, Target);
			Ref->Thing = bValidTarget ? Target : nullptr;
			return;
		}

		if (Field.Type == Reflection::FieldType::Struct && Field.Struct != nullptr && !Field.Struct->IsNativeBinary)
		{
			for (const Reflection::Field& StructField : Field.Struct->Fields)
			{
				RebindThingReferencesInField(World, OwnerThing, FieldData + StructField.Offset, StructField);
			}
			return;
		}

		if (Field.Type == Reflection::FieldType::Array && Field.Array != nullptr)
		{
			std::vector<char>* ArrayData = (std::vector<char>*)FieldData;
			const Reflection::Field& ElementField = Field.Array->ElementField;
			const int ElementSize = ElementField.Size;
			if (ElementSize <= 0)
				return;

			const size_t ElementCount = ArrayData->size() / ElementSize;
			for (size_t ElementIndex = 0; ElementIndex < ElementCount; ElementIndex++)
			{
				RebindThingReferencesInField(World, OwnerThing, ArrayData->data() + ElementIndex * ElementSize, ElementField);
			}
		}
	}

	// Empties references to things that are about to go
	static void ForgetThingReferencesInField(char* FieldData, const Reflection::Field& Field, const std::unordered_set<const AThing*>& Gone)
	{
		if (Field.Type == Reflection::FieldType::ThingRef)
		{
			HRuntimeThingRef* Ref = (HRuntimeThingRef*)FieldData;
			if (Ref->Thing != nullptr && Gone.contains(Ref->Thing))
				Ref->Thing = nullptr;
		}
		else if (Field.Type == Reflection::FieldType::Struct && Field.Struct != nullptr && !Field.Struct->IsNativeBinary)
		{
			for (const Reflection::Field& StructField : Field.Struct->Fields)
				ForgetThingReferencesInField(FieldData + StructField.Offset, StructField, Gone);
		}
		else if (Field.Type == Reflection::FieldType::Array && Field.Array != nullptr && Field.Array->ElementField.Size > 0)
		{
			std::vector<char>* ArrayData = (std::vector<char>*)FieldData;
			for (size_t Offset = 0; Offset + Field.Array->ElementField.Size <= ArrayData->size(); Offset += Field.Array->ElementField.Size)
				ForgetThingReferencesInField(ArrayData->data() + Offset, Field.Array->ElementField, Gone);
		}
	}

	void EngineWorld::RemoveLevel(HLevel& Level)
	{
		PROFILE_SCOPE("Remove level", Loading);
		PROFILE_TEXT("%zu things", Level.ThingIds.size());

		std::unordered_set<const AThing*> Gone;
		const auto Collect = [&Gone](const auto& Self, const AThing* Thing) -> void
		{
			Gone.insert(Thing);
			for (const AThing* Child : Thing->Children)
				Self(Self, Child);
		};
		for (HStableThingId Id : Level.ThingIds)
		{
			if (AllThings.IsValid(Id))
				Collect(Collect, *AllThings.Get(Id));
		}

		for (AThing* Thing : AllThings)
		{
			const Reflection::Struct* Type = Thing->GetTypeVirtual();
			if (!Type->bHasThingRefs || Gone.contains(Thing))
				continue;
			for (const Reflection::Field& Field : Type->Fields)
				ForgetThingReferencesInField((char*)Thing + Field.Offset, Field, Gone);
		}

		for (HStableThingId Id : Level.ThingIds)
			DeleteThing(Id); // unless it went with another
		Level.ThingIds.clear();
		Level.Things.clear();
	}

	void EngineWorld::SetLevelPhysics(HLevel& Level, bool bEnabled)
	{
		PROFILE_SCOPE("Set level physics", Loading);
		if (Level.bPhysics == bEnabled)
			return;
		Level.bPhysics = bEnabled;

		for (HStableThingId Id : Level.ThingIds)
		{
			if (AllThings.IsValid(Id))
				(*AllThings.Get(Id))->SetPhysicsEnabled(bEnabled);
		}
	}

	void EngineWorld::RefreshThingReferences()
	{
		for (AThing* Thing : AllThings)
		{
			if (!Thing->GetTypeVirtual()->bHasThingRefs)
				continue;

			const bool bPrefabOwned = Thing->bTransientThing || Reflection::Cast<ALevelThing>(Thing) != nullptr;
			if (bPrefabOwned)
				continue;

			for (const Reflection::Field& Field : Thing->GetTypeVirtual()->Fields)
			{
				RebindThingReferencesInField(this, Thing, (char*)Thing + Field.Offset, Field);
			}
		}
	}

	static void RemapCopiedThingReferencesInField(char* FieldData, const Reflection::Field& Field, const std::unordered_map<u64, u64>& GuidRemap)
	{
		if (Field.Type == Reflection::FieldType::ThingRef)
		{
			HRuntimeThingRef* Ref = (HRuntimeThingRef*)FieldData;
			const auto Found = GuidRemap.find((u64)Ref->Guid);
			if (Found != GuidRemap.end())
			{
				Ref->Guid = Found->second;
				Ref->Thing = nullptr;
			}
			return;
		}

		if (Field.Type == Reflection::FieldType::Struct && Field.Struct != nullptr && !Field.Struct->IsNativeBinary)
		{
			for (const Reflection::Field& StructField : Field.Struct->Fields)
			{
				RemapCopiedThingReferencesInField(FieldData + StructField.Offset, StructField, GuidRemap);
			}
			return;
		}

		if (Field.Type == Reflection::FieldType::Array && Field.Array != nullptr)
		{
			std::vector<char>* ArrayData = (std::vector<char>*)FieldData;
			const int ElementSize = Field.Array->ElementField.Size;
			if (ElementSize <= 0)
				return;

			for (size_t Offset = 0; Offset + ElementSize <= ArrayData->size(); Offset += ElementSize)
			{
				RemapCopiedThingReferencesInField(ArrayData->data() + Offset, Field.Array->ElementField, GuidRemap);
			}
		}
	}

	AThing* EngineWorld::DeserialiseThingCopy(const std::string& Text, HGuid NewGuid, const std::unordered_map<u64, u64>& GuidRemap)
	{
		nlohmann::json Json;
		if (!ParseThingJson(Text, Json))
			return nullptr;

		// Before the prefab instance is rebuilt: its children's GUIDs derive from its own.
		Json["1_Guid"] = (u64)NewGuid;
		AThing* Copy = DeserialiseThingJson(this, Json);
		if (Copy == nullptr)
			return nullptr;

		for (const Reflection::Field& Field : Copy->GetTypeVirtual()->Fields)
		{
			RemapCopiedThingReferencesInField((char*)Copy + Field.Offset, Field, GuidRemap);
		}
		return Copy;
	}

	static void RemapPrefabThingReferencesInField(char* FieldData, const Reflection::Field& Field, const std::unordered_map<u64, AThing*>& GuidRemap)
	{
		if (Field.Type == Reflection::FieldType::ThingRef)
		{
			HRuntimeThingRef* Ref = (HRuntimeThingRef*)FieldData;
			auto It = GuidRemap.find((u64)Ref->Guid);
			if (It != GuidRemap.end())
			{
				Ref->Thing = It->second;
			}
			return;
		}

		if (Field.Type == Reflection::FieldType::Struct && Field.Struct != nullptr && !Field.Struct->IsNativeBinary)
		{
			for (const Reflection::Field& StructField : Field.Struct->Fields)
			{
				RemapPrefabThingReferencesInField(FieldData + StructField.Offset, StructField, GuidRemap);
			}
			return;
		}

		if (Field.Type == Reflection::FieldType::Array && Field.Array != nullptr)
		{
			std::vector<char>* ArrayData = (std::vector<char>*)FieldData;
			const Reflection::Field& ElementField = Field.Array->ElementField;
			const int ElementSize = ElementField.Size;
			if (ElementSize <= 0)
				return;

			const size_t ElementCount = ArrayData->size() / ElementSize;
			for (size_t ElementIndex = 0; ElementIndex < ElementCount; ElementIndex++)
			{
				char* ElementData = ArrayData->data() + ElementIndex * ElementSize;
				RemapPrefabThingReferencesInField(ElementData + ElementField.Offset, ElementField, GuidRemap);
			}
		}
	}

	static void RemapPrefabThingReferences(AThing* Thing, const std::unordered_map<u64, AThing*>& GuidRemap)
	{
		if (!Thing->GetTypeVirtual()->bHasThingRefs)
			return;

		for (const Reflection::Field& Field : Thing->GetTypeVirtual()->Fields)
		{
			RemapPrefabThingReferencesInField((char*)Thing + Field.Offset, Field, GuidRemap);
		}
	}

	AssetRef<Mesh2> EngineWorld::LoadMesh(const Model& MeshModel, const std::string& AssetName)
	{
		const SubModel& SModel = MeshModel.GetSubModel(0);

		std::vector<CPUMeshResource> Primitives;
		CPUMeshResource& CPUMesh = Primitives.emplace_back();

		{
			for (int i = 0; i < (int)SModel.VerticesCount; i++)
			{
				CPUMesh.Vertices.push_back(SModel.Positions[i]);
				CPUMesh.Normals.push_back(SModel.Normals[i]);
				CPUMesh.UV1.push_back(SModel.UVs[i]);
				//CPUMesh.Tangents.push_back(Vector4(SModel.Tangents[i], 1));
			}

			for (int i = 0; i < (int)SModel.IndicesCount; i++)
			{
				CPUMesh.Indices.push_back(SModel.Indices[i]);
			}
		}

		return LoadMesh(Primitives, AssetName);
	}

	AssetRef<Mesh2> EngineWorld::LoadMesh(std::span<CPUMeshResource> MeshPrimitives, const std::string& AssetName)
	{
		Mesh2* pMesh = new Mesh2();
		Mesh2& Mesh = *pMesh;
		Mesh.DefaultCollisionSettings.Shape.Type = ECollisionShape::TriMesh;

		for (int PrimitiveIndex = 0; PrimitiveIndex < (int)MeshPrimitives.size(); PrimitiveIndex++)
		{
			MeshPrimitive& Prim = Mesh.Primitives.emplace_back();
			Prim.Name = "Primitive " + std::to_string(PrimitiveIndex);
			Prim.CPU = MeshPrimitives[PrimitiveIndex];
		}

		BuildMeshRuntimeResources(pMesh, AssetName);

		return AssetSystem::Get().RegisterAssetRef<Mesh2>(pMesh, AssetName);
	}

	void EngineWorld::DestroyMeshRuntimeResources(Mesh2* MeshAsset)
	{
		if (MeshAsset == nullptr)
			return;

		for (MeshPrimitive& Primitive : MeshAsset->Primitives)
		{
			Device->Resources->RemoveMesh(Primitive.GPU);
		}
	}

	void EngineWorld::BuildMeshRuntimeResources(Mesh2* MeshAsset, const std::string& AssetDebugName)
	{
		PROFILE_SCOPE("Create mesh resources", Loading);
		PROFILE_TEXT("%s", AssetDebugName.c_str());
		if (MeshAsset == nullptr)
			return;

		DestroyMeshRuntimeResources(MeshAsset);
		PrepareMeshRuntimeData(*MeshAsset);
		UploadMeshRuntimeResources(MeshAsset, AssetDebugName);
	}

	void EngineWorld::UploadMeshRuntimeResources(Mesh2* MeshAsset, const std::string& AssetDebugName)
	{
		for (MeshPrimitive& Primitive : MeshAsset->Primitives)
		{
			if (!Primitive.GPU.HasBounds)
				continue; // empty

			GPUResources& Resources = *Device->Resources;
			if (!Resources.HasGeometryPool())
				Resources.CreateGeometryPool(u64(GCurrentProject ? GCurrentProject->Rendering.GeometryPoolMB : EngineProject::HRenderingSettings{}.GeometryPoolMB) << 20);
			Resources.AddMesh(Primitive.GPU, Primitive, MeshAsset->ImportSettings, AssetDebugName);
		}
	}

	void EngineWorld::RefreshMaterial(Material* MaterialAsset)
	{
		if (MaterialAsset == nullptr)
			return;

		Device->Resources->UpdateMaterial(MaterialAsset->GPU, *MaterialAsset);
	}

	HWorldIntersectionResult EngineWorld::CastRayClosestHit(const Geometry::Ray& Ray, float Distance, int CollisionMask)
	{
		return CastRayClosestHit(Ray.Origin, Ray.Origin + Ray.Direction*Distance, CollisionMask);
	}

	// Ray callbacks that find bodies by their layers only. Bullet's own test also asks the body's
	// mask to take the ray, so a body that blocks queries without colliding wouldn't be found.
	struct HLayerClosestRayCallback : public btCollisionWorld::ClosestRayResultCallback
	{
		u32 Layers;
		HLayerClosestRayCallback(const btVector3& From, const btVector3& To, u32 InLayers) : ClosestRayResultCallback(From, To), Layers(InLayers) {}
		bool needsCollision(btBroadphaseProxy* Proxy) const override { return (u32(Proxy->m_collisionFilterGroup) & Layers) != 0; }
	};

	struct HLayerAllBodiesRayCallback : public btCollisionWorld::RayResultCallback
	{
		struct HHit
		{
			const btCollisionObject* Body;
			float     Fraction;
			btVector3 Normal;
		};

		u32 Layers;
		std::vector<HHit> Hits; // the nearest per body

		explicit HLayerAllBodiesRayCallback(u32 InLayers) : Layers(InLayers) {}
		bool needsCollision(btBroadphaseProxy* Proxy) const override { return (u32(Proxy->m_collisionFilterGroup) & Layers) != 0; }

		btScalar addSingleResult(btCollisionWorld::LocalRayResult& RayResult, bool bNormalInWorldSpace) override
		{
			const btCollisionObject* Body = RayResult.m_collisionObject;
			const btVector3 Normal = bNormalInWorldSpace ? RayResult.m_hitNormalLocal : Body->getWorldTransform().getBasis() * RayResult.m_hitNormalLocal;
			auto It = std::find_if(Hits.begin(), Hits.end(), [Body](const HHit& Hit) { return Hit.Body == Body; });
			if (It == Hits.end())
				Hits.push_back({ Body, (float)RayResult.m_hitFraction, Normal });
			else if (RayResult.m_hitFraction < It->Fraction)
				*It = { Body, (float)RayResult.m_hitFraction, Normal };

			m_collisionObject = Body;
			return m_closestHitFraction; // keep going: every hit
		}
	};

	HWorldIntersectionResult EngineWorld::CastRayClosestHit(const Vector3& From, const Vector3& To, int CollisionMask)
	{
		const auto btFrom = btVector3(From.X, From.Y, From.Z);
		const auto btTo = btVector3(To.X, To.Y, To.Z);
		HLayerClosestRayCallback Callback(btFrom, btTo, u32(CollisionMask));
		Physics.mWorld->rayTest(btFrom, btTo, Callback);
		AddProfilingCount(CountCounter_Physics_RayCasts, 1);
		AddProfilingCount(CountCounter_Physics_RayHits, Callback.hasHit() ? 1 : 0);

		const auto btN = Callback.m_hitNormalWorld;
		const auto btP = Callback.m_hitPointWorld;

		HWorldIntersectionResult Result;
		Result.bHasIntersection = Callback.hasHit();
		Result.IntersectionFraction = Callback.m_closestHitFraction;
		Result.IntersectionPoint  = Vector3(btP.x(), btP.y(), btP.z());
		Result.IntersectionNormal = Vector3(btN.x(), btN.y(), btN.z());
		Result.HitBody  = Callback.m_collisionObject;
		Result.HitThing = Callback.m_collisionObject ? (AThing*)Callback.m_collisionObject->getUserPointer() : nullptr;

		return Result;
	}

	void EngineWorld::CastRayAllHits(const Vector3& From, const Vector3& To, u32 CollisionMask, std::vector<HWorldIntersectionResult>& OutHits)
	{
		OutHits.clear();

		const auto btFrom = btVector3(From.X, From.Y, From.Z);
		const auto btTo = btVector3(To.X, To.Y, To.Z);
		HLayerAllBodiesRayCallback Callback(CollisionMask);
		Physics.mWorld->rayTest(btFrom, btTo, Callback);

		AddProfilingCount(CountCounter_Physics_RayCasts, 1);
		AddProfilingCount(CountCounter_Physics_RayHits, Callback.Hits.size());
		std::sort(Callback.Hits.begin(), Callback.Hits.end(), [](const auto& A, const auto& B) { return A.Fraction < B.Fraction; });
		for (const auto& Hit : Callback.Hits)
		{
			HWorldIntersectionResult& Result = OutHits.emplace_back();
			Result.bHasIntersection     = true;
			Result.IntersectionFraction = Hit.Fraction;
			Result.IntersectionPoint    = From + (To - From) * Hit.Fraction;
			Result.IntersectionNormal   = Vector3(Hit.Normal.x(), Hit.Normal.y(), Hit.Normal.z());
			Result.HitBody              = Hit.Body;
			Result.HitThing             = (AThing*)Hit.Body->getUserPointer();
		}
	}

	HWorldIntersectionResult EngineWorld::CastCameraRayClosestHit(const Vector2& NormalisedScreenCoordinates, float MaxDistance, int CollisionMask)
	{
		Vector2 NDC = NormalisedScreenCoordinates * 2 - 1;
		NDC.Y = -NDC.Y;

		Geometry::Ray CameraRay{
			.Origin = MainView.CameraCur.Pos,
			.Direction = MainView.CameraCur.CalcRayByNdc(NDC)
		};

		return CastRayClosestHit(CameraRay, MaxDistance, CollisionMask);
	}

	HStableThingId EngineWorld::AddThing(AThing* Thing, bool bResolveReferences, bool bCreate)
	{
		HStableThingId Id = AllThings.Add(Thing);
		ThingGuidToId[Thing->Guid] = Id;

		Thing->StableId = Id;
		Thing->Trans.Update();

		if (Thing->Name.empty())
		{
			Thing->Name = Thing->GetTypeVirtual()->Name + std::string(" ") + std::to_string(AllThings.Size());
		}

		// resolve thing references
		if (bResolveReferences)
		{
			ResolveThingThingReferences(Thing);
		}

		if (bCreate)
		{
			Thing->OnCreate();
			Thing->OnUpdateRenderState();
			TrackVolume(Thing);
		}

		return Id;
	}

	void EngineWorld::DeleteThing(HStableThingId ThingId)
	{
		if (!AllThings.IsValid(ThingId))
			return;

		AThing* Thing = *AllThings.Get(ThingId);

		Thing->OnDestroy();
		AllThings.Remove(ThingId);
		ThingGuidToId.erase(Thing->Guid);

		if (Thing->Parent)
		{
			std::vector<AThing*>& Siblings = Thing->Parent->Children;
			Siblings.erase(std::remove(Siblings.begin(), Siblings.end(), Thing), Siblings.end());
		}

		// delete all children
		while (!Thing->Children.empty())
		{
			DeleteThing(Thing->Children[0]->StableId);
		}

		UntrackVolume(Thing);

		delete Thing;
	}

	AThing* EngineWorld::FindThingByType(const Reflection::Struct* Type)
	{
		for (AThing* Thing : AllThings)
		{
			if (Thing->GetTypeVirtual() == Type)
				return Thing;
		}

		return nullptr;
	}

	void EngineWorld::BeginFrame()
	{
		PROFILE_SCOPE("World begin frame", World);
		ResetProfiling();

		TaskSystem::Get().RunMainTasks();

		MainView.CameraPrev = MainView.CameraCur;

		if (SceneGPU)
			SceneGPU->SavePreviousMeshTransforms();

		MainView.DebugRender.Clear();
	}

	void EngineWorld::Update(float DeltaTime)
	{
		PROFILE_SCOPE("World update", World);
		GlobalTime += DeltaTime;
		FrameDeltaTime = DeltaTime;
		if (SceneGPU)
		{
			SceneGPU->Time = GlobalTime;
			SceneGPU->WindTravel += SceneGPU->Wind.Direction * (SceneGPU->Wind.Speed * DeltaTime);
		}

		for (size_t i = 0; i < AllThings.Size(); i++)
		{
			AThing* Thing = AllThings[i];
			if (Thing->bNeedsTicking)
			{
				PROFILE_SCOPE_DYNAMIC(Thing->GetTypeVirtual()->Name, EProfileColour::World);
				Thing->OnTick(DeltaTime);
			}
		}

		Physics.Step(DeltaTime, 48);

		UpdateTransforms();

		UpdateViewEffects();
	}

	void EngineWorld::TrackVolume(AThing* Thing)
	{
		if (AEffectVolume* Volume = Reflection::Cast<AEffectVolume>(Thing))
			EffectVolumes.push_back(Volume);
		if (AReverbVolume* Volume = Reflection::Cast<AReverbVolume>(Thing))
			ReverbVolumes.push_back(Volume);
	}

	void EngineWorld::UntrackVolume(AThing* Thing)
	{
		std::erase(EffectVolumes, Thing);
		std::erase(ReverbVolumes, Thing);
	}

	// The reverb volumes blended at Point: no reverb, then each in order of priority over what is
	// below it, by how far into it the point is.
	HAudioReverbSettings EngineWorld::ComputeListenerReverb(const Vector3& Point)
	{
		std::stable_sort(ReverbVolumes.begin(), ReverbVolumes.end(), [](const AReverbVolume* A, const AReverbVolume* B) { return A->Priority < B->Priority; });

		HAudioReverbSettings Reverb = {};
		Reverb.Level = 0.0f;
		bool bFirst = true;
		for (AReverbVolume* Volume : ReverbVolumes)
		{
			const float Factor = Volume->ComputeBlendFactor(Point);
			if (Factor <= 0.0f)
				continue;

			// Into nothing, only the level blends: the room's character is the first volume's
			if (bFirst)
			{
				const float Level = Volume->Reverb.Level * Factor;
				Reverb = Volume->Reverb;
				Reverb.Level = Level;
				bFirst = false;
				continue;
			}
			Reverb.BlendWith(Volume->Reverb, Factor);
		}
		return Reverb;
	}

	const AReverbVolume* EngineWorld::FindReverbVolumeAt(const Vector3& Point, bool bBoundedOnly) const
	{
		const AReverbVolume* Found = nullptr;
		for (const AReverbVolume* Volume : ReverbVolumes)
		{
			if (Volume->bInfiniteExtent && bBoundedOnly)
				continue;
			if ((Volume->bInfiniteExtent || Volume->ContainsPoint(Point)) && (Found == nullptr || Volume->Priority > Found->Priority))
				Found = Volume;
		}
		return Found;
	}

	void EngineWorld::UpdateViewEffects()
	{
		PROFILE_SCOPE("Update view effects", World);
		// update effects volumes
		HEffectsSettings EffectsSettings = {};
		{
			// sort effect volumes by priority
			std::sort(EffectVolumes.begin(), EffectVolumes.end(), [](const AEffectVolume* A, const AEffectVolume* B) {
				return A->Priority < B->Priority;
			});

			// blend effect volumes
			Vector3 EffectBlendPoint = MainView.CameraCur.Pos;
			for (AEffectVolume* Volume : EffectVolumes)
			{
				float BlendFactor = Volume->ComputeBlendFactor(EffectBlendPoint);

				if (BlendFactor > 0.0f)
				{
					EffectsSettings.BlendWith(Volume->EffectsSettings, BlendFactor);
				}
			}
		}

		SceneGPU->Sky = EffectsSettings.Sky;
		SceneGPU->VolumetricFog = EffectsSettings.VolumetricFog;
		MainView.EffectsSettings = EffectsSettings;
		MainView.UI = &UI;
	}

	void EngineWorld::UpdateTransforms()
	{
		PROFILE_CPU(CpuCounter_SceneTransformUpdate, World);
	}

	void EngineWorld::PostUpdate()
	{
		PROFILE_SCOPE("World post update", World);
		for (AThing* Thing : AllThings)
		{
			if (Thing->bNeedsPostPhysicsTicking)
			{
				PROFILE_SCOPE_DYNAMIC(Thing->GetTypeVirtual()->Name, EProfileColour::World);
				Thing->OnPostPhysics();
			}
		}

		UpdateRenderStates();
	}

	void EngineWorld::UpdateRenderStates()
	{
		PROFILE_SCOPE("Update render states", World);
		for (AThing* Thing : AllThings)
		{
			if (Thing->bRenderStateDirty)
			{
				Thing->Trans.Update();
				Thing->OnUpdateRenderState();
				Thing->bRenderStateDirty = false;
			}
		}
	}

	void EngineWorld::EndFrame()
	{
		PROFILE_SCOPE("World end frame", World);
		UpdateLoading();

		// After the frame's rendering is submitted: uploads land before the next frame's work
		if (Device && Device->Streaming)
			Device->Streaming->Update();

		HAudioListener Listener;
		Listener.Position = MainView.CameraCur.Pos;
		Listener.Forward  = MainView.CameraCur.Direction();
		Listener.Up       = MainView.CameraCur.Up();
		Audio.SetListener(Listener);
		Audio.SetReverb(ComputeListenerReverb(Listener.Position));
		AudioOcclusionPass.Update(*this, Listener.Position, FrameDeltaTime);
		Audio.Update(FrameDeltaTime);
		FrameDeltaTime = 0.0f; // a frame without an Update (paused, editing) moves nothing
	}

	void EngineWorld::FreeResources()
	{
		SceneGPU = nullptr;
	}

}


// Things implementation
namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Thing folders

	static std::string_view TrimThingSegment(std::string_view Segment)
	{
		while (!Segment.empty() && isspace((unsigned char)Segment.front()))
			Segment.remove_prefix(1);
		while (!Segment.empty() && isspace((unsigned char)Segment.back()))
			Segment.remove_suffix(1);
		return Segment;
	}

	// Calls Fn for each non-empty trimmed segment.
	template <typename TFn>
	static void ForEachThingSegment(std::string_view Path, TFn&& Fn)
	{
		size_t Start = 0;
		while (Start <= Path.size())
		{
			size_t End = Path.find('/', Start);
			if (End == std::string_view::npos)
				End = Path.size();
			const std::string_view Segment = TrimThingSegment(Path.substr(Start, End - Start));
			if (!Segment.empty())
				Fn(Segment);
			Start = End + 1;
		}
	}

	std::string NormaliseThingPath(std::string_view Path)
	{
		std::string Result;
		ForEachThingSegment(Path, [&Result](std::string_view Segment)
		{
			if (!Result.empty())
				Result += '/';
			Result += Segment;
		});
		return Result;
	}

	std::string GetThingFolder(std::string_view Name)
	{
		const size_t Slash = Name.rfind('/');
		return Slash == std::string_view::npos ? std::string() : NormaliseThingPath(Name.substr(0, Slash));
	}

	std::string GetThingShortName(std::string_view Name)
	{
		const size_t Slash = Name.rfind('/');
		return std::string(TrimThingSegment(Slash == std::string_view::npos ? Name : Name.substr(Slash + 1)));
	}

	std::string JoinThingPath(std::string_view Folder, std::string_view ShortName)
	{
		if (Folder.empty())
			return std::string(ShortName);
		return std::string(Folder) + "/" + std::string(ShortName);
	}

	bool IsThingPathInFolder(std::string_view Path, std::string_view Folder)
	{
		if (Folder.empty())
			return true;
		return Path.size() >= Folder.size() && Path.compare(0, Folder.size(), Folder) == 0
			&& (Path.size() == Folder.size() || Path[Folder.size()] == '/');
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Things

	bool AThing::IsOwnedByNestedLevel() const
	{
		for (const AThing* ParentThing = Parent; ParentThing != nullptr; ParentThing = ParentThing->Parent)
		{
			if (Reflection::Cast<ALevelThing>(const_cast<AThing*>(ParentThing)))
				return true;
		}

		return false;
	}

	bool AThing::IsChildOf(const AThing* Ancestor) const
	{
		for (const AThing* Above = Parent; Above != nullptr; Above = Above->Parent)
		{
			if (Above == Ancestor)
				return true;
		}
		return false;
	}

	bool EngineWorld::SetThingParent(AThing* Thing, AThing* NewParent, bool bKeepWorldTransform)
	{
		if (Thing == nullptr)
			return false;
		if (NewParent == Thing || (NewParent != nullptr && NewParent->IsChildOf(Thing)))
		{
			Log::Error("Cannot attach %s to %s: it would be its own parent", Thing->Name.c_str(), NewParent->Name.c_str());
			return false;
		}
		if (NewParent != nullptr && NewParent->World != Thing->World)
		{
			Log::Error("Cannot attach %s to %s: they are in different worlds", Thing->Name.c_str(), NewParent->Name.c_str());
			return false;
		}
		if (Thing->Parent == NewParent)
			return true;

		const Transform WorldTransform = Thing->GetWorldTransform();

		if (Thing->Parent != nullptr)
		{
			std::vector<AThing*>& Siblings = Thing->Parent->Children;
			Siblings.erase(std::remove(Siblings.begin(), Siblings.end(), Thing), Siblings.end());
		}
		Thing->Parent = NewParent;
		if (NewParent != nullptr)
			NewParent->Children.push_back(Thing);

		if (bKeepWorldTransform)
			Thing->SetWorldTransform(WorldTransform);
		Thing->MarkTransformDirty();
		Thing->bRenderStateDirty = true;
		return true;
	}

	void AThing::OnLoad()
	{
		World->Assets.ResolveStructAssetReferences(GetTypeVirtual(), this);
	}

	void AThing::OnOffset(const Vector3& Offset)
	{
		if (Parent == nullptr)
		{
			Trans.Position += Offset;
			MarkTransformDirty();
		}
	}

	void AThing::OnCreate()
	{
		if (!bPrepared)
			OnPrepareAsync();
		bPrepared = false;
		Trans.Update();
	}

	void AThing::OnUpdateRenderState()
	{
		Trans.Update();

		// hierarchy
		if (Parent)
		{
			const Transform& ParentWorld = Parent->GetWorldTransform();
			TransGlobal.SetFromMatrix(ParentWorld.GetMatrix() * Trans.GetMatrix());
		}
		else
		{
			TransGlobal = Trans;
		}

		bTransformDirty = false;

		for (auto& Child : Children)
		{
			Child->OnUpdateRenderState();
		}
	}

	void AThing::OnUiPropertyChange()
	{
		bRenderStateDirty = true;
		AssetSystem::Get().ResolveStructAssetReferences(GetTypeVirtual(), this);
	}

	void AThing::SetWorldTransform(const Transform& WorldTransform)
	{
		if (Parent)
		{
			const Transform& ParentWorldTransform = Parent->GetWorldTransform();
			Trans.SetFromMatrix(ParentWorldTransform.GetWorldToLocalMatrix() * WorldTransform.GetMatrix());
		}
		else
		{
			Trans = WorldTransform;
		}
		MarkTransformDirty();
		bRenderStateDirty = true;
	}

	const Transform& AThing::GetWorldTransform()
	{
		UpdateWorldTransform();
		return TransGlobal;
	}

	void AThing::MarkTransformDirty()
	{
		// All the way down: a thing can be dirty with clean children when bTransformDirty was set directly.
		bTransformDirty = true;
		for (AThing* Child : Children)
		{
			Child->MarkTransformDirty();
		}
	}

	void AThing::UpdateWorldTransform()
	{
		if (bTransformDirty)
		{
			Trans.Update();

			if (Parent)
			{
				const Transform& parentWorld = Parent->GetWorldTransform();
				TransGlobal.SetFromMatrix(parentWorld.GetMatrix() * Trans.GetMatrix());
			}
			else
			{
				TransGlobal = Trans;
			}

			bTransformDirty = false;
		}
	}

	bool AVolume::ContainsPoint(const Vector3& Point) const
	{
		const Transform& WorldTransform = const_cast<AVolume*>(this)->GetWorldTransform();
		const Vector3 LocalPoint = (WorldTransform.GetWorldToLocalMatrix() * Vector4(Point, 1.0f)).XYZ();
		return fabsf(LocalPoint.X) <= 0.5f && fabsf(LocalPoint.Y) <= 0.5f && fabsf(LocalPoint.Z) <= 0.5f;
	}

	float AEffectVolume::ComputeBlendFactor(const Vector3& Point) const
	{
		return ComputeBoxBlendFactor(Point, bInfiniteExtent, BlendRadius);
	}

	float AVolume::ComputeBoxBlendFactor(const Vector3& Point, bool bInfiniteExtent, float BlendRadius) const
	{
		if (bInfiniteExtent)
			return 1.0f;

		const Transform& WorldTransform = const_cast<AVolume*>(this)->GetWorldTransform();
		Vector3 Center = WorldTransform.Position;
		Vector3 HalfSize = WorldTransform.Scale * 0.5f;
		Box B(Center - HalfSize, Center + HalfSize);

		// hard edge
		if (BlendRadius <= 0.001f)
			return ContainsPoint(Point) ? 1.0f : 0.0f;

		// soft linear falloff

		float Distance = Geometry::PointBoxDistance(Point, B);
		float SafeRadius = Math::Max(BlendRadius, 0.001f);

		if (Distance >= SafeRadius)
			return 0.0f;
		return 1.0f - (Distance / SafeRadius);
	}

	AIrradianceVolume::AIrradianceVolume()
	{
		DebugColour = Vector4(0.15f, 0.65f, 1.0f, 0.25f);
	}

	void AIrradianceVolume::OnCreate()
	{
		Super::OnCreate();

		IrradianceVolumeHandle = World->SceneGPU->AddIrradianceVolume();
		OnUpdateRenderState();
	}

	void AIrradianceVolume::OnDestroy()
	{
		World->SceneGPU->RemoveIrradianceVolume(IrradianceVolumeHandle);
		IrradianceVolumeHandle = {};

		Super::OnDestroy();
	}

	void AIrradianceVolume::OnUpdateRenderState()
	{
		Super::OnUpdateRenderState();

		ProbeCountX = Math::Max(1, ProbeCountX);
		ProbeCountY = Math::Max(1, ProbeCountY);
		ProbeCountZ = Math::Max(1, ProbeCountZ);
		RaysPerProbe = Math::Max(1, RaysPerProbe);
		Bounces = Math::Max(1, Bounces);
		NormalBias = Math::Max(0.0f, NormalBias);
		BlendDistance = Math::Max(0.0f, BlendDistance);
		Priority = Math::Max(0.0f, Priority);

		GPUIrradianceVolume* Volume = World->SceneGPU->IrradianceVolumes.Get(IrradianceVolumeHandle);
		if (Volume == nullptr)
		{
			return;
		}

		// a probe grid change invalidates the baked probe buffer
		const bool bProbeLayoutChanged =
			Volume->ProbeCountX != ProbeCountX ||
			Volume->ProbeCountY != ProbeCountY ||
			Volume->ProbeCountZ != ProbeCountZ;

		Volume->ProbeCountX = ProbeCountX;
		Volume->ProbeCountY = ProbeCountY;
		Volume->ProbeCountZ = ProbeCountZ;
		Volume->Intensity = Intensity;
		Volume->NormalBias = NormalBias;
		Volume->BlendDistance = BlendDistance;
		Volume->Priority = Priority;
		Volume->Position = TransGlobal.Position;
		Volume->Extent = TransGlobal.Scale;

		if (bProbeLayoutChanged)
		{
			World->SceneGPU->ReleaseIrradianceProbes(*Volume);
		}
	}

	void AIrradianceVolume::OnUiPropertyChange()
	{
		Super::OnUiPropertyChange();
		OnUpdateRenderState();
	}

	AReflectionCaptureBox::AReflectionCaptureBox()
	{
		DebugColour = Vector4(1.0f, 0.55f, 0.1f, 0.25f);
	}

	void AReflectionCaptureBox::OnCreate()
	{
		Super::OnCreate();

		ReflectionCaptureHandle = World->SceneGPU->AddReflectionCapture();
		OnUpdateRenderState();
	}

	void AReflectionCaptureBox::OnDestroy()
	{
		World->SceneGPU->RemoveReflectionCapture(ReflectionCaptureHandle);
		ReflectionCaptureHandle = {};

		Super::OnDestroy();
	}

	void AReflectionCaptureBox::OnUpdateRenderState()
	{
		Super::OnUpdateRenderState();

		Resolution = BakedLighting::ClampReflectionCaptureResolution(Resolution);
		SamplesPerTexel = Math::Clamp(SamplesPerTexel, 1, 4096);
		Bounces = Math::Clamp(Bounces, 1, 8);
		Intensity = Math::Max(0.0f, Intensity);
		BlendDistance = Math::Max(0.0f, BlendDistance);
		Priority = Math::Max(0.0f, Priority);

		GPUReflectionCapture* Capture = World->SceneGPU->ReflectionCaptures.Get(ReflectionCaptureHandle);
		if (Capture == nullptr)
		{
			return;
		}

		// a resolution change invalidates the baked radiance cubemap
		const bool bResolutionChanged = Capture->Resolution != Resolution;

		Capture->Resolution = Resolution;
		Capture->Intensity = Intensity;
		Capture->BlendDistance = BlendDistance;
		Capture->Priority = Priority;
		Capture->Position = TransGlobal.Position;
		Capture->Extent = TransGlobal.Scale;

		if (bResolutionChanged)
		{
			World->SceneGPU->ReleaseReflectionRadiance(*Capture);
		}
	}

	void AReflectionCaptureBox::OnUiPropertyChange()
	{
		Super::OnUiPropertyChange();
		OnUpdateRenderState();
	}

	const std::vector<std::string>& GetDecalLayerNames()
	{
		static std::vector<std::string> Names;
		Names.assign(HDecalLayers::Count, std::string());
		if (GCurrentProject != nullptr)
		{
			for (size_t i = 0; i < Names.size() && i < GCurrentProject->DecalLayers.size(); i++)
				Names[i] = GCurrentProject->DecalLayers[i];
		}
		if (Names[0].empty())
			Names[0] = "World";
		return Names;
	}

	void ADecal::OnCreate()
	{
		Super::OnCreate();

		DecalHandle = World->SceneGPU->Decals.Add(GPUDecal());
	}
	void ADecal::OnDestroy()
	{
		World->SceneGPU->Decals.Remove(DecalHandle);

		Super::OnDestroy();
	}
	void ADecal::OnUpdateRenderState()
	{
		Super::OnUpdateRenderState();

		const auto CosDegrees = [](float Degrees) { return cosf(Math::Clamp(Degrees, 0.0f, 90.0f) * 0.01745329f); };

		GPUDecal& Decal    = *World->SceneGPU->Decals.Get(DecalHandle);
		Decal.Model        = TransGlobal.GetMatrix();
		Decal.ModelInverse = TransGlobal.GetMatrix().GetInverted();
		// a reloaded material keeps its slot, so this only changes when the decal's material does
		Decal.Material     = DecalMaterial.IsValid() ? DecalMaterial->GPU : HGPUMaterial{};
		Decal.SortOrder    = SortOrder;
		Decal.Opacity      = Math::Clamp(Opacity, 0.0f, 1.0f);
		Decal.CosFadeStart = CosDegrees(FadeAngleStart);
		Decal.CosFadeEnd   = CosDegrees(Math::Max(FadeAngleEnd, FadeAngleStart + 0.1f));
		Decal.Layers       = Layers.Mask & 0xFFu;
	}

	void ALight::OnCreate()
	{
		Super::OnCreate();
		OnUpdateRenderState();
	}

	void ALight::OnUpdateRenderState()
	{
		Super::OnUpdateRenderState();

		const auto RotMat = TransGlobal.Rotation.ToMatrix();

		GPULight GL{};
		GL.Color = Vector4(Colour * Energy, 1);
		GL.Position = Vector4(TransGlobal.Position, 1);

		const Vector3 Direction = (Vector4(1, 0, 0, 0) * RotMat).XYZ().Normalized();
		const Vector3 Up        = fabsf(Direction.Y) < 0.999f ? Vector3(0, 1, 0) : Vector3(1, 0, 0);
		const Vector3 AxisX     = Vector3::Cross(Up, Direction).Normalized();
		const Vector3 AxisY     = Vector3::Cross(Direction, AxisX);
		const Vector3 EmitterX  = (Vector4(0, 1, 0, 0) * RotMat).XYZ().Normalized();

		GL.Direction = Vector4(Direction, atan2f(Vector3::Dot(EmitterX, AxisY), Vector3::Dot(EmitterX, AxisX)));
		GL.Range = Range;
		GL.SourceRadius = SourceRadius;
		GL.VolumetricIntensity = AffectVolumetricFog ? VolumetricIntensity : 0.0f;
		GL.Type = Type;

		if (Shadows)
		{
			GL.Flags = GL.Flags | ELightFlags::Shadow;
		}
		if (RayTracedShadows)
		{
			GL.Flags = GL.Flags | ELightFlags::RayTracedShadow;
		}
		if (ContactShadows)
		{
			GL.Flags = GL.Flags | ELightFlags::ContactShadow;
		}
		if (BakeMode == ELightBakeMode::Mixed)
		{
			GL.Flags = GL.Flags | ELightFlags::BakeMixed;
		}
		if (BakeMode == ELightBakeMode::Baked)
		{
			GL.Flags = GL.Flags | ELightFlags::BakeBaked;
		}
		GL.ShadowResolution   = (u32)Math::Clamp(ShadowResolution, 32, 4096);
		GL.ShadowDepthBias    = Math::Clamp(ShadowDepthBias, 0.0f, 0.1f);
		GL.ShadowNormalBias   = Math::Clamp(ShadowNormalBias, 0.0f, 10.0f);
		GL.ShadowSlopeBias    = Math::Clamp(ShadowSlopeBias, 0.0f, 16.0f);
		GL.ShadowFilterRadius = Math::Clamp(ShadowFilterRadius, 0.0f, 3.0f);
		GL.ShadowNearPlane    = Math::Clamp(ShadowNearPlane, 0.001f, 10.0f);
		GL.ShadowDistance     = Math::Clamp(ShadowDistance, 0.1f, 10000.0f);
		GL.ShadowCascadeCount = (u32)Math::Clamp(ShadowCascadeCount, 1, 4);
		GL.ShadowSplitLambda  = Math::Clamp(ShadowSplitLambda, 0.0f, 1.0f);
		GL.ShadowCascadeBlend = Math::Clamp(ShadowCascadeBlend, 0.0f, 0.5f);
		GL.ShadowConeAngle    = Math::Clamp(ShadowConeAngle, 1.0f, 175.0f);
		GL.ContactShadowLength = Math::Clamp(ContactShadowLength, 0.0f, 100.0f);

		switch (Type)
		{
		case LightType::Spot:
		{
			float inner = cosf(Math::Radians(InnerAngle));
			float outer = cosf(Math::Radians(OuterAngle));

			GL.SizeOrSpotAngles = Vector2(inner, outer);
		}
			break;
		case LightType::Rectangle:
		case LightType::Disc:
			GL.SizeOrSpotAngles = Size * 0.5f;
			if (TwoSided)
				GL.Flags = GL.Flags | ELightFlags::TwoSided;
			break;
		case LightType::Line:
			GL.SizeOrSpotAngles = Vector2(Length, 0);
			break;
		}

		if (World->SceneGPU->Lights.IsValid(LightHandle))
		{
			World->SceneGPU->UpdateLight(LightHandle, GL);
		}
		else
		{
			LightHandle = World->SceneGPU->AddLight(GL);
		}
	}

	void ALight::OnDestroy()
	{
		World->SceneGPU->RemoveLight(LightHandle);

		Super::OnDestroy();
	}

	static void DestroyMeshBody(PhysicsWorld& Physics, Rigidbody*& Body)
	{
		if (Body == nullptr)
			return;

		btCollisionShape* Shape = Body->mRigidbody->getCollisionShape();
		Physics.RemoveRigidbody(Body);
		delete Body;
		Physics::DestroyPhysicsShape(Shape);
		Body = nullptr;
	}

	static void DeleteUnusedBody(Rigidbody* Body)
	{
		if (Body == nullptr)
			return;

		btCollisionShape* Shape = Body->mRigidbody->getCollisionShape();
		delete Body;
		Physics::DestroyPhysicsShape(Shape);
	}

	AMeshInstance::HPreparedBodies::~HPreparedBodies()
	{
		DeleteUnusedBody(Body);
		DeleteUnusedBody(EditorBody);
	}

	// By the mesh's collision settings, not placed nor in the physics world yet; null for no shape. Any thread.
	Rigidbody* AMeshInstance::MakePhysicsBody()
	{
		btCollisionShape* Shape = Physics::CreatePhysicsShapeFromDesc(Mesh->DefaultCollisionSettings.Shape, Mesh.Get());
		if (Shape == nullptr)
			return nullptr;

		Rigidbody* Body = new Rigidbody(Shape);
		Body->mRigidbody->setUserPointer(this); // when collision or trace is performed, we can find this object
		Body->SetCollisionSettings(Mesh->DefaultCollisionSettings);
		return Body;
	}

	void AMeshInstance::AddPhysicsBody(Rigidbody* Body)
	{
		DestroyMeshBody(World->Physics, PhysicsBody);
		bNeedsPostPhysicsTicking = false;

		PhysicsBody = Body;
		if (PhysicsBody == nullptr)
			return;

		// placed first: bodies added at the origin would all overlap there
		PhysicsBody->SetTransform(GetWorldTransform());
		World->Physics.AddRigidbody(PhysicsBody);

		if (Mesh->DefaultCollisionSettings.MotionType == ECollisionMotionType::Dynamic)
		{
			bNeedsPostPhysicsTicking = true;
			PhysicsBody->Activate();
		}
	}

	void AMeshInstance::CreatePhysicsState()
	{
		if (!bPhysicsEnabled)
		{
			MakeBodies();
			return;
		}
		AddPhysicsBody(Mesh.Get() != nullptr ? MakePhysicsBody() : nullptr);
	}

	void AMeshInstance::SetPose(const SkeletonPose& Pose)
	{
		const Skeleton* SkeletonAsset = Mesh->Skeleton.Get();
		assert(SkeletonAsset != nullptr);
		assert(Pose.Model.size() == SkeletonAsset->Joints.size());
		assert(Pose.Model.size() == SkinMatrices.size());

		for (size_t JointIndex = 0; JointIndex < Pose.Model.size(); JointIndex++)
		{
			SkinMatrices[JointIndex] = Pose.Model[JointIndex] * SkeletonAsset->Joints[JointIndex].InverseBind;
		}

		bRenderStateDirty = true;
	}

	void AMeshInstance::SetMorphs(std::span<const float> Weights)
	{
		assert(Weights.size() == MorphWeights.size());
		MorphWeights.assign(Weights.begin(), Weights.end());
		bRenderStateDirty = true;
	}

	void AMeshInstance::SetMorphWeight(int MorphIndex, float Weight)
	{
		assert(MorphIndex >= 0 && (size_t)MorphIndex < MorphWeights.size());
		MorphWeights[MorphIndex] = Weight;
		bRenderStateDirty = true;
	}

	void AMeshInstance::OnPostPhysics()
	{
		Super::OnPostPhysics();

		if (PhysicsBody && PhysicsBody->IsDynamic())
		{
			Transform PhysicsTransform = PhysicsBody->GetTransform();
			SetWorldTransform(PhysicsTransform);
			bRenderStateDirty = true;
		}
	}

	void AMeshInstance::OnPrepareAsync()
	{
		Super::OnPrepareAsync();
		assert(World != nullptr);
		assert(Mesh.IsValid());

		for (const MeshPrimitive& Primitive : Mesh->Primitives)
			assert(Primitive.CPU.MorphTargets.size() == Mesh->Morphs.size());

		// skinning
		SkinMatrices.clear();
		if (const Skeleton* SkeletonAsset = Mesh->Skeleton.Get())
			SkinMatrices.resize(SkeletonAsset->Joints.size(), Matrix(1.0f));

		// morphs
		MorphWeights.clear();
		MorphWeights.resize(Mesh->Morphs.size());
		for (size_t MorphIndex = 0; MorphIndex < Mesh->Morphs.size(); MorphIndex++)
			MorphWeights[MorphIndex] = Mesh->Morphs[MorphIndex].DefaultWeight;

		// materials
		if (Materials.empty())
		{
			Materials.reserve(Mesh->Primitives.size());
			for (const MeshPrimitive& Primitive : Mesh->Primitives)
				Materials.push_back(Primitive.DefaultMaterial);
		}
		assert(Materials.size() == Mesh->Primitives.size());

		MakeBodies();
	}

	void AMeshInstance::MakeBodies()
	{
		const bool bGame = World->WorldType == EWorldType::Game;
		Prepared.Value = std::make_shared<HPreparedBodies>();
		Prepared.Value->Mesh = Mesh.Get();
		const bool bCollides = bGame && IsSolid();
		if (bCollides)
			Prepared.Value->Body = MakePhysicsBody();

		// editor mouse click collision proxy setup
		// TODO: don't do it if no collision - has to be set up, but now default to having trimesh collisions
		if (Prepared.Value->Body == nullptr || !bGame)
		{
			HCollisionShapeDesc EditorCollisionShape;
			EditorCollisionShape.Type = ECollisionShape::TriMesh;

			if (btCollisionShape* Shape = Physics::CreatePhysicsShapeFromDesc(EditorCollisionShape, Mesh.Get())) // null without triangles
			{
				Rigidbody* Body = new Rigidbody(Shape);
				Body->SetMotionType(ECollisionMotionType::Static);
				Body->mRigidbody->setUserPointer(this);

				// In a game world a mesh without a collision shape collides as this trimesh, by its
				// profile; in the editor it is only for picking
				HCollisionFilterBits Filter;
				if (bCollides)
					Filter = ResolveCollisionFilter(Mesh->DefaultCollisionSettings.Collision, ECollisionMotionType::Static);
				Filter.Layers |= ECollisionLayer::EditorPicking;
				Body->SetCollisionFilter(Filter);
				Prepared.Value->EditorBody = Body;
			}
		}
	}

	void AMeshInstance::OnCreate()
	{
		Super::OnCreate();

		std::shared_ptr<HPreparedBodies> Bodies = Prepared.Take();
		if (Bodies == nullptr || Bodies->Mesh != Mesh.Get())
		{
			AMeshInstance::OnPrepareAsync(); // the mesh was reloaded or changed since
			Bodies = Prepared.Take();
		}

		// a reloaded mesh has new geometry, so the instance is rebuilt. Materials need nothing:
		// a reloaded material (or texture) keeps its GPUResources slot.
		Mesh.Subscribe(this, [this](Mesh2*)
		{
			OnDestroy();
			OnCreate();
			OnUpdateRenderState();
		});

		AddToScene();

		if (bPhysicsEnabled)
			AddBodies(std::move(Bodies));
		else
			Prepared.Value = std::move(Bodies);
	}

	void AMeshInstance::AddToScene()
	{
		MaterialIds.clear();
		MaterialIds.reserve(Materials.size());
		for (AssetRef<Material>& MaterialRef : Materials)
		{
			assert(MaterialRef.IsValid());
			MaterialIds.push_back(MaterialRef->GPU);
		}

		if (World->SceneGPU->IsMeshInstanceValid(MeshInstance))
			World->SceneGPU->RemoveMeshInstance(MeshInstance);
		DrawnMesh    = GetDrawnMesh();
		MeshInstance = World->SceneGPU->AddMeshInstance(*DrawnMesh, GPUSceneMeshInstanceState{
			.Transform = GetWorldTransform().GetMatrix(),
			.Materials = MaterialIds,
			.SkinMatrices = SkinMatrices,
			.MorphWeights = MorphWeights,
			.CastShadows = ResolveCastShadows(),
			.VisibleInMainView = VisibleInMainView,
			.DecalLayers = ReceiveDecals.Mask & 0xFFu,
			.WaterFlow = GetWaterFlow(),
			.WaterExtent = GetWaterExtent(),
			.Ocean = IsOcean(),
			.WaterMap = GetWaterMap(),
		});
		if (LightmapAtlas >= 0)
		{
			World->SceneGPU->SetMeshInstanceLightmap(MeshInstance, LightmapAtlas, LightmapAtlasSize, LightmapScaleOffset);
		}
	}

	void AMeshInstance::SetPhysicsEnabled(bool bEnabled)
	{
		const bool bChanged = bPhysicsEnabled != bEnabled;
		Super::SetPhysicsEnabled(bEnabled);
		if (!bChanged || World == nullptr || !World->SceneGPU->IsMeshInstanceValid(MeshInstance))
			return; // OnCreate does it

		if (bEnabled)
		{
			if (Prepared.Value == nullptr)
				MakeBodies();
			AddBodies(Prepared.Take());
			return;
		}

		std::shared_ptr<HPreparedBodies> Bodies = std::make_shared<HPreparedBodies>();
		Bodies->Mesh       = Mesh.Get();
		Bodies->Body       = std::exchange(PhysicsBody, nullptr);
		Bodies->EditorBody = std::exchange(EditorRigidbody, nullptr);
		bNeedsPostPhysicsTicking = false;
		for (Rigidbody* Body : { Bodies->Body, Bodies->EditorBody })
		{
			if (Body == nullptr)
				continue;
			AConstraint::DestroyConstraintsOf(*World, *Body); // made again when both bodies are back
			World->Physics.RemoveRigidbody(Body);
		}
		Prepared.Value = std::move(Bodies);
	}

	void AMeshInstance::AddBodies(std::shared_ptr<HPreparedBodies> Bodies)
	{
		if (World->WorldType == EWorldType::Game)
		{
			AddPhysicsBody(std::exchange(Bodies->Body, nullptr));
		}

		if (PhysicsBody && !PhysicsBody->IsStatic()) // static ones sleep
		{
			PhysicsBody->mRigidbody->setActivationState(0);
			PhysicsBody->mRigidbody->forceActivationState(0);
		}

		if (Bodies->EditorBody != nullptr)
		{
			EditorRigidbody = std::exchange(Bodies->EditorBody, nullptr);
			EditorRigidbody->SetTransform(GetWorldTransform());
			World->Physics.AddRigidbody(EditorRigidbody);
		}
	}

	void AMeshInstance::OnUpdateRenderState()
	{
		Super::OnUpdateRenderState();

		assert(Materials.size() == Mesh->Primitives.size());
		assert(MaterialIds.size() == Materials.size());

		const Matrix MeshTransform = GetWorldTransform().GetMatrix();
		for (size_t PrimitiveIndex = 0; PrimitiveIndex < Materials.size(); PrimitiveIndex++)
			MaterialIds[PrimitiveIndex] = Materials[PrimitiveIndex]->GPU;

		World->SceneGPU->UpdateMeshInstance(MeshInstance, GPUSceneMeshInstanceState{
			.Transform = MeshTransform,
			.Materials = MaterialIds,
			.SkinMatrices = SkinMatrices,
			.MorphWeights = MorphWeights,
			.CastShadows = ResolveCastShadows(),
			.VisibleInMainView = VisibleInMainView,
			.DecalLayers = ReceiveDecals.Mask & 0xFFu,
			.WaterFlow = GetWaterFlow(),
			.WaterExtent = GetWaterExtent(),
			.Ocean = IsOcean(),
			.WaterMap = GetWaterMap(),
		});

		if (EditorRigidbody)
		{
			EditorRigidbody->SetTransform(GetWorldTransform());
		}

		if (PhysicsBody && PhysicsBody->IsKinematic())
		{
			PhysicsBody->SetTransform(GetWorldTransform());
		}
	}

	void AWater::OnLoad()
	{
		if (Mesh.Path.empty())
			Mesh = World->DefaultWaterMesh;
		Super::OnLoad();
	}

	void AWater::PickMaterials()
	{
		Materials.clear();
		for (const MeshPrimitive& Primitive : Mesh->Primitives)
			Materials.push_back(WaterMaterial.IsValid() ? WaterMaterial : Primitive.DefaultMaterial.IsValid() ? Primitive.DefaultMaterial : World->DefaultWaterMaterial);
	}

	void AWater::OnPrepareAsync()
	{
		PickMaterials();
		Super::OnPrepareAsync();
	}

	void AWater::OnUpdateRenderState()
	{
		PickMaterials();
		if (Map.Get() != nullptr)
		{
			Map.Unsubscribe(this);
			Map.Subscribe(this, [this](HWaterMap*) { bRenderStateDirty = true; }); // baked again
		}
		if (ShapedMesh.Get() != nullptr)
		{
			ShapedMesh.Unsubscribe(this);
			ShapedMesh.Subscribe(this, [this](Mesh2*) { DrawnMesh = nullptr; bRenderStateDirty = true; });
		}
		if (DrawnMesh != GetDrawnMesh())
			AddToScene();
		Super::OnUpdateRenderState();
	}

	float AWater::GetMapTexelSize() const
	{
		return Math::Clamp(MapTexelSize > 0 ? MapTexelSize : Ocean ? 2.0f : 0.5f, 0.1f, 20.0f);
	}

	float AWater::GetShapeDetail() const
	{
		return Math::Clamp(ShapeDetail, 0.001f, 1.0f);
	}

	Mesh2* AWater::GetDrawnMesh()
	{
		Mesh2* Shaped = ShapedMesh.Get();
		const bool bShaped = Shaped != nullptr && FlowSpeed != 0 && !Ocean && Shaped->Primitives.size() == Mesh->Primitives.size() &&
			IsMapInPlace() && Map->FlowSpeed != 0 && Map->Source == GetWaterSource(*Mesh.Get()) &&
			!World->WaterBake.IsPending(); // it traces the authored meshes
		return bShaped ? Shaped : Mesh.Get();
	}

	bool AWater::IsMapInPlace() const
	{
		const HWaterMap* Baked = Map.Get();
		if (Baked == nullptr)
			return false;
		const Matrix Now = TransGlobal.GetMatrix(), Then = Baked->Captured.GetMatrix();
		for (const Vector4& Axis : { Vector4(1, 0, 0, 0), Vector4(0, 1, 0, 0), Vector4(0, 0, 1, 0) })
		{
			const Vector3 Change = (Now * Axis).XYZ() - (Then * Axis).XYZ();
			if (Change.Length() > 0.001f * Math::Max((Then * Axis).XYZ().Length(), 0.01f))
				return false;
		}
		return true;
	}

	u64 AWater::GetWaterMap() const
	{
		return IsMapInPlace() ? Map.Get()->GetAddress() : 0;
	}

	u32 AWater::GetWaterExtent() const
	{
		const float Kilometres = Math::Clamp(OpenDistance * 0.001f, 0.001f, 60000.0f);
		const Float32 Open{ .f = Kilometres }, Deep{ .f = Math::Clamp(Depth, 0.05f, 10000.0f) };
		return (u32)Float32to16(Open).u | (u32)Float32to16(Deep).u << 16;
	}

	Vector3 AWind::GetDirection() const
	{
		Vector3 Direction = (Vector4(1, 0, 0, 0) * TransGlobal.Rotation.ToMatrix()).XYZ();
		Direction.Y = 0;
		return Direction.Length() > 0.001f ? Direction.Normalized() : Vector3(1, 0, 0);
	}

	AFogVolume::AFogVolume()
	{
		DebugColour = Vector4(0.75f, 0.8f, 0.9f, 0.12f);
	}

	void AFogVolume::OnCreate()
	{
		Super::OnCreate();
		FogVolumeHandle = World->SceneGPU->FogVolumes.Add(GPUFogVolume{});
	}

	void AFogVolume::OnDestroy()
	{
		World->SceneGPU->FogVolumes.Remove(FogVolumeHandle);
		Super::OnDestroy();
	}

	void AFogVolume::OnUpdateRenderState()
	{
		Super::OnUpdateRenderState();
		GPUFogVolume* Volume = World->SceneGPU->FogVolumes.Get(FogVolumeHandle);
		if (Volume == nullptr)
			return;

		Volume->Compact = GPUFogVolumeCompact{
			.WorldToLocal  = TransGlobal.GetMatrix().GetInverted(),
			.Albedo        = Colour,
			.Density       = Math::Max(Density, 0.0f),
			.Softness      = Math::Clamp(Softness, 0.0f, 1.0f),
			.NoiseAmount   = Math::Clamp(NoiseAmount, 0.0f, 1.0f),
			.NoiseSize     = Math::Max(NoiseSize, 0.05f),
			.WindAmount    = WindAmount,
			.Churn         = Math::Max(Churn, 0.0f),
			.Replace       = Math::Clamp(ReplaceOther, 0.0f, 1.0f),
			.Shape         = (u32)Shape,
			.HeightFalloff = Math::Max(HeightFalloff, 0.0f),
			.Ambient       = AmbientColour * Math::Max(Ambient, 0.0f),
			.SkyLight      = Math::Max(SkyLight, 0.0f),
		};
		Volume->WorldBounds = Box(Vector3(-0.5f), Vector3(0.5f)).CalcTransformedBox(TransGlobal.GetMatrix());
		Volume->Priority    = Priority;
	}

	void AWind::OnUpdateRenderState()
	{
		Super::OnUpdateRenderState();
		const Vector3 Direction = GetDirection();
		World->SceneGPU->Wind = HWind{ Vector2(Direction.X, Direction.Z), Math::Max(Speed, 0.0f), Math::Clamp(Gusts, 0.0f, 1.0f), Math::Max(Swell, 0.0f) };
	}

	void AWind::OnDestroy()
	{
		World->SceneGPU->Wind = HWind{};
		Super::OnDestroy();
	}

	void AMeshInstance::SetLightmapPlacement(int Atlas, int AtlasSize, const Vector4& ScaleOffset)
	{
		LightmapAtlas       = Atlas;
		LightmapAtlasSize   = Atlas >= 0 ? AtlasSize : 0;
		LightmapScaleOffset = Atlas >= 0 ? ScaleOffset : Vector4(0.0f);

		if (World != nullptr && World->SceneGPU->IsMeshInstanceValid(MeshInstance))
		{
			World->SceneGPU->SetMeshInstanceLightmap(MeshInstance, LightmapAtlas, LightmapAtlasSize, LightmapScaleOffset);
		}
	}

	void AMeshInstance::OnDestroy()
	{
		World->SceneGPU->RemoveMeshInstance(MeshInstance);
		MeshInstance = {};
		MaterialIds.clear();

		DestroyMeshBody(World->Physics, PhysicsBody);
		DestroyMeshBody(World->Physics, EditorRigidbody);

		Super::OnDestroy();
	}

	void ALevelThing::OnLoad()
	{
		Super::OnLoad();

		LevelAsset.Resolve();
	}

	void ALevelThing::SetPhysicsEnabled(bool bEnabled)
	{
		Super::SetPhysicsEnabled(bEnabled);

		// The prefab's things, by the hierarchy: the list may hold deleted ones
		const auto Apply = [bEnabled](const auto& Self, AThing* Thing) -> void
		{
			for (AThing* Child : Thing->Children)
			{
				if (!Child->bTransientThing)
					continue;
				Child->SetPhysicsEnabled(bEnabled); // a prefab in it does its own
				if (Reflection::Cast<ALevelThing>(Child) == nullptr)
					Self(Self, Child);
			}
		};
		Apply(Apply, this);
	}

	// GUID of a thing spawned from a prefab: stable across loads (baked data such as lightmaps
	// is matched by GUID) and distinct per instance, because it mixes the instance's GUID
	// with the thing's GUID inside the prefab. Nested prefabs chain: their own GUID is
	// derived before they instantiate.
	static u64 DerivePrefabThingGuid(u64 InstanceGuid, u64 SourceGuid)
	{
		u64 X = InstanceGuid ^ (SourceGuid * 0x9E3779B97F4A7C15ull + 0x632BE59BD9B4E019ull);
		X = (X ^ (X >> 30)) * 0xBF58476D1CE4E5B9ull;
		X = (X ^ (X >> 27)) * 0x94D049BB133111EBull;
		X ^= X >> 31;
		return X != 0 ? X : 1;
	}

	ALevelThing::HPreparedLevel::~HPreparedLevel()
	{
		if (Copy == nullptr)
			return;
		for (AThing* Thing : Copy->Things)
			delete Thing;
		delete Copy;
	}

	void ALevelThing::OnPrepareAsync()
	{
		Super::OnPrepareAsync();

		const HLevel* Source = LevelAsset.Get();
		if (Source == nullptr)
			return; // OnCreate tells

		Prepared.Value = std::make_shared<HPreparedLevel>();
		Prepared.Value->Source = Source;
		Prepared.Value->Copy   = new HLevel();
		std::vector<AThing*>& Things = Prepared.Value->Copy->Things;

		// deep copies of the prefab's things
		Things.resize(Source->Things.size());
		TaskSystem::Get().ParallelFor("Copy things", (u32)Things.size(), 32, [&](u32 Begin, u32 End)
		{
			for (u32 i = Begin; i < End; i++)
			{
				AThing* Thing = Source->Things[i];
				AThing* Copy  = (AThing*)Thing->GetTypeVirtual()->Instantiate(Thing);
				assert(Copy != nullptr); // things must be able to instantiate

				Copy->World = World;
				Copy->bPhysicsEnabled = bPhysicsEnabled;
				Copy->Guid  = Guid.IsValid() && Thing->Guid.IsValid() ? HGuid(DerivePrefabThingGuid((u64)Guid, (u64)Thing->Guid)) : HGuid();
				Copy->bTransientThing = true;
				Things[i] = Copy;
			}
		}, EProfileColour::Loading);

		std::unordered_map<AThing*, AThing*> HierarchyRewireMap;
		std::unordered_map<u64, AThing*> GuidRemap;
		HierarchyRewireMap.reserve(Things.size());
		GuidRemap.reserve(Things.size() + 1);
		if (Source->InstanceTemplate != nullptr && Source->InstanceTemplate->Guid.IsValid())
		{
			GuidRemap[(u64)Source->InstanceTemplate->Guid] = this;
		}
		for (size_t i = 0; i < Things.size(); i++)
		{
			HierarchyRewireMap[Source->Things[i]] = Things[i];
			if (Source->Things[i]->Guid.IsValid())
				GuidRemap[(u64)Source->Things[i]->Guid] = Things[i];
		}

		// parent-child relationship rewire; the prefab's top level goes under this thing
		for (AThing* Thing : Things)
		{
			if (Thing->Parent)
			{
				auto ParentIt = HierarchyRewireMap.find(Thing->Parent);
				Thing->Parent = ParentIt != HierarchyRewireMap.end() ? ParentIt->second : nullptr;
			}
			if (Thing->Parent == nullptr)
				Thing->Parent = this;

			for (AThing*& Child : Thing->Children)
			{
				auto ChildIt = HierarchyRewireMap.find(Child);
				Child = ChildIt != HierarchyRewireMap.end() ? ChildIt->second : nullptr;
			}

			Thing->Children.erase(std::remove(Thing->Children.begin(), Thing->Children.end(), nullptr), Thing->Children.end());
		}

		RemapPrefabThingReferences(this, GuidRemap);
		for (AThing* Thing : Things)
		{
			RemapPrefabThingReferences(Thing, GuidRemap);
		}

		EngineWorld::PrepareThings(Things);
	}

	void ALevelThing::OnCreate()
	{
		Super::OnCreate();

		if (LevelAsset.Get() == nullptr)
		{
			Log::Error("Level is null");
			return;
		}

		PreviousAssetPath = LevelAsset.Path;

		assert(LevelCopy == nullptr);

		std::shared_ptr<HPreparedLevel> Level = Prepared.Take();
		if (Level == nullptr || Level->Source != LevelAsset.Get())
		{
			ALevelThing::OnPrepareAsync(); // the prefab was reloaded or changed since
			Level = Prepared.Take();
		}
		LevelCopy = std::exchange(Level->Copy, nullptr);

		for (AThing* Thing : LevelCopy->Things)
		{
			if (Thing->Parent == this)
				Children.push_back(Thing);
		}

		// Whoever adds this thing updates its render state, and with it those of the things below
		World->AddLevelThings(LevelCopy);

		// AddLevelThings registers every copied thing before resolving references, so this
		// second pass settles root refs and any child refs that pointed forward.
		World->ResolveThingThingReferences(this);
		for (AThing* Thing : LevelCopy->Things)
		{
			World->ResolveThingThingReferences(Thing);
		}
	}

	void ALevelThing::OnDestroy()
	{
		// The prefab's things go with the instance. Things attached to it are not the prefab's: they
		// stay, so that rebuilding the instance (another prefab, an undo) keeps them; deleting the
		// instance deletes them afterwards as its children.
		std::vector<AThing*> PrefabThings;
		for (AThing* Child : Children)
		{
			if (Child->bTransientThing)
				PrefabThings.push_back(Child);
		}
		for (AThing* PrefabThing : PrefabThings)
			World->DeleteThing(PrefabThing->StableId);

		if (LevelAsset.Get() == nullptr)
		{
			Log::Error("Level is null");
			return;
		}

		assert(LevelCopy != nullptr);

		delete LevelCopy;
		LevelCopy = nullptr;

		Super::OnDestroy();
	}

	void ALevelThing::OnUiPropertyChange()
	{
		Super::OnUiPropertyChange();
		// here dependencies are resolved

		if (LevelAsset.Path == PreviousAssetPath)
			return; // same reference

		// recreate the instance
		OnDestroy();
		OnCreate();
		OnUpdateRenderState();
	}


	AParticleSystem::AParticleSystem()
	{
		bNeedsTicking = true;
	}

	void AParticleSystem::OnCreate()
	{
		Super::OnCreate();

		if (ParticleAsset)
		{
			ParticleInstance = new HParticleEmitterInstanceCPU();
			ParticleInstance->Settings = ParticleAsset;

			ParticleRenderHandle = World->SceneGPU->AddParticleSystem(ParticleInstance);
		}
	}

	void AParticleSystem::OnDestroy()
	{
		World->SceneGPU->DeleteParticleSystem(ParticleRenderHandle);

		delete ParticleInstance;
		ParticleInstance = nullptr;

		Super::OnDestroy();
	}

	void AParticleSystem::OnTick(float DeltaTime)
	{
		Super::OnTick(DeltaTime);

		if (!ParticleInstance)
			return;

		ParticleInstance->CurrentPosition = TransGlobal.Position;
		ParticleInstance->CameraPosition = World->MainView.CameraCur.Pos;

		ParticleInstance->Update(DeltaTime);

		bRenderStateDirty = true;
	}

	void AParticleSystem::OnUpdateRenderState()
	{
		Super::OnUpdateRenderState();
	}

	void AParticleSystem::OnUiPropertyChange()
	{
		Super::OnUiPropertyChange();
		// asset dependency resolved

		if (ParticleInstance && ParticleInstance->Settings.Path == ParticleAsset.Path)
			return; // same reference

		// recreate state
		OnDestroy();
		OnCreate();
	}

}

// reflection stuff
using namespace Columbus;

CREFLECT_ENUM_BEGIN(ColourSpaceMode, "")
	CREFLECT_ENUM_FIELD(ColourSpaceMode::Linear, 0)
	CREFLECT_ENUM_FIELD(ColourSpaceMode::SRGB, 1)
CREFLECT_ENUM_END()

CREFLECT_ENUM_BEGIN(CompressionMode, "")
	CREFLECT_ENUM_FIELD(CompressionMode::None, 0)
	CREFLECT_ENUM_FIELD(CompressionMode::BC1, 1)
	CREFLECT_ENUM_FIELD(CompressionMode::BC3, 2)
	CREFLECT_ENUM_FIELD(CompressionMode::BC5, 3)
	CREFLECT_ENUM_FIELD(CompressionMode::BC6H, 4)
	CREFLECT_ENUM_FIELD(CompressionMode::BC7, 5)
CREFLECT_ENUM_END()

CREFLECT_ENUM_BEGIN(MipGenMode, "")
	CREFLECT_ENUM_FIELD(MipGenMode::None, 0)
	CREFLECT_ENUM_FIELD(MipGenMode::Default, 1)
	CREFLECT_ENUM_FIELD(MipGenMode::NormalMap, 2)
CREFLECT_ENUM_END()

CREFLECT_ENUM_BEGIN(TextureAddressMode, "")
	CREFLECT_ENUM_FIELD(TextureAddressMode::Repeat, 0)
	CREFLECT_ENUM_FIELD(TextureAddressMode::MirroredRepeat, 1)
	CREFLECT_ENUM_FIELD(TextureAddressMode::ClampToEdge, 2)
CREFLECT_ENUM_END()

CREFLECT_STRUCT_BEGIN(Texture2, "")
	CREFLECT_STRUCT_FIELD(std::string, SourcePath, "Noedit")
	CREFLECT_STRUCT_FIELD(TextureImportSettings, ImportSettings, "")
	CREFLECT_STRUCT_FIELD(TextureStoredPixels, Source, "")
	CREFLECT_STRUCT_FIELD(TextureStoredPixels, Cooked, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(TextureImportSettings, "")
	CREFLECT_STRUCT_FIELD(ColourSpaceMode, ColourSpace, "")
	CREFLECT_STRUCT_FIELD(CompressionMode, Compression, "")
	CREFLECT_STRUCT_FIELD(MipGenMode, MipGen, "")
	CREFLECT_STRUCT_FIELD(TextureAddressMode, AddressMode, "")
	CREFLECT_STRUCT_FIELD(int, MaxSize, "EnterCommits")
	CREFLECT_STRUCT_FIELD(int, MinResidentSize, "EnterCommits Tooltip(Streaming: mips up to this size, in texels, are always resident; finer ones stream in when wanted. 0 = always fully resident. Needs no recook.)")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(TextureStoredPixels, "")
	CREFLECT_STRUCT_FIELD(int, Width, "Noedit")
	CREFLECT_STRUCT_FIELD(int, Height, "Noedit")
	CREFLECT_STRUCT_FIELD(int, Depth, "Noedit")
	CREFLECT_STRUCT_FIELD(int, Mips, "Noedit")
	CREFLECT_STRUCT_FIELD(std::string, Format, "Noedit")
	CREFLECT_STRUCT_FIELD(std::string, Type, "Noedit")
	CREFLECT_STRUCT_FIELD(Blob, Pixels, "Noedit")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(MeshImportSettings, "")
	CREFLECT_STRUCT_FIELD(bool, GenerateTangents, "")
	CREFLECT_STRUCT_FIELD(float, ImportScale, "")
	CREFLECT_STRUCT_FIELD(bool, BuildBLAS, "")
	CREFLECT_STRUCT_FIELD(bool, GenerateLightmapUVs, "")
	CREFLECT_STRUCT_FIELD(int, LightmapUVResolution, "")
	CREFLECT_STRUCT_FIELD(int, MaxLODs, "Min(1) Max(8) Tooltip(Levels of detail, including the source geometry; 1 for none)")
	CREFLECT_STRUCT_FIELD(float, LODReduction, "SliderMin(0.1) SliderMax(0.9) Tooltip(Each LOD keeps about this share of the previous one's triangles)")
	CREFLECT_STRUCT_FIELD(int, RayTracingLODBias, "SliderMin(0) SliderMax(4) Tooltip(Rays see the mesh this many LODs coarser: less ray tracing memory, but traced shadows and reflections of simplified geometry)")
	CREFLECT_STRUCT_FIELD(int, ShadowLODBias, "SliderMin(-2) SliderMax(4) Tooltip(Added to the LOD shadow maps pick for this mesh; positive casts coarser shadows)")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(MeshLODData, "")
	CREFLECT_STRUCT_FIELD(u32, ClusterCount, "")
	CREFLECT_STRUCT_FIELD(u32, VertexCount, "")
	CREFLECT_STRUCT_FIELD(u32, TriangleCount, "")
	CREFLECT_STRUCT_FIELD(float, Error, "")
	CREFLECT_STRUCT_FIELD(u32, Positions, "")
	CREFLECT_STRUCT_FIELD(u32, Normals, "")
	CREFLECT_STRUCT_FIELD(u32, UV1, "")
	CREFLECT_STRUCT_FIELD(u32, UV2, "")
	CREFLECT_STRUCT_FIELD(u32, Triangles, "")
	CREFLECT_STRUCT_FIELD(u32, TriangleClusters, "")
	CREFLECT_STRUCT_FIELD_ARRAY(u32, Block, "Noedit")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(MeshClusterData, "")
	CREFLECT_STRUCT_FIELD(u32, BuildVersion, "")
	CREFLECT_STRUCT_FIELD(u32, SourceVertexCount, "")
	CREFLECT_STRUCT_FIELD(u32, SourceIndexCount, "")
	CREFLECT_STRUCT_FIELD(u32, Flags, "")
	CREFLECT_STRUCT_FIELD(Vector3, PositionCentre, "")
	CREFLECT_STRUCT_FIELD(Vector3, PositionStep, "")
	CREFLECT_STRUCT_FIELD_ARRAY(MeshLODData, LODs, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(u32, SourceVertices, "Noedit")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(MeshCollisionData, "")
	CREFLECT_STRUCT_FIELD(u32, BuildVersion, "")
	CREFLECT_STRUCT_FIELD(u32, SourceVertexCount, "")
	CREFLECT_STRUCT_FIELD(u32, SourceIndexCount, "")
	CREFLECT_STRUCT_FIELD(Blob, TriMeshTree, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(Vector3, HullPoints, "Noedit")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(MeshMorph, "")
	CREFLECT_STRUCT_FIELD(std::string, Name, "")
	CREFLECT_STRUCT_FIELD(float, DefaultWeight, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(MeshMorphTarget, "")
	CREFLECT_STRUCT_FIELD_ARRAY(Vector3, PositionDeltas, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(Vector3, NormalDeltas, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(Vector3, TangentDeltas, "Noedit")
CREFLECT_STRUCT_END()

static std::string GetMeshMorphArrayLabel(const void* Object, int Index)
{
	const MeshMorph* Morph = reinterpret_cast<const MeshMorph*>(Object);
	if (Morph && !Morph->Name.empty())
		return Morph->Name;
	return "Morph " + std::to_string(Index);
}
CREFLECT_STRUCT_ARRAY_LABEL(MeshMorph, GetMeshMorphArrayLabel)

CREFLECT_STRUCT_BEGIN(CPUMeshResource, "")
	CREFLECT_STRUCT_FIELD_ARRAY(Vector3, Vertices, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(Vector3, Normals, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(Vector4, Tangents, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(Vector2, UV1, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(Vector2, UV2, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(iVector4, BoneIndices, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(Vector4, BoneWeights, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(u32, Indices, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(MeshMorphTarget, MorphTargets, "Noedit")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(MeshPrimitive, "")
	CREFLECT_STRUCT_FIELD(std::string, Name, "")
	CREFLECT_STRUCT_FIELD_ASSETREF(Material, DefaultMaterial, "")
	CREFLECT_STRUCT_FIELD(Box, BoundingBox, "Hidden")
	CREFLECT_STRUCT_FIELD(CPUMeshResource, CPU, "Hidden")
	CREFLECT_STRUCT_FIELD(MeshClusterData, Clusters, "Hidden")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(MeshSocket, "")
	CREFLECT_STRUCT_FIELD(std::string, Name, "")
	CREFLECT_STRUCT_FIELD(Transform, LocalTransform, "")
CREFLECT_STRUCT_END()

static std::string GetMeshPrimitiveArrayLabel(const void* Object, int Index)
{
	const MeshPrimitive* Primitive = reinterpret_cast<const MeshPrimitive*>(Object);
	if (Primitive && !Primitive->Name.empty())
		return Primitive->Name;
	return "Primitive " + std::to_string(Index);
}
CREFLECT_STRUCT_ARRAY_LABEL(MeshPrimitive, GetMeshPrimitiveArrayLabel)

static std::string GetMeshSocketArrayLabel(const void* Object, int Index)
{
	const MeshSocket* Socket = reinterpret_cast<const MeshSocket*>(Object);
	if (Socket && !Socket->Name.empty())
		return Socket->Name;
	return "Socket " + std::to_string(Index);
}
CREFLECT_STRUCT_ARRAY_LABEL(MeshSocket, GetMeshSocketArrayLabel)

CREFLECT_STRUCT_BEGIN(Mesh2, "")
	CREFLECT_STRUCT_FIELD(std::string, SourcePath, "Noedit")
	CREFLECT_STRUCT_FIELD_ASSETREF(Skeleton, Skeleton, "")
	CREFLECT_STRUCT_FIELD(MeshImportSettings, ImportSettings, "")
	CREFLECT_STRUCT_FIELD(HCollisionSettings, DefaultCollisionSettings, "")
	CREFLECT_STRUCT_FIELD(Box, BoundingBox, "Hidden")
	CREFLECT_STRUCT_FIELD(float, LightmapScale, "")
	CREFLECT_STRUCT_FIELD(bool, CastShadows, "")
	CREFLECT_STRUCT_FIELD(bool, FoliageGround, "Tooltip(Foliage volumes place on it: their ground capture sees only these meshes)")
	CREFLECT_STRUCT_FIELD_ARRAY(MeshSocket, Sockets, "")
	CREFLECT_STRUCT_FIELD_ARRAY(MeshMorph, Morphs, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(MeshPrimitive, Primitives, "Hidden NoArrayResize")
	CREFLECT_STRUCT_FIELD(MeshCollisionData, Collision, "Hidden")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(Material, "")
	CREFLECT_STRUCT_FIELD(Vector4, AlbedoFactor, "Colour")
	CREFLECT_STRUCT_FIELD(Vector4, EmissiveFactor, "Colour HDR")
	CREFLECT_STRUCT_FIELD(MaterialShadingMode, ShadingMode, "")
	CREFLECT_STRUCT_FIELD(float, AlphaCutoff, "SliderMin(0.0) SliderMax(1.0)")
	CREFLECT_STRUCT_FIELD_ASSETREF(Texture2, Albedo, "")
	CREFLECT_STRUCT_FIELD_ASSETREF(Texture2, Normal, "")
	CREFLECT_STRUCT_FIELD_ASSETREF(Texture2, Orm, "")
	CREFLECT_STRUCT_FIELD_ASSETREF(Texture2, Emissive, "")
	CREFLECT_STRUCT_FIELD(float, Roughness, "SliderMin(0.0) SliderMax(1.0) Tooltip(Times the green channel of Orm: 1 takes the texture as it is)")
	CREFLECT_STRUCT_FIELD(float, Metallic, "SliderMin(0.0) SliderMax(1.0) Tooltip(Times the blue channel of Orm: 1 takes the texture as it is, 0 is never metal)")
	CREFLECT_STRUCT_FIELD(float, OcclusionStrength, "SliderMin(0.0) SliderMax(1.0) Tooltip(How much the Orm red channel darkens indirect light; 0 when it holds no occlusion)")
	CREFLECT_STRUCT_FIELD(bool,  TwoSided, "Tooltip(Draw back faces too, lit with flipped normals: leaves, cloth, paper)")

	CREFLECT_STRUCT_FIELD(float,   CoatWeight,        "SliderMin(0.0) SliderMax(1.0)")
	CREFLECT_STRUCT_FIELD(float,   CoatRoughness,     "SliderMin(0.0) SliderMax(1.0)")
	CREFLECT_STRUCT_FIELD(Vector3, CoatColour,        "Colour Tooltip(Tints everything seen through the coat)")
	CREFLECT_STRUCT_FIELD_ASSETREF(Texture2, CoatNormal, "")
	CREFLECT_STRUCT_FIELD(float,   Retroreflectivity, "SliderMin(0.0) SliderMax(1.0)")

	CREFLECT_STRUCT_FIELD(float, Anisotropy,         "SliderMin(0.0) SliderMax(1.0) Tooltip(Brushed metal: stretches the highlight along the tangent)")
	CREFLECT_STRUCT_FIELD(float, AnisotropyRotation, "SliderMin(-3.14159) SliderMax(3.14159) Tooltip(Radians, rotates the brushing direction from the tangent)")
	CREFLECT_STRUCT_FIELD_ASSETREF(Texture2, AnisotropyTexture, "")

	CREFLECT_STRUCT_FIELD(float,   Transmission,       "SliderMin(0.0) SliderMax(1.0) Tooltip(Thin diffuse transmission: leaves and paper lit from behind)")
	CREFLECT_STRUCT_FIELD(Vector3, TransmissionColour, "Colour")
	CREFLECT_STRUCT_FIELD_ASSETREF(Texture2, TransmissionColourTexture, "")

	CREFLECT_STRUCT_FIELD(float, ThinFilmWeight,       "SliderMin(0.0) SliderMax(1.0) Tooltip(Thin film iridescence over the base)")
	CREFLECT_STRUCT_FIELD(float, ThinFilmIOR,          "SliderMin(1.0) SliderMax(2.5)")
	CREFLECT_STRUCT_FIELD(float, ThinFilmThicknessMin, "SliderMin(0.0) SliderMax(1500.0) Tooltip(Nanometres)")
	CREFLECT_STRUCT_FIELD(float, ThinFilmThicknessMax, "SliderMin(0.0) SliderMax(1500.0) Tooltip(Nanometres)")
	CREFLECT_STRUCT_FIELD_ASSETREF(Texture2, ThinFilmTexture, "")

	CREFLECT_STRUCT_FIELD(float, GlintWeight,    "SliderMin(0.0) SliderMax(1.0) Tooltip(Sparkling flakes in the base specular)")
	CREFLECT_STRUCT_FIELD(float, GlintDensity,   "SliderMin(5.0) SliderMax(40.0) Tooltip(Log of flakes per unit UV area)")
	CREFLECT_STRUCT_FIELD(float, GlintRoughness, "SliderMin(0.001) SliderMax(0.2) Tooltip(Spread of one flake's reflection: lower is sparser and brighter)")

	CREFLECT_STRUCT_FIELD(MaterialDecalSettings, Decal, "Tooltip(When a decal projects this material: how much of each channel replaces the surface's)")
	CREFLECT_STRUCT_FIELD(MaterialWaterSettings, Water, "ShowIf(ShadingMode=Water)")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(MaterialWaterSettings, "")
	CREFLECT_STRUCT_FIELD(Vector3, Colour,     "Colour Tooltip(Of deep water: the light it scatters back)")
	CREFLECT_STRUCT_FIELD(Vector3, Tint,       "Colour Tooltip(What is left of white light after Clarity metres of water)")
	CREFLECT_STRUCT_FIELD(float,   Clarity,    "Min(0.01) SliderMin(0.1) SliderMax(30.0) Units(m) Tooltip(How far light goes until it has the Tint: lower is murkier)")
	CREFLECT_STRUCT_FIELD(float,   Ripples,    "SliderMin(0.0) SliderMax(2.0) Tooltip(Scales the waves the wind and the flow make; 1 is open water)")
	CREFLECT_STRUCT_FIELD(float,   ShoreFade,  "Min(0.0) SliderMin(0.0) SliderMax(1.0) Units(m) Tooltip(How deep the water is where it has fully come in at the shore: more is softer, 0 is a hard edge)")
	CREFLECT_STRUCT_FIELD(float,   MaxRoughness, "Min(0.0) Max(0.45) SliderMin(0.0) SliderMax(0.45) Tooltip(How rough reflections see the roughest water, all other is scaled with it: lower is sharper and calmer, 0.45 is real. Glints stay as they are)")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(MaterialDecalSettings, "")
	CREFLECT_STRUCT_FIELD(float, Albedo,    "SliderMin(0.0) SliderMax(1.0)")
	CREFLECT_STRUCT_FIELD(float, Normal,    "SliderMin(0.0) SliderMax(1.0)")
	CREFLECT_STRUCT_FIELD(float, Roughness, "SliderMin(0.0) SliderMax(1.0)")
	CREFLECT_STRUCT_FIELD(float, Metallic,  "SliderMin(0.0) SliderMax(1.0)")
	CREFLECT_STRUCT_FIELD(float, Occlusion, "SliderMin(0.0) SliderMax(1.0)")
	CREFLECT_STRUCT_FIELD(float, Emissive,  "SliderMin(0.0) SliderMax(1.0)")
	CREFLECT_STRUCT_FIELD(float, Layers,    "SliderMin(0.0) SliderMax(1.0) Tooltip(Coat, thin film and retroreflection)")
CREFLECT_STRUCT_END()

CREFLECT_ENUM_BEGIN(MaterialShadingMode, "")
	CREFLECT_ENUM_FIELD(MaterialShadingMode::Opaque, 0)
	CREFLECT_ENUM_FIELD(MaterialShadingMode::Transparent, 1)
	CREFLECT_ENUM_FIELD(MaterialShadingMode::Refractive, 2)
	CREFLECT_ENUM_FIELD(MaterialShadingMode::Masked, 3)
	CREFLECT_ENUM_FIELD(MaterialShadingMode::Water, 4)
CREFLECT_ENUM_END()

CREFLECT_STRUCT_BEGIN(HWorldTileLayer, "")
	CREFLECT_STRUCT_FIELD(std::string, Name, "Noedit")
	CREFLECT_STRUCT_FIELD(float, TileSize, "Noedit Units(m)")
	CREFLECT_STRUCT_FIELD(float, VisibleDistance, "Min(0) SliderMin(100) SliderMax(30000) Units(m) Tooltip(Tiles this near are in the world)")
	CREFLECT_STRUCT_FIELD(float, PhysicsDistance, "Min(0) SliderMin(0) SliderMax(2000) Units(m) Tooltip(Things of tiles this near have bodies; 0: never)")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HLevel, "")
	CREFLECT_STRUCT_FIELD_ASSETREF(HLevelLightingData, LightingData, "")
	CREFLECT_STRUCT_FIELD(HLightmapSettings, Lightmaps, "")
	CREFLECT_STRUCT_FIELD_ARRAY(std::string, Folders, "Noedit")
	CREFLECT_STRUCT_FIELD_ARRAY(std::string, OpenFolders, "Noedit")
CREFLECT_STRUCT_END()

CREFLECT_ENUM_BEGIN(LightType, "")
	CREFLECT_ENUM_FIELD(LightType::Directional, 0)
	CREFLECT_ENUM_FIELD(LightType::Point, 1)
	CREFLECT_ENUM_FIELD(LightType::Spot, 2)
	CREFLECT_ENUM_FIELD(LightType::Rectangle, 3)
	CREFLECT_ENUM_FIELD(LightType::Disc, 4)
	CREFLECT_ENUM_FIELD(LightType::Line, 5)
CREFLECT_ENUM_END()

CREFLECT_ENUM_BEGIN(EShadowCastingOverride, "")
	CREFLECT_ENUM_FIELD(EShadowCastingOverride::UseMesh, 0)
	CREFLECT_ENUM_FIELD(EShadowCastingOverride::On, 1)
	CREFLECT_ENUM_FIELD(EShadowCastingOverride::Off, 2)
CREFLECT_ENUM_END()

CREFLECT_ENUM_BEGIN(ELightBakeMode, "")
	CREFLECT_ENUM_FIELD(ELightBakeMode::Realtime, 0)
	CREFLECT_ENUM_FIELD(ELightBakeMode::Mixed, 1)
	CREFLECT_ENUM_FIELD(ELightBakeMode::Baked, 2)
CREFLECT_ENUM_END()


CREFLECT_DEFINE_VIRTUAL(AThing);
CREFLECT_STRUCT_BEGIN(AThing, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(Transform, Trans, "")
	CREFLECT_STRUCT_FIELD(std::string, Name, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AVolume);
CREFLECT_STRUCT_BEGIN(AVolume, "")
CREFLECT_STRUCT_DEFINE_INSTANTIATE()
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AEffectVolume);
CREFLECT_STRUCT_BEGIN(AEffectVolume, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(bool, bInfiniteExtent, "")
	CREFLECT_STRUCT_FIELD(float, Priority, "")
	CREFLECT_STRUCT_FIELD(float, BlendWeight, "")
	CREFLECT_STRUCT_FIELD(float, BlendRadius, "")
	CREFLECT_STRUCT_FIELD(HEffectsSettings, EffectsSettings, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AReverbVolume);
CREFLECT_STRUCT_BEGIN(AReverbVolume, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(bool,  bInfiniteExtent, "Tooltip(Everywhere: a default for the level, such as outdoors, under the volumes of higher priority)")
	CREFLECT_STRUCT_FIELD(float, Priority,        "Tooltip(Higher blends over lower: a room inside a hall is higher)")
	CREFLECT_STRUCT_FIELD(float, BlendRadius,     "Min(0) Units(m) Tooltip(Fades in over this distance outside the box)")
	CREFLECT_STRUCT_FIELD(HAudioReverbSettings, Reverb, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AIrradianceVolume);
CREFLECT_STRUCT_BEGIN(AIrradianceVolume, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(int, ProbeCountX, "")
	CREFLECT_STRUCT_FIELD(int, ProbeCountY, "")
	CREFLECT_STRUCT_FIELD(int, ProbeCountZ, "")
	CREFLECT_STRUCT_FIELD(int, RaysPerProbe, "")
	CREFLECT_STRUCT_FIELD(int, Bounces, "")
	CREFLECT_STRUCT_FIELD(float, Intensity, "")
	CREFLECT_STRUCT_FIELD(float, NormalBias, "")
	CREFLECT_STRUCT_FIELD(float, BlendDistance, "")
	CREFLECT_STRUCT_FIELD(float, Priority, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AReflectionCaptureBox);
CREFLECT_STRUCT_BEGIN(AReflectionCaptureBox, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(int, Resolution, "")
	CREFLECT_STRUCT_FIELD(int, SamplesPerTexel, "")
	CREFLECT_STRUCT_FIELD(int, Bounces, "")
	CREFLECT_STRUCT_FIELD(float, Intensity, "")
	CREFLECT_STRUCT_FIELD(float, BlendDistance, "")
	CREFLECT_STRUCT_FIELD(float, Priority, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(ALight);
CREFLECT_STRUCT_BEGIN(ALight, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(LightType, Type, "")

	CREFLECT_STRUCT_FIELD(Vector3,   Colour, "Colour")
	CREFLECT_STRUCT_FIELD(float, Energy, "")
	CREFLECT_STRUCT_FIELD(float, Range, "")
	CREFLECT_STRUCT_FIELD(float, SourceRadius, "")
	CREFLECT_STRUCT_FIELD(bool, Shadows, "")
	CREFLECT_STRUCT_FIELD(ELightBakeMode, BakeMode, "")

	CREFLECT_STRUCT_FIELD(bool,  RayTracedShadows,   "")
	CREFLECT_STRUCT_FIELD(int,   ShadowResolution,   "")
	CREFLECT_STRUCT_FIELD(float, ShadowDepthBias,    "")
	CREFLECT_STRUCT_FIELD(float, ShadowNormalBias,   "")
	CREFLECT_STRUCT_FIELD(float, ShadowSlopeBias,    "")
	CREFLECT_STRUCT_FIELD(float, ShadowFilterRadius, "")
	CREFLECT_STRUCT_FIELD(float, ShadowNearPlane,    "")
	CREFLECT_STRUCT_FIELD(float, ShadowDistance,     "")
	CREFLECT_STRUCT_FIELD(int,   ShadowCascadeCount, "")
	CREFLECT_STRUCT_FIELD(float, ShadowSplitLambda,  "")
	CREFLECT_STRUCT_FIELD(float, ShadowCascadeBlend, "")
	CREFLECT_STRUCT_FIELD(float, ShadowConeAngle,    "")
	CREFLECT_STRUCT_FIELD(bool,  ContactShadows,      "")
	CREFLECT_STRUCT_FIELD(float, ContactShadowLength, "")

	CREFLECT_STRUCT_FIELD(bool, AffectVolumetricFog, "")
	CREFLECT_STRUCT_FIELD(float, VolumetricIntensity, "")

	CREFLECT_STRUCT_FIELD(float, InnerAngle, "")
	CREFLECT_STRUCT_FIELD(float, OuterAngle, "")

	CREFLECT_STRUCT_FIELD(Vector2, Size, "")
	CREFLECT_STRUCT_FIELD(bool, TwoSided, "")

	CREFLECT_STRUCT_FIELD(float, Length, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(ADecal);
CREFLECT_STRUCT_BEGIN(ADecal, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_ASSETREF(Material, DecalMaterial, "Tooltip(Projected along the decal's Y, blended by the material's decal channel strengths)");
	CREFLECT_STRUCT_FIELD(int,   SortOrder,      "Tooltip(Higher blends over lower)")
	CREFLECT_STRUCT_FIELD(float, Opacity,        "SliderMin(0.0) SliderMax(1.0)")
	CREFLECT_STRUCT_FIELD(float, FadeAngleStart, "SliderMin(0.0) SliderMax(90.0) Tooltip(Degrees between the surface and the decal's up axis where fading starts)")
	CREFLECT_STRUCT_FIELD(float, FadeAngleEnd,   "SliderMin(0.0) SliderMax(90.0) Tooltip(Degrees where the decal is gone)")
	CREFLECT_STRUCT_FIELD(HDecalLayers, Layers,  "Tooltip(The layers it projects onto: mesh instances receiving one of them get it)")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HDecalLayers, "")
	CREFLECT_STRUCT_FIELD(u32, Mask, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AMeshInstance);
CREFLECT_STRUCT_BEGIN(AMeshInstance, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_ASSETREF(Mesh2, Mesh, "");
	CREFLECT_STRUCT_FIELD(bool, Lightmapped, "")
	CREFLECT_STRUCT_FIELD(float, LightmapScale, "")
	CREFLECT_STRUCT_FIELD(EShadowCastingOverride, ShadowCasting, "")
	CREFLECT_STRUCT_FIELD(bool, VisibleInMainView, "Tooltip(Off: only the shadow it casts is seen, not the mesh; reflections and bounced light skip it too)")
	CREFLECT_STRUCT_FIELD(HDecalLayers, ReceiveDecals, "Tooltip(The decal layers it receives; none for no decals)")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AWater);
CREFLECT_STRUCT_BEGIN(AWater, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_ASSETREF(Material, WaterMaterial, "Tooltip(A material in the Water mode; none for the mesh's own, or the default water)")
	CREFLECT_STRUCT_FIELD(float, FlowSpeed, "SliderMin(0.0) SliderMax(5.0) Units(m/s) Tooltip(Along the mesh's U, which runs downstream; 0 for still water. Bake Water finds how it runs around rocks and where it foams)")
	CREFLECT_STRUCT_FIELD(bool,  Ocean,        "Tooltip(For open sea: the surface really moves, with waves metres high and whitecaps. The mesh, which has to be flat and level, only says how high the water is and how far it goes: all of the rectangle around it. The 4 nearest oceans get this)")
	CREFLECT_STRUCT_FIELD(float, OpenDistance, "Min(1.0) SliderMin(10.0) SliderMax(5000.0) Units(m) Tooltip(How far the wind blows over open water: a pond 20, a lake 500, the sea 300000. Longer makes longer, higher waves)")
	CREFLECT_STRUCT_FIELD(float, Depth,        "Min(0.05) SliderMin(0.1) SliderMax(50.0) Units(m) Tooltip(Usual depth: shallow water keeps the long waves out)")
	CREFLECT_STRUCT_FIELD(float, MapTexelSize, "Min(0) SliderMin(0.0) SliderMax(4.0) Units(m) Tooltip(Of the shore map that Bake Water makes; it reaches 200 of these out from the shore. 0: 2 for an ocean, else 0.5)")
	CREFLECT_STRUCT_FIELD(float, ShapeDetail, "Min(0.001) SliderMin(0.01) SliderMax(0.3) Units(m) Tooltip(For water with a Flow Speed: how far the mesh that Bake Water makes may be off its real shape. Larger makes fewer triangles: 0.03 for a river seen from its bank, 0.1 for one that is only seen from afar)")
	CREFLECT_STRUCT_FIELD_ASSETREF(HWaterMap, Map, "Noedit Tooltip(Written by Bake Water)")
	CREFLECT_STRUCT_FIELD_ASSETREF(Mesh2, ShapedMesh, "Noedit Tooltip(Written by Bake Water)")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AWind);
CREFLECT_STRUCT_BEGIN(AWind, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(float, Speed, "Min(0) SliderMin(0.0) SliderMax(20.0) Units(m/s) Tooltip(2 a light breeze, 5 gentle, 10 fresh, 20 a gale)")
	CREFLECT_STRUCT_FIELD(float, Gusts, "SliderMin(0.0) SliderMax(1.0) Tooltip(How far gusts take the speed up and down)")
	CREFLECT_STRUCT_FIELD(float, Swell, "Min(0) SliderMin(0.0) SliderMax(4.0) Units(m) Tooltip(Height of the long waves from far away, only on open sea: water with an OpenDistance over 20 km)")
CREFLECT_STRUCT_END()

CREFLECT_ENUM_BEGIN(EFogVolumeShape, "")
	CREFLECT_ENUM_FIELD(EFogVolumeShape::Box,    0)
	CREFLECT_ENUM_FIELD(EFogVolumeShape::Sphere, 1)
CREFLECT_ENUM_END()

CREFLECT_DEFINE_VIRTUAL(AFogVolume);
CREFLECT_STRUCT_BEGIN(AFogVolume, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(EFogVolumeShape, Shape, "")
	CREFLECT_STRUCT_FIELD(float,   Density,       "Min(0) SliderMin(0.0) SliderMax(1.0) Logarithmic Units(1/m) Tooltip(Light lost per metre: 0.02 mist, 0.1 thick, 0.5 a cloud. The level's fog has to be on, its own Density may be 0)")
	CREFLECT_STRUCT_FIELD(Vector3, Colour,        "Colour")
	CREFLECT_STRUCT_FIELD(float,   Softness,      "SliderMin(0.0) SliderMax(1.0) Tooltip(How far from its edge it fades: 1 from the middle)")
	CREFLECT_STRUCT_FIELD(float,   HeightFalloff, "Min(0) SliderMin(0.0) SliderMax(8.0) Tooltip(Thinner towards its top: e to the power of this)")
	CREFLECT_STRUCT_FIELD(float,   ReplaceOther,  "SliderMin(0.0) SliderMax(1.0) Tooltip(1: only this fog is in it, none with Density 0, for rooms and cabs. 0: added to what is there)")
	CREFLECT_STRUCT_FIELD(int,     Priority,      "Tooltip(Later ones replace earlier ones)")
	CREFLECT_STRUCT_FIELD(float,   SkyLight,      "Min(0) SliderMin(0.0) SliderMax(1.0) Tooltip(How much of the sky all fog in it sees, times the level's: 0 in a tunnel or a room. Let boxes along a bend overlap)")
	CREFLECT_STRUCT_FIELD(float,   Ambient,       "Min(0) SliderMin(0.0) SliderMax(2.0) Logarithmic Tooltip(Light from all around that all fog in it gets: the glow of a lit tunnel or a city at night)")
	CREFLECT_STRUCT_FIELD(Vector3, AmbientColour, "Colour")
	CREFLECT_STRUCT_FIELD(float,   NoiseAmount,   "SliderMin(0.0) SliderMax(1.0) Tooltip(0 even, 1 with clear gaps)")
	CREFLECT_STRUCT_FIELD(float,   NoiseSize,     "Min(0.05) SliderMin(0.2) SliderMax(50.0) Units(m) Tooltip(Across a wisp)")
	CREFLECT_STRUCT_FIELD(float,   Churn,         "Min(0) SliderMin(0.0) SliderMax(3.0) Units(m/s) Tooltip(Wisps move against each other, also without wind)")
	CREFLECT_STRUCT_FIELD(float,   WindAmount,    "SliderMin(0.0) SliderMax(1.0) Tooltip(How much of the wind blows its wisps along)")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(ALevelThing);
CREFLECT_STRUCT_BEGIN(ALevelThing, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_ASSETREF(HLevel, LevelAsset, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AParticleSystem)
CREFLECT_STRUCT_BEGIN(AParticleSystem, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_ASSETREF(HParticleEmitterSettings, ParticleAsset, "")
CREFLECT_STRUCT_END()

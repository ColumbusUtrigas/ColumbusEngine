#include "WorldTiles.h"
#include "Core/Asset.h"
#include "Profiling/Profiling.h"

#include <Lib/imgui/imgui.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <map>
#include <set>
#include <tuple>

namespace Columbus
{

	// How far out things go again, and how early they load, of the distance they show at
	static constexpr float LoadMargin    = 1.2f;
	static constexpr float UnloadMargin  = 1.3f;
	static constexpr float PhysicsMargin = 1.2f;
	static constexpr int   MaxLoading    = 8; // tiles at once

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Files

	std::filesystem::path GetWorldTilesFolder(const std::filesystem::path& LevelPath)
	{
		std::filesystem::path Folder = LevelPath;
		return Folder.replace_extension(".tiles");
	}

	bool ParseWorldTileName(const std::string& Name, int& X, int& Z, std::string& Source)
	{
		const char* const End = Name.data() + Name.size();
		const auto ReadX = std::from_chars(Name.data(), End, X);
		if (ReadX.ec != std::errc() || ReadX.ptr == End || *ReadX.ptr != '_')
			return false;
		const auto ReadZ = std::from_chars(ReadX.ptr + 1, End, Z);
		if (ReadZ.ec != std::errc() || (ReadZ.ptr != End && (*ReadZ.ptr != '.' || ReadZ.ptr + 1 == End)))
			return false;
		Source = ReadZ.ptr == End ? std::string() : std::string(ReadZ.ptr + 1, End);
		return MakeWorldTileName(X, Z, Source) == Name; // one name for a tile: not 01_2 or -0_1
	}

	std::string MakeWorldTileName(int X, int Z, const std::string& Source)
	{
		return std::to_string(X) + "_" + std::to_string(Z) + (Source.empty() ? "" : "." + Source);
	}

	static bool IsBefore(const HWorldTileFile& A, const HWorldTileFile& B)
	{
		return std::tie(A.Layer, A.X, A.Z, A.Source) < std::tie(B.Layer, B.X, B.Z, B.Source);
	}

	static std::vector<HWorldTileFile> FindTileFilesIn(const std::filesystem::path& Folder, const std::vector<HWorldTileLayer>& Layers, std::vector<std::filesystem::path>* OutUnknown)
	{
		std::vector<HWorldTileFile> Files;
		std::error_code Error;
		for (auto It = std::filesystem::recursive_directory_iterator(Folder, Error); !Error && It != std::filesystem::recursive_directory_iterator(); It.increment(Error))
		{
			std::error_code Ignored;
			if (!It->is_regular_file(Ignored) || It->path().extension() != ".clvl")
				continue;

			HWorldTileFile File;
			File.Path = It->path();
			File.Time = It->last_write_time(Ignored);
			const std::string LayerName = It->path().parent_path().lexically_relative(Folder).generic_string();
			const auto Layer = std::find_if(Layers.begin(), Layers.end(), [&](const HWorldTileLayer& Layer) { return Layer.Name == LayerName; });
			if (Layer == Layers.end() || !ParseWorldTileName(It->path().stem().string(), File.X, File.Z, File.Source))
			{
				if (OutUnknown != nullptr)
					OutUnknown->push_back(It->path());
				continue;
			}
			File.Layer = (int)(Layer - Layers.begin());
			Files.push_back(std::move(File));
		}
		std::sort(Files.begin(), Files.end(), IsBefore);
		return Files;
	}

	std::vector<HWorldTileFile> FindWorldTileFiles(const std::string& LevelPath, const std::vector<HWorldTileLayer>& Layers, std::vector<std::filesystem::path>* OutUnknown, const std::filesystem::path& Overlay)
	{
		std::filesystem::path Path = LevelPath;
		if (!Path.is_absolute())
			Path = std::filesystem::path(AssetSystem::Get().DataPath) / Path;

		std::vector<HWorldTileFile> Files = FindTileFilesIn(GetWorldTilesFolder(Path), Layers, OutUnknown);
		if (!Overlay.empty())
		{
			std::vector<HWorldTileFile> All = FindTileFilesIn(Overlay, Layers, nullptr);
			const size_t Count = All.size();
			for (HWorldTileFile& File : Files)
			{
				if (!std::binary_search(All.begin(), All.begin() + Count, File, IsBefore))
					All.push_back(std::move(File));
			}
			std::inplace_merge(All.begin(), All.begin() + Count, All.end(), IsBefore);
			Files = std::move(All);
		}
		return Files;
	}

	std::vector<HWorldTileLayer> GetDefaultWorldTileLayers()
	{
		return
		{
			{ "Village",   512.0f,  2000.0f,  300.0f }, // roads, buildings: what one drives on and past
			{ "Trees",     512.0f,  2000.0f,  0.0f },
			{ "Terrain",   4096.0f, 16000.0f, 300.0f },
			{ "Landmarks", 4096.0f, 30000.0f, 300.0f }, // seen from very far
		};
	}

	const char* GetWorldTileStateName(EWorldTileState State)
	{
		switch (State)
		{
		case EWorldTileState::Unloaded: return "Unloaded";
		case EWorldTileState::Loading:  return "Loading";
		case EWorldTileState::Loaded:   return "Loaded";
		case EWorldTileState::Visible:  return "Visible";
		case EWorldTileState::Active:   return "Active";
		}
		return "";
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Tiles

	std::unique_ptr<HWorldTiles> MakeWorldTiles(EngineWorld& World, const std::string& LevelPath, const HLevel& Level)
	{
		if (Level.TileLayers.empty())
			return nullptr;
		if (Level.TilesOf.empty())
			return std::make_unique<HWorldTiles>(World, LevelPath, Level.TileLayers);
		return std::make_unique<HWorldTiles>(World, Level.TilesOf, Level.TileLayers, GetWorldTilesFolder(LevelPath));
	}

	HWorldTiles::HWorldTiles(EngineWorld& InWorld, const std::string& InLevelPath, const std::vector<HWorldTileLayer>& InLayers, const std::filesystem::path& InOverlay)
		: World(InWorld), LevelPath(InLevelPath), Overlay(InOverlay), Layers(InLayers)
	{
		Refresh();
	}

	HWorldTiles::~HWorldTiles()
	{
		OnStateChange = nullptr;
		UnloadAll();
	}

	HWorldTile* HWorldTiles::FindTile(int Layer, int X, int Z) const
	{
		const auto Key = std::tie(Layer, X, Z);
		const auto It = std::lower_bound(Tiles.begin(), Tiles.end(), Key, [](const std::unique_ptr<HWorldTile>& Tile, const auto& Key)
		{
			return std::tie(Tile->Layer, Tile->X, Tile->Z) < Key;
		});
		return It != Tiles.end() && std::tie((*It)->Layer, (*It)->X, (*It)->Z) == Key ? It->get() : nullptr;
	}

	void HWorldTiles::ResetArea(HWorldTile& Tile)
	{
		const float Size = Layers[Tile.Layer].TileSize;
		Tile.MinX = Tile.X * Size;
		Tile.MinZ = Tile.Z * Size;
		Tile.MaxX = Tile.MinX + Size;
		Tile.MaxZ = Tile.MinZ + Size;
	}

	void HWorldTiles::SetLayers(const std::vector<HWorldTileLayer>& NewLayers)
	{
		for (size_t i = 0; i < Layers.size() && i < NewLayers.size(); i++)
		{
			Layers[i].VisibleDistance = NewLayers[i].VisibleDistance;
			Layers[i].PhysicsDistance = NewLayers[i].PhysicsDistance;
		}
	}

	void HWorldTiles::Refresh()
	{
		std::map<std::tuple<int, int, int>, std::vector<HWorldTileFile>> Files;
		for (HWorldTileFile& File : FindWorldTileFiles(LevelPath, Layers, nullptr, Overlay))
		{
			const auto Key = std::make_tuple(File.Layer, File.X, File.Z);
			Files[Key].push_back(std::move(File));
		}

		// Those that are as they were stay
		std::set<std::tuple<int, int, int>> Pinned;
		std::vector<std::unique_ptr<HWorldTile>> Kept;
		for (std::unique_ptr<HWorldTile>& Tile : Tiles)
		{
			const auto Found = Files.find({ Tile->Layer, Tile->X, Tile->Z });
			bool bSame = Found != Files.end() && Found->second.size() == Tile->Parts.size();
			for (size_t i = 0; bSame && i < Tile->Parts.size(); i++)
			{
				const HWorldTileFile& File = Found->second[i];
				bSame = Tile->Parts[i].Path == File.Path.string() && Tile->Parts[i].Time == File.Time;
			}
			if (bSame || Tile->bKept)
			{
				if (Found != Files.end())
					Files.erase(Found);
				Kept.push_back(std::move(Tile));
				continue;
			}
			Unload(*Tile);
			if (Tile->bPinned)
				Pinned.insert({ Tile->Layer, Tile->X, Tile->Z });
		}
		Tiles = std::move(Kept);

		for (auto& [Key, TileFiles] : Files)
		{
			auto Tile = std::make_unique<HWorldTile>();
			std::tie(Tile->Layer, Tile->X, Tile->Z) = Key;
			Tile->bPinned = Pinned.contains(Key);
			for (HWorldTileFile& File : TileFiles)
				Tile->Parts.push_back({ std::move(File.Source), File.Path.string(), File.Time });
			ResetArea(*Tile);
			Tiles.push_back(std::move(Tile));
		}
		std::sort(Tiles.begin(), Tiles.end(), [](const auto& A, const auto& B)
		{
			return std::tie(A->Layer, A->X, A->Z) < std::tie(B->Layer, B->X, B->Z);
		});
	}

	bool HWorldTiles::WantsLoad(const HWorldTile& Tile) const
	{
		return Tile.bPinned || Tile.bKept || Tile.Distance <= Layers[Tile.Layer].VisibleDistance * LoadMargin;
	}

	bool HWorldTiles::WantsVisible(const HWorldTile& Tile) const
	{
		return Tile.bPinned || Tile.bKept || Tile.Distance <= Layers[Tile.Layer].VisibleDistance;
	}

	bool HWorldTiles::WantsUnload(const HWorldTile& Tile) const
	{
		return !Tile.bPinned && !Tile.bKept && Tile.Distance > Layers[Tile.Layer].VisibleDistance * UnloadMargin;
	}

	bool HWorldTiles::WantsPhysics(const HWorldTile& Tile) const
	{
		const float Distance = Layers[Tile.Layer].PhysicsDistance;
		return bAlwaysPhysics || (Distance > 0.0f && Tile.Distance <= Distance * (Tile.State == EWorldTileState::Active ? PhysicsMargin : 1.0f));
	}

	void HWorldTiles::Measure(const Vector3& InViewer)
	{
		Viewer = InViewer;
		for (std::unique_ptr<HWorldTile>& Tile : Tiles)
		{
			const float X = std::max({ Tile->MinX - Viewer.X, Viewer.X - Tile->MaxX, 0.0f });
			const float Z = std::max({ Tile->MinZ - Viewer.Z, Viewer.Z - Tile->MaxZ, 0.0f });
			Tile->Distance = std::sqrt(X * X + Z * Z);
		}
	}

	void HWorldTiles::SetState(HWorldTile& Tile, EWorldTileState State)
	{
		const EWorldTileState Before = std::exchange(Tile.State, State);
		if (OnStateChange && Before != State)
			OnStateChange(Tile, Before);
	}

	void HWorldTiles::Load(HWorldTile& Tile, EIOPriority Priority)
	{
		const HWorldTileLayer& Layer = Layers[Tile.Layer];
		Tile.bFailed = false;
		Tile.Asked = std::chrono::steady_clock::now();
		for (HWorldTile::HPart& Part : Tile.Parts)
		{
			Part.Load = World.LoadLevelAsync(Part.Path, Priority);
			Part.Load->Offset   = Vector3(Tile.X * Layer.TileSize, 0.0f, Tile.Z * Layer.TileSize);
			Part.Load->bPhysics = bAlwaysPhysics;
			Part.Load->bPart    = true;
		}
		SetState(Tile, EWorldTileState::Loading);
	}

	bool HWorldTiles::UpdateLoading(HWorldTile& Tile)
	{
		for (HWorldTile::HPart& Part : Tile.Parts)
		{
			if (Part.Load == nullptr)
				continue;
			if (Part.Load->HasFailed()) // the others still come
			{
				Part.Load = nullptr;
				Tile.bFailed = true;
				continue;
			}
			if (!Part.Load->IsReady())
				return false;
		}
		Tile.LoadMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - Tile.Asked).count();
		SetState(Tile, EWorldTileState::Loaded);
		return true;
	}

	void HWorldTiles::Add(HWorldTile& Tile)
	{
		PROFILE_SCOPE("Add tile", Loading);
		PROFILE_TEXT("%s %d_%d", Layers[Tile.Layer].Name.c_str(), Tile.X, Tile.Z);
		const auto Start = std::chrono::steady_clock::now();
		Tile.Things = 0;
		Tile.Meshes = 0;
		for (HWorldTile::HPart& Part : Tile.Parts)
		{
			if (Part.Load == nullptr)
				continue;
			Part.Level.reset(World.ApplyLevel(*Part.Load));
			Part.Load = nullptr;
			if (Part.Level == nullptr)
			{
				Tile.bFailed = true;
				continue;
			}

			// Long things reach over the edge: they need their physics when the viewer is at their end
			const auto Include = [&](const auto& Self, AThing* Thing) -> void
			{
				if (const AMeshInstance* Mesh = Reflection::Cast<AMeshInstance>(Thing); Mesh != nullptr && Mesh->Mesh.IsValid())
				{
					const Box Bounds = Mesh->Mesh->BoundingBox.CalcTransformedBox(Thing->GetWorldTransform().GetMatrix());
					Tile.MinX = std::min(Tile.MinX, Bounds.Min.X);
					Tile.MinZ = std::min(Tile.MinZ, Bounds.Min.Z);
					Tile.MaxX = std::max(Tile.MaxX, Bounds.Max.X);
					Tile.MaxZ = std::max(Tile.MaxZ, Bounds.Max.Z);
					Tile.Meshes++;
				}
				if (const ALevelThing* Instance = Reflection::Cast<ALevelThing>(Thing); Instance != nullptr && Instance->LevelCopy != nullptr)
				{
					for (AThing* Child : Instance->LevelCopy->Things)
						Self(Self, Child);
				}
			};
			for (HStableThingId Id : Part.Level->ThingIds)
			{
				if (World.AllThings.IsValid(Id))
					Include(Include, *World.AllThings.Get(Id));
			}
			Tile.Things += (u32)Part.Level->ThingIds.size();
		}
		Tile.AddMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - Start).count();
		SetState(Tile, EWorldTileState::Visible);
		if (bAlwaysPhysics)
			SetState(Tile, EWorldTileState::Active);
	}

	void HWorldTiles::SetPhysics(HWorldTile& Tile, bool bEnabled)
	{
		PROFILE_SCOPE("Set tile physics", Loading);
		PROFILE_TEXT("%s %d_%d", Layers[Tile.Layer].Name.c_str(), Tile.X, Tile.Z);
		for (HWorldTile::HPart& Part : Tile.Parts)
		{
			if (Part.Level != nullptr)
				World.SetLevelPhysics(*Part.Level, bEnabled);
		}
		SetState(Tile, bEnabled ? EWorldTileState::Active : EWorldTileState::Visible);
	}

	void HWorldTiles::Unload(HWorldTile& Tile)
	{
		PROFILE_SCOPE("Unload tile", Loading);
		PROFILE_TEXT("%s %d_%d", Layers[Tile.Layer].Name.c_str(), Tile.X, Tile.Z);
		for (HWorldTile::HPart& Part : Tile.Parts)
		{
			Part.Load = nullptr;
			if (Part.Level != nullptr)
				World.RemoveLevel(*Part.Level);
			Part.Level = nullptr;
		}
		ResetArea(Tile);
		SetState(Tile, EWorldTileState::Unloaded);
	}

	void HWorldTiles::UnloadAll()
	{
		for (std::unique_ptr<HWorldTile>& Tile : Tiles)
			Unload(*Tile);
	}

	void HWorldTiles::Update(const Vector3& InViewer)
	{
		PROFILE_SCOPE("World tiles", World);
		Measure(InViewer);

		const auto Nearer = [this](const HWorldTile* A, const HWorldTile* B)
		{
			return A == nullptr || B->Distance / std::max(Layers[B->Layer].VisibleDistance, 1.0f) < A->Distance / std::max(Layers[A->Layer].VisibleDistance, 1.0f);
		};

		HWorldTile* ToAdd    = nullptr; // the nearest
		HWorldTile* ToRemove = nullptr; // the furthest
		HWorldTile* ToSwitch = nullptr; // physics, the nearest
		std::vector<HWorldTile*> ToLoad;
		int LoadingCount = 0;
		for (std::unique_ptr<HWorldTile>& Tile : Tiles)
		{
			const bool bInWorld = Tile->State >= EWorldTileState::Visible;
			if (Tile->State != EWorldTileState::Unloaded && WantsUnload(*Tile))
			{
				if (!bInWorld)
					Unload(*Tile); // costs nothing
				else if (ToRemove == nullptr || Nearer(Tile.get(), ToRemove))
					ToRemove = Tile.get();
				continue;
			}

			if (Tile->State == EWorldTileState::Loading && !UpdateLoading(*Tile))
				LoadingCount++;
			if (Tile->State == EWorldTileState::Loaded && WantsVisible(*Tile) && Nearer(ToAdd, Tile.get()))
				ToAdd = Tile.get();
			if (bInWorld && WantsPhysics(*Tile) != (Tile->State == EWorldTileState::Active) && Nearer(ToSwitch, Tile.get()))
				ToSwitch = Tile.get();
			if (Tile->State == EWorldTileState::Unloaded && WantsLoad(*Tile))
				ToLoad.push_back(Tile.get());
		}

		// Physics under the viewer matters most, then what is seen
		if (ToSwitch != nullptr)
			SetPhysics(*ToSwitch, WantsPhysics(*ToSwitch));
		else if (ToAdd != nullptr)
			Add(*ToAdd);
		else if (ToRemove != nullptr)
			Unload(*ToRemove);

		std::sort(ToLoad.begin(), ToLoad.end(), [&](const HWorldTile* A, const HWorldTile* B) { return Nearer(B, A); });
		for (size_t i = 0; i < ToLoad.size() && LoadingCount < MaxLoading; i++, LoadingCount++)
			Load(*ToLoad[i], EIOPriority::Load);
	}

	void HWorldTiles::LoadNow(const Vector3& InViewer)
	{
		PROFILE_SCOPE("Load tiles", Loading);
		Measure(InViewer);
		for (std::unique_ptr<HWorldTile>& Tile : Tiles)
		{
			if (Tile->State != EWorldTileState::Unloaded && WantsUnload(*Tile))
				Unload(*Tile);
		}
		for (std::unique_ptr<HWorldTile>& Tile : Tiles)
		{
			if (Tile->State == EWorldTileState::Unloaded && WantsVisible(*Tile))
				Load(*Tile, EIOPriority::Load);
		}
		for (std::unique_ptr<HWorldTile>& Tile : Tiles)
		{
			if ((Tile->State != EWorldTileState::Loading && Tile->State != EWorldTileState::Loaded) || !WantsVisible(*Tile))
				continue;
			Add(*Tile); // waits for what isn't ready
			Tile->LoadMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - Tile->Asked).count();
		}
		Measure(InViewer); // they may reach further than their squares
		for (std::unique_ptr<HWorldTile>& Tile : Tiles)
		{
			if (Tile->State >= EWorldTileState::Visible && WantsPhysics(*Tile) != (Tile->State == EWorldTileState::Active))
				SetPhysics(*Tile, WantsPhysics(*Tile));
		}
	}

	bool HWorldTiles::IsReady(const Vector3& InViewer) const
	{
		for (const std::unique_ptr<HWorldTile>& Tile : Tiles)
		{
			const HWorldTileLayer& Layer = Layers[Tile->Layer];
			const float X = std::max({ Tile->MinX - InViewer.X, InViewer.X - Tile->MaxX, 0.0f });
			const float Z = std::max({ Tile->MinZ - InViewer.Z, InViewer.Z - Tile->MaxZ, 0.0f });
			const float Distance = std::sqrt(X * X + Z * Z);
			if (Distance <= Layer.VisibleDistance && Tile->State < EWorldTileState::Visible)
				return false;
			if (Distance <= Layer.PhysicsDistance && Layer.PhysicsDistance > 0.0f && Tile->State != EWorldTileState::Active)
				return false;
		}
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Debug map

	void HWorldTiles::DrawDebugMap(HWorldTile** OutClicked, std::optional<Vector3>* OutGoTo)
	{
		static const ImU32 Colours[] =
		{
			IM_COL32(70, 70, 76, 255), IM_COL32(200, 150, 50, 255), IM_COL32(120, 110, 200, 255), IM_COL32(60, 120, 190, 255), IM_COL32(70, 170, 90, 255),
		};

		ImGui::PushID("WorldTiles");
		if (Layers.empty())
		{
			ImGui::TextUnformatted("The level has no tile layers");
			ImGui::PopID();
			return;
		}

		MapLayer = std::clamp(MapLayer, 0, (int)Layers.size() - 1);
		for (int i = 0; i < (int)Layers.size(); i++)
		{
			ImGui::PushID(i);
			u32 InWorld = 0, Physics = 0, Meshes = 0, Count = 0;
			for (const auto& Tile : Tiles)
			{
				if (Tile->Layer != i)
					continue;
				Count++;
				if (Tile->State >= EWorldTileState::Visible)
				{
					InWorld++;
					Meshes += Tile->Meshes;
				}
				Physics += Tile->State == EWorldTileState::Active;
			}
			if (ImGui::RadioButton(Layers[i].Name.c_str(), MapLayer == i))
				MapLayer = i;
			ImGui::SameLine(120.0f);
			ImGui::Text("%u of %u in the world, %u with physics, %u meshes", InWorld, Count, Physics, Meshes);
			ImGui::PopID();
		}
		ImGui::SliderFloat("Range", &MapRange, 500.0f, 50000.0f, "%.0f m", ImGuiSliderFlags_Logarithmic);

		const HWorldTileLayer& Layer = Layers[MapLayer];
		const ImVec2 Origin = ImGui::GetCursorScreenPos();
		const float  Size   = std::max(std::min(ImGui::GetContentRegionAvail().x, ImGui::GetContentRegionAvail().y), 160.0f);
		const float  Scale  = Size * 0.5f / MapRange; // pixels a metre
		ImGui::InvisibleButton("Map", ImVec2(Size, Size));
		const bool   bHovered = ImGui::IsItemHovered();
		const ImVec2 Mouse    = ImGui::GetMousePos();
		if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
			MapOffset -= Vector3(ImGui::GetIO().MouseDelta.x / Scale, 0.0f, ImGui::GetIO().MouseDelta.y / Scale);
		// Where the viewer is on the screen
		const ImVec2 Middle = ImVec2(Origin.x + Size * 0.5f - MapOffset.X * Scale, Origin.y + Size * 0.5f - MapOffset.Z * Scale);

		ImDrawList* Draw = ImGui::GetWindowDrawList();
		Draw->PushClipRect(Origin, ImVec2(Origin.x + Size, Origin.y + Size), true);
		Draw->AddRectFilled(Origin, ImVec2(Origin.x + Size, Origin.y + Size), IM_COL32(24, 24, 28, 255));
		HWorldTile* Hovered = nullptr;
		for (const auto& Tile : Tiles)
		{
			if (Tile->Layer != MapLayer)
				continue;
			const ImVec2 Min = ImVec2(Middle.x + (Tile->X * Layer.TileSize - Viewer.X) * Scale, Middle.y + (Tile->Z * Layer.TileSize - Viewer.Z) * Scale);
			const ImVec2 Max = ImVec2(Min.x + Layer.TileSize * Scale, Min.y + Layer.TileSize * Scale);
			Draw->AddRectFilled(Min, Max, Tile->bFailed ? IM_COL32(200, 50, 50, 255) : Colours[(int)Tile->State]);
			Draw->AddRect(Min, Max, Tile->bKept ? IM_COL32(255, 160, 60, 255) : Tile->bPinned ? IM_COL32(255, 255, 255, 255) : IM_COL32(24, 24, 28, 255));
			if (bHovered && Mouse.x >= Min.x && Mouse.x < Max.x && Mouse.y >= Min.y && Mouse.y < Max.y)
				Hovered = Tile.get();
		}
		Draw->AddCircle(Middle, Layer.VisibleDistance * Scale, IM_COL32(255, 255, 255, 120));
		if (Layer.PhysicsDistance > 0.0f)
			Draw->AddCircle(Middle, Layer.PhysicsDistance * Scale, IM_COL32(120, 255, 140, 160));
		Draw->AddCircleFilled(Middle, 3.0f, IM_COL32(255, 255, 255, 255));
		Draw->PopClipRect();

		const ImVec2 Pressed = ImGui::GetIO().MouseClickedPos[ImGuiMouseButton_Left];
		if (bHovered && ImGui::IsMouseReleased(ImGuiMouseButton_Left) && std::abs(Mouse.x - Pressed.x) + std::abs(Mouse.y - Pressed.y) < 4.0f && OutClicked != nullptr)
			*OutClicked = Hovered;
		if (bHovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && OutGoTo != nullptr)
		{
			*OutGoTo  = Vector3(Viewer.X + (Mouse.x - Middle.x) / Scale, Viewer.Y, Viewer.Z + (Mouse.y - Middle.y) / Scale);
			MapOffset = Vector3();
		}

		if (Hovered != nullptr && !ImGui::IsItemActive() && ImGui::BeginTooltip())
		{
			ImGui::Text("%s %d_%d: %s", Layer.Name.c_str(), Hovered->X, Hovered->Z, Hovered->bFailed ? "failed, see the log" : GetWorldTileStateName(Hovered->State));
			ImGui::Text("%.0f m away", Hovered->Distance);
			if (Hovered->LoadMs > 0.0f)
				ImGui::Text("%u things, %u meshes\nloaded in %.0f ms, added in %.1f ms", Hovered->Things, Hovered->Meshes, Hovered->LoadMs, Hovered->AddMs);
			for (const HWorldTile::HPart& Part : Hovered->Parts)
				ImGui::BulletText("%s", Part.Source.empty() ? "by hand" : Part.Source.c_str());
			ImGui::EndTooltip();
		}
		ImGui::PopID();
	}

}

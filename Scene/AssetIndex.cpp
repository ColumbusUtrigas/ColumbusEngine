#include "Scene/AssetIndex.h"
#include "Profiling/Profiling.h"

#include "Core/Asset.h"
#include "Core/Serialisation.h"
#include "System/File.h"
#include "Graphics/Core/Texture.h"

#include <Lib/STB/stb_image.h>
#include <Lib/STB/stb_image_resize.h>
#include <Lib/STB/stb_image_write.h>

#include <sqlite/sqlite3.h>
#include "Lib/json/single_include/nlohmann/json.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <utility>

#ifdef _WIN32
	#define WIN32_LEAN_AND_MEAN
	#define NOMINMAX
	#include <windows.h>
#endif

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Schema

	// Bump when the tables, the facts read from files or the way thumbnails are made change:
	// databases written with another version are emptied on open and rebuilt by the next scan.
	static constexpr int AssetIndexVersion = 4;

	static const char* const AssetIndexSchema = R"SQL(
		CREATE TABLE assets(
			id INTEGER PRIMARY KEY,
			path TEXT NOT NULL UNIQUE COLLATE NOCASE,
			type TEXT NOT NULL,
			size INTEGER NOT NULL,
			mtime INTEGER NOT NULL,
			error TEXT);
		CREATE TABLE facts(
			asset INTEGER NOT NULL REFERENCES assets(id) ON DELETE CASCADE,
			key TEXT NOT NULL COLLATE NOCASE,
			number REAL,
			text TEXT);
		CREATE INDEX facts_by_asset ON facts(asset);
		CREATE INDEX facts_by_number ON facts(key, number);
		CREATE TABLE dependencies(
			asset INTEGER NOT NULL REFERENCES assets(id) ON DELETE CASCADE,
			path TEXT NOT NULL COLLATE NOCASE);
		CREATE INDEX dependencies_by_asset ON dependencies(asset);
		CREATE INDEX dependencies_by_path ON dependencies(path);
		CREATE TABLE thumbnails(
			asset INTEGER PRIMARY KEY REFERENCES assets(id) ON DELETE CASCADE,
			mtime INTEGER NOT NULL,
			width INTEGER NOT NULL,
			height INTEGER NOT NULL,
			image BLOB NOT NULL);
		CREATE VIEW asset_facts AS
			SELECT a.path, a.type, f.key, f.number, f.text FROM facts f JOIN assets a ON a.id = f.asset;
		CREATE VIEW asset_dependencies AS
			SELECT a.path AS path, d.path AS uses FROM dependencies d JOIN assets a ON a.id = d.asset;
	)SQL";

	static const char* const AssetIndexDropSchema = R"SQL(
		DROP VIEW IF EXISTS asset_facts;
		DROP VIEW IF EXISTS asset_dependencies;
		DROP TABLE IF EXISTS thumbnails;
		DROP TABLE IF EXISTS dependencies;
		DROP TABLE IF EXISTS facts;
		DROP TABLE IF EXISTS assets;
	)SQL";

	// Short names for facts that have long paths, per asset type
	struct HFactAlias
	{
		const char* Type;
		const char* Alias;
		const char* Source;
		double Scale;
	};

	static const HFactAlias GFactAliases[] =
	{
		{ "Mesh2",    "Vertices",    "Primitives.CPU.Vertices",    1.0 },
		{ "Mesh2",    "Triangles",   "Primitives.CPU.Indices",     1.0 / 3.0 },
		{ "Texture2", "Width",       "Source.Width",               1.0 },
		{ "Texture2", "Height",      "Source.Height",              1.0 },
		{ "Texture2", "Compression", "ImportSettings.Compression", 1.0 },
		{ "HLevel",   "Things",      "things",                     1.0 },
	};

	static constexpr size_t MaxTextFactLength = 1024;
	static constexpr u64 MaxJsonFileSize = 256ull * 1024 * 1024;
	static constexpr size_t ScanBatchSize = 32;

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// SQLite helpers

	namespace
	{
		struct HStatement
		{
			sqlite3_stmt* Handle = nullptr;

			HStatement() = default;
			HStatement(const HStatement&) = delete;
			HStatement& operator=(const HStatement&) = delete;
			~HStatement() { sqlite3_finalize(Handle); }

			bool Prepare(sqlite3* Database, const char* Sql)
			{
				sqlite3_finalize(Handle);
				Handle = nullptr;
				return sqlite3_prepare_v2(Database, Sql, -1, &Handle, nullptr) == SQLITE_OK;
			}

			void Reset()
			{
				sqlite3_reset(Handle);
				sqlite3_clear_bindings(Handle);
			}

			void Bind(int Index, const std::string& Value) { sqlite3_bind_text(Handle, Index, Value.data(), (int)Value.size(), SQLITE_TRANSIENT); }
			void Bind(int Index, i64 Value) { sqlite3_bind_int64(Handle, Index, Value); }
			void Bind(int Index, double Value) { sqlite3_bind_double(Handle, Index, Value); }
			void BindNull(int Index) { sqlite3_bind_null(Handle, Index); }

			int Step() { return sqlite3_step(Handle); }

			std::string Text(int Column) const
			{
				const unsigned char* Value = sqlite3_column_text(Handle, Column);
				return Value ? std::string((const char*)Value, (size_t)sqlite3_column_bytes(Handle, Column)) : std::string();
			}
			i64 Int(int Column) const { return sqlite3_column_int64(Handle, Column); }
			double Real(int Column) const { return sqlite3_column_double(Handle, Column); }
			bool IsNull(int Column) const { return sqlite3_column_type(Handle, Column) == SQLITE_NULL; }
		};

		std::string ToUtf8(const std::filesystem::path& Path)
		{
			const std::u8string Text = Path.generic_u8string();
			return std::string(Text.begin(), Text.end());
		}

		std::string ToLowerAscii(std::string Value)
		{
			std::transform(Value.begin(), Value.end(), Value.begin(), [](unsigned char C) { return (char)std::tolower(C); });
			return Value;
		}

		std::string ShortTypeName(const char* Name)
		{
			const std::string_view Full = Name ? Name : "";
			const size_t Separator = Full.rfind("::");
			return std::string(Separator == std::string_view::npos ? Full : Full.substr(Separator + 2));
		}

		// DataStream opens narrow paths; asset paths are narrow too, so a file name the narrow code page
		// cannot spell cannot be an asset anyway.
		bool ToNarrowPath(const std::filesystem::path& Path, std::string& Out)
		{
#ifdef _WIN32
			const std::wstring& Wide = Path.native();
			if (Wide.empty())
				return false;
			BOOL bUsedDefaultChar = FALSE;
			const int Length = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, Wide.data(), (int)Wide.size(), nullptr, 0, nullptr, &bUsedDefaultChar);
			if (Length <= 0 || bUsedDefaultChar)
				return false;
			Out.assign((size_t)Length, '\0');
			WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, Wide.data(), (int)Wide.size(), Out.data(), Length, nullptr, nullptr);
			return true;
#else
			Out = Path.string();
			return true;
#endif
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Reading facts from files

	namespace
	{
		struct HFileDescription
		{
			std::string Type;
			std::string Error;
			std::map<std::string, HAssetIndexFact> Facts;
			std::set<std::string> Dependencies;

			void AddNumber(const std::string& Key, double Number, std::string_view Text = {})
			{
				HAssetIndexFact& Fact = Facts[Key];
				Fact.Key = Key;
				Fact.Number = Number;
				Fact.bHasNumber = true;
				if (!Text.empty())
				{
					Fact.Text = std::string(Text.substr(0, MaxTextFactLength));
					Fact.bHasText = true;
				}
			}

			void AddText(const std::string& Key, std::string_view Text)
			{
				HAssetIndexFact& Fact = Facts[Key];
				Fact.Key = Key;
				Fact.Text = std::string(Text.substr(0, MaxTextFactLength));
				Fact.bHasText = true;
			}

			// Values inside arrays are left out, except element counts (summed, so a mesh's
			// Primitives.CPU.Vertices counts the vertices of all its primitives) and asset references.
			void Add(ReflectionBinaryValue::EKind Kind, const std::string& Path, int ArrayDepth, double Number, std::string_view Text)
			{
				using EKind = ReflectionBinaryValue::EKind;
				switch (Kind)
				{
				case EKind::Number:
					if (ArrayDepth == 0)
						AddNumber(Path, Number, Text);
					break;
				case EKind::Text:
					if (ArrayDepth == 0)
						AddText(Path, Text);
					break;
				case EKind::AssetRef:
					if (!Text.empty())
					{
						Dependencies.insert(std::string(Text));
						if (ArrayDepth == 0)
							AddText(Path, Text);
					}
					break;
				case EKind::ArrayCount:
					if (ArrayDepth == 0 || Facts.find(Path) == Facts.end())
						AddNumber(Path, Number);
					else
						Facts[Path].Number += Number;
					break;
				}
			}

			void AddAliases()
			{
				for (const HFactAlias& Alias : GFactAliases)
				{
					if (Type != Alias.Type)
						continue;
					auto Source = Facts.find(Alias.Source);
					if (Source == Facts.end())
						continue;
					HAssetIndexFact Fact = Source->second;
					Fact.Key = Alias.Alias;
					Fact.Number *= Alias.Scale;
					Facts[Alias.Alias] = std::move(Fact);
				}
			}
		};

		// Text assets: keys starting with a digit and an underscore (0_type_guid, 1_Parent) are
		// bookkeeping, and asset references are stored as "<type guid>===<path>"; references to
		// things in the same level as "<type guid>===<thing guid>", which are no dependency.
		void DescribeJson(const nlohmann::json& Value, const std::string& Path, int ArrayDepth, HFileDescription& Out)
		{
			using EKind = ReflectionBinaryValue::EKind;
			if (Value.is_object())
			{
				for (auto It = Value.begin(); It != Value.end(); ++It)
				{
					const std::string& Key = It.key();
					if (Key.size() > 1 && std::isdigit((unsigned char)Key[0]) && Key[1] == '_')
						continue;
					DescribeJson(It.value(), Path.empty() ? Key : Path + "." + Key, ArrayDepth, Out);
				}
			}
			else if (Value.is_array())
			{
				Out.Add(EKind::ArrayCount, Path, ArrayDepth, (double)Value.size(), {});
				for (const nlohmann::json& Element : Value)
					DescribeJson(Element, Path, ArrayDepth + 1, Out);
			}
			else if (Value.is_string())
			{
				const std::string& Text = Value.get_ref<const std::string&>();
				const size_t Separator = Text.find("===");
				const std::string_view Target = Separator != std::string::npos ? std::string_view(Text).substr(Separator + 3) : std::string_view();
				const bool bThingRef = !Target.empty() && std::all_of(Target.begin(), Target.end(), [](unsigned char C) { return std::isdigit(C); });
				if (Separator != std::string::npos && !bThingRef)
					Out.Add(EKind::AssetRef, Path, ArrayDepth, 0.0, Target);
				else
					Out.Add(EKind::Text, Path, ArrayDepth, 0.0, Text);
			}
			else if (Value.is_boolean())
				Out.Add(EKind::Number, Path, ArrayDepth, Value.get<bool>() ? 1.0 : 0.0, {});
			else if (Value.is_number())
				Out.Add(EKind::Number, Path, ArrayDepth, Value.get<double>(), {});
		}

		HFileDescription DescribeFile(const std::filesystem::path& FullPath, u64 Size, const std::unordered_map<std::string, std::string>& TypeByExtension)
		{
			HFileDescription Out;
			const auto KnownType = TypeByExtension.find(ToLowerAscii(ToUtf8(FullPath.extension())));
			if (KnownType != TypeByExtension.end())
				Out.Type = KnownType->second;

			char Head[4] = {};
			{
				std::ifstream File(FullPath, std::ios::binary);
				if (!File)
				{
					Out.Error = "Could not open the file.";
					return Out;
				}
				File.read(Head, sizeof(Head));
			}

			u32 Magic = 0;
			memcpy(&Magic, Head, sizeof(Magic));
			if (Size >= sizeof(Magic) && Magic == 'ROBJ')
			{
				std::string NarrowPath;
				if (!ToNarrowPath(FullPath, NarrowPath))
				{
					Out.Error = "The file name has characters the engine cannot open.";
					return Out;
				}
				DataStream Stream = DataStream::CreateFromFile(NarrowPath.c_str(), "rb");
				const Reflection::Struct* Struct = nullptr;
				const bool bRead = Reflection_VisitStructBinary(Stream, Struct, [&Out](const ReflectionBinaryValue& Value)
				{
					Out.Add(Value.Kind, Value.Path, Value.ArrayDepth, Value.Number, Value.Text);
				});
				if (Struct)
					Out.Type = ShortTypeName(Struct->Name);
				if (!bRead)
					Out.Error = Struct ? "The file is truncated or does not match its type." : "The file's type is not registered.";
			}
			else
			{
				// Text assets are JSON objects, after an optional byte order mark and white space
				size_t First = (unsigned char)Head[0] == 0xEF ? 3 : 0;
				while (First < sizeof(Head) && First < Size && std::isspace((unsigned char)Head[First]))
					First++;
				const bool bLooksLikeJson = First < sizeof(Head) && First < Size && Head[First] == '{';
				if (bLooksLikeJson && Size <= MaxJsonFileSize)
				{
					std::ifstream File(FullPath, std::ios::binary);
					const nlohmann::json Document = nlohmann::json::parse(File, nullptr, false);
					if (Document.is_discarded() || !Document.is_object())
					{
						Out.Error = "The file is not valid JSON.";
						return Out;
					}
					auto TypeGuid = Document.find("0_type_guid");
					if (TypeGuid != Document.end() && TypeGuid->is_string())
					{
						const Reflection::Struct* Struct = Reflection::FindStructByGuid(TypeGuid->get_ref<const std::string&>().c_str());
						if (Struct)
							Out.Type = ShortTypeName(Struct->Name);
					}
					DescribeJson(Document, std::string(), 0, Out);
				}
			}

			Out.AddAliases();
			return Out;
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Opening

	HAssetIndex::~HAssetIndex()
	{
		Close();
	}

	std::string HAssetIndex::GetDefaultDatabasePath(const std::string& ProjectBasePath)
	{
		return ToUtf8(std::filesystem::path(ProjectBasePath) / "Intermediate" / "AssetIndex.db");
	}

	bool HAssetIndex::Fail(const std::string& Message)
	{
		Error = Message;
		return false;
	}

	bool HAssetIndex::Exec(const char* Sql)
	{
		char* Message = nullptr;
		if (sqlite3_exec(Database, Sql, nullptr, nullptr, &Message) != SQLITE_OK)
		{
			Error = Message ? Message : sqlite3_errmsg(Database);
			sqlite3_free(Message);
			return false;
		}
		return true;
	}

	bool HAssetIndex::Open(const std::string& InDataPath, const std::string& DatabasePath, bool bReadOnly)
	{
		Close();
		Error.clear();

		std::error_code FsError;
		const std::filesystem::path DatabaseFile = std::filesystem::path(DatabasePath);
		DataPath = ToUtf8(std::filesystem::absolute(InDataPath, FsError).lexically_normal());
		if (FsError)
			return Fail("Invalid Data path: " + InDataPath);
		if (!bReadOnly)
		{
			std::filesystem::create_directories(DatabaseFile.parent_path(), FsError);
			if (FsError)
				return Fail("Could not create the folder for " + DatabasePath + ": " + FsError.message());
		}

		const int Flags = bReadOnly ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
		if (sqlite3_open_v2(ToUtf8(DatabaseFile).c_str(), &Database, Flags, nullptr) != SQLITE_OK)
		{
			Error = Database ? sqlite3_errmsg(Database) : "Could not open the database.";
			Error = "Could not open " + DatabasePath + ": " + Error;
			Close();
			return false;
		}
		sqlite3_busy_timeout(Database, 5000);

		bool bOk = Exec("PRAGMA foreign_keys = ON;") && (bReadOnly || Exec("PRAGMA journal_mode = WAL;"));

		auto ReadVersion = [this]() -> int
		{
			HStatement Statement;
			if (!Statement.Prepare(Database, "PRAGMA user_version;") || Statement.Step() != SQLITE_ROW)
				return -1;
			return (int)Statement.Int(0);
		};

		if (bOk && ReadVersion() != AssetIndexVersion)
		{
			if (bReadOnly)
				bOk = Fail("The asset index at " + DatabasePath + " is missing or out of date; scan first.");
			else if ((bOk = Exec("BEGIN IMMEDIATE;")))
			{
				// Another process may have rebuilt it while this one waited for the lock
				if (ReadVersion() != AssetIndexVersion)
				{
					const std::string SetVersion = "PRAGMA user_version = " + std::to_string(AssetIndexVersion) + ";";
					bOk = Exec(AssetIndexDropSchema) && Exec(AssetIndexSchema) && Exec(SetVersion.c_str());
				}
				bOk = Exec(bOk ? "COMMIT;" : "ROLLBACK;") && bOk;
			}
		}

		if (!bOk)
		{
			const std::string Message = Error;
			Close();
			Error = Message;
			return false;
		}

		// File types the engine knows by extension (raw images, sounds); .cas files name their type
		TypeByExtension.clear();
		for (const auto& [Struct, Extensions] : AssetSystem::Get().AssetExtensions)
		{
			std::string_view List = Extensions ? Extensions : "";
			while (!List.empty())
			{
				const size_t Comma = List.find(',');
				const std::string Extension = ToLowerAscii(std::string(List.substr(0, Comma)));
				List = Comma == std::string_view::npos ? std::string_view() : List.substr(Comma + 1);
				if (!Extension.empty() && Extension != "cas")
					TypeByExtension["." + Extension] = ShortTypeName(Struct->Name);
			}
		}
		return true;
	}

	void HAssetIndex::Close()
	{
		if (Database)
			sqlite3_close_v2(Database);
		Database = nullptr;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Scanning

	bool HAssetIndex::Scan(HAssetIndexScanStats& OutStats, bool bFull, const std::atomic<bool>* bCancel, const std::function<void(u32, u32)>& Progress)
	{
		PROFILE_SCOPE("Scan assets", Loading);
		OutStats = HAssetIndexScanStats();
		if (!Database)
			return Fail("The asset index is not open.");
		if (bFull && !Exec("DELETE FROM assets;"))
			return false;

		// What the database knows, by lower-case path (the path column ignores ASCII case)
		struct HKnown
		{
			i64 Id = 0;
			std::string Path;
			i64 Size = 0;
			i64 MTime = 0;
			bool bSeen = false;
		};
		std::unordered_map<std::string, HKnown> Known;
		{
			HStatement Select;
			if (!Select.Prepare(Database, "SELECT id, path, size, mtime FROM assets;"))
				return Fail(sqlite3_errmsg(Database));
			while (Select.Step() == SQLITE_ROW)
			{
				HKnown Entry{ Select.Int(0), Select.Text(1), Select.Int(2), Select.Int(3) };
				Known[ToLowerAscii(Entry.Path)] = std::move(Entry);
			}
		}

		// Walk Data. Directory listings carry sizes and times, so unchanged files cost no file reads.
		struct HPending
		{
			std::filesystem::path FullPath;
			std::string Path;
			i64 Size = 0;
			i64 MTime = 0;
		};
		std::vector<HPending> Pending;

		const std::filesystem::path DataRoot = std::filesystem::path(std::u8string(DataPath.begin(), DataPath.end()));
		std::error_code WalkError;
		std::filesystem::recursive_directory_iterator It(DataRoot, std::filesystem::directory_options::skip_permission_denied, WalkError);
		for (; !WalkError && It != std::filesystem::recursive_directory_iterator(); It.increment(WalkError))
		{
			std::error_code EntryError;
			if (!It->is_regular_file(EntryError))
				continue;
			const i64 Size = (i64)It->file_size(EntryError);
			const i64 MTime = (i64)It->last_write_time(EntryError).time_since_epoch().count();
			if (EntryError)
				continue;

			OutStats.Files++;
			const std::string Path = ToUtf8(It->path().lexically_relative(DataRoot));
			auto Found = Known.find(ToLowerAscii(Path));
			if (Found != Known.end())
			{
				Found->second.bSeen = true;
				if (Found->second.Size == Size && Found->second.MTime == MTime && Found->second.Path == Path)
					continue;
			}
			Pending.push_back(HPending{ It->path(), Path, Size, MTime });
		}
		if (WalkError)
			return Fail("Could not list " + DataPath + ": " + WalkError.message());

		HStatement Upsert, DeleteFacts, DeleteDependencies, InsertFact, InsertDependency, DeleteAsset;
		const bool bPrepared =
			Upsert.Prepare(Database,
				"INSERT INTO assets(path, type, size, mtime, error) VALUES(?, ?, ?, ?, ?) "
				"ON CONFLICT(path) DO UPDATE SET path = excluded.path, type = excluded.type, size = excluded.size, "
				"mtime = excluded.mtime, error = excluded.error RETURNING id;") &&
			DeleteFacts.Prepare(Database, "DELETE FROM facts WHERE asset = ?;") &&
			DeleteDependencies.Prepare(Database, "DELETE FROM dependencies WHERE asset = ?;") &&
			InsertFact.Prepare(Database, "INSERT INTO facts(asset, key, number, text) VALUES(?, ?, ?, ?);") &&
			InsertDependency.Prepare(Database, "INSERT INTO dependencies(asset, path) VALUES(?, ?);") &&
			DeleteAsset.Prepare(Database, "DELETE FROM assets WHERE id = ?;");
		if (!bPrepared)
			return Fail(sqlite3_errmsg(Database));

		// Files that are gone
		if (!Exec("BEGIN IMMEDIATE;"))
			return false;
		for (const auto& [Key, Entry] : Known)
		{
			if (Entry.bSeen)
				continue;
			DeleteAsset.Reset();
			DeleteAsset.Bind(1, Entry.Id);
			if (DeleteAsset.Step() != SQLITE_DONE)
			{
				Error = sqlite3_errmsg(Database);
				Exec("ROLLBACK;");
				return false;
			}
			OutStats.Removed++;
		}
		if (!Exec("COMMIT;"))
			return false;

		// New and changed files: read a batch, then write it in one transaction, so the write lock
		// is never held while reading files.
		const u32 Total = (u32)Pending.size();
		for (size_t BatchStart = 0; BatchStart < Pending.size(); BatchStart += ScanBatchSize)
		{
			if (bCancel && bCancel->load())
			{
				OutStats.bCancelled = true;
				return true;
			}

			const size_t BatchEnd = std::min(Pending.size(), BatchStart + ScanBatchSize);
			std::vector<HFileDescription> Descriptions;
			Descriptions.reserve(BatchEnd - BatchStart);
			for (size_t i = BatchStart; i < BatchEnd; i++)
			{
				Descriptions.push_back(DescribeFile(Pending[i].FullPath, (u64)Pending[i].Size, TypeByExtension));
				if (Progress)
					Progress((u32)i + 1, Total);
			}

			if (!Exec("BEGIN IMMEDIATE;"))
				return false;
			for (size_t i = BatchStart; i < BatchEnd; i++)
			{
				const HPending& File = Pending[i];
				const HFileDescription& Description = Descriptions[i - BatchStart];

				Upsert.Reset();
				Upsert.Bind(1, File.Path);
				Upsert.Bind(2, Description.Type);
				Upsert.Bind(3, File.Size);
				Upsert.Bind(4, File.MTime);
				if (Description.Error.empty())
					Upsert.BindNull(5);
				else
					Upsert.Bind(5, Description.Error);
				bool bOk = Upsert.Step() == SQLITE_ROW;
				const i64 Id = bOk ? Upsert.Int(0) : 0;
				bOk = bOk && Upsert.Step() == SQLITE_DONE;

				DeleteFacts.Reset();
				DeleteFacts.Bind(1, Id);
				DeleteDependencies.Reset();
				DeleteDependencies.Bind(1, Id);
				bOk = bOk && DeleteFacts.Step() == SQLITE_DONE && DeleteDependencies.Step() == SQLITE_DONE;

				for (auto Fact = Description.Facts.begin(); bOk && Fact != Description.Facts.end(); ++Fact)
				{
					InsertFact.Reset();
					InsertFact.Bind(1, Id);
					InsertFact.Bind(2, Fact->second.Key);
					if (Fact->second.bHasNumber && std::isfinite(Fact->second.Number))
						InsertFact.Bind(3, Fact->second.Number);
					if (Fact->second.bHasText)
						InsertFact.Bind(4, Fact->second.Text);
					bOk = InsertFact.Step() == SQLITE_DONE;
				}
				for (auto Dependency = Description.Dependencies.begin(); bOk && Dependency != Description.Dependencies.end(); ++Dependency)
				{
					InsertDependency.Reset();
					InsertDependency.Bind(1, Id);
					InsertDependency.Bind(2, *Dependency);
					bOk = InsertDependency.Step() == SQLITE_DONE;
				}

				if (!bOk)
				{
					Error = "Could not index " + File.Path + ": " + sqlite3_errmsg(Database);
					Upsert.Reset();
					Exec("ROLLBACK;");
					return false;
				}
				OutStats.Indexed++;
				if (!Description.Error.empty())
					OutStats.Failed++;
			}
			Upsert.Reset();
			if (!Exec("COMMIT;"))
				return false;
		}
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Queries

	namespace
	{
		// Splits on white space; double quotes group, and are dropped
		std::vector<std::string> SplitFilter(const std::string& Filter)
		{
			std::vector<std::string> Terms;
			std::string Term;
			bool bQuoted = false;
			for (char C : Filter)
			{
				if (C == '"')
					bQuoted = !bQuoted;
				else if (!bQuoted && std::isspace((unsigned char)C))
				{
					if (!Term.empty())
						Terms.push_back(std::move(Term));
					Term.clear();
				}
				else
					Term += C;
			}
			if (!Term.empty())
				Terms.push_back(std::move(Term));
			return Terms;
		}

		std::string LikeContains(const std::string& Text)
		{
			std::string Pattern = "%";
			for (char C : Text)
			{
				if (C == '%' || C == '_' || C == '\\')
					Pattern += '\\';
				Pattern += C;
			}
			return Pattern + "%";
		}

		std::string LikeExact(const std::string& Text)
		{
			const std::string Pattern = LikeContains(Text);
			return Pattern.substr(1, Pattern.size() - 2);
		}

		// 1500, 2.5k, 1m, 4g; sizes in 1024s: 512kb, 1.5mb, 2gb
		bool ParseFilterNumber(const std::string& Text, double& Out)
		{
			if (Text.empty())
				return false;
			char* End = nullptr;
			Out = std::strtod(Text.c_str(), &End);
			if (End == Text.c_str())
				return false;
			const std::string Suffix = ToLowerAscii(End);
			if (Suffix == "k") Out *= 1e3;
			else if (Suffix == "m") Out *= 1e6;
			else if (Suffix == "g") Out *= 1e9;
			else if (Suffix == "kb") Out *= 1024.0;
			else if (Suffix == "mb") Out *= 1024.0 * 1024.0;
			else if (Suffix == "gb") Out *= 1024.0 * 1024.0 * 1024.0;
			else if (!Suffix.empty()) return false;
			return std::isfinite(Out);
		}

		bool IsFactKey(const std::string& Key)
		{
			return !Key.empty() && std::all_of(Key.begin(), Key.end(), [](unsigned char C) { return std::isalnum(C) || C == '.' || C == '_'; });
		}

		// type: names people use for the asset types, singular or plural; others match part of the name
		std::vector<std::string> GetFilterTypeNames(const std::string& Name)
		{
			std::string Lower = ToLowerAscii(Name);
			if (Lower.size() > 1 && Lower.back() == 's')
				Lower.pop_back();
			if (Lower == "level" || Lower == "prefab")      return { "HLevel" };
			if (Lower == "mesh" || Lower == "meshe")         return { "Mesh2" };
			if (Lower == "texture")                          return { "Texture2" };
			if (Lower == "particle")                         return { "HParticleEmitterSettings" };
			if (Lower == "anim" || Lower == "animation")     return { "AnimClip", "Skeleton" };
			if (Lower == "lighting")                         return { "HLevelLightingData" };
			return {};
		}
	}

	bool HAssetIndex::Query(const std::string& Filter, std::vector<HAssetIndexAsset>& Out)
	{
		Out.clear();
		if (!Database)
			return Fail("The asset index is not open.");

		struct HBinding
		{
			bool bNumber = false;
			double Number = 0.0;
			std::string Text;
		};
		std::string Sql = "SELECT a.path, a.type, a.size FROM assets a WHERE 1";
		std::vector<HBinding> Bindings;
		auto BindText = [&Bindings](std::string Text) { Bindings.push_back(HBinding{ false, 0.0, std::move(Text) }); };
		auto BindNumber = [&Bindings](double Number) { Bindings.push_back(HBinding{ true, Number, {} }); };

		for (std::string Term : SplitFilter(Filter))
		{
			// -term: assets the term doesn't match
			const bool bNot = Term.size() > 1 && Term[0] == '-';
			if (bNot)
				Term.erase(0, 1);
			Sql += bNot ? " AND NOT (" : " AND (";

			const std::string Lower = ToLowerAscii(Term);
			if (Lower.starts_with("type:"))
			{
				// type:mesh,texture: any of them
				std::string Names = Term.substr(5);
				std::string Clause;
				for (size_t Start = 0; Start <= Names.size();)
				{
					const size_t Comma = std::min(Names.find(',', Start), Names.size());
					const std::string Name = Names.substr(Start, Comma - Start);
					Start = Comma + 1;
					if (Name.empty())
						continue;
					const std::vector<std::string> Exact = GetFilterTypeNames(Name);
					for (const std::string& Type : Exact)
					{
						Clause += Clause.empty() ? "a.type = ?" : " OR a.type = ?";
						BindText(Type);
					}
					if (Exact.empty())
					{
						Clause += Clause.empty() ? "a.type LIKE ? ESCAPE '\\'" : " OR a.type LIKE ? ESCAPE '\\'";
						BindText(LikeContains(Name));
					}
				}
				if (Clause.empty())
					return Fail("\"" + Term + "\" names no type.");
				Sql += Clause + ")";
				continue;
			}
			if (Lower.starts_with("in:"))
			{
				// The folder and the folders in it
				std::string Folder = Term.substr(3);
				std::replace(Folder.begin(), Folder.end(), '\\', '/');
				while (!Folder.empty() && Folder.back() == '/')
					Folder.pop_back();
				while (!Folder.empty() && Folder.front() == '/')
					Folder.erase(0, 1);
				Sql += "a.path LIKE ? ESCAPE '\\')";
				BindText(LikeExact(Folder) + "/%");
				continue;
			}
			if (Lower.starts_with("is:"))
			{
				const std::string What = Lower.substr(3);
				if (What == "unused") // assets nothing references
					Sql += "a.type <> '' AND NOT EXISTS (SELECT 1 FROM dependencies d WHERE d.path = a.path))";
				else if (What == "broken") // assets referencing files that aren't there
					Sql += "EXISTS (SELECT 1 FROM dependencies d WHERE d.asset = a.id AND NOT EXISTS (SELECT 1 FROM assets b WHERE b.path = d.path)))";
				else if (What == "error") // files that could not be read
					Sql += "a.error IS NOT NULL AND a.error <> '')";
				else
					return Fail("Unknown \"" + Term + "\": use is:unused, is:broken or is:error.");
				continue;
			}
			if (Lower.starts_with("uses:"))
			{
				Sql += "a.id IN (SELECT asset FROM dependencies WHERE path LIKE ? ESCAPE '\\'))";
				BindText(LikeContains(Term.substr(5)));
				continue;
			}
			if (Lower.starts_with("usedby:"))
			{
				Sql += "a.path IN (SELECT d.path FROM dependencies d JOIN assets b ON b.id = d.asset WHERE b.path LIKE ? ESCAPE '\\'))";
				BindText(LikeContains(Term.substr(7)));
				continue;
			}

			// Key, operator, value
			const size_t OperatorAt = Term.find_first_of("<>!=:");
			std::string Key = OperatorAt == std::string::npos ? std::string() : Term.substr(0, OperatorAt);
			if (!IsFactKey(Key))
			{
				Sql += "a.path LIKE ? ESCAPE '\\')";
				BindText(LikeContains(Term));
				continue;
			}

			std::string Operator = Term.substr(OperatorAt, 1);
			if (OperatorAt + 1 < Term.size() && Term[OperatorAt + 1] == '=' && Operator != "=" && Operator != ":")
				Operator += '=';
			if (Operator == "!")
				return Fail("Unknown operator in \"" + Term + "\"; use != for not equal.");
			const std::string Value = Term.substr(OperatorAt + Operator.size());

			double Number = 0.0;
			const bool bNumber = ParseFilterNumber(Value, Number);
			const std::string NumberOperator = Operator == ":" ? "=" : Operator;
			if (ToLowerAscii(Key) == "size")
			{
				if (!bNumber)
					return Fail("size needs a number, in \"" + Term + "\".");
				Sql += "a.size " + NumberOperator + " ?)";
				BindNumber(Number);
				continue;
			}

			Sql += "EXISTS (SELECT 1 FROM facts f WHERE f.asset = a.id AND f.key = ? AND ";
			BindText(Key);
			if (bNumber)
			{
				Sql += "f.number " + NumberOperator + " ?))";
				BindNumber(Number);
			}
			else if (Operator == "=" || Operator == ":" || Operator == "!=")
			{
				Sql += Operator == "!=" ? "f.text NOT LIKE ? ESCAPE '\\'))" : "f.text LIKE ? ESCAPE '\\'))";
				BindText(Operator == ":" ? LikeContains(Value) : LikeExact(Value));
			}
			else
				return Fail("\"" + Term + "\" compares with " + Operator + ", which needs a number.");
		}
		Sql += " ORDER BY a.path;";

		HStatement Statement;
		if (!Statement.Prepare(Database, Sql.c_str()))
			return Fail(sqlite3_errmsg(Database));
		for (size_t i = 0; i < Bindings.size(); i++)
		{
			if (Bindings[i].bNumber)
				Statement.Bind((int)i + 1, Bindings[i].Number);
			else
				Statement.Bind((int)i + 1, Bindings[i].Text);
		}

		int Result = SQLITE_ROW;
		while ((Result = Statement.Step()) == SQLITE_ROW)
			Out.push_back(HAssetIndexAsset{ Statement.Text(0), Statement.Text(1), (u64)Statement.Int(2) });
		return Result == SQLITE_DONE || Fail(sqlite3_errmsg(Database));
	}

	bool HAssetIndex::GetAsset(const std::string& Path, HAssetIndexAsset& Out, std::string* OutError)
	{
		if (!Database)
			return Fail("The asset index is not open.");

		HStatement Statement;
		if (!Statement.Prepare(Database, "SELECT path, type, size, error FROM assets WHERE path = ?;"))
			return Fail(sqlite3_errmsg(Database));
		Statement.Bind(1, Path);
		if (Statement.Step() != SQLITE_ROW)
			return Fail("Not in the asset index: " + Path);

		Out = HAssetIndexAsset{ Statement.Text(0), Statement.Text(1), (u64)Statement.Int(2) };
		if (OutError)
			*OutError = Statement.IsNull(3) ? std::string() : Statement.Text(3);
		return true;
	}

	bool HAssetIndex::GetFacts(const std::string& Path, std::vector<HAssetIndexFact>& Out)
	{
		Out.clear();
		if (!Database)
			return Fail("The asset index is not open.");

		HStatement Statement;
		if (!Statement.Prepare(Database, "SELECT f.key, f.number, f.text FROM facts f JOIN assets a ON a.id = f.asset WHERE a.path = ? ORDER BY f.key;"))
			return Fail(sqlite3_errmsg(Database));
		Statement.Bind(1, Path);

		int Result = SQLITE_ROW;
		while ((Result = Statement.Step()) == SQLITE_ROW)
		{
			HAssetIndexFact Fact;
			Fact.Key = Statement.Text(0);
			Fact.bHasNumber = !Statement.IsNull(1);
			Fact.Number = Fact.bHasNumber ? Statement.Real(1) : 0.0;
			Fact.bHasText = !Statement.IsNull(2);
			Fact.Text = Fact.bHasText ? Statement.Text(2) : std::string();
			Out.push_back(std::move(Fact));
		}
		return Result == SQLITE_DONE || Fail(sqlite3_errmsg(Database));
	}

	bool HAssetIndex::GetDependencies(const std::string& Path, bool bReverse, std::vector<std::string>& Out)
	{
		Out.clear();
		if (!Database)
			return Fail("The asset index is not open.");

		HStatement Statement;
		const char* Sql = bReverse
			? "SELECT a.path FROM dependencies d JOIN assets a ON a.id = d.asset WHERE d.path = ? ORDER BY a.path;"
			: "SELECT d.path FROM dependencies d JOIN assets a ON a.id = d.asset WHERE a.path = ? ORDER BY d.path;";
		if (!Statement.Prepare(Database, Sql))
			return Fail(sqlite3_errmsg(Database));
		Statement.Bind(1, Path);

		int Result = SQLITE_ROW;
		while ((Result = Statement.Step()) == SQLITE_ROW)
			Out.push_back(Statement.Text(0));
		return Result == SQLITE_DONE || Fail(sqlite3_errmsg(Database));
	}

	bool HAssetIndex::RunReadOnlySql(const std::string& Sql, HAssetIndexSqlResult& Out)
	{
		Out = HAssetIndexSqlResult();
		if (!Database)
			return Fail("The asset index is not open.");

		HStatement Statement;
		const char* Tail = nullptr;
		if (sqlite3_prepare_v2(Database, Sql.c_str(), (int)Sql.size(), &Statement.Handle, &Tail) != SQLITE_OK)
			return Fail(sqlite3_errmsg(Database));
		if (!Statement.Handle)
			return Fail("No SQL statement given.");
		for (const char* C = Tail; C && *C; C++)
		{
			if (!std::isspace((unsigned char)*C) && *C != ';')
				return Fail("Give one SQL statement at a time.");
		}
		if (!sqlite3_stmt_readonly(Statement.Handle))
			return Fail("Only statements that do not write are allowed.");

		const int ColumnCount = sqlite3_column_count(Statement.Handle);
		for (int Column = 0; Column < ColumnCount; Column++)
			Out.Columns.push_back(sqlite3_column_name(Statement.Handle, Column));

		int Result = SQLITE_ROW;
		while ((Result = Statement.Step()) == SQLITE_ROW)
		{
			std::vector<HAssetIndexSqlValue>& Row = Out.Rows.emplace_back();
			for (int Column = 0; Column < ColumnCount; Column++)
			{
				HAssetIndexSqlValue& Value = Row.emplace_back();
				switch (sqlite3_column_type(Statement.Handle, Column))
				{
				case SQLITE_INTEGER: Value.Kind = HAssetIndexSqlValue::EKind::Integer; Value.Integer = Statement.Int(Column); break;
				case SQLITE_FLOAT:   Value.Kind = HAssetIndexSqlValue::EKind::Real; Value.Real = Statement.Real(Column); break;
				case SQLITE_TEXT:    Value.Kind = HAssetIndexSqlValue::EKind::Text; Value.Text = Statement.Text(Column); break;
				case SQLITE_BLOB:
					Value.Kind = HAssetIndexSqlValue::EKind::Blob;
					Value.Text = "<" + std::to_string(sqlite3_column_bytes(Statement.Handle, Column)) + " bytes>";
					break;
				default: break;
				}
			}
		}
		return Result == SQLITE_DONE || Fail(sqlite3_errmsg(Database));
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Thumbnails

	bool HAssetIndex::FindThumbnailWork(const std::vector<std::string>& Types, size_t Limit, std::vector<HAssetThumbnailWork>& Out)
	{
		Out.clear();
		if (!Database)
			return Fail("The asset index is not open.");
		if (Types.empty() || Limit == 0)
			return true;

		// Every asset of the types with everything it uses (four references deep): the newest file
		// time among them is the key a current thumbnail was stored with.
		std::string TypeList;
		for (size_t i = 0; i < Types.size(); i++)
			TypeList += i == 0 ? "?" : ", ?";
		const std::string Sql =
			"WITH RECURSIVE uses(root, id, depth) AS ("
			"  SELECT id, id, 0 FROM assets WHERE type IN (" + TypeList + ") AND error IS NULL"
			"  UNION"
			"  SELECT uses.root, b.id, uses.depth + 1 FROM uses"
			"  JOIN dependencies d ON d.asset = uses.id JOIN assets b ON b.path = d.path WHERE uses.depth < 4)"
			"SELECT a.path, a.type, MAX(m.mtime) AS key, t.mtime FROM uses"
			"  JOIN assets m ON m.id = uses.id JOIN assets a ON a.id = uses.root"
			"  LEFT JOIN thumbnails t ON t.asset = uses.root"
			"  GROUP BY uses.root HAVING t.mtime IS NULL OR t.mtime != key"
			"  ORDER BY a.path LIMIT ?;";

		HStatement Statement;
		if (!Statement.Prepare(Database, Sql.c_str()))
			return Fail(sqlite3_errmsg(Database));
		for (size_t i = 0; i < Types.size(); i++)
			Statement.Bind((int)i + 1, Types[i]);
		Statement.Bind((int)Types.size() + 1, (i64)Limit);

		int Result = SQLITE_ROW;
		while ((Result = Statement.Step()) == SQLITE_ROW)
			Out.push_back(HAssetThumbnailWork{ Statement.Text(0), Statement.Text(1), Statement.Int(2) });
		return Result == SQLITE_DONE || Fail(sqlite3_errmsg(Database));
	}

	bool HAssetIndex::GetThumbnail(const std::string& Path, HAssetThumbnail& Out)
	{
		Out = HAssetThumbnail();
		if (!Database)
			return Fail("The asset index is not open.");

		HStatement Statement;
		if (!Statement.Prepare(Database, "SELECT t.mtime, t.width, t.height, t.image FROM thumbnails t JOIN assets a ON a.id = t.asset WHERE a.path = ?;"))
			return Fail(sqlite3_errmsg(Database));
		Statement.Bind(1, Path);
		if (Statement.Step() != SQLITE_ROW)
			return false;

		Out.Key = Statement.Int(0);
		Out.Width = (int)Statement.Int(1);
		Out.Height = (int)Statement.Int(2);
		const u8* Image = (const u8*)sqlite3_column_blob(Statement.Handle, 3);
		Out.Image.assign(Image, Image + sqlite3_column_bytes(Statement.Handle, 3));
		return true;
	}

	bool HAssetIndex::PutThumbnail(const std::string& Path, i64 Key, int Width, int Height, const std::vector<u8>& Image)
	{
		if (!Database)
			return Fail("The asset index is not open.");

		HStatement Statement;
		if (!Statement.Prepare(Database,
			"INSERT OR REPLACE INTO thumbnails(asset, mtime, width, height, image) "
			"SELECT id, ?, ?, ?, ? FROM assets WHERE path = ?;"))
			return Fail(sqlite3_errmsg(Database));
		const bool bHasImage = !Image.empty();
		Statement.Bind(1, Key);
		Statement.Bind(2, (i64)(bHasImage ? Width : 0));
		Statement.Bind(3, (i64)(bHasImage ? Height : 0));
		if (bHasImage)
			sqlite3_bind_blob(Statement.Handle, 4, Image.data(), (int)Image.size(), SQLITE_TRANSIENT);
		else
			sqlite3_bind_zeroblob(Statement.Handle, 4, 0); // an empty blob: a null pointer would bind NULL
		Statement.Bind(5, Path);
		return Statement.Step() == SQLITE_DONE || Fail(sqlite3_errmsg(Database));
	}

	bool HAssetIndex::EncodeThumbnail(const u8* Rgba, int Width, int Height, int MaxSize, std::vector<u8>& OutImage, int& OutWidth, int& OutHeight)
	{
		OutImage.clear();
		if (Rgba == nullptr || Width <= 0 || Height <= 0 || MaxSize <= 0)
			return false;

		const float Scale = std::min(1.0f, (float)MaxSize / (float)std::max(Width, Height));
		OutWidth = std::max(1, (int)std::lround(Width * Scale));
		OutHeight = std::max(1, (int)std::lround(Height * Scale));

		std::vector<u8> Resized((size_t)OutWidth * OutHeight * 4);
		if (!stbir_resize_uint8(Rgba, Width, Height, 0, Resized.data(), OutWidth, OutHeight, 0, 4))
			return false;

		// Alpha over the checkerboard the editor shows behind transparent images
		std::vector<u8> Opaque((size_t)OutWidth * OutHeight * 3);
		for (int Y = 0; Y < OutHeight; Y++)
		{
			for (int X = 0; X < OutWidth; X++)
			{
				const size_t Pixel = (size_t)Y * OutWidth + X;
				const int Background = ((X / 16 + Y / 16) & 1) ? 74 : 110;
				const int Alpha = Resized[Pixel * 4 + 3];
				for (int Channel = 0; Channel < 3; Channel++)
					Opaque[Pixel * 3 + Channel] = (u8)((Resized[Pixel * 4 + Channel] * Alpha + Background * (255 - Alpha) + 127) / 255);
			}
		}

		auto Write = [](void* Context, void* Data, int Size)
		{
			std::vector<u8>& Bytes = *static_cast<std::vector<u8>*>(Context);
			Bytes.insert(Bytes.end(), (const u8*)Data, (const u8*)Data + Size);
		};
		return stbi_write_jpg_to_func(Write, &OutImage, OutWidth, OutHeight, 3, Opaque.data(), 88) != 0 && !OutImage.empty();
	}

	namespace
	{
		// The first image of a texture's stored source pixels as RGBA8; false for formats without one
		bool GetTextureSourceRgba(const std::filesystem::path& FullPath, std::vector<u8>& Out, int& Width, int& Height)
		{
			std::string NarrowPath;
			if (!ToNarrowPath(FullPath, NarrowPath))
				return false;

			const Reflection::Struct* Type = Reflection::FindStruct<Texture2>();
			const Reflection::Field* SourceField = nullptr;
			for (const Reflection::Field& Field : Type->Fields)
				if (std::strcmp(Field.Name, "Source") == 0 && Field.Struct == Reflection::FindStruct<TextureStoredPixels>())
					SourceField = &Field;
			if (SourceField == nullptr || !Type->Constructor || !Type->Destructor)
				return false;

			// Raw images in Data (png, jpg, ...) are textures too: decode them directly. The binary
			// loader asserts on anything but a reflected Texture2, so check the header first.
			DataStream Stream = DataStream::CreateFromFile(NarrowPath.c_str(), "rb");
			const Reflection::Struct* StoredType = nullptr;
			if (!Stream.IsValid() || !Reflection_VisitStructBinary(Stream, StoredType, [](const ReflectionBinaryValue&) {}) || StoredType != Type)
			{
				int Channels = 0;
				stbi_uc* Pixels = stbi_load(NarrowPath.c_str(), &Width, &Height, &Channels, 4);
				if (Pixels == nullptr)
					return false;
				Out.assign(Pixels, Pixels + (size_t)Width * Height * 4);
				stbi_image_free(Pixels);
				return true;
			}

			std::unique_ptr<void, std::function<void(void*)>> Texture(Type->Constructor(), Type->Destructor);
			Stream.SeekSet(0);
			if (!Texture || !Reflection_DeserialiseStructBinary(Stream, (char*)Texture.get(), Type))
				return false;

			const TextureStoredPixels& Source = *(const TextureStoredPixels*)((const char*)Texture.get() + SourceField->Offset);
			const int Channels = Source.Format == "RGBA8" ? 4 : Source.Format == "RGB8" ? 3 : Source.Format == "RG8" ? 2 : Source.Format == "R8" ? 1 : 0;
			Width = Source.Width;
			Height = Source.Height;
			const size_t PixelCount = (size_t)std::max(Width, 0) * (size_t)std::max(Height, 0);
			if (Channels == 0 || PixelCount == 0 || Source.Pixels.Size() < PixelCount * Channels)
				return false;

			const u8* Pixels = (const u8*)Source.Pixels.Data();
			Out.resize(PixelCount * 4);
			for (size_t i = 0; i < PixelCount; i++)
			{
				const u8* In = Pixels + i * Channels;
				u8* Rgba = Out.data() + i * 4;
				Rgba[0] = In[0];
				Rgba[1] = Channels > 1 ? In[1] : In[0];
				Rgba[2] = Channels > 2 ? In[2] : (Channels == 1 ? In[0] : 0);
				Rgba[3] = Channels == 4 ? In[3] : 255;
			}
			return true;
		}
	}

	bool HAssetIndex::UpdateTextureThumbnails(u32 MaxCount, const std::atomic<bool>* bCancel, u32& OutMade)
	{
		PROFILE_SCOPE("Texture thumbnails", UI);
		OutMade = 0;
		std::vector<HAssetThumbnailWork> Work;
		if (!FindThumbnailWork({ "Texture2" }, MaxCount, Work))
			return false;

		const std::filesystem::path DataRoot = std::filesystem::path(std::u8string(DataPath.begin(), DataPath.end()));
		for (const HAssetThumbnailWork& Item : Work)
		{
			if (bCancel && bCancel->load())
				break;

			// A texture without usable source pixels gets an empty thumbnail, so it is not tried again
			std::vector<u8> Rgba, Image;
			int Width = 0, Height = 0, ImageWidth = 0, ImageHeight = 0;
			const std::filesystem::path FullPath = DataRoot / std::filesystem::path(std::u8string(Item.Path.begin(), Item.Path.end()));
			if (GetTextureSourceRgba(FullPath, Rgba, Width, Height))
				EncodeThumbnail(Rgba.data(), Width, Height, ThumbnailSize, Image, ImageWidth, ImageHeight);
			if (!PutThumbnail(Item.Path, Item.Key, ImageWidth, ImageHeight, Image))
				return false;
			OutMade++;
		}
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Background indexing

	static constexpr auto AssetIndexerInterval = std::chrono::seconds(5);

	void HAssetIndexer::Start(const std::string& InDataPath, const std::string& DatabasePath)
	{
		Stop();
		DataPath = InDataPath;
		bStop = false;
		{
			std::lock_guard<std::mutex> Lock(Mutex);
			Status = HStatus();
			Status.bRunning = true;
			bScanRequested = true;
		}
		Worker = std::thread(&HAssetIndexer::Run, this, DatabasePath);
	}

	void HAssetIndexer::Stop()
	{
		if (!Worker.joinable())
			return;
		bStop = true;
		Wake.notify_all();
		Worker.join();

		std::lock_guard<std::mutex> Lock(Mutex);
		Status.bRunning = false;
		Status.bScanning = false;
	}

	void HAssetIndexer::RequestScan()
	{
		std::lock_guard<std::mutex> Lock(Mutex);
		bScanRequested = true;
		Wake.notify_all();
	}

	HAssetIndexer::HStatus HAssetIndexer::GetStatus() const
	{
		std::lock_guard<std::mutex> Lock(Mutex);
		return Status;
	}

	void HAssetIndexer::Run(std::string DatabasePath)
	{
		SetProfilingThreadName("Asset index", 1002);
		
		HAssetIndex Index;
		if (!Index.Open(DataPath, DatabasePath))
		{
			std::lock_guard<std::mutex> Lock(Mutex);
			Status.Error = Index.GetError();
			Status.bRunning = false;
			return;
		}

		// Which files the database has. Not the scan's own count: the CLI uses the same database, and what it
		// has indexed already is as new to this process.
		const auto GetContents = [&Index]
		{
			std::vector<i64> Contents;
			HAssetIndexSqlResult Result;
			if (Index.RunReadOnlySql("SELECT COUNT(*), SUM(id % 1000003), SUM(size), SUM(mtime % 1000003) FROM assets", Result) && !Result.Rows.empty())
			{
				for (const HAssetIndexSqlValue& Value : Result.Rows[0])
					Contents.push_back(Value.Integer);
			}
			return Contents;
		};
		std::vector<i64> Contents = GetContents();

		while (!bStop)
		{
			{
				std::unique_lock<std::mutex> Lock(Mutex);
				Wake.wait_for(Lock, AssetIndexerInterval, [this]() { return bStop.load() || bScanRequested; });
				if (bStop)
					break;
				bScanRequested = false;
				Status.bScanning = true;
				Status.Done = 0;
				Status.Total = 0;
			}

			HAssetIndexScanStats Stats;
			const bool bOk = Index.Scan(Stats, false, &bStop, [this](u32 Done, u32 Total)
			{
				std::lock_guard<std::mutex> Lock(Mutex);
				Status.Done = Done;
				Status.Total = Total;
			});
			const bool bChanged = std::exchange(Contents, GetContents()) != Contents;

			{
				std::lock_guard<std::mutex> Lock(Mutex);
				Status.bScanning = false;
				Status.Error = bOk ? std::string() : Index.GetError();
				Status.ScansDone++;
				if (bChanged || Stats.Indexed > 0 || Stats.Removed > 0)
					Status.Generation++;
			}

			// Texture thumbnails, a few at a time so they show up as they are made. After a while it
			// scans again and carries on, so files changed meanwhile are not missed.
			const auto ThumbnailsStart = std::chrono::steady_clock::now();
			while (bOk && !bStop)
			{
				u32 Made = 0;
				const bool bThumbnailsOk = Index.UpdateTextureThumbnails(4, &bStop, Made);
				std::lock_guard<std::mutex> Lock(Mutex);
				if (!bThumbnailsOk)
					Status.Error = Index.GetError();
				if (Made > 0)
					Status.ThumbnailGeneration++;
				if (!bThumbnailsOk || Made == 0 || bScanRequested)
					break;
				if (std::chrono::steady_clock::now() - ThumbnailsStart > AssetIndexerInterval)
				{
					bScanRequested = true;
					break;
				}
			}
		}
	}

}

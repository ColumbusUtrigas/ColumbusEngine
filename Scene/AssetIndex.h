#pragma once

#include <Core/Types.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

struct sqlite3;

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Asset index
	//
	// Searchable facts about every file under a project's Data folder, kept in a disposable SQLite
	// database (normally <Project>/Intermediate/AssetIndex.db, which is not committed). Data stays
	// the source of truth: a missing or outdated database is rebuilt from the files.
	//
	// Facts are read from file headers without loading bulk data (Reflection_VisitStructBinary for
	// binary assets, the JSON document for text ones):
	// - every field outside arrays, by dotted path: Source.Width, ImportSettings.Compression
	// - every array's element count, summed over enclosing arrays: Primitives, Primitives.CPU.Vertices
	// - short aliases for common facts of some types: Vertices, Triangles, Width, Height, Things
	// Asset references anywhere in a file become its dependencies.
	//
	// Tables (also for tools that query with SQL; paths are relative to Data, with forward slashes):
	// - assets(id, path, type, size, mtime, error)  type is the reflected name without namespace
	// - facts(asset, key, number, text)             a fact has a number, a text or both (enums)
	// - dependencies(asset, path)                   path is the asset it references
	// - thumbnails(asset, mtime, width, height, png)
	// - views asset_facts(path, type, key, number, text) and asset_dependencies(path, uses)
	//
	// One HAssetIndex is one connection, used by one thread at a time. Several connections and
	// processes (the editor's worker, its main thread, the CLI) may use one database at once.

	struct HAssetIndexAsset
	{
		std::string Path;
		std::string Type;
		u64 Size = 0;
	};

	struct HAssetIndexFact
	{
		std::string Key;
		double Number = 0.0;
		std::string Text;
		bool bHasNumber = false;
		bool bHasText = false;
	};

	struct HAssetIndexSqlValue
	{
		enum class EKind { Null, Integer, Real, Text, Blob };

		EKind Kind = EKind::Null;
		i64 Integer = 0;
		double Real = 0.0;
		std::string Text; // Text, or a blob's size as "<N bytes>"
	};

	struct HAssetIndexSqlResult
	{
		std::vector<std::string> Columns;
		std::vector<std::vector<HAssetIndexSqlValue>> Rows;
	};

	struct HAssetIndexScanStats
	{
		u32 Files = 0;   // files under Data
		u32 Indexed = 0; // new or changed files read this scan
		u32 Removed = 0; // files gone since the last scan
		u32 Failed = 0;  // indexed files whose facts could not be read (assets.error says why)
		bool bCancelled = false;
	};

	class HAssetIndex
	{
	public:
		HAssetIndex() = default;
		HAssetIndex(const HAssetIndex&) = delete;
		HAssetIndex& operator=(const HAssetIndex&) = delete;
		~HAssetIndex();

		static std::string GetDefaultDatabasePath(const std::string& ProjectBasePath);

		// Creates the database (and its folder) when missing; a database written by an older
		// version of this code is emptied, to be rebuilt by the next Scan. A read-only connection
		// needs an existing, current database.
		bool Open(const std::string& DataPath, const std::string& DatabasePath, bool bReadOnly = false);
		void Close();
		bool IsOpen() const { return Database != nullptr; }
		const std::string& GetError() const { return Error; }

		// Brings the database up to date with Data: reads new and changed files (by size and
		// modification time) and forgets deleted ones. bFull forgets everything first. Stops between
		// files when *bCancel becomes true; Progress gets (files read, files to read).
		bool Scan(HAssetIndexScanStats& OutStats, bool bFull = false, const std::atomic<bool>* bCancel = nullptr,
			const std::function<void(u32, u32)>& Progress = nullptr);

		// Filter: words match the path; type:mesh matches the type name; Key>N, Key>=N, Key<N, Key<=N,
		// Key=V, Key!=V and Key:V compare facts (Key:V finds V in a text, N takes k, m and g suffixes,
		// size compares the file size); uses:Path and usedby:Path follow dependencies. Terms combine
		// with AND; quote a value that has spaces. Results are ordered by path.
		bool Query(const std::string& Filter, std::vector<HAssetIndexAsset>& Out);
		bool GetAsset(const std::string& Path, HAssetIndexAsset& Out, std::string* OutError = nullptr);
		bool GetFacts(const std::string& Path, std::vector<HAssetIndexFact>& Out);
		// The assets Path references, or with bReverse the assets referencing it.
		bool GetDependencies(const std::string& Path, bool bReverse, std::vector<std::string>& Out);
		// One statement that must not write, for tools.
		bool RunReadOnlySql(const std::string& Sql, HAssetIndexSqlResult& Out);

	private:
		bool Exec(const char* Sql);
		bool Fail(const std::string& Message);

		sqlite3* Database = nullptr;
		std::string DataPath;
		std::string Error;
		std::unordered_map<std::string, std::string> TypeByExtension; // ".png" -> "Texture2"
	};

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Background indexing
	//
	// Keeps an index up to date on a worker thread: it scans on start, on request and every few
	// seconds, so files saved by the editor, the CLI or other tools show up without anyone telling it.

	class HAssetIndexer
	{
	public:
		struct HStatus
		{
			bool bRunning = false;
			bool bScanning = false;
			u32 Done = 0;
			u32 Total = 0;
			u64 Generation = 0; // increases after each scan that changed the database
			std::string Error;
		};

		~HAssetIndexer() { Stop(); }

		void Start(const std::string& DataPath, const std::string& DatabasePath);
		void Stop();
		void RequestScan();
		HStatus GetStatus() const;
		const std::string& GetDataPath() const { return DataPath; }

	private:
		void Run(std::string DatabasePath);

		std::thread Worker;
		std::string DataPath;
		std::atomic<bool> bStop = false;
		bool bScanRequested = false;
		mutable std::mutex Mutex;
		std::condition_variable Wake;
		HStatus Status;
	};

}

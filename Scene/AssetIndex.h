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
	// - thumbnails(asset, mtime, width, height, image)  JPEG; mtime is the newest modification time
	//   among the asset and what it uses when the thumbnail was made; width 0 means none can be made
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

	// An asset whose thumbnail is missing or out of date. Key is the newest modification time among
	// the asset and the assets it uses (four references deep), to store with the new thumbnail.
	struct HAssetThumbnailWork
	{
		std::string Path;
		std::string Type;
		i64 Key = 0;
	};

	struct HAssetThumbnail
	{
		i64 Key = 0;
		int Width = 0;
		int Height = 0;
		std::vector<u8> Image; // JPEG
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

		// Filter: words match the path; type:mesh,texture names types (level, mesh, texture, material,
		// particle, anim, or part of a type's name); in:Folder takes that folder and those in it;
		// Key>N, Key>=N, Key<N, Key<=N, Key=V, Key!=V and Key:V compare facts (Key:V finds V in a text,
		// N takes k, m and g suffixes, and kb, mb and gb in 1024s; size compares the file size);
		// uses:Path and usedby:Path follow direct dependencies; is:unused, is:broken (references a
		// missing file) and is:error (could not be read). -term excludes what the term matches. Terms
		// combine with AND; quote a value that has spaces. Results are ordered by path.
		bool Query(const std::string& Filter, std::vector<HAssetIndexAsset>& Out);
		bool GetAsset(const std::string& Path, HAssetIndexAsset& Out, std::string* OutError = nullptr);
		bool GetFacts(const std::string& Path, std::vector<HAssetIndexFact>& Out);
		// The assets Path references, or with bReverse the assets referencing it.
		bool GetDependencies(const std::string& Path, bool bReverse, std::vector<std::string>& Out);
		// One statement that must not write, for tools.
		bool RunReadOnlySql(const std::string& Sql, HAssetIndexSqlResult& Out);

		// Thumbnails
		static constexpr int ThumbnailSize = 256;

		// Up to Limit assets of these types (reflected names without namespace) needing a thumbnail.
		bool FindThumbnailWork(const std::vector<std::string>& Types, size_t Limit, std::vector<HAssetThumbnailWork>& Out);
		// False when the asset has no thumbnail (Out.Width is 0 when none can be made).
		bool GetThumbnail(const std::string& Path, HAssetThumbnail& Out);
		// Empty Image records that no thumbnail can be made, until the asset or what it uses changes.
		bool PutThumbnail(const std::string& Path, i64 Key, int Width, int Height, const std::vector<u8>& Image);
		// Makes up to MaxCount missing or outdated texture thumbnails from their stored source pixels,
		// without the GPU. Stops between textures when *bCancel becomes true.
		bool UpdateTextureThumbnails(u32 MaxCount, const std::atomic<bool>* bCancel, u32& OutMade);

		// RGBA8 pixels, alpha shown over a checkerboard, to a JPEG of at most MaxSize on its long side.
		static bool EncodeThumbnail(const u8* Rgba, int Width, int Height, int MaxSize, std::vector<u8>& OutImage, int& OutWidth, int& OutHeight);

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
	// After each scan it makes the thumbnails that need no GPU (textures).

	class HAssetIndexer
	{
	public:
		struct HStatus
		{
			bool bRunning = false;
			bool bScanning = false;
			u32 Done = 0;
			u32 Total = 0;
			u64 ScansDone = 0; // the database exists, with its tables, once one is done
			u64 Generation = 0; // increases after each scan that changed the database
			u64 ThumbnailGeneration = 0; // increases when it made thumbnails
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

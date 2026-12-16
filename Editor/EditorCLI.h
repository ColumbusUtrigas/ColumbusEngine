#pragma once

// Editor command line (--cli): asset inspection, editing and import in EditorCLI.cpp, rendering in
// EditorRenderCLI.cpp. Internal to those files; RunEditorCLI is declared in EditorShell.h.
// Errors are values (CLI::Result) returned up to the entry points, which turn them into exit codes:
// 2 for invalid arguments or requests, 1 for failed commands. Nothing here throws.

#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace Columbus
{

	// Rendering commands (render, render-schema, cvars); nullopt for any other command.
	// DefaultProject as RunEditorCLI's.
	std::optional<int> RunRenderingCLI(int argc, char** argv, const std::string& DefaultProject);

	namespace CLI
	{
		struct Error
		{
			std::string Message;
			int ExitCode = 1;
		};

		inline Error Invalid(std::string Message) { return { std::move(Message), 2 }; }
		inline Error Failed(std::string Message) { return { std::move(Message), 1 }; }

		template <typename T = void>
		struct [[nodiscard]] Result
		{
			std::optional<T> Value;
			Error Failure;

			Result(Error Failure) : Failure(std::move(Failure)) {}

			template <typename U> requires std::is_constructible_v<T, U&&>
			Result(U&& Value) : Value(std::in_place, std::forward<U>(Value)) {}

			explicit operator bool() const { return Value.has_value(); }
		};

		template <>
		struct [[nodiscard]] Result<void>
		{
			bool Success = true;
			Error Failure;

			Result() = default;
			Result(Error Failure) : Success(false), Failure(std::move(Failure)) {}
			explicit operator bool() const { return Success; }
		};

		// Cleanup applies only after the caller has created and owns the temporary file.
		struct FileCleanup
		{
			std::filesystem::path Path;
			bool Active = true;

			explicit FileCleanup(std::filesystem::path Path) : Path(std::move(Path)) {}
			FileCleanup(const FileCleanup&) = delete;
			FileCleanup& operator=(const FileCleanup&) = delete;

			~FileCleanup()
			{
				if (Active)
				{
					std::error_code Ignored;
					std::filesystem::remove(Path, Ignored);
				}
			}
		};

		class ScopedDiagnostics
		{
			int Saved = -1;
		public:
			ScopedDiagnostics() = default;
			ScopedDiagnostics(const ScopedDiagnostics&) = delete;
			ScopedDiagnostics& operator=(const ScopedDiagnostics&) = delete;

			Result<> Redirect()
			{
				std::fflush(stdout);
	#ifdef _WIN32
				Saved = _dup(_fileno(stdout));
				const bool Redirected = Saved >= 0 && _dup2(_fileno(stderr), _fileno(stdout)) == 0;
	#else
				Saved = dup(fileno(stdout));
				const bool Redirected = Saved >= 0 && dup2(fileno(stderr), fileno(stdout)) >= 0;
	#endif
				if (!Redirected)
				{
					return Failed("Could not redirect engine diagnostics.");
				}

				return {};
			}

			~ScopedDiagnostics()
			{
				if (Saved >= 0)
				{
					std::fflush(stdout);
	#ifdef _WIN32
					_dup2(Saved, _fileno(stdout));
					_close(Saved);
	#else
					dup2(Saved, fileno(stdout));
					close(Saved);
	#endif
				}
			}
		};

		namespace FS
		{
			using Path = std::filesystem::path;

			template <typename Operation>
			auto Query(const Path& Subject, Operation&& Function, bool MissingIsFalse = false) -> Result<decltype(Function(std::declval<std::error_code&>()))>
			{
				std::error_code Error;
				auto Value = Function(Error);

				if (MissingIsFalse && (Error == std::errc::no_such_file_or_directory || Error == std::errc::not_a_directory))
				{
					Error.clear();
				}

				if (Error)
				{
					return Failed("Filesystem error for " + Subject.string() + ": " + Error.message());
				}

				return Value;
			}

			inline Result<bool> Exists(const Path& P) { return Query(P, [&](auto& E) { return std::filesystem::exists(P, E); }, true); }
			inline Result<bool> IsDirectory(const Path& P) { return Query(P, [&](auto& E) { return std::filesystem::is_directory(P, E); }, true); }
			inline Result<bool> IsRegularFile(const Path& P) { return Query(P, [&](auto& E) { return std::filesystem::is_regular_file(P, E); }, true); }
			inline Result<Path> Absolute(const Path& P) { return Query(P, [&](auto& E) { return std::filesystem::absolute(P, E); }); }
			inline Result<Path> Canonical(const Path& P) { return Query(P, [&](auto& E) { return std::filesystem::weakly_canonical(P, E); }); }
			inline Result<Path> Relative(const Path& P, const Path& Base) { return Query(P, [&](auto& E) { return std::filesystem::relative(P, Base, E); }); }
			inline Result<Path> CurrentPath() { return Query({}, [&](auto& E) { return std::filesystem::current_path(E); }); }
			inline Result<std::uintmax_t> FileSize(const Path& P) { return Query(P, [&](auto& E) { return std::filesystem::file_size(P, E); }); }
			inline Result<bool> MakeDirectory(const Path& P) { return Query(P, [&](auto& E) { return std::filesystem::create_directory(P, E); }); }

			inline Result<> CreateDirectories(const Path& P)
			{
				if (P.empty())
				{
					return {};
				}

				auto Created = Query(P, [&](auto& E) { return std::filesystem::create_directories(P, E); });
				return Created ? Result<>() : Result<>(std::move(Created.Failure));
			}

			inline Result<> SetCurrentPath(const Path& P)
			{
				std::error_code Error;
				std::filesystem::current_path(P, Error);
				return Error ? Result<>(Failed("Cannot change directory to " + P.string() + ": " + Error.message())) : Result<>();
			}

			inline Result<> Rename(const Path& From, const Path& To)
			{
				std::error_code Error;
				std::filesystem::rename(From, To, Error);
				return Error ? Result<>(Failed("Cannot rename " + From.string() + " to " + To.string() + ": " + Error.message())) : Result<>();
			}
		}
	}

}

// Keep propagation visible at each call. Use these only inside braced blocks.
#define CLI_TRY(Name, ...) \
	auto Name##Result = (__VA_ARGS__); \
	if (!Name##Result) { return std::move(Name##Result.Failure); } \
	auto Name = std::move(*Name##Result.Value)

#define CLI_CHECK(...) \
	do { auto CliStatus = (__VA_ARGS__); if (!CliStatus) { return std::move(CliStatus.Failure); } } while (false)

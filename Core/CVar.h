#pragma once

#include "Core.h"
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

// TODO: cvar flags (readonly)
// TODO: variable history with links
// TODO: thread safety

// usage:
// define cvar with default value
// ConsoleVariable<bool> flag("flag.name", "Description", false);
//
// obtain cvar
// ConsoleVariableSystem::GetConsoleVariable("flag.name");
//
// The console: a line is a variable (show it, "name value" sets it, "name ?" describes it) or a
// command. Commands are registered with ConsoleCommand, for as long as that object lives: a global for
// the program's life, a member of a Game for its play session. Results go to the log (Log::Command is
// the line itself), which the editor's Log panel and the game's drop-down console show.

enum class CVarDataType
{
	Bool,
	Int,
	Float,
};

struct CVarData
{
	bool  Bool;
	int   Int;
	float Float;

	CVarDataType Type;

	std::string Name;
	std::string Description;

	// As registered
	bool  DefaultBool;
	int   DefaultInt;
	float DefaultFloat;

	template <typename T>
	T GetValue() const
	{
		// TODO: thread safety
		switch (Type)
		{
		case CVarDataType::Bool:  return (T)Bool;
		case CVarDataType::Int:   return (T)Int;
		case CVarDataType::Float: return (T)Float;
		default:
			assert(false);
			return T();
		}
	}

	template <typename T>
	void SetValue(T Value)
	{
		// TODO: thread safety
		switch (Type)
		{
		case CVarDataType::Bool:  Bool  =  (bool)Value; break;
		case CVarDataType::Int:   Int   =   (int)Value; break;
		case CVarDataType::Float: Float = (float)Value; break;
		default:
			assert(false);
		}
	}
};

template <typename T>
struct ConsoleVariable
{
	ConsoleVariable() = delete;
	ConsoleVariable(ConsoleVariable&) = delete;
	ConsoleVariable(const ConsoleVariable&) = delete;

	ConsoleVariable(const char* Name, const char* Description, T DefaultValue);

	T GetValue() const
	{
		return Data.GetValue<T>();
	}

	void SetValue(T Value)
	{
		Data.SetValue<T>(Value);
	}

	const std::string& GetName() const
	{
		return Data.Name;
	}

	const std::string& GetDescription() const
	{
		return Data.Description;
	}
private:
	CVarData& Data;
};

// The words after the command's name; quotes keep spaces in one ("a b").
using ConsoleCommandFn = std::function<void(std::span<const std::string> Args)>;

// A console command, registered while this object lives. Names are case insensitive; a name already
// taken (by a command or a variable) is an error and this one is not registered.
class ConsoleCommand
{
public:
	ConsoleCommand(const char* Name, const char* Description, ConsoleCommandFn Fn, const char* Usage = "");
	~ConsoleCommand();

	ConsoleCommand(const ConsoleCommand&) = delete;
	ConsoleCommand& operator=(const ConsoleCommand&) = delete;

private:
	std::string Key; // lowercase name, empty when not registered
};

namespace ConsoleVariableSystem
{
	CVarData* GetConsoleVariable(const char* Name); // case insensitive

	std::span<const char*> GetConsoleVariableList();

	// A command or variable as the console shows it.
	struct HConsoleEntry
	{
		std::string Name;
		bool        bCommand = false;
		std::string Type;    // variables: "bool", "int" or "float"
		std::string Value;   // variables: current value
		std::string Default; // variables: registered value
		bool        bChanged = false;
		std::string Usage;   // commands: what follows the name, such as "<x> <y> <z>"
		std::string Description;
	};

	// Runs one console line: echoed to the log (Log::Command), results logged. False when it failed
	// (unknown name, a value that does not parse).
	bool Execute(const char* Line);

	// Commands and variables whose name contains Text (case insensitive): those starting with it first,
	// then the rest, each alphabetically. Empty text: all of them.
	std::vector<HConsoleEntry> GetCompletions(const char* Text, size_t MaxCount = 256);

	// The command or variable with exactly this name.
	std::optional<HConsoleEntry> FindEntry(const char* Name);

	// "true", "4", "0.5"
	std::string FormatValue(const CVarData& Data);
}

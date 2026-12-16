#include "CVar.h"
#include "Profiling/Profiling.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <stdio.h>

static void ToLower(const char* Src, char* Buf, size_t BufSize)
{
	size_t Len = strlen(Src);
	assert(Len < BufSize);

	for (size_t i = 0; i < Len; i++)
	{
		Buf[i] = (char)tolower(Src[i]);
	}
}

static std::unordered_map<std::string, CVarData>& GetCvarMap()
{
	// TODO: thread safety
	static std::unordered_map<std::string, CVarData> CvarMap;
	return CvarMap;
}

static std::vector<const char*>& GetCvarList()
{
	static std::vector<const char*> List;
	return List;
}

static void AddCvarToList(const char* Name)
{
	GetCvarList().push_back(Name);
	std::sort(GetCvarList().begin(), GetCvarList().end());
}

CVarData& GetOrCreateCvarData(const char* Name, const char* Description, bool Bool, int Int, float Float, CVarDataType Type)
{
	char LowercaseName[1024]{};
	ToLower(Name, LowercaseName, 1024);

	// TODO: thread safety
	auto& CvarMap = GetCvarMap();
	if (!CvarMap.contains(LowercaseName))
	{
		CvarMap[LowercaseName] = CVarData {
			.Bool = Bool,
			.Int = Int,
			.Float = Float,
			.Type = Type,
			.Name = Name,
			.Description = Description,
			.DefaultBool = Bool,
			.DefaultInt = Int,
			.DefaultFloat = Float,
		};

		AddCvarToList(Name);
	}
	else
	{
		Columbus::Log::Fatal("Duplicate initialisation of CVar: %s", Name);
	}

	return CvarMap[LowercaseName];
}

template <>
ConsoleVariable<bool>::ConsoleVariable(const char* Name, const char* Description, bool DefaultValue) :
	Data(GetOrCreateCvarData(Name, Description, DefaultValue, 0, 0, CVarDataType::Bool)) {}

template <>
ConsoleVariable<int>::ConsoleVariable(const char* Name, const char* Description, int DefaultValue) :
	Data(GetOrCreateCvarData(Name, Description, false, DefaultValue, 0, CVarDataType::Int)) {}

template <>
ConsoleVariable<float>::ConsoleVariable(const char* Name, const char* Description, float DefaultValue) :
	Data(GetOrCreateCvarData(Name, Description, false, 0, DefaultValue, CVarDataType::Float)) {}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Commands

struct HConsoleCommandData
{
	std::string Name;
	std::string Description;
	std::string Usage;
	ConsoleCommandFn Fn;
};

// By lowercase name. Main thread only, as the console is.
static std::map<std::string, HConsoleCommandData>& GetCommandMap()
{
	static std::map<std::string, HConsoleCommandData> Commands;
	return Commands;
}

static std::string ToLowerString(std::string_view Text)
{
	std::string Result(Text);
	for (char& Char : Result)
		Char = (char)tolower((unsigned char)Char);
	return Result;
}

ConsoleCommand::ConsoleCommand(const char* Name, const char* Description, ConsoleCommandFn Fn, const char* Usage)
{
	const std::string Lower = ToLowerString(Name);
	if (GetCommandMap().contains(Lower) || GetCvarMap().contains(Lower))
	{
		Columbus::Log::Error("Console command %s: the name is taken", Name);
		return;
	}

	GetCommandMap()[Lower] = HConsoleCommandData{ Name, Description, Usage ? Usage : "", std::move(Fn) };
	Key = Lower;
}

ConsoleCommand::~ConsoleCommand()
{
	if (!Key.empty())
		GetCommandMap().erase(Key);
}

namespace ConsoleVariableSystem
{
	CVarData* GetConsoleVariable(const char* Name)
	{
		char LowercaseName[1024]{};
		ToLower(Name, LowercaseName, 1024);

		// TODO: thread safety
		auto& CvarMap = GetCvarMap();
		if (!CvarMap.contains(LowercaseName))
			return nullptr;
		return &CvarMap[LowercaseName];
	}

	std::span<const char*> GetConsoleVariableList()
	{
		return GetCvarList();
	}

	std::string FormatValue(const CVarData& Data)
	{
		char Text[64];
		switch (Data.Type)
		{
		case CVarDataType::Bool:  return Data.Bool ? "true" : "false";
		case CVarDataType::Int:   snprintf(Text, sizeof(Text), "%d", Data.Int); return Text;
		case CVarDataType::Float: snprintf(Text, sizeof(Text), "%g", Data.Float); return Text;
		}
		return std::string();
	}

	static std::string FormatDefault(const CVarData& Data)
	{
		CVarData Default = Data;
		Default.Bool  = Data.DefaultBool;
		Default.Int   = Data.DefaultInt;
		Default.Float = Data.DefaultFloat;
		return FormatValue(Default);
	}

	static HConsoleEntry MakeEntry(const CVarData& Data)
	{
		HConsoleEntry Entry;
		Entry.Name        = Data.Name;
		Entry.Type        = Data.Type == CVarDataType::Bool ? "bool" : Data.Type == CVarDataType::Int ? "int" : "float";
		Entry.Value       = FormatValue(Data);
		Entry.Default     = FormatDefault(Data);
		Entry.bChanged    = Entry.Value != Entry.Default;
		Entry.Description = Data.Description;
		return Entry;
	}

	static HConsoleEntry MakeEntry(const HConsoleCommandData& Command)
	{
		HConsoleEntry Entry;
		Entry.Name        = Command.Name;
		Entry.bCommand    = true;
		Entry.Usage       = Command.Usage;
		Entry.Description = Command.Description;
		return Entry;
	}

	std::optional<HConsoleEntry> FindEntry(const char* Name)
	{
		const std::string Lower = ToLowerString(Name);
		if (auto It = GetCommandMap().find(Lower); It != GetCommandMap().end())
			return MakeEntry(It->second);
		if (const CVarData* Data = GetConsoleVariable(Name))
			return MakeEntry(*Data);
		return std::nullopt;
	}

	std::vector<HConsoleEntry> GetCompletions(const char* Text, size_t MaxCount)
	{
		const std::string Lower = ToLowerString(Text);

		std::vector<HConsoleEntry> Starting, Containing;
		const auto Consider = [&](const std::string& Key, auto&& Make)
		{
			const size_t Found = Key.find(Lower);
			if (Found == 0)
				Starting.push_back(Make());
			else if (Found != std::string::npos)
				Containing.push_back(Make());
		};

		for (const auto& [Key, Command] : GetCommandMap())
			Consider(Key, [&Command]() { return MakeEntry(Command); });
		for (const auto& [Key, Data] : GetCvarMap())
			Consider(Key, [&Data]() { return MakeEntry(Data); });

		const auto ByName = [](const HConsoleEntry& A, const HConsoleEntry& B) { return ToLowerString(A.Name) < ToLowerString(B.Name); };
		std::sort(Starting.begin(), Starting.end(), ByName);
		std::sort(Containing.begin(), Containing.end(), ByName);

		Starting.insert(Starting.end(), std::make_move_iterator(Containing.begin()), std::make_move_iterator(Containing.end()));
		if (Starting.size() > MaxCount)
			Starting.resize(MaxCount);
		return Starting;
	}

	// Words separated by spaces; "quoted words" are one.
	static std::vector<std::string> SplitConsoleLine(const char* Line)
	{
		std::vector<std::string> Words;
		const char* Char = Line;
		while (*Char != '\0')
		{
			while (*Char == ' ' || *Char == '\t')
				Char++;
			if (*Char == '\0')
				break;

			std::string Word;
			if (*Char == '"')
			{
				Char++;
				while (*Char != '\0' && *Char != '"')
					Word += *Char++;
				if (*Char == '"')
					Char++;
			}
			else
			{
				while (*Char != '\0' && *Char != ' ' && *Char != '\t')
					Word += *Char++;
			}
			Words.push_back(std::move(Word));
		}
		return Words;
	}

	static bool ParseBool(const std::string& Text, bool& Out)
	{
		const std::string Lower = ToLowerString(Text);
		if (Lower == "1" || Lower == "true" || Lower == "on" || Lower == "yes")  { Out = true;  return true; }
		if (Lower == "0" || Lower == "false" || Lower == "off" || Lower == "no") { Out = false; return true; }
		return false;
	}

	// "name", "name ?" or "name value"
	static bool ExecuteVariable(CVarData& Data, std::span<const std::string> Args)
	{
		if (Args.empty())
		{
			const std::string Value = FormatValue(Data), Default = FormatDefault(Data);
			if (Value == Default)
				Columbus::Log::Message("%s = %s", Data.Name.c_str(), Value.c_str());
			else
				Columbus::Log::Message("%s = %s (default %s)", Data.Name.c_str(), Value.c_str(), Default.c_str());
			return true;
		}

		const std::string& Text = Args[0];
		if (Text == "?")
		{
			Columbus::Log::Message("%s: %s", Data.Name.c_str(), Data.Description.empty() ? "no description" : Data.Description.c_str());
			return true;
		}

		bool bParsed = false;
		char* End = nullptr;
		switch (Data.Type)
		{
		case CVarDataType::Bool:
		{
			bool Value = false;
			bParsed = ParseBool(Text, Value);
			if (bParsed) Data.Bool = Value;
			break;
		}
		case CVarDataType::Int:
		{
			const long Value = strtol(Text.c_str(), &End, 10);
			bParsed = End != Text.c_str() && *End == '\0';
			if (bParsed) Data.Int = (int)Value;
			break;
		}
		case CVarDataType::Float:
		{
			const float Value = strtof(Text.c_str(), &End);
			bParsed = End != Text.c_str() && *End == '\0';
			if (bParsed) Data.Float = Value;
			break;
		}
		}

		if (!bParsed)
		{
			const char* TypeName = Data.Type == CVarDataType::Bool ? "true or false" : Data.Type == CVarDataType::Int ? "a whole number" : "a number";
			Columbus::Log::Error("%s: '%s' is not %s", Data.Name.c_str(), Text.c_str(), TypeName);
			return false;
		}

		Columbus::Log::Message("%s = %s", Data.Name.c_str(), FormatValue(Data).c_str());
		return true;
	}

	bool Execute(const char* Line)
	{
		const std::vector<std::string> Words = SplitConsoleLine(Line);
		if (Words.empty())
			return false;

		Columbus::Log::Command("%s", Line);

		const std::span<const std::string> Args = std::span<const std::string>(Words).subspan(1);
		auto& Commands = GetCommandMap();
		if (auto It = Commands.find(ToLowerString(Words[0])); It != Commands.end())
		{
			// A copy: the command may unregister itself (or others) while it runs
			const ConsoleCommandFn Fn = It->second.Fn;
			Fn(Args);
			return true;
		}

		if (CVarData* Data = GetConsoleVariable(Words[0].c_str()))
			return ExecuteVariable(*Data, Args);

		Columbus::Log::Error("Unknown command or variable: %s (help lists them)", Words[0].c_str());
		return false;
	}
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Built-in commands

// Built-in commands log a line per entry: the editor's log shows an entry per row
static ConsoleCommand HelpCommand("help", "How the console works and the commands there are", [](std::span<const std::string>)
{
	Columbus::Log::Message("<variable> shows it, <variable> <value> sets it, <variable> ? describes it. Tab completes; Up and Down go through matches or history.");
	Columbus::Log::Message("Commands:");
	for (const auto& [Key, Command] : GetCommandMap())
	{
		const std::string Usage = Command.Usage.empty() ? std::string() : " " + Command.Usage;
		Columbus::Log::Message("  %s%s - %s", Command.Name.c_str(), Usage.c_str(), Command.Description.c_str());
	}
});

static ConsoleCommand ListCommand("list", "Lists variables and their values, those containing the filter if given", [](std::span<const std::string> Args)
{
	const std::string Filter = Args.empty() ? std::string() : ToLowerString(Args[0]);
	int Count = 0;
	for (const char* Name : GetCvarList())
	{
		const CVarData* Data = ConsoleVariableSystem::GetConsoleVariable(Name);
		if (Data == nullptr || (!Filter.empty() && ToLowerString(Name).find(Filter) == std::string::npos))
			continue;
		Columbus::Log::Message("  %s = %s", Data->Name.c_str(), ConsoleVariableSystem::FormatValue(*Data).c_str());
		Count++;
	}
	if (Filter.empty())
		Columbus::Log::Message("%d variables", Count);
	else
		Columbus::Log::Message("%d variables containing %s", Count, Filter.c_str());
}, "[filter]");

static ConsoleCommand StatCommand("stat", "Lists the profiler's stat categories", [](std::span<const std::string>)
{
	Columbus::Log::Message("Stat categories:");
	for (const char* Category : Columbus::GetProfilerCategoryListCPU())
		Columbus::Log::Message("  %s", Category);
});

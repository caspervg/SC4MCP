// SC4MCP - code mode: search, execute and execute_write. A script runs in QuickJS on its own thread and calls the
// other tools as sc4.<tool>(args), so a client gets 3 tools instead of all of them and only the data it selects.
#include "ToolsCommon.h"
#include "McpLog.h"

#include "quickjs.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <regex>

using nlohmann::json;
using namespace ToolsCommon;

namespace
{
	using Clock = std::chrono::steady_clock;
	constexpr auto kScriptTimeLimit = std::chrono::seconds(30);
	constexpr auto kTotalTimeLimit = std::chrono::minutes(10);
	constexpr size_t kMemoryLimit = 64u << 20; // the game is a 32-bit process
	constexpr size_t kJsStackLimit = 4u << 20;
	constexpr SIZE_T kThreadStack = 8u << 20;
	constexpr size_t kMaxResultBytes = 64 * 1024;
	constexpr size_t kMaxSearchMatches = 5;
	constexpr size_t kMaxScriptLogs = 100;
	constexpr size_t kMaxLoggedArgs = 300;

	std::string Dump(const json& value) { return value.dump(-1, ' ', false, json::error_handler_t::replace); }

	bool Writes(const ToolDef& tool) { return tool.permission != Permission::Read; }

	std::vector<const ToolDef*> ScriptTools()
	{
		std::vector<const ToolDef*> tools;
		for (const ToolDef& tool : AllTools())
		{
			if (!IsCodeModeTool(tool.name) && PermissionAllowed(tool.permission)) tools.push_back(&tool);
		}
		return tools;
	}

	// ------------------------------------------------------------------------------------------------- search

	std::string SchemaType(const json& schema, const std::string& indent);

	std::string ObjectType(const json& properties, const json& required, const std::string& indent)
	{
		if (!properties.is_object() || properties.empty()) return "{}";
		std::string out = "{\n";
		for (const auto& [name, property] : properties.items())
		{
			const bool isRequired = required.is_array() && std::find(required.begin(), required.end(), name) != required.end();
			out += indent + "  " + name + (isRequired ? "" : "?") + ": " + SchemaType(property, indent + "  ") + ";";
			if (property.contains("description") && property["description"].is_string()) out += " // " + property["description"].get<std::string>();
			out += "\n";
		}
		return out + indent + "}";
	}

	std::string Join(const json& items, const std::function<std::string(const json&)>& each)
	{
		std::string out;
		for (const json& item : items) out += (out.empty() ? "" : " | ") + each(item);
		return out;
	}

	std::string SchemaType(const json& schema, const std::string& indent)
	{
		if (!schema.is_object()) return "any";
		if (schema.contains("enum")) return Join(schema["enum"], [](const json& value) { return Dump(value); });
		for (const char* key : { "oneOf", "anyOf" })
		{
			if (schema.contains(key)) return Join(schema[key], [&](const json& option) { return SchemaType(option, indent); });
		}
		const json type = schema.value("type", json());
		if (type.is_array()) return Join(type, [&](const json& one) { return SchemaType(json{ {"type", one} }, indent); });
		const std::string name = type.is_string() ? type.get<std::string>() : "";
		if (name == "string" || name == "boolean") return name;
		if (name == "integer" || name == "number") return "number";
		if (name == "array")
		{
			const std::string element = schema.contains("items") ? SchemaType(schema["items"], indent) : "any";
			return element.find(' ') == std::string::npos ? element + "[]" : "(" + element + ")[]";
		}
		if (name == "object") return schema.contains("properties") ? ObjectType(schema["properties"], schema.value("required", json::array()), indent) : "object";
		return "any";
	}

	std::string Signature(const ToolDef& tool)
	{
		const json& schema = tool.inputSchema;
		return "// " + tool.description + (Writes(tool) ? " Changes the city: execute_write only." : "") + "\nfunction " + tool.name + "(args: "
			+ ObjectType(schema.value("properties", json::object()), schema.value("required", json::array()), "") + "): " + tool.resultType + ";";
	}

	json Search(const std::string& query)
	{
		std::vector<std::string> words;
		std::string word;
		for (char c : Lower(query) + " ")
		{
			if (c == ' ' || c == ',' || c == '\t' || c == '\n') { if (!word.empty()) words.push_back(word); word.clear(); }
			else word += c;
		}
		const std::vector<const ToolDef*> tools = ScriptTools();
		std::string names;
		for (const ToolDef* tool : tools) names += tool->name + (Writes(*tool) ? " (changes the city: execute_write only)" : "") + "\n";
		if (words.empty()) return json{ {"_text", names} };

		std::vector<std::pair<int, const ToolDef*>> ranked;
		for (const ToolDef* tool : tools)
		{
			const std::string description = Lower(tool->description);
			int score = 0;
			for (const std::string& w : words) score += tool->name.find(w) != std::string::npos ? 3 : description.find(w) != std::string::npos ? 1 : 0;
			if (score > 0) ranked.push_back({ score, tool });
		}
		std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
		std::vector<const ToolDef*> shown;
		for (const ToolDef* tool : tools)
		{
			if (std::find(words.begin(), words.end(), tool->name) != words.end()) shown.push_back(tool);
		}
		if (shown.empty())
		{
			for (size_t i = 0; i < ranked.size() && i < kMaxSearchMatches; ++i) shown.push_back(ranked[i].second);
		}
		if (shown.empty()) return json{ {"_text", "No tool matches \"" + query + "\". The tools are:\n" + names} };

		std::string text;
		for (const ToolDef* tool : shown) text += (text.empty() ? "" : "\n\n") + Signature(*tool);
		std::string more;
		for (const auto& [score, tool] : ranked)
		{
			if (std::find(shown.begin(), shown.end(), tool) == shown.end()) more += (more.empty() ? "" : ", ") + tool->name;
		}
		if (!more.empty()) text += "\n\nOther matches: " + more;
		return json{ {"_text", text} };
	}

	// ------------------------------------------------------------------------------------------------- execute

	struct Script
	{
		bool allowWrites = false;
		bool approvedAll = false;
		Tools::Context context;
		std::string code;
		Clock::time_point start = Clock::now();
		Clock::duration inCalls{};
		bool stopped = false;
		std::vector<std::string> callLog;
		std::string output;      // the JSON that __done received
		std::string engineError; // an exception that the script's own handlers did not catch

		bool OverTime() const
		{
			const auto now = Clock::now();
			return now - start - inCalls > kScriptTimeLimit || now - start > kTotalTimeLimit;
		}
	};

	std::string TimeLimitMessage()
	{
		return "The script ran for more than 30 s of script time (time in tool calls does not count) or 10 minutes in all, "
			"and was stopped. Make it do less work, or split the work over more execute calls.";
	}

	std::string ToString(JSContext* ctx, JSValueConst value)
	{
		size_t length = 0;
		const char* text = JS_ToCStringLen(ctx, &length, value);
		if (!text) return {};
		std::string out(text, length);
		JS_FreeCString(ctx, text);
		return out;
	}

	std::string ExceptionText(JSContext* ctx)
	{
		JSValue exception = JS_GetException(ctx);
		std::string text = ToString(ctx, exception);
		JS_FreeValue(ctx, exception);
		return text;
	}

	JSValue Reply(JSContext* ctx, const json& value)
	{
		const std::string text = Dump(value);
		return JS_NewStringLen(ctx, text.data(), text.size());
	}

	// __call(name, argumentsJson): the tool result as {"result": ...} or {"error": "..."}, as JSON text.
	JSValue HostCall(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		Script& script = *static_cast<Script*>(JS_GetContextOpaque(ctx));
		if (argc < 2) return JS_ThrowTypeError(ctx, "__call needs a tool name and arguments");
		const std::string name = ToString(ctx, argv[0]);
		if (script.stopped || script.OverTime())
		{
			script.stopped = true;
			return Reply(ctx, json{ {"error", TimeLimitMessage()} });
		}
		const auto tools = ScriptTools();
		const auto found = std::find_if(tools.begin(), tools.end(), [&](const ToolDef* tool) { return tool->name == name; });
		if (found == tools.end()) return Reply(ctx, json{ {"error", "There is no tool " + name + ", or SC4MCP.ini turns it off. Use search to find tool names."} });
		if (Writes(**found) && !script.allowWrites) return Reply(ctx, json{ {"error", "This tool changes the city. Use execute_write instead of execute."} });
		const json arguments = json::parse(ToString(ctx, argv[1]), nullptr, false);
		if (!arguments.is_object()) return Reply(ctx, json{ {"error", "The argument must be an object."} });

		const auto callStart = Clock::now();
		bool isError = false;
		json result = Tools::Call(name, arguments, isError, script.context);
		const auto elapsed = Clock::now() - callStart;
		script.inCalls += elapsed;
		const std::string args = Dump(arguments);
		script.callLog.push_back(name + " " + args.substr(0, kMaxLoggedArgs) + " -> " + (isError ? "error " + Dump(result.value("error", json())) : "ok") + ", "
			+ std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()) + " ms");
		if (isError) return Reply(ctx, json{ {"error", result.is_object() && result.contains("error") ? result["error"] : json(Dump(result))} });
		return Reply(ctx, json{ {"result", std::move(result)} });
	}

	JSValue HostDone(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		if (argc > 0) static_cast<Script*>(JS_GetContextOpaque(ctx))->output = ToString(ctx, argv[0]);
		return JS_UNDEFINED;
	}

	int Interrupt(JSContext*, void* opaque)
	{
		Script& script = *static_cast<Script*>(opaque);
		if (script.OverTime()) script.stopped = true;
		return script.stopped ? 1 : 0;
	}

	// The AsyncFunction constructor compiles the code, so a syntax error is catchable, and the script's line numbers
	// are those of "<input>" minus the 2 lines that the constructor puts before the body.
	std::string Program(const std::string& code)
	{
		json names = json::array();
		for (const ToolDef* tool : ScriptTools()) names.push_back(tool->name);
		return R"(
const __logs = [];
const __text = (v) => typeof v === "string" ? v : JSON.stringify(v) ?? String(v);
globalThis.console = {};
console.log = console.info = console.warn = console.error = console.debug =
  (...a) => { __logs.push(a.map(__text).join(" ")); };
const __tools = {};
for (const name of )" + Dump(names) + R"() __tools[name] = (args) => {
  const r = JSON.parse(__call(name, JSON.stringify(args === undefined ? {} : args)));
  if (r.error !== undefined) throw new Error(name + ": " + r.error);
  return r.result;
};
const sc4 = new Proxy(__tools, { get: (tools, name) => name in tools || typeof name !== "string" || name === "then" ? tools[name]
  : () => { throw new Error("There is no tool " + name + ", or SC4MCP.ini turns it off. Use search to find tool names."); } });
const __line = (e) => { const m = /<input>:(\d+)/.exec(String(e && e.stack)); return m ? Number(m[1]) - 2 : undefined; };
const __fail = (e) => __done(JSON.stringify({
  error: e instanceof Error ? (e.name === "Error" ? e.message : e.name + ": " + e.message) : "Uncaught " + __text(e),
  line: __line(e),
  logs: __logs,
}));
try {
  const AsyncFunction = Object.getPrototypeOf(async function () {}).constructor;
  new AsyncFunction("sc4", )" + Dump(code) + R"()(sc4).then(
    (result) => { try { __done(JSON.stringify({ result, logs: __logs })); } catch (e) { __fail(e); } },
    __fail,
  );
} catch (e) {
  __fail(e);
}
)";
	}

	DWORD WINAPI RunScript(void* parameter)
	{
		Script& script = *static_cast<Script*>(parameter);
		JSRuntime* runtime = JS_NewRuntime();
		JS_SetMemoryLimit(runtime, kMemoryLimit);
		JS_SetMaxStackSize(runtime, kJsStackLimit);
		JS_SetInterruptHandler(runtime, Interrupt, &script);
		JSContext* ctx = JS_NewContext(runtime);
		JS_SetContextOpaque(ctx, &script);
		JSValue global = JS_GetGlobalObject(ctx);
		JS_SetPropertyStr(ctx, global, "__call", JS_NewCFunction(ctx, HostCall, "__call", 2));
		JS_SetPropertyStr(ctx, global, "__done", JS_NewCFunction(ctx, HostDone, "__done", 1));
		JS_FreeValue(ctx, global);

		const std::string program = Program(script.code);
		JSValue value = JS_Eval(ctx, program.c_str(), program.size(), "<sc4mcp>", JS_EVAL_TYPE_GLOBAL);
		if (JS_IsException(value)) script.engineError = ExceptionText(ctx);
		JS_FreeValue(ctx, value);
		for (;;)
		{
			JSContext* jobContext = nullptr;
			const int ran = JS_ExecutePendingJob(runtime, &jobContext);
			if (ran < 0 && script.engineError.empty()) script.engineError = ExceptionText(jobContext);
			if (ran <= 0) break;
		}
		JS_FreeContext(ctx);
		JS_FreeRuntime(runtime);
		return 0;
	}

	// Accepts code as models often send it: in a Markdown fence, or as one function such as async () => { ... }.
	// The fence line becomes an empty line, so that error line numbers still match the code as sent.
	std::string NormalizeCode(std::string code)
	{
		const size_t first = code.find_first_not_of(" \t\r\n");
		const size_t last = code.find_last_not_of(" \t\r\n");
		if (first != std::string::npos && last >= first + 5 && code.compare(first, 3, "```") == 0 && code.compare(last - 2, 3, "```") == 0)
		{
			const size_t open = code.find('\n', first);
			const size_t close = code.rfind('\n', last - 2);
			if (open != std::string::npos && close != std::string::npos && close > open) code = "\n" + code.substr(open + 1, close - open - 1);
		}
		static const std::regex functionStart(R"(^\s*(async\s*)?(\(\s*\)\s*=>|function\s*\())");
		if (!std::regex_search(code.substr(0, 200), functionStart)) return code;
		while (!code.empty() && (std::isspace(static_cast<unsigned char>(code.back())) || code.back() == ';')) code.pop_back();
		return "return await (" + code + ")();";
	}

	// Moves the render_map images of the returned value out, so that they become MCP image blocks.
	void TakeImages(json& value, json& images)
	{
		if (value.is_object())
		{
			if (value.contains("_image") && value["_image"].is_object())
			{
				images.push_back(std::move(value["_image"]));
				value["_image"] = "image " + std::to_string(images.size()) + ", after this result";
			}
			for (auto& [key, child] : value.items()) TakeImages(child, images);
		}
		else if (value.is_array())
		{
			for (json& child : value) TakeImages(child, images);
		}
	}

	json Finish(Script& script, bool& isError)
	{
		isError = true;
		if (script.stopped) return Error(TimeLimitMessage());
		if (script.output.empty())
		{
			return Error(script.engineError.empty() ? "The script did not finish: a promise in it never settled." : "The script engine failed: " + script.engineError);
		}
		json output = json::parse(script.output, nullptr, false);
		if (!output.is_object()) return Error("The script engine returned no valid result.");
		json payload = json::object();
		json images = json::array();
		if (output.contains("error"))
		{
			payload["error"] = output["error"];
			if (output.contains("line")) payload["line"] = output["line"];
		}
		else
		{
			isError = false;
			if (output.contains("result"))
			{
				payload["result"] = std::move(output["result"]);
				TakeImages(payload["result"], images);
			}
			else payload["note"] = "The script returned nothing. End it with return <value>.";
		}
		if (output.contains("logs") && !output["logs"].empty()) payload["logs"] = output["logs"];
		const std::string text = Dump(payload);
		if (text.size() > kMaxResultBytes)
		{
			isError = true;
			return Error("The result is " + std::to_string(text.size() / 1024) + " KB, more than the " + std::to_string(kMaxResultBytes / 1024)
				+ " KB limit. Return fewer fields or fewer items. Start of the result: " + text.substr(0, 1000));
		}
		if (!images.empty()) payload["_images"] = images;
		return payload;
	}

	// One .js file per script in SC4MCP_scripts, so that the player can read what the client ran. The last 100 stay.
	void WriteLog(const std::string& tool, const std::string& code, const Script& script, const json& result, long long millis)
	{
		SYSTEMTIME now;
		GetLocalTime(&now);
		char stamp[32];
		std::snprintf(stamp, sizeof(stamp), "%04d-%02d-%02d_%02d-%02d-%02d-%03d", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
		const std::filesystem::path folder = DataFolder("SC4MCP_scripts");
		std::ofstream file(folder / (std::string(stamp) + ".js"), std::ios::binary);
		if (!file) return;
		file << "// " << tool << " at " << stamp << ", " << millis << " ms\n" << code << "\n\n";
		for (const std::string& call : script.callLog) file << "// call: " << call << "\n";
		json shown = result;
		if (shown.contains("_images")) shown["_images"] = std::to_string(shown["_images"].size()) + " images";
		file << "// result: " << Dump(shown) << "\n";
		file.close();

		std::vector<std::filesystem::path> logs;
		std::error_code error;
		for (const auto& entry : std::filesystem::directory_iterator(folder, error))
		{
			if (entry.path().extension() == ".js") logs.push_back(entry.path());
		}
		std::sort(logs.begin(), logs.end());
		for (size_t i = 0; i + kMaxScriptLogs < logs.size(); ++i) std::filesystem::remove(logs[i], error);
	}

	json Execute(const json& arguments, bool& isError, const Tools::Context& context, bool allowWrites)
	{
		if (!arguments.contains("code") || !arguments["code"].is_string()) throw std::invalid_argument("code must be a string");
		const std::string code = arguments["code"].get<std::string>();
		Script script;
		script.allowWrites = allowWrites;
		script.code = NormalizeCode(code);
		script.context.progress = context.progress;
		script.context.confirm = [&script, context](const std::string& message)
		{
			if (script.approvedAll) return 1;
			const int answer = context.confirmScript ? context.confirmScript(message) : context.confirm ? context.confirm(message) : -1;
			if (answer == 2) script.approvedAll = true;
			return answer == 2 ? 1 : answer;
		};

		HANDLE thread = CreateThread(nullptr, kThreadStack, RunScript, &script, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
		if (!thread)
		{
			isError = true;
			return Error("The script could not start: no thread.");
		}
		WaitForSingleObject(thread, INFINITE);
		CloseHandle(thread);

		json result = Finish(script, isError);
		const long long millis = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - script.start).count();
		const char* tool = allowWrites ? "execute_write" : "execute";
		WriteLog(tool, code, script, result, millis);
		McpLog::Write("%s: %u tool calls, %lld ms%s", tool, static_cast<unsigned>(script.callLog.size()), millis, isError ? " (error)" : "");
		return result;
	}

	std::string ExecuteDescription(const std::string& access)
	{
		return "Run a JavaScript script that calls the SC4MCP tools, which read and control the SimCity 4 city that is open in the game. " + access +
			" Call a tool as a synchronous function: sc4.<tool name>(args). It returns the result object, or throws an Error with the tool's "
			"error text. Get the tool names and their argument and result types from search first.\n"
			"The script is the body of an async function: end it with return <value>. Only the returned value and console.log output come "
			"back, so select the fields that you need in the script. render_map images in the returned value come back as images.\n"
			"Limits: 30 s of script time (time in tool calls does not count), 10 minutes in all, 64 MB of memory, 64 KB of returned JSON.\n"
			"Example:\n"
			"const status = sc4.get_city_status();\n"
			"const schools = sc4.list_buildings({occupant_group: \"0x1503\", limit: 2000});\n"
			"return {population: status.population, schools: schools.total};";
	}

	json CodeSchema()
	{
		return Schema({ {"code", {{"type", "string"}, {"description", "JavaScript: the body of an async function. End it with return <value>."}}} }, json::array({ "code" }));
	}
}

namespace ToolsCommon
{
	bool IsCodeModeTool(const std::string& name)
	{
		return name == "search" || name == "execute" || name == "execute_write";
	}

	void AddCodeModeTools(std::vector<ToolDef>& tools)
	{
		tools.push_back({ "search",
			"Find SC4MCP tools by name or by words in their description. Returns their TypeScript signatures (argument and result types) "
			"for scripts in execute. An empty query lists all tool names.",
			Schema({ {"query", {{"type", "string"}, {"description", "Tool names or words, for example \"get_budget\" or \"power plant\"."}}} }, json::array({ "query" })),
			Permission::Read, [](const json& arguments, bool&, const Tools::Context&) { return Search(arguments.value("query", std::string())); } });

		tools.push_back({ "execute",
			ExecuteDescription("This tool is read-only: the tools that change the city work only in execute_write."),
			CodeSchema(), Permission::Read,
			[](const json& arguments, bool& isError, const Tools::Context& context) { return Execute(arguments, isError, context, false); } });

		tools.push_back({ "execute_write",
			ExecuteDescription("This tool can also call the tools that change the city. The user may be asked to confirm the first change, "
				"and can then allow the other changes of the script. Use execute when the script only reads."),
			CodeSchema(), Permission::Control,
			[](const json& arguments, bool& isError, const Tools::Context& context) { return Execute(arguments, isError, context, true); } });
	}
}

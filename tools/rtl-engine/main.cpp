// ---------------------------------------------------------------------------
// `--script <script-file> [<log-file>]` runs a Yosys script in-process.
//
// Candidate verification must stop spawning yosys.exe, so the script has to be
// interpreted by the embedded Yosys kernel. That kernel lives in
// libsigflow_rtl_engine, and the library exports only its RTL_API surface, so
// this file is compiled twice by tools/rtl-engine/CMakeLists.txt:
//
//   * into sigflow_rtl_engine (RTL_ENGINE_BUILD is defined there): the runner
//     below, exported as the C entry point sigflow_rtl_script_run(). It needs the
//     Yosys API, which is only reachable from inside the library.
//   * into rtl-engine.exe (RTL_ENGINE_BUILD is not defined): main(), which
//     imports that entry point.
//
// The script text itself is interpreted by Yosys' own `script` frontend, which
// reads the file line by line and dispatches every command through
// Pass::call(). No command parser is re-implemented here.
// ---------------------------------------------------------------------------
#if defined(_WIN32)
# if defined(RTL_ENGINE_BUILD)
#  define SIGFLOW_SCRIPT_API __declspec(dllexport)
# else
#  define SIGFLOW_SCRIPT_API __declspec(dllimport)
# endif
#else
# define SIGFLOW_SCRIPT_API
#endif

extern "C" SIGFLOW_SCRIPT_API int sigflow_rtl_script_run(const char* script_path,
                                                        const char* log_path) noexcept;

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#if defined(RTL_ENGINE_BUILD)

#include "kernel/yosys.h"
#include "log_scope.h"
#include <exception>
#include <mutex>
#include <vector>

namespace sigflow::rtl {
// Declared in engine.cpp: upstream Yosys owns process-global parser/pass state,
// so a script run serializes against in-process project builds.
std::mutex& YosysMutex();
}

namespace {

struct ChparamSet {
    std::string name;
    std::string value;
    std::string module;
};

std::vector<std::string> Tokens(const std::string& line) {
    std::vector<std::string> tokens;
    std::istringstream stream(line);
    std::string token;
    while (stream >> token) tokens.push_back(token);
    return tokens;
}

// The vendored Yosys source subset ships no `passes/cmds/chparam.cc`, so the
// `chparam` command is unregistered while the same tree's `hierarchy` implements
// the same parameter override as `-chparam <name> <value>`.  The frozen script
// only ever sets parameters on the top module (`chparam -set <n> <v> <top>`), so
// folding those into the matching `hierarchy` invocation preserves the meaning
// and keeps one script serving both the external binary and this worker.
std::string EmulateChparam(const std::string& script_path) {
    std::ifstream input(script_path);
    if (!input) return {};
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(input, line)) lines.push_back(line);

    std::vector<ChparamSet> sets;
    for (const auto& raw : lines) {
        const std::vector<std::string> tokens = Tokens(raw);
        if (tokens.size() < 5 || tokens[0] != "chparam" || tokens[1] != "-set") continue;
        sets.push_back(ChparamSet{tokens[2], tokens[3], tokens[4]});
    }
    if (sets.empty()) return {};

    std::vector<bool> merged(sets.size(), false);
    std::vector<std::string> output;
    output.reserve(lines.size());
    for (const auto& raw : lines) {
        const std::vector<std::string> tokens = Tokens(raw);
        if (!tokens.empty() && tokens[0] == "hierarchy") {
            bool touched = false;
            for (std::size_t index = 0; index < sets.size(); ++index) {
                if (merged[index]) continue;
                const ChparamSet& set = sets[index];
                bool selects_module = false;
                for (std::size_t position = 0; position + 1 < tokens.size(); ++position) {
                    if (tokens[position] == "-top" && tokens[position + 1] == set.module) {
                        selects_module = true;
                        break;
                    }
                }
                if (!selects_module) continue;
                output.push_back(raw + " -chparam " + set.name + " " + set.value);
                merged[index] = true;
                touched = true;
            }
            if (touched) continue;
            output.push_back(raw);
            continue;
        }
        if (!tokens.empty() && tokens[0] == "chparam") {
            // No hierarchy line consumed this parameter: emit the equivalent
            // hierarchy invocation in its place so the order is preserved.
            for (std::size_t index = 0; index < sets.size(); ++index) {
                if (merged[index]) continue;
                const ChparamSet& set = sets[index];
                bool same_line = tokens.size() > 4 && tokens[2] == set.name &&
                                 tokens[3] == set.value && tokens[4] == set.module;
                if (!same_line) continue;
                output.push_back("hierarchy -top " + set.module + " -chparam " +
                                 set.name + " " + set.value);
                merged[index] = true;
            }
            continue;
        }
        output.push_back(raw);
    }

    std::ostringstream adapted;
    for (const auto& item : output) adapted << item << '\n';
    const std::string path = script_path + ".chparam.ys";
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return {};
    out << adapted.str();
    if (!out) return {};
    return path;
}

}  // namespace

extern "C" SIGFLOW_SCRIPT_API int sigflow_rtl_script_run(const char* script_path,
                                                        const char* log_path) noexcept {
    if (script_path == nullptr || *script_path == '\0') return 2;
    std::ostringstream captured;
    int status = 1;
    {
        std::unique_lock<std::mutex> lock(sigflow::rtl::YosysMutex());
        try {
            Yosys::yosys_setup();
            Yosys::autoidx = 1;
            // LogScope captures the same log lines yosys.exe prints and makes
            // fatal command errors throw instead of terminating the embedder.
            sigflow::rtl::LogScope scope(captured);
            Yosys::yosys_banner();
            Yosys::RTLIL::Design design;
            // The vendored source subset has no `passes/cmds/chparam.cc`, so the
            // `chparam` command is not registered even though the same tree's
            // `hierarchy` implements the identical `-chparam` option.  The frozen
            // prologue only ever sets parameters on the top module, so rewriting
            // `chparam -set <n> <v> <top>` into that hierarchy invocation is a
            // faithful substitution rather than a new semantic.
            const std::string adapted = EmulateChparam(script_path);
            std::string used = adapted.empty() ? std::string(script_path) : adapted;
            if (!adapted.empty()) {
                captured << "Note: chparam folded into hierarchy -chparam (the "
                            "vendored source subset has no chparam pass).\n";
            }
            // Yosys' own script interpreter: it parses the file and hands every
            // command to Pass::call(), exactly like `yosys -s <file>` does.
            Yosys::Pass::call(&design, std::vector<std::string>{"script", used});
            Yosys::log_flush();
            status = 0;
        } catch (const Yosys::log_cmd_error_exception&) {
            // The failing command already logged its diagnostics.
            status = 1;
        } catch (const std::exception& error) {
            captured << "ERROR: rtl-engine script exception: " << error.what() << '\n';
            status = 1;
        } catch (...) {
            captured << "ERROR: rtl-engine script exception: unknown\n";
            status = 1;
        }
        // A command that threw between log_push() and log_pop() leaves the log
        // stack unbalanced; reset it like the project frontend does on failure.
        Yosys::log_reset_stack();
    }
    // Publish the captured log: stdout always (parity with yosys.exe, which
    // prints its log to stdout) and the optional log file as well.
    const std::string text = captured.str();
    std::cout << text;
    std::cout.flush();
    if (log_path != nullptr && *log_path != '\0') {
        std::ofstream output(log_path, std::ios::binary | std::ios::trunc);
        if (!output) return 2;
        output << text;
        if (!output) return 2;
    }
    return status;
}

#else  // !RTL_ENGINE_BUILD — the CLI

#include "engine.h"
#include <filesystem>
#include <stdexcept>
#include <vector>
#if __has_include(<nlohmann/json.hpp>)
#include <nlohmann/json.hpp>
#else
#include "../../../../3rd/nlohmann/json.hpp"
#endif
#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h>
#endif

static std::string JsonString(const std::string& text) {
    static const char* hex = "0123456789abcdef";
    std::string out = "\"";
    for (unsigned char c : text) {
        if (c == '"' || c == '\\') { out += '\\'; out += static_cast<char>(c); }
        else if (c < 0x20) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += static_cast<char>(c);
    }
    return out + "\"";
}

static bool ReadAll(const char* path, std::string* out) {
    std::ifstream input;
    try {
        input.open(std::filesystem::u8path(path), std::ios::binary);
    } catch (...) {
    }
    if (!input) {
        input.open(path, std::ios::binary);
    }
    if (!input) return false;
    std::ostringstream buffer;
    buffer << input.rdbuf();
    *out = buffer.str();
    return true;
}

static bool WriteAll(const char* path, const std::string& text) {
    std::ofstream output;
    try {
        output.open(std::filesystem::u8path(path), std::ios::binary | std::ios::trunc);
    } catch (...) {
    }
    if (!output) {
        output.open(path, std::ios::binary | std::ios::trunc);
    }
    if (!output) return false;
    output << text;
    return static_cast<bool>(output);
}

int main(int argc, char** argv) {
#if defined(_WIN32)
    std::vector<std::string> utf8Args;
    std::vector<char*> utf8Argv;
    int wargc = 0;
    if (LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc)) {
        utf8Args.reserve(static_cast<size_t>(wargc));
        utf8Argv.reserve(static_cast<size_t>(wargc) + 1);
        for (int i = 0; i < wargc; ++i) {
            const int len = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
            std::string utf8(len > 0 ? static_cast<size_t>(len - 1) : 0, '\0');
            if (len > 1) {
                WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, utf8.data(), len, nullptr, nullptr);
            }
            utf8Args.push_back(std::move(utf8));
        }
        LocalFree(wargv);
        for (auto& s : utf8Args) utf8Argv.push_back(s.data());
        utf8Argv.push_back(nullptr);
        argc = wargc;
        argv = utf8Argv.data();
    }
#endif
    if (argc == 2 && std::string(argv[1]) == "--version") {
        std::cout << sigflow::rtl::EngineVersion() << '\n';
        return 0;
    }
    // Yosys script requested by candidate verification: run it in-process. The
    // script's own commands resolve their paths against the current working
    // directory, exactly like `yosys -s <file>`, so callers keep their cwd.
    if ((argc == 3 || argc == 4) && std::string(argv[1]) == "--script") {
        return sigflow_rtl_script_run(argv[2], argc == 4 ? argv[3] : nullptr);
    }
    // JSON request transports unsaved source and frozen include buffers to the worker.
    if (argc == 4 && std::string(argv[1]) == "--project-json") {
        std::string input;
        if (!ReadAll(argv[2], &input)) { std::cerr << "Cannot read project request\n"; return 2; }
        try {
            const auto doc = nlohmann::json::parse(input);
            sigflow::rtl::ProjectConfig project;
            project.top = doc.value("top", std::string());
            project.optimize = doc.value("optimize", true);
            project.capture_pass_observations = doc.value("capture_pass_observations", false);
            project.capture_transformation_events = doc.value("capture_transformation_events", false);
            project.systemverilog = doc.value("systemverilog", false);
            project.assert_check = doc.value("assert_check", true);
            project.passes = doc.value("passes", std::vector<std::string>());
            project.read_flags = doc.value("read_flags", std::vector<std::string>());
            if (doc.contains("params")) {
                if (!doc.at("params").is_object()) throw std::invalid_argument("params must be an object");
                for (const auto& [name, value] : doc.at("params").items())
                    project.params.push_back({name, value.get<std::string>()});
            }
            project.include_dirs = doc.value("include_dirs", std::vector<std::string>());
            project.defines = doc.value("defines", std::vector<std::string>());
            project.use_frozen_includes = doc.value("use_frozen_includes", false);
            for (const auto& source : doc.at("sources"))
                project.sources.push_back({source.at("filename").get<std::string>(), source.at("contents").get<std::string>()});
            if (doc.contains("frozen_includes"))
                for (const auto& source : doc.at("frozen_includes"))
                    project.frozen_includes.push_back({source.at("filename").get<std::string>(), source.at("contents").get<std::string>()});
            auto result = sigflow::rtl::GenerateProject(project);
            nlohmann::json response = {{"ok", result.ok}, {"netlist", result.netlist_json},
                                       {"diagnostics", result.diagnostics}, {"includes", nlohmann::json::array()}};
            response["pass_executions"] = nlohmann::json::array();
            for (const auto& pass : result.pass_executions) {
                nlohmann::json item = {{"arguments", pass.arguments}, {"status", pass.status},
                                       {"duration_ms", pass.duration_ms},
                                       {"basis", "before-after-name-inventory"},
                                       {"precise", false}, {"complete_inventory", pass.observations_complete},
                                       {"appeared", nlohmann::json::array()},
                                       {"disappeared", nlohmann::json::array()}};
                for (const auto& object : pass.appeared)
                    item["appeared"].push_back({{"kind", object.kind}, {"module", object.module}, {"name", object.name}});
                for (const auto& object : pass.disappeared)
                    item["disappeared"].push_back({{"kind", object.kind}, {"module", object.module}, {"name", object.name}});
                response["pass_executions"].push_back(std::move(item));
            }
            response["transformation_events"] = nlohmann::json::array();
            response["transformation_events_truncated"] = result.transformation_events_truncated;
            for (const auto& event : result.transformation_events) {
                nlohmann::json item = {{"pass", event.pass}, {"rule", event.rule},
                    {"module", event.module}, {"cell", event.cell}, {"cell_type", event.cell_type},
                    {"output_port", event.output_port},
                    {"enclosing_pass_index", event.enclosing_pass_index},
                    {"source_hint", event.source_hint},
                    {"source_hint_evidence", "yosys-src-location-only"},
                    {"bit_mapping_complete", event.bit_mapping_complete},
                    {"evidence", "instrumented-opt-expr-helper"}, {"coverage", "partial"},
                    {"outputs", nlohmann::json::array()}, {"replacements", nlohmann::json::array()}};
                for (const auto& bit : event.outputs)
                    item["outputs"].push_back({{"wire", bit.wire}, {"offset", bit.offset}, {"constant", bit.constant}});
                for (const auto& bit : event.replacements)
                    item["replacements"].push_back({{"wire", bit.wire}, {"offset", bit.offset}, {"constant", bit.constant}});
                response["transformation_events"].push_back(std::move(item));
            }
            for (const auto& include : result.included_sources)
                response["includes"].push_back({{"filename", include.filename}, {"contents", include.contents}});
            return WriteAll(argv[3], response.dump()) ? (result.ok ? 0 : 1) : 2;
        } catch (const std::exception& e) {
            std::cerr << "Invalid project request: " << e.what() << '\n'; return 2;
        }
    }
    // Project inputs are read into buffers before the embedded Yosys engine runs.
    if (argc >= 4 && std::string(argv[1]) == "--project") {
        sigflow::rtl::ProjectConfig project;
        const std::string output = argv[2];
        std::string dependencies;
        for (int i = 3; i < argc; ++i) {
            const std::string option = argv[i];
            if (i + 1 >= argc) { std::cerr << "Missing project option value\n"; return 2; }
            const std::string value = argv[++i];
            if (option == "--source") {
                std::string source;
                if (!ReadAll(value.c_str(), &source)) { std::cerr << "Cannot read source: " << value << '\n'; return 2; }
                project.sources.push_back({value, std::move(source)});
            } else if (option == "--include") project.include_dirs.push_back(value);
            else if (option == "--define") project.defines.push_back(value);
            else if (option == "--top") project.top = value;
            else if (option == "--dependencies") dependencies = value;
            else { std::cerr << "Unknown project option: " << option << '\n'; return 2; }
        }
        auto result = sigflow::rtl::GenerateProject(project);
        if (!result.ok) { std::cerr << result.diagnostics; return 1; }
        if (!dependencies.empty()) {
            // The discovery build records include contents. Publish the second
            // build, which consumes only the captured in-memory snapshots.
            project.use_frozen_includes = true;
            project.frozen_includes = result.included_sources;
            auto replay = sigflow::rtl::GenerateProject(project);
            if (!replay.ok) {
                std::cerr << "Frozen project replay failed: " << replay.diagnostics << '\n';
                return 1;
            }
            result.netlist_json = std::move(replay.netlist_json);
            std::string manifest = "[";
            bool first = true;
            for (const auto& include : result.included_sources) {
                std::ifstream file(include.filename); // same text-mode translation as the frontend
                std::ostringstream actual;
                actual << file.rdbuf();
                if (!file || actual.str() != include.contents) {
                    std::cerr << "Include changed during build: " << include.filename << '\n';
                    return 1;
                }
                if (!first) manifest += ',';
                first = false;
                manifest += "{\"path\":" + JsonString(include.filename) +
                            ",\"contents\":" + JsonString(include.contents) + "}";
            }
            manifest += ']';
            if (!WriteAll(dependencies.c_str(), manifest)) return 2;
        }
        return WriteAll(output.c_str(), result.netlist_json) ? 0 : 2;
    }
    // AST 通道：rtl-engine --astmap input.v top out.json
    if (argc == 5 && std::string(argv[1]) == "--astmap") {
        std::string source;
        if (!ReadAll(argv[2], &source)) {
            std::cerr << "Cannot read input\n";
            return 2;
        }
        std::string ast_top = argv[3];
        if (ast_top == "-") ast_top.clear();   // "-" = 导出所有模块
        auto result = sigflow::rtl::DumpAstMap(source, argv[2], ast_top);
        if (!result.ok) {
            std::cerr << result.diagnostics;
            return 1;
        }
        return WriteAll(argv[4], result.astmap_json) ? 0 : 2;
    }

    if (argc != 4) {
        std::cerr << "Usage: rtl-engine input.v top output.json\n"
                     "       rtl-engine --astmap input.v top astmap.json\n"
                     "       rtl-engine --script script.ys [log.txt]\n";
        return 2;
    }
    std::string source;
    if (!ReadAll(argv[1], &source)) {
        std::cerr << "Cannot read input\n";
        return 2;
    }
    auto result = sigflow::rtl::Generate(source, argv[1], argv[2]);
    if (!result.ok) {
        std::cerr << result.diagnostics;
        return 1;
    }
    return WriteAll(argv[3], result.netlist_json) ? 0 : 2;
}

#endif  // RTL_ENGINE_BUILD

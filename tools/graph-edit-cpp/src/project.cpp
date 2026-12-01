#include "graph_edit/project.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <system_error>

#include "engine.h"
#include "source_map.h"
#include "graph_edit/engine.h"

namespace sigflow::graph_edit {
namespace fs = std::filesystem;
namespace {

fs::path Utf8Path(const std::string& raw) {
    try {
        return fs::u8path(raw);
    } catch (...) {
        return fs::path(raw);
    }
}

std::string ToUtf8String(const fs::path& p) {
    const auto u8 = p.generic_u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

constexpr const char* kProjectSchema = "sigflow.sgraph-project/1";
constexpr const char* kEngineName = "SigFlow RTL engine (Yosys 0.49 sources, source subset build)";
const std::vector<std::string> kDefaultPasses = {
    "hierarchy -check -top {top}", "proc", "opt_clean"};

std::string Lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

bool IsIdentifier(const std::string& value) {
    static const std::regex expression(R"(^[A-Za-z_][A-Za-z0-9_$]*$)");
    return std::regex_match(value, expression);
}

bool ValidateRelative(std::string value, std::string* normalized,
                      const std::string& what, std::string* error) {
    if (value.empty() || value.find('\0') != std::string::npos ||
        value.find('"') != std::string::npos) {
        if (error) *error = what + " must be a non-empty relative path without quotes or NUL";
        return false;
    }
    for (unsigned char ch : value) {
        if (ch < 0x20 || ch == 0x7f) {
            if (error) *error = what + " contains a control character";
            return false;
        }
    }
    std::replace(value.begin(), value.end(), '\\', '/');
    if (value.front() == '/' || value.rfind("//", 0) == 0 ||
        std::regex_search(value, std::regex(R"(^[A-Za-z]:)"))) {
        if (error) *error = what + " must be project-relative";
        return false;
    }
    std::vector<std::string> parts;
    std::stringstream stream(value);
    std::string part;
    while (std::getline(stream, part, '/')) {
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (error) *error = what + " contains '..' and could escape project root";
            return false;
        }
        parts.push_back(part);
    }
    if (parts.empty()) {
        if (error) *error = what + " is empty after normalization";
        return false;
    }
    std::string out;
    for (const auto& item : parts) {
        if (!out.empty()) out.push_back('/');
        out += item;
    }
    *normalized = std::move(out);
    return true;
}

bool UnderRoot(const fs::path& root, const fs::path& path) {
    std::error_code ec;
    const fs::path relative = fs::relative(path, root, ec);
    if (ec || relative.empty()) return !ec;
    for (const auto& part : relative) if (part == "..") return false;
    return !relative.is_absolute();
}

bool ResolvePath(const fs::path& root, const std::string& relative,
                 fs::path* resolved, const std::string& what, std::string* error,
                 bool require_exists = true) {
    std::string normalized;
    if (!ValidateRelative(relative, &normalized, what, error)) return false;
    std::error_code ec;
    fs::path candidate = root / Utf8Path(normalized);
    fs::path canonical = require_exists ? fs::canonical(candidate, ec)
                                        : fs::weakly_canonical(candidate, ec);
    if (ec) {
        if (error) *error = "cannot resolve " + what + " '" + relative + "': " + ec.message();
        return false;
    }
    if (!UnderRoot(root, canonical)) {
        if (error) *error = what + " '" + relative + "' escapes project root through a symlink";
        return false;
    }
    *resolved = std::move(canonical);
    return true;
}

bool ReadFile(const fs::path& path, std::string* contents, std::string* error) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        if (error) *error = "cannot read file: " + path.string();
        return false;
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (input.bad()) {
        if (error) *error = "failed while reading file: " + path.string();
        return false;
    }
    *contents = buffer.str();
    return true;
}

std::string RelativePosix(const fs::path& root, const fs::path& path) {
    return ToUtf8String(fs::relative(path, root));
}

struct IncludeDirective {
    std::string value;
    bool conditional = false;
    std::string problem;
    size_t offset = 0;
};

std::vector<IncludeDirective> ScanIncludes(const std::string& text) {
    std::vector<IncludeDirective> result;
    int conditional_depth = 0;
    size_t i = 0;
    while (i < text.size()) {
        if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            i += 2;
            while (i < text.size() && text[i] != '\n') ++i;
            continue;
        }
        if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            i += 2;
            while (i + 1 < text.size() && !(text[i] == '*' && text[i + 1] == '/')) ++i;
            i = std::min(text.size(), i + 2);
            continue;
        }
        if (text[i] == '"') {
            ++i;
            while (i < text.size() && text[i] != '"') {
                if (text[i] == '\\' && i + 1 < text.size()) i += 2;
                else ++i;
            }
            if (i < text.size()) ++i;
            continue;
        }
        if (text[i] != '`') { ++i; continue; }
        const size_t start = i++;
        const size_t name_start = i;
        while (i < text.size() && (std::isalnum(static_cast<unsigned char>(text[i])) ||
                                   text[i] == '_')) ++i;
        const std::string name = text.substr(name_start, i - name_start);
        if (name == "ifdef" || name == "ifndef") { ++conditional_depth; continue; }
        if (name == "endif") { conditional_depth = std::max(0, conditional_depth - 1); continue; }
        if (name != "include") continue;
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
        IncludeDirective directive;
        directive.conditional = conditional_depth > 0;
        directive.offset = start;
        if (i < text.size() && text[i] == '"') {
            const size_t quote = ++i;
            while (i < text.size() && text[i] != '"' && text[i] != '\n') {
                if (text[i] == '\\' && i + 1 < text.size()) i += 2;
                else ++i;
            }
            if (i < text.size() && text[i] == '"') {
                directive.value = text.substr(quote, i - quote);
                ++i;
            } else {
                directive.problem = "unterminated or multiline include path at byte " +
                                    std::to_string(start);
            }
        } else {
            const size_t line_end = text.find('\n', i);
            const size_t end = line_end == std::string::npos ? text.size() : line_end;
            directive.problem = "only quoted include paths are supported at byte " +
                                std::to_string(start) + ": " +
                                text.substr(i, std::min<size_t>(40, end - i));
            i = end;
        }
        result.push_back(std::move(directive));
    }
    return result;
}

std::string JsonCanonical(const nlohmann::json& value) {
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

}  // namespace

nlohmann::json ProjectSnapshot::Summary() const {
    nlohmann::json source_array = nlohmann::json::array();
    for (const auto& file : files) source_array.push_back({{"name", file.path}, {"sha256", file.sha256}});
    nlohmann::json include_array = nlohmann::json::array();
    for (const auto& file : includes) include_array.push_back({{"name", file.path}, {"sha256", file.sha256}});
    nlohmann::json include_mappings = nlohmann::json::array();
    for (const auto& item : include_map)
        include_mappings.push_back({{"source", item.at(0)}, {"directive", item.at(1)},
                                    {"resolved", item.at(2)}});
    nlohmann::json params_json = nlohmann::json::object();
    for (const auto& [name, value] : params) params_json[name] = value;
    nlohmann::json tool_versions_json = nlohmann::json::object();
    for (const auto& [name, value] : tool_versions) tool_versions_json[name] = value;
    // The frozen /1 schema records the synthesis recipe as one string per field
    // (sg_project.freeze_snapshot -> "a; b; c" and "x y"). Keep that shape so a
    // Python-written snapshot and a C++-written snapshot stay field-comparable;
    // the structured lists remain in "passes"/"read_flags".
    std::string passes_text, read_flags_text;
    for (size_t index = 0; index < passes.size(); ++index) {
        if (index) passes_text += "; ";
        passes_text += passes[index];
    }
    for (size_t index = 0; index < read_flags.size(); ++index) {
        if (index) read_flags_text += " ";
        read_flags_text += read_flags[index];
    }
    nlohmann::json synth = {{"id", synth_id}, {"passes", passes_text},
                            {"read_flags", read_flags_text}};
    return {{"schema", schema}, {"id", id}, {"top", top}, {"language", language},
            {"device", device}, {"file_order", files_order}, {"files", source_array},
            {"includes", include_array}, {"include_map", include_mappings},
            {"include_unsupported", include_unsupported},
            {"include_source_overlaps", include_source_overlaps},
            {"macros", defines}, {"incdirs", include_dirs}, {"params", params_json},
            {"libraries", libraries}, {"primitives", primitives},
            {"tool_versions", tool_versions_json},
            {"engine", {{"rtl_engine", kEngineName}}}, {"synth_id", synth_id},
            {"passes", passes}, {"read_flags", read_flags}, {"synth", synth}};
}

bool FreezeProject(const std::string& config_path, ProjectSnapshot* snapshot,
                   std::string* error) {
    try {
        fs::path config_file = fs::canonical(Utf8Path(config_path));
        std::string config_text;
        if (!ReadFile(config_file, &config_text, error)) return false;
        const auto document = nlohmann::json::parse(config_text);
        if (!document.is_object() ||
            document.value("schema", std::string(kProjectSchema)) != kProjectSchema) {
            if (error) *error = "unsupported project configuration schema";
            return false;
        }
        fs::path root = config_file.parent_path();
        if (document.contains("root") && document.at("root").is_string()) {
            fs::path configured_root = Utf8Path(document.at("root").get<std::string>());
            if (configured_root.is_relative()) configured_root = config_file.parent_path() / configured_root;
            root = fs::canonical(configured_root);
        }
        if (!fs::is_directory(root)) {
            if (error) *error = "project root is not a directory";
            return false;
        }
        const auto file_entries = document.value("files", nlohmann::json::array());
        if (!file_entries.is_array() || file_entries.empty()) {
            if (error) *error = "project needs a non-empty files array";
            return false;
        }
        ProjectSnapshot out;
        out.config_path = ToUtf8String(config_file);
        out.root = ToUtf8String(root);
        out.top = document.value("top", std::string{});
        if (!IsIdentifier(out.top)) {
            if (error) *error = "project needs a valid top module identifier";
            return false;
        }
        out.language = document.value("language", std::string("verilog-2005"));
        if (out.language != "verilog-2005" && out.language != "systemverilog" && out.language != "sv") {
            if (error) *error = "language must be verilog-2005 or systemverilog";
            return false;
        }
        out.device = document.value("device", std::string("generic"));
        auto read_ids = [&](const char* field, std::vector<std::string>* target) -> bool {
            const auto values = document.value(field, nlohmann::json::array());
            if (!values.is_array()) {
                if (error) *error = std::string(field) + " must be an array of stable IDs";
                return false;
            }
            static const std::regex stable_id(R"(^[A-Za-z_][A-Za-z0-9_$.:/+-]*$)");
            std::set<std::string> seen;
            for (const auto& value : values) {
                if (!value.is_string()) {
                    if (error) *error = std::string(field) + " entries must be strings";
                    return false;
                }
                const auto id = value.get<std::string>();
                if (!std::regex_match(id, stable_id) || !seen.insert(id).second) {
                    if (error) *error = std::string(field) + " contains an invalid or duplicate ID: " + id;
                    return false;
                }
                target->push_back(id);
            }
            return true;
        };
        if (!read_ids("libraries", &out.libraries) ||
            !read_ids("primitives", &out.primitives)) return false;
        out.tool_versions = {
            {"rtl_engine", sigflow::rtl::EngineVersion()},
            {"yosys_source", "0.49"},
            {"frontend", out.language},
        };
        if (document.contains("tool_versions")) {
            if (!document.at("tool_versions").is_object()) {
                if (error) *error = "tool_versions must be an object of requested version pins";
                return false;
            }
            for (const auto& [tool, requested] : document.at("tool_versions").items()) {
                if (!requested.is_string()) {
                    if (error) *error = "tool_versions values must be strings";
                    return false;
                }
                const auto actual = out.tool_versions.find(tool);
                if (actual == out.tool_versions.end() || actual->second != requested.get<std::string>()) {
                    if (error) *error = "requested tool version does not match the frozen runtime: " + tool;
                    return false;
                }
            }
        }
        const auto synth = document.value("synth", nlohmann::json::object());
        out.synth_id = synth.value("id", std::string("hier-proc-optclean"));
        out.passes = synth.value("passes", kDefaultPasses);
        out.read_flags = synth.value("read_flags", std::vector<std::string>{});
        out.defines = document.value("defines", std::vector<std::string>{});
        const nlohmann::json parameters = document.value("params", nlohmann::json::object());
        for (const auto& [name, value] : parameters.items())
            out.params.emplace_back(name, value.is_string() ? value.get<std::string>() : value.dump());
        std::sort(out.params.begin(), out.params.end());
        static const std::regex parameter_name(R"(^[A-Za-z_][A-Za-z0-9_$]*$)");
        static const std::regex parameter_value(R"(^[A-Za-z0-9_'.+\-]+$)");
        static const std::regex macro_value(R"(^[A-Za-z_][A-Za-z0-9_]*(=[^\s;]*)?$)");
        std::set<std::string> parameter_names;
        for (const auto& [name, value] : out.params) {
            if (!std::regex_match(name, parameter_name) || !parameter_names.insert(name).second ||
                !std::regex_match(value, parameter_value)) {
                if (error) *error = "parameter name/value is not a unique plain Verilog identifier/literal";
                return false;
            }
        }
        for (const auto& macro : out.defines) if (!std::regex_match(macro, macro_value)) {
            if (error) *error = "macro must be NAME or NAME=value without whitespace or semicolons";
            return false;
        }
        if (synth.value("techmap", false) || synth.value("flatten", false)) {
            if (error) *error = "flatten/techmap synthesis is outside the supported graph-edit matrix";
            return false;
        }
        for (const auto& pass : out.passes) {
            if (pass.empty() || pass.find(';') != std::string::npos ||
                pass.find('\n') != std::string::npos || pass.find('\r') != std::string::npos ||
                pass.find("flatten") != std::string::npos || pass.find("techmap") != std::string::npos) {
                if (error) *error = "synthesis pass is empty, compound, or outside the supported matrix";
                return false;
            }
        }
        for (const auto& flag : out.read_flags) {
            if (flag.empty() || flag.find_first_of("\n\r;\"") != std::string::npos) {
                if (error) *error = "read flag is not a single safe plain flag";
                return false;
            }
        }
        std::set<std::string> seen_files;
        std::set<std::string> exact_files;
        const auto draft_document = document.value("source_draft", nlohmann::json::object());
        if (!draft_document.is_object()) { if (error) *error = "source_draft must be an object"; return false; }
        for (const auto& entry : file_entries) {
            if (!entry.is_string()) {
                if (error) *error = "project files must be strings";
                return false;
            }
            std::string normalized;
            if (!ValidateRelative(entry.get<std::string>(), &normalized, "source file", error)) return false;
            if (!seen_files.insert(Lower(normalized)).second) {
                if (error) *error = "duplicate source file: " + normalized;
                return false;
            }
            exact_files.insert(normalized);
            fs::path path;
            if (!ResolvePath(root, normalized, &path, "source file", error)) return false;
            if (!fs::is_regular_file(path)) {
                if (error) *error = "declared source is not a regular file: " + normalized;
                return false;
            }
            std::string contents;
            if (!ReadFile(path, &contents, error)) return false;
            if (draft_document.contains(normalized)) {
                if (!draft_document.at(normalized).is_string()) { if (error) *error = "source_draft values must be strings"; return false; }
                contents = draft_document.at(normalized).get<std::string>();
            }
            out.files_order.push_back(normalized);
            out.files.push_back({normalized, contents, sigflow::sync::Sha256Hex(contents)});
        }
        for (const auto& [name, value] : draft_document.items()) {
            (void)value;
            if (!exact_files.count(name)) {
                if (error) *error = "source_draft references undeclared source file: " + name;
                return false;
            }
        }
        const auto include_entries = document.value("includes", std::vector<std::string>{});
        std::set<std::string> seen_include_dirs;
        for (const auto& include : include_entries) {
            std::string normalized;
            if (!ValidateRelative(include, &normalized, "include directory", error)) return false;
            fs::path directory;
            if (!ResolvePath(root, normalized, &directory, "include directory", error)) return false;
            if (!fs::is_directory(directory)) {
                if (error) *error = "declared include directory does not exist: " + normalized;
                return false;
            }
            if (!seen_include_dirs.insert(Lower(normalized)).second) {
                if (error) *error = "duplicate include directory: " + normalized;
                return false;
            }
            out.include_dirs.push_back(normalized);
        }
        std::map<std::string, std::string> include_contents;
        for (const auto& directory : out.include_dirs) {
            fs::path base;
            if (!ResolvePath(root, directory, &base, "include directory", error)) return false;
            for (fs::recursive_directory_iterator it(base), end; it != end; ++it) {
                if (it->is_symlink()) {
                    fs::path target = fs::canonical(it->path());
                    if (!UnderRoot(root, target)) {
                        if (error) *error = "include symlink escapes project root: " + it->path().string();
                        return false;
                    }
                }
                if (!it->is_regular_file()) continue;
                fs::path canonical = fs::canonical(it->path());
                if (!UnderRoot(root, canonical)) {
                    if (error) *error = "include file escapes project root: " + it->path().string();
                    return false;
                }
                const std::string relative = RelativePosix(root, canonical);
                std::string contents;
                if (!ReadFile(canonical, &contents, error)) return false;
                include_contents.emplace(relative, std::move(contents));
            }
        }
        std::map<std::string, std::string> source_keys;
        for (const auto& source : out.files) source_keys.emplace(Lower(source.path), source.path);
        for (auto it = include_contents.begin(); it != include_contents.end();) {
            const auto source = source_keys.find(Lower(it->first));
            if (source != source_keys.end()) {
                out.include_source_overlaps.push_back(source->second);
                it = include_contents.erase(it);
            } else {
                ++it;
            }
        }
        std::map<std::string, std::string> known;
        for (const auto& file : out.files) known.emplace(Lower(file.path), file.path);
        for (const auto& [name, contents] : include_contents) known.emplace(Lower(name), name);

        std::set<std::string> recorded_mappings;
        std::set<std::string> recorded_unsupported;
        bool include_scan_complete = false;
        for (int round = 0; round < 64; ++round) {
            std::vector<std::pair<std::string, std::string>> pending;
            std::map<std::string, std::string> texts;
            for (const auto& file : out.files) texts[file.path] = file.contents;
            for (const auto& item : include_contents) texts[item.first] = item.second;
            bool any_new = false;
            for (const auto& [source_name, contents] : texts) {
                const auto parent = fs::path(source_name).parent_path().generic_string();
                for (const auto& directive : ScanIncludes(contents)) {
                    if (!directive.problem.empty()) {
                        if (error) *error = source_name + ": " + directive.problem;
                        return false;
                    }
                    std::string include_rel;
                    if (!ValidateRelative(directive.value, &include_rel, "include directive", error))
                        return false;
                    std::vector<std::string> bases{std::string{}};
                    if (!parent.empty() && parent != ".") bases.push_back(parent);
                    bases.insert(bases.end(), out.include_dirs.begin(), out.include_dirs.end());
                    std::string resolved;
                    for (const auto& base : bases) {
                        const std::string candidate = base.empty() ? include_rel : base + "/" + include_rel;
                        const auto known_file = known.find(Lower(candidate));
                        if (known_file != known.end()) { resolved = known_file->second; break; }
                        fs::path candidate_path;
                        std::string ignored;
                        if (ResolvePath(root, candidate, &candidate_path, "include candidate", &ignored) &&
                            fs::is_regular_file(candidate_path)) {
                            resolved = RelativePosix(root, candidate_path);
                            std::string captured;
                            if (!ReadFile(candidate_path, &captured, error)) return false;
                            pending.emplace_back(resolved, std::move(captured));
                            known.emplace(Lower(resolved), resolved);
                            any_new = true;
                            break;
                        }
                    }
                    if (resolved.empty()) {
                        if (error) *error = source_name + ": include \"" + directive.value + "\" resolves to nothing under the project root";
                        return false;
                    }
                    const std::string mapping_key = source_name + "\n" + std::to_string(directive.offset);
                    if (recorded_mappings.insert(mapping_key).second)
                        out.include_map.push_back({source_name, directive.value, resolved});
                    if (directive.conditional) {
                        const std::string warning = source_name + ": conditional include is captured but active branch is not modelled";
                        if (recorded_unsupported.insert(warning).second)
                            out.include_unsupported.push_back(warning);
                    }
                }
            }
            for (auto& [path, contents] : pending) include_contents.emplace(std::move(path), std::move(contents));
            if (!any_new) { include_scan_complete = true; break; }
        }
        if (!include_scan_complete) {
            if (error) *error = "include dependency depth exceeds the 64-file scan limit";
            return false;
        }
        for (const auto& [name, contents] : include_contents)
            out.includes.push_back({name, contents, sigflow::sync::Sha256Hex(contents)});
        std::sort(out.includes.begin(), out.includes.end(), [](const auto& a, const auto& b) { return a.path < b.path; });
        std::sort(out.include_source_overlaps.begin(), out.include_source_overlaps.end());
        nlohmann::json file_hashes = nlohmann::json::array();
        for (const auto& item : out.files) file_hashes.push_back({item.path, item.sha256});
        nlohmann::json include_hashes = nlohmann::json::array();
        for (const auto& item : out.includes) include_hashes.push_back({item.path, item.sha256});
        nlohmann::json mapping = nlohmann::json::array();
        for (const auto& item : out.include_map) mapping.push_back(item);
        nlohmann::json params = nlohmann::json::array();
        for (const auto& item : out.params) params.push_back({item.first, item.second});
        nlohmann::json engine = {{"rtl_engine", kEngineName}};
        nlohmann::json tools_json = nlohmann::json::object();
        for (const auto& [name, value] : out.tool_versions) tools_json[name] = value;
        nlohmann::json id_payload = {
            {"schema", out.schema}, {"files", file_hashes}, {"includes", include_hashes},
            {"include_map", mapping}, {"include_unsupported", out.include_unsupported},
            {"include_source_overlaps", out.include_source_overlaps}, {"top", out.top},
            {"language", out.language}, {"device", out.device},
            {"libraries", out.libraries}, {"primitives", out.primitives},
            {"tool_versions", tools_json}, {"macros", out.defines},
            {"incdirs", out.include_dirs}, {"params", params}, {"engine", engine},
            {"synth_id", out.synth_id}, {"passes", out.passes}, {"read_flags", out.read_flags}};
        out.id = sigflow::sync::Sha256Hex(JsonCanonical(id_payload));
        *snapshot = std::move(out);
        return true;
    } catch (const std::exception& exception) {
        if (error) *error = exception.what();
        return false;
    }
}

bool SynthesizeSnapshot(const ProjectSnapshot& snapshot, std::string* netlist_json,
                        std::string* diagnostics, std::string* astmap_json,
                        const std::function<bool()>& cancelled,
                        std::chrono::steady_clock::time_point deadline,
                        nlohmann::json* pass_executions,
                        nlohmann::json* transformation_events) {
    if (snapshot.device != "generic") {
        if (diagnostics) *diagnostics = "UNSUPPORTED_DEVICE: only the generic device is supported by the S1 synthesis profile";
        return false;
    }
    const auto unsupported_library = std::find_if(snapshot.libraries.begin(), snapshot.libraries.end(),
        [](const std::string& id) { return id != "builtin:yosys" && id != "builtin:generic"; });
    const auto unsupported_primitive = std::find_if(snapshot.primitives.begin(), snapshot.primitives.end(),
        [](const std::string& id) { return id.rfind("builtin:", 0) != 0; });
    if (unsupported_library != snapshot.libraries.end() || unsupported_primitive != snapshot.primitives.end()) {
        if (diagnostics) *diagnostics = "UNSUPPORTED_LIBRARY: external libraries/primitives are frozen in the project snapshot but are not loaded by the S1 generic synthesis profile";
        return false;
    }
    auto cancelled_or_expired = [&] {
        return (cancelled && cancelled()) ||
            (deadline != std::chrono::steady_clock::time_point{} &&
             std::chrono::steady_clock::now() >= deadline);
    };
    if (cancelled_or_expired()) {
        if (diagnostics) *diagnostics = (cancelled && cancelled())
            ? "CANCELLED: frontend request cancelled before elaboration"
            : "TIMEOUT: frontend request deadline expired before elaboration";
        return false;
    }
    sigflow::rtl::ProjectConfig project;
    project.top = snapshot.top;
    project.defines = snapshot.defines;
    project.params = snapshot.params;
    project.passes = snapshot.passes;
    project.read_flags = snapshot.read_flags;
    project.systemverilog = snapshot.language == "systemverilog" || snapshot.language == "sv";
    for (const auto& directory : snapshot.include_dirs)
        project.include_dirs.push_back(ToUtf8String(Utf8Path(snapshot.root) / Utf8Path(directory)));
    project.use_frozen_includes = true;
    // The graph editor reports structural problems as blocking draft issues, so a
    // multi-driver net must not make the project unopenable.
    project.assert_check = false;
    project.capture_astmap = astmap_json != nullptr;
    project.capture_pass_observations = pass_executions != nullptr;
    project.capture_transformation_events = transformation_events != nullptr;
    project.cancelled = cancelled;
    project.deadline = deadline;
    for (const auto& file : snapshot.files)
        project.sources.push_back({ToUtf8String(Utf8Path(snapshot.root) / Utf8Path(file.path)), file.contents, file.path});
    for (const auto& file : snapshot.includes)
        project.frozen_includes.push_back({ToUtf8String(Utf8Path(snapshot.root) / Utf8Path(file.path)), file.contents, file.path, "include"});
    const auto result = sigflow::rtl::GenerateProject(project);
    if (diagnostics) *diagnostics = result.diagnostics;
    if (pass_executions) {
        *pass_executions = nlohmann::json::array();
        for (const auto& pass : result.pass_executions) {
            nlohmann::json observation = {{"arguments", pass.arguments}, {"status", pass.status},
                {"basis", "before-after-name-inventory"}, {"precise", false},
                {"complete_inventory", pass.observations_complete},
                {"appeared", nlohmann::json::array()}, {"disappeared", nlohmann::json::array()}};
            for (const auto& item : pass.appeared)
                observation["appeared"].push_back({{"kind", item.kind}, {"module", item.module}, {"name", item.name}});
            for (const auto& item : pass.disappeared)
                observation["disappeared"].push_back({{"kind", item.kind}, {"module", item.module}, {"name", item.name}});
            pass_executions->push_back(std::move(observation));
        }
    }
    if (transformation_events) {
        *transformation_events = {{"schema", "sigflow.ir/transformation-events/1"},
            {"coverage", "partial-opt-expr-helper"},
            {"truncated", result.transformation_events_truncated},
            {"source_write_authorized", false}, {"events", nlohmann::json::array()}};
        for (const auto& event : result.transformation_events) {
            nlohmann::json item = {{"pass", event.pass}, {"rule", event.rule},
                {"module", event.module}, {"cell", event.cell}, {"cell_type", event.cell_type},
                {"output_port", event.output_port}, {"enclosing_pass_index", event.enclosing_pass_index},
                {"source_hint", event.source_hint}, {"source_hint_evidence", "yosys-src-location-only"},
                {"bit_mapping_complete", event.bit_mapping_complete},
                {"evidence", "instrumented-opt-expr-helper"},
                {"outputs", nlohmann::json::array()}, {"replacements", nlohmann::json::array()}};
            for (const auto& bit : event.outputs)
                item["outputs"].push_back({{"wire", bit.wire}, {"offset", bit.offset}, {"constant", bit.constant}});
            for (const auto& bit : event.replacements)
                item["replacements"].push_back({{"wire", bit.wire}, {"offset", bit.offset}, {"constant", bit.constant}});
            (*transformation_events)["events"].push_back(std::move(item));
        }
    }
    if (!result.ok) return false;
    *netlist_json = result.netlist_json;
    if (astmap_json) *astmap_json = result.astmap_json;
    return true;
}

}  // namespace sigflow::graph_edit

#include "graph_edit/frontend.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <unordered_map>

#include "engine.h"
#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

using Json = nlohmann::json;

struct Token {
    std::string kind;
    size_t start = 0;
    size_t end = 0;
    std::string text;
};

struct MacroDefinition {
    std::string name;
    std::string id;
    std::string file;
    size_t start = 0;
    size_t end = 0;
    bool from_config = false;
    bool conditional = false;
};

std::string SafeUtf8(const std::string& value, size_t limit = 512) {
    std::string out;
    out.reserve(std::min(value.size(), limit));
    for (size_t i = 0; i < value.size() && out.size() < limit;) {
        const auto c = static_cast<unsigned char>(value[i]);
        size_t count = c < 0x80 ? 1 : (c >= 0xc2 && c <= 0xdf ? 2 :
                       (c >= 0xe0 && c <= 0xef ? 3 : (c >= 0xf0 && c <= 0xf4 ? 4 : 0)));
        bool valid = count > 0 && i + count <= value.size();
        for (size_t j = 1; valid && j < count; ++j)
            valid = (static_cast<unsigned char>(value[i + j]) & 0xc0) == 0x80;
        if (valid && count == 3) {
            const auto c1 = static_cast<unsigned char>(value[i + 1]);
            valid = !((c == 0xe0 && c1 < 0xa0) || (c == 0xed && c1 >= 0xa0));
        }
        if (valid && count == 4) {
            const auto c1 = static_cast<unsigned char>(value[i + 1]);
            valid = !((c == 0xf0 && c1 < 0x90) || (c == 0xf4 && c1 >= 0x90));
        }
        if (!valid) {
            out += "\xef\xbf\xbd";
            ++i;
            continue;
        }
        if (out.size() + count > limit) break;
        out.append(value, i, count);
        i += count;
    }
    return out;
}

bool IsIdentStart(unsigned char c) {
    return std::isalpha(c) != 0 || c == '_' || c == '$' || c >= 0x80;
}
bool IsIdentContinue(unsigned char c) {
    return std::isalnum(c) != 0 || c == '_' || c == '$' || c >= 0x80;
}

bool ValidUtf8(const std::string& value) {
    for (size_t i = 0; i < value.size();) {
        const auto c = static_cast<unsigned char>(value[i]);
        const size_t count = c < 0x80 ? 1 : (c >= 0xc2 && c <= 0xdf ? 2 :
                           (c >= 0xe0 && c <= 0xef ? 3 :
                            (c >= 0xf0 && c <= 0xf4 ? 4 : 0)));
        if (count == 0 || i + count > value.size()) return false;
        for (size_t j = 1; j < count; ++j)
            if ((static_cast<unsigned char>(value[i + j]) & 0xc0) != 0x80) return false;
        const auto c1 = count > 1 ? static_cast<unsigned char>(value[i + 1]) : 0;
        const bool invalid_three = count == 3 &&
            ((c == 0xe0 && c1 < 0xa0) || (c == 0xed && c1 >= 0xa0));
        const bool invalid_four = count == 4 &&
            ((c == 0xf0 && c1 < 0x90) || (c == 0xf4 && c1 >= 0x90));
        if (invalid_three || invalid_four) return false;
        i += count;
    }
    return true;
}

struct EncodingInfo {
    std::string encoding;
    size_t bom_bytes = 0;
    std::string newline = "none";
    bool valid_utf8 = true;
};

EncodingInfo InspectEncoding(const std::string& bytes) {
    EncodingInfo info;
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xef &&
        static_cast<unsigned char>(bytes[1]) == 0xbb &&
        static_cast<unsigned char>(bytes[2]) == 0xbf) {
        info.encoding = "utf-8";
        info.bom_bytes = 3;
    } else if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xff &&
               static_cast<unsigned char>(bytes[1]) == 0xfe) {
        info.encoding = "utf-16le";
        info.bom_bytes = 2;
        info.valid_utf8 = false;
    } else if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xfe &&
               static_cast<unsigned char>(bytes[1]) == 0xff) {
        info.encoding = "utf-16be";
        info.bom_bytes = 2;
        info.valid_utf8 = false;
    } else {
        info.encoding = "utf-8";
    }
    if (info.encoding == "utf-8") info.valid_utf8 = ValidUtf8(bytes.substr(info.bom_bytes));
    size_t crlf = 0, lf = 0, cr = 0;
    for (size_t i = info.bom_bytes; i < bytes.size(); ++i) {
        if (bytes[i] == '\r') {
            if (i + 1 < bytes.size() && bytes[i + 1] == '\n') { ++crlf; ++i; }
            else ++cr;
        } else if (bytes[i] == '\n') {
            ++lf;
        }
    }
    const int kinds = (crlf != 0) + (lf != 0) + (cr != 0);
    if (kinds > 1) info.newline = "mixed";
    else if (crlf) info.newline = "crlf";
    else if (lf) info.newline = "lf";
    else if (cr) info.newline = "cr";
    return info;
}

std::vector<Token> Lex(const std::string& bytes, const EncodingInfo& encoding,
                       std::vector<std::pair<std::string, std::string>>* issues) {
    std::vector<Token> out;
    const size_t size = bytes.size();
    auto emit = [&](const char* kind, size_t start, size_t end) {
        out.push_back({kind, start, end, bytes.substr(start, end - start)});
    };
    if (encoding.bom_bytes) emit("bom", 0, encoding.bom_bytes);
    if (encoding.encoding == "utf-16le" || encoding.encoding == "utf-16be") {
        if (encoding.bom_bytes < size) emit("opaque_encoded_text", encoding.bom_bytes, size);
        issues->push_back({"UNSUPPORTED_SOURCE_ENCODING",
            "UTF-16 source bytes are preserved losslessly, but the current Yosys frontend accepts only byte-compatible Verilog text"});
        return out;
    }
    size_t i = encoding.bom_bytes;
    static const std::vector<std::string> operators = {
        "<<<", ">>>", "===", "!==", "**", "<<", ">>", "<=", ">=", "==", "!=",
        "&&", "||", "++", "--", "+:", "-:", "::", "->", "=>", "~&", "~|", "^~", "~^"
    };
    while (i < size) {
        const size_t start = i;
        const unsigned char c = static_cast<unsigned char>(bytes[i]);
        if (std::isspace(c)) {
            while (i < size && std::isspace(static_cast<unsigned char>(bytes[i]))) ++i;
            emit("whitespace", start, i);
            continue;
        }
        if (c == '/' && i + 1 < size && bytes[i + 1] == '/') {
            i += 2;
            while (i < size && bytes[i] != '\n' && bytes[i] != '\r') ++i;
            emit("line_comment", start, i);
            continue;
        }
        if (c == '/' && i + 1 < size && bytes[i + 1] == '*') {
            i += 2;
            while (i + 1 < size && !(bytes[i] == '*' && bytes[i + 1] == '/')) ++i;
            if (i + 1 < size) i += 2;
            else {
                i = size;
                issues->push_back({"UNTERMINATED_COMMENT", "unterminated block comment"});
            }
            emit("block_comment", start, i);
            continue;
        }
        if (c == '"') {
            ++i;
            bool closed = false;
            while (i < size) {
                if (bytes[i] == '\\' && i + 1 < size) { i += 2; continue; }
                if (bytes[i++] == '"') { closed = true; break; }
            }
            if (!closed) issues->push_back({"UNTERMINATED_STRING", "unterminated string literal"});
            emit("string", start, i);
            continue;
        }
        if (c == '`') {
            ++i;
            if (i < size && IsIdentStart(static_cast<unsigned char>(bytes[i]))) {
                while (i < size && IsIdentContinue(static_cast<unsigned char>(bytes[i]))) ++i;
                emit("macro", start, i);
            } else {
                emit("backtick", start, i);
                issues->push_back({"UNKNOWN_PREPROCESSOR_TOKEN", "backtick is not followed by a macro/directive identifier"});
            }
            continue;
        }
        if (c == '\\') {
            ++i;
            while (i < size && !std::isspace(static_cast<unsigned char>(bytes[i]))) ++i;
            emit("escaped_identifier", start, i);
            continue;
        }
        if (IsIdentStart(c)) {
            ++i;
            while (i < size && IsIdentContinue(static_cast<unsigned char>(bytes[i]))) ++i;
            emit("identifier", start, i);
            continue;
        }
        if (std::isdigit(c) || (c == '\'' && i + 1 < size)) {
            ++i;
            while (i < size) {
                const auto n = static_cast<unsigned char>(bytes[i]);
                if (std::isalnum(n) || n == '_' || n == '\'' || n == '?') ++i;
                else break;
            }
            emit("number", start, i);
            continue;
        }
        bool matched = false;
        for (const auto& op : operators) {
            if (bytes.compare(i, op.size(), op) == 0) {
                i += op.size();
                emit("operator", start, i);
                matched = true;
                break;
            }
        }
        if (matched) continue;
        ++i;
        if (c < 0x20 && c != '\r' && c != '\n' && c != '\t') {
            emit("invalid_byte", start, i);
            issues->push_back({"INVALID_SOURCE_BYTE", "control byte outside a comment/string"});
        } else if (c >= 0x80) {
            while (i < size && static_cast<unsigned char>(bytes[i]) >= 0x80) ++i;
            emit("non_ascii_bytes", start, i);
        } else {
            emit("punctuation", start, i);
        }
    }
    return out;
}

// Line/column of a byte offset.
//
// The scan used to restart at byte 0 for every query, and the source IR asks for
// every token of every file, so a design paid O(tokens x file bytes): a 94 KB
// Verilog file with ~20k tokens spent over a second here. The index records the
// line starts once per file and answers each query with a binary search.
class LineIndex {
public:
    explicit LineIndex(const std::string& text) : text_(text) {
        starts_.push_back(0);
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\r') {
                if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
                starts_.push_back(i + 1);
            } else if (text[i] == '\n') {
                starts_.push_back(i + 1);
            }
        }
    }

    std::pair<size_t, size_t> At(size_t offset) const {
        const size_t clamped = std::min(offset, text_.size());
        const auto found = std::upper_bound(starts_.begin(), starts_.end(), clamped);
        const size_t line = static_cast<size_t>(found - starts_.begin());
        // A '\n' that terminates a CRLF pair is reported on the next line: the
        // byte scan consumed it together with the '\r'.
        if (clamped > 0 && clamped < text_.size() && text_[clamped] == '\n' &&
            text_[clamped - 1] == '\r') {
            return {line + 1, 1};
        }
        return {line, clamped - starts_[line - 1] + 1};
    }

private:
    const std::string& text_;
    std::vector<size_t> starts_;
};

std::pair<size_t, size_t> LineColumn(const std::string& text, size_t offset) {
    return LineIndex(text).At(offset);
}

bool IsDirective(const std::string& text) {
    static const std::set<std::string> values = {
        "`define", "`undef", "`include", "`ifdef", "`ifndef", "`elsif", "`else",
        "`endif", "`timescale", "`default_nettype", "`celldefine", "`endcelldefine",
        "`resetall", "`line", "`pragma", "`begin_keywords", "`end_keywords"
    };
    return values.count(text) != 0;
}

std::string StripTicks(const std::string& value) {
    return value.size() > 1 && value.front() == '`' ? value.substr(1) : value;
}

Json MakeDiagnostic(const std::string& code, const std::string& severity,
                    const std::string& stage, const std::string& message,
                    const std::string& file = {}, size_t start = 0, size_t end = 0,
                    size_t line = 0, size_t column = 0) {
    return {{"code", code}, {"severity", severity}, {"stage", stage},
            {"file", file}, {"start", start}, {"end", end},
            {"line", line}, {"column", column}, {"message", message}};
}

std::string StripYosysEscape(const std::string& value) {
    return !value.empty() && value.front() == '\\' ? value.substr(1) : value;
}

bool IsDesignModule(const std::string& type, const Json& modules) {
    return modules.is_object() && modules.contains(type);
}

std::string LowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

std::string NormalizeDiagnosticPath(std::string value) {
    std::replace(value.begin(), value.end(), '\\', '/');
    return LowerAscii(std::move(value));
}

Json ElaborationDiagnostic(const ProjectSnapshot& snapshot, const std::string& log) {
    const auto lower = LowerAscii(log);
    std::string code = "RTL_FRONTEND_ERROR";
    std::string stage = "elaboration";
    if (lower.find("cancelled:") != std::string::npos) code = "CANCELLED";
    else if (lower.find("timeout:") != std::string::npos) code = "TIMEOUT";
    else if (lower.find("unsupported_device:") != std::string::npos) code = "UNSUPPORTED_DEVICE";
    else if (lower.find("unsupported_library:") != std::string::npos) code = "UNSUPPORTED_LIBRARY";
    else if (lower.find("possible_hierarchy_cycle:") != std::string::npos) {
        code = "RTL_HIERARCHY_CYCLE_POSSIBLE";
        stage = "hierarchy";
    } else if (lower.find("recursive_hierarchy:") != std::string::npos) {
        code = "RTL_RECURSIVE_HIERARCHY";
        stage = "hierarchy";
    }
    else if (lower.find("syntax error") != std::string::npos ||
             lower.find("unexpected end of file") != std::string::npos) {
        code = "RTL_SYNTAX_ERROR";
        stage = "parse";
    } else if (lower.find("recursive") != std::string::npos ||
               lower.find("recursion") != std::string::npos) {
        code = "RTL_RECURSIVE_HIERARCHY";
    } else if ((lower.find("module") != std::string::npos ||
                lower.find("cell type") != std::string::npos) &&
               (lower.find("not found") != std::string::npos ||
                lower.find("can't find definition") != std::string::npos ||
                lower.find("unknown module") != std::string::npos ||
                lower.find("not part of the design") != std::string::npos)) {
        code = "RTL_MODULE_NOT_FOUND";
        stage = "hierarchy";
    }

    std::string file;
    size_t line_number = 0;
    std::string message = log;
    std::istringstream lines(log);
    std::string line;
    const std::regex location(R"(^(.+):([0-9]+):\s*ERROR:.*$)");
    while (std::getline(lines, line)) {
        std::smatch match;
        if (!std::regex_match(line, match, location)) continue;
        const auto reported_path = NormalizeDiagnosticPath(match[1].str());
        for (const auto* files : {&snapshot.files, &snapshot.includes}) {
            for (const auto& candidate : *files) {
                const auto logical = NormalizeDiagnosticPath(candidate.path);
                const auto absolute = NormalizeDiagnosticPath(
                    (std::filesystem::path(snapshot.root) / candidate.path).generic_string());
                if (reported_path == logical || reported_path == absolute ||
                    (reported_path.size() > logical.size() &&
                     reported_path.compare(reported_path.size() - logical.size(), logical.size(), logical) == 0)) {
                    file = candidate.path;
                    break;
                }
            }
            if (!file.empty()) break;
        }
        try { line_number = static_cast<size_t>(std::stoull(match[2].str())); }
        catch (...) { line_number = 0; }
        const auto error_at = line.find("ERROR:");
        if (error_at != std::string::npos) message = line.substr(error_at + 7);
        while (!message.empty() && std::isspace(static_cast<unsigned char>(message.front()))) message.erase(message.begin());
        while (!message.empty() && std::isspace(static_cast<unsigned char>(message.back()))) message.pop_back();
        break;
    }
    return MakeDiagnostic(code, "error", stage, message, file, 0, 0, line_number, 0);
}

}  // namespace

FrontendArtifacts BuildFrontendArtifacts(const ProjectSnapshot& snapshot,
                                         const std::function<bool()>& cancelled,
                                         std::chrono::milliseconds timeout) {
    FrontendArtifacts result;
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = timeout.count() > 0 ? started + timeout :
        std::chrono::steady_clock::time_point{};
    auto add_error = [&](const std::string& code, const std::string& stage,
                         const std::string& message) {
        result.diagnostics.push_back(MakeDiagnostic(code, "error", stage, message));
        result.error = message;
    };
    auto interrupted = [&]() {
        if (cancelled && cancelled()) {
            add_error("CANCELLED", "frontend", "frontend request was cancelled; the prior published revision remains active");
            return true;
        }
        if (deadline != std::chrono::steady_clock::time_point{} &&
            std::chrono::steady_clock::now() >= deadline) {
            add_error("TIMEOUT", "frontend", "frontend deadline expired; the prior published revision remains active");
            return true;
        }
        return false;
    };
    std::string active_stage = "snapshot";
    try {
    if (interrupted()) return result;

    active_stage = "elaboration";
    std::string astmap_json;
    std::string diagnostics;
    nlohmann::json pass_executions = nlohmann::json::array();
    nlohmann::json transformation_events = nlohmann::json::object();
    if (!SynthesizeSnapshot(snapshot, &result.netlist_json, &diagnostics, &astmap_json,
                             cancelled, deadline, &pass_executions, &transformation_events)) {
        const auto diagnostic = ElaborationDiagnostic(snapshot,
            diagnostics.empty() ? "embedded RTL frontend failed" : diagnostics);
        result.diagnostics.push_back(diagnostic);
        result.error = diagnostic.value("message", std::string("embedded RTL frontend failed"));
        return result;
    }
    if (interrupted()) return result;

    active_stage = "source-ir";
    Json astmap;
    Json netlist;
    try {
        astmap = Json::parse(astmap_json);
        netlist = Json::parse(result.netlist_json);
    } catch (const std::exception& exception) {
        add_error("FRONTEND_ARTIFACT_INVALID", "frontend",
                  std::string("frontend returned invalid JSON: ") + exception.what());
        return result;
    }
    if (astmap.value("schema", std::string{}) != "sigflow.astmap-project/1" ||
        !astmap.value("nodes", Json::array()).is_array()) {
        add_error("AST_IMPORT_INVALID", "parse", "project AST adapter did not return its frozen schema");
        return result;
    }
    if (astmap.value("truncated", false)) {
        add_error("AST_IMPORT_TRUNCATED", "parse", "syntax import hit its node/depth safety limit; no partial IR is published");
        return result;
    }

    Json source_files = Json::array();
    Json include_files = Json::array();
    Json include_edges = Json::array();
    Json macro_definitions = Json::array();
    Json macro_expansions = Json::array();
    std::map<std::string, std::vector<MacroDefinition>> definitions_by_name;
    std::map<std::string, std::vector<Token>> tokens_by_file;
    std::map<std::string, std::string> text_by_file;
    auto process_file = [&](const FrozenFile& file, bool is_include) {
        const auto encoding = InspectEncoding(file.contents);
        std::vector<std::pair<std::string, std::string>> lexical_issues;
        auto tokens = Lex(file.contents, encoding, &lexical_issues);
        const LineIndex line_index(file.contents);
        Json token_json = Json::array();
        size_t covered = 0;
        for (const auto& token : tokens) {
            const auto [line, column] = line_index.At(token.start);
            const auto display = SafeUtf8(token.text, 512);
            token_json.push_back({{"id", file.path + "#" + std::to_string(token.start) + "-" + std::to_string(token.end)},
                {"kind", token.kind}, {"byte_span", {token.start, token.end}},
                {"line", line}, {"column", column}, {"text", display},
                {"text_truncated", token.text.size() > display.size()}});
            if (token.start != covered || token.end < token.start || token.end > file.contents.size())
                lexical_issues.push_back({"TOKEN_COVERAGE_GAP", "lexer token spans do not partition the original byte buffer"});
            covered = token.end;
        }
        const bool partitioned = covered == file.contents.size() &&
            (file.contents.empty() || (!tokens.empty() && tokens.front().start == 0));
        if (!partitioned)
            lexical_issues.push_back({"TOKEN_COVERAGE_GAP", "lexer did not cover the complete original byte buffer"});

        Json directives = Json::array();
        for (size_t i = 0; i < tokens.size(); ++i) {
            const auto& token = tokens[i];
            if (token.kind != "macro") continue;
            const auto directive = token.text;
            if (directive == "`define") {
                size_t name_i = i + 1;
                while (name_i < tokens.size() &&
                       (tokens[name_i].kind == "whitespace" || tokens[name_i].kind == "line_comment" ||
                        tokens[name_i].kind == "block_comment")) ++name_i;
                if (name_i >= tokens.size() || tokens[name_i].kind != "identifier") {
                    const auto [line, col] = line_index.At(token.start);
                    result.diagnostics.push_back(MakeDiagnostic("MALFORMED_DEFINE", "warning", "source-ir",
                        "macro definition has no plain identifier; spelling is retained without expansion binding",
                        file.path, token.start, token.end, line, col));
                    continue;
                }
                const auto& name = tokens[name_i];
                size_t line_end = file.contents.find_first_of("\r\n", name.end);
                if (line_end == std::string::npos) line_end = file.contents.size();
                MacroDefinition definition{name.text,
                    "macro:" + file.path + ":" + std::to_string(name.start), file.path,
                    name.start, line_end, false, false};
                definitions_by_name[name.text].push_back(definition);
                macro_definitions.push_back({{"id", definition.id}, {"name", definition.name},
                    {"file", file.path}, {"byte_span", {definition.start, definition.end}},
                    {"origin_kind", is_include ? "include_spelling" : "source_spelling"},
                    {"conditional_activity", "not_evaluated"}});
                directives.push_back({{"kind", "define"}, {"file", file.path},
                    {"byte_span", {token.start, line_end}}, {"macro", name.text}});
            } else if (directive == "`include") {
                size_t value_i = i + 1;
                while (value_i < tokens.size() && tokens[value_i].kind == "whitespace") ++value_i;
                std::string include_name;
                size_t include_end = token.end;
                if (value_i < tokens.size() && tokens[value_i].kind == "string") {
                    const auto raw = tokens[value_i].text;
                    include_name = raw.size() >= 2 ? raw.substr(1, raw.size() - 2) : raw;
                    include_end = tokens[value_i].end;
                }
                directives.push_back({{"kind", "include"}, {"file", file.path},
                    {"byte_span", {token.start, include_end}}, {"spelling", include_name}});
            } else if (directive == "`undef") {
                size_t name_i = i + 1;
                while (name_i < tokens.size() && tokens[name_i].kind == "whitespace") ++name_i;
                const std::string name = name_i < tokens.size() ? tokens[name_i].text : std::string{};
                directives.push_back({{"kind", "undef"}, {"file", file.path},
                    {"byte_span", {token.start, name_i < tokens.size() ? tokens[name_i].end : token.end}},
                    {"macro", name}});
            } else if (directive == "`ifdef" || directive == "`ifndef" || directive == "`elsif" ||
                       directive == "`else" || directive == "`endif") {
                directives.push_back({{"kind", "conditional"}, {"directive", directive},
                    {"file", file.path}, {"byte_span", {token.start, token.end}},
                    {"activity", "not_evaluated_by_source-ir"}});
            }
        }
        for (const auto& issue : lexical_issues) {
            result.diagnostics.push_back(MakeDiagnostic(issue.first,
                issue.first == "TOKEN_COVERAGE_GAP" || issue.first == "INVALID_SOURCE_BYTE" ? "error" : "warning",
                "source-ir", issue.second, file.path));
        }

        Json item = {{"path", file.path}, {"sha256", file.sha256},
            {"byte_length", file.contents.size()}, {"encoding", encoding.encoding},
            {"bom_bytes", encoding.bom_bytes}, {"newline", encoding.newline},
            {"utf8_valid", encoding.valid_utf8}, {"lossless", partitioned},
            {"role", is_include ? "include" : "source"},
            {"tokens", std::move(token_json)}, {"directives", std::move(directives)}};
        (is_include ? include_files : source_files).push_back(std::move(item));
        tokens_by_file[file.path] = std::move(tokens);
        text_by_file[file.path] = file.contents;
    };
    for (const auto& file : snapshot.files) process_file(file, false);
    for (const auto& file : snapshot.includes) process_file(file, true);

    for (const auto& macro : snapshot.defines) {
        const auto equal = macro.find('=');
        const auto name = macro.substr(0, equal);
        MacroDefinition definition{name, "config-macro:" + name, "", 0, 0, true, false};
        definitions_by_name[name].push_back(definition);
        macro_definitions.push_back({{"id", definition.id}, {"name", name},
            {"value", equal == std::string::npos ? "1" : macro.substr(equal + 1)},
            {"origin_kind", "build_config"}, {"conditional_activity", "always_active"}});
    }
    for (const auto& [file, tokens] : tokens_by_file) {
        for (const auto& token : tokens) {
            if (token.kind != "macro" || IsDirective(token.text)) continue;
            const auto name = StripTicks(token.text);
            Json candidates = Json::array();
            const auto found = definitions_by_name.find(name);
            if (found != definitions_by_name.end()) {
                for (const auto& def : found->second)
                    candidates.push_back({{"id", def.id}, {"file", def.file},
                        {"byte_span", {def.start, def.end}},
                        {"origin_kind", def.from_config ? "build_config" : "macro_definition"}});
            }
            const auto [line, col] = LineColumn(text_by_file.at(file), token.start);
            const std::string status = candidates.empty() ? "unknown" :
                (candidates.size() == 1 ? "candidate_unique_not_proven_active" : "ambiguous");
            macro_expansions.push_back({{"file", file}, {"name", name},
                {"call_site", {token.start, token.end}}, {"line", line}, {"column", col},
                {"definition_candidates", candidates}, {"resolution", status},
                {"expanded_text", nullptr}, {"reason", "the Yosys frontend is authoritative for expansion; lexical IR does not guess active conditional/undef scope"}});
            if (status != "candidate_unique_not_proven_active")
                result.diagnostics.push_back(MakeDiagnostic("MACRO_EXPANSION_ORIGIN_UNRESOLVED",
                    "warning", "source-ir", "macro use is retained with a non-authoritative origin binding",
                    file, token.start, token.end, line, col));
        }
    }
    for (const auto& include : snapshot.include_map) {
        // ProjectSnapshot stores each mapping as a compact JSON tuple
        // [source, directive, resolved]. Do not call object::value() here:
        // tuple entries are arrays, and value() throws for that JSON type.
        if (!include.is_array() || include.size() != 3 ||
            !include[0].is_string() || !include[1].is_string() ||
            !include[2].is_string()) {
            result.diagnostics.push_back(MakeDiagnostic("INCLUDE_MAP_INVALID", "error",
                "source-ir", "frozen include mapping has an invalid tuple shape"));
            continue;
        }
        include_edges.push_back({{"source", include[0]},
            {"directive", include[1]}, {"resolved", include[2]},
            {"resolution", "frozen"}});
    }
    for (const auto& unsupported : snapshot.include_unsupported)
        result.diagnostics.push_back(MakeDiagnostic("CONDITIONAL_INCLUDE_NOT_MODELLED",
            "warning", "source-ir", unsupported));

    Json ast_nodes = astmap.value("nodes", Json::array());
    // Every AST node used to walk all tokens of its file to find the macro uses
    // that overlap its byte span: O(nodes x tokens), which on a real CPU design
    // is tens of millions of comparisons. The macro tokens are indexed once per
    // file, in span order, so a node only visits the tokens that can overlap it.
    std::map<std::string, std::vector<const Token*>> macro_tokens_by_file;
    for (const auto& [file, tokens] : tokens_by_file) {
        std::vector<const Token*> macros;
        for (const auto& token : tokens) {
            if (token.kind == "macro" && !IsDirective(token.text)) macros.push_back(&token);
        }
        macro_tokens_by_file.emplace(file, std::move(macros));
    }
    for (auto& node : ast_nodes) {
        const auto file = node.value("file", std::string{});
        const size_t start = node.value("start", static_cast<size_t>(0));
        const size_t end = node.value("end", start);
        Json macro_refs = Json::array();
        const auto macros = macro_tokens_by_file.find(file);
        if (macros != macro_tokens_by_file.end() && !macros->second.empty()) {
            const auto& all = macros->second;
            // Tokens are disjoint and ordered by start: the ones beginning before
            // `end` are a prefix, and only the tail of that prefix reaches `start`.
            const size_t limit = static_cast<size_t>(
                std::lower_bound(all.begin(), all.end(), end,
                                 [](const Token* token, size_t value) {
                                     return token->start < value;
                                 }) -
                all.begin());
            size_t first = limit;
            while (first > 0 && all[first - 1]->end > start) --first;
            for (size_t index = first; index < limit; ++index) {
                const auto& token = *all[index];
                const auto macro_name = StripTicks(token.text);
                Json candidates = Json::array();
                const auto defs = definitions_by_name.find(macro_name);
                if (defs != definitions_by_name.end()) for (const auto& def : defs->second)
                    candidates.push_back(def.id);
                macro_refs.push_back({{"name", macro_name},
                    {"call_site", {token.start, token.end}},
                    {"definition_candidates", candidates}});
            }
        }
        const bool located = node.value("span_status", std::string{}) == "byte";
        node["origin"] = {{"kind", !located ? "unknown" :
            (!macro_refs.empty() ? "macro_expansion" :
             (node.value("origin_kind", std::string{}) == "include" ? "include_spelling" : "source_spelling"))},
            {"file", file}, {"byte_span", located ? Json::array({start, end}) : Json(nullptr)},
            {"macro_refs", std::move(macro_refs)},
            {"editable", located && node.value("origin_kind", std::string{}) != "unknown"}};
        const auto kind = node.value("kind", std::string{});
        const bool simple_semantic = kind == "AST_ASSIGN" || kind == "AST_ASSIGN_EQ" ||
            kind == "AST_IDENTIFIER" || kind == "AST_CONSTANT" || kind == "AST_ADD" ||
            kind == "AST_SUB" || kind == "AST_MUL" || kind == "AST_BIT_AND" ||
            kind == "AST_BIT_OR" || kind == "AST_BIT_XOR" || kind == "AST_LOGIC_AND" ||
            kind == "AST_LOGIC_OR" || kind == "AST_EQ" || kind == "AST_NE" ||
            kind == "AST_LT" || kind == "AST_LE" || kind == "AST_GT" || kind == "AST_GE" ||
            kind == "AST_RANGE" || kind == "AST_CONCAT" || kind == "AST_PARTSELECT" ||
            kind == "AST_POSEDGE" || kind == "AST_NEGEDGE";
        node["semantic_import"] = simple_semantic ? "typed_frontend_node" : "preserved_read_only_syntax";
        node["editable_in_s1"] = false;
    }

    result.source_ir = {{"schema", "sigflow.source-ir/1"},
        {"snapshot_id", snapshot.id}, {"language", snapshot.language},
        {"configuration_digest", snapshot.id},
        {"files", source_files}, {"includes", include_files},
        {"include_edges", include_edges}, {"macro_definitions", macro_definitions},
        {"macro_expansions", macro_expansions}, {"syntax_nodes", ast_nodes},
        {"ast_schema", "sigflow.astmap-project/1"}, {"tool_versions", snapshot.tool_versions}};

    active_stage = "semantic-ir";
    Json net_modules = netlist.value("modules", Json::object());
    if (!net_modules.is_object() || net_modules.empty()) {
        add_error("ELABORATION_NO_MODULES", "elaboration", "embedded frontend returned no elaborated module definitions");
        return result;
    }
    Json definitions = Json::array();
    // Cell parameter bindings from the AST projection.
    //
    // The netlist drops the binding once a cell is specialised, and the derived
    // module name carries a hash rather than the values, so the parse tree is the
    // only honest source. Two rules keep this from inventing facts:
    //   * a binding is keyed by (source module, cell name). A cell name alone is
    //     ambiguous: two modules may both instantiate `u0`, and a derived module is
    //     not the source module;
    //   * a value is only published when it is a *literal* that decodes exactly
    //     under Verilog's width and sign rules. Anything else (an expression, x/z,
    //     an unparsable suffix) is omitted and listed as unproven, so a consumer
    //     cannot fall back to a default and publish a wrong width.
    struct AstCellParameters {
        Json proven = Json::object();
        std::vector<std::string> unproven;
        bool duplicate = false;
    };
    std::map<std::string, std::map<std::string, AstCellParameters>> ast_cell_parameters;

    // Parses a plain decimal token such as `4` (used for a literal's size).
    const auto parse_size_token = [](const std::string& text, std::int64_t* value) -> bool {
        if (text.empty() || text.size() > 3) return false;
        std::int64_t parsed = 0;
        for (const char character : text) {
            if (std::isdigit(static_cast<unsigned char>(character)) == 0) return false;
            parsed = parsed * 10 + (character - '0');
        }
        *value = parsed;
        return true;
    };

    // Verilog literal decoding: [size]'[s]<base><digits>, or a plain decimal.
    // `_` is only allowed between digits; every character must be consumed.
    const auto decode_constant = [&parse_size_token](const std::string& text,
                                                  std::int64_t* value) -> bool {
        std::string cleaned;
        for (std::size_t index = 0; index < text.size(); ++index) {
            const char character = text[index];
            if (character == ' ' || character == '\t' || character == '\r' ||
                character == '\n') {
                continue;
            }
            if (character == '_') {
                const bool between_digits =
                    index > 0 && index + 1 < text.size() &&
                    std::isxdigit(static_cast<unsigned char>(text[index - 1])) != 0 &&
                    std::isxdigit(static_cast<unsigned char>(text[index + 1])) != 0;
                if (!between_digits) return false;
                continue;
            }
            cleaned.push_back(character);
        }
        if (cleaned.empty()) return false;
        const auto quote = cleaned.find('\'');
        std::int64_t size = 0;
        bool is_signed = false;
        std::string digits;
        int base = 10;
        if (quote == std::string::npos) {
            // plain decimal, optionally signed
            std::size_t position = (!cleaned.empty() && (cleaned[0] == '-' || cleaned[0] == '+'))
                                       ? 1
                                       : 0;
            if (position >= cleaned.size()) return false;
            for (std::size_t index = position; index < cleaned.size(); ++index) {
                if (std::isdigit(static_cast<unsigned char>(cleaned[index])) == 0) return false;
            }
            digits = cleaned;
        } else {
            const std::string head = cleaned.substr(0, quote);
            if (!head.empty()) {
                if (!parse_size_token(head, &size)) return false;
                if (size <= 0 || size > 64) return false;
            }
            std::string rest = cleaned.substr(quote + 1);
            if (rest.empty()) return false;
            if (rest.front() == 's' || rest.front() == 'S') {
                is_signed = true;
                rest.erase(rest.begin());
            }
            if (head.empty() && !is_signed) {
                // unsized literal such as 'b101: 32 bit in Verilog
                size = 32;
            } else if (head.empty()) {
                size = 32;
            }
            if (rest.empty()) return false;
            const char base_character =
                static_cast<char>(std::tolower(static_cast<unsigned char>(rest.front())));
            if (base_character == 'b') base = 2;
            else if (base_character == 'o') base = 8;
            else if (base_character == 'd') base = 10;
            else if (base_character == 'h') base = 16;
            else return false;
            digits = rest.substr(1);
            if (digits.empty()) return false;
        }
        std::uint64_t accumulated = 0;
        for (const char digit : digits) {
            int digit_value = -1;
            if (std::isdigit(static_cast<unsigned char>(digit)) != 0) {
                digit_value = digit - '0';
            } else if (std::isxdigit(static_cast<unsigned char>(digit)) != 0) {
                digit_value = std::tolower(static_cast<unsigned char>(digit)) - 'a' + 10;
            } else {
                return false;  // x, z, ?, or rubbish
            }
            if (digit_value >= base) return false;
            if (accumulated > (std::numeric_limits<std::uint64_t>::max() -
                               static_cast<std::uint64_t>(digit_value)) /
                                  static_cast<std::uint64_t>(base)) {
                return false;
            }
            accumulated = accumulated * static_cast<std::uint64_t>(base) +
                          static_cast<std::uint64_t>(digit_value);
        }
        if (size <= 0) size = 32;
        // Verilog truncates a sized literal to its width and sign extends when the
        // literal is signed. Both are applied here, so 4'shF is -1 and 8'hFF is 255.
        const std::uint64_t mask =
            size >= 64 ? ~std::uint64_t{0} : ((std::uint64_t{1} << size) - 1);
        const std::uint64_t trimmed = accumulated & mask;
        if (is_signed && size < 64 && ((trimmed >> (size - 1)) & 1u) != 0) {
            *value = static_cast<std::int64_t>(trimmed | ~mask);
        } else {
            *value = static_cast<std::int64_t>(trimmed);
        }
        return true;
    };

    std::set<std::string> seen_cells;
    for (const auto& node : ast_nodes) {
        if (!node.is_object()) continue;
        if (node.value("kind", std::string{}) != "AST_CELL") continue;
        const std::string cell_name = node.value("name", std::string{});
        const std::string source_module = node.value("module", std::string{});
        if (cell_name.empty() || source_module.empty()) continue;
        const std::string key = source_module + "\x1f" + cell_name;
        AstCellParameters& binding = ast_cell_parameters[source_module][cell_name];
        if (!seen_cells.insert(key).second) {
            binding.duplicate = true;
            continue;
        }
        const int cell_id = node.value("id", -1);
        for (const auto& paraset : ast_nodes) {
            if (!paraset.is_object()) continue;
            if (paraset.value("parent", -1) != cell_id) continue;
            if (paraset.value("kind", std::string{}) != "AST_PARASET") continue;
            const std::string parameter = paraset.value("name", std::string{});
            if (parameter.empty()) continue;
            const int paraset_id = paraset.value("id", -1);
            bool proven = false;
            for (const auto& literal : ast_nodes) {
                if (!literal.is_object()) continue;
                if (literal.value("parent", -1) != paraset_id) continue;
                if (literal.value("kind", std::string{}) != "AST_CONSTANT") continue;
                std::int64_t decoded = 0;
                if (!decode_constant(literal.value("text", std::string{}), &decoded)) break;
                binding.proven[parameter] = decoded;
                proven = true;
                break;
            }
            if (!proven) binding.unproven.push_back(parameter);
        }
    }

    Json instances = Json::array();
    Json primitive_cells = Json::array();
    std::set<std::string> known_types;
    for (auto it = net_modules.begin(); it != net_modules.end(); ++it)
        known_types.insert(StripYosysEscape(it.key()));
    for (auto it = net_modules.begin(); it != net_modules.end(); ++it) {
        const auto name = StripYosysEscape(it.key());
        const Json& module = it.value();
        Json ports = Json::array();
        const Json port_map = module.value("ports", Json::object());
        if (port_map.is_object()) for (auto port = port_map.begin(); port != port_map.end(); ++port) {
            const auto port_name = StripYosysEscape(port.key());
            const auto& value = port.value();
            ports.push_back({{"name", port_name},
                {"direction", value.value("direction", std::string("unknown"))},
                {"bits", value.value("bits", Json::array())},
                {"width", value.value("bits", Json::array()).size()}});
        }
        Json cells = Json::array();
        const Json cell_map = module.value("cells", Json::object());
        if (cell_map.is_object()) for (auto cell = cell_map.begin(); cell != cell_map.end(); ++cell) {
            const auto cell_name = StripYosysEscape(cell.key());
            const auto& value = cell.value();
            const auto type = StripYosysEscape(value.value("type", std::string{}));
            const bool hierarchical = known_types.count(type) != 0;
            Json connections = value.value("connections", Json::object());
            Json directions = value.value("port_directions", Json::object());
            Json params = value.value("parameters", Json::object());
            Json unproven_parameters = Json::array();
            if (params.empty()) {
                // Resolve the *source* module of this netlist module, then look the
                // cell up under (source module, cell name). A bare cell name would
                // let two modules that both use `u0` overwrite each other.
                std::string source_module = StripYosysEscape(
                    module.value("attributes", Json::object()).value("hdlname", std::string{}));
                if (source_module.empty()) {
                    if (name.rfind("$paramod", 0) != 0) {
                        source_module = name;
                    } else {
                        const auto separator = name.find('\\');
                        if (separator != std::string::npos) {
                            source_module = name.substr(separator + 1);
                            const auto next = source_module.find('\\');
                            if (next != std::string::npos) {
                                source_module = source_module.substr(0, next);
                            }
                        }
                    }
                }
                if (!source_module.empty()) {
                    const auto module_bindings = ast_cell_parameters.find(source_module);
                    if (module_bindings != ast_cell_parameters.end()) {
                        const auto cell_binding = module_bindings->second.find(cell_name);
                        if (cell_binding != module_bindings->second.end() &&
                            !cell_binding->second.duplicate) {
                            params = cell_binding->second.proven;
                            unproven_parameters = cell_binding->second.unproven;
                        }
                    }
                }
            }
            Json cell_record = {{"name", cell_name}, {"type", type},
                {"hierarchical", hierarchical}, {"connections", connections},
                {"port_directions", directions}, {"parameters", params},
                {"attributes", value.value("attributes", Json::object())}};
            cells.push_back(cell_record);
            if (hierarchical) {
                instances.push_back({{"definition", name}, {"name", cell_name},
                    {"module_ref", type}, {"parameter_values", params},
                    {"parameter_unproven", unproven_parameters},
                    {"port_bindings", connections}, {"port_directions", directions},
                    {"origin", value.value("attributes", Json::object()).value("src", Json())}});
            } else {
                primitive_cells.push_back({{"definition", name}, {"name", cell_name},
                    {"type", type}, {"connections", connections},
                    {"port_directions", directions}});
            }
        }
        definitions.push_back({{"name", name},
            {"kind", module.value("attributes", Json::object()).value("blackbox", Json()) == Json() ? "module" : "blackbox"},
            {"ports", ports},
            {"parameters", module.value("parameter_default_values", Json::object())},
            {"cells", cells}, {"attributes", module.value("attributes", Json::object())}});
    }
    Json expressions = Json::array();
    Json processes = Json::array();
    Json generate = Json::array();
    Json opaque = Json::array();
    static const std::set<std::string> expr_kinds = {
        "AST_IDENTIFIER", "AST_CONSTANT", "AST_ADD", "AST_SUB", "AST_MUL", "AST_DIV",
        "AST_MOD", "AST_BIT_AND", "AST_BIT_OR", "AST_BIT_XOR", "AST_LOGIC_AND",
        "AST_LOGIC_OR", "AST_EQ", "AST_NE", "AST_LT", "AST_LE", "AST_GT", "AST_GE",
        "AST_TERNARY", "AST_CONCAT", "AST_REPLICATE", "AST_RANGE", "AST_SELFSZ",
        "AST_TO_SIGNED", "AST_TO_UNSIGNED", "AST_TO_BITS", "AST_POS", "AST_NEG",
        "AST_BIT_NOT", "AST_LOGIC_NOT", "AST_REDUCE_AND", "AST_REDUCE_OR", "AST_REDUCE_XOR",
        "AST_PARTSELECT", "AST_IDENTIFIER", "AST_RANGE", "AST_SHIFT", "AST_SHIFTX"
    };
    static const std::set<std::string> process_kinds = {
        "AST_ALWAYS", "AST_INITIAL", "AST_CASE", "AST_BLOCK", "AST_ASSIGN_LE",
        "AST_ASSIGN_EQ", "AST_COND", "AST_FOR", "AST_WHILE", "AST_REPEAT",
        "AST_FUNCTION", "AST_TASK", "AST_MEMWR", "AST_MEMRD"
    };
    static const std::set<std::string> generate_kinds = {
        "AST_GENFOR", "AST_GENIF", "AST_GENSWITCH", "AST_GENBLOCK", "AST_GENVAR"
    };
    for (const auto& node : ast_nodes) {
        const auto kind = node.value("kind", std::string{});
        if (expr_kinds.count(kind)) expressions.push_back(node);
        else if (process_kinds.count(kind)) processes.push_back(node);
        else if (generate_kinds.count(kind)) generate.push_back(node);
        else if (kind.rfind("AST_", 0) == 0 && kind != "AST_DESIGN" && kind != "AST_MODULE" &&
                 kind != "AST_WIRE" && kind != "AST_PARAMETER" && kind != "AST_LOCALPARAM" &&
                 kind != "AST_PORTLIST" && kind != "AST_PORT") {
            opaque.push_back({{"kind", kind}, {"node_id", node.value("id", -1)},
                {"file", node.value("file", std::string{})},
                {"byte_span", node.value("origin", Json::object()).value("byte_span", Json())},
                {"preserved", true}, {"editable", false}});
            result.diagnostics.push_back(MakeDiagnostic("SEMANTIC_FAMILY_READ_ONLY", "warning",
                "semantic-ir", "syntax family is preserved losslessly but remains read-only until its semantic edit rules are implemented",
                node.value("file", std::string{}), node.value("start", size_t{0}),
                node.value("end", size_t{0}), node.value("line", size_t{0}),
                node.value("column", size_t{0})));
        }
    }
    Json hierarchy_paths = Json::array();
    const std::string top = StripYosysEscape(snapshot.top);
    std::function<void(const std::string&, const std::string&, std::set<std::string>, int)> walk_hierarchy;
    walk_hierarchy = [&](const std::string& definition, const std::string& path,
                         std::set<std::string> active, int depth) {
        if (depth > 128 || active.count(definition)) return;
        active.insert(definition);
        hierarchy_paths.push_back({{"definition", definition}, {"instance_path", path}});
        auto module_it = net_modules.end();
        for (auto it = net_modules.begin(); it != net_modules.end(); ++it) {
            if (StripYosysEscape(it.key()) == definition) { module_it = it; break; }
        }
        if (module_it == net_modules.end()) return;
        const auto cells = module_it.value().value("cells", Json::object());
        if (!cells.is_object()) return;
        for (auto cell = cells.begin(); cell != cells.end(); ++cell) {
            const auto type = StripYosysEscape(cell.value().value("type", std::string{}));
            if (!known_types.count(type)) continue;
            const auto inst = StripYosysEscape(cell.key());
            walk_hierarchy(type, path.empty() ? inst : path + "/" + inst, active, depth + 1);
        }
    };
    walk_hierarchy(top, "", {}, 0);

    // Yosys keeps source-level assignment widths on AST leaves. Materialize
    // the otherwise implicit LHS/RHS size adaptation as a semantic node so a
    // later writer never has to guess whether a resize was intentional.
    Json implicit_conversions = Json::array();
    std::map<int, std::vector<const Json*>> children_by_parent;
    for (const auto& node : ast_nodes) {
        if (node.contains("parent") && node["parent"].is_number_integer() &&
            node["parent"].get<int>() >= 0)
            children_by_parent[node["parent"].get<int>()].push_back(&node);
    }
    for (const auto& assignment : ast_nodes) {
        const auto kind = assignment.value("kind", std::string{});
        if (kind != "AST_ASSIGN" && kind != "AST_ASSIGN_EQ" && kind != "AST_ASSIGN_LE") continue;
        const int assignment_id = assignment.value("id", -1);
        const auto child_it = children_by_parent.find(assignment_id);
        if (child_it == children_by_parent.end()) continue;
        auto children = child_it->second;
        std::sort(children.begin(), children.end(), [](const Json* a, const Json* b) {
            return a->value("id", -1) < b->value("id", -1);
        });
        if (children.size() < 2) continue;
        const auto* lhs = children[0];
        const auto* rhs = children[1];
        if (!lhs->contains("width") || !rhs->contains("width") ||
            !(*lhs)["width"].is_number_integer() || !(*rhs)["width"].is_number_integer()) continue;
        const int lhs_width = (*lhs)["width"].get<int>();
        const int rhs_width = (*rhs)["width"].get<int>();
        if (lhs_width <= 0 || rhs_width <= 0 || lhs_width == rhs_width) continue;
        const bool is_signed = rhs->value("signed", false);
        const std::string adaptation = lhs_width < rhs_width ? "truncate" :
            (is_signed ? "sign_extend" : "zero_extend");
        implicit_conversions.push_back({
            {"id", "implicit-conversion:" + std::to_string(assignment_id)},
            {"kind", adaptation}, {"context", "assignment"},
            {"assignment_node", assignment_id},
            {"source_expression", rhs->value("id", -1)},
            {"target_expression", lhs->value("id", -1)},
            {"from_width", rhs_width}, {"to_width", lhs_width},
            {"source_signed", is_signed},
            {"origin", assignment.value("origin", Json::object())},
            {"semantic_rule", "Verilog assignment context sizing; explicit in Semantic IR"}});
    }

    result.semantic_ir = {{"schema", "sigflow.semantic-ir/1"},
        {"snapshot_id", snapshot.id}, {"configuration_digest", snapshot.id},
        {"language", snapshot.language}, {"design", {{"top", top}, {"device", snapshot.device}}},
        {"definitions", definitions}, {"instances", instances},
        {"hierarchy_paths", hierarchy_paths}, {"primitive_cells", primitive_cells},
        {"expressions", expressions}, {"processes", processes},
        {"generate_constructs", generate}, {"implicit_conversions", implicit_conversions},
        {"opaque_syntax", opaque},
        {"source_ir_schema", "sigflow.source-ir/1"},
        {"elaboration", {{"engine", snapshot.tool_versions},
            {"pipeline_id", snapshot.synth_id}, {"passes", snapshot.passes},
            {"executed_passes", pass_executions},
            {"transformation_events", transformation_events},
            {"pass_evidence_scope", "execution-only; no object-level provenance"},
            {"read_flags", snapshot.read_flags}, {"libraries", snapshot.libraries},
            {"primitives", snapshot.primitives}, {"preserves_hierarchy", true}}},
        {"diagnostics", result.diagnostics}};
    for (const auto& file : snapshot.files) {
        const auto encoding = InspectEncoding(file.contents);
        if (!encoding.valid_utf8 && encoding.encoding != "utf-16le" && encoding.encoding != "utf-16be")
            result.diagnostics.push_back(MakeDiagnostic("INVALID_UTF8_SOURCE", "warning", "source-ir",
                "source contains invalid UTF-8 bytes; raw bytes remain lossless but text display uses replacement characters",
                file.path));
    }
    result.source_ir["diagnostics"] = result.diagnostics;
    result.semantic_ir["diagnostics"] = result.diagnostics;
    result.semantic_ir["macro_expansions"] = macro_expansions;
    result.semantic_ir["status"] = "imported";
    if (std::any_of(result.diagnostics.begin(), result.diagnostics.end(), [](const Json& item) {
            return item.value("severity", std::string{}) == "error";
        })) {
        result.error = "source/semantic IR contains a structural import error";
        return result;
    }
    result.ok = true;
    return result;
    } catch (const std::exception& exception) {
        add_error("FRONTEND_EXCEPTION", active_stage,
                  std::string("frontend artifact construction failed: ") + exception.what());
        return result;
    } catch (...) {
        add_error("FRONTEND_EXCEPTION", active_stage,
                  "frontend artifact construction failed with an unknown exception");
        return result;
    }
}

}  // namespace sigflow::graph_edit

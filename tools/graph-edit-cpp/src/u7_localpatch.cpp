#include "graph_edit/u7_localpatch.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include "graph_edit/u2_source.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kLocalPatchSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

// A UTF-8 validation that is strict about truncation: a partial sequence at the end is
// invalid, because a patch must never leave half a character behind.
bool ValidUtf8(const std::string& text) {
    std::size_t index = 0;
    while (index < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[index]);
        int extra = 0;
        if (lead < 0x80) extra = 0;
        else if ((lead & 0xE0) == 0xC0) extra = 1;
        else if ((lead & 0xF0) == 0xE0) extra = 2;
        else if ((lead & 0xF8) == 0xF0) extra = 3;
        else return false;
        if (index + extra >= text.size()) return false;
        for (int offset = 1; offset <= extra; ++offset) {
            const unsigned char next = static_cast<unsigned char>(text[index + offset]);
            if ((next & 0xC0) != 0x80) return false;
        }
        index += static_cast<std::size_t>(extra) + 1;
    }
    return true;
}

int CountCrlf(const std::string& text) {
    int count = 0;
    for (std::size_t index = 0; index + 1 < text.size(); ++index) {
        if (text[index] == '\r' && text[index + 1] == '\n') ++count;
    }
    return count;
}

int CountLoneLf(const std::string& text) {
    int count = 0;
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] != '\n') continue;
        if (index > 0 && text[index - 1] == '\r') continue;
        ++count;
    }
    return count;
}

// A token boundary that understands escaped identifiers: `\a.b ` starts with a backslash
// and ends at the first space, so a search for `.` must not split it.
bool IsIdentChar(char ch) {
    const unsigned char byte = static_cast<unsigned char>(ch);
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
           (byte >= '0' && byte <= '9') || ch == '_' || ch == '$';
}

std::string Trim(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' ||
                           text[begin] == '\r' || text[begin] == '\n')) {
        ++begin;
    }
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                           text[end - 1] == '\r' || text[end - 1] == '\n')) {
        --end;
    }
    return text.substr(begin, end - begin);
}

// The first occurrence of `needle` inside [start, end), not inside an escaped identifier.
std::size_t FindOutsideEscape(const std::string& text, const std::string& needle,
                              std::size_t start, std::size_t end) {
    if (needle.empty() || end > text.size() || start >= end) return std::string::npos;
    bool escaped = false;
    for (std::size_t index = start; index + needle.size() <= end; ++index) {
        const char ch = text[index];
        if (escaped) {
            // An escaped identifier ends at whitespace.
            if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') escaped = false;
            continue;
        }
        if (ch == '\\') {
            escaped = true;
            continue;
        }
        if (text.compare(index, needle.size(), needle) == 0) return index;
    }
    return std::string::npos;
}

// The *last* occurrence in a span.  For a named binding `.p(sig)` the signal is the last
// thing in the span; the port name comes first and must not be mistaken for it.
std::size_t FindLastOutsideEscape(const std::string& text, const std::string& needle,
                                  std::size_t start, std::size_t end) {
    if (needle.empty() || end > text.size() || start >= end) return std::string::npos;
    std::size_t found = std::string::npos;
    bool escaped = false;
    for (std::size_t index = start; index + needle.size() <= end; ++index) {
        const char ch = text[index];
        if (escaped) {
            if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') escaped = false;
            continue;
        }
        if (ch == '\\') {
            escaped = true;
            continue;
        }
        if (text.compare(index, needle.size(), needle) == 0) found = index;
    }
    return found;
}

const SourceBinding* BindingAt(const SourceInstance& instance, const std::string& port,
                               int position) {
    if (position >= 0) {
        if (position < static_cast<int>(instance.bindings.size())) {
            return &instance.bindings[static_cast<std::size_t>(position)];
        }
        return nullptr;
    }
    for (const auto& binding : instance.bindings) {
        if (binding.port == port) return &binding;
    }
    return nullptr;
}

}  // namespace

Json TextFacts(const std::string& text) {
    const int crlf = CountCrlf(text);
    const int lone_lf = CountLoneLf(text);
    std::string line_ending = "lf";
    if (crlf > 0 && lone_lf == 0) line_ending = "crlf";
    else if (crlf > 0 && lone_lf > 0) line_ending = "mixed";
    return {{"schema", kLocalPatchSchema},
            {"ok", true},
            {"bytes", static_cast<int>(text.size())},
            {"line_ending", line_ending},
            {"counts", {{"crlf", crlf}, {"lone_lf", lone_lf}}},
            {"utf8_valid", ValidUtf8(text)},
            {"bom", text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF}};
}

Json ApplySpanPatch(const std::string& before, std::size_t start, std::size_t end,
                    const std::string& replacement) {
    if (start > end || end > before.size()) {
        return Refusal("patch.out_of_range",
                       "the span " + std::to_string(start) + ".." + std::to_string(end) +
                           " is outside a text of " + std::to_string(before.size()) +
                           " bytes");
    }
    if (!ValidUtf8(before)) {
        return Refusal("patch.invalid_utf8", "the file is not valid UTF-8; patching it "
                                            "byte-wise would risk splitting a character");
    }
    if (!ValidUtf8(replacement)) {
        return Refusal("patch.invalid_utf8", "the replacement is not valid UTF-8");
    }
    // Line endings are part of the file's contract: a CRLF file must not receive a lone LF.
    const Json facts = TextFacts(before);
    const std::string line_ending = facts.value("line_ending", "lf");
    if (line_ending == "crlf" && CountLoneLf(replacement) > 0) {
        return Refusal("patch.line_ending_changed",
                       "the file uses CRLF and the replacement contains a lone LF");
    }
    const std::string after = before.substr(0, start) + replacement + before.substr(end);
    // The audit: the prefix and the suffix must be byte-identical.
    const std::string prefix = before.substr(0, start);
    const std::string suffix = before.substr(end);
    const bool prefix_ok = after.compare(0, prefix.size(), prefix) == 0;
    const bool suffix_ok =
        prefix.size() + replacement.size() <= after.size() &&
        after.compare(prefix.size() + replacement.size(), suffix.size(), suffix) == 0;
    return {{"schema", kLocalPatchSchema},
            {"ok", true},
            {"text", after},
            {"span", {{"start", static_cast<int>(start)},
                      {"end", static_cast<int>(end)},
                      {"replaced_bytes", static_cast<int>(end - start)},
                      {"replacement_bytes", static_cast<int>(replacement.size())}}},
            {"audit", {{"prefix_unchanged", prefix_ok},
                       {"suffix_unchanged", suffix_ok},
                       {"outside_identical", prefix_ok && suffix_ok},
                       {"bytes_before", static_cast<int>(before.size())},
                       {"bytes_after", static_cast<int>(after.size())},
                       {"line_ending", line_ending}}},
            {"note", prefix_ok && suffix_ok
                         ? "every byte outside the span is unchanged"
                         : "the audit failed: the patch changed bytes outside its span"}};
}

Json LocateBinding(const std::string& text, const std::string& module,
                   const std::string& instance, const std::string& port, int position) {
    SourceModuleSpan span;
    try {
        span = ScanModule(text, module);
    } catch (const std::exception& error) {
        return Refusal("patch.module_not_found", error.what());
    }
    const SourceInstance* found = span.Instance(instance);
    if (found == nullptr) {
        return Refusal("patch.instance_not_found",
                       "no instance named " + instance + " in " + module);
    }
    const SourceBinding* binding = BindingAt(*found, port, position);
    if (binding == nullptr) {
        return Refusal("patch.port_not_found",
                       "the instance has no binding for " + port +
                           (position >= 0 ? " at position " + std::to_string(position)
                                          : ""));
    }
    return {{"schema", kLocalPatchSchema},
            {"ok", true},
            {"instance", instance},
            {"module", module},
            {"port", binding->port},
            {"expression", Trim(binding->expression)},
            {"span", {{"start", static_cast<int>(binding->start)},
                      {"end", static_cast<int>(binding->end)}}},
            {"named", position < 0}};
}

Json PatchLocal(const std::string& text, const Json& patch) {
    if (!patch.is_object()) {
        return Refusal("patch.bad_request", "the patch must be an object");
    }
    const std::string kind = patch.value("kind", "");
    const std::string module = patch.value("module", "");
    const std::string target = patch.value("target", "");
    const std::string from = patch.value("from", "");
    const std::string to = patch.value("to", "");
    if (kind.empty() || module.empty() || target.empty() || to.empty()) {
        return Refusal("patch.bad_request",
                       "a patch needs kind, module, target and the new text");
    }
    SourceModuleSpan span;
    try {
        span = ScanModule(text, module);
    } catch (const std::exception& error) {
        return Refusal("patch.module_not_found", error.what());
    }

    // Locate the region the patch is allowed to touch.
    std::size_t region_start = span.body_start;
    std::size_t region_end = span.body_end;
    if (kind == "operator" || kind == "constant" || kind == "slice") {
        const SourceAssign* assign = nullptr;
        for (const auto& item : span.assigns) {
            if (Trim(item.target) == target) assign = &item;
        }
        if (assign == nullptr) {
            return Refusal("patch.target_not_found",
                           "no assignment to " + target + " in " + module);
        }
        region_start = assign->start;
        region_end = assign->end;
    } else if (kind == "connection" || kind == "parameter") {
        const SourceInstance* instance = span.Instance(target);
        if (instance == nullptr) {
            return Refusal("patch.target_not_found",
                           "no instance named " + target + " in " + module);
        }
        region_start = instance->start;
        region_end = instance->end;
    } else {
        return Refusal("patch.unknown_kind", "unknown patch kind '" + kind + "'");
    }

    if (kind == "operator") {
        if (from.empty()) return Refusal("patch.bad_request", "an operator patch needs 'from'");
        // The operator must appear exactly once in the region, outside escaped names.
        std::vector<std::size_t> hits;
        std::size_t cursor = region_start;
        while (true) {
            const std::size_t at = FindOutsideEscape(text, from, cursor, region_end);
            if (at == std::string::npos) break;
            hits.push_back(at);
            cursor = at + from.size();
        }
        if (hits.empty()) {
            return Refusal("patch.target_not_found",
                           "the operator '" + from + "' is not in the region");
        }
        if (hits.size() > 1) {
            return Refusal("patch.not_unique",
                           "the operator '" + from + "' appears " +
                               std::to_string(hits.size()) + " times; the patch would be "
                               "ambiguous",
                           {{"hits", static_cast<int>(hits.size())}});
        }
        return ApplySpanPatch(text, hits[0], hits[0] + from.size(), to);
    }
    if (kind == "constant") {
        if (from.empty()) return Refusal("patch.bad_request", "a constant patch needs 'from'");
        const std::size_t at = FindOutsideEscape(text, from, region_start, region_end);
        if (at == std::string::npos) {
            return Refusal("patch.target_not_found",
                           "the constant '" + from + "' is not in the region");
        }
        return ApplySpanPatch(text, at, at + from.size(), to);
    }
    if (kind == "connection") {
        // `target` is the instance; the binding is named by `port`.
        const std::string port = patch.value("port", "");
        const int position = patch.value("position", -1);
        const SourceInstance* instance = span.Instance(target);
        const SourceBinding* binding = BindingAt(*instance, port, position);
        if (binding == nullptr) {
            return Refusal("patch.port_not_found",
                           "the instance has no binding for " + port);
        }
        // The argument is the last occurrence of the expression in the binding span.
        const std::size_t at = FindLastOutsideEscape(text, Trim(binding->expression),
                                                    binding->start, binding->end);
        if (at == std::string::npos) {
            return Refusal("patch.target_not_found",
                           "the binding expression is not found in its own span");
        }
        return ApplySpanPatch(text, at, at + Trim(binding->expression).size(), to);
    }
    if (kind == "slice") {
        if (from.empty()) return Refusal("patch.bad_request", "a slice patch needs 'from'");
        const std::size_t at = FindOutsideEscape(text, from, region_start, region_end);
        if (at == std::string::npos) {
            return Refusal("patch.target_not_found",
                           "the slice '" + from + "' is not in the region");
        }
        return ApplySpanPatch(text, at, at + from.size(), to);
    }
    // parameter: inside the instance's parameter list
    const std::size_t at = FindOutsideEscape(text, from, region_start, region_end);
    if (at == std::string::npos) {
        return Refusal("patch.target_not_found",
                       "the parameter text '" + from + "' is not in the instance");
    }
    return ApplySpanPatch(text, at, at + from.size(), to);
}

}  // namespace sigflow::graph_edit

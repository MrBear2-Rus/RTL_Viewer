#include "graph_edit/u2_source.h"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

bool IsIdentStart(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool IsIdentChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '$';
}

std::string Trim(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

size_t SkipSpace(const std::string& mask, size_t index) {
    while (index < mask.size() &&
           std::isspace(static_cast<unsigned char>(mask[index]))) {
        ++index;
    }
    return index;
}

// Reads "[msb:lsb]" at `index` (after skipping spaces). Returns false when absent.
bool ParseRange(const std::string& mask, size_t index, int* msb, int* lsb,
                size_t* after) {
    index = SkipSpace(mask, index);
    if (index >= mask.size() || mask[index] != '[') return false;
    const size_t close = mask.find(']', index);
    if (close == std::string::npos) return false;
    const std::string inner = Trim(mask.substr(index + 1, close - index - 1));
    const size_t colon = inner.find(':');
    try {
        if (colon == std::string::npos) {
            *msb = *lsb = std::stoi(inner);
        } else {
            *msb = std::stoi(Trim(inner.substr(0, colon)));
            *lsb = std::stoi(Trim(inner.substr(colon + 1)));
        }
    } catch (...) {
        return false;
    }
    *after = close + 1;
    return true;
}

std::string DirectionOf(const std::string& word) {
    if (word == "input") return "input";
    if (word == "output") return "output";
    if (word == "inout") return "inout";
    return std::string();
}

// "input [7:0] a" -> {a, input, 8}
SourcePort ParseAnsiPort(const std::string& mask, size_t start, size_t end) {
    SourcePort port;
    port.start = start;
    port.end = end;
    const std::string slice = mask.substr(start, end - start);
    size_t index = 0;
    // Skip attributes and type words (wire/reg/logic/signed).
    std::string direction;
    for (;;) {
        index = SkipSpace(slice, index);
        if (index >= slice.size()) break;
        if (slice[index] == '[') {
            // A range may be symbolic ("[W-1:0]"): the width is then unknown, but the
            // name after the bracket is still the port name.
            int msb = 0;
            int lsb = 0;
            size_t after = 0;
            if (ParseRange(slice, index, &msb, &lsb, &after)) {
                port.msb = msb;
                port.lsb = lsb;
                port.width = std::max(1, std::abs(msb - lsb) + 1);
            } else {
                const size_t close = slice.find(']', index);
                if (close == std::string::npos) break;
                port.width = 0;
                after = close + 1;
            }
            size_t name_at = SkipSpace(slice, after);
            if (name_at >= slice.size() || !IsIdentStart(slice[name_at])) break;
            size_t name_end = name_at;
            while (name_end < slice.size() && IsIdentChar(slice[name_end])) ++name_end;
            port.direction = direction;
            port.name = slice.substr(name_at, name_end - name_at);
            return port;
        }
        if (slice.compare(index, 7, "(* ") == 0) {   // attribute: skip to "*)" or "*)"
            const size_t close = slice.find("*)", index);
            index = close == std::string::npos ? slice.size() : close + 2;
            continue;
        }
        if (!IsIdentStart(slice[index])) break;
        size_t word_end = index;
        while (word_end < slice.size() && IsIdentChar(slice[word_end])) ++word_end;
        const std::string word = slice.substr(index, word_end - index);
        if (const std::string dir = DirectionOf(word); !dir.empty()) {
            direction = dir;
            index = word_end;
            continue;
        }
        if (word == "wire" || word == "reg" || word == "logic" || word == "signed" ||
            word == "unsigned" || word == "bit") {
            index = word_end;
            continue;
        }
        if (slice[index] == '[') {
            // "input wire [W-1:0] d": the range comes before the name.
            int msb = 0;
            int lsb = 0;
            size_t after = 0;
            if (!ParseRange(slice, index, &msb, &lsb, &after)) break;
            index = SkipSpace(slice, after);
            if (index >= slice.size() || !IsIdentStart(slice[index])) break;
            size_t name_end = index;
            while (name_end < slice.size() && IsIdentChar(slice[name_end])) ++name_end;
            port.direction = direction;
            port.msb = msb;
            port.lsb = lsb;
            port.width = std::max(1, std::abs(msb - lsb) + 1);
            port.name = slice.substr(index, name_end - index);
            return port;
        }
        // The first non-keyword identifier is the port name.
        port.direction = direction;
        int msb = 0;
        int lsb = 0;
        size_t after = 0;
        if (ParseRange(slice, word_end, &msb, &lsb, &after)) {
            port.msb = msb;
            port.lsb = lsb;
            port.width = std::max(1, std::abs(msb - lsb) + 1);
            index = after;
        } else {
            port.width = 1;
            index = word_end;
        }
        size_t name_end = word_end;
        // An unpacked range or an initialiser may follow; the name is what we have.
        (void)name_end;
        port.name = word;
        return port;
    }
    port.name.clear();
    return port;
}

// Splits "name = value" or "name -> value" of an instance parameter.
std::pair<std::string, std::string> ParseParam(const std::string& text) {
    const std::string trimmed = Trim(text);
    if (trimmed.empty()) return {std::string(), std::string()};
    if (trimmed.front() == '.') {
        const size_t open = trimmed.find('(');
        if (open != std::string::npos) {
            // ".W(8)" - the form a #(...) parameter list uses.
            const size_t close = trimmed.rfind(')');
            const std::string name = Trim(trimmed.substr(1, open - 1));
            const std::string value =
                close > open ? Trim(trimmed.substr(open + 1, close - open - 1))
                             : std::string();
            return {name, value};
        }
        const size_t equal = trimmed.find('=');
        if (equal != std::string::npos) {
            return {Trim(trimmed.substr(1, equal - 1)), Trim(trimmed.substr(equal + 1))};
        }
    }
    return {std::string(), std::string()};
}

}  // namespace

SourceLineIndex SourceLineIndex::Build(const std::string& text) {
    SourceLineIndex index;
    index.starts.push_back(0);
    for (size_t position = 0; position < text.size(); ++position) {
        if (text[position] == '\n') index.starts.push_back(position + 1);
    }
    return index;
}

size_t SourceLineIndex::Offset(int line, int column) const {
    if (starts.empty()) return 0;
    const size_t row = static_cast<size_t>(std::max(1, line) - 1);
    if (row >= starts.size()) return starts.back();
    return starts[row] + static_cast<size_t>(std::max(0, column - 1));
}

std::pair<int, int> SourceLineIndex::LineOf(size_t offset) const {
    if (starts.empty()) return {1, 1};
    const auto where = std::upper_bound(starts.begin(), starts.end(), offset);
    const size_t row = static_cast<size_t>(std::max<long long>(
        1, static_cast<long long>(where - starts.begin())));
    return {static_cast<int>(row),
            static_cast<int>(offset - starts[row - 1]) + 1};
}

std::string MaskCommentsAndStrings(const std::string& text) {
    std::string mask = text;
    size_t index = 0;
    while (index < text.size()) {
        const char current = text[index];
        if (current == '/' && index + 1 < text.size() && text[index + 1] == '/') {
            while (index < text.size() && text[index] != '\n') {
                mask[index] = ' ';
                ++index;
            }
            continue;
        }
        if (current == '/' && index + 1 < text.size() && text[index + 1] == '*') {
            mask[index] = ' ';
            mask[index + 1] = ' ';
            index += 2;
            while (index < text.size()) {
                if (text[index] == '*' && index + 1 < text.size() &&
                    text[index + 1] == '/') {
                    mask[index] = ' ';
                    mask[index + 1] = ' ';
                    index += 2;
                    break;
                }
                if (text[index] != '\n') mask[index] = ' ';
                ++index;
            }
            continue;
        }
        if (current == '"' || current == '\'') {
            const char quote = current;
            mask[index] = ' ';
            ++index;
            while (index < text.size()) {
                const char inner = text[index];
                const bool escaped = index > 0 && text[index - 1] == '\\';
                if (inner == quote && !escaped) {
                    mask[index] = ' ';
                    ++index;
                    break;
                }
                if (inner != '\n') mask[index] = ' ';
                ++index;
            }
            continue;
        }
        ++index;
    }
    return mask;
}

size_t MatchParen(const std::string& mask, size_t open) {
    if (open >= mask.size() || mask[open] != '(') return std::string::npos;
    int depth = 0;
    for (size_t index = open; index < mask.size(); ++index) {
        if (mask[index] == '(') ++depth;
        else if (mask[index] == ')') {
            --depth;
            if (depth == 0) return index;
        }
    }
    return std::string::npos;
}

size_t StatementEnd(const std::string& mask, size_t index) {
    int depth = 0;
    for (size_t position = index; position < mask.size(); ++position) {
        const char current = mask[position];
        if (current == '(' || current == '[' || current == '{') ++depth;
        else if (current == ')' || current == ']' || current == '}') {
            if (depth == 0) return position;      // closes the enclosing block
            --depth;
        } else if (current == ';' && depth == 0) return position + 1;
    }
    return mask.size();
}

std::vector<std::pair<size_t, size_t>> SplitTopLevel(const std::string& mask,
                                                     size_t start, size_t end) {
    std::vector<std::pair<size_t, size_t>> slices;
    int depth = 0;
    size_t item = start;
    for (size_t position = start; position < end && position < mask.size(); ++position) {
        const char current = mask[position];
        if (current == '(' || current == '[' || current == '{') ++depth;
        else if (current == ')' || current == ']' || current == '}') --depth;
        else if (current == ',' && depth == 0) {
            slices.push_back({item, position});
            item = position + 1;
        }
    }
    if (item < end) slices.push_back({item, end});
    return slices;
}

const SourceBinding* SourceInstance::Binding(const std::string& port) const {
    for (const auto& binding : bindings) {
        if (binding.port == port) return &binding;
    }
    return nullptr;
}

const SourceInstance* SourceModuleSpan::Instance(const std::string& name) const {
    for (const auto& instance : instances) {
        if (instance.name == name) return &instance;
    }
    return nullptr;
}

const SourcePort* SourceModuleSpan::Port(const std::string& name) const {
    for (const auto& port : ports) {
        if (port.name == name) return &port;
    }
    return nullptr;
}

SourceModuleSpan ScanModule(const std::string& text, const std::string& module) {
    const std::string mask = MaskCommentsAndStrings(text);
    // Locate `module <name>`.
    size_t keyword = std::string::npos;
    for (size_t index = 0; index < mask.size(); ++index) {
        if (mask.compare(index, 6, "module") != 0) continue;
        const bool boundary = index == 0 || !IsIdentChar(mask[index - 1]);
        if (!boundary) continue;
        size_t cursor = SkipSpace(mask, index + 6);
        size_t name_end = cursor;
        while (name_end < mask.size() && IsIdentChar(mask[name_end])) ++name_end;
        if (mask.substr(cursor, name_end - cursor) == module) {
            keyword = index;
            break;
        }
    }
    if (keyword == std::string::npos) {
        throw std::runtime_error("module " + module + " is not declared in the text");
    }
    SourceModuleSpan span;
    span.name = module;
    span.start = keyword;
    size_t cursor = SkipSpace(mask, keyword + 6);
    while (cursor < mask.size() && IsIdentChar(mask[cursor])) ++cursor;
    cursor = SkipSpace(mask, cursor);
    if (cursor < mask.size() && mask[cursor] == '#') {          // parameter list
        cursor = SkipSpace(mask, cursor + 1);
        if (cursor < mask.size() && mask[cursor] == '(') {
            const size_t close = MatchParen(mask, cursor);
            cursor = close == std::string::npos ? mask.size() : close + 1;
        }
    }
    cursor = SkipSpace(mask, cursor);
    if (cursor < mask.size() && mask[cursor] == '(') {          // ANSI port list
        const size_t close = MatchParen(mask, cursor);
        if (close != std::string::npos) {
            for (const auto& slice : SplitTopLevel(mask, cursor + 1, close)) {
                if (Trim(mask.substr(slice.first, slice.second - slice.first)).empty())
                    continue;
                const SourcePort port = ParseAnsiPort(mask, slice.first, slice.second);
                if (!port.name.empty()) span.ports.push_back(port);
            }
            cursor = close + 1;
        }
    }
    cursor = SkipSpace(mask, cursor);
    if (cursor < mask.size() && mask[cursor] == ';') ++cursor;
    span.body_start = cursor;
    const size_t endmodule = mask.find("endmodule", cursor);
    span.body_end = endmodule == std::string::npos ? mask.size() : endmodule;
    span.end = endmodule == std::string::npos
                   ? mask.size()
                   : endmodule + std::string("endmodule").size();

    // --- body: port declarations (non-ANSI), wires, assigns, instances ---------- //
    size_t position = span.body_start;
    while (position < span.body_end) {
        position = SkipSpace(mask, position);
        if (position >= span.body_end) break;
        const char current = mask[position];
        if (current == ';') {
            ++position;
            continue;
        }
        const size_t stop = StatementEnd(mask, position);
        const std::string statement = Trim(mask.substr(position, stop - position));
        if (statement.rfind("input", 0) == 0 || statement.rfind("output", 0) == 0 ||
            statement.rfind("inout", 0) == 0) {
            // Non-ANSI declarations may declare several names: "output [7:0] q, r;"
            const std::string direction = statement.substr(0, 5) == "input" ? "input"
                                           : statement.substr(0, 6) == "output"
                                                 ? "output" : "inout";
            const size_t semi = statement.find(';');
            const std::string body = semi == std::string::npos
                                         ? statement : statement.substr(0, semi);
            int msb = 0;
            int lsb = 0;
            size_t after = 0;
            int width = 1;
            if (ParseRange(body, direction.size(), &msb, &lsb, &after)) {
                width = std::max(1, std::abs(msb - lsb) + 1);
            } else {
                after = direction.size();
            }
            const std::vector<std::pair<size_t, size_t>> names =
                SplitTopLevel(body, after, body.size());
            for (const auto& slice : names) {
                const std::string name = Trim(body.substr(slice.first,
                                                          slice.second - slice.first));
                if (name.empty()) continue;
                SourcePort port;
                port.name = name;
                port.direction = direction;
                port.msb = msb;
                port.lsb = lsb;
                port.width = width;
                port.start = position + slice.first;
                port.end = position + slice.second;
                if (span.Port(port.name) == nullptr) span.ports.push_back(port);
            }
        } else if (statement.rfind("wire", 0) == 0 || statement.rfind("reg", 0) == 0) {
            const size_t semi = statement.find(';');
            const std::string body = semi == std::string::npos
                                         ? statement : statement.substr(0, semi);
            int msb = 0;
            int lsb = 0;
            size_t after = 0;
            int width = 1;
            const size_t word = statement[0] == 'w' ? 4 : 3;
            if (ParseRange(body, word, &msb, &lsb, &after)) {
                width = std::max(1, std::abs(msb - lsb) + 1);
            } else if (word < body.size() && body[SkipSpace(body, word)] == '[') {
                // Symbolic range: the width is unknown, the name follows the bracket.
                const size_t open = SkipSpace(body, word);
                const size_t close = body.find(']', open);
                width = 0;
                after = close == std::string::npos ? open : close + 1;
            } else {
                after = word;
            }
            for (const auto& slice : SplitTopLevel(body, after, body.size())) {
                std::string name = Trim(body.substr(slice.first, slice.second - slice.first));
                const size_t equal = name.find('=');
                if (equal != std::string::npos) name = Trim(name.substr(0, equal));
                if (name.empty()) continue;
                span.wires.push_back({name, width, position + slice.first,
                                      position + slice.second});
            }
        } else if (statement.rfind("assign", 0) == 0) {
            const std::string after_assign = statement.substr(6);
            const size_t equal = after_assign.find('=');
            if (equal != std::string::npos) {
                SourceAssign assign;
                assign.target = Trim(after_assign.substr(0, equal));
                std::string value = Trim(after_assign.substr(equal + 1));
                const size_t semi = value.find(';');
                if (semi != std::string::npos) value = Trim(value.substr(0, semi));
                assign.expression = value;
                assign.start = position;
                assign.end = stop;
                span.assigns.push_back(assign);
            }
        } else if (current != ')' && current != '}' && !IsIdentStart(current)) {
            // Control-flow keywords and generate bodies are not scanned.
            span.notes.push_back("skipped a construct at offset " +
                                 std::to_string(position));
        } else {
            // `module_type instance_name ( ... );` - a named instance.
            size_t word_end = position;
            while (word_end < span.body_end && IsIdentChar(mask[word_end])) ++word_end;
            const std::string module_word = mask.substr(position, word_end - position);
            size_t after_word = SkipSpace(mask, word_end);
            std::string instance_params_text;
            if (after_word < span.body_end && mask[after_word] == '#') {
                const size_t open_params = SkipSpace(mask, after_word + 1);
                if (open_params < span.body_end && mask[open_params] == '(') {
                    const size_t close_params = MatchParen(mask, open_params);
                    if (close_params != std::string::npos) {
                        after_word = SkipSpace(mask, close_params + 1);
                        instance_params_text = mask.substr(open_params + 1,
                                                          close_params - open_params - 1);
                    }
                }
            }
            if (after_word < span.body_end && mask[after_word] != '(') {
                size_t name_end = after_word;
                while (name_end < span.body_end && IsIdentChar(mask[name_end])) ++name_end;
                const std::string instance_name =
                    mask.substr(after_word, name_end - after_word);
                const size_t open = SkipSpace(mask, name_end);
                if (!instance_name.empty() && open < span.body_end &&
                    mask[open] == '(') {
                    const size_t close = MatchParen(mask, open);
                    if (close != std::string::npos) {
                        SourceInstance instance;
                        instance.name = instance_name;
                        instance.module = module_word;
                        instance.start = position;
                        instance.end = close + 1;
                        if (!instance_params_text.empty()) {
                            const size_t base = 0;
                            for (const auto& slice : SplitTopLevel(instance_params_text,
                                                                   0,
                                                                   instance_params_text.size())) {
                                const std::string raw = instance_params_text.substr(
                                    slice.first, slice.second - slice.first);
                                const auto param = ParseParam(raw);
                                if (!param.first.empty())
                                    instance.params.push_back(param);
                            }
                            (void)base;
                        }
                        for (const auto& slice :
                             SplitTopLevel(mask, open + 1, close)) {
                            const std::string raw = mask.substr(slice.first,
                                                                slice.second - slice.first);
                            if (Trim(raw).empty()) continue;
                            // Inside a port list ".name(expr)" is a *binding*; the
                            // parameter list was parsed separately from #(...).
                            const std::string trimmed = Trim(raw);
                            if (trimmed.size() > 1 && trimmed.front() == '.' &&
                                trimmed.back() == ')') {
                                const size_t inner_open = trimmed.find('(');
                                if (inner_open != std::string::npos) {
                                    SourceBinding binding;
                                    binding.port = Trim(trimmed.substr(
                                        1, inner_open - 1));
                                    binding.expression = Trim(trimmed.substr(
                                        inner_open + 1,
                                        trimmed.size() - inner_open - 2));
                                    binding.start = slice.first;
                                    binding.end = slice.second;
                                    instance.bindings.push_back(binding);
                                } else {
                                    SourceBinding binding;
                                    binding.port = Trim(trimmed.substr(1));
                                    binding.start = slice.first;
                                    binding.end = slice.second;
                                    instance.bindings.push_back(binding);
                                }
                            } else if (IsIdentStart(trimmed.empty() ? ' ' : trimmed[0])) {
                                // Positional binding.
                                SourceBinding binding;
                                binding.expression = trimmed;
                                binding.start = slice.first;
                                binding.end = slice.second;
                                instance.bindings.push_back(binding);
                            }
                        }
                        span.instances.push_back(instance);
                        position = close + 1;
                        if (position < span.body_end && mask[position] == ';') ++position;
                        continue;
                    }
                }
            }
            (void)module_word;
        }
        position = stop;
    }
    return span;
}

std::map<std::string, SourceModuleSpan> ScanFile(
    const std::string& text, const std::string& file,
    const std::vector<std::string>& modules) {
    (void)file;
    const std::string mask = MaskCommentsAndStrings(text);
    std::vector<std::string> names = modules;
    if (names.empty()) {
        for (size_t index = 0; index < mask.size(); ++index) {
            if (mask.compare(index, 6, "module") != 0) continue;
            if (index > 0 && IsIdentChar(mask[index - 1])) continue;
            size_t cursor = SkipSpace(mask, index + 6);
            size_t end = cursor;
            while (end < mask.size() && IsIdentChar(mask[end])) ++end;
            if (end > cursor) names.push_back(mask.substr(cursor, end - cursor));
        }
    }
    std::map<std::string, SourceModuleSpan> result;
    for (const auto& name : names) {
        result[name] = ScanModule(text, name);
    }
    return result;
}

std::string SafeIdentifier(const std::string& name) {
    std::string out;
    for (const char character : name) {
        if (IsIdentChar(character)) out.push_back(character);
        else out.push_back('_');
    }
    if (out.empty()) out = "n";
    if (!IsIdentStart(out.front())) out.insert(out.begin(), '_');
    return out;
}

std::string UniqueIdentifier(const std::string& base,
                             const std::vector<std::string>& taken) {
    const std::string root = SafeIdentifier(base);
    const auto used = [&taken](const std::string& candidate) {
        return std::find(taken.begin(), taken.end(), candidate) != taken.end();
    };
    if (!used(root)) return root;
    for (int suffix = 1; suffix < 10000; ++suffix) {
        const std::string candidate = root + "_" + std::to_string(suffix);
        if (!used(candidate)) return candidate;
    }
    return root + "_x";
}

std::string IndentationAt(const std::string& text, size_t offset) {
    if (offset > text.size()) offset = text.size();
    size_t line_start = text.rfind('\n', offset == 0 ? 0 : offset - 1);
    line_start = line_start == std::string::npos ? 0 : line_start + 1;
    std::string indent;
    for (size_t index = line_start; index < text.size(); ++index) {
        if (text[index] == ' ' || text[index] == '\t') indent.push_back(text[index]);
        else break;
    }
    return indent;
}

}  // namespace sigflow::graph_edit

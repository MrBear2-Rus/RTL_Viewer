#include "graph_edit/u2_port_decl.h"

#include <cctype>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u2_source.h"

namespace sigflow::graph_edit::u2 {
namespace {

bool IsIdentStart(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_';
}
bool IsIdentChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '$';
}
bool IsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

const std::set<std::string>& Directions() {
    static const std::set<std::string> kinds = {"input", "output", "inout"};
    return kinds;
}
const std::set<std::string>& NetTypes() {
    static const std::set<std::string> kinds = {"wire", "reg", "logic", "tri", "wand", "wor",
                                                "supply0", "supply1", "trireg", "uwire"};
    return kinds;
}

// One token of a declaration item, as offsets into the masked text (offsets are shared with
// the original text because masking preserves length).
struct Token {
    enum class Kind { identifier, escaped, range, punct };
    Kind kind = Kind::punct;
    std::size_t start = 0;
    std::size_t end = 0;
    char punct = 0;
};

std::string Slice(const std::string& text, const Token& token) {
    if (token.start >= text.size() || token.end > text.size()) return {};
    return text.substr(token.start, token.end - token.start);
}

std::vector<Token> Tokenize(const std::string& mask, std::size_t start, std::size_t end) {
    std::vector<Token> tokens;
    std::size_t index = start;
    while (index < end) {
        const char c = mask[index];
        if (IsSpace(c)) {
            ++index;
            continue;
        }
        if (c == '\\') {
            // An escaped identifier runs to the next whitespace and is one token.
            Token token{Token::Kind::escaped, index, index};
            ++index;
            while (index < end && !IsSpace(mask[index])) ++index;
            token.end = index;
            tokens.push_back(token);
            continue;
        }
        if (IsIdentStart(c)) {
            Token token{Token::Kind::identifier, index, index};
            while (index < end && IsIdentChar(mask[index])) ++index;
            token.end = index;
            tokens.push_back(token);
            continue;
        }
        if (c == '[') {
            // Keep the whole bracket group as one token; ranges may contain expressions.
            Token token{Token::Kind::range, index, index};
            int depth = 0;
            while (index < end) {
                if (mask[index] == '[') ++depth;
                if (mask[index] == ']') {
                    --depth;
                    ++index;
                    if (depth == 0) break;
                    continue;
                }
                ++index;
            }
            token.end = index;
            tokens.push_back(token);
            continue;
        }
        Token token{Token::Kind::punct, index, index + 1};
        token.punct = c;
        tokens.push_back(token);
        ++index;
    }
    return tokens;
}

// A range is parameterised when it mentions anything that is not a number.
bool RangeIsParameterised(const std::string& range) {
    for (const char c : range) {
        if (IsIdentStart(c)) return true;
    }
    return false;
}

std::size_t TrimStart(const std::string& mask, std::size_t start, std::size_t end) {
    while (start < end && IsSpace(mask[start])) ++start;
    return start;
}
std::size_t TrimEnd(const std::string& mask, std::size_t start, std::size_t end) {
    while (end > start && IsSpace(mask[end - 1])) --end;
    return end;
}

// Finds the module's declaration regions: the port list between `(` and its match, and the
// body between `body_start` and `body_end`. Offsets come from the existing scanner, which is
// reliable for the module span itself.
struct Regions {
    bool ok = false;
    std::size_t list_start = kNoOffset;   // first byte inside the port list
    std::size_t list_end = kNoOffset;     // the matching ')'
    std::size_t body_start = kNoOffset;
    std::size_t body_end = kNoOffset;
};

Regions FindRegions(const std::string& text, const std::string& module, std::string* error) {
    Regions regions;
    const std::string mask = MaskCommentsAndStrings(text);
    const SourceLineIndex index = SourceLineIndex::Build(text);
    (void)index;
    // Locate `module <name>` ourselves: the scanner throws when the module is absent, and an
    // exception is not the shape a caller wants from a locator.
    std::size_t keyword = kNoOffset;
    for (std::size_t at = mask.find("module"); at != std::string::npos; at = mask.find("module", at + 1)) {
        std::size_t cursor = at + 6;
        while (cursor < mask.size() && IsSpace(mask[cursor])) ++cursor;
        if (cursor >= mask.size() || !IsIdentStart(mask[cursor])) continue;
        const std::size_t name_start = cursor;
        while (cursor < mask.size() && IsIdentChar(mask[cursor])) ++cursor;
        if (text.substr(name_start, cursor - name_start) == module) {
            keyword = at;
            break;
        }
    }
    if (keyword == kNoOffset) {
        if (error) *error = "module '" + module + "' is not in this source file";
        return regions;
    }
    std::size_t cursor = keyword + 6;
    while (cursor < mask.size() && IsSpace(mask[cursor])) ++cursor;
    while (cursor < mask.size() && IsIdentChar(mask[cursor])) ++cursor;   // module name
    while (cursor < mask.size() && IsSpace(mask[cursor])) ++cursor;
    if (cursor < mask.size() && mask[cursor] == '#') {
        // Skip a parameter list: `#( ... )`.
        while (cursor < mask.size() && mask[cursor] != '(') ++cursor;
        if (cursor < mask.size()) cursor = MatchParen(mask, cursor);
        if (cursor == std::string::npos) {
            if (error) *error = "the module's parameter list is unbalanced";
            return regions;
        }
        ++cursor;
        while (cursor < mask.size() && IsSpace(mask[cursor])) ++cursor;
    }
    if (cursor < mask.size() && mask[cursor] == '(') {
        const std::size_t close = MatchParen(mask, cursor);
        if (close == std::string::npos) {
            if (error) *error = "the module's port list is unbalanced";
            return regions;
        }
        regions.list_start = cursor + 1;
        regions.list_end = close;
        cursor = close + 1;
    }
    while (cursor < mask.size() && mask[cursor] != ';') ++cursor;   // the header's ';'
    regions.body_start = cursor < mask.size() ? cursor + 1 : mask.size();
    const std::size_t endmodule = mask.find("endmodule", regions.body_start);
    regions.body_end = endmodule == std::string::npos ? mask.size() : endmodule;
    regions.ok = true;
    return regions;
}

// Does this declaration carry the requested name? An escaped identifier (`\din `) names the same
// port as `din`; the graph stores the bare form, so the comparison has to see through the escape.
bool DeclaresName(const std::string& text, const PortDeclaration& declaration,
                  const std::string& port_name) {
    if (declaration.name_start == kNoOffset || declaration.name_end <= declaration.name_start)
        return false;
    std::string slice = text.substr(declaration.name_start,
                                    declaration.name_end - declaration.name_start);
    if (slice == port_name) return true;
    if (!declaration.escaped) return false;
    if (!slice.empty() && slice.front() == '\\') slice.erase(slice.begin());
    while (!slice.empty() && (slice.back() == ' ' || slice.back() == '\t' || slice.back() == '\r' ||
                              slice.back() == '\n'))
        slice.pop_back();
    return slice == port_name;
}

// Parses one declaration item and fills everything that can be read from it.
bool ParseItem(const std::string& text, const std::string& mask, std::size_t start, std::size_t end,
               PortDeclaration* declaration, bool allow_continuation, std::string* error) {
    const std::size_t trimmed_start = TrimStart(mask, start, end);
    const std::size_t trimmed_end = TrimEnd(mask, trimmed_start, end);
    if (trimmed_start >= trimmed_end) {
        if (error) *error = "the declaration item is empty";
        return false;
    }
    const std::vector<Token> tokens = Tokenize(mask, trimmed_start, trimmed_end);
    if (tokens.empty()) {
        if (error) *error = "the declaration item has no tokens";
        return false;
    }

    std::size_t name_index = tokens.size();
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const Token& token = tokens[index];
        if (token.kind != Token::Kind::identifier && token.kind != Token::Kind::escaped) continue;
        const std::string word = Slice(text, token);
        if (token.kind == Token::Kind::identifier) {
            if (Directions().count(word) != 0) {
                if (declaration->direction.empty()) {
                    declaration->direction = word;
                    declaration->keyword_start = token.start;
                    declaration->keyword_end = token.end;
                }
                continue;
            }
            if (NetTypes().count(word) != 0) {
                declaration->net_type = word;
                declaration->net_type_start = token.start;
                declaration->net_type_end = token.end;
                continue;
            }
            if (word == "signed" || word == "unsigned") {
                declaration->is_signed = word == "signed";
                declaration->signed_start = token.start;
                declaration->signed_end = token.end;
                declaration->signed_word = word;
                continue;
            }
        }
        // The first name after the keywords and the range is the declared name.
        if (token.kind == Token::Kind::escaped) {
            // `\din ` and `din` name the same port: the graph stores the bare form. Match it and
            // remember that the source spells it escaped, so the replacement can keep that shape.
            std::string bare = word;
            if (!bare.empty() && bare.front() == '\\') bare.erase(bare.begin());
            while (!bare.empty() && (bare.back() == ' ' || bare.back() == '\t' ||
                                     bare.back() == '\r' || bare.back() == '\n'))
                bare.pop_back();
            (void)bare;
            declaration->escaped = true;
            name_index = index;
            break;
        }
        name_index = index;
        break;
    }
    for (const auto& token : tokens) {
        if (token.kind != Token::Kind::range) continue;
        declaration->range_start = token.start;
        declaration->range_end = token.end;
        declaration->range_text = Slice(text, token);
        declaration->range_is_parameterised = RangeIsParameterised(declaration->range_text);
        break;
    }
    if (name_index >= tokens.size()) {
        if (error) *error = "no port name was found in this declaration";
        return false;
    }
    const Token& name_token = tokens[name_index];
    declaration->name_start = name_token.start;
    declaration->name_end = name_token.end;
    declaration->start = trimmed_start;
    declaration->end = trimmed_end;
    declaration->shape = declaration->direction.empty() ? PortDeclShape::continuation
                                                       : PortDeclShape::body;
    if (declaration->direction.empty() && !allow_continuation) {
        if (error) *error = "no direction keyword was found before this name";
        return false;
    }
    if (declaration->direction.empty()) declaration->shared_declaration = true;
    return true;
}

}  // namespace

PortDeclaration LocatePortDeclarationAt(const std::string& text, const std::string& module,
                                        const std::string& port_name, std::size_t name_offset) {
    PortDeclaration declaration;
    declaration.module = module;
    declaration.name = port_name;
    if (text.empty()) {
        declaration.error = "the source text is empty";
        return declaration;
    }
    if (module.empty() || port_name.empty()) {
        declaration.error = "a module name and a port name are required";
        return declaration;
    }
    std::string error;
    // A refusal that says why is worth more than a generic "no such port": if the declaration
    // exists but uses a shape this editor cannot patch, that is what the caller must hear.
    std::string refusal;
    const Regions regions = FindRegions(text, module, &error);
    if (!regions.ok) {
        declaration.error = error;
        return declaration;
    }
    const std::string mask = MaskCommentsAndStrings(text);

    // The port list first: an ANSI declaration is one top-level comma slice.
    if (regions.list_start != kNoOffset && regions.list_end > regions.list_start) {
        for (const auto& slice : SplitTopLevel(mask, regions.list_start, regions.list_end)) {
            PortDeclaration candidate;
            std::string item_error;
            if (!ParseItem(text, mask, slice.first, slice.second, &candidate, false, &item_error)) {
                if (item_error.find("escaped identifier") != std::string::npos) refusal = item_error;
                continue;
            }
            if (candidate.name_start == kNoOffset) continue;
            if (!DeclaresName(text, candidate, port_name))
                continue;
            if (name_offset != kNoOffset && name_offset != candidate.name_start) continue;
            candidate.shape = PortDeclShape::ansi;
            candidate.module = module;
            candidate.name = port_name;
            candidate.ok = true;
            const SourceLineIndex index = SourceLineIndex::Build(text);
            const auto line_column = index.LineOf(candidate.name_start);
            candidate.line = line_column.first;
            candidate.column = line_column.second;
            return candidate;
        }
    }

    // Then the body: one statement per ';', and each statement may declare several names.
    std::size_t cursor = regions.body_start;
    while (cursor < regions.body_end) {
        std::size_t next = regions.body_end;
        for (std::size_t at = cursor; at < regions.body_end; ++at) {
            if (mask[at] == ';') {
                next = at;
                break;
            }
        }
        const std::size_t statement_start = cursor;
        const std::size_t statement_end = next;
        cursor = next + 1;
        const std::vector<Token> tokens = Tokenize(mask, TrimStart(mask, statement_start, statement_end),
                                                   TrimEnd(mask, statement_start, statement_end));
        if (tokens.empty()) continue;
        // Only declaration statements are considered.
        bool is_direction = false;
        for (const auto& token : tokens) {
            if (token.kind == Token::Kind::identifier &&
                Directions().count(Slice(text, token)) != 0) {
                is_direction = true;
                break;
            }
            if (token.kind == Token::Kind::identifier &&
                (NetTypes().count(Slice(text, token)) != 0 || Slice(text, token) == "signed")) {
                continue;   // `wire [7:0] a;` still declares a port
            }
            break;
        }
        if (!is_direction && declaration.net_type.empty()) {
            // Not a direction declaration; a `wire`/`reg` statement alone is not a port.
            bool has_net_type = false;
            for (const auto& token : tokens)
                if (token.kind == Token::Kind::identifier && NetTypes().count(Slice(text, token)) != 0)
                    has_net_type = true;
            if (!has_net_type) continue;
        }
        // Split this statement on top-level commas and look for the name.
        const std::size_t item_start = TrimStart(mask, statement_start, statement_end);
        const std::size_t item_end = TrimEnd(mask, item_start, statement_end);
        for (const auto& slice : SplitTopLevel(mask, item_start, item_end)) {
            PortDeclaration candidate;
            std::string item_error;
            if (!ParseItem(text, mask, slice.first, slice.second, &candidate, true, &item_error)) {
                if (item_error.find("escaped identifier") != std::string::npos) refusal = item_error;
                continue;
            }
            if (candidate.name_start == kNoOffset) continue;
            if (!DeclaresName(text, candidate, port_name))
                continue;
            if (name_offset != kNoOffset && name_offset != candidate.name_start) continue;
            candidate.shape = candidate.direction.empty() ? PortDeclShape::continuation
                                                          : PortDeclShape::body;
            candidate.module = module;
            candidate.name = port_name;
            candidate.ok = true;
            const SourceLineIndex index = SourceLineIndex::Build(text);
            const auto line_column = index.LineOf(candidate.name_start);
            candidate.line = line_column.first;
            candidate.column = line_column.second;
            return candidate;
        }
    }
    declaration.error = refusal.empty()
                            ? "module '" + module + "' does not declare a port named '" + port_name + "'"
                            : refusal;
    return declaration;
}

PortDeclaration LocatePortDeclaration(const std::string& text, const std::string& module,
                                      const std::string& port_name) {
    return LocatePortDeclarationAt(text, module, port_name, kNoOffset);
}

}  // namespace sigflow::graph_edit::u2

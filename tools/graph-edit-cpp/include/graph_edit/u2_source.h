#pragma once

#include <map>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Source scanning for the C++ editing path (ported from sg_source.py).
//
// The scanner never guesses: a span it cannot locate is reported as missing, and
// anything inside a comment or a string literal is masked away before scanning, so a
// `module` word in a comment cannot become a declaration.
using Json = nlohmann::json;

struct SourceLineIndex {
    // Byte offset of the first character of every line (1-based line numbers).
    std::vector<size_t> starts;

    static SourceLineIndex Build(const std::string& text);
    size_t Offset(int line, int column) const;          // 1-based, clamped
    std::pair<int, int> LineOf(size_t offset) const;    // 1-based, clamped
};

// Blanks out comments and string/char literals, keeping every byte offset identical
// (each masked byte becomes a space; newlines are preserved).
std::string MaskCommentsAndStrings(const std::string& text);

// Index of the matching ')' for the '(' at `open` in a masked text, or npos.
size_t MatchParen(const std::string& mask, size_t open);

// Index of the end of the statement that starts at `index` (past ';' or the matching
// '}' - whichever comes first at nesting depth 0), or the text size.
size_t StatementEnd(const std::string& mask, size_t index);

// Top-level ','/';' separated slices of [start, end) in a masked text.
std::vector<std::pair<size_t, size_t>> SplitTopLevel(const std::string& mask,
                                                     size_t start, size_t end);

struct SourcePort {
    std::string name;
    std::string direction;      // input | output | inout, "" when not declared
    int width = 0;              // 0 when the range could not be read
    int msb = 0;
    int lsb = 0;
    size_t start = 0;
    size_t end = 0;
};

struct SourceBinding {
    std::string port;
    std::string expression;     // the text between the parentheses
    size_t start = 0;
    size_t end = 0;
};

struct SourceInstance {
    std::string name;
    std::string module;
    std::vector<SourceBinding> bindings;
    std::vector<std::pair<std::string, std::string>> params;   // name -> value
    size_t start = 0;
    size_t end = 0;

    const SourceBinding* Binding(const std::string& port) const;
};

struct SourceWire {
    std::string name;
    int width = 0;
    size_t start = 0;
    size_t end = 0;
};

struct SourceAssign {
    std::string target;
    std::string expression;
    size_t start = 0;
    size_t end = 0;
};

struct SourceModuleSpan {
    std::string name;
    size_t start = 0;          // offset of the `module` keyword
    size_t end = 0;            // offset just past `endmodule`
    size_t body_start = 0;     // first byte after the port list / ';'
    size_t body_end = 0;       // offset of `endmodule`
    std::vector<SourcePort> ports;
    std::vector<SourceInstance> instances;
    std::vector<SourceWire> wires;
    std::vector<SourceAssign> assigns;
    std::vector<std::string> notes;   // why a construct was skipped

    const SourceInstance* Instance(const std::string& name) const;
    const SourcePort* Port(const std::string& name) const;
};

// Scans one module; throws std::runtime_error when the module is absent.
SourceModuleSpan ScanModule(const std::string& text, const std::string& module);

// Scans every requested module (or every module when `modules` is empty).
std::map<std::string, SourceModuleSpan> ScanFile(const std::string& text,
                                                 const std::string& file,
                                                 const std::vector<std::string>& modules);

// A Verilog-safe identifier derived from `name` (used when generating names).
std::string SafeIdentifier(const std::string& name);

// `base`, or `base_N` when `taken` already holds it.
std::string UniqueIdentifier(const std::string& base,
                             const std::vector<std::string>& taken);

// The decisive whitespace of the line containing `offset`.
std::string IndentationAt(const std::string& text, size_t offset);

}  // namespace sigflow::graph_edit

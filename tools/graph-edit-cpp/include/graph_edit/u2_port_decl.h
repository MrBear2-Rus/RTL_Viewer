// Edit-grade location of one port declaration in the source text.
//
// The scanner (`u2_source`) answers "what does this module declare", and it is not enough to
// edit against: its spans are untrimmed (a leading newline, a CRLF `\r`, a trailing newline),
// a comment before a port ends up inside the span, a body-style `output reg [3:0] q, r;` reads
// its first name as `reg [3:0] q` with width 1, and an escaped identifier is not reported at
// all. A patch needs the opposite: the exact bytes of ONE declaration item, the exact bytes of
// the identifier inside it, and a refusal when the shape cannot be edited safely.
//
// Everything here is measured, not guessed: `MaskCommentsAndStrings` keeps byte offsets, so
// trimming the mask also skips a preceding comment; ranges are taken verbatim from the
// original text at the same offsets.
#ifndef GRAPH_EDIT_U2_PORT_DECL_H
#define GRAPH_EDIT_U2_PORT_DECL_H

#include <cstddef>
#include <string>

namespace sigflow::graph_edit::u2 {

inline constexpr std::size_t kNoOffset = static_cast<std::size_t>(-1);

enum class PortDeclShape {
    ansi,          // declared in the module's port list
    body,          // declared in the module body (`input [7:0] a;`)
    continuation,  // named in a shared declaration, after the first name (`output reg q, r;`)
};

struct PortDeclaration {
    bool ok = false;
    std::string error;

    std::string module;
    std::string name;
    PortDeclShape shape = PortDeclShape::ansi;

    // The bytes to replace for an attribute edit: the item, trimmed, without its trailing
    // ',' or ';' and without any CRLF or comment that surrounds it.
    std::size_t start = kNoOffset;
    std::size_t end = kNoOffset;

    // The identifier inside it, for a rename.
    std::size_t name_start = kNoOffset;
    // Verilog's escaped form is `\name ` -- one token that runs to the next whitespace, and the
    // graph stores it without the backslash. The span covers the whole token, so a rename replaces
    // the escape and its terminator together rather than leaving `\data_in` glued to what follows.
    bool escaped = false;
    std::size_t name_end = kNoOffset;

    std::string direction;                        // input / output / inout, empty for a continuation
    std::size_t keyword_start = kNoOffset;
    std::size_t keyword_end = kNoOffset;

    std::string range_text;                       // "[W-1:0]" exactly as written, or ""
    std::size_t range_start = kNoOffset;
    std::size_t range_end = kNoOffset;
    bool range_is_parameterised = false;          // the range mentions an identifier

    bool is_signed = false;
    // Where the `signed`/`unsigned` keyword sits, so an edit can add or remove it. Both are
    // kNoOffset when the declaration spells neither.
    std::size_t signed_start = kNoOffset;
    std::size_t signed_end = kNoOffset;
    std::string signed_word;                      // "signed" / "unsigned" as written
    std::string net_type;                         // wire / reg / logic / ... as written
    std::size_t net_type_start = kNoOffset;        // where that word sits, for a datatype edit
    std::size_t net_type_end = kNoOffset;

    // True when the direction and range live on an earlier item of the same declaration, so
    // only the name can be edited on this item -- changing the width here would silently
    // change its siblings.
    bool shared_declaration = false;

    int line = 0;
    int column = 0;
};

// `module` is the module's name; the port is looked up by `port_name`. Never throws.
PortDeclaration LocatePortDeclaration(const std::string& text, const std::string& module,
                                      const std::string& port_name);

// The same, for a caller that already knows where the identifier is (the graph's `origin`
// start). The offset is used to disambiguate when a name appears more than once, and a
// mismatch is reported rather than silently ignored.
PortDeclaration LocatePortDeclarationAt(const std::string& text, const std::string& module,
                                        const std::string& port_name, std::size_t name_offset);

}  // namespace sigflow::graph_edit::u2

#endif  // GRAPH_EDIT_U2_PORT_DECL_H

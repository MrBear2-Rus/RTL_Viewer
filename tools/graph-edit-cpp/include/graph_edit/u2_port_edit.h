// Renaming a port across every file that mentions it.
//
// A rename is the smallest write-back the Port Inspector can do, and it is the right first
// one: it changes one identifier per place, so the patch is a span replacement that
// `u7_localpatch::ApplySpanPatch` can audit byte for byte. Everything that makes a rename
// unsafe is a refusal here rather than a surprise in the design:
//
//   * the port is not declared where the graph says it is;
//   * the new name already exists as a port or a net of the same module;
//   * an instance binds the port by position (the name is not in the text, so nothing needs
//     to change -- and because a rename keeps the declaration order, that stays true);
//   * the declaration is a shared body declaration, where the name is fine but the item is
//     not the whole declaration;
//   * the port is declared with an escaped identifier.
//
// The plan is a list of edits with their offsets and reasons; applying it goes through the
// existing span patcher so every edit is audited, and a failure leaves the input untouched.
#ifndef GRAPH_EDIT_U2_PORT_EDIT_H
#define GRAPH_EDIT_U2_PORT_EDIT_H

#include <cstddef>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit::u2 {

struct PortTextEdit {
    std::string path;      // the file the edit lands in
    std::size_t start = 0; // byte span in that file
    std::size_t end = 0;
    std::string replacement;
    std::string reason;    // "declaration" / "binding of u0.a" and so on
};

struct PortRenamePlan {
    bool ok = false;
    std::string error;                 // set when the rename cannot be planned at all
    std::string module;
    std::string port;
    std::string new_name;
    std::string declaration_path;      // where the declaration lives
    std::string source_module;         // the name the source spells (`leaf`, not `$paramod...`)
    std::vector<PortTextEdit> edits;   // sorted by path, then by offset
    std::vector<std::string> skipped;  // things that needed no edit, and why
};

// The module name as the SOURCE spells it. Elaboration names a parameterised definition
// `$paramod\leaf\W=s32'00000000000000000000000000000100`, while the file says `leaf`; a
// rename has to act on the file, and the panel has to show the name a person would type.
std::string SourceModuleName(const std::string& def_name);

// `files` is {"path": "text"}. The graph is only read: it names the module's file, its other
// ports and its nets, which is what makes an accidental shadowing visible before it happens.
// `module` may be either the graph's definition name or the source module name; both resolve
// to the same declaration, and the plan records which name it acted on.
PortRenamePlan PlanPortRename(const nlohmann::json& graph, const nlohmann::json& files,
                              const std::string& module, const std::string& port,
                              const std::string& new_name);

// A width edit: replace the declared range (or insert one, or drop it for a single bit). The
// declaration's own text decides what is safe:
//
//   * a range that comes from a parameter (`[W-1:0]`) is refused, because the width is then a
//     property of the instantiation, not of this declaration -- say so instead of writing RTL
//     that contradicts the parameter;
//   * every instance binding of the port must already carry the same number of bits, or the
//     change would silently truncate or widen a connection;
//   * a port with no range is one bit wide, so widening inserts a range and narrowing to one bit
//     removes it.
PortRenamePlan PlanPortWidth(const nlohmann::json& graph, const nlohmann::json& files,
                             const std::string& module, const std::string& port, int width);

// A direction edit replaces the keyword. It is refused when the direction cannot be made true by
// editing this one word:
//
//   * `inout` is refused, because three-state behaviour is not modelled anywhere in this engine
//     and writing the keyword would claim semantics nobody can verify;
//   * a net that something inside the module already drives cannot become an `input` port;
//   * a declaration that shares its keywords with earlier names has no keyword of its own.
PortRenamePlan PlanPortDirection(const nlohmann::json& graph, const nlohmann::json& files,
                                 const std::string& module, const std::string& port,
                                 const std::string& direction);

// Re-point one binding of a port at another signal in the parent module.
//
// The port lives in `module`; the text that names it is the *parent's* instantiation
// (`.p(sig)`). Every refusal here is a case where the new connection would not mean what the
// person clicked:
//
//   * the target signal must exist in the parent (a net or a parent port);
//   * its width must equal the port's width -- otherwise the connection silently truncates;
//   * when the port is an output, the parent net must not already have a driver, or the result
//     would be two drivers on one net.
// `instance` names which binding to re-point. When the port is bound by several instances and
// none is named, the request is refused and the instances are listed: choosing one silently would
// be a wrong edit that looks like a right one.
PortRenamePlan PlanPortReconnect(const nlohmann::json& graph, const nlohmann::json& files,
                                 const std::string& module, const std::string& port,
                                 const std::string& signal, const std::string& instance = {});

// Add or remove the `signed` keyword on a port's declaration.
//
// This is the one attribute the graph cannot corroborate: signedness changes no connection and no
// width, so a re-elaboration will always agree. The edit is still safe -- it changes one keyword
// and nothing else -- but "verified" here means "the structure is unchanged", NOT "the signedness
// is correct", and the panel says exactly that.
PortRenamePlan PlanPortSigned(const nlohmann::json& graph, const nlohmann::json& files,
                              const std::string& module, const std::string& port, bool want_signed);

// Change the declared net type (`wire` / `reg`).
//
// `reg` and `wire` are not interchangeable words: a `reg` must be driven by a procedural block,
// and a `wire` must not be. So the decision is made from the module body, not from preference:
//
//   * `reg` is refused when the port is driven by `assign` or by an instance output;
//   * `wire` is refused when the port is assigned inside an `always` block;
//   * `reg` on an `input`/`inout` is refused (illegal in Verilog-2005);
//   * a port with no driver at all accepts either, and the panel says so.
PortRenamePlan PlanPortDataType(const nlohmann::json& graph, const nlohmann::json& files,
                                const std::string& module, const std::string& port,
                                const std::string& want);

// Applies a plan to `files` in place, through the audited span patcher. On failure `files` is
// left exactly as it was and `error` says which edit and why.
bool ApplyPortEdits(nlohmann::json* files, const PortRenamePlan& plan, std::string* error);

// The plan as the CLI hands it over.
nlohmann::json PortRenamePlanToJson(const PortRenamePlan& plan);

}  // namespace sigflow::graph_edit::u2

#endif  // GRAPH_EDIT_U2_PORT_EDIT_H

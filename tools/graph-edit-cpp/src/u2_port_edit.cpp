#include "graph_edit/u2_port_edit.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <string>

#include "graph_edit/u2_port_decl.h"
#include "graph_edit/u2_source.h"
#include "graph_edit/u7_localpatch.h"

namespace sigflow::graph_edit::u2 {
namespace {

// Every definition whose source module matches, so a rename can see all specialisations of
// one module and refuse when they disagree.
std::vector<const nlohmann::json*> MatchingDefs(const nlohmann::json& graph,
                                               const std::string& module) {
    std::vector<const nlohmann::json*> found;
    const auto defs = graph.find("defs");
    if (defs == graph.end() || !defs->is_array()) return found;
    for (const auto& definition : *defs) {
        if (!definition.is_object()) continue;
        const std::string name = definition.value("name", std::string{});
        if (name == module || SourceModuleName(name) == module) found.push_back(&definition);
    }
    return found;
}

std::string Text(const nlohmann::json& document, const char* key) {
    const auto found = document.find(key);
    if (found == document.end() || !found->is_string()) return {};
    return found->get<std::string>();
}

bool IsIdentifier(const std::string& name) {
    if (name.empty()) return false;
    if (!(std::isalpha(static_cast<unsigned char>(name[0])) != 0 || name[0] == '_')) return false;
    for (const char c : name)
        if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_' && c != '$') return false;
    return true;
}

// The identifier right after a '.' inside a named binding span (` .a ( sig ) `).
bool BindingNameSpan(const std::string& text, std::size_t start, std::size_t end,
                     std::string* name, std::size_t* name_start, std::size_t* name_end) {
    const std::string mask = MaskCommentsAndStrings(text);
    std::size_t index = start;
    while (index < end && mask[index] != '.') ++index;
    if (index >= end) return false;
    ++index;  // past the dot
    while (index < end && (mask[index] == ' ' || mask[index] == '\t')) ++index;
    if (index >= end || !(std::isalpha(static_cast<unsigned char>(mask[index])) != 0 || mask[index] == '_'))
        return false;
    const std::size_t from = index;
    while (index < end && (std::isalnum(static_cast<unsigned char>(mask[index])) != 0 ||
                           mask[index] == '_' || mask[index] == '$'))
        ++index;
    *name = text.substr(from, index - from);
    *name_start = from;
    *name_end = index;
    return true;
}

std::vector<std::string> ModuleNames(const std::string& text) {
    std::vector<std::string> names;
    const std::string mask = MaskCommentsAndStrings(text);
    for (std::size_t at = mask.find("module"); at != std::string::npos; at = mask.find("module", at + 1)) {
        std::size_t cursor = at + 6;
        while (cursor < mask.size() && (mask[cursor] == ' ' || mask[cursor] == '\t')) ++cursor;
        if (cursor >= mask.size() || !(std::isalpha(static_cast<unsigned char>(mask[cursor])) != 0 ||
                                       mask[cursor] == '_'))
            continue;
        const std::size_t from = cursor;
        while (cursor < mask.size() && (std::isalnum(static_cast<unsigned char>(mask[cursor])) != 0 ||
                                        mask[cursor] == '_' || mask[cursor] == '$'))
            ++cursor;
        names.push_back(text.substr(from, cursor - from));
    }
    return names;
}

}  // namespace

std::string SourceModuleName(const std::string& def_name) {
    // `$paramod\leaf\W=s32'...` is elaboration's name for `leaf`; the file still says `leaf`.
    const std::string prefix = "$paramod\\";
    if (def_name.rfind(prefix, 0) != 0) return def_name;
    const std::size_t start = prefix.size();
    const std::size_t end = def_name.find('\\', start);
    return end == std::string::npos ? def_name.substr(start) : def_name.substr(start, end - start);
}

PortRenamePlan PlanPortRename(const nlohmann::json& graph, const nlohmann::json& files,
                              const std::string& module, const std::string& port,
                              const std::string& new_name) {
    PortRenamePlan plan;
    plan.module = module;
    plan.port = port;
    plan.new_name = new_name;

    if (module.empty() || port.empty() || new_name.empty()) {
        plan.error = "a module, a port and a new name are required";
        return plan;
    }
    if (!IsIdentifier(new_name)) {
        plan.error = "'" + new_name + "' is not a legal Verilog identifier";
        return plan;
    }
    const std::vector<const nlohmann::json*> matches = MatchingDefs(graph, module);
    if (matches.empty()) {
        plan.error = "module '" + module + "' does not exist in this graph";
        return plan;
    }
    const nlohmann::json* definition = matches.front();
    const std::string source_module = SourceModuleName(definition->value("name", std::string{}));
    plan.source_module = source_module;
    for (const auto* other : matches) {
        if (SourceModuleName(other->value("name", std::string{})) != source_module ||
            other->value("file", std::string{}) != definition->value("file", std::string{})) {
            plan.error = "module '" + module +
                         "' appears as several definitions in different files; a rename cannot "
                         "say which declaration to change";
            return plan;
        }
    }
    if (!definition->contains("file")) {
        plan.error = "the graph does not record a file for module '" + module + "'";
        return plan;
    }
    const std::string path = Text(*definition, "file");
    if (!files.contains(path) || !files.at(path).is_string()) {
        plan.error = "the source of '" + path + "' is not loaded, so nothing can be renamed";
        return plan;
    }

    // A name that already exists in the module would shadow or redefine something.
    const auto ports = definition->find("ports");
    if (ports != definition->end() && ports->is_array()) {
        for (const auto& id : *ports) {
            if (!id.is_string()) continue;
            const auto table = graph.find("ports");
            if (table == graph.end() || !table->is_array()) continue;
            for (const auto& entry : *table) {
                if (!entry.is_object() || entry.value("id", std::string{}) != id.get<std::string>()) continue;
                const std::string existing = entry.value("name", std::string{});
                if (existing == new_name) {
                    plan.error = "module '" + module + "' already has a port named '" + new_name + "'";
                    return plan;
                }
            }
        }
    }

    const std::string text = files.at(path).get<std::string>();
    const PortDeclaration declaration = LocatePortDeclaration(text, source_module, port);
    if (!declaration.ok) {
        plan.error = declaration.error;
        return plan;
    }
    if (declaration.shared_declaration) {
        // Only the name can change, and that is still a legal rename: the item span is just the
        // name, so the edit is the same one. Recorded so the caller knows why the span is small.
        plan.skipped.push_back("the declaration is shared with earlier names; only the identifier is replaced");
    }
    // An escaped declaration keeps the escape: the replacement writes `\new_name ` (the trailing
    // space terminates the token), and a name containing whitespace cannot be escaped at all.
    std::string declaration_text = new_name;
    if (declaration.escaped) {
        for (const char c : new_name) {
            if (std::isspace(static_cast<unsigned char>(c)) != 0) {
                plan.error = "'" + new_name +
                             "' contains whitespace, which an escaped identifier cannot carry";
                return plan;
            }
        }
        // The token ends at the name; the whitespace that follows it is what terminates the
        // escape, so the replacement must not add one of its own.
        declaration_text = "\\" + new_name;
    }
    plan.declaration_path = path;
    plan.edits.push_back({path, declaration.name_start, declaration.name_end, declaration_text,
                          "declaration of " + source_module + "." + port});

    // A body-style module also names its ports in the header: `module pad(a, y);`. That occurrence
    // is outside the declaration, so it has its own edit -- and if it cannot be found, the rename
    // is refused rather than left half-done (the list and the declaration would disagree).
    if (declaration.shape == PortDeclShape::body) {
        const std::string masked = MaskCommentsAndStrings(text);
        const SourceModuleSpan span = ScanModule(text, source_module);
        const std::size_t open = masked.find('(', span.start);
        if (open == std::string::npos) {
            plan.error = "module '" + source_module + "' has no port list to rename in";
            return plan;
        }
        const std::size_t close = MatchParen(masked, open);
        const auto entries = SplitTopLevel(masked, open + 1, close);
        std::size_t entry_start = kNoOffset;
        std::size_t entry_end = kNoOffset;
        bool entry_escaped = false;
        for (const auto& entry : entries) {
            std::size_t first = entry.first;
            std::size_t last = entry.second;
            while (first < last && std::isspace(static_cast<unsigned char>(masked[first])) != 0) ++first;
            while (last > first && std::isspace(static_cast<unsigned char>(masked[last - 1])) != 0) --last;
            std::string entry_text = text.substr(first, last - first);
            if (!entry_text.empty() && entry_text.front() == '\\') {
                entry_text.erase(entry_text.begin());
                while (!entry_text.empty() && std::isspace(static_cast<unsigned char>(entry_text.back())) != 0)
                    entry_text.pop_back();
            }
            if (entry_text != port) continue;
            entry_start = first;
            entry_end = last;
            entry_escaped = !text.empty() && first < text.size() && text[first] == '\\';
        }
        if (entry_start == kNoOffset) {
            plan.error = "module '" + source_module +
                         "' names '" + port + "' in its header in a form this build cannot rewrite";
            return plan;
        }
        // Keep the header's spelling in step with the declaration's: an escaped port stays
        plan.edits.push_back({path, entry_start, entry_end,
                              entry_escaped ? ("\\" + new_name) : new_name,
                              "port list entry of " + source_module});
    }

    // Uses inside the module's own body. A port name is also the name of the signal inside the
    // module, so leaving `assign y = a;` behind after renaming `a` makes the elaborator invent an
    // implicit 1-bit net -- the rename would silently change what the module computes. A module
    // that already has a signal of the same name is ambiguous and is refused instead.
    {
        SourceModuleSpan body;
        try {
            body = ScanModule(text, source_module);
        } catch (const std::exception& exception) {
            plan.error = std::string("the module cannot be scanned: ") + exception.what();
            return plan;
        }
        if (definition->contains("nets")) {
            // The graph knows the module's signals even when the source is thin.
        }
        // The port's own net usually carries the port's name (that is how the elaborator names
        // it), so only a DIFFERENT signal with that name makes the body ambiguous.
        std::string port_id;
        for (const auto& id : definition->value("ports", nlohmann::json::array())) {
            if (!id.is_string()) continue;
            const auto table = graph.find("ports");
            if (table == graph.end() || !table->is_array()) continue;
            for (const auto& entry : *table) {
                if (!entry.is_object() || entry.value("id", std::string{}) != id.get<std::string>()) continue;
                if (entry.value("name", std::string{}) == port) port_id = id.get<std::string>();
            }
        }
        std::set<std::string> port_nets;
        if (const auto connections = graph.find("connections");
            connections != graph.end() && connections->is_array()) {
            for (const auto& connection : *connections) {
                if (!connection.is_object()) continue;
                if (connection.value("owner", std::string{}) != port_id) continue;
                for (const auto& net : connection.value("net_ids", nlohmann::json::array()))
                    if (net.is_string()) port_nets.insert(net.get<std::string>());
            }
        }
        const auto nets = graph.find("nets");
        if (nets != graph.end() && nets->is_array()) {
            for (const auto& net : *nets) {
                if (!net.is_object()) continue;
                if (net.value("parent", std::string{}) != definition->value("id", std::string{})) continue;
                if (net.value("name", std::string{}) != port) continue;
                if (port_nets.count(net.value("id", std::string{})) != 0) continue;
                plan.error = "module '" + source_module + "' already has a signal named '" + port +
                             "', so renaming the port would be ambiguous";
                return plan;
            }
        }
        const std::string mask = MaskCommentsAndStrings(text);
        // Every port declaration is a span the body scan must not treat as a use: in a body-style
        // module the declaration sits inside the body, and renaming it twice is not a rename.
        std::vector<std::pair<std::size_t, std::size_t>> declarations;
        for (const auto& port_id : definition->value("ports", nlohmann::json::array())) {
            if (!port_id.is_string()) continue;
            std::string other_name;
            for (const auto& entry : graph.value("ports", nlohmann::json::array())) {
                if (!entry.is_object() || entry.value("id", std::string{}) != port_id.get<std::string>()) continue;
                other_name = entry.value("name", std::string{});
            }
            if (other_name.empty()) continue;
            const PortDeclaration other = LocatePortDeclaration(text, source_module, other_name);
            if (other.ok) declarations.push_back({other.start, other.end});
        }
        const auto inside_declaration = [&declarations](std::size_t at) {
            for (const auto& range : declarations)
                if (at >= range.first && at < range.second) return true;
            return false;
        };
        for (std::size_t at = body.body_start; at < body.body_end && at < mask.size();) {
            if (!(std::isalpha(static_cast<unsigned char>(mask[at])) != 0 || mask[at] == '_')) {
                ++at;
                continue;
            }
            const std::size_t from = at;
            while (at < mask.size() && (std::isalnum(static_cast<unsigned char>(mask[at])) != 0 ||
                                        mask[at] == '_' || mask[at] == '$'))
                ++at;
            if (text.substr(from, at - from) != port) continue;
            if (inside_declaration(from)) continue;
            plan.edits.push_back({path, from, at, new_name,
                                  "use of " + source_module + "." + port + " in the module body"});
        }
        for (const auto& instance : body.instances) {
            // An instance binding inside the same file was already handled by the binding pass;
            // the body scan would otherwise rename the `.a(...)` pin name as well, and a pin name
            // belongs to the instantiated module, not to this one.
            (void)instance;
        }
    }

    // Every named binding of this port in every module that instantiates it.
    for (const auto& item : files.items()) {
        const std::string file_path = item.key();
        if (!item.value().is_string()) continue;
        const std::string file_text = item.value().get<std::string>();
        for (const std::string& owner : ModuleNames(file_text)) {
            SourceModuleSpan span;
            try {
                span = ScanModule(file_text, owner);
            } catch (const std::exception&) {
                continue;
            }
            for (const auto& instance : span.instances) {
                if (SourceModuleName(instance.module) != source_module) continue;
                const nlohmann::json binding = LocateBinding(file_text, owner, instance.name, port);
                if (!binding.value("ok", false)) {
                    const std::string code = binding.contains("refusal")
                                                 ? binding.at("refusal").value("code", std::string{})
                                                 : std::string{};
                    if (code == "patch.port_not_found") {
                        plan.skipped.push_back(instance.name + " does not bind '" + port +
                                               "' by name (it may bind by position, which a rename keeps valid)");
                        continue;
                    }
                    plan.error = "cannot locate the binding " + owner + "." + instance.name + "." + port +
                                 ": " + (binding.contains("refusal")
                                             ? binding.at("refusal").value("message", std::string{})
                                             : std::string{"unknown reason"});
                    return plan;
                }
                const auto span_json = binding.at("span");
                const std::size_t start = span_json.value("start", 0);
                const std::size_t end = span_json.value("end", 0);
                std::string found;
                std::size_t name_start = 0;
                std::size_t name_end = 0;
                if (!BindingNameSpan(file_text, start, end, &found, &name_start, &name_end)) {
                    plan.error = "the binding " + owner + "." + instance.name + "." + port +
                                 " is not a named binding, so it cannot be renamed";
                    return plan;
                }
                if (found != port) {
                    plan.error = "the binding " + owner + "." + instance.name + " names '" + found +
                                 "' where the graph says '" + port + "'";
                    return plan;
                }
                plan.edits.push_back({file_path, name_start, name_end, new_name,
                                      "binding " + instance.name + "." + port + " in " + owner});
            }
        }
    }

    // Edits must not overlap, and applying them back to front keeps earlier offsets valid.
    std::sort(plan.edits.begin(), plan.edits.end(), [](const PortTextEdit& left, const PortTextEdit& right) {
        if (left.path != right.path) return left.path < right.path;
        return left.start < right.start;
    });
    for (std::size_t index = 1; index < plan.edits.size(); ++index) {
        const PortTextEdit& previous = plan.edits[index - 1];
        const PortTextEdit& current = plan.edits[index];
        if (previous.path == current.path && current.start < previous.end) {
            plan.error = "two edits overlap in '" + current.path +
                         "', which would mean the same bytes are changed twice";
            return plan;
        }
    }
    plan.ok = true;
    return plan;
}

namespace {

// Does the module body drive this name with `assign`, with an instance output, or inside an
// `always` block? A small textual answer, because that is what the source says.
struct DriverShape {
    bool continuous = false;
    bool procedural = false;
};

DriverShape ScanDrivers(const std::string& text, const std::string& module, const std::string& port) {
    DriverShape shape;
    const std::string masked = MaskCommentsAndStrings(text);
    const SourceModuleSpan span = ScanModule(text, module);
    const std::string body = masked.substr(span.body_start, span.body_end - span.body_start);
    const auto is_word_char = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '$';
    };
    // `assign <lhs> = ...` where the left-hand side mentions the port.
    for (std::size_t at = body.find("assign"); at != std::string::npos; at = body.find("assign", at + 1)) {
        const std::size_t start = at + 6;
        const std::size_t equals = body.find('=', start);
        if (equals == std::string::npos) continue;
        std::string lhs = body.substr(start, equals - start);
        for (std::size_t at_name = lhs.find(port); at_name != std::string::npos;
             at_name = lhs.find(port, at_name + 1)) {
            const bool left_ok = at_name == 0 || !is_word_char(lhs[at_name - 1]);
            const std::size_t after = at_name + port.size();
            const bool right_ok = after >= lhs.size() || !is_word_char(lhs[after]);
            if (left_ok && right_ok) shape.continuous = true;
        }
    }
    // `always` ... `end`: does the port appear inside one?
    for (std::size_t at = body.find("always"); at != std::string::npos; at = body.find("always", at + 1)) {
        std::size_t close = body.find("end", at);
        if (close == std::string::npos) close = body.size();
        const std::string block = body.substr(at, close - at);
        for (std::size_t at_name = block.find(port); at_name != std::string::npos;
             at_name = block.find(port, at_name + 1)) {
            const bool left_ok = at_name == 0 || !is_word_char(block[at_name - 1]);
            const std::size_t after = at_name + port.size();
            const bool right_ok = after >= block.size() || !is_word_char(block[after]);
            if (left_ok && right_ok) shape.procedural = true;
        }
    }
    return shape;
}

}  // namespace

PortRenamePlan PlanPortWidth(const nlohmann::json& graph, const nlohmann::json& files,
                             const std::string& module, const std::string& port, int width) {
    PortRenamePlan plan;
    plan.module = module;
    plan.port = port;
    plan.new_name = std::to_string(width);
    if (width < 1 || width > 65536) {
        plan.error = "a port width must be between 1 and 65536 bits";
        return plan;
    }
    const std::vector<const nlohmann::json*> matches = MatchingDefs(graph, module);
    if (matches.empty()) {
        plan.error = "module '" + module + "' does not exist in this graph";
        return plan;
    }
    const nlohmann::json* definition = matches.front();
    const std::string source_module = SourceModuleName(definition->value("name", std::string{}));
    plan.source_module = source_module;
    const std::string path = Text(*definition, "file");
    if (!files.contains(path) || !files.at(path).is_string()) {
        plan.error = "the source of '" + path + "' is not loaded, so nothing can be edited";
        return plan;
    }
    const std::string text = files.at(path).get<std::string>();
    const PortDeclaration declaration = LocatePortDeclaration(text, source_module, port);
    if (!declaration.ok) {
        plan.error = declaration.error;
        return plan;
    }
    if (declaration.direction.empty()) {
        plan.error = "the declaration of '" + port + "' shares its keywords with earlier names, so "
                     "changing its width would change theirs too";
        return plan;
    }
    if (declaration.range_is_parameterised) {
        plan.error = "the width of '" + port + "' comes from a parameter (" + declaration.range_text +
                     "); change the parameter or the instantiation instead of the declaration";
        return plan;
    }
    // Every binding of this port must already agree on the bit count.
    nlohmann::json instances = graph.value("instances", nlohmann::json::array());
    for (const auto& definition_entry : graph.value("defs", nlohmann::json::array())) {
        if (!definition_entry.is_object()) continue;
        for (const auto& instance_id : definition_entry.value("instances", nlohmann::json::array())) {
            if (!instance_id.is_string()) continue;
            for (const auto& instance : instances) {
                if (!instance.is_object()) continue;
                if (instance.value("id", std::string{}) != instance_id.get<std::string>()) continue;
                if (SourceModuleName(instance.value("module_ref", std::string{})) != source_module) continue;
                const std::string instance_name = instance.value("name", std::string{});
                for (const auto& connection : graph.value("connections", nlohmann::json::array())) {
                    if (!connection.is_object()) continue;
                    if (connection.value("owner", std::string{}) != instance.value("id", std::string{})) continue;
                    if (connection.value("pin", std::string{}) != port) continue;
                    const auto bits = connection.value("bits", nlohmann::json::array());
                    const auto actual = static_cast<int>(bits.size());
                    if (actual != width) {
                        plan.error = "instance '" + instance_name + "' binds " + port + " with " +
                                     std::to_string(actual) + " bit(s), not " + std::to_string(width) +
                                     "; widen the connection first or pick a matching width";
                        return plan;
                    }
                }
            }
        }
    }
    // A changed width also changes what reaches every pin the port's net feeds. Those pins keep
    // their own width, so widening here and not there truncates the connection silently -- which is
    // exactly the failure this feature exists to prevent, and the one the elaborator does NOT warn
    // about.
    {
        std::string port_id;
        for (const auto& id : definition->value("ports", nlohmann::json::array())) {
            if (!id.is_string()) continue;
            for (const auto& entry : graph.value("ports", nlohmann::json::array())) {
                if (!entry.is_object() || entry.value("id", std::string{}) != id.get<std::string>()) continue;
                if (entry.value("name", std::string{}) == port) port_id = id.get<std::string>();
            }
        }
        std::set<std::string> port_nets;
        for (const auto& connection : graph.value("connections", nlohmann::json::array())) {
            if (!connection.is_object()) continue;
            if (connection.value("owner", std::string{}) != port_id) continue;
            for (const auto& net : connection.value("net_ids", nlohmann::json::array()))
                if (net.is_string()) port_nets.insert(net.get<std::string>());
        }
        for (const auto& connection : graph.value("connections", nlohmann::json::array())) {
            if (!connection.is_object()) continue;
            const std::string owner = connection.value("owner", std::string{});
            if (owner == port_id) continue;
            std::string owner_name;
            bool is_instance = false;
            for (const auto& instance : graph.value("instances", nlohmann::json::array())) {
                if (!instance.is_object() || instance.value("id", std::string{}) != owner) continue;
                owner_name = instance.value("name", std::string{});
                is_instance = true;
            }
            if (!is_instance) continue;
            bool reaches = false;
            for (const auto& net : connection.value("net_ids", nlohmann::json::array()))
                if (net.is_string() && port_nets.count(net.get<std::string>()) != 0) reaches = true;
            if (!reaches) continue;
            const int carried = static_cast<int>(connection.value("bits", nlohmann::json::array()).size());
            if (carried == 0 || carried == width) continue;
            plan.error = "instance '" + owner_name + "' takes " + std::to_string(carried) +
                         " bit(s) on pin '" + connection.value("pin", std::string{}) + "', so " +
                         std::to_string(width) + " bit(s) would be truncated; widen that connection "
                         "or pick a matching width";
            return plan;
        }
    }

    // An `assign` inside the module writes the port with its own width (`assign io = en ? 8'bz : 8'b0;`).
    // Widening the declaration alone would leave the two disagreeing, and the elaborator does not
    // say so -- verification catches it, but a refusal at planning time can name the reason.
    {
        const DriverShape body = ScanDrivers(text, source_module, port);
        if (body.continuous) {
            plan.error = "the module assigns '" + port + "' itself, so its width is written in the "
                         "module body too; change those assignments first or pick the width they use";
            return plan;
        }
    }

    const std::string wanted = "[" + std::to_string(width - 1) + ":0]";
    if (declaration.range_start != kNoOffset) {
        if (declaration.range_text == wanted) {
            plan.error = "the port is already " + std::to_string(width) + " bit(s) wide";
            return plan;
        }
        plan.edits.push_back({path, declaration.range_start, declaration.range_end, wanted,
                              "width of " + source_module + "." + port});
    } else if (width > 1) {
        // No range today: insert one right after the direction keyword (and its net type, if any).
        std::size_t at = declaration.keyword_end;
        if (at == kNoOffset) {
            plan.error = "cannot find where to insert a range for '" + port + "'";
            return plan;
        }
        if (!declaration.net_type.empty()) {
            const std::string needle = declaration.net_type;
            const std::size_t found = text.find(needle, declaration.keyword_end);
            if (found != std::string::npos && found < declaration.name_start) at = found + needle.size();
        }
        plan.edits.push_back({path, at, at, " " + wanted, "width of " + source_module + "." + port});
    } else {
        plan.error = "the port is already one bit wide";
        return plan;
    }
    plan.declaration_path = path;
    plan.ok = true;
    return plan;
}

PortRenamePlan PlanPortDirection(const nlohmann::json& graph, const nlohmann::json& files,
                                 const std::string& module, const std::string& port,
                                 const std::string& direction) {
    PortRenamePlan plan;
    plan.module = module;
    plan.port = port;
    plan.new_name = direction;
    if (direction != "input" && direction != "output") {
        plan.error = direction == "inout"
                         ? "inout is refused: three-state behaviour is not modelled, so the keyword "
                           "would claim semantics this engine cannot verify"
                         : "'" + direction + "' is not a port direction";
        return plan;
    }
    const std::vector<const nlohmann::json*> matches = MatchingDefs(graph, module);
    if (matches.empty()) {
        plan.error = "module '" + module + "' does not exist in this graph";
        return plan;
    }
    const nlohmann::json* definition = matches.front();
    const std::string source_module = SourceModuleName(definition->value("name", std::string{}));
    plan.source_module = source_module;
    const std::string path = Text(*definition, "file");
    if (!files.contains(path) || !files.at(path).is_string()) {
        plan.error = "the source of '" + path + "' is not loaded, so nothing can be edited";
        return plan;
    }
    const std::string text = files.at(path).get<std::string>();
    const PortDeclaration declaration = LocatePortDeclaration(text, source_module, port);
    if (!declaration.ok) {
        plan.error = declaration.error;
        return plan;
    }
    if (declaration.direction.empty() || declaration.keyword_start == kNoOffset) {
        plan.error = "the declaration of '" + port + "' has no direction keyword of its own";
        return plan;
    }
    if (declaration.direction == direction) {
        plan.error = "the port is already an " + direction + " port";
        return plan;
    }
    // An input port is a sink: nothing inside the module may drive its net. The body is checked as
    // text as well as through the graph, because an `assign` inside the module is a driver the
    // graph does not always spell out (the elaborator may fold it into a connection, or not at all).
    if (direction == "input") {
        const DriverShape shape = ScanDrivers(text, source_module, port);
        if (shape.continuous || shape.procedural) {
            plan.error = "the module drives '" + port + "' itself (" +
                         (shape.continuous ? "a continuous assignment" : "an always block") +
                         "), so it cannot become an input port";
            return plan;
        }
    }
    if (direction == "input") {
        std::string port_id;
        for (const auto& id : definition->value("ports", nlohmann::json::array())) {
            if (!id.is_string()) continue;
            for (const auto& entry : graph.value("ports", nlohmann::json::array())) {
                if (!entry.is_object() || entry.value("id", std::string{}) != id.get<std::string>()) continue;
                if (entry.value("name", std::string{}) == port) port_id = id.get<std::string>();
            }
        }
        std::set<std::string> port_nets;
        for (const auto& connection : graph.value("connections", nlohmann::json::array())) {
            if (!connection.is_object()) continue;
            if (connection.value("owner", std::string{}) != port_id) continue;
            for (const auto& net : connection.value("net_ids", nlohmann::json::array()))
                if (net.is_string()) port_nets.insert(net.get<std::string>());
        }
        for (const auto& connection : graph.value("connections", nlohmann::json::array())) {
            if (!connection.is_object()) continue;
            if (connection.value("direction", std::string{}) != "output") continue;
            const std::string owner = connection.value("owner", std::string{});
            if (owner == port_id) continue;
            bool drives = false;
            for (const char* table : {"cells", "instances"}) {
                const auto entries = graph.find(table);
                if (entries == graph.end() || !entries->is_array()) continue;
                for (const auto& entry : *entries)
                    if (entry.is_object() && entry.value("id", std::string{}) == owner) drives = true;
            }
            if (!drives) continue;
            for (const auto& net : connection.value("net_ids", nlohmann::json::array())) {
                if (!net.is_string() || port_nets.count(net.get<std::string>()) == 0) continue;
                plan.error = "the net of '" + port + "' is already driven inside '" + source_module +
                             "', so it cannot become an input port";
                return plan;
            }
        }
    }
    plan.declaration_path = path;
    plan.edits.push_back({path, declaration.keyword_start, declaration.keyword_end, direction,
                          "direction of " + source_module + "." + port});
    plan.ok = true;
    return plan;
}

PortRenamePlan PlanPortReconnect(const nlohmann::json& graph, const nlohmann::json& files,
                                 const std::string& module, const std::string& port,
                                 const std::string& signal, const std::string& instance) {
    PortRenamePlan plan;
    plan.module = module;
    plan.port = port;
    plan.new_name = signal;
    if (signal.empty()) {
        plan.error = "a reconnect needs the signal to connect to";
        return plan;
    }
    const std::vector<const nlohmann::json*> matches = MatchingDefs(graph, module);
    if (matches.empty()) {
        plan.error = "module '" + module + "' does not exist in this graph";
        return plan;
    }
    const nlohmann::json* definition = matches.front();
    const std::string source_module = SourceModuleName(definition->value("name", std::string{}));
    plan.source_module = source_module;

    // The port's width and direction, from the graph.
    std::string port_id;
    int port_width = 0;
    std::string port_direction;
    for (const auto& id : definition->value("ports", nlohmann::json::array())) {
        if (!id.is_string()) continue;
        for (const auto& entry : graph.value("ports", nlohmann::json::array())) {
            if (!entry.is_object() || entry.value("id", std::string{}) != id.get<std::string>()) continue;
            if (entry.value("name", std::string{}) != port) continue;
            port_id = id.get<std::string>();
            port_width = entry.value("width", 0);
            port_direction = entry.value("direction", std::string{});
        }
    }
    if (port_id.empty()) {
        plan.error = "module '" + source_module + "' has no port named '" + port + "'";
        return plan;
    }

    // Which instances bind this port? One name may be edited; several names need a choice.
    std::vector<std::string> binding_instances;
    for (const auto& parent_def : graph.value("defs", nlohmann::json::array())) {
        if (!parent_def.is_object()) continue;
        for (const auto& instance_entry : graph.value("instances", nlohmann::json::array())) {
            if (!instance_entry.is_object()) continue;
            if (instance_entry.value("parent", std::string{}) != parent_def.value("id", std::string{})) continue;
            if (SourceModuleName(instance_entry.value("module_ref", std::string{})) != source_module) continue;
            const std::string name = instance_entry.value("name", std::string{});
            if (name.empty()) continue;
            binding_instances.push_back(name);
        }
    }
    if (binding_instances.empty()) {
        plan.error = "no instance binds '" + source_module + "." + port +
                     "', so there is nothing to reconnect";
        return plan;
    }
    const std::string wanted_instance = instance;
    if (wanted_instance.empty() && binding_instances.size() > 1) {
        std::string names;
        for (const auto& name : binding_instances) {
            if (!names.empty()) names += ", ";
            names += name;
        }
        plan.error = "the port is bound by " + std::to_string(binding_instances.size()) +
                     " instances (" + names + "); name which one to reconnect";
        return plan;
    }

    // The instance that binds it, in the parent's source.
    bool instance_seen = false;
    std::string seen_in_file;
    for (const auto& parent_def : graph.value("defs", nlohmann::json::array())) {
        if (!parent_def.is_object()) continue;
        for (const auto& instance_id : parent_def.value("instances", nlohmann::json::array())) {
            if (!instance_id.is_string()) continue;
            for (const auto& instance : graph.value("instances", nlohmann::json::array())) {
                if (!instance.is_object()) continue;
                if (instance.value("id", std::string{}) != instance_id.get<std::string>()) continue;
                if (SourceModuleName(instance.value("module_ref", std::string{})) != source_module) continue;
                if (!wanted_instance.empty() && instance.value("name", std::string{}) != wanted_instance) continue;
                instance_seen = true;
                const std::string parent_source =
                    SourceModuleName(parent_def.value("name", std::string{}));
                const std::string path = parent_def.value("file", std::string{});
                seen_in_file = path;
                if (!files.contains(path) || !files.at(path).is_string()) continue;
                const std::string text = files.at(path).get<std::string>();
                const nlohmann::json located = LocateBinding(
                    text, parent_source, instance.value("name", std::string{}), port);
                if (located.is_null() || !located.is_object()) continue;
                const nlohmann::json span = located.value("span", nlohmann::json::object());
                if (!span.is_object() || !span.contains("start") || !span.contains("end")) continue;
                const int start = span.value("start", 0);
                const int end = span.value("end", 0);
                if (start < 0 || end <= start || static_cast<std::size_t>(end) > text.size()) continue;

                // The target must exist in the parent and agree with the port's width. A name can
                // be both a parent port and the net behind it; both are checked, because connecting
                // to either one with the wrong number of bits truncates the same way.
                bool target_found = false;
                for (const auto& net : graph.value("nets", nlohmann::json::array())) {
                    if (!net.is_object()) continue;
                    if (net.value("parent", std::string{}) != parent_def.value("id", std::string{})) continue;
                    if (net.value("name", std::string{}) != signal) continue;
                    target_found = true;
                    const int width = net.value("width", 0);
                    if (width != port_width) {
                        plan.error = "the net '" + signal + "' is " + std::to_string(width) +
                                     " bit(s) but '" + port + "' is " + std::to_string(port_width) +
                                     "; the connection would not mean what it says";
                        return plan;
                    }
                }
                for (const auto& parent_port_id : parent_def.value("ports", nlohmann::json::array())) {
                    if (!parent_port_id.is_string()) continue;
                    for (const auto& entry : graph.value("ports", nlohmann::json::array())) {
                        if (!entry.is_object() || entry.value("id", std::string{}) != parent_port_id.get<std::string>()) continue;
                        if (entry.value("name", std::string{}) != signal) continue;
                        target_found = true;
                        const int width = entry.value("width", 0);
                        if (width != port_width) {
                            plan.error = "the port '" + signal + "' is " + std::to_string(width) +
                                         " bit(s) but '" + port + "' is " + std::to_string(port_width) +
                                         "; the connection would not mean what it says";
                            return plan;
                        }
                    }
                }
                if (!target_found) {
                    plan.error = "module '" + parent_source + "' has no signal named '" + signal + "'";
                    return plan;
                }
                // Two drivers on one net is not a connection, it is a short.
                if (port_direction == "output") {
                    for (const auto& connection : graph.value("connections", nlohmann::json::array())) {
                        if (!connection.is_object()) continue;
                        if (connection.value("direction", std::string{}) != "output") continue;
                        if (connection.value("owner", std::string{}) == instance.value("id", std::string{})) continue;
                        bool reaches = false;
                        for (const auto& net : graph.value("nets", nlohmann::json::array())) {
                            if (!net.is_object() || net.value("name", std::string{}) != signal) continue;
                            if (net.value("parent", std::string{}) != parent_def.value("id", std::string{})) continue;
                            for (const auto& net_id : connection.value("net_ids", nlohmann::json::array()))
                                if (net_id.is_string() && net_id.get<std::string>() == net.value("id", std::string{}))
                                    reaches = true;
                        }
                        if (!reaches) continue;
                        plan.error = "'" + signal + "' is already driven in '" + parent_source +
                                     "', so connecting '" + port + "' to it would give the net two drivers";
                        return plan;
                    }
                }
                // The span may cover the whole named binding (`.din(a)`) or only the expression
                // of a positional one (`(a)`). Replacing a named binding with a bare name would
                // mix the two styles, which the parser rejects -- so the replacement keeps the
                // shape the source already had.
                const std::string span_text =
                    text.substr(static_cast<std::size_t>(start), static_cast<std::size_t>(end - start));
                std::string replacement = signal;
                const std::size_t first = span_text.find_first_not_of(" \t\r\n");
                if (first != std::string::npos && span_text[first] == '.')
                    replacement = "." + port + "(" + signal + ")";
                plan.declaration_path = path;
                plan.edits.push_back({path, static_cast<std::size_t>(start), static_cast<std::size_t>(end),
                                      replacement,
                                      "binding of " + parent_source + "." +
                                          instance.value("name", std::string{}) + "." + port});
                plan.ok = true;
                return plan;
            }
        }
    }
    // Two very different situations must not share one message: an instance that does not bind the
    // port at all, and one that does bind it in a form this build cannot rewrite (a concatenation,
    // a parameterised expression). The second is a limitation, not an absence.
    if (instance_seen)
        plan.error = "'" + wanted_instance + "." + port + "' is bound in '" + seen_in_file +
                     "' by an expression this build cannot rewrite (only a plain signal or a slice "
                     "can be re-pointed)";
    else
        plan.error = "no instance binds '" + source_module + "." + port +
                     "', so there is nothing to reconnect";
    return plan;
}

PortRenamePlan PlanPortSigned(const nlohmann::json& graph, const nlohmann::json& files,
                              const std::string& module, const std::string& port, bool want_signed) {
    PortRenamePlan plan;
    plan.module = module;
    plan.port = port;
    plan.new_name = want_signed ? "signed" : "unsigned";
    const std::vector<const nlohmann::json*> matches = MatchingDefs(graph, module);
    if (matches.empty()) {
        plan.error = "module '" + module + "' does not exist in this graph";
        return plan;
    }
    const nlohmann::json* definition = matches.front();
    const std::string source_module = SourceModuleName(definition->value("name", std::string{}));
    plan.source_module = source_module;
    const std::string path = Text(*definition, "file");
    if (!files.contains(path) || !files.at(path).is_string()) {
        plan.error = "the source of '" + path + "' is not loaded, so nothing can be edited";
        return plan;
    }
    const std::string text = files.at(path).get<std::string>();
    const PortDeclaration declaration = LocatePortDeclaration(text, source_module, port);
    if (!declaration.ok) {
        plan.error = declaration.error;
        return plan;
    }
    if (declaration.direction.empty()) {
        plan.error = "the declaration of '" + port + "' shares its keywords with earlier names, so "
                     "changing its signedness would change theirs too";
        return plan;
    }
    const bool currently_signed = declaration.is_signed;
    if (currently_signed == want_signed) {
        plan.error = std::string("the port is already ") + (want_signed ? "signed" : "unsigned");
        return plan;
    }
    if (want_signed) {
        // Insert after the direction (and the net type, when one is written).
        std::size_t at = declaration.keyword_end;
        if (at == kNoOffset) {
            plan.error = "cannot find where to put the keyword for '" + port + "'";
            return plan;
        }
        if (!declaration.net_type.empty()) {
            const std::size_t found = text.find(declaration.net_type, declaration.keyword_end);
            if (found != std::string::npos && found < declaration.name_start)
                at = found + declaration.net_type.size();
        }
        plan.edits.push_back({path, at, at, " signed", "signedness of " + source_module + "." + port});
    } else {
        if (declaration.signed_start == kNoOffset) {
            plan.error = "the declaration spells no 'signed'/'unsigned' keyword to remove";
            return plan;
        }
        // Take the space in front of the keyword too, so the declaration does not keep a double gap.
        std::size_t start = declaration.signed_start;
        while (start > 0 && (text[start - 1] == ' ' || text[start - 1] == '\t')) --start;
        plan.edits.push_back({path, start, declaration.signed_end, "",
                              "signedness of " + source_module + "." + port});
    }
    plan.declaration_path = path;
    plan.ok = true;
    return plan;
}


PortRenamePlan PlanPortDataType(const nlohmann::json& graph, const nlohmann::json& files,
                                const std::string& module, const std::string& port,
                                const std::string& want) {
    PortRenamePlan plan;
    plan.module = module;
    plan.port = port;
    plan.new_name = want;
    if (want != "wire" && want != "reg") {
        plan.error = "'" + want + "' is not a net type this build can write";
        return plan;
    }
    const std::vector<const nlohmann::json*> matches = MatchingDefs(graph, module);
    if (matches.empty()) {
        plan.error = "module '" + module + "' does not exist in this graph";
        return plan;
    }
    const nlohmann::json* definition = matches.front();
    const std::string source_module = SourceModuleName(definition->value("name", std::string{}));
    plan.source_module = source_module;
    const std::string path = Text(*definition, "file");
    if (!files.contains(path) || !files.at(path).is_string()) {
        plan.error = "the source of '" + path + "' is not loaded, so nothing can be edited";
        return plan;
    }
    const std::string text = files.at(path).get<std::string>();
    const PortDeclaration declaration = LocatePortDeclaration(text, source_module, port);
    if (!declaration.ok) {
        plan.error = declaration.error;
        return plan;
    }
    if (declaration.direction.empty() || declaration.keyword_end == kNoOffset) {
        plan.error = "the declaration of '" + port + "' has no keywords of its own";
        return plan;
    }
    if (declaration.net_type == want) {
        plan.error = "the port is already declared " + want;
        return plan;
    }
    if (want == "reg" && declaration.direction != "output") {
        plan.error = "only an output port may be declared reg in Verilog-2005 ('" + port +
                     "' is an " + declaration.direction + ")";
        return plan;
    }
    const DriverShape shape = ScanDrivers(text, source_module, port);
    if (want == "reg" && shape.continuous && !shape.procedural) {
        plan.error = "'" + port + "' is driven by a continuous assignment, so reg would not compile";
        return plan;
    }
    if (want == "wire" && shape.procedural) {
        plan.error = "'" + port + "' is assigned inside an always block, so wire would not compile";
        return plan;
    }
    if (declaration.net_type_start != kNoOffset) {
        plan.edits.push_back({path, declaration.net_type_start, declaration.net_type_end, want,
                              "net type of " + source_module + "." + port});
    } else {
        // No net type written: put one right after the direction keyword.
        plan.edits.push_back({path, declaration.keyword_end, declaration.keyword_end, " " + want,
                              "net type of " + source_module + "." + port});
    }
    plan.declaration_path = path;
    plan.ok = true;
    return plan;
}

bool ApplyPortEdits(nlohmann::json* files, const PortRenamePlan& plan, std::string* error) {
    if (files == nullptr || !files->is_object()) {
        if (error) *error = "no file set to edit";
        return false;
    }
    if (!plan.ok) {
        if (error) *error = plan.error;
        return false;
    }
    // Work on a copy: a failure halfway must not leave a half-renamed design behind.
    nlohmann::json staged = *files;
    for (auto edit = plan.edits.rbegin(); edit != plan.edits.rend(); ++edit) {
        if (!staged.contains(edit->path) || !staged.at(edit->path).is_string()) {
            if (error) *error = "the file '" + edit->path + "' disappeared from the set";
            return false;
        }
        const std::string text = staged.at(edit->path).get<std::string>();
        const nlohmann::json patched =
            ApplySpanPatch(text, edit->start, edit->end, edit->replacement);
        if (!patched.value("ok", false)) {
            const std::string code = patched.contains("refusal")
                                         ? patched.at("refusal").value("code", std::string{})
                                         : std::string{};
            const std::string message = patched.contains("refusal")
                                            ? patched.at("refusal").value("message", std::string{})
                                            : std::string{"unknown reason"};
            if (error) *error = "the edit " + edit->reason + " in '" + edit->path + "' was refused (" +
                                code + "): " + message;
            return false;
        }
        // The patcher proves the bytes outside the span are untouched; keep that proof.
        if (!patched.value("audit", nlohmann::json::object()).value("prefix_unchanged", true) ||
            !patched.value("audit", nlohmann::json::object()).value("suffix_unchanged", true)) {
            if (error) *error = "the edit " + edit->reason + " in '" + edit->path +
                                "' changed bytes outside its span";
            return false;
        }
        staged[edit->path] = patched.value("text", std::string{});
    }
    *files = std::move(staged);
    return true;
}

nlohmann::json PortRenamePlanToJson(const PortRenamePlan& plan) {
    nlohmann::json edits = nlohmann::json::array();
    for (const auto& edit : plan.edits)
        edits.push_back({{"path", edit.path},
                         {"start", edit.start},
                         {"end", edit.end},
                         {"replacement", edit.replacement},
                         {"reason", edit.reason}});
    return {{"ok", plan.ok},
            {"source_module", plan.source_module},
            {"error", plan.error},
            {"module", plan.module},
            {"port", plan.port},
            {"new_name", plan.new_name},
            {"declaration_path", plan.declaration_path},
            {"edits", std::move(edits)},
            {"skipped", plan.skipped}};
}

}  // namespace sigflow::graph_edit::u2

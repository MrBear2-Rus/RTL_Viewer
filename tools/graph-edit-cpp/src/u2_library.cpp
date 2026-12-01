#include "graph_edit/u2_library.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <cctype>
#include <map>
#include <set>
#include <sstream>
#include <utility>

#include "graph_edit/u2_layers.h"
#include "graph_edit/u2_store.h"

namespace sigflow::graph_edit::u2 {
namespace {

bool Fail(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

bool HasCapability(const ComponentDefinition& definition, ComponentCapability capability) {
    return std::find(definition.capabilities.begin(), definition.capabilities.end(),
                     capability) != definition.capabilities.end();
}

bool WriteAtomically(const std::string& path, const std::string& contents, std::string* error) {
    const std::filesystem::path target(path);
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) return Fail(error, "cannot create '" + target.parent_path().string() + "': " + ec.message());
    std::string staging = path + ".staging";
    {
        std::ofstream output(staging, std::ios::binary | std::ios::trunc);
        if (!output) return Fail(error, "cannot write '" + staging + "'");
        output << contents;
        output.flush();
        if (!output) return Fail(error, "failed writing '" + staging + "'");
    }
    std::filesystem::rename(staging, target, ec);
    if (ec) {
        std::filesystem::remove(staging, ec);
        return Fail(error, "cannot publish '" + path + "'");
    }
    return true;
}

std::string ReadFile(const std::string& path, bool* ok) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        *ok = false;
        return {};
    }
    *ok = true;
    return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

std::string SanitizeModuleName(const std::string& name) {
    std::string result;
    result.reserve(name.size() + 3);
    result = "u2_";
    for (const char character : name) {
        const bool word = (character >= 'a' && character <= 'z') ||
                          (character >= 'A' && character <= 'Z') ||
                          (character >= '0' && character <= '9') || character == '_';
        result.push_back(word ? character : '_');
    }
    return result;
}

std::string PortDeclaration(const PortDecl& port) {
    std::string text = std::string(PortDirectionName(port.direction)) + " ";
    if (port.type.width > 1) {
        text += "[" + std::to_string(port.type.width - 1) + ":0] ";
    }
    text += port.name;
    return text;
}

bool ParseFragments(const nlohmann::json& document, const LockedLibrary& locked,
                    const std::map<std::string, std::string>& id_by_name,
                    std::vector<ComponentFragment>* fragments, std::string* error) {
    const auto found = document.find("fragments");
    if (found == document.end()) {
        if (error) error->clear();
        return true;
    }
    if (!found->is_array()) return Fail(error, "library fragments must be an array");
    std::set<std::string> ids;
    for (const auto& entry : *found) {
        if (!entry.is_object()) return Fail(error, "a library fragment must be an object");
        ComponentFragment fragment;
        fragment.id = entry.value("id", std::string{});
        fragment.definition_id = entry.value("definition_id", std::string{});
        // Authoring may name the component instead of writing its hash.
        if (fragment.definition_id.empty()) {
            const std::string name = entry.value("definition_name", std::string{});
            const auto resolved = id_by_name.find(name);
            if (resolved == id_by_name.end()) {
                return Fail(error, "fragment '" + fragment.id +
                                       "' names unknown definition '" + name + "'");
            }
            fragment.definition_id = resolved->second;
        }
        fragment.content = entry.value("content", std::string{});
        const auto provenance = entry.find("provenance");
        if (provenance == entry.end() || !provenance->is_object()) {
            return Fail(error, "fragment '" + fragment.id + "' has no provenance");
        }
        if (!ParseProvenanceKind(provenance->value("kind", std::string{}),
                                 &fragment.provenance.kind)) {
            return Fail(error, "fragment '" + fragment.id + "' has an unknown provenance kind");
        }
        fragment.provenance.source_component_id =
            provenance->value("source_component_id", std::string{});
        if (fragment.provenance.source_component_id.empty()) {
            const std::string name = provenance->value("source_component_name", std::string{});
            if (!name.empty()) {
                const auto resolved = id_by_name.find(name);
                if (resolved == id_by_name.end()) {
                    return Fail(error, "fragment '" + fragment.id +
                                           "' names unknown source component '" + name + "'");
                }
                fragment.provenance.source_component_id = resolved->second;
            }
        }
        fragment.provenance.source_reference =
            provenance->value("source_reference", std::string{});
        if (!ids.insert(fragment.id).second) {
            return Fail(error, "duplicate fragment id '" + fragment.id + "'");
        }
        std::string fragment_error;
        if (!ValidateFragmentProvenance(fragment, locked, &fragment_error)) {
            return Fail(error, "fragment '" + fragment.id + "': " + fragment_error);
        }
        if (fragment.content.empty()) {
            return Fail(error, "fragment '" + fragment.id + "' has no content");
        }
        fragments->push_back(std::move(fragment));
    }
    if (error) error->clear();
    return true;
}

}  // namespace

const ComponentDefinition* ComponentLibrary::Find(const std::string& definition_id) const {
    return locked.Find(definition_id);
}

const DefinitionBehaviour* ComponentLibrary::BehaviourOf(const std::string& definition_id) const {
    const auto found = behaviour.find(definition_id);
    return found == behaviour.end() ? nullptr : &found->second;
}

std::string ComponentLibraryPathFor(const std::string& project_config_path) {
    if (project_config_path.empty()) return {};
    return (std::filesystem::path(project_config_path).parent_path() / "component-library.json")
        .string();
}

std::string ComponentLibraryDirectory(const std::string& work_directory) {
    return (std::filesystem::path(work_directory) / "cpp-engine" / "component-library").string();
}

bool ParseComponentLibrary(const nlohmann::json& document, ComponentLibrary* library,
                           std::string* error) {
    if (!library) return Fail(error, "no library output");
    if (!document.is_object()) return Fail(error, "a component library must be a JSON object");
    if (document.value("schema", std::string{}) != kComponentLibrarySchema) {
        return Fail(error, "unsupported component library schema");
    }
    const std::string library_id = document.value("library_id", std::string{});
    const std::string library_version = document.value("library_version", std::string{});
    if (library_id.empty()) return Fail(error, "the component library has no id");
    if (library_version.empty()) return Fail(error, "the component library has no version");

    const auto definitions_in = document.find("definitions");
    if (definitions_in == document.end() || !definitions_in->is_array() ||
        definitions_in->empty()) {
        return Fail(error, "the component library declares no definitions");
    }

    std::map<std::string, std::string> id_by_name;
    std::map<std::string, std::string> version_by_name;
    for (const auto& entry : *definitions_in) {
        if (!entry.is_object()) return Fail(error, "a library definition must be an object");
        const std::string name = entry.value("name", std::string{});
        const std::string version = entry.value("version", std::string{});
        if (name.empty() || version.empty()) {
            return Fail(error, "every library definition needs a name and a version");
        }
        if (!id_by_name.emplace(name, ComponentDefinitionId(library_id, name, version)).second) {
            return Fail(error, "duplicate definition name '" + name + "'");
        }
        version_by_name[name] = version;
    }

    std::vector<ComponentDefinition> definitions;
    definitions.reserve(definitions_in->size());
    for (const auto& entry : *definitions_in) {
        // The authored file may leave the derived fields out; they are filled in
        // here so the document and the contract cannot disagree.
        nlohmann::json normalised = entry;
        const std::string name = entry.value("name", std::string{});
        const std::string version = entry.value("version", std::string{});
        normalised["schema"] = "sigflow.ir/component-definition/1";
        normalised["library_id"] = library_id;
        normalised["library_version"] = library_version;
        normalised["id"] = id_by_name.at(name);
        // Authoring names its dependencies; the contract wants ids.
        const auto depends_on = normalised.find("depends_on");
        if (depends_on != normalised.end()) {
            if (!depends_on->is_array()) return Fail(error, "depends_on must be an array");
            nlohmann::json dependencies = nlohmann::json::array();
            for (const auto& dependency : *depends_on) {
                if (!dependency.is_string()) {
                    return Fail(error, "depends_on entries must be component names");
                }
                const std::string dependency_name = dependency.get<std::string>();
                const auto resolved = id_by_name.find(dependency_name);
                if (resolved == id_by_name.end()) {
                    return Fail(error, "definition '" + name + "' depends on unknown component '" +
                                           dependency_name + "'");
                }
                dependencies.push_back({{"component_id", resolved->second},
                                        {"minimum_version", version_by_name.at(dependency_name)}});
            }
            normalised["dependencies"] = std::move(dependencies);
        }
        ComponentDefinition definition;
        std::string definition_error;
        if (!ComponentDefinitionFromJson(normalised, &definition, &definition_error)) {
            return Fail(error, "definition '" + name + "': " + definition_error);
        }
        if (definition.semantic_digest.empty()) {
            definition.semantic_digest = ComponentSemanticDigest(definition);
        }
        definitions.push_back(std::move(definition));
    }

    LockedLibrary locked;
    std::string lock_error;
    if (!LockLibrary(library_id, library_version, definitions, &locked, &lock_error)) {
        return Fail(error, lock_error);
    }

    ComponentLibrary built;
    built.library_id = library_id;
    built.library_version = library_version;
    built.locked = locked;

    if (!ParseFragments(document, locked, id_by_name, &built.fragments, error)) return false;

    // Behaviour data is keyed by definition name in the authored file.
    const auto behaviour = document.find("behaviour");
    if (behaviour != document.end()) {
        if (!behaviour->is_object()) return Fail(error, "library behaviour must be an object");
        for (auto entry = behaviour->begin(); entry != behaviour->end(); ++entry) {
            const ComponentDefinition* definition = nullptr;
            for (const auto& candidate : locked.definitions) {
                if (candidate.name == entry.key()) definition = &candidate;
            }
            if (definition == nullptr) {
                return Fail(error, "behaviour names unknown definition '" + entry.key() + "'");
            }
            DefinitionBehaviour data;
            data.body = entry.value().value("body", std::string{});
            const auto expressions = entry.value().find("expressions");
            if (expressions != entry.value().end()) {
                if (!expressions->is_object()) {
                    return Fail(error, "behaviour expressions for '" + entry.key() +
                                           "' must be an object");
                }
                for (auto item = expressions->begin(); item != expressions->end(); ++item) {
                    if (!item.value().is_string()) {
                        return Fail(error, "behaviour expression '" + item.key() +
                                               "' must be a string");
                    }
                    data.expressions[item.key()] = item.value().get<std::string>();
                }
            }
            const auto table = entry.value().find("table");
            if (table != entry.value().end()) {
                if (!table->is_array()) {
                    return Fail(error, "behaviour table for '" + entry.key() + "' must be an array");
                }
                for (const auto& row : *table) {
                    if (!row.is_string()) {
                        return Fail(error, "behaviour table rows must be strings");
                    }
                    data.table.push_back(row.get<std::string>());
                }
            }
            built.behaviour[definition->id] = std::move(data);
        }
    }

    // A declared capability must have the data that serves it.
    for (const auto& definition : locked.definitions) {
        const auto found = built.behaviour.find(definition.id);
        const DefinitionBehaviour* data = found == built.behaviour.end() ? nullptr : &found->second;
        if (HasCapability(definition, ComponentCapability::emission)) {
            if (definition.emit_function != "verilog-structural") {
                return Fail(error, "definition '" + definition.name +
                                       "' declares emission with an unknown emitter '" +
                                       definition.emit_function + "'");
            }
            if (data == nullptr || (data->body.empty() && data->expressions.empty())) {
                return Fail(error, "definition '" + definition.name +
                                       "' declares emission but carries no body");
            }
        }
        if (HasCapability(definition, ComponentCapability::proof)) {
            if (definition.proof_checker != "table-vs-emitted") {
                return Fail(error, "definition '" + definition.name +
                                       "' declares proof with an unknown checker '" +
                                       definition.proof_checker + "'");
            }
            if (data == nullptr || data->table.empty()) {
                return Fail(error, "definition '" + definition.name +
                                       "' declares proof but carries no truth table");
            }
            if (data->expressions.empty()) {
                return Fail(error, "definition '" + definition.name +
                                       "' claims a per-input proof but declares no expressions");
            }
            // A proof that is undefined must be refused when the library is
            // authored, not downgraded to a weaker claim later.
            if (HasParameterizedPorts(definition)) {
                return Fail(error, "definition '" + definition.name +
                                       "' claims a per-input proof but its ports are "
                                       "parameterized, so a table proof is undefined");
            }
            for (const auto& port : definition.ports) {
                if (port.type.width != 1 || !port.width_param.empty()) {
                    return Fail(error, "definition '" + definition.name +
                                           "' claims a per-input proof but port '" + port.name +
                                           "' is not a single bit");
                }
            }
        }
    }

    // The normalised document is the library identity: it holds every derived
    // field, so two readers of the same library always agree on the digest.
    nlohmann::json normalised = nlohmann::json::object();
    normalised["schema"] = kComponentLibrarySchema;
    normalised["library_id"] = library_id;
    normalised["library_version"] = library_version;
    nlohmann::json definition_documents = nlohmann::json::array();
    for (const auto& definition : locked.definitions) {
        definition_documents.push_back(ComponentDefinitionToJson(definition));
    }
    normalised["definitions"] = std::move(definition_documents);
    nlohmann::json fragment_documents = nlohmann::json::array();
    for (const auto& fragment : built.fragments) {
        fragment_documents.push_back(
            {{"id", fragment.id},
             {"definition_id", fragment.definition_id},
             {"content", fragment.content},
             {"provenance", {{"kind", ProvenanceKindName(fragment.provenance.kind)},
                             {"source_component_id", fragment.provenance.source_component_id},
                             {"source_reference", fragment.provenance.source_reference}}}});
    }
    normalised["fragments"] = std::move(fragment_documents);
    nlohmann::json behaviour_document = nlohmann::json::object();
    for (const auto& definition : locked.definitions) {
        const auto found = built.behaviour.find(definition.id);
        if (found == built.behaviour.end()) continue;
        behaviour_document[definition.name] = {{"body", found->second.body},
                                               {"expressions", found->second.expressions},
                                               {"table", found->second.table}};
    }
    normalised["behaviour"] = std::move(behaviour_document);

    built.digest = JsonDigest(normalised);
    built.document = std::move(normalised);
    *library = std::move(built);
    if (error) error->clear();
    return true;
}

bool LoadComponentLibraryFile(const std::string& path, ComponentLibrary* library,
                              std::string* error) {
    bool ok = false;
    const std::string contents = ReadFile(path, &ok);
    if (!ok) return Fail(error, "cannot read the component library '" + path + "'");
    nlohmann::json document;
    try {
        document = nlohmann::json::parse(contents);
    } catch (const std::exception& exception) {
        return Fail(error, std::string("the component library is not valid JSON: ") +
                               exception.what());
    }
    return ParseComponentLibrary(document, library, error);
}

bool StoreComponentLibrary(const std::string& work_directory, const ComponentLibrary& library,
                           std::string* error) {
    if (library.digest.empty()) return Fail(error, "the component library has no digest");
    FileBlobSink sink(ComponentLibraryDirectory(work_directory));
    return sink.Put(library.digest, library.document, error);
}

bool LoadStoredComponentLibrary(const std::string& work_directory, const std::string& digest,
                                ComponentLibrary* library, std::string* error) {
    if (digest.empty()) return Fail(error, "no component library digest was given");
    FileBlobSink sink(ComponentLibraryDirectory(work_directory));
    nlohmann::json document;
    if (!sink.Get(digest, &document, error)) return false;
    ComponentLibrary parsed;
    if (!ParseComponentLibrary(document, &parsed, error)) return false;
    if (parsed.digest != digest) {
        return Fail(error, "the stored component library does not match its digest");
    }
    if (library) *library = std::move(parsed);
    if (error) error->clear();
    return true;
}

bool ValidateLibraryLock(const ComponentLibrary& library, const std::string& expected_version,
                         const std::string& expected_digest, std::string* error) {
    if (expected_version.empty() || expected_digest.empty()) {
        return Fail(error, "the locked component library identity is incomplete");
    }
    if (library.library_version != expected_version) {
        return Fail(error, "component library version drifted from '" + expected_version + "' to '" +
                               library.library_version + "'");
    }
    if (library.digest != expected_digest) {
        return Fail(error, "component library content drifted from the locked digest");
    }
    std::string lock_error;
    if (!ValidateLockedLibrary(library.locked, &lock_error)) {
        return Fail(error, "the locked component library is inconsistent: " + lock_error);
    }
    if (error) error->clear();
    return true;
}

// ---------------------------------------------------------------------------
// Expression evaluation over the emitted RTL
// ---------------------------------------------------------------------------

namespace {

void SkipSpace(const std::string& text, std::size_t* position) {
    while (*position < text.size() &&
           std::isspace(static_cast<unsigned char>(text[*position])) != 0) {
        ++*position;
    }
}

// Recursive descent over the small expression language the emitter produces:
// identifiers, 0/1 literals, ~ ! & | ^ ( ) and ?:. Anything else is an error so
// a proof can never "pass" over syntax it did not understand.
struct ExpressionParser {
    const std::string& text;
    const std::map<std::string, int>& env;
    std::size_t position = 0;
    std::string error;

    bool Parse(int* value) {
        if (!ParseTernary(value)) return false;
        SkipSpace(text, &position);
        if (position != text.size()) {
            error = "unexpected trailing text in '" + text + "'";
            return false;
        }
        return true;
    }

    bool ParseTernary(int* value) {
        int condition = 0;
        if (!ParseOr(&condition)) return false;
        SkipSpace(text, &position);
        if (position < text.size() && text[position] == '?') {
            ++position;
            int when_true = 0;
            int when_false = 0;
            if (!ParseTernary(&when_true)) return false;
            SkipSpace(text, &position);
            if (position >= text.size() || text[position] != ':') {
                error = "expected ':' in '" + text + "'";
                return false;
            }
            ++position;
            if (!ParseTernary(&when_false)) return false;
            *value = condition ? when_true : when_false;
            return true;
        }
        *value = condition;
        return true;
    }

    bool ParseOr(int* value) {
        if (!ParseXor(value)) return false;
        for (;;) {
            SkipSpace(text, &position);
            if (position >= text.size() || text[position] != '|') return true;
            if (position + 1 < text.size() && text[position + 1] == '|') {
                error = "logical '||' is not part of the provable subset";
                return false;
            }
            ++position;
            int rhs = 0;
            if (!ParseXor(&rhs)) return false;
            *value = (*value | rhs) & 1;
        }
    }

    bool ParseXor(int* value) {
        if (!ParseAnd(value)) return false;
        for (;;) {
            SkipSpace(text, &position);
            if (position >= text.size() || text[position] != '^') return true;
            ++position;
            int rhs = 0;
            if (!ParseAnd(&rhs)) return false;
            *value = (*value ^ rhs) & 1;
        }
    }

    bool ParseAnd(int* value) {
        if (!ParseUnary(value)) return false;
        for (;;) {
            SkipSpace(text, &position);
            if (position >= text.size() || text[position] != '&') return true;
            if (position + 1 < text.size() && text[position + 1] == '&') {
                error = "logical '&&' is not part of the provable subset";
                return false;
            }
            ++position;
            int rhs = 0;
            if (!ParseUnary(&rhs)) return false;
            *value = (*value & rhs) & 1;
        }
    }

    bool ParseUnary(int* value) {
        SkipSpace(text, &position);
        if (position < text.size() && (text[position] == '~' || text[position] == '!')) {
            const char op = text[position];
            ++position;
            int operand = 0;
            if (!ParseUnary(&operand)) return false;
            *value = op == '~' ? ((~operand) & 1) : (operand ? 0 : 1);
            return true;
        }
        return ParsePrimary(value);
    }

    bool ParsePrimary(int* value) {
        SkipSpace(text, &position);
        if (position >= text.size()) {
            error = "unexpected end of expression '" + text + "'";
            return false;
        }
        const char character = text[position];
        if (character == '(') {
            ++position;
            if (!ParseTernary(value)) return false;
            SkipSpace(text, &position);
            if (position >= text.size() || text[position] != ')') {
                error = "missing ')' in '" + text + "'";
                return false;
            }
            ++position;
            return true;
        }
        if (character == '0' || character == '1') {
            *value = character - '0';
            ++position;
            return true;
        }
        const bool identifier_start =
            std::isalpha(static_cast<unsigned char>(character)) != 0 || character == '_';
        if (!identifier_start) {
            error = std::string("unexpected character '") + character + "' in '" + text + "'";
            return false;
        }
        std::string name;
        while (position < text.size()) {
            const char current = text[position];
            const bool word = std::isalnum(static_cast<unsigned char>(current)) != 0 ||
                              current == '_' || current == '$';
            if (!word) break;
            name.push_back(current);
            ++position;
        }
        const auto found = env.find(name);
        if (found == env.end()) {
            error = "expression '" + text + "' reads unknown signal '" + name + "'";
            return false;
        }
        *value = found->second;
        return true;
    }
};

bool EvaluateExpression(const std::string& text, const std::map<std::string, int>& env,
                        int* value, std::string* error) {
    ExpressionParser parser{text, env, 0, std::string{}};
    if (!parser.Parse(value)) {
        if (error) *error = parser.error;
        return false;
    }
    if (error) error->clear();
    return true;
}

// Extracts `assign <name> = <expression>;` from emitted RTL.
bool ParseAssignments(const std::string& verilog, std::map<std::string, std::string>* assigns,
                      std::string* error) {
    std::size_t position = 0;
    while (position < verilog.size()) {
        const std::size_t line_end = verilog.find('\n', position);
        const std::string line = verilog.substr(
            position, line_end == std::string::npos ? std::string::npos : line_end - position);
        position = line_end == std::string::npos ? verilog.size() : line_end + 1;
        std::size_t cursor = 0;
        SkipSpace(line, &cursor);
        if (line.compare(cursor, 7, "assign ") != 0) continue;
        cursor += 7;
        SkipSpace(line, &cursor);
        const std::size_t equals = line.find('=', cursor);
        if (equals == std::string::npos) {
            return Fail(error, "assignment without '=' in the emitted RTL");
        }
        std::string name = line.substr(cursor, equals - cursor);
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back())) != 0) {
            name.pop_back();
        }
        const std::size_t semicolon = line.rfind(';');
        if (semicolon == std::string::npos || semicolon <= equals) {
            return Fail(error, "assignment without ';' in the emitted RTL");
        }
        std::string expression = line.substr(equals + 1, semicolon - equals - 1);
        while (!expression.empty() &&
               std::isspace(static_cast<unsigned char>(expression.front())) != 0) {
            expression.erase(expression.begin());
        }
        if (name.empty() || expression.empty()) {
            return Fail(error, "malformed assignment in the emitted RTL");
        }
        if (!assigns->emplace(name, expression).second)
            return Fail(error, "multiple assignments to '" + name + "' in the emitted RTL");
    }
    if (assigns->empty()) return Fail(error, "the emitted RTL has no assign statement to prove");
    if (error) error->clear();
    return true;
}

}  // namespace

ComponentEmission EmitDefinition(const ComponentLibrary& library,
                                 const std::string& definition_id) {
    ComponentEmission emission;
    const ComponentDefinition* definition = library.Find(definition_id);
    if (definition == nullptr) {
        emission.error = "unknown component definition '" + definition_id + "'";
        return emission;
    }
    if (!HasCapability(*definition, ComponentCapability::emission)) {
        emission.error = "definition '" + definition->name + "' does not claim emission";
        return emission;
    }
    const DefinitionBehaviour* data = library.BehaviourOf(definition_id);
    if (data == nullptr) {
        emission.error = "definition '" + definition->name + "' has no behaviour data";
        return emission;
    }
    std::vector<PortDecl> ports;
    if (!ResolvePorts(*definition, {}, &ports, &emission.error)) return emission;

    emission.module_name = SanitizeModuleName(definition->name);
    std::string verilog = "// " + library.library_id + " " + library.library_version +
                          " : " + definition->name + " " + definition->version +
                          " (" + definition_id + ")\n";
    verilog += "module " + emission.module_name + " (\n  ";
    for (std::size_t index = 0; index < ports.size(); ++index) {
        if (index != 0) verilog += ",\n  ";
        verilog += PortDeclaration(ports[index]);
    }
    verilog += "\n);\n";
    if (!data->expressions.empty()) {
        for (const auto& port : ports) {
            if (port.direction != PortDirection::output) continue;
            const auto found = data->expressions.find(port.name);
            if (found == data->expressions.end()) {
                emission.error = "definition '" + definition->name + "' declares expressions "
                                 "but none for output '" + port.name + "'";
                return emission;
            }
            verilog += "  assign " + port.name + " = " + found->second + ";\n";
        }
    } else {
        verilog += data->body;
        if (!data->body.empty() && data->body.back() != '\n') verilog += "\n";
    }
    verilog += "endmodule\n";
    emission.verilog = std::move(verilog);
    emission.ok = true;
    return emission;
}

ComponentProof ProveDefinition(const ComponentLibrary& library,
                               const std::string& definition_id) {
    ComponentProof proof;
    const ComponentDefinition* definition = library.Find(definition_id);
    if (definition == nullptr) {
        proof.error = "unknown component definition '" + definition_id + "'";
        return proof;
    }
    if (!HasCapability(*definition, ComponentCapability::proof)) {
        proof.error = "definition '" + definition->name +
                      "' does not authorise a proof; none is claimed for it";
        return proof;
    }
    if (definition->proof_checker != "table-vs-emitted") {
        proof.error = "definition '" + definition->name +
                      "' declares an unknown proof checker '" + definition->proof_checker + "'";
        return proof;
    }
    if (HasParameterizedPorts(*definition)) {
        proof.error = "definition '" + definition->name +
                      "' has parameterized ports, so a per-input table proof is undefined";
        return proof;
    }
    const DefinitionBehaviour* data = library.BehaviourOf(definition_id);
    if (data == nullptr || data->table.empty()) {
        proof.error = "definition '" + definition->name + "' has no truth table";
        return proof;
    }
    // The proof parser models expression-only emission. A newline or statement
    // terminator in an expression can inject extra Verilog statements that the
    // per-output Boolean evaluator would otherwise overlook.
    for (const auto& [name, expression] : data->expressions) {
        if (expression.find_first_of(";\r\n") != std::string::npos) {
            proof.error = "expression for '" + name + "' contains a statement boundary";
            return proof;
        }
    }
    std::vector<PortDecl> ports;
    if (!ResolvePorts(*definition, {}, &ports, &proof.error)) return proof;

    std::vector<std::string> input_names;
    std::vector<std::string> output_names;
    for (const auto& port : ports) {
        if (port.direction == PortDirection::inout) {
            proof.error = "definition '" + definition->name +
                          "' has a bidirectional port, so a table proof is undefined";
            return proof;
        }
        if (port.type.width != 1) {
            proof.error = "definition '" + definition->name + "' has multi-bit port '" +
                          port.name + "', which a per-input table proof does not cover";
            return proof;
        }
        if (port.direction == PortDirection::input) input_names.push_back(port.name);
        else output_names.push_back(port.name);
    }
    proof.input_bits = input_names.size();
    proof.output_bits = output_names.size();
    if (proof.input_bits == 0 || proof.output_bits == 0) {
        proof.error = "definition '" + definition->name + "' needs inputs and outputs";
        return proof;
    }
    if (proof.input_bits > 20) {
        proof.error = "definition '" + definition->name +
                      "' has too many input bits for an exhaustive proof";
        return proof;
    }
    const std::size_t expected_rows = std::size_t{1} << proof.input_bits;
    if (data->table.size() != expected_rows) {
        proof.error = "definition '" + definition->name + "' has " +
                      std::to_string(data->table.size()) + " rows but needs " +
                      std::to_string(expected_rows);
        return proof;
    }

    const ComponentEmission emission = EmitDefinition(library, definition_id);
    if (!emission.ok) {
        proof.error = "cannot emit the definition to prove it: " + emission.error;
        return proof;
    }
    std::map<std::string, std::string> assigns;
    if (!ParseAssignments(emission.verilog, &assigns, &proof.error)) return proof;
    for (const auto& port : output_names) {
        if (assigns.find(port) == assigns.end()) {
            proof.error = "the emitted RTL does not assign output '" + port + "'";
            return proof;
        }
    }
    proof.assignments = assigns.size();

    std::set<std::string> seen;
    for (const auto& row : data->table) {
        const auto colon = row.find(':');
        if (colon == std::string::npos) {
            proof.error = "row '" + row + "' is not '<inputs>:<outputs>'";
            return proof;
        }
        const std::string inputs = row.substr(0, colon);
        const std::string outputs = row.substr(colon + 1);
        if (inputs.size() != proof.input_bits || outputs.size() != proof.output_bits) {
            proof.error = "row '" + row + "' does not match the port shape";
            return proof;
        }
        for (const char digit : inputs + outputs) {
            if (digit != '0' && digit != '1') {
                proof.error = "row '" + row + "' contains a non-binary digit";
                return proof;
            }
        }
        if (!seen.insert(inputs).second) {
            proof.error = "input pattern '" + inputs + "' appears more than once";
            return proof;
        }
        std::map<std::string, int> environment;
        for (std::size_t index = 0; index < input_names.size(); ++index) {
            environment[input_names[index]] = inputs[index] - '0';
        }
        std::string observed;
        for (const auto& port : output_names) {
            int value = 0;
            if (!EvaluateExpression(assigns.at(port), environment, &value, &proof.error)) {
                return proof;
            }
            observed.push_back(value ? '1' : '0');
        }
        if (observed != outputs) {
            proof.error = "input '" + inputs + "' gives '" + observed +
                          "' from the emitted RTL but the table says '" + outputs + "'";
            return proof;
        }
    }
    proof.rows = data->table.size();
    proof.evidence = "rows=" + std::to_string(proof.rows) + " inputs=" +
                     std::to_string(proof.input_bits) + " outputs=" +
                     std::to_string(proof.output_bits) + " assignments=" +
                     std::to_string(proof.assignments) + " emitted-rtl verified";
    proof.ok = true;
    return proof;
}
// Instances
// ---------------------------------------------------------------------------

nlohmann::json InstanceToJson(const ComponentInstance& instance) {
    nlohmann::json parameters = nlohmann::json::object();
    for (const auto& binding : instance.parameter_bindings) {
        parameters[binding.first] = binding.second;
    }
    nlohmann::json ports = nlohmann::json::object();
    for (const auto& binding : instance.port_bindings) {
        ports[binding.first] = binding.second;
    }
    return {{"schema", "sigflow.ir/component-instance/1"},
            {"id", instance.id},
            {"definition_id", instance.definition_id},
            {"library_id", instance.library_id},
            {"library_version", instance.library_version},
            {"instance_path", instance.instance_path.segments},
            {"object_id", instance.object_id},
            {"parameters", parameters},
            {"ports", ports}};
}

bool InstanceFromJson(const nlohmann::json& json, ComponentInstance* instance,
                      std::string* error) {
    if (!instance) return Fail(error, "no instance output");
    if (!json.is_object()) return Fail(error, "a component instance must be an object");
    if (json.value("schema", std::string{}) != "sigflow.ir/component-instance/1") {
        return Fail(error, "unsupported component instance schema");
    }
    ComponentInstance parsed;
    parsed.id = json.value("id", std::string{});
    parsed.definition_id = json.value("definition_id", std::string{});
    parsed.library_id = json.value("library_id", std::string{});
    parsed.library_version = json.value("library_version", std::string{});
    parsed.object_id = json.value("object_id", std::string{});
    const auto path = json.find("instance_path");
    if (path != json.end()) {
        if (!path->is_array()) return Fail(error, "instance_path must be an array");
        for (const auto& segment : *path) {
            if (!segment.is_string()) return Fail(error, "instance_path holds a non-string");
            parsed.instance_path.segments.push_back(segment.get<std::string>());
        }
    }
    const auto parameters = json.find("parameters");
    if (parameters != json.end() && parameters->is_object()) {
        for (auto entry = parameters->begin(); entry != parameters->end(); ++entry) {
            if (!entry.value().is_string()) return Fail(error, "parameter bindings must be strings");
            parsed.parameter_bindings.push_back({entry.key(), entry.value().get<std::string>()});
        }
    }
    const auto ports = json.find("ports");
    if (ports != json.end() && ports->is_object()) {
        for (auto entry = ports->begin(); entry != ports->end(); ++entry) {
            if (!entry.value().is_string()) return Fail(error, "port bindings must be strings");
            parsed.port_bindings.push_back({entry.key(), entry.value().get<std::string>()});
        }
    }
    if (parsed.id.empty()) return Fail(error, "a component instance needs an id");
    *instance = std::move(parsed);
    if (error) error->clear();
    return true;
}

bool StoreLibraryInstances(const std::string& work_directory,
                           const std::vector<ComponentInstance>& instances, std::string* error) {
    nlohmann::json documents = nlohmann::json::array();
    for (const auto& instance : instances) documents.push_back(InstanceToJson(instance));
    const nlohmann::json document = {{"schema", kComponentInstancesSchema},
                                     {"instances", std::move(documents)}};
    return WriteAtomically((std::filesystem::path(work_directory) / "cpp-engine" /
                            "component-instances.json").string(),
                           CanonicalJson(document), error);
}

bool LoadLibraryInstances(const std::string& work_directory,
                          std::vector<ComponentInstance>* instances, bool* present,
                          std::string* error) {
    if (present) *present = false;
    const std::string path = (std::filesystem::path(work_directory) / "cpp-engine" /
                              "component-instances.json").string();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (error) error->clear();
        return true;
    }
    bool ok = false;
    const std::string contents = ReadFile(path, &ok);
    if (!ok) return Fail(error, "cannot read '" + path + "'");
    nlohmann::json document;
    try {
        document = nlohmann::json::parse(contents);
    } catch (const std::exception& exception) {
        return Fail(error, std::string("component instances are not valid JSON: ") +
                               exception.what());
    }
    if (document.value("schema", std::string{}) != kComponentInstancesSchema) {
        return Fail(error, "unsupported component instance collection schema");
    }
    const auto entries = document.find("instances");
    if (entries == document.end() || !entries->is_array()) {
        return Fail(error, "the component instance collection has no instances array");
    }
    if (instances) {
        instances->clear();
        for (const auto& entry : *entries) {
            ComponentInstance instance;
            if (!InstanceFromJson(entry, &instance, error)) return false;
            instances->push_back(std::move(instance));
        }
    }
    if (present) *present = true;
    if (error) error->clear();
    return true;
}

// ---------------------------------------------------------------------------
// Session fragments
// ---------------------------------------------------------------------------

bool ApplyFragmentEdit(const ComponentLibrary& library,
                       const std::vector<ComponentFragment>& current,
                       const FragmentEdit& edit, std::vector<ComponentFragment>* next,
                       std::string* error) {
    if (!next) return Fail(error, "no fragment output");
    if (edit.fragment_id.empty()) return Fail(error, "a fragment edit needs a fragment id");
    if (edit.definition_id.empty()) return Fail(error, "a fragment edit needs a definition");
    if (edit.content.empty()) return Fail(error, "a fragment edit needs content");
    if (edit.content.size() > kMaxFragmentBytes) {
        return Fail(error, "fragment '" + edit.fragment_id + "' exceeds the size limit");
    }
    for (const char character : edit.content) {
        if (character == '\0') {
            return Fail(error, "fragment '" + edit.fragment_id + "' contains a NUL byte");
        }
    }
    if (library.Find(edit.definition_id) == nullptr) {
        return Fail(error, "fragment '" + edit.fragment_id + "' names an unknown definition");
    }

    ComponentFragment fragment;
    fragment.id = edit.fragment_id;
    fragment.definition_id = edit.definition_id;
    fragment.content = edit.content;
    fragment.provenance.kind = edit.provenance_kind;
    fragment.provenance.source_component_id = edit.source_component_id;
    fragment.provenance.source_reference = edit.source_reference;

    std::vector<ComponentFragment> result = current;
    bool replaced = false;
    for (auto& existing : result) {
        if (existing.id != fragment.id) continue;
        // Provenance is part of a fragment's identity: re-attributing it in place
        // would rewrite history, so it must keep its values and its definition.
        if (existing.provenance.kind != fragment.provenance.kind ||
            existing.provenance.source_component_id != fragment.provenance.source_component_id ||
            existing.definition_id != fragment.definition_id) {
            return Fail(error, "fragment '" + fragment.id +
                                   "' cannot change its provenance or definition; use a new id");
        }
        if (existing.content == fragment.content) {
            return Fail(error, "fragment '" + fragment.id + "' would not change");
        }
        // An edit appends a revision; the earlier content stays in the history.
        FragmentRevision revision;
        revision.version = existing.version + 1;
        revision.content = fragment.content;
        revision.digest = JsonDigest(fragment.content);
        revision.action = "edit";
        revision.provenance = fragment.provenance;
        existing.content = fragment.content;
        existing.version = revision.version;
        existing.digest = revision.digest;
        existing.provenance.source_reference = fragment.provenance.source_reference;
        existing.history.push_back(std::move(revision));
        replaced = true;
        break;
    }
    if (!replaced) {
        FragmentRevision revision;
        revision.version = 1;
        revision.content = fragment.content;
        revision.digest = JsonDigest(fragment.content);
        revision.action = "create";
        revision.provenance = fragment.provenance;
        fragment.version = 1;
        fragment.digest = revision.digest;
        fragment.history.push_back(std::move(revision));
        result.push_back(std::move(fragment));
    }

    std::string provenance_error;
    for (const auto& entry : result) {
        if (!ValidateFragmentProvenance(entry, library.locked, &provenance_error)) {
            return Fail(error, "fragment '" + entry.id + "': " + provenance_error);
        }
    }
    *next = std::move(result);
    if (error) error->clear();
    return true;
}

bool StoreLibraryFragments(const std::string& work_directory,
                           const std::vector<ComponentFragment>& fragments, std::string* error) {
    const auto provenance_json = [](const Provenance& provenance) {
        return nlohmann::json{{"kind", ProvenanceKindName(provenance.kind)},
                              {"source_component_id", provenance.source_component_id},
                              {"source_reference", provenance.source_reference}};
    };
    nlohmann::json documents = nlohmann::json::array();
    for (const auto& fragment : fragments) {
        nlohmann::json revisions = nlohmann::json::array();
        // A fragment assembled in memory may carry no history yet; the store is the
        // writer, so it materialises the head revision instead of emitting a
        // document that its own loader would refuse.
        if (fragment.history.empty()) {
            revisions.push_back({{"version", 1},
                                 {"content", fragment.content},
                                 {"digest", JsonDigest(fragment.content)},
                                 {"action", "create"},
                                 {"provenance", provenance_json(fragment.provenance)}});
        }
        for (const auto& revision : fragment.history) {
            revisions.push_back({{"version", revision.version},
                                 {"content", revision.content},
                                 {"digest", revision.digest},
                                 {"action", revision.action},
                                 {"provenance", provenance_json(revision.provenance)}});
        }
        documents.push_back(
            {{"id", fragment.id},
             {"definition_id", fragment.definition_id},
             {"content", fragment.content},
             {"version", fragment.version},
             {"digest", fragment.digest},
             {"history", std::move(revisions)},
             {"provenance", provenance_json(fragment.provenance)}});
    }
    const nlohmann::json document = {{"schema", "sigflow.ir/component-fragments/2"},
                                     {"fragments", std::move(documents)}};
    return WriteAtomically((std::filesystem::path(work_directory) / "cpp-engine" /
                            "component-fragments.json").string(),
                           CanonicalJson(document), error);
}

bool LoadLibraryFragments(const std::string& work_directory,
                          std::vector<ComponentFragment>* fragments, bool* present,
                          std::string* error) {
    if (present) *present = false;
    const std::string path = (std::filesystem::path(work_directory) / "cpp-engine" /
                              "component-fragments.json").string();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (error) error->clear();
        return true;
    }
    bool ok = false;
    const std::string contents = ReadFile(path, &ok);
    if (!ok) return Fail(error, "cannot read '" + path + "'");
    nlohmann::json document;
    try {
        document = nlohmann::json::parse(contents);
    } catch (const std::exception& exception) {
        return Fail(error, std::string("session fragments are not valid JSON: ") +
                               exception.what());
    }
    const std::string schema = document.value("schema", std::string{});
    if (schema != "sigflow.ir/component-fragments/1" &&
        schema != "sigflow.ir/component-fragments/2") {
        return Fail(error, "unsupported session fragment schema '" + schema + "'");
    }
    const bool migrate = schema == "sigflow.ir/component-fragments/1";
    const auto entries = document.find("fragments");
    if (entries == document.end() || !entries->is_array()) {
        return Fail(error, "the session fragment collection has no fragments array");
    }
    std::vector<ComponentFragment> parsed;
    std::set<std::string> ids;
    for (const auto& entry : *entries) {
        if (!entry.is_object()) return Fail(error, "a session fragment must be an object");
        ComponentFragment fragment;
        fragment.id = entry.value("id", std::string{});
        fragment.definition_id = entry.value("definition_id", std::string{});
        fragment.content = entry.value("content", std::string{});
        const auto provenance = entry.find("provenance");
        if (provenance == entry.end() || !provenance->is_object()) {
            return Fail(error, "session fragment '" + fragment.id + "' has no provenance");
        }
        if (!ParseProvenanceKind(provenance->value("kind", std::string{}),
                                 &fragment.provenance.kind)) {
            return Fail(error, "session fragment '" + fragment.id + "' has an unknown provenance");
        }
        fragment.provenance.source_component_id =
            provenance->value("source_component_id", std::string{});
        fragment.provenance.source_reference =
            provenance->value("source_reference", std::string{});
        if (fragment.id.empty() || fragment.definition_id.empty() || fragment.content.empty()) {
            return Fail(error, "a session fragment needs an id, a definition and content");
        }
        if (!ids.insert(fragment.id).second) {
            return Fail(error, "duplicate session fragment id '" + fragment.id + "'");
        }
        const auto history = entry.find("history");
        if (!migrate && history != entry.end() && history->is_array()) {
            for (const auto& revision : *history) {
                if (!revision.is_object()) continue;
                FragmentRevision recorded;
                recorded.version = revision.value("version", 1u);
                recorded.content = revision.value("content", std::string{});
                recorded.digest = revision.value("digest", std::string{});
                recorded.action = revision.value("action", std::string{});
                const auto revision_provenance = revision.find("provenance");
                if (revision_provenance != revision.end() &&
                    revision_provenance->is_object()) {
                    ParseProvenanceKind(revision_provenance->value("kind", std::string{}),
                                        &recorded.provenance.kind);
                    recorded.provenance.source_component_id =
                        revision_provenance->value("source_component_id", std::string{});
                    recorded.provenance.source_reference =
                        revision_provenance->value("source_reference", std::string{});
                }
                fragment.history.push_back(std::move(recorded));
            }
        }
        if (migrate && fragment.history.empty()) {
            // A pre-history document becomes one migrated revision, so the history
            // invariant (at least one revision, head == current) holds from then on.
            FragmentRevision recorded;
            recorded.version = 1;
            recorded.content = fragment.content;
            recorded.digest = JsonDigest(fragment.content);
            recorded.action = "migrated";
            recorded.provenance = fragment.provenance;
            fragment.history.push_back(std::move(recorded));
        }
        if (fragment.history.empty()) {
            return Fail(error, "session fragment '" + fragment.id + "' has no revision");
        }
        const FragmentRevision& head = fragment.history.back();
        if (head.content != fragment.content) {
            return Fail(error, "session fragment '" + fragment.id +
                                   "' has a head that disagrees with its content");
        }
        fragment.version = head.version;
        fragment.digest = head.digest.empty() ? JsonDigest(head.content) : head.digest;
        for (std::size_t index = 0; index < fragment.history.size(); ++index) {
            if (fragment.history[index].version != index + 1) {
                return Fail(error, "session fragment '" + fragment.id +
                                       "' has a non-contiguous history");
            }
        }
        parsed.push_back(std::move(fragment));
    }
    if (fragments) *fragments = std::move(parsed);
    if (present) *present = true;
    if (error) error->clear();
    return true;
}

bool UndoSessionFragment(const std::string& work_directory, const ComponentLibrary& library,
                         const std::string& fragment_id, ComponentFragment* restored,
                         std::string* error) {
    std::vector<ComponentFragment> current;
    bool present = false;
    if (!LoadLibraryFragments(work_directory, &current, &present, error)) return false;
    for (auto& fragment : current) {
        if (fragment.id != fragment_id) continue;
        if (fragment.history.size() < 2) {
            return Fail(error, "fragment '" + fragment_id + "' has no revision to undo");
        }
        // The previous revision is history[size-2]; restoring it is a new revision
        // so the undo itself can be undone.
        const FragmentRevision previous = fragment.history[fragment.history.size() - 2];
        if (previous.content == fragment.content) {
            return Fail(error, "fragment '" + fragment_id + "' is already at its previous content");
        }
        FragmentRevision revision;
        revision.version = fragment.version + 1;
        revision.content = previous.content;
        revision.digest = previous.digest.empty() ? JsonDigest(previous.content) : previous.digest;
        revision.action = "undo";
        revision.provenance = fragment.provenance;
        fragment.content = revision.content;
        fragment.version = revision.version;
        fragment.digest = revision.digest;
        fragment.history.push_back(std::move(revision));
        const ComponentFragment result = fragment;
        if (!ValidateFragmentProvenance(result, library.locked, error)) return false;
        if (!StoreLibraryFragments(work_directory, current, error)) return false;
        if (restored) *restored = result;
        if (error) error->clear();
        return true;
    }
    return Fail(error, "fragment '" + fragment_id + "' does not exist");
}

bool ForkSessionFragment(const std::string& work_directory, const ComponentLibrary& library,
                         const std::string& source_fragment_id,
                         const std::string& new_fragment_id, ComponentFragment* created,
                         std::string* error) {
    if (new_fragment_id.empty()) return Fail(error, "a fork needs a new fragment id");
    if (new_fragment_id == source_fragment_id) {
        return Fail(error, "a fork needs an id different from its source");
    }
    std::vector<ComponentFragment> current;
    bool present = false;
    if (!LoadLibraryFragments(work_directory, &current, &present, error)) return false;
    const ComponentFragment* source = nullptr;
    for (const auto& fragment : current) {
        if (fragment.id == new_fragment_id) {
            return Fail(error, "fragment '" + new_fragment_id + "' already exists");
        }
        if (fragment.id == source_fragment_id) source = &fragment;
    }
    if (source == nullptr) {
        return Fail(error, "fragment '" + source_fragment_id + "' does not exist");
    }
    ComponentFragment forked;
    forked.id = new_fragment_id;
    forked.definition_id = source->definition_id;
    forked.content = source->content;
    forked.provenance.kind = ProvenanceKind::authored;
    forked.provenance.source_reference =
        "fork of " + source_fragment_id + "@v" + std::to_string(source->version);
    FragmentRevision revision;
    revision.version = 1;
    revision.content = forked.content;
    revision.digest = JsonDigest(forked.content);
    revision.action = "fork";
    revision.provenance = forked.provenance;
    forked.version = 1;
    forked.digest = revision.digest;
    forked.history.push_back(std::move(revision));
    if (!ValidateFragmentProvenance(forked, library.locked, error)) return false;
    current.push_back(forked);
    if (!StoreLibraryFragments(work_directory, current, error)) return false;
    if (created) *created = forked;
    if (error) error->clear();
    return true;
}

std::map<std::string, std::vector<std::string>> ObjectInstanceBindings(
    const std::vector<ComponentInstance>& instances) {
    std::map<std::string, std::vector<std::string>> bindings;
    for (const auto& instance : instances) {
        if (instance.object_id.empty()) continue;
        bindings[instance.object_id].push_back(instance.id);
    }
    for (auto& entry : bindings) {
        std::sort(entry.second.begin(), entry.second.end());
    }
    return bindings;
}

bool UpdateSessionFragment(const std::string& work_directory, const ComponentLibrary& library,
                           const FragmentEdit& edit, std::string* error) {
    std::vector<ComponentFragment> current;
    bool present = false;
    if (!LoadLibraryFragments(work_directory, &current, &present, error)) return false;
    std::vector<ComponentFragment> next;
    if (!ApplyFragmentEdit(library, current, edit, &next, error)) return false;
    return StoreLibraryFragments(work_directory, next, error);
}
}  // namespace sigflow::graph_edit::u2

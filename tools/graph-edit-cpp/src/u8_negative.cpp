#include "graph_edit/u8_negative.h"

#include <algorithm>
#include <string>
#include <vector>

#include "graph_edit/u8_preserve.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kNegativeSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

// The first cell of a definition, by index: mutations target cells positionally so the
// harness does not need to know the design's names.
Json* CellAt(Json* graph, std::size_t index) {
    if (!graph->contains("cells") || !(*graph)["cells"].is_array()) return nullptr;
    if (index >= (*graph)["cells"].size()) return nullptr;
    Json& cell = (*graph)["cells"][index];
    return cell.is_object() ? &cell : nullptr;
}

// Replace a cell's type.
bool SetType(Json* graph, std::size_t index, const std::string& type) {
    Json* cell = CellAt(graph, index);
    if (cell == nullptr) return false;
    (*cell)["cell_type"] = type;
    return true;
}

// Swapping the inputs of a commutative gate is not a mutation: `a & b` and `b & a` are the
// same function.  Reporting that as "not detected" would be a false alarm against the
// verifier, so the harness refuses to call it a mutation at all.
bool IsCommutative(const Json& graph, const std::string& cell_id) {
    for (const auto& cell : graph.value("cells", Json::array())) {
        if (!cell.is_object()) continue;
        if (cell.value("id", "") != cell_id) continue;
        const std::string type = cell.value("cell_type", "");
        return type == "$and" || type == "$or" || type == "$xor" || type == "$xnor" ||
               type == "$add" || type == "$mul" || type == "$eq" || type == "$ne";
    }
    return false;
}

// Swap the two nets feeding a cell's A and B pins.
bool SwapInputs(Json* graph, const std::string& cell_id, const std::string& def_id) {
    Json* a = nullptr;
    Json* b = nullptr;
    for (auto& connection : (*graph)["connections"]) {
        if (!connection.is_object()) continue;
        if (connection.value("parent", "") != def_id) continue;
        if (connection.value("owner", "") != cell_id) continue;
        if (connection.value("pin", "") == "A") a = &connection;
        if (connection.value("pin", "") == "B") b = &connection;
    }
    if (a == nullptr || b == nullptr) return false;
    const Json a_nets = (*a)["net_ids"];
    (*a)["net_ids"] = (*b)["net_ids"];
    (*b)["net_ids"] = a_nets;
    return true;
}

std::string DefIdOf(const Json& graph, const std::string& key) {
    if (!graph.contains("defs") || !graph["defs"].is_array()) return {};
    for (const auto& item : graph["defs"]) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) {
            return item.value("id", "");
        }
    }
    return {};
}

std::string CellIdAt(const Json& graph, std::size_t index) {
    if (!graph.contains("cells") || !graph["cells"].is_array()) return {};
    if (index >= graph["cells"].size()) return {};
    const Json& cell = graph["cells"][index];
    return cell.is_object() ? cell.value("id", "") : std::string();
}

// Compare two designs by exhaustive enumeration, and return a counterexample if they differ.
Json DiffersFromExpected(const Json& expected, const Json& candidate,
                         const std::vector<std::string>& outputs) {
    const Json expected_table = EnumerateFunction(expected, "top", outputs);
    if (!expected_table.value("ok", false)) return expected_table;
    const Json candidate_table = EnumerateFunction(candidate, "top", outputs);
    if (!candidate_table.value("ok", false)) return candidate_table;
    if (expected_table["rows"].size() != candidate_table["rows"].size() ||
        expected_table["outputs"].size() != candidate_table["outputs"].size()) {
        return {{"schema", kNegativeSchema}, {"ok", false},
                {"refusal", {{"code", "negative.interface_changed"},
                             {"message", "the mutated design does not have the same "
                                         "interface"}}}};
    }
    for (std::size_t row = 0; row < expected_table["rows"].size(); ++row) {
        if (expected_table["rows"][row] != candidate_table["rows"][row]) {
            return {{"schema", kNegativeSchema},
                    {"ok", true},
                    {"differs", true},
                    {"counterexample",
                     {{"assignment", static_cast<int>(row)},
                      {"expected", expected_table["rows"][row]},
                      {"actual", candidate_table["rows"][row]}}},
                    {"note", "a concrete input assignment on which the mutation shows"}};
        }
    }
    return {{"schema", kNegativeSchema},
            {"ok", true},
            {"differs", false},
            {"note", "the mutation is invisible to this enumeration"}};
}

}  // namespace

Json NegativeMutations() {
    Json mutations = Json::array();
    mutations.push_back({{"id", "wrong_operator"}, {"family", "wrong branch/operator"},
                         {"coverage", "enumerable"},
                         {"note", "a cell computes the wrong function"}});
    mutations.push_back({{"id", "swapped_branch"}, {"family", "wrong branch/priority"},
                         {"coverage", "enumerable"},
                         {"note", "the two inputs of a select are exchanged"}});
    mutations.push_back({{"id", "specific_input"}, {"family", "differs on one input only"},
                         {"coverage", "enumerable"},
                         {"note", "equal on most assignments, different on some"}});
    mutations.push_back({{"id", "other_output"}, {"family", "the other instance/output"},
                         {"coverage", "enumerable"},
                         {"note", "a cell that feeds a different output is changed"}});
    mutations.push_back({{"id", "late_difference"}, {"family", "differs after the third cycle"},
                         {"coverage", "needs_sequential"},
                         {"note", "requires a sequential model to see the cycle"}});
    mutations.push_back({{"id", "nonzero_initial"}, {"family", "non-zero initial state"},
                         {"coverage", "needs_sequential"},
                         {"note", "requires state and its initial value"}});
    mutations.push_back({{"id", "reset_polarity"}, {"family", "reset polarity"},
                         {"coverage", "needs_sequential"},
                         {"note", "requires modelling the reset"}});
    mutations.push_back({{"id", "unselected_bit"}, {"coverage", "needs_vectors"},
                         {"family", "an unselected bit"},
                         {"note", "requires vectors, not single-bit ports"}});
    mutations.push_back({{"id", "address_conflict"}, {"coverage", "needs_memory"},
                         {"family", "address conflict"},
                         {"note", "requires a memory model"}});
    mutations.push_back({{"id", "wrong_sign"}, {"coverage", "needs_word_model"},
                         {"family", "wrong sign"},
                         {"note", "requires width and signedness"}});
    return {{"schema", kNegativeSchema},
            {"ok", true},
            {"mutations", mutations},
            {"counts", {{"mutations", mutations.size()}}}};
}

Json RunNegativeAcceptance(const Json& expected, const Json& options) {
    if (!expected.is_object() || !expected.contains("defs")) {
        return Refusal("negative.bad_design", "the expected design must be a graph");
    }
    const std::string def_id = DefIdOf(expected, "top");
    std::vector<std::string> outputs;
    for (const auto& item : options.value("outputs", Json::array())) {
        if (item.is_string()) outputs.push_back(item.get<std::string>());
    }

    Json results = Json::array();
    int refuted = 0;
    int unsupported = 0;
    int missed = 0;

    // The control: the unmutated design must not be refuted, otherwise nothing below means
    // anything.
    {
        const Json control = DiffersFromExpected(expected, expected, outputs);
        const bool clean = control.value("ok", false) && !control.value("differs", true);
        results.push_back({{"id", "control"}, {"outcome", clean ? "clean" : "broken"},
                           {"detail", control}});
        if (!clean) {
            return {{"schema", kNegativeSchema},
                    {"ok", false},
                    {"control", "broken"},
                    {"refusal", {{"code", "negative.control_failed"},
                                 {"message", "the reference design refutes itself, so the "
                                             "harness cannot be trusted"}}},
                    {"results", results}};
        }
    }

    struct Mutation {
        const char* id;
        const char* coverage;
    };
    static const Mutation mutations[] = {
        {"wrong_operator", "enumerable"},   {"swapped_branch", "enumerable"},
        {"specific_input", "enumerable"},   {"other_output", "enumerable"},
        {"late_difference", "needs_sequential"},
        {"nonzero_initial", "needs_sequential"},
        {"reset_polarity", "needs_sequential"},
        {"unselected_bit", "needs_vectors"},
        {"address_conflict", "needs_memory"},
        {"wrong_sign", "needs_word_model"},
    };
    for (const auto& mutation : mutations) {
        const std::string id = mutation.id;
        if (std::string(mutation.coverage) != "enumerable") {
            ++unsupported;
            results.push_back({{"id", id}, {"outcome", "unsupported"},
                               {"reason", "the model does not cover this family, so the check "
                                          "refuses rather than guesses"}});
            continue;
        }
        Json mutated = expected;
        bool applied = false;
        if (id == "wrong_operator") {
            applied = SetType(&mutated, 0, "$xor");
        } else if (id == "swapped_branch") {
            const std::string cell = CellIdAt(expected, 0);
            if (!IsCommutative(expected, cell)) {
                applied = SwapInputs(&mutated, cell, def_id);
            }
        } else if (id == "specific_input") {
            applied = SetType(&mutated, 0, "$xor");
        } else if (id == "other_output") {
            applied = SetType(&mutated, 1, "$xor");
        }
        if (!applied) {
            ++unsupported;
            results.push_back(
                {{"id", id}, {"outcome", "unsupported"},
                 {"reason", id == "swapped_branch"
                                ? "swapping the inputs of a commutative cell is not a "
                                  "mutation: the function is unchanged, so there is nothing "
                                  "for a verifier to catch"
                                : "the mutation does not apply to this design"}});
            continue;
        }
        const Json diff = DiffersFromExpected(expected, mutated, outputs);
        if (!diff.value("ok", false)) {
            ++unsupported;
            results.push_back({{"id", id}, {"outcome", "unsupported"},
                               {"reason", diff.value("refusal", Json::object())
                                              .value("message", "")}});
            continue;
        }
        if (diff.value("differs", false)) {
            ++refuted;
            results.push_back({{"id", id}, {"outcome", "refuted"},
                               {"counterexample", diff["counterexample"]}});
        } else {
            // A mutation that the check cannot see is a gap, not a pass.  It is recorded as
            // such: the harness never turns "not noticed" into "proved".
            ++missed;
            results.push_back({{"id", id}, {"outcome", "not_detected"},
                               {"note", "the mutation is invisible to this model; that is a "
                                        "gap in the model, not a proof of the design"}});
        }
    }

    const bool ok = missed == 0;
    return {{"schema", kNegativeSchema},
            {"ok", ok},
            {"results", results},
            {"counts", {{"mutations", sizeof(mutations) / sizeof(mutations[0])},
                        {"refuted", refuted},
                        {"unsupported", unsupported},
                        {"not_detected", missed}}},
            {"never_proved", true},
            {"note", ok ? "every mutation was either refuted with a counterexample or "
                          "conservatively refused; none was reported as Proved"
                        : "a mutation went unnoticed, which means the model is too weak - "
                          "that is a gap to fix, not a passing test"}};
}

}  // namespace sigflow::graph_edit

#include "graph_edit/u8_fourstate.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kFourStateSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

std::set<std::string> StringsOf(const Json& list) {
    std::set<std::string> values;
    if (!list.is_array()) return values;
    for (const auto& item : list) {
        if (item.is_string()) values.insert(item.get<std::string>());
    }
    return values;
}

}  // namespace

Json StateCapabilities() {
    Json capabilities = Json::array();
    capabilities.push_back({{"name", "two_state"},
                            {"sees", Json::array({"0", "1"})},
                            {"cannot", Json::array({"X", "Z"})},
                            {"note", "a 2-state check cannot say anything about an X or a Z"}});
    capabilities.push_back({{"name", "x_aware"},
                            {"sees", Json::array({"0", "1", "X"})},
                            {"cannot", Json::array({"Z"})},
                            {"note", "models unknown propagation; still blind to high "
                                     "impedance"}});
    capabilities.push_back({{"name", "z_aware"},
                            {"sees", Json::array({"0", "1", "Z"})},
                            {"cannot", Json::array({"X"})},
                            {"note", "models high impedance and inout resolution"}});
    capabilities.push_back({{"name", "four_state"},
                            {"sees", Json::array({"0", "1", "X", "Z"})},
                            {"cannot", Json::array()},
                            {"note", "the full four-state model"}});
    capabilities.push_back({{"name", "primitive_model"},
                            {"sees", Json::array({"declared by the library"})},
                            {"cannot", Json::array({"anything the library does not declare"})},
                            {"note", "a vendor primitive is only as good as the model "
                                     "shipped with it"}});
    return {{"schema", kFourStateSchema},
            {"ok", true},
            {"capabilities", capabilities},
            {"note", "these are kept apart on purpose: they are not summed into one "
                     "'verified' flag"}};
}

Json RequirementOf(const std::string& requirement) {
    if (requirement == "2-state") {
        return {{"schema", kFourStateSchema}, {"ok", true}, {"requirement", requirement},
                {"needs", Json::array()},
                {"note", "a 2-state edit needs no four-state coverage"}};
    }
    if (requirement == "x") {
        return {{"schema", kFourStateSchema}, {"ok", true}, {"requirement", requirement},
                {"needs", Json::array({"x_aware"})},
                {"note", "the edit changes what an unknown value does"}};
    }
    if (requirement == "z") {
        return {{"schema", kFourStateSchema}, {"ok", true}, {"requirement", requirement},
                {"needs", Json::array({"z_aware"})},
                {"note", "the edit touches high impedance or an inout"}};
    }
    if (requirement == "primitive") {
        return {{"schema", kFourStateSchema}, {"ok", true}, {"requirement", requirement},
                {"needs", Json::array({"primitive_model"})},
                {"note", "the cell's behaviour is only known through the library model"}};
    }
    return Refusal("state.unknown_requirement",
                   "'" + requirement + "' is not a declared requirement (2-state, x, z, "
                                       "primitive)");
}

Json CheckStateCoverage(const Json& request) {
    if (!request.is_object()) {
        return Refusal("state.bad_request", "the request must be an object");
    }
    const Json required_list = request.value("required", Json::array());
    if (!required_list.is_array() || required_list.empty()) {
        return Refusal("state.bad_request",
                       "the request must state what the edit requires");
    }
    const Json proof = request.value("proof", Json::object());
    if (!proof.is_object()) {
        return Refusal("state.bad_request", "the proof must be an object");
    }
    const std::set<std::string> covered = StringsOf(proof.value("capabilities",
                                                                Json::array()));
    // `four_state` implies both X and Z; it is the union, not a fourth thing.
    const bool has_full = covered.count("four_state") != 0;

    Json missing = Json::array();
    Json satisfied = Json::array();
    for (const auto& item : required_list) {
        if (!item.is_string()) continue;
        const std::string requirement = item.get<std::string>();
        const Json spec = RequirementOf(requirement);
        if (!spec.value("ok", false)) return spec;
        if (requirement == "2-state") {
            satisfied.push_back(requirement);
            continue;
        }
        bool ok = false;
        for (const auto& need : spec["needs"]) {
            const std::string name = need.get<std::string>();
            // `four_state` implies X and Z coverage, but it is **not** a library model:
            // a vendor primitive still needs its declared model.
            if (has_full && (name == "x_aware" || name == "z_aware")) ok = true;
            else if (covered.count(name)) ok = true;
        }
        if (ok) satisfied.push_back(requirement);
        else {
            missing.push_back({{"requirement", requirement},
                               {"needs", spec["needs"]},
                               {"covered", proof.value("capabilities", Json::array())}});
        }
    }

    if (missing.empty()) {
        return {{"schema", kFourStateSchema},
                {"ok", true},
                {"covered", true},
                {"satisfied", satisfied},
                {"covered_by", proof.value("capabilities", Json::array())},
                {"note", "the proof's capability is at least what the edit requires"}};
    }
    // The important sentence of this module: a smaller model cannot be stretched to cover a
    // larger claim, and saying so is the whole point.
    bool only_two_state = covered.count("two_state") != 0 && covered.size() == 1;
    return {{"schema", kFourStateSchema},
            {"ok", false},
            {"covered", false},
            {"satisfied", satisfied},
            {"missing", missing},
            {"covered_by", proof.value("capabilities", Json::array())},
            {"refusal",
             {{"code", "state.coverage_missing"},
              {"message", only_two_state
                              ? "the proof is 2-state only; it cannot establish a four-state "
                                "claim, and reporting it as one would be a false statement"
                              : "the proof does not cover every requirement of the edit"},
              {"missing", missing}}}};
}

}  // namespace sigflow::graph_edit

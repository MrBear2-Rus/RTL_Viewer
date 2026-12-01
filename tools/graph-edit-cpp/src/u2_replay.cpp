#include "graph_edit/u2_replay.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/project.h"
#include "graph_edit/u2_pipeline.h"
#include "graph_edit/u2_provenance.h"

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json refusal = {{"code", code}, {"message", message}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) refusal[item.key()] = item.value();
    }
    return refusal;
}

Json SortedList(const std::set<std::string>& values) {
    Json out = Json::array();
    for (const auto& value : values) out.push_back(value);
    return out;
}

// What one pass did, derived from the identity sets, not from the log.
std::string EventOf(const std::set<std::string>& removed,
                    const std::set<std::string>& added) {
    if (removed.empty() && added.empty()) return "unchanged";
    if (!added.empty() && removed.empty()) return "created";
    if (added.empty() && !removed.empty()) return "eliminated";
    return "rewritten";
}

}  // namespace

Json CellIdentities(const Json& netlist) {
    Json identities = Json::array();
    const Json modules = netlist.value("modules", Json::object());
    for (const auto& module : modules.items()) {
        if (!module.value().is_object()) continue;
        const Json cells = module.value().value("cells", Json::object());
        for (const auto& cell : cells.items()) {
            identities.push_back(module.key() + "." + cell.key());
        }
    }
    std::sort(identities.begin(), identities.end());
    return identities;
}

Json CellIdentitiesFromText(const std::string& netlist_text) {
    const Json netlist = Json::parse(netlist_text, nullptr, false);
    if (netlist.is_discarded() || !netlist.is_object()) return Json::array();
    return CellIdentities(netlist);
}

Json ReplayPasses(const std::string& config_path) {
    ProjectSnapshot snapshot;
    std::string error;
    if (!FreezeProject(config_path, &snapshot, &error)) {
        return {{"schema", kReplaySchema},
                {"ok", false},
                {"refusal", Refusal("replay.freeze_failed",
                                    "the project could not be frozen: " + error)}};
    }
    if (snapshot.passes.empty()) {
        return {{"schema", kReplaySchema},
                {"ok", false},
                {"refusal", Refusal("replay.no_passes",
                                    "the frozen project declares no pass to replay")}};
    }
    // A JSON netlist cannot be written while the design still holds processes: the
    // backend refuses with "Module top contains processes ... (run `proc` first)".
    // So the replay starts at the last `proc` pass and says which passes it could not
    // snapshot instead of pretending they have no effect.
    std::size_t prologue_end = 0;
    for (std::size_t index = 0; index < snapshot.passes.size(); ++index) {
        if (PassFamily(snapshot.passes[index]) == "proc") prologue_end = index + 1;
    }
    Json unsnapshottable = Json::array();
    for (std::size_t index = 0; index < prologue_end; ++index) {
        unsnapshottable.push_back(snapshot.passes[index]);
    }
    // The base every measured pass is compared against.
    std::set<std::string> previous;
    int previous_cells = 0;
    Json steps = Json::array();
    for (std::size_t measured = prologue_end; measured <= snapshot.passes.size();
         ++measured) {
        const std::size_t index = measured;
        ProjectSnapshot prefix = snapshot;
        prefix.passes.assign(snapshot.passes.begin(),
                             snapshot.passes.begin() +
                                 static_cast<std::ptrdiff_t>(index));
        std::string netlist;
        std::string diagnostics;
        if (!SynthesizeSnapshot(prefix, &netlist, &diagnostics)) {
            return {{"schema", kReplaySchema},
                    {"ok", false},
                    {"steps", steps},
                    {"unsnapshottable", unsnapshottable},
                    {"refusal",
                     Refusal("replay.pass_failed",
                             "the elaboration failed after " +
                                 std::to_string(index) + " pass(es)",
                             {{"pass_index", index},
                              {"pass", index == 0 ? std::string("(frontend)")
                                                  : snapshot.passes[index - 1]},
                              {"log_tail", diagnostics.size() > 600
                                               ? diagnostics.substr(diagnostics.size() - 600)
                                               : diagnostics}})}};
        }
        const Json identities_json = CellIdentitiesFromText(netlist);
        std::set<std::string> identities;
        for (const auto& item : identities_json) identities.insert(Text(item));
        if (measured == prologue_end) {
            previous = identities;
            previous_cells = static_cast<int>(identities.size());
            steps.push_back({{"index", static_cast<int>(measured)},
                             {"pass", "(after proc)"},
                             {"family", ""},
                             {"support", "instrumented"},
                             {"event", "base"},
                             {"cells", previous_cells},
                             {"added", Json::array()},
                             {"removed", Json::array()}});
            continue;
        }
        std::set<std::string> added;
        std::set<std::string> removed;
        for (const auto& identity : identities) {
            if (!previous.count(identity)) added.insert(identity);
        }
        for (const auto& identity : previous) {
            if (!identities.count(identity)) removed.insert(identity);
        }
        const std::string command = snapshot.passes[measured - 1];
        const PassSupport support = ClassifyPass(command);
        steps.push_back({{"index", static_cast<int>(measured)},
                         {"pass", command},
                         {"family", support.family},
                         {"support", support.support},
                         {"declared_event", support.event},
                         {"event", EventOf(removed, added)},
                         {"cells_before", previous_cells},
                         {"cells", static_cast<int>(identities.size())},
                         {"added", SortedList(added)},
                         {"removed", SortedList(removed)},
                         {"note", support.note}});
        previous = identities;
        previous_cells = static_cast<int>(identities.size());
    }
    // Summary: only passes that changed the cell set are listed as events; the rest
    // are counted, so "nothing happened" is visible instead of implied.
    int changed = 0;
    Json events = Json::array();
    for (const auto& step : steps) {
        if (!step.contains("event")) continue;
        const std::string event = step.value("event", "");
        if (event == "unchanged" || event == "base") continue;
        ++changed;
        events.push_back({{"index", step.value("index", 0)},
                          {"pass", step.value("pass", "")},
                          {"event", event},
                          {"added", step.value("added", Json::array()).size()},
                          {"removed", step.value("removed", Json::array()).size()}});
    }
    return {{"schema", kReplaySchema},
            {"ok", true},
            {"passes", snapshot.passes},
            {"steps", steps},
            {"events", events},
            {"counts", {{"passes", static_cast<int>(snapshot.passes.size())},
                        {"steps", static_cast<int>(steps.size())},
                        {"events", changed}}},
            {"unsnapshottable", unsnapshottable},
            {"notes", "each step is the same frozen elaboration truncated to a pass "
                      "prefix after the last `proc`; the events are cell-identity "
                      "differences, not log inference. Passes before `proc` are "
                      "listed in `unsnapshottable` because the JSON backend refuses "
                      "to write a netlist while processes remain"},
            {"refusal", nullptr}};
}

}  // namespace sigflow::graph_edit

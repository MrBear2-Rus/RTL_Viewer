#include "graph_edit/analysis_cli.h"

#include <algorithm>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "graph_edit/u2_analysis.h"
#include "graph_edit/u2_behaviour_guard.h"
#include "graph_edit/u2_bits.h"
#include "graph_edit/u2_candidate.h"
#include "graph_edit/u2_capability.h"
#include "graph_edit/u2_contract.h"
#include "graph_edit/u2_cross_project.h"
#include "graph_edit/u2_delta.h"
#include "graph_edit/u2_emit.h"
#include "graph_edit/u2_equiv.h"
#include "graph_edit/u2_events.h"
#include "graph_edit/u2_expr.h"
#include "graph_edit/u2_extract.h"
#include "graph_edit/u2_fragment.h"
#include "graph_edit/u2_fsm.h"
#include "graph_edit/u2_import.h"
#include "graph_edit/u2_incremental.h"
#include "graph_edit/u2_intended.h"
#include "graph_edit/u2_lower.h"
#include "graph_edit/u2_library.h"
#include "graph_edit/u2_library_ops.h"
#include "graph_edit/u2_paste.h"
#include "graph_edit/u2_paste_apply.h"
#include "graph_edit/u2_post.h"
#include "graph_edit/u2_pipeline.h"
#include "graph_edit/u2_provenance.h"
#include "graph_edit/u2_reference_object.h"
#include "graph_edit/u2_registry.h"
#include "graph_edit/u6_buffers.h"
#include "graph_edit/u6_build_queue.h"
#include "graph_edit/u6_merge.h"
#include "graph_edit/u6_rebase.h"
#include "graph_edit/u7_localpatch.h"
#include "graph_edit/u7_patchplan.h"
#include "graph_edit/u7_region.h"
#include "graph_edit/u7_emit.h"
#include "graph_edit/u8_preserve.h"
#include "graph_edit/u8_fourstate.h"
#include "graph_edit/u8_manifest.h"
#include "graph_edit/u8_component_proof.h"
#include "graph_edit/u9_transaction.h"
#include "graph_edit/u9_cache.h"
#include "graph_edit/u9_library.h"
#include "graph_edit/u9_perf.h"
#include "graph_edit/u9_deps.h"
#include "graph_edit/u9_faults.h"
#include "graph_edit/u9_recovery.h"
#include "graph_edit/u9_wal.h"
#include "graph_edit/u8_negative.h"
#include "graph_edit/u8_sequential.h"
#include "graph_edit/u8_reference.h"
#include "graph_edit/u8_status.h"
#include "graph_edit/u7_groups.h"
#include "graph_edit/u7_reparse.h"
#include "graph_edit/u7_multiconfig.h"
#include "graph_edit/u7_structure.h"
#include "graph_edit/u2_provcheck.h"
#include "graph_edit/u2_query.h"
#include "graph_edit/u2_reference.h"
#include "graph_edit/u2_replay.h"
#include "graph_edit/u2_resolve.h"
#include "graph_edit/u2_select.h"
#include "graph_edit/u2_source.h"
#include "graph_edit/u2_template.h"
#include "graph_edit/u2_verify.h"
#include "graph_edit/u2_verify_facade.h"

namespace sigflow::graph_edit {
namespace {

const std::set<std::string>& CommandSet() {
    static const std::set<std::string> commands = {
        "classify-addition",  "classify-incremental", "clock-crossings",
        "cross-drivers",      "emit-definition",       "emit-library-entry",
        "fsm-records",        "additive-proof",        "module-declarations",
        "intended-change",    "pipeline-plan",         "pipeline-report",
        "cell-counts",        "dff-ports",             "pipeline-run",
        "extra-passes",       "fsm-export",            "replay-passes",      "lower-memories",        "capabilities",
        "capability-check",   "guard-edit",            "behaviour-facts",
        "contract-check",     "clone-instance",        "paste-apply",        "extract-preview",       "extract-save",          "library-publish",
        "library-resolve",    "library-upgrade",       "library-edit-check",
        "registry",           "registry-cell",         "registry-check",
        "reference-object",   "bind-port",             "build-queue",        "build-queue-submit",    "build-queue-start",
        "build-queue-finish", "build-queue-tick",      "build-queue-cancel",
        "build-queue-state",  "merge-plan",            "merge-apply",
        "cross-paste-plan",
        "patch-plan",         "patch-plan-fresh",      "patch-plan-candidate",
        "local-patch",        "text-facts",            "rebase-plan",
        "region-plan",        "region-names",          "region-closed",
        "structure-plan",     "protected-regions",     "multiconfig-plan",
        "groups-plan",        "groups-toggle",         "groups-apply",
        "reparse-check",      "semantic-projection",   "emit-component",
        "verify-statuses",    "status-contract",       "status-fold",
        "postcondition",      "expected-design",       "against-reference",
        "shared-components",
        "component-template", "component-fragment",   "component-paste",
        "txn-begin",          "txn-stage",            "txn-commit",
        "txn-abort",          "txn-undo",              "wal-begin",
        "wal-commit",         "wal-inspect",           "wal-recover",
        "recovery-classify",  "recovery-plan",         "recovery-apply",
        "fault-points",       "fault-integrity",       "fault-verdict",
        "deps-kinds",         "deps-normalise",        "deps-incremental",
        "cache-key",          "cache-put",             "cache-get",
        "cache-migrate",      "cache-gc",              "cache-publish",
        "perf-stages",        "perf-record",           "perf-summary",
        "perf-budget",        "perf-check",            "perf-speedup",
        "library-schema",     "library-put",           "library-migrate",
        "library-index",      "library-package",       "library-import",
        "clipboard-refresh",  "library-conflict",
        "enumerate-function", "preserve-check",       "sequential-assumptions",
        "sequential-proof",   "state-capabilities",    "state-coverage",
        "state-requirement",  "manifest-create",       "manifest-check",
        "cross-paste-apply",        "bits-alias",
        "bits-fanout",        "bits-scope",            "bits-map",
        "query-object",       "cross-layer-chain",     "resolve-selection",
        "prov-compare",       "prov-integrity",        "prov-scenario",        "events",        "recognise-enable-reset",
        "prove-equivalent",   "verify",
        "expression",         "fragment-boundary",     "import-plan",
        "memory-records",     "paste-plan",            "pass-support",
        "preserve-domain",    "resolve-provenance",    "scan-module",
        "sequential-impact",  "template-entry",        "verify-library",
        "observation-points", "check-connect",         "check-disconnect",
        "check-instance",     "check-port",            "compare-ir",
        "downstream-nets",
    };
    return commands;
}

bool ReadFile(const std::string& path, std::string* text) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::ostringstream buffer;
    buffer << input.rdbuf();
    *text = buffer.str();
    return true;
}

// A `graph`/`text` input may be inline (object/string) or a path.
bool LoadJson(const Json& step, const char* key, Json* value, std::string* error) {
    if (!step.contains(key)) {
        *error = std::string("the step needs '") + key + "'";
        return false;
    }
    if (step[key].is_object() || step[key].is_array()) {
        *value = step[key];
        return true;
    }
    if (step[key].is_string()) {
        const std::string path = step[key].get<std::string>();
        std::string text;
        if (ReadFile(path, &text)) {
            *value = Json::parse(text, nullptr, false);
            if (value->is_discarded()) {
                *error = "the file " + path + " is not valid JSON";
                return false;
            }
            return true;
        }
        // Not a path: accept inline JSON text.
        *value = Json::parse(path, nullptr, false);
        if (value->is_discarded()) {
            *error = "the value of '" + std::string(key) +
                     "' is neither a readable file nor inline JSON";
            return false;
        }
        return true;
    }
    *error = std::string("'") + key + "' must be an object, an array or a string";
    return false;
}

bool LoadText(const Json& step, const char* key, std::string* text,
              std::string* file, std::string* error) {
    if (!step.contains(key)) {
        *error = std::string("the step needs '") + key + "'";
        return false;
    }
    if (!step[key].is_string()) {
        *error = std::string("'") + key + "' must be a string";
        return false;
    }
    const std::string value = step[key].get<std::string>();
    std::string from_file;
    if (ReadFile(value, &from_file)) {
        *text = from_file;
        if (file != nullptr) *file = value;
        return true;
    }
    *text = value;
    if (file != nullptr) *file = step.value("file", "");
    return true;
}

Json Failure(const std::string& code, const std::string& message) {
    return {{"ok", false}, {"refusal", {{"code", code}, {"message", message}}}};
}

std::vector<std::string> Strings(const Json& value) {
    std::vector<std::string> out;
    if (!value.is_array()) return out;
    for (const auto& item : value) {
        if (item.is_string()) out.push_back(item.get<std::string>());
        else out.push_back(item.dump());
    }
    return out;
}

}  // namespace

bool IsAnalysisCommand(const std::string& cmd) {
    return CommandSet().count(cmd) != 0;
}

Json AnalysisCommands() {
    Json commands = Json::array();
    for (const auto& command : CommandSet()) commands.push_back(command);
    return commands;
}

bool RunAnalysisStep(const Json& step, Json* out) {
    const std::string cmd = step.value("cmd", "");
    if (!IsAnalysisCommand(cmd)) return false;
    Json result = {{"cmd", cmd}};
    std::string error;

    // Commands that need a graph document.
    if (cmd == "memory-records" || cmd == "clock-crossings" ||
        cmd == "sequential-impact" || cmd == "cross-drivers" ||
        cmd == "classify-addition" || cmd == "observation-points" ||
        cmd == "preserve-domain" || cmd == "downstream-nets" ||
        cmd == "fragment-boundary" || cmd == "paste-plan" ||
        cmd == "compare-ir" || cmd == "import-plan" ||
        cmd == "classify-incremental" || cmd == "resolve-provenance") {
        Json graph;
        if (!LoadJson(step, "graph", &graph, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        if (cmd == "memory-records") {
            result["payload"] = MemoryRecords(graph);
        } else if (cmd == "clock-crossings" || cmd == "sequential-impact") {
            result["payload"] = SequentialSummary(graph);
        } else if (cmd == "cross-drivers") {
            result["payload"] = CrossModuleDrivers(graph, step.value("definition", ""));
        } else if (cmd == "classify-addition") {
            const std::string definition = step.value("definition", "");
            if (definition.empty()) {
                result.update(Failure("analysis.bad_input",
                                      "classify-addition needs 'definition'"));
                *out = result;
                return true;
            }
            result["payload"] = ClassifyAddition(graph, definition);
        } else if (cmd == "observation-points") {
            result["payload"] = ObservationPoints(graph, step.value("definition", ""));
        } else if (cmd == "preserve-domain") {
            result["payload"] = PreserveAfterEdit(graph, step.value("definition", ""),
                                                  step.value("edited_owner", ""));
        } else if (cmd == "downstream-nets") {
            result["payload"] = DownstreamNets(graph, step.value("definition", ""),
                                               step.value("owner", ""));
        } else if (cmd == "fragment-boundary") {
            result["payload"] = ExtractFragmentBoundary(
                graph, step.value("definition", ""), Strings(step.value("selection", Json::array())));
            if (result["payload"].value("ok", false)) {
                result["payload"]["digest"] = FragmentDigest(result["payload"]);
            }
        } else if (cmd == "paste-plan") {
            result["payload"] = PlanPaste(
                graph, step.value("definition", ""),
                Strings(step.value("selection", Json::array())),
                step.value("prefix", std::string("p_")), step.value("dx", 40.0),
                step.value("dy", 40.0));
        } else if (cmd == "compare-ir") {
            Json expected;
            if (!LoadJson(step, "expected", &expected, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            result["payload"] = CompareCandidateIr(graph, expected);
        } else if (cmd == "import-plan") {
            Json target;
            if (!LoadJson(step, "target", &target, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            const ImportPlan plan = PlanImport(
                graph, target, Strings(step.value("names", Json::array())),
                step.value("prefix", std::string("imported_")));
            result["ok"] = plan.ok;
            if (plan.ok) {
                result["payload"] = {{"entries", plan.entries},
                                     {"document", plan.document}};
            } else {
                result.update(Failure(plan.refusal_code, plan.refusal_message));
            }
        } else if (cmd == "classify-incremental") {
            Json previous = Json(nullptr);
            if (step.contains("previous")) {
                if (!LoadJson(step, "previous", &previous, &error)) {
                    result.update(Failure("analysis.bad_input", error));
                    *out = result;
                    return true;
                }
            }
            result["payload"] = ClassifyIncremental(previous, graph);
        } else if (cmd == "resolve-provenance") {
            ResolveQuery query;
            const Json spec = step.value("query", Json::object());
            query.kind = spec.value("kind", "");
            query.id = spec.value("id", "");
            query.name = spec.value("name", "");
            query.revision = spec.value("revision", "");
            query.config = spec.value("config", "");
            result["payload"] = ResolveProvenance(graph, query);
        }
        // A payload that carries its own `ok` decides; one that does not was
        // produced successfully.
        bool ok = true;
        if (result.contains("payload") && result["payload"].is_object() &&
            result["payload"].contains("ok")) {
            ok = result["payload"]["ok"].is_boolean()
                     ? result["payload"]["ok"].get<bool>()
                     : !result["payload"]["ok"].is_null();
        }
        result["ok"] = ok;
        *out = result;
        return true;
    }

    // Commands that need source text.
    if (cmd == "scan-module" || cmd == "expression") {
        std::string text;
        std::string file;
        if (!LoadText(step, "text", &text, &file, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        if (cmd == "expression") {
            const ExprParseResult parsed = ParseExpression(text, 0);
            result["ok"] = parsed.ok;
            if (!parsed.ok) {
                result.update(Failure(parsed.error_code, parsed.error_message));
                result["refusal"]["start"] = parsed.error_start;
                result["refusal"]["end"] = parsed.error_end;
            } else {
                result["payload"] = {{"text", parsed.root.text},
                                     {"kind", parsed.root.kind},
                                     {"start", parsed.root.start},
                                     {"end", parsed.root.end},
                                     {"nodes", parsed.nodes.size()}};
            }
        } else {
            const std::string module = step.value("module", "");
            try {
                std::map<std::string, SourceModuleSpan> spans =
                    ScanFile(text, file, module.empty()
                                            ? std::vector<std::string>{}
                                            : std::vector<std::string>{module});
                Json modules = Json::array();
                for (const auto& entry : spans) {
                    Json ports = Json::array();
                    Json instances = Json::array();
                    Json wires = Json::array();
                    Json assigns = Json::array();
                    for (const auto& port : entry.second.ports) {
                        ports.push_back({{"name", port.name},
                                         {"direction", port.direction},
                                         {"width", port.width}});
                    }
                    for (const auto& instance : entry.second.instances) {
                        Json bindings = Json::array();
                        for (const auto& binding : instance.bindings) {
                            bindings.push_back({{"port", binding.port},
                                                {"expression", binding.expression}});
                        }
                        instances.push_back({{"name", instance.name},
                                             {"module", instance.module},
                                             {"bindings", bindings}});
                    }
                    for (const auto& wire : entry.second.wires) {
                        wires.push_back({{"name", wire.name}, {"width", wire.width}});
                    }
                    for (const auto& assign : entry.second.assigns) {
                        assigns.push_back({{"target", assign.target},
                                           {"expression", assign.expression}});
                    }
                    modules.push_back({{"name", entry.second.name},
                                       {"start", entry.second.start},
                                       {"end", entry.second.end},
                                       {"ports", ports},
                                       {"instances", instances},
                                       {"wires", wires},
                                       {"assigns", assigns}});
                }
                result["ok"] = true;
                result["payload"] = {{"modules", modules}};
            } catch (const std::exception& exception) {
                result.update(Failure("analysis.scan_failed", exception.what()));
            }
        }
        *out = result;
        return true;
    }

    // Commands whose input is the step itself.
    if (cmd == "verify") {
        VerifyRequest request;
        if (step.contains("base")) {
            if (!LoadJson(step, "base", &request.base_graph, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
        }
        if (step.contains("candidate_graph")) {
            if (!LoadJson(step, "candidate_graph", &request.candidate_graph, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
        }
        request.intent = step.value("intent", Json::object());
        if (step.contains("preserve")) {
            const Json preserve = step.value("preserve", Json::object());
            request.preserve_requested = true;
            request.preserve_definition = preserve.value("definition", "");
            request.edited_owner = preserve.value("edited_owner", "");
        }
        request.equivalence_config = step.value("config", "");
        if (step.contains("candidate")) request.candidate_sources = step["candidate"];
        const Json report = VerifyCandidate(request);
        result["ok"] = report.value("ok", false);
        result["payload"] = report;
        *out = result;
        return true;
    }
    if (cmd == "prove-equivalent") {
        const std::string config = step.value("config", "");
        if (config.empty()) {
            result.update(Failure("analysis.bad_input",
                                  "prove-equivalent needs 'config' (a project file)"));
            *out = result;
            return true;
        }
        std::vector<CandidateSource> candidate;
        for (const auto& item : step.value("candidate", Json::array())) {
            if (!item.is_object()) continue;
            CandidateSource source;
            source.name = item.value("name", "");
            if (item.contains("text")) source.text = item.value("text", "");
            else if (item.contains("file")) {
                std::string loaded;
                std::string ignored;
                if (LoadText(item, "file", &loaded, &ignored, &error)) source.text = loaded;
            }
            if (source.name.empty()) source.name = "candidate.v";
            candidate.push_back(source);
        }
        const Json proof = ProveEquivalent(config, candidate, step.value("work", ""));
        result["ok"] = proof.value("ok", false);
        result["payload"] = proof;
        *out = result;
        return true;
    }
    if (cmd == "prov-scenario") {
        const std::string name = step.value("scenario", "");
        const Json truth = ScenarioTruth(name);
        result["ok"] = truth.value("ok", true) && truth.contains("expected");
        result["payload"] = truth;
        *out = result;
        return true;
    }
    if (cmd == "prov-compare" || cmd == "prov-integrity") {
        Json events;
        if (!LoadJson(step, "events", &events, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        Json payload;
        if (cmd == "prov-compare") {
            Json truth;
            if (step.contains("truth")) {
                if (!LoadJson(step, "truth", &truth, &error)) {
                    result.update(Failure("analysis.bad_input", error));
                    *out = result;
                    return true;
                }
            } else {
                truth = ScenarioTruth(step.value("scenario", ""));
            }
            payload = CompareToKnownTruth(events, truth, step.value("min_coverage", 1.0),
                                          step.value("min_precision", 1.0));
        } else {
            payload = CheckEventIntegrity(events, step.value("revision", ""));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "resolve-selection") {
        Json objects;
        if (!LoadJson(step, "objects", &objects, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        SelectionQuery query;
        const Json spec = step.value("query", Json::object());
        query.kind = spec.value("kind", "");
        query.id = spec.value("id", "");
        query.name = spec.value("name", "");
        query.definition = spec.value("definition", "");
        query.instance = spec.value("instance", "");
        query.specialization = spec.value("specialization", "");
        query.revision = spec.value("revision", "");
        query.config = spec.value("config_id", "");
        query.event_objects = spec.value("event_objects", Json::array());
        const Json answer = ResolveWithSelection(objects, query);
        result["ok"] = !answer["chosen"].is_null() ||
                       answer.value("requires_selection", false);
        result["payload"] = answer;
        *out = result;
        return true;
    }
    if (cmd == "query-object" || cmd == "cross-layer-chain") {
        Json graph;
        if (!LoadJson(step, "graph", &graph, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        if (cmd == "cross-layer-chain") {
            const Json chain = CrossLayerChain(graph, step.value("object", ""));
            result["ok"] = chain.value("ok", false);
            result["payload"] = chain;
        } else {
            ObjectQuery query;
            query.kind = step.value("kind", "");
            query.id = step.value("id", "");
            query.name = step.value("name", "");
            query.definition = step.value("definition", "");
            query.instance = step.value("instance", "");
            query.specialization = step.value("specialization", "");
            query.config = step.value("config_id", "");
            const Json answer = QueryObject(graph, query);
            result["ok"] = answer.value("ok", false);
            result["payload"] = answer;
        }
        *out = result;
        return true;
    }
    if (cmd == "bits-map") {
        BitRange source;
        source.net = step.value("source_net", "");
        source.msb = step.value("source_msb", 0);
        source.lsb = step.value("source_lsb", 0);
        source.ascending = step.value("source_ascending", false);
        BitRange dest;
        dest.net = step.value("dest_net", "");
        dest.msb = step.value("dest_msb", 0);
        dest.lsb = step.value("dest_lsb", 0);
        dest.ascending = step.value("dest_ascending", false);
        const Json mapped = MapBits(source, dest, step.value("padding", "zero"));
        result["ok"] = mapped.value("ok", false);
        result["payload"] = mapped;
        *out = result;
        return true;
    }
    if (cmd == "bits-alias" || cmd == "bits-fanout" || cmd == "bits-scope") {
        Json graph;
        if (!LoadJson(step, "graph", &graph, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        Json payload;
        if (cmd == "bits-alias") {
            payload = Aliases(graph, step.value("definition", ""));
        } else if (cmd == "bits-fanout") {
            payload = Fanout(graph, step.value("definition", ""),
                             step.value("net", ""));
        } else {
            payload = ReplacementScope(graph, step.value("definition", ""),
                                       step.value("net", ""),
                                       step.value("mode", "whole-net"),
                                       step.value("owner", ""), step.value("pin", ""));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "guard-edit" || cmd == "behaviour-facts") {
        Json graph;
        if (!LoadJson(step, "graph", &graph, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        const Json payload =
            cmd == "guard-edit"
                ? CheckEditAllowed(graph, step.value("definition", ""),
                                   step.value("target", ""))
                : BehaviourFacts(graph, step.value("definition", ""));
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "reference-object") {
        Json graph;
        if (!LoadJson(step, "graph", &graph, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        const Json reference = BuildObjectReference(graph, step.value("definition", ""),
                                                   step.value("kind", "instance"),
                                                   step.value("name", ""),
                                                   step.value("revision", 0));
        result["ok"] = reference.value("ok", false);
        result["payload"] = reference;
        *out = result;
        return true;
    }
    if (cmd == "registry") {
        result["ok"] = true;
        result["payload"] = CellRegistry();
        *out = result;
        return true;
    }
    if (cmd == "registry-cell" || cmd == "registry-check") {
        Json payload;
        if (cmd == "registry-cell") {
            payload = LookupCell(step.value("cell_type", ""));
        } else {
            Json cell;
            if (!LoadJson(step, "cell", &cell, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = CheckCellSemantics(cell);
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "library-publish" || cmd == "library-resolve" ||
        cmd == "library-upgrade" || cmd == "library-edit-check") {
        Json payload;
        std::string error;
        if (cmd == "library-edit-check") {
            payload = CheckLibraryEdit(step.value("aspect", ""));
        } else if (cmd == "library-resolve") {
            Json library;
            if (!LoadJson(step, "library", &library, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = Resolve(library, step.value("name", ""), step.value("version", 0));
        } else if (cmd == "library-upgrade") {
            Json library;
            Json instances;
            if (!LoadJson(step, "library", &library, &error) ||
                !LoadJson(step, "instances", &instances, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = UpgradeInstances(instances, library, step.value("name", ""),
                                       step.value("instance", ""));
        } else {
            Json library;
            Json entry;
            if (!LoadJson(step, "library", &library, &error) ||
                !LoadJson(step, "entry", &entry, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = Publish(library, entry, step.value("scope", "project"));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "extract-preview" || cmd == "extract-save") {
        Json document;
        if (!LoadJson(step, cmd == "extract-preview" ? "graph" : "preview", &document,
                      &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        Json payload;
        if (cmd == "extract-preview") {
            std::vector<std::string> selection;
            for (const auto& item : step.value("selection", Json::array())) {
                if (item.is_string()) selection.push_back(item.get<std::string>());
            }
            payload = PreviewExtraction(document, step.value("definition", ""), selection,
                                        step.value("mode", "frozen-config"),
                                        step.value("name", ""));
        } else {
            payload = SaveExtraction(document, step.value("name", "extracted"),
                                     step.value("version", 1));
        }
        result["ok"] = payload.value("status", "") == "preview" ||
                       payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "bind-port") {
        // The support matrix decides; this command only states the intent.
        result["ok"] = true;
        result["payload"] = {{"schema", "sigflow.ir/bind-port/1"},
                             {"ok", true},
                             {"intent", "bind_port"},
                             {"note", "submit this as an edit intent: "
                                      "{kind: bind_port, module, port, signal}"}};
        *out = result;
        return true;
    }
    if (cmd.rfind("library-", 0) == 0 || cmd == "clipboard-refresh") {
        Json payload;
        if (cmd == "library-schema") {
            payload = LibrarySchema();
        } else if (cmd == "library-put") {
            payload = PutLibraryEntry(step.value("library", Json::object()),
                                      step.value("entry", Json::object()));
        } else if (cmd == "library-migrate") {
            payload = MigrateLibrary(step.value("library", Json::object()),
                                     step.value("target", "2"));
        } else if (cmd == "library-index") {
            payload = RebuildIndex(step.value("library", Json::object()));
        } else if (cmd == "library-package") {
            payload = PackageLibrary(step.value("library", Json::object()),
                                     step.value("selection", Json::array()));
        } else if (cmd == "library-import") {
            payload = ImportLibrary(step.value("library", Json::object()),
                                    step.value("bundle", Json::object()),
                                    step.value("on_conflict", "keep_both"));
        } else if (cmd == "clipboard-refresh") {
            payload = RefreshClipboard(step.value("clipboard", Json::object()),
                                       step.value("library", Json::object()));
        } else {
            payload = ResolveWriteConflict(step.value("mine", Json::object()),
                                           step.value("theirs", Json::object()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd.rfind("perf-", 0) == 0) {
        Json payload;
        if (cmd == "perf-stages") {
            payload = PerfStages();
        } else if (cmd == "perf-record") {
            payload = RecordSample(step.value("record", Json::object()),
                                   step.value("stage", ""),
                                   step.value("ms", 0.0), step.value("rss_kb", 0));
        } else if (cmd == "perf-summary") {
            payload = SummariseStage(step.value("record", Json::object()),
                                     step.value("stage", ""), step.value("min_samples", 20));
        } else if (cmd == "perf-budget") {
            payload = FreezeBudget(step.value("baseline", Json::object()),
                                   step.value("scales", Json::object()));
        } else if (cmd == "perf-check") {
            payload = CheckBudget(step.value("report", Json::object()),
                                  step.value("budget", Json::object()));
        } else {
            payload = ClaimSpeedup(step.value("before", Json::object()),
                                   step.value("after", Json::object()),
                                   step.value("min_samples", 20));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd.rfind("cache-", 0) == 0) {
        Json payload;
        if (cmd == "cache-key") {
            payload = CacheKeyOf(step.value("request", Json::object()));
        } else if (cmd == "cache-put") {
            payload = PutCacheEntry(step.value("cache", Json::object()),
                                    step.value("entry", Json::object()));
        } else if (cmd == "cache-get") {
            payload = GetCacheEntry(step.value("cache", Json::object()),
                                    step.value("request", Json::object()));
        } else if (cmd == "cache-migrate") {
            payload = MigrateCache(step.value("cache", Json::object()),
                                   step.value("target", Json::object()));
        } else if (cmd == "cache-gc") {
            payload = GcCache(step.value("cache", Json::object()), step.value("keep", 8));
        } else {
            payload = PublishResult(step.value("current", Json::object()),
                                    step.value("result", Json::object()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd.rfind("deps-", 0) == 0) {
        Json payload;
        if (cmd == "deps-kinds") {
            payload = DependencyKinds();
        } else if (cmd == "deps-normalise") {
            payload = NormaliseDependencies(step.value("record", Json::object()));
        } else {
            payload = PlanIncremental(step.value("previous", Json::object()),
                                      step.value("current", Json::object()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd.rfind("fault-", 0) == 0) {
        Json payload;
        if (cmd == "fault-points") {
            payload = FaultPoints();
        } else if (cmd == "fault-integrity") {
            payload = CheckCandidateIntegrity(step.value("wal", Json::object()));
        } else {
            payload = FaultVerdict(step.value("wal", Json::object()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd.rfind("recovery-", 0) == 0) {
        Json payload;
        const Json ref = step.value("wal", Json::object());
        if (cmd == "recovery-classify") {
            payload = ClassifyRecovery(ref);
        } else if (cmd == "recovery-plan") {
            payload = PlanRecovery(ref);
        } else {
            payload = ApplyRecovery(ref);
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd.rfind("wal-", 0) == 0) {
        Json payload;
        auto document_of = [&](const char* key) -> Json {
            const Json& value = step.contains(key) ? step[key] : Json();
            if (value.is_object()) return value;
            if (value.is_string()) {
                Json loaded;
                std::string read_error;
                if (LoadJson(step, key, &loaded, &read_error)) return loaded;
            }
            return Json::object();
        };
        if (cmd == "wal-begin") {
            payload = BeginWal(step.value("request", Json::object()));
        } else if (cmd == "wal-commit") {
            payload = CommitWal(document_of("wal"));
        } else if (cmd == "wal-inspect") {
            payload = InspectWal(document_of("wal"));
        } else if (cmd == "wal-recover") {
            payload = RecoverWal(document_of("wal"));
        } else {
            payload = {{"schema", "sigflow.ir/wal/1"}, {"ok", false},
                       {"refusal", {{"code", "wal.unknown_command"},
                                    {"message", "unknown WAL command"}}}};
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd.rfind("txn-", 0) == 0) {
        Json payload;
        // A transaction (or undo record) may be given inline or as a path: the editor keeps
        // them in files, a caller in memory.
        auto document_of = [&](const char* key, bool* ok) -> Json {
            const Json& value = step.contains(key) ? step[key] : Json();
            if (value.is_object()) {
                *ok = true;
                return value;
            }
            if (value.is_string()) {
                Json loaded;
                std::string read_error;
                if (LoadJson(step, key, &loaded, &read_error)) {
                    *ok = true;
                    return loaded;
                }
            }
            *ok = false;
            return Json::object();
        };
        bool ok = false;
        if (cmd == "txn-begin") {
            payload = BeginTransaction(step.value("request", Json::object()));
        } else if (cmd == "txn-stage") {
            const Json txn = document_of("transaction", &ok);
            if (!ok) {
                result.update(Failure("analysis.bad_input",
                                      "the transaction is neither an object nor a readable path"));
                *out = result;
                return true;
            }
            payload = StageChange(txn, step.value("path", ""), step.value("text", ""));
        } else if (cmd == "txn-commit") {
            const Json txn = document_of("transaction", &ok);
            payload = ok ? CommitTransaction(txn) : AbortTransaction(Json::object());
        } else if (cmd == "txn-abort") {
            const Json txn = document_of("transaction", &ok);
            payload = ok ? AbortTransaction(txn) : AbortTransaction(Json::object());
        } else if (cmd == "txn-undo") {
            const Json undo = document_of("undo", &ok);
            payload = ok ? UndoTransaction(undo) : UndoTransaction(Json::object());
        } else {
            payload = {{"schema", "sigflow.ir/transaction/1"}, {"ok", false},
                       {"refusal", {{"code", "txn.unknown_command"},
                                    {"message", "unknown transaction command"}}}};
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "component-template" || cmd == "component-fragment" ||
        cmd == "component-paste") {
        Json payload;
        std::string error;
        if (cmd == "component-template") {
            payload = CheckTemplateMatchesEmission(step.value("template", Json::object()),
                                                   step.value("rtl", ""));
        } else if (cmd == "component-fragment") {
            Json graph;
            if (!LoadJson(step, "graph", &graph, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = CheckFragmentBoundary(step.value("fragment", Json::object()), graph);
        } else {
            Json before;
            Json after;
            if (!LoadJson(step, "before", &before, &error) ||
                !LoadJson(step, "after", &after, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = CheckPasteBehaviour(before, after, step.value("plan", Json::object()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "negative-mutations" || cmd == "negative-run") {
        Json payload;
        if (cmd == "negative-mutations") {
            payload = NegativeMutations();
        } else {
            Json graph;
            if (!LoadJson(step, "graph", &graph, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = RunNegativeAcceptance(graph, step.value("options", Json::object()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "manifest-create" || cmd == "manifest-check") {
        Json payload;
        if (cmd == "manifest-create") {
            payload = CreateProofManifest(step.value("request", Json::object()));
        } else {
            payload = CheckManifestValid(step.value("manifest", Json::object()),
                                         step.value("current", Json::object()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "state-capabilities" || cmd == "state-coverage" ||
        cmd == "state-requirement") {
        Json payload;
        if (cmd == "state-capabilities") {
            payload = StateCapabilities();
        } else if (cmd == "state-requirement") {
            payload = RequirementOf(step.value("requirement", ""));
        } else {
            payload = CheckStateCoverage(step.value("request", Json::object()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "sequential-assumptions" || cmd == "sequential-proof") {
        Json payload;
        if (cmd == "sequential-assumptions") {
            Json graph;
            if (!LoadJson(step, "graph", &graph, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = SequentialAssumptions(graph, step.value("definition", ""));
        } else {
            payload = CheckSequentialProof(step.value("request", Json::object()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "enumerate-function" || cmd == "preserve-check") {
        Json graph;
        if (!LoadJson(step, "graph", &graph, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        Json payload;
        if (cmd == "enumerate-function") {
            std::vector<std::string> only;
            for (const auto& item : step.value("outputs", Json::array())) {
                if (item.is_string()) only.push_back(item.get<std::string>());
            }
            payload = EnumerateFunction(graph, step.value("definition", ""), only);
        } else {
            Json new_graph;
            if (!LoadJson(step, "new_graph", &new_graph, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = CheckPreserveDomain(graph, new_graph,
                                          step.value("authorized", Json::object()),
                                          step.value("definition", ""));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "postcondition" || cmd == "expected-design" ||
        cmd == "against-reference" || cmd == "shared-components") {
        Json payload;
        if (cmd == "postcondition") {
            payload = PostconditionOf(step.value("family", ""));
        } else if (cmd == "shared-components") {
            payload = SharedComponentReport(step.value("options", Json::object()));
        } else if (cmd == "expected-design") {
            Json original;
            if (!LoadJson(step, "original", &original, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = BuildExpectedDesign(original, step.value("intent", Json::object()));
        } else {
            Json candidate;
            if (!LoadJson(step, "candidate", &candidate, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = CheckAgainstReference(candidate, step.value("expected", Json::object()),
                                            step.value("intent", Json::object()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "verify-statuses" || cmd == "status-contract" || cmd == "status-fold") {
        Json payload;
        if (cmd == "verify-statuses") {
            payload = {{"schema", "sigflow.ir/verify-status/1"}, {"ok", true},
                       {"statuses", VerificationStatuses()}};
        } else if (cmd == "status-contract") {
            payload = CheckStatusContract(step.value("result", Json::object()));
        } else {
            payload = FoldStatuses(step.value("results", Json::array()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "emit-component") {
        const Json payload = PlanComponentEmission(step.value("request", Json::object()));
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "reparse-check" || cmd == "semantic-projection") {
        Json after;
        if (!LoadJson(step, "after", &after, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        const Json intent = step.value("intent", Json::object());
        Json payload;
        if (cmd == "semantic-projection") {
            payload = SemanticProjection(after, intent);
        } else {
            Json before;
            if (!LoadJson(step, "before", &before, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = CheckReparse(before, after, intent,
                                   step.value("require_provenance", true));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "groups-plan" || cmd == "groups-toggle" || cmd == "groups-apply") {
        Json payload;
        if (cmd == "groups-plan") {
            payload = CreateGroupSet(step.value("plan", Json::object()),
                                     step.value("ops", Json::array()));
        } else if (cmd == "groups-toggle") {
            payload = ToggleGroup(step.value("set", Json::object()),
                                  step.value("group", ""), step.value("enabled", true));
        } else {
            payload = PlanGroupApply(step.value("set", Json::object()),
                                     step.value("candidate", Json::object()),
                                     step.value("mode", "apply"));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "protected-regions" || cmd == "multiconfig-plan") {
        const std::string source = step.value("text", "");
        const Json payload =
            cmd == "protected-regions"
                ? ExtractProtectedRegions(source)
                : PlanMultiConfigChange(source, step.value("request", Json::object()));
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "structure-plan") {
        Json graph;
        if (!LoadJson(step, "graph", &graph, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        const Json payload = PlanStructureChange(graph, step.value("config", Json::object()),
                                                step.value("request", Json::object()));
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "region-plan" || cmd == "region-names" || cmd == "region-closed") {
        Json graph;
        if (!LoadJson(step, "graph", &graph, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        Json payload;
        if (cmd == "region-plan") {
            std::vector<std::string> seeds;
            for (const auto& item : step.value("seeds", Json::array())) {
                if (item.is_string()) seeds.push_back(item.get<std::string>());
            }
            payload = PlanRegionRegeneration(graph, step.value("definition", ""), seeds,
                                             step.value("kind", "expression"));
        } else if (cmd == "region-names") {
            std::vector<std::string> taken;
            for (const auto& item : step.value("taken", Json::array())) {
                if (item.is_string()) taken.push_back(item.get<std::string>());
            }
            payload = RegionNames(step.value("region", Json::object()), taken,
                                  step.value("prefix", "w_regen_"));
        } else {
            payload = VerifyRegionClosed(graph, step.value("region", Json::object()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "local-patch" || cmd == "text-facts") {
        const std::string text_in = step.value("text", "");
        const Json payload = cmd == "text-facts"
                                 ? TextFacts(text_in)
                                 : PatchLocal(text_in, step.value("patch", Json::object()));
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "patch-plan" || cmd == "patch-plan-fresh" ||
        cmd == "patch-plan-candidate") {
        Json payload;
        std::string error;
        if (cmd == "patch-plan") {
            const Json intent = step.value("intent", Json::object());
            const Json config = step.value("config", Json::object());
            const Json baseline = step.value("baseline", Json::object());
            payload = CreatePatchPlan(intent, config, baseline);
        } else {
            Json plan;
            if (!LoadJson(step, "plan", &plan, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            if (cmd == "patch-plan-fresh") {
                payload = CheckPatchPlanFresh(plan, step.value("config", Json::object()),
                                              step.value("baseline", Json::object()));
            } else {
                payload = AddPatchCandidate(plan, step.value("candidate", Json::object()));
            }
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "rebase-plan") {
        Json old_base;
        Json new_base;
        if (!LoadJson(step, "old_base", &old_base, &error) ||
            !LoadJson(step, "new_base", &new_base, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        const Json payload = PlanRebase(old_base, new_base,
                                        step.value("ops", Json::array()),
                                        step.value("layout", Json::object()));
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "merge-plan" || cmd == "merge-apply") {
        Json payload;
        if (cmd == "merge-plan") {
            Json base;
            Json ours;
            Json theirs;
            if (!LoadJson(step, "base", &base, &error) ||
                !LoadJson(step, "ours", &ours, &error) ||
                !LoadJson(step, "theirs", &theirs, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = PlanMerge(base, ours, theirs);
        } else {
            Json plan;
            if (!LoadJson(step, "plan", &plan, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = ApplyMerge(plan, step.value("choices", Json::object()));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd.rfind("build-queue", 0) == 0) {
        // The queue is a policy object: the caller supplies the clock (and the graph),
        // which is what makes it testable without threads.
        auto queue_of = [&](Json* queue) -> bool {
            return LoadJson(step, "queue", queue, &error);
        };
        Json queue;
        Json payload;
        if (cmd == "build-queue") {
            payload = CreateBuildQueue(step.value("debounce_ms", 250),
                                       step.value("timeout_ms", 120000));
        } else if (!queue_of(&queue)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        } else if (cmd == "build-queue-submit") {
            payload = SubmitBuild(queue, step.value("revision", 0),
                                  step.value("snapshot_digest", ""),
                                  step.value("now_ms", 0));
        } else if (cmd == "build-queue-start") {
            payload = StartDueBuild(queue, step.value("now_ms", 0));
        } else if (cmd == "build-queue-finish") {
            payload = CompleteBuild(queue, step.value("job_id", -1),
                                    step.value("ok", false), step.value("now_ms", 0),
                                    step.value("graph", Json()),
                                    step.value("error", ""));
        } else if (cmd == "build-queue-cancel") {
            payload = CancelBuild(queue, step.value("job_id", -1),
                                  step.value("now_ms", 0));
        } else if (cmd == "build-queue-tick") {
            payload = TickBuildQueue(queue, step.value("now_ms", 0));
        } else {
            payload = BuildQueueState(queue);
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "cross-paste-plan" || cmd == "cross-paste-apply") {
        Json payload;
        if (cmd == "cross-paste-plan") {
            Json source;
            Json target;
            if (!LoadJson(step, "source", &source, &error) ||
                !LoadJson(step, "target", &target, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            std::vector<std::string> selection;
            for (const auto& item : step.value("selection", Json::array())) {
                if (item.is_string()) selection.push_back(item.get<std::string>());
            }
            payload = PlanCrossProjectPaste(source, step.value("definition", ""), selection,
                                            target, step.value("suffix", "_imported"));
        } else {
            Json target;
            Json plan;
            if (!LoadJson(step, "target", &target, &error) ||
                !LoadJson(step, "plan", &plan, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = ApplyCrossProjectPaste(target, plan);
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "paste-apply") {
        Json graph;
        Json plan;
        if (!LoadJson(step, "graph", &graph, &error) ||
            !LoadJson(step, "plan", &plan, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        const Json applied = ApplyPaste(graph, plan);
        result["ok"] = applied.value("ok", false);
        result["payload"] = applied;
        *out = result;
        return true;
    }
    if (cmd == "contract-check" || cmd == "clone-instance") {
        Json document;
        if (!LoadJson(step, cmd == "contract-check" ? "instance" : "instance",
                      &document, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        Json payload;
        if (cmd == "contract-check") {
            payload = CheckInstanceContract(document);
        } else {
            payload = CloneInstance(document, step.value("new_id", ""));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "capabilities") {
        result["ok"] = true;
        result["payload"] = TransformationCapabilities();
        *out = result;
        return true;
    }
    if (cmd == "capability-check") {
        const Json answer = CheckTransformationAllowed(step.value("transformation", ""));
        result["ok"] = answer.value("ok", false);
        result["payload"] = answer;
        *out = result;
        return true;
    }
    if (cmd == "events") {
        // The events are derived from whatever evidence the caller has: a replay
        // report (pass evidence) or a draft (declared evidence), never both conflated.
        Json events = Json::array();
        const int revision = step.value("revision", 0);
        const std::string revision_id = step.value("revision_id", "");
        const std::string config = step.value("config_id", "");
        if (step.contains("replay")) {
            Json replay;
            if (!LoadJson(step, "replay", &replay, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            events = EventsFromReplay(replay, revision, revision_id, config);
        } else if (step.contains("draft")) {
            Json draft;
            if (!LoadJson(step, "draft", &draft, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            events = EventsFromDraft(draft, revision_id, config);
        } else {
            result.update(Failure("analysis.bad_input",
                                  "events needs 'replay' or 'draft'"));
            *out = result;
            return true;
        }
        result["ok"] = true;
        result["payload"] = {{"schema", kEventSchema},
                             {"events", events},
                             {"counts", {{"events", events.size()}}},
                             {"digest", EventsDigest(events)}};
        *out = result;
        return true;
    }
    if (cmd == "recognise-enable-reset") {
        const std::string config = step.value("config", "");
        if (config.empty()) {
            result.update(Failure("analysis.bad_input",
                                  "recognise-enable-reset needs 'config'"));
            *out = result;
            return true;
        }
        const Json report = RecogniseEnableReset(config, step.value("work", ""));
        result["ok"] = report.value("ok", false);
        result["payload"] = report;
        *out = result;
        return true;
    }
    if (cmd == "lower-memories") {
        const std::string config = step.value("config", "");
        if (config.empty()) {
            result.update(Failure("analysis.bad_input",
                                  "lower-memories needs 'config' (a project file)"));
            *out = result;
            return true;
        }
        const Json report = LowerMemories(config, step.value("work", ""));
        result["ok"] = report.value("ok", false);
        result["payload"] = report;
        *out = result;
        return true;
    }
    if (cmd == "replay-passes") {
        const std::string config = step.value("config", "");
        if (config.empty()) {
            result.update(Failure("analysis.bad_input",
                                  "replay-passes needs 'config' (a project file)"));
            *out = result;
            return true;
        }
        const Json report = ReplayPasses(config);
        result["ok"] = report.value("ok", false);
        result["payload"] = report;
        *out = result;
        return true;
    }
    if (cmd == "fsm-export") {
        const std::string config = step.value("config", "");
        if (config.empty()) {
            result.update(Failure("analysis.bad_input",
                                  "fsm-export needs 'config' (a project file)"));
            *out = result;
            return true;
        }
        const Json report = ExportFsms(config, step.value("work", ""));
        result["ok"] = report.value("ok", false);
        result["payload"] = report;
        *out = result;
        return true;
    }
    if (cmd == "pipeline-run" || cmd == "extra-passes") {
        const std::string config = step.value("config", "");
        if (config.empty()) {
            result.update(Failure("analysis.bad_input",
                                  "pipeline-run needs 'config' (a project file)"));
            *out = result;
            return true;
        }
        Json payload;
        if (cmd == "pipeline-run") {
            payload = RunReferencePipeline(config, step.value("pipeline", ""));
        } else {
            payload = RunExtraPasses(config, Strings(step.value("passes", Json::array())),
                                     step.value("label", "extra-passes"));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "pipeline-plan") {
        const std::string label = step.value("pipeline", "");
        const Json passes = PipelinePasses(label);
        if (!passes.value("ok", false)) {
            result["ok"] = false;
            result["payload"] = passes;
            *out = result;
            return true;
        }
        Json files = Json::array();
        for (const auto& name : Strings(step.value("files", Json::array()))) {
            files.push_back(name);
        }
        std::string script;
        for (const auto& name : Strings(step.value("files", Json::array()))) {
            (void)name;
        }
        std::vector<std::string> file_list = Strings(step.value("files", Json::array()));
        script = PipelineScript(file_list, step.value("top", ""),
                                Strings(step.value("macros", Json::array())),
                                Strings(step.value("incdirs", Json::array())),
                                Strings(passes["passes"]),
                                step.value("output", std::string("after.json")));
        result["ok"] = true;
        result["payload"] = {{"label", label},
                             {"all_passes", passes["all_passes"]},
                             {"script", script}};
        *out = result;
        return true;
    }
    if (cmd == "cell-counts" || cmd == "dff-ports" || cmd == "pipeline-report") {
        std::string text;
        std::string file;
        if (!LoadText(step, "netlist", &text, &file, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        if (cmd == "cell-counts") {
            result["ok"] = true;
            result["payload"] = {{"counts", CellCountsFromText(text)}};
        } else if (cmd == "dff-ports") {
            result["ok"] = true;
            result["payload"] = {{"counts", DffPortCounts(text)}};
        } else {
            const Json before = CellCountsFromText(step.value("before", ""));
            const Json after = CellCountsFromText(text);
            result["ok"] = true;
            result["payload"] = PipelineReport(step.value("pipeline", ""), before,
                                               after, step.value("log_tail", ""));
        }
        *out = result;
        return true;
    }
    if (cmd == "intended-change") {
        Json base;
        Json candidate;
        if (!LoadJson(step, "base", &base, &error) ||
            !LoadJson(step, "candidate", &candidate, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        IntendedDeclaration declaration;
        const Json spec = step.value("declaration", Json::object());
        declaration.instance = spec.value("instance", "");
        declaration.module = spec.value("module", "");
        declaration.bindings = spec.value("bindings", Json::object());
        declaration.added_modules = spec.value("added_modules", Json::array());
        const Json proof = VerifyIntendedChange(base, candidate, declaration,
                                                step.value("parent", ""));
        result["ok"] = proof.value("ok", false);
        result["payload"] = proof;
        *out = result;
        return true;
    }
    if (cmd == "additive-proof") {
        Json base;
        Json candidate;
        std::string text;
        std::string file;
        if (!LoadJson(step, "base", &base, &error) ||
            !LoadJson(step, "candidate", &candidate, &error) ||
            !LoadText(step, "text", &text, &file, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        const Json proof = VerifyAdditiveProof(base, candidate, text,
                                               step.value("module", ""),
                                               step.value("instantiated", false));
        result["ok"] = proof.value("ok", false);
        result["payload"] = proof;
        *out = result;
        return true;
    }
    if (cmd == "module-declarations") {
        std::string text;
        std::string file;
        if (!LoadText(step, "text", &text, &file, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        result["ok"] = true;
        result["payload"] = {{"modules", ModuleDeclarations(text)}};
        *out = result;
        return true;
    }
    if (cmd == "fsm-records") {
        // The export itself needs the engine; this command parses the KISS2 text and
        // shapes the report, so the record format is testable without a rebuild.
        std::string text;
        std::string file;
        if (!LoadText(step, "kiss2", &text, &file, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        const Json record = FsmExportRecord(step.value("name", ""),
                                            step.value("module", ""),
                                            step.value("file", file), text);
        if (!record.value("ok", true)) {
            result["ok"] = false;
            result["payload"] = record;
        } else {
            const Json rejected = step.contains("log")
                                      ? ParseFsmRejections(step.value("log", ""))
                                      : Json::array();
            result["ok"] = true;
            result["payload"] = FsmReport(Json::array({record}), rejected,
                                          step.value("log_tail", ""));
        }
        *out = result;
        return true;
    }
    if (cmd == "pass-support") {
        const PassSupport support = ClassifyPass(step.value("command", ""));
        result["ok"] = true;
        result["payload"] = {{"family", support.family},
                             {"support", support.support},
                             {"event", support.event},
                             {"note", support.note}};
        *out = result;
        return true;
    }
    if (cmd == "emit-definition" || cmd == "emit-library-entry") {
        Json document;
        if (!LoadJson(step, "library", &document, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        Json payload;
        if (cmd == "emit-definition") {
            Json definition;
            if (!LoadJson(step, "definition", &definition, &error)) {
                result.update(Failure("analysis.bad_input", error));
                *out = result;
                return true;
            }
            payload = EmitDefinition(definition, step.value("behaviour", Json(nullptr)));
        } else {
            payload = EmitLibraryEntry(document, step.value("name", ""));
        }
        result["ok"] = payload.value("ok", false);
        result["payload"] = payload;
        *out = result;
        return true;
    }
    if (cmd == "template-entry" || cmd == "verify-library") {
        Json document;
        if (!LoadJson(step, cmd == "template-entry" ? "fragment" : "library", &document,
                      &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        if (cmd == "template-entry") {
            const Json entry = BuildEntry(document, step.value("name", ""),
                                          step.value("version", 1));
            result["ok"] = entry.value("ok", false);
            result["payload"] = entry;
        } else {
            const Json report = VerifyLibrary(document);
            result["ok"] = report.value("ok", false);
            result["payload"] = report;
        }
        *out = result;
        return true;
    }
    if (cmd == "check-connect") {
        Json graph;
        if (!LoadJson(step, "graph", &graph, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        const Json check = CheckConnectApplied(graph, step.value("owner", ""),
                                               step.value("pin", ""),
                                               step.value("src_owner", ""),
                                               step.value("src_pin", ""));
        result["ok"] = check.value("ok", false);
        result["payload"] = check;
        *out = result;
        return true;
    }
    if (cmd == "check-disconnect" || cmd == "check-instance" || cmd == "check-port") {
        Json graph;
        if (!LoadJson(step, "graph", &graph, &error)) {
            result.update(Failure("analysis.bad_input", error));
            *out = result;
            return true;
        }
        Json check;
        if (cmd == "check-disconnect") {
            check = CheckDisconnectApplied(graph, step.value("owner", ""),
                                           step.value("pin", ""));
        } else if (cmd == "check-instance") {
            check = CheckInstanceApplied(graph, step.value("definition", ""),
                                         step.value("instance", ""),
                                         step.value("module", ""));
        } else {
            check = CheckPortApplied(graph, step.value("definition", ""),
                                     step.value("port", ""),
                                     step.value("present", true),
                                     step.value("direction", ""),
                                     step.value("width", 0));
        }
        result["ok"] = check.value("ok", false);
        result["payload"] = check;
        *out = result;
        return true;
    }
    result.update(Failure("analysis.unknown_command", "command " + cmd + " is not wired"));
    *out = result;
    return true;
}

}  // namespace sigflow::graph_edit

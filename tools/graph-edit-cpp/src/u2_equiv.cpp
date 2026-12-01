#include "graph_edit/u2_equiv.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "graph_edit/project.h"
#include "graph_edit/u2_source.h"

namespace sigflow::graph_edit {
namespace {

namespace fs = std::filesystem;

std::string ReadText(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

bool WriteText(const fs::path& path, const std::string& text) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output << text;
    return static_cast<bool>(output);
}

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json refusal = {{"code", code}, {"message", message}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) refusal[item.key()] = item.value();
    }
    return refusal;
}

// Renames a module in its own source text: the declaration plus any instance of it
// inside the same file.  A word-boundary rewrite, so `top` does not touch `top2`.
std::string RenameModule(const std::string& text, const std::string& from,
                         const std::string& to) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t index = 0; index < text.size();) {
        const bool boundary =
            index == 0 || !(std::isalnum(static_cast<unsigned char>(text[index - 1])) ||
                            text[index - 1] == '_' || text[index - 1] == '$');
        if (boundary && text.compare(index, from.size(), from) == 0) {
            const std::size_t after = index + from.size();
            const bool after_boundary =
                after >= text.size() ||
                !(std::isalnum(static_cast<unsigned char>(text[after])) ||
                  text[after] == '_' || text[after] == '$');
            if (after_boundary) {
                out += to;
                index = after;
                continue;
            }
        }
        out.push_back(text[index]);
        ++index;
    }
    return out;
}

}  // namespace

Json ProveEquivalent(const std::string& config_path,
                     const std::vector<CandidateSource>& candidate,
                     const std::string& work_directory) {
    ProjectSnapshot base;
    std::string error;
    if (!FreezeProject(config_path, &base, &error)) {
        return {{"schema", kEquivalenceSchema},
                {"ok", false},
                {"refusal", Refusal("equiv.freeze_failed",
                                    "the base project could not be frozen: " + error)}};
    }
    if (candidate.empty()) {
        return {{"schema", kEquivalenceSchema},
                {"ok", false},
                {"refusal", Refusal("equiv.no_candidate",
                                    "no candidate source was supplied")}};
    }
    const std::string top = base.top;
    if (top.empty()) {
        return {{"schema", kEquivalenceSchema},
                {"ok", false},
                {"refusal", Refusal("equiv.no_top",
                                    "the project declares no top module")}};
    }
    const fs::path work =
        work_directory.empty() ? fs::temp_directory_path() / "sigflow-u2-equiv"
                               : fs::path(work_directory);
    std::error_code ec;
    fs::remove_all(work, ec);
    fs::create_directories(work / "rtl", ec);

    // Base side: the frozen files, with the top renamed to `gold`.  The snapshot
    // already holds each file's contents, so nothing is re-read from disk.
    for (const auto& file : base.files) {
        const std::string name = fs::path(file.path).filename().string();
        if (!WriteText(work / "rtl" / ("gold_" + name),
                       RenameModule(file.contents, top, "gold"))) {
            return {{"schema", kEquivalenceSchema},
                    {"ok", false},
                    {"refusal", Refusal("equiv.write_failed", "cannot write the base side")}};
        }
    }
    // Candidate side: the submitted sources, with the top renamed to `gate`.
    std::vector<std::string> candidate_files;
    for (const auto& source : candidate) {
        const std::string name = fs::path(source.name).filename().string();
        if (!WriteText(work / "rtl" / ("gate_" + name),
                       RenameModule(source.text, top, "gate"))) {
            return {{"schema", kEquivalenceSchema},
                    {"ok", false},
                    {"refusal", Refusal("equiv.write_failed", "cannot write the candidate side")}};
        }
        candidate_files.push_back("rtl/gate_" + name);
    }
    // The wrapper: every output pair is asserted equal.
    std::string miter;
    miter += "// generated miter: prove the candidate equals the base\n";
    miter += "module miter(\n";
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
    try {
        SourceModuleSpan span;
        for (const auto& file : base.files) {
            span = ScanModule(file.contents, top);
            if (!span.ports.empty()) break;
        }
        for (const auto& port : span.ports) {
            if (port.direction == "input") inputs.push_back(port.name);
            if (port.direction == "output") outputs.push_back(port.name);
        }
    } catch (const std::exception&) {
        // Reported below as an incomplete miter.
    }
    if (inputs.empty() || outputs.empty()) {
        return {{"schema", kEquivalenceSchema},
                {"ok", false},
                {"refusal", Refusal("equiv.incomplete_ports",
                                    "the top module needs at least one input and one "
                                    "output to form a miter")}};
    }
    bool first = true;
    for (const auto& name : inputs) {
        miter += std::string(first ? "  input " : ",\n  input ") + name;
        first = false;
    }
    for (const auto& name : outputs) {
        (void)name;
    }
    miter += ",\n  output prove_ok";
    miter += "\n);\n";
    for (const auto& name : inputs) {
        (void)name;
    }
    // The instances are wired by **port connection**: a hierarchical reference
    // (`u_gold.y`) is an implicit floating net in this frozen configuration - the
    // same pitfall the write-back planner documents - so reading through it would
    // compare two zeros and "prove" anything.
    std::string gold_ports;
    std::string gate_ports;
    bool first_port = true;
    for (const auto& name : inputs) {
        gold_ports += std::string(first_port ? "." : ", .") + name + "(" + name + ")";
        gate_ports += std::string(first_port ? "." : ", .") + name + "(" + name + ")";
        first_port = false;
    }
    for (const auto& name : outputs) {
        gold_ports += std::string(first_port ? "." : ", .") + name + "(gold_" + name + ")";
        gate_ports += std::string(first_port ? "." : ", .") + name + "(gate_" + name + ")";
        first_port = false;
    }
    for (const auto& name : outputs) {
        miter += "  wire gold_" + name + ", gate_" + name + ";\n";
    }
    miter += "  gold u_gold (" + gold_ports + ");\n";
    miter += "  gate u_gate (" + gate_ports + ");\n";
    std::string conjunction;
    for (std::size_t index = 0; index < outputs.size(); ++index) {
        const std::string term =
            "(gold_" + outputs[index] + " == gate_" + outputs[index] + ")";
        conjunction += std::string(index == 0 ? "" : " & ") + term;
    }
    miter += "  assign prove_ok = " + conjunction + ";\n";
    miter += "endmodule\n";
    if (!WriteText(work / "rtl/miter.v", miter)) {
        return {{"schema", kEquivalenceSchema},
                {"ok", false},
                {"refusal", Refusal("equiv.write_failed", "cannot write the miter")}};
    }
    // The project file list is assembled first and joined once: emitting the
    // separators inline produced two adjacent strings, which is not JSON.
    std::vector<std::string> project_files;
    for (const auto& file : base.files) {
        project_files.push_back("rtl/gold_" + fs::path(file.path).filename().string());
    }
    for (const auto& file : candidate_files) project_files.push_back(file);
    project_files.push_back("rtl/miter.v");
    std::string config = "{\n  \"schema\": \"sigflow.sgraph-project/1\",\n  \"files\": [\n";
    for (std::size_t index = 0; index < project_files.size(); ++index) {
        config += std::string(index == 0 ? "    \"" : ",\n    \"") + project_files[index] + "\"";
    }
    config += "\n  ],\n  \"top\": \"miter\",\n"
              "  \"language\": \"verilog-2005\",\n  \"device\": \"generic\",\n"
              "  \"libraries\": [\"builtin:yosys\"],\n"
              "  \"primitives\": [\"builtin:generic\"],\n  \"includes\": [],\n"
              "  \"defines\": [],\n  \"params\": {},\n"
              "  \"synth\": {\"id\": \"miter-sat\"}\n}\n";
    if (!WriteText(work / "equiv.json", config)) {
        return {{"schema", kEquivalenceSchema},
                {"ok", false},
                {"refusal", Refusal("equiv.write_failed", "cannot write the project")}};
    }
    ProjectSnapshot snapshot;
    if (!FreezeProject((work / "equiv.json").string(), &snapshot, &error)) {
        return {{"schema", kEquivalenceSchema},
                {"ok", false},
                {"refusal", Refusal("equiv.miter_freeze_failed",
                                    "the miter project could not be frozen: " + error)}};
    }
    // `sat` accepts exactly one module, and the two sides are separate modules, so the
    // miter is flattened first.
    snapshot.passes.push_back("flatten");
    snapshot.passes.push_back("sat -verify -prove prove_ok 1");
    std::string netlist;
    std::string diagnostics;
    const bool proved = SynthesizeSnapshot(snapshot, &netlist, &diagnostics);
    std::string tail = diagnostics;
    if (tail.size() > 900) tail = tail.substr(tail.size() - 900);
    // The engine's own words decide, not our optimism.
    const bool proof_seen =
        diagnostics.find("SUCCESS") != std::string::npos ||
        diagnostics.find("proof finished") != std::string::npos;
    return {{"schema", kEquivalenceSchema},
            {"ok", true},
            {"equivalent", proved && proof_seen},
            {"method", "miter+sat"},
            {"top", top},
            {"candidate_files", candidate_files},
            {"log_tail", tail},
            {"notes", proved
                          ? "the miter's assertions were proved with sat -verify "
                            "-prove-asserts"
                          : "the sat proof did not succeed; see log_tail"},
            {"refusal", nullptr}};
}

}  // namespace sigflow::graph_edit

// Snapshot/netlist probe used by the migration fixtures.
//
// It freezes a project exactly like the engine does, runs the embedded C++ RTL
// engine, and writes the three intermediate documents a differential run needs:
//   <out>/SNAPSHOT.json   frozen-input summary (no paths, no clock)
//   <out>/netlist.json    Yosys JSON produced by the frozen configuration
//   <out>/status.json     ok/diagnostics for the freeze and the synthesis step
//
// Exit code 0 when both steps succeeded, 1 otherwise (status.json still written).

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "graph_edit/project.h"

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "usage: graph-edit-snapshot-probe <project.json> <out-dir>" << std::endl;
        return 64;
    }
    const fs::path out(argv[2]);
    std::error_code ec;
    fs::create_directories(out, ec);

    sigflow::graph_edit::ProjectSnapshot snapshot;
    std::string error;
    const bool frozen = sigflow::graph_edit::FreezeProject(argv[1], &snapshot, &error);
    nlohmann::json status = {{"schema", "sigflow.sgraph-cpp-probe/1"},
                             {"freeze_ok", frozen}, {"freeze_error", error}};
    auto write = [&](const char* name, const std::string& text) {
        std::ofstream output(out / name, std::ios::binary | std::ios::trunc);
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
    };
    if (!frozen) {
        write("status.json", status.dump(2));
        std::cout << status.dump(2) << std::endl;
        return 1;
    }
    write("SNAPSHOT.json", snapshot.Summary().dump(2));

    std::string netlist, diagnostics;
    const bool synthesized =
        sigflow::graph_edit::SynthesizeSnapshot(snapshot, &netlist, &diagnostics);
    status["synth_ok"] = synthesized;
    status["synth_diagnostics"] = diagnostics;
    status["snapshot_id"] = snapshot.id;
    status["top"] = snapshot.top;
    if (synthesized) write("netlist.json", netlist);
    write("status.json", status.dump(2));
    if (!synthesized) {
        std::cout << status.dump(2) << std::endl;
        return 1;
    }
    std::cout << "ok snapshot=" << snapshot.id << " netlist_bytes=" << netlist.size() << "\n";
    return 0;
}

#pragma once

// Shared harness for the U2 U2.1-U2.7 runtime acceptance tests.
//
// Every test prints one PASS/FAIL line per check and a single SUMMARY line, and
// returns non-zero when any check failed, so CTest and the acceptance script can
// treat the exit code as the verdict.

#include <iostream>
#include <string>

#include "nlohmann/json.hpp"

#include "graph_edit/u2_layers.h"

namespace u2_test {

// Where a suite may create its fixtures.
//
// The system temp directory is the default, but a machine can refuse directory
// creation there for a freshly built executable (host policy, a temp drive that is
// not writable, a sandbox). That failure looks exactly like a product bug, so the
// root can be pinned explicitly: set SIGFLOW_TEST_TMP to a writable directory and
// every suite that asks here uses it.
inline std::filesystem::path TempRoot() {
    const char* configured = std::getenv("SIGFLOW_TEST_TMP");
    std::filesystem::path root =
        (configured != nullptr && *configured != '\0') ? std::filesystem::path(configured)
                                                       : std::filesystem::temp_directory_path();
    std::error_code ignored;
    std::filesystem::create_directories(root, ignored);
    return root;
}

inline int failures = 0;

inline void Check(bool condition, const std::string& name) {
    if (condition) {
        std::cout << "PASS " << name << "\n";
        return;
    }
    ++failures;
    std::cout << "FAIL " << name << "\n";
}

inline void CheckFails(bool result, const std::string& name) { Check(!result, name); }

inline int Summary(const char* suite) {
    if (failures == 0) {
        std::cout << "SUMMARY " << suite << " passed\n";
        return 0;
    }
    std::cout << "SUMMARY " << suite << " failed: " << failures << "\n";
    return 1;
}

// A minimal but complete six-layer bundle: one source unit, one module, one cell.
inline bool SampleBundle(sigflow::graph_edit::u2::LayeredIrBundle* bundle, std::string* error) {
    using namespace sigflow::graph_edit::u2;

    nlohmann::json file = nlohmann::json::object();
    file["path"] = "top.v";
    file["sha256"] = "aa";
    nlohmann::json source = nlohmann::json::object();
    source["files"] = nlohmann::json::array({file});

    nlohmann::json module = nlohmann::json::object();
    module["name"] = "top";
    nlohmann::json semantic = nlohmann::json::object();
    semantic["modules"] = nlohmann::json::array({module});

    nlohmann::json cell = nlohmann::json::object();
    cell["type"] = "AND";
    nlohmann::json cells = nlohmann::json::object();
    cells["c1"] = cell;
    nlohmann::json top_module = nlohmann::json::object();
    top_module["cells"] = cells;
    nlohmann::json modules = nlohmann::json::object();
    modules["top"] = top_module;
    nlohmann::json netlist = nlohmann::json::object();
    netlist["modules"] = modules;

    return AdaptLayers(source, semantic, netlist, "verilog-2005", "snapshot-a", "config-a",
                       bundle, error);
}

// Refreshes every parent digest in dependency order. Mutating a layer's body
// invalidates its children's declared parents, so a test that edits a middle
// layer calls this before validating.
inline void Reparent(sigflow::graph_edit::u2::LayeredIrBundle* bundle) {
    using namespace sigflow::graph_edit::u2;
    for (const IrLayer layer : AllLayers()) {
        IrLayer parent = IrLayer::source;
        if (!RequiredParentLayer(layer, &parent)) continue;
        const LayerEnvelope* parent_envelope = bundle->Find(parent);
        LayerEnvelope* envelope = bundle->Find(layer);
        if (!parent_envelope || !envelope) continue;
        envelope->parent_digest = EnvelopeDigest(*parent_envelope);
    }
}

inline nlohmann::json FindLayerBody(sigflow::graph_edit::u2::LayeredIrBundle* bundle,
                                    sigflow::graph_edit::u2::IrLayer layer) {
    using namespace sigflow::graph_edit::u2;
    LayerEnvelope* envelope = bundle->Find(layer);
    if (!envelope) return nlohmann::json::object();
    return envelope->body;
}

}  // namespace u2_test

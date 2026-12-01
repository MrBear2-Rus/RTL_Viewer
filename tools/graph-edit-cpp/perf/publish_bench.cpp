// What the layered-IR publish costs, split by phase, on real artifacts.
//
//   publish_bench <snapshot-dir> <work-dir> [repeat]
//
// The snapshot directory is the one the engine writes next to graph.json
// (source-ir.json, semantic-ir.json, netlist.json, graph.json). The harness runs
// the same two calls a publish makes — BuildSessionBundle and
// IrRevisionStore::Commit — so the numbers describe the product path, not a
// synthetic approximation.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_session.h"
#include "graph_edit/u2_store.h"

namespace {
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

double Ms(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

Json Load(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw std::runtime_error("cannot open " + path.string());
    std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return Json::parse(text);
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: publish_bench <snapshot-dir> <work-dir> [repeat]\n");
        return 2;
    }
    const std::filesystem::path snapshot = argv[1];
    const std::string work = argv[2];
    const int repeat = argc > 3 ? std::atoi(argv[3]) : 1;
    try {
        sigflow::graph_edit::u2::SessionIrInput input;
        input.work_directory = work;
        input.snapshot_id = "publish-bench";
        input.config_digest = "bench";
        input.language = "verilog-2005";
        auto start = Clock::now();
        input.source_ir = Load(snapshot / "snapshot" / "source-ir.json");
        input.semantic_ir = Load(snapshot / "snapshot" / "semantic-ir.json");
        input.netlist = Load(snapshot / "netlist.json");
        input.graph = Load(snapshot / "graph.json");
        auto after = Clock::now();
        std::printf("load artifacts   %9.1f ms  (graph %.1f MB)\n", Ms(start, after),
                    static_cast<double>(input.graph.dump().size()) / (1024.0 * 1024.0));

        std::string parent;
        for (int iteration = 0; iteration < repeat; ++iteration) {
            start = Clock::now();
            sigflow::graph_edit::u2::LayeredIrBundle bundle;
            std::string error;
            if (!sigflow::graph_edit::u2::BuildSessionBundle(input, &bundle, &error)) {
                std::fprintf(stderr, "bundle failed: %s\n", error.c_str());
                return 3;
            }
            after = Clock::now();
            const double bundle_ms = Ms(start, after);

            start = Clock::now();
            const auto layer_digests =
                sigflow::graph_edit::u2::ComputeLayerDigests(bundle);
            after = Clock::now();
            const double digest_ms = Ms(start, after);

            start = Clock::now();
            sigflow::graph_edit::u2::FileBlobSink sink(
                sigflow::graph_edit::u2::SessionRevisionDirectory(work));
            sigflow::graph_edit::u2::IrRevisionStore store(&sink);
            sigflow::graph_edit::u2::SessionIrState state;
            if (!sigflow::graph_edit::u2::PublishSessionState(input, parent, "bench", &state,
                                                              &error)) {
                std::fprintf(stderr, "publish failed: %s\n", error.c_str());
                return 4;
            }
            after = Clock::now();
            std::printf("run %d: bundle %9.1f ms   digests %9.1f ms   commit %9.1f ms   revision %s\n",
                        iteration, bundle_ms, digest_ms, Ms(start, after),
                        state.revision_id.substr(0, 16).c_str());
            parent = state.revision_id;
        }
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "exception: %s\n", exception.what());
        return 5;
    }
    return 0;
}

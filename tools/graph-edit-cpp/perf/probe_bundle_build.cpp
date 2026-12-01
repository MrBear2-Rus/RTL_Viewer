// What a publish spends building the bundle, before a byte is encoded or stored.
//
//   probe_bundle_build <work-directory> [iterations]
//
// Loads the frozen inputs a session keeps (source IR, semantic IR, netlist, graph, layout)
// and times BuildSessionBundle, which is the largest remaining segment of an edit and the
// only one never measured directly. The second and later iterations reuse the behaviour
// cache, which is what a session does.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "graph_edit/transaction.h"
#include "graph_edit/u2_graph_blocks.h"
#include "graph_edit/u2_session.h"

using namespace sigflow::graph_edit::u2;
using Clock = std::chrono::steady_clock;

static double Ms(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

static nlohmann::json Load(const std::filesystem::path& path, bool* ok) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        *ok = false;
        return nlohmann::json::object();
    }
    const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    try {
        *ok = true;
        return nlohmann::json::parse(text);
    } catch (const std::exception&) {
        *ok = false;
        return nlohmann::json::object();
    }
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: probe_bundle_build <work-directory> [iterations]\n");
        return 64;
    }
    const std::filesystem::path work = argv[1];
    const int iterations = argc > 2 ? std::atoi(argv[2]) : 3;

    const std::filesystem::path engine = work / "cpp-engine";
    nlohmann::json current;
    bool ok = false;
    current = Load(engine / "CURRENT.json", &ok);
    if (!ok) {
        std::fprintf(stderr, "no CURRENT.json under %s\n", engine.string().c_str());
        return 1;
    }
    const std::string generation = current.value("generation", std::string{});
    if (generation.empty()) {
        std::fprintf(stderr, "CURRENT.json names no generation\n");
        return 1;
    }
    const std::filesystem::path snapshot = engine / "snapshots" / generation;

    const auto load_start = Clock::now();
    const nlohmann::json source_ir = Load(snapshot / "source-ir.json", &ok);
    const nlohmann::json semantic_ir = Load(snapshot / "semantic-ir.json", &ok);
    const nlohmann::json netlist = Load(snapshot / "netlist.json", &ok);
    const nlohmann::json graph = Load(snapshot / "graph.json", &ok);
    if (!ok) {
        std::fprintf(stderr, "cannot load the recorded inputs under %s\n", snapshot.string().c_str());
        return 1;
    }
    std::printf("load inputs          %8.1f ms   (graph %.1f MB)\n", Ms(load_start, Clock::now()),
                static_cast<double>(graph.dump().size()) / (1024.0 * 1024.0));

    SessionIrInput input;
    input.work_directory = work.string();
    input.snapshot_id = current.value("snapshot_id", std::string{});
    input.config_digest = current.value("config_digest", std::string{});
    input.language = "verilog-2005";
    input.source_ir_ref = &source_ir;
    input.semantic_ir_ref = &semantic_ir;
    input.netlist_ref = &netlist;
    input.graph_ref = &graph;
    BehaviorCache behavior;
    input.behavior_cache = &behavior;
    RelationCache relation;
    input.relation_cache = &relation;
    nlohmann::json layout = nlohmann::json::object();

    // How much of the publish is the graph's own block work: split, then dump and hash every
    // block. This is what a touched-array-aware split would avoid for untouched arrays.
    {
        const auto split_start = Clock::now();
        const auto blocks = SplitGraphBlocks(graph);
        const auto split_stop = Clock::now();
        std::size_t bytes = 0;
        for (const auto& block : blocks) {
            const nlohmann::json document = GraphBlockDocument(block.key, block.value);
            const std::string text = CanonicalJson(document);
            bytes += text.size();
            (void)sigflow::graph_edit::Sha256Hex(text);
        }
        const auto encode_stop = Clock::now();
        std::printf("block split          %8.1f ms   (%zu blocks)\n", Ms(split_start, split_stop),
                    blocks.size());
        std::printf("block dump+hash      %8.1f ms   (%.1f MB)\n", Ms(split_stop, encode_stop),
                    static_cast<double>(bytes) / (1024.0 * 1024.0));
    }
    std::vector<double> times;
    // The reference build, then the same build with the two layers handed back: the pair is
    // measured in one process so the comparison does not depend on how busy the machine is.
    double reuse_time = 0.0;
    for (int index = 0; index < iterations; ++index) {
        LayeredIrBundle bundle;
        std::string error;
        const auto start = Clock::now();
        const bool built = BuildSessionBundle(input, &bundle, &error);
        const auto stop = Clock::now();
        if (!built) {
            std::fprintf(stderr, "bundle build failed: %s\n", error.c_str());
            return 1;
        }
        times.push_back(Ms(start, stop));
        if (index == 0) {
            // Second build in the same call: hand the two layers back.
            SessionIrInput carried = input;
            carried.reusable_source = bundle.Find(IrLayer::source);
            carried.reusable_elaborated = bundle.Find(IrLayer::elaborated);
            LayeredIrBundle again;
            std::string reuse_error;
            const auto reuse_start = Clock::now();
            if (!BuildSessionBundle(carried, &again, &reuse_error)) {
                std::fprintf(stderr, "carried build failed: %s\n", reuse_error.c_str());
                return 1;
            }
            reuse_time = Ms(reuse_start, Clock::now());
            std::printf("build carried        %8.1f ms   (source and elaborated handed back)\n",
                        reuse_time);
        }
        std::printf("build #%d             %8.1f ms   (%zu layers, behaviour %s, relation %s)\n",
                    index + 1, times.back(), bundle.layers.size(),
                    bundle.Find(IrLayer::synthesis) != nullptr ? "?" : "?",
                    relation.reused ? "reused" : "built");
    }
    if (times.size() > 1) {
        std::vector<double> tail(times.begin() + 1, times.end());
        std::sort(tail.begin(), tail.end());
        std::printf("warm median          %8.1f ms   (behaviour and relation cached)\n",
                    tail[tail.size() / 2]);
    }
    return 0;
}

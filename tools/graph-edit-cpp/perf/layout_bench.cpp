// Standalone harness for sigflow::graph_edit::ComputeLayout.
//
// It exists so the layout hot path can be measured and diffed without the GUI,
// the CLI or the Yosys frontend: it only needs a graph.json (the artifact the
// engine already writes to <work>/cpp-engine/snapshots/<generation>/graph.json).
//
//   layout_bench <graph.json> [--previous <layout.json>] [--repeat N]
//                [--dump <out.json>] [--quiet]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>

#include "graph_edit/layout.h"

namespace {
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

std::string ReadFile(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw std::runtime_error("cannot open " + path);
    std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return text;
}
}  // namespace

int main(int argc, char** argv) {
    std::string graph_path;
    std::string previous_path;
    std::string dump_path;
    int repeat = 1;
    bool quiet = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--previous" && i + 1 < argc) previous_path = argv[++i];
        else if (arg == "--dump" && i + 1 < argc) dump_path = argv[++i];
        else if (arg == "--repeat" && i + 1 < argc) repeat = std::atoi(argv[++i]);
        else if (arg == "--quiet") quiet = true;
        else if (graph_path.empty()) graph_path = arg;
        else { std::cerr << "unexpected argument: " << arg << "\n"; return 2; }
    }
    if (graph_path.empty() || repeat <= 0) {
        std::cerr << "usage: layout_bench <graph.json> [--previous <layout.json>] "
                     "[--repeat N] [--dump out.json] [--quiet]\n";
        return 2;
    }
    Json graph;
    Json previous = Json::object();
    try {
        graph = Json::parse(ReadFile(graph_path));
        if (!previous_path.empty()) previous = Json::parse(ReadFile(previous_path));
    } catch (const std::exception& exception) {
        std::cerr << "parse failed: " << exception.what() << "\n";
        return 3;
    }
    Json layout;
    double total = 0;
    double best = 1e300;
    double worst = 0;
    for (int i = 0; i < repeat; ++i) {
        const auto started = Clock::now();
        layout = sigflow::graph_edit::ComputeLayout(graph, previous);
        const double ms =
            std::chrono::duration<double, std::milli>(Clock::now() - started).count();
        total += ms;
        if (ms < best) best = ms;
        if (ms > worst) worst = ms;
        if (!quiet) std::cout << "run " << i << ": " << ms << " ms\n";
    }
    std::size_t nodes = 0;
    std::size_t edges = 0;
    std::size_t defs = 0;
    if (layout.contains("defs") && layout["defs"].is_object()) {
        for (const auto& [id, def] : layout["defs"].items()) {
            (void)id;
            ++defs;
            nodes += def.contains("nodes") && def["nodes"].is_object() ? def["nodes"].size() : 0;
            edges += def.contains("edges") && def["edges"].is_array() ? def["edges"].size() : 0;
        }
    }
    if (!dump_path.empty()) {
        std::ofstream stream(dump_path, std::ios::binary);
        if (!stream) { std::cerr << "cannot write " << dump_path << "\n"; return 4; }
        stream << layout.dump(1);
    }
    std::cout << "layout_bytes=" << layout.dump(1).size() << " defs=" << defs
              << " nodes=" << nodes << " edges=" << edges
              << " mean_ms=" << (total / repeat) << " best_ms=" << best
              << " worst_ms=" << worst << "\n";
    return 0;
}

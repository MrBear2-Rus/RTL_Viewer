// What the graph query helpers cost on a real graph.
//
//   graph_cost <graph.json> [repeat]
//
// GraphIssues runs inside BuildGraph, in every draft reset, in SessionState and
// (through GraphView) again in every state payload, so its cost is paid several
// times per open and per edit.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include "graph_edit/graph.h"

namespace {
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

double Ms(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: graph_cost <graph.json> [repeat]\n");
        return 2;
    }
    const int repeat = argc > 2 ? std::atoi(argv[2]) : 1;
    std::ifstream stream(argv[1], std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (text.empty()) {
        std::fprintf(stderr, "cannot read %s\n", argv[1]);
        return 3;
    }
    const Json graph = Json::parse(text);
    std::printf("graph bytes=%zu ports=%zu instances=%zu cells=%zu nets=%zu connections=%zu usesites=%zu\n",
                text.size(), graph["ports"].size(), graph["instances"].size(),
                graph["cells"].size(), graph["nets"].size(), graph["connections"].size(),
                graph.value("usesites", Json::array()).size());
    if (const char* dump = std::getenv("GRAPH_COST_DUMP")) {
        const Json issues = sigflow::graph_edit::GraphIssues(graph);
        const Json view = sigflow::graph_edit::GraphView(graph);
        std::ofstream out(dump, std::ios::binary);
        out << issues.dump(1) << "\n--VIEW--\n" << view.dump(1);
        std::printf("dumped issues=%zu view=%zu\n", issues.size(), view.size());
    }
    for (int iteration = 0; iteration < repeat; ++iteration) {
        auto start = Clock::now();
        const Json issues = sigflow::graph_edit::GraphIssues(graph);
        auto after = Clock::now();
        const double issues_ms = Ms(start, after);

        start = Clock::now();
        const Json view = sigflow::graph_edit::GraphView(graph);
        after = Clock::now();
        std::printf("run %d: issues %8.1f ms (%zu)   view %8.1f ms (%zu bytes)\n", iteration,
                    issues_ms, issues.size(), Ms(start, after), view.dump().size());
    }
    return 0;
}

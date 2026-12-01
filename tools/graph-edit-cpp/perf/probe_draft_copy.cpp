// What one draft copy costs: the thing an edit no longer pays.
//
//   probe_draft_copy <snapshot-dir> [iterations]
//
// Builds a draft from the recorded graph and times copying it versus moving it, so the
// saving from staging an edit by move is measured directly instead of through the noise
// of a whole-application latency run.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "graph_edit/draft.h"

using Clock = std::chrono::steady_clock;

static double Median(std::vector<double> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

static nlohmann::json Load(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return nlohmann::json::parse(text);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: probe_draft_copy <snapshot-dir> [iterations]\n");
        return 64;
    }
    const std::filesystem::path snapshot = argv[1];
    const int iterations = argc > 2 ? std::atoi(argv[2]) : 3;
    try {
        const nlohmann::json graph = Load(snapshot / "graph.json");
        sigflow::graph_edit::DraftModel draft;
        sigflow::graph_edit::InitDraft(&draft, graph);
        const double graph_mb = static_cast<double>(graph.dump().size()) / (1024.0 * 1024.0);
        std::printf("graph %.1f MB, %zu cells\n", graph_mb,
                    graph.value("cells", nlohmann::json::array()).size());

        std::vector<double> copies, moves;
        for (int i = 0; i < iterations; ++i) {
            const auto copy_start = Clock::now();
            sigflow::graph_edit::DraftModel copy = draft;
            const auto copy_stop = Clock::now();
            copies.push_back(std::chrono::duration<double, std::milli>(copy_stop - copy_start).count());

            sigflow::graph_edit::DraftModel spare = copy;
            const auto move_start = Clock::now();
            sigflow::graph_edit::DraftModel moved = std::move(spare);
            const auto move_stop = Clock::now();
            moves.push_back(std::chrono::duration<double, std::milli>(move_stop - move_start).count());
        }
        std::printf("copy a draft      %7.1f ms   (what an edit used to pay)\n", Median(copies));
        std::printf("move a draft      %7.3f ms   (what it pays now)\n", Median(moves));
        std::printf("saved             %7.1f ms\n", Median(copies) - Median(moves));
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "exception: %s\n", exception.what());
        return 3;
    }
    return 0;
}

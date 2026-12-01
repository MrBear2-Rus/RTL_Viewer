// What one edit spends on the graph before any publishing.
//
// Two costs sit in the edit path itself: the snapshot copy a publish keeps so the next edit
// has its "before" for free, and the restore hash recorded in the operation. Only the first
// is a candidate for removal, and only if undo/redo changes shape, so this prices both.
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

#include "graph_edit/transaction.h"
#include "nlohmann/json.hpp"

using Clock = std::chrono::steady_clock;

static double Ms(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: probe_edit_overhead <graph.json>\n");
        return 64;
    }
    std::ifstream stream(argv[1], std::ios::binary);
    if (!stream) {
        std::fprintf(stderr, "cannot open %s\n", argv[1]);
        return 1;
    }
    const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    const nlohmann::json graph = nlohmann::json::parse(text);
    std::printf("graph %.1f MB\n", static_cast<double>(text.size()) / (1024.0 * 1024.0));

    double copy_ms = 0.0;
    double dump_ms = 0.0;
    double hash_ms = 0.0;
    const int rounds = 3;
    for (int index = 0; index < rounds; ++index) {
        const auto copy_start = Clock::now();
        nlohmann::json before = graph;  // the snapshot the next edit reuses
        const auto copy_stop = Clock::now();
        const auto dump_start = Clock::now();
        const std::string dumped = before.dump();  // input of the restore hash
        const auto dump_stop = Clock::now();
        const std::string digest = sigflow::graph_edit::Sha256Hex(dumped);
        const auto hash_stop = Clock::now();
        copy_ms += Ms(copy_start, copy_stop);
        dump_ms += Ms(dump_start, dump_stop);
        hash_ms += Ms(dump_stop, hash_stop);
        if (digest.size() != 64) return 2;
    }
    std::printf("snapshot copy        %6.1f ms\n", copy_ms / rounds);
    std::printf("dump for the hash    %6.1f ms\n", dump_ms / rounds);
    std::printf("restore hash         %6.1f ms\n", hash_ms / rounds);
    std::printf("per edit total       %6.1f ms\n", (copy_ms + dump_ms + hash_ms) / rounds);
    return 0;
}

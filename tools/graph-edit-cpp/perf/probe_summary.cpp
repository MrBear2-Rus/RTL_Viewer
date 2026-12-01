// How much does the parent-revision read cost, and how much of it is the layer blobs?
//
//   probe_summary <work-directory> <revision-id> [iterations]
//
// It prints the median time of a full load (which fetches and verifies every layer blob)
// and of a manifest-only load (which verifies the manifest and fetches nothing), so the
// difference is exactly what lazy validation moved out of `open`.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "graph_edit/u2_layers.h"
#include "graph_edit/u2_store.h"

using namespace sigflow::graph_edit::u2;
using Clock = std::chrono::steady_clock;

static double Median(std::vector<double> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: probe_summary <work-directory> <revision-id> [iterations]\n");
        return 64;
    }
    const std::string work = argv[1];
    const std::string revision = argv[2];
    const int iterations = argc > 3 ? std::atoi(argv[3]) : 3;
    const std::string directory = work + "/cpp-engine/ir-revisions";

    FileBlobSink sink(directory);
    IrRevisionStore store(&sink);

    std::vector<double> full, summary, bundle_only;
    std::string error;
    for (int i = 0; i < iterations; ++i) {
        {
            IrRevision loaded;
            const auto start = Clock::now();
            const bool ok = store.Load(revision, nullptr, &loaded, &error);
            const auto stop = Clock::now();
            if (!ok) {
                std::fprintf(stderr, "full load failed: %s\n", error.c_str());
                return 1;
            }
            full.push_back(std::chrono::duration<double, std::milli>(stop - start).count());
        }
        {
            IrRevision loaded;
            const auto start = Clock::now();
            const bool ok = store.LoadSummary(revision, &loaded, &error);
            const auto stop = Clock::now();
            if (!ok) {
                std::fprintf(stderr, "summary load failed: %s\n", error.c_str());
                return 1;
            }
            summary.push_back(std::chrono::duration<double, std::milli>(stop - start).count());
        }
        {
            LayeredIrBundle bundle;
            const auto start = Clock::now();
            const bool ok = store.Load(revision, &bundle, nullptr, &error);
            const auto stop = Clock::now();
            if (!ok) {
                std::fprintf(stderr, "bundle load failed: %s\n", error.c_str());
                return 1;
            }
            bundle_only.push_back(std::chrono::duration<double, std::milli>(stop - start).count());
        }
    }
    const double full_ms = Median(full);
    const double summary_ms = Median(summary);
    std::printf("revision            %s\n", revision.c_str());
    std::printf("full load           %8.1f ms   (manifest + every layer blob)\n", full_ms);
    std::printf("manifest only       %8.1f ms   (what open now pays)\n", summary_ms);
    std::printf("saved               %8.1f ms   (%.0f%% of the full read)\n", full_ms - summary_ms,
                100.0 * (full_ms - summary_ms) / (full_ms > 0 ? full_ms : 1.0));
    std::printf("bundle load         %8.1f ms   (manifest + blobs decoded for callers)\n",
                Median(bundle_only));
    return 0;
}

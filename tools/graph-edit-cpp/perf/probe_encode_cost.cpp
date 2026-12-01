// What a publish spends on turning layer bodies into stored bytes.
//
//   probe_encode_cost <work-directory> <revision-id> [scratch-directory]
//
// A publish encodes each layer envelope (canonical text), hashes it, and writes the blobs
// that are not already stored. Block addressing only helps if that encode is the cost, so
// this measures it per layer: bytes, encode milliseconds and hash milliseconds. With a
// scratch directory it also measures the writes.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "graph_edit/u2_layers.h"
#include "graph_edit/u2_store.h"

using namespace sigflow::graph_edit;
using namespace sigflow::graph_edit::u2;
using Clock = std::chrono::steady_clock;

static double Ms(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: probe_encode_cost <work-directory> <revision-id> [scratch]\n");
        return 64;
    }
    const std::string work = argv[1];
    const std::string revision = argv[2];
    const std::string scratch = argc > 3 ? argv[3] : "";
    const std::string directory = work + "/cpp-engine/ir-revisions";

    FileBlobSink sink(directory);
    IrRevisionStore store(&sink);
    LayeredIrBundle bundle;
    std::string error;
    const auto load_start = Clock::now();
    if (!store.Load(revision, &bundle, nullptr, &error)) {
        std::fprintf(stderr, "load failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("load (bodies)        %8.1f ms\n", Ms(load_start, Clock::now()));

    std::printf("%-14s %10s %10s %10s\n", "layer", "KB", "encode ms", "hash ms");
    double total_encode = 0.0;
    double total_hash = 0.0;
    std::uintmax_t total_bytes = 0;
    std::vector<std::string> texts;
    std::vector<std::string> digests;
    for (const IrLayer layer : AllLayers()) {
        const LayerEnvelope* envelope = bundle.Find(layer);
        if (envelope == nullptr) continue;
        const auto encode_start = Clock::now();
        std::string text = EnvelopeBodyText(*envelope);
        const auto encode_stop = Clock::now();
        const std::string digest = DigestOfCanonicalJson(text);
        const auto hash_stop = Clock::now();
        total_encode += Ms(encode_start, encode_stop);
        total_hash += Ms(encode_stop, hash_stop);
        total_bytes += text.size();
        std::printf("%-14s %10.1f %10.1f %10.1f\n", LayerName(layer),
                    static_cast<double>(text.size()) / 1024.0, Ms(encode_start, encode_stop),
                    Ms(encode_stop, hash_stop));
        texts.push_back(std::move(text));
        digests.push_back(digest);
    }
    std::printf("%-14s %10.1f %10.1f %10.1f\n", "total",
                static_cast<double>(total_bytes) / 1024.0, total_encode, total_hash);

    if (!scratch.empty()) {
        std::filesystem::create_directories(scratch);
        FileBlobSink out(scratch);
        const auto write_start = Clock::now();
        std::uintmax_t written = 0;
        for (std::size_t index = 0; index < texts.size(); ++index) {
            if (!out.PutCanonical(digests[index], texts[index], &error)) {
                std::fprintf(stderr, "write failed: %s\n", error.c_str());
                return 1;
            }
            written += texts[index].size();
        }
        std::printf("write all blobs      %8.1f ms   (%.1f MB)\n", Ms(write_start, Clock::now()),
                    static_cast<double>(written) / (1024.0 * 1024.0));
    }
    return 0;
}

// Where the remaining publish time goes: JSON re-materialization, validation, or
// durable I/O.
//
//   publish_io <revision.json> <scratch-dir>
//
// Reads one stored revision and then times, in isolation:
//   * the durable write of a blob (canonical + digest check + write + read back)
//   * the read-back path for an already stored blob
//   * parsing the revision document
//   * ValidateRevision (decodes the bundle and re-derives every digest)
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_layers.h"
#include "graph_edit/u2_store.h"

namespace {
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

double Ms(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

std::string ReadAll(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return text;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: publish_io <revision.json> <scratch-dir>\n");
        return 2;
    }
    namespace u2 = sigflow::graph_edit::u2;
    const std::filesystem::path revision_path = argv[1];
    const std::string scratch = argv[2];
    try {
        const std::string text = ReadAll(revision_path);
        std::printf("revision bytes=%zu\n", text.size());

        auto start = Clock::now();
        Json document = Json::parse(text);
        auto after = Clock::now();
        std::printf("parse document        %9.1f ms\n", Ms(start, after));

        // A fresh directory: write the document under its own digest.
        const std::string fresh = (std::filesystem::path(scratch) / "fresh").string();
        std::filesystem::remove_all(fresh);
        u2::FileBlobSink fresh_sink(fresh);
        const std::string content_key = u2::DigestOfCanonicalJson(u2::CanonicalJson(document));
        start = Clock::now();
        std::string error;
        if (!fresh_sink.Put(content_key, document, &error)) {
            std::fprintf(stderr, "put failed: %s\n", error.c_str());
            return 3;
        }
        after = Clock::now();
        std::printf("put (backup + main)   %9.1f ms  (writes %.1f MB twice, reads back)\n",
                    Ms(start, after),
                    2.0 * static_cast<double>(text.size()) / (1024.0 * 1024.0));

        // The same blob again: the store verifies the stored bytes instead.
        start = Clock::now();
        if (!fresh_sink.Put(content_key, document, &error)) {
            std::fprintf(stderr, "re-put failed: %s\n", error.c_str());
            return 4;
        }
        after = Clock::now();
        std::printf("put idempotent        %9.1f ms  (reads back twice)\n", Ms(start, after));

        // Load: parse the stored bytes, re-digest them, validate the revision and
        // decode the bundle. This is what a reader (and a reopen) pays.
        u2::IrRevisionStore store(&fresh_sink);
        u2::IrRevision revision;
        u2::LayeredIrBundle bundle;
        start = Clock::now();
        if (!store.Load(content_key, &bundle, &revision, &error)) {
            std::fprintf(stderr, "load failed: %s\n", error.c_str());
            return 5;
        }
        after = Clock::now();
        std::printf("store.Load            %9.1f ms  (parse + digest + validate + bundle)\n",
                    Ms(start, after));

        start = Clock::now();
        if (!u2::ValidateRevision(revision, &error)) {
            std::fprintf(stderr, "validate failed: %s\n", error.c_str());
            return 6;
        }
        after = Clock::now();
        std::printf("ValidateRevision      %9.1f ms  (bundle decode + 6 digests)\n",
                    Ms(start, after));
        (void)revision;
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "exception: %s\n", exception.what());
        return 7;
    }
    return 0;
}

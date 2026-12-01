// What one publish's worth of JSON actually costs.
//
//   json_cost <revision.json> [repeat]
//
// Measures, on the real stored revision document, the operations a publish
// repeats: parse, dump, canonical dump, deep copy, SHA-256. Linking against the
// u2 library keeps the canonical encoder and the digest identical to the product.
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>

#include "graph_edit/u2_layers.h"

namespace {
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

double Ms(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

std::string ReadFile(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return text;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: json_cost <revision.json> [repeat]\n");
        return 2;
    }
    const int repeat = argc > 2 ? std::atoi(argv[2]) : 1;
    const std::string text = ReadFile(argv[1]);
    if (text.empty()) {
        std::fprintf(stderr, "cannot read %s\n", argv[1]);
        return 3;
    }
    std::printf("bytes=%zu\n", text.size());
    const Json document = Json::parse(text);
    for (int iteration = 0; iteration < repeat; ++iteration) {
        auto start = Clock::now();
        const Json parsed = Json::parse(text);
        auto after = Clock::now();
        std::printf("parse            %8.1f ms (%zu nodes)\n", Ms(start, after),
                    parsed.contains("bundle") ? parsed["bundle"].size() : 0);

        start = Clock::now();
        const std::string dumped = document.dump();
        after = Clock::now();
        std::printf("dump             %8.1f ms (%zu bytes)\n", Ms(start, after), dumped.size());

        start = Clock::now();
        const std::string canonical = sigflow::graph_edit::u2::CanonicalJson(document);
        after = Clock::now();
        std::printf("canonical        %8.1f ms (%zu bytes)\n", Ms(start, after), canonical.size());

        start = Clock::now();
        const std::string digest = sigflow::graph_edit::u2::DigestOfCanonicalJson(canonical);
        after = Clock::now();
        std::printf("sha256           %8.1f ms (%s)\n", Ms(start, after), digest.substr(0, 16).c_str());

        start = Clock::now();
        Json copy = document;
        after = Clock::now();
        std::printf("deep copy        %8.1f ms\n", Ms(start, after));

        start = Clock::now();
        const Json round_trip = canonical.empty() ? Json() : Json::parse(canonical);
        after = Clock::now();
        std::printf("parse canonical  %8.1f ms\n", Ms(start, after));
        (void)round_trip;
    }
    return 0;
}

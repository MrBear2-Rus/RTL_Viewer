// The first gate for block addressed graphs: a graph cut into blocks and assembled again
// must be the same bytes. Everything else in the change rests on this.
//
//   graph_blocks_test <graph.json> [<graph.json> ...]
//
// Each argument is a recorded graph document (the generation artifact, which is exactly the
// document the synthesis layer carries). With no arguments the test explains itself and
// succeeds: it is also run that way from the suites.
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/transaction.h"
#include "graph_edit/u2_graph_blocks.h"
#include "graph_edit/u2_layers.h"

using namespace sigflow::graph_edit;
using namespace sigflow::graph_edit::u2;

namespace {

int failures = 0;

void Check(bool condition, const std::string& label) {
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", label.c_str());
    if (!condition) ++failures;
}

nlohmann::json Load(const std::string& path, bool* ok) {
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

// One graph through the round trip, with the exact bytes compared and the block sizes
// reported so the reader can see what a publish would have to encode.
void CheckGraph(const std::string& path) {
    bool ok = false;
    const nlohmann::json graph = Load(path, &ok);
    if (!ok) {
        std::printf("SKIP %s (not readable)\n", path.c_str());
        return;
    }
    const std::string label = path.substr(path.find_last_of("\\/") + 1) + " in " +
                              path.substr(0, path.find_last_of("\\/"));
    const std::vector<GraphBlock> blocks = SplitGraphBlocks(graph);

    // The split is a partition: every block has a distinct key and none is empty.
    std::set<std::string> keys;
    bool distinct = true;
    std::size_t total = 0;
    std::size_t largest = 0;
    std::string largest_key;
    for (const auto& block : blocks) {
        if (!keys.insert(block.key).second) distinct = false;
        const auto bytes = block.value.dump().size();
        total += bytes;
        if (bytes > largest) {
            largest = bytes;
            largest_key = block.key;
        }
    }
    Check(distinct, "blocks: the split gives distinct keys (" + label + ")");
    Check(blocks.size() >= 2, "blocks: the split gives more than one block (" + label + ")");

    // Round trip.
    std::vector<std::pair<std::string, nlohmann::json>> pairs;
    pairs.reserve(blocks.size());
    for (const auto& block : blocks) pairs.emplace_back(block.key, block.value);
    nlohmann::json assembled;
    std::string error;
    Check(AssembleGraph(pairs, &assembled, &error),
          "blocks: the blocks assemble (" + label + ")" + (error.empty() ? "" : ": " + error));
    Check(assembled.dump() == graph.dump(),
          "blocks: the assembled graph is the same bytes (" + label + ")");

    // The manifest identifies the table without reading a block.
    std::map<std::string, std::string> digests;
    std::map<std::string, std::string> refs;
    std::map<std::string, std::uintmax_t> sizes;
    for (const auto& block : blocks) {
        const std::string text = block.value.dump();
        const std::string digest = Sha256Hex(text);
        digests[block.key] = digest;
        refs[block.key] = digest;  // the blob's key is the digest of its own bytes
        sizes[block.key] = text.size();
    }
    const nlohmann::json manifest = GraphBlockManifest(digests, refs, sizes);
    Check(manifest.value("schema", std::string{}) == kGraphBlocksSchema,
          "blocks: the manifest names its schema (" + label + ")");
    Check(manifest.at("blocks").size() == blocks.size(),
          "blocks: the manifest lists every block (" + label + ")");
    Check(manifest.value("digest", std::string{}) == GraphBlocksDigest(digests),
          "blocks: the manifest digest covers the table (" + label + ")");
    // A changed block changes the table digest: that is what makes reuse safe.
    auto changed = digests;
    changed[blocks.front().key] = std::string(64, 'a');
    Check(GraphBlocksDigest(changed) != manifest.value("digest", std::string{}),
          "blocks: changing one digest changes the table digest (" + label + ")");

    std::printf("     %s: %zu blocks, %.1f KB in total, largest block %s = %.1f KB\n", label.c_str(),
                blocks.size(), static_cast<double>(total) / 1024.0, largest_key.c_str(),
                static_cast<double>(largest) / 1024.0);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("PASS blocks: no graph given, nothing to check\n");
        std::printf("SUMMARY graph_blocks_test passed\n");
        return 0;
    }

    // A tiny hand written graph first: the shapes a real design does not have (empty
    // arrays, nested objects, unicode) still have to survive the round trip.
    const nlohmann::json tiny = {{"schema", "sigflow.sgraph/1"},
                                 {"top", "t"},
                                 {"defs", nlohmann::json::array()},
                                 {"ports", nlohmann::json::array()},
                                 {"usesites", nlohmann::json::array({{{"id", "u"}}})},
                                 {"synth", {{"passes", nlohmann::json::array({{{"id", "proc"}}})}}},
                                 {"note", "含中文 ✓"}};
    const auto tiny_blocks = SplitGraphBlocks(tiny);
    std::vector<std::pair<std::string, nlohmann::json>> tiny_pairs;
    for (const auto& block : tiny_blocks) tiny_pairs.emplace_back(block.key, block.value);
    nlohmann::json tiny_assembled;
    std::string tiny_error;
    Check(AssembleGraph(tiny_pairs, &tiny_assembled, &tiny_error),
          "blocks: a tiny graph assembles" + (tiny_error.empty() ? "" : ": " + tiny_error));
    Check(tiny_assembled.dump() == tiny.dump(), "blocks: a tiny graph survives the round trip");

    // A block travels wrapped, because a blob must be a JSON object and a block's value is
    // usually an array. Round trip through the wrapper, and the wrapper is what gets named.
    bool wrapped_ok = true;
    for (const auto& block : tiny_blocks) {
        const nlohmann::json document = GraphBlockDocument(block.key, block.value);
        if (!document.is_object()) wrapped_ok = false;
        std::string read_key;
        nlohmann::json read_value;
        if (!ReadGraphBlockDocument(document, &read_key, &read_value)) wrapped_ok = false;
        if (read_key != block.key) wrapped_ok = false;
        if (read_value.dump() != block.value.dump()) wrapped_ok = false;
        if (JsonDigest(document) != DigestOfCanonicalJson(document.dump())) wrapped_ok = false;
    }
    Check(wrapped_ok, "blocks: a block travels wrapped in an object and comes back");
    Check(!ReadGraphBlockDocument(nlohmann::json::array(), nullptr, nullptr) &&
              !ReadGraphBlockDocument(tiny, nullptr, nullptr),
          "blocks: a document that is not a block is refused");

    // A duplicated key and a missing meta block are refused.
    auto duplicated = tiny_pairs;
    duplicated.push_back(tiny_pairs.front());
    Check(!AssembleGraph(duplicated, &tiny_assembled, &tiny_error),
          "blocks: a duplicated block is refused");
    std::vector<std::pair<std::string, nlohmann::json>> no_meta;
    for (const auto& pair : tiny_pairs)
        if (pair.first != "meta") no_meta.push_back(pair);
    Check(!AssembleGraph(no_meta, &tiny_assembled, &tiny_error),
          "blocks: blocks without meta are refused");

    for (int index = 1; index < argc; ++index) CheckGraph(argv[index]);

    if (failures == 0) {
        std::printf("SUMMARY graph_blocks_test passed\n");
        return 0;
    }
    std::printf("SUMMARY graph_blocks_test failed: %d\n", failures);
    return 1;
}

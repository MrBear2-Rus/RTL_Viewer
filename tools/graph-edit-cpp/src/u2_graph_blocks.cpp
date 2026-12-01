#include "graph_edit/u2_graph_blocks.h"

#include <set>
#include <utility>

#include "graph_edit/transaction.h"

namespace sigflow::graph_edit::u2 {

std::vector<GraphBlock> SplitGraphBlocks(const nlohmann::json& graph) {
    std::vector<GraphBlock> blocks;
    nlohmann::json meta = nlohmann::json::object();
    if (!graph.is_object()) {
        // A graph that is not an object is still carried exactly: it becomes the meta block.
        return {{"meta", graph}};
    }
    // `nlohmann::json` keeps object keys sorted, so this walk is deterministic: the same
    // document always yields the same block list in the same order.
    for (const auto& item : graph.items()) {
        if (item.value().is_array()) {
            blocks.push_back({"array:" + item.key(), item.value()});
        } else {
            meta[item.key()] = item.value();
        }
    }
    blocks.push_back({"meta", std::move(meta)});
    return blocks;
}

bool AssembleGraph(const std::vector<std::pair<std::string, nlohmann::json>>& blocks,
                   nlohmann::json* graph, std::string* error) {
    if (graph == nullptr) {
        if (error) *error = "no graph output";
        return false;
    }
    nlohmann::json assembled = nlohmann::json::object();
    std::set<std::string> seen;
    bool saw_meta = false;
    for (const auto& [key, value] : blocks) {
        if (key.empty()) {
            if (error) *error = "a graph block has no key";
            return false;
        }
        if (!seen.insert(key).second) {
            if (error) *error = "graph block '" + key + "' appears twice";
            return false;
        }
        if (key == "meta") {
            if (!value.is_object()) {
                if (error) *error = "the meta block must be an object";
                return false;
            }
            for (const auto& item : value.items()) assembled[item.key()] = item.value();
            saw_meta = true;
            continue;
        }
        constexpr const char* kPrefix = "array:";
        const std::string prefix = kPrefix;
        if (key.rfind(prefix, 0) != 0) {
            if (error) *error = "graph block '" + key + "' has an unknown key";
            return false;
        }
        if (!value.is_array()) {
            if (error) *error = "graph block '" + key + "' is not an array";
            return false;
        }
        assembled[key.substr(prefix.size())] = value;
    }
    if (!saw_meta) {
        if (error) *error = "the graph blocks carry no meta block";
        return false;
    }
    *graph = std::move(assembled);
    if (error) error->clear();
    return true;
}

std::string GraphBlocksDigest(const std::map<std::string, std::string>& digests) {
    nlohmann::json table = nlohmann::json::array();
    for (const auto& [key, digest] : digests) {
        table.push_back({{"key", key}, {"digest", digest}});
    }
    return Sha256Hex(table.dump());
}

nlohmann::json GraphBlockDocument(const std::string& key, const nlohmann::json& value) {
    return {{"schema", kGraphBlockSchema}, {"key", key}, {"value", value}};
}

bool ReadGraphBlockDocument(const nlohmann::json& document, std::string* key,
                            nlohmann::json* value) {
    if (!document.is_object()) return false;
    if (document.value("schema", std::string{}) != kGraphBlockSchema) return false;
    const std::string block_key = document.value("key", std::string{});
    if (block_key.empty()) return false;
    const auto found = document.find("value");
    if (found == document.end()) return false;
    if (key != nullptr) *key = block_key;
    if (value != nullptr) *value = *found;
    return true;
}

nlohmann::json GraphBlockManifest(const std::map<std::string, std::string>& digests,
                                  const std::map<std::string, std::string>& refs,
                                  const std::map<std::string, std::uintmax_t>& sizes) {
    nlohmann::json blocks = nlohmann::json::array();
    for (const auto& [key, digest] : digests) {
        const auto ref = refs.find(key);
        const auto size = sizes.find(key);
        blocks.push_back({{"key", key},
                          {"digest", digest},
                          {"ref", ref == refs.end() ? std::string{} : ref->second},
                          {"bytes", size == sizes.end() ? std::uintmax_t{0} : size->second}});
    }
    return {{"schema", kGraphBlocksSchema},
            {"count", blocks.size()},
            {"digest", GraphBlocksDigest(digests)},
            {"blocks", std::move(blocks)}};
}

}  // namespace sigflow::graph_edit::u2

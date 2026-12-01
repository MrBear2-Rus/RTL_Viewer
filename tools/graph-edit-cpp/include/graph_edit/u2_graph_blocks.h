// A graph, cut into content addressed blocks.
//
// The graph document is where an edit's cost lives: 10.3 MB on a real design, and one
// port-width edit changes exactly one element of one array (measured: 0.6 KB of 11.4 MB).
// Cutting it by top-level array means a publish only has to encode the blocks that moved.
//
// This header is the whole contract: the split is a partition of the graph's top-level
// keys, and assembling the blocks must reproduce the graph byte for byte.
#ifndef GRAPH_EDIT_U2_GRAPH_BLOCKS_H
#define GRAPH_EDIT_U2_GRAPH_BLOCKS_H

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit::u2 {

inline constexpr const char* kGraphBlocksSchema = "sigflow.ir.graph-blocks/1";

struct GraphBlock {
    // One top-level array (`array:<key>`) or the scalars and objects together (`meta`).
    std::string key;
    nlohmann::json value;
};

// A partition of the graph's top-level keys: every array gets its own block, everything
// else goes into one `meta` block. Iteration is over sorted keys, so the same graph always
// splits into the same blocks in the same order.
std::vector<GraphBlock> SplitGraphBlocks(const nlohmann::json& graph);

// The graph those blocks describe. Throws nothing: a missing or duplicated block key is
// reported through `error`.
bool AssembleGraph(const std::vector<std::pair<std::string, nlohmann::json>>& blocks,
                   nlohmann::json* graph, std::string* error);

// The digest that identifies the block table itself: a sorted (key, digest) list. A
// manifest can therefore be checked without reading any block, the same way a revision
// manifest is checked without reading its layers.
std::string GraphBlocksDigest(const std::map<std::string, std::string>& digests);

// A blob must be a JSON object (the sink refuses anything else), while a block's value is
// usually an array. A block therefore travels wrapped:
//
//   {"schema":"sigflow.ir.graph-block/1","key":"array:usesites","value":[...]}
//
// and its identity is the digest of that wrapper: the bytes that are stored are the bytes
// that are named, which is the rule the rest of the store already follows.
inline constexpr const char* kGraphBlockSchema = "sigflow.ir.graph-block/1";

nlohmann::json GraphBlockDocument(const std::string& key, const nlohmann::json& value);

// The block's key and value from the stored document, or false when it is not a block.
bool ReadGraphBlockDocument(const nlohmann::json& document, std::string* key,
                            nlohmann::json* value);

// The manifest a publish stores in place of the inline graph.
nlohmann::json GraphBlockManifest(const std::map<std::string, std::string>& digests,
                                  const std::map<std::string, std::string>& refs,
                                  const std::map<std::string, std::uintmax_t>& sizes);

}  // namespace sigflow::graph_edit::u2

#endif  // GRAPH_EDIT_U2_GRAPH_BLOCKS_H

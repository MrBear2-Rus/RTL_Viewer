#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U4.3: bit-level relations.
//
// A bus is not "a net": it has a direction, an offset and a width, and an edit can
// touch one bit, a slice, a whole net or every loader of it.  This module is the
// arithmetic and the scope rules, so a mapping is computed rather than assumed:
//
//   * ascending (`[0:7]`) and descending (`[7:0]`) ranges both map bit-for-bit;
//   * a non-zero offset keeps its offset (no silent re-basing to zero);
//   * a width mismatch is reported as truncation or extension with the padding the
//     extension needs (`zero`/`sign`), never silently padded;
//   * a concatenation keeps its declared order (left-most is the most significant);
//   * a repeated signal and a constant bit are recorded as such;
//   * an alias is two names over the same bits, and a whole-net replacement touches
//     every use-site while a single-branch replacement touches one.
using Json = nlohmann::json;

inline constexpr const char* kBitSchema = "sigflow.ir/bit-relation/1";

// One range over a net: `net` names the net, `msb`/`lsb` the declared bounds and
// `ascending` the declaration direction.
struct BitRange {
    std::string net;
    int msb = 0;
    int lsb = 0;
    bool ascending = false;

    int Width() const;
    // The k-th bit of the range in declaration order (0 = left-most).
    int BitAt(int index) const;
};

Json RangeToJson(const BitRange& range);

// Maps `source` onto `dest`, preserving offsets and reporting what had to change.
// `padding` is "zero", "sign" or "" (no extension needed).
Json MapBits(const BitRange& source, const BitRange& dest,
             const std::string& padding = "zero");

// Concatenates ranges left-to-right; the first entry is the most significant.
Json Concatenate(const std::vector<BitRange>& parts);

// Repeats one range `count` times (a replicated signal).
Json Repeat(const BitRange& range, int count);

// A constant bit as a mapping entry (`value` is "0", "1", "x" or "z").
Json ConstantBit(const std::string& net, int bit, const std::string& value);

// Aliases: net pairs that carry exactly the same bit set in one definition.
Json Aliases(const Json& graph, const std::string& definition);

// How many loaders a net has inside one definition.
Json Fanout(const Json& graph, const std::string& definition, const std::string& net);

// The use-sites a replacement would touch.  `mode` is "whole-net" (every loader) or
// "single-branch" (one owner/pin only, which then has to be named).
Json ReplacementScope(const Json& graph, const std::string& definition,
                      const std::string& net, const std::string& mode,
                      const std::string& owner = "", const std::string& pin = "");

}  // namespace sigflow::graph_edit

#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U7.2: local patches to source text.
//
// A local patch changes one span and **proves** that every byte outside that span is
// untouched.  The audit is the point: "we only replaced the operator" is a claim, and this
// module turns it into a comparison of the two texts around the edited range.
//
// The patcher knows the encodings and line endings the task book names: UTF-8 (validated),
// CRLF (preserved - a patch never introduces a lone LF into a CRLF file), and escaped
// identifiers (a `\name ` is skipped as one token, so a naive search cannot split it).
using Json = nlohmann::json;

inline constexpr const char* kLocalPatchSchema = "sigflow.ir/local-patch/1";

// The line endings of a text and whether they are consistent.
Json TextFacts(const std::string& text);

// Applies one span replacement and reports the byte audit.
// Refusals: `patch.bad_span`, `patch.out_of_range`, `patch.invalid_utf8`,
// `patch.line_ending_changed`.
Json ApplySpanPatch(const std::string& before, std::size_t start, std::size_t end,
                    const std::string& replacement);

// A patch described by intent rather than by offsets:
//   {"kind": "operator"|"constant"|"connection"|"slice"|"parameter",
//    "module": ..., "target": ..., "from"/"to": ...}
// The locator finds the span, then `ApplySpanPatch` changes exactly it.
// Refusals: `patch.target_not_found`, `patch.not_unique`, plus everything above.
Json PatchLocal(const std::string& text, const Json& patch);

// Where a port binding sits, for a named (`.p(sig)`) or a positional (`(sig)`) binding.
// Refusals: `patch.instance_not_found`, `patch.port_not_found`.
Json LocateBinding(const std::string& text, const std::string& module,
                   const std::string& instance, const std::string& port,
                   int position = -1);

}  // namespace sigflow::graph_edit

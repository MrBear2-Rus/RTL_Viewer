#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U5.11: extracting a selection into a reusable component.
//
// The boundary comes from the optimized graph (u2_fragment), and this layer turns it
// into the *preview document* the library accepts: ports, nets, objects, a loop check
// and the diagnostics that explain every concession.  Three rules make it honest:
//   * `mode` says whether the template freezes the current configuration or references
//     the original definition - the two are not the same promise;
//   * a selection that cannot be extracted is still a **document**, with `status:
//     "refused"` and its refusal - never an empty success;
//   * a combinational loop inside the selection is reported in `loop_check` and
//     refuses the extraction, because copying it would copy an invalid design.
using Json = nlohmann::json;

inline constexpr const char* kExtractSchema = "sigflow.ir/fragment/1";

// "frozen-config" or "reference-definition".
Json ExtractionModes();
bool IsExtractionMode(const std::string& mode);

// The preview document.  Never throws; a refusal is `status: "refused"`.
Json PreviewExtraction(const Json& graph, const std::string& definition,
                       const std::vector<std::string>& selection,
                       const std::string& mode, const std::string& name = "");

// Saves a preview as a library template entry (u2_template), or refuses it.
Json SaveExtraction(const Json& preview, const std::string& name, int version = 1);

// The combinational cycles that reach into `selection` inside one definition.
Json CombinationalLoops(const Json& graph, const std::string& definition,
                        const std::vector<std::string>& selection);

}  // namespace sigflow::graph_edit

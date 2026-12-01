#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Provenance classification and metrics for the C++ path (the engine-independent
// core of sg_provenance.py).
//
// The product only *claims* a transformation for the pass families it actually
// instruments; everything else is reported as `unknown` with a reason.  This module
// is that table plus the document metrics, so the C++ path cannot quietly promote a
// guess into an event.
using Json = nlohmann::json;

struct PassSupport {
    std::string family;
    std::string support;    // instrumented | unsupported | unknown
    std::string event;      // lowered | merged | eliminate | rewritten | unknown
    std::string note;
};

// The first identifier of a pass command ("opt_clean -purge" -> "opt_clean").
std::string PassFamily(const std::string& command);

// The declared support state for one frozen pass command.
PassSupport ClassifyPass(const std::string& command);

// The pass families the product instruments (sorted).
Json InstrumentedPassFamilies();

// Document metrics over provenance objects: counts by kind and grade, plus the span
// coverage and single-site ratios the report quotes.
Json ProvenanceMetrics(const Json& objects);

}  // namespace sigflow::graph_edit

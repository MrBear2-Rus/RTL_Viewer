#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U9.7: performance records.
//
// A performance claim is worth exactly as much as its sample.  So this module reports
// **quantiles and a sample count**, never the best run: "the fastest sample was 3 ms" is a
// statement about one run, not about the editor.
//
// Three rules are enforced rather than described:
//   * a summary below the minimum sample count is `insufficient_evidence` and carries **no**
//     verdict;
//   * a budget verdict is `met` only when the p95 (not the mean, not the best) is within it;
//   * a speedup claim needs enough samples on **both** sides, otherwise it is refused.
using Json = nlohmann::json;

inline constexpr const char* kPerfSchema = "sigflow.ir/performance/1";

// The stages that are measured, in the order a keystroke passes through them.
Json PerfStages();

// Appends a sample to a stage record: {"stage": {"samples": [...], "rss_peak_kb": n}}
// Refusals: `perf.unknown_stage`, `perf.bad_sample`.
Json RecordSample(const Json& record, const std::string& stage, double milliseconds,
                  int rss_kb = 0);

// p50/p95/min/max/mean plus the sample count, and the peak RSS (a maximum, not an average).
// Refusals: `perf.unknown_stage`.
Json SummariseStage(const Json& record, const std::string& stage,
                    int min_samples = 20);

// Freezes a budget per scale from a baseline report.
// Refusals: `perf.insufficient_evidence`, `perf.bad_budget`.
Json FreezeBudget(const Json& baseline, const Json& scales);

// Compares a report against a frozen budget.
// Refusals: `perf.insufficient_evidence`, `perf.bad_budget`.
Json CheckBudget(const Json& report, const Json& budget);

// Whether a speedup can be claimed between two reports - and it cannot from too few samples.
// Refusals: `perf.insufficient_evidence`, `perf.bad_budget`.
Json ClaimSpeedup(const Json& before, const Json& after, int min_samples = 20);

}  // namespace sigflow::graph_edit

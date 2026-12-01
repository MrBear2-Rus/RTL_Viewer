#include "graph_edit/u9_perf.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kPerfSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

const std::set<std::string>& StageNames() {
    static const std::set<std::string> stages = {
        "interaction", "parse", "elaborate", "synth", "provenance", "candidate",
        "proof", "commit"};
    return stages;
}

const Json* StageOf(const Json& record, const std::string& stage) {
    if (!record.is_object()) return nullptr;
    const auto found = record.find(stage);
    if (found == record.end() || !found->is_object()) return nullptr;
    return &*found;
}

std::vector<double> SamplesOf(const Json& stage) {
    std::vector<double> samples;
    for (const auto& item : stage.value("samples", Json::array())) {
        if (item.is_number()) samples.push_back(item.get<double>());
    }
    std::sort(samples.begin(), samples.end());
    return samples;
}

// Nearest-rank percentile: the value at ceil(p * n) - 1.  Documented because a percentile
// without its rule is not reproducible.
double Percentile(const std::vector<double>& sorted, double fraction) {
    if (sorted.empty()) return 0.0;
    const std::size_t rank =
        static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(sorted.size())));
    const std::size_t index = rank == 0 ? 0 : std::min(rank - 1, sorted.size() - 1);
    return sorted[index];
}

}  // namespace

Json PerfStages() {
    Json stages = Json::array();
    for (const auto& name : StageNames()) stages.push_back(name);
    return {{"schema", kPerfSchema},
            {"ok", true},
            {"stages", stages},
            {"counts", {{"stages", stages.size()}}},
            {"note", "a keystroke passes through these in order; the interactive stages "
                     "(interaction, candidate) are what a user feels, the rest explain it"}};
}

Json RecordSample(const Json& record, const std::string& stage, double milliseconds,
                  int rss_kb) {
    if (!StageNames().count(stage)) {
        return Refusal("perf.unknown_stage", "'" + stage + "' is not a measured stage");
    }
    if (!(milliseconds >= 0.0)) {
        return Refusal("perf.bad_sample", "a sample cannot be negative or NaN");
    }
    Json next = record.is_object() ? record : Json::object();
    if (!next.contains(stage) || !next[stage].is_object()) {
        next[stage] = {{"samples", Json::array()}, {"rss_peak_kb", 0}};
    }
    next[stage]["samples"].push_back(milliseconds);
    // Peak RSS is a maximum: a plateau is information, but the worst run is the bound.
    const int current = next[stage].value("rss_peak_kb", 0);
    if (rss_kb > current) next[stage]["rss_peak_kb"] = rss_kb;
    next["ok"] = true;
    return next;
}

Json SummariseStage(const Json& record, const std::string& stage, int min_samples) {
    if (!StageNames().count(stage)) {
        return Refusal("perf.unknown_stage", "'" + stage + "' is not a measured stage");
    }
    const Json* data = StageOf(record, stage);
    if (data == nullptr) {
        return {{"schema", kPerfSchema},
                {"ok", true},
                {"stage", stage},
                {"samples", 0},
                {"verdict", "insufficient_evidence"},
                {"note", "there is no sample for this stage yet"}};
    }
    const std::vector<double> sorted = SamplesOf(*data);
    const int count = static_cast<int>(sorted.size());
    if (count < min_samples) {
        return {{"schema", kPerfSchema},
                {"ok", true},
                {"stage", stage},
                {"samples", count},
                {"required_samples", min_samples},
                {"verdict", "insufficient_evidence"},
                {"note", "fewer than " + std::to_string(min_samples) +
                             " samples: the run cannot support a performance claim, and the "
                             "best sample is not a summary"}};
    }
    double sum = 0.0;
    for (const double value : sorted) sum += value;
    return {{"schema", kPerfSchema},
            {"ok", true},
            {"stage", stage},
            {"samples", count},
            {"p50_ms", Percentile(sorted, 0.50)},
            {"p95_ms", Percentile(sorted, 0.95)},
            {"min_ms", sorted.front()},
            {"max_ms", sorted.back()},
            {"mean_ms", sum / static_cast<double>(count)},
            {"rss_peak_kb", data->value("rss_peak_kb", 0)},
            {"percentile_rule", "nearest-rank: value at ceil(p*n)-1 in sorted order"},
            {"verdict", "measured"},
            {"note", "the summary is p50/p95 with the sample count; the minimum is reported "
                     "for information and is never used as the result"}};
}

Json FreezeBudget(const Json& baseline, const Json& scales) {
    if (!baseline.is_object() || !scales.is_object()) {
        return Refusal("perf.bad_budget", "the baseline and the scales must be objects");
    }
    Json frozen = Json::object();
    int insufficient = 0;
    for (const auto& item : baseline.items()) {
        const std::string stage = item.key();
        if (!StageNames().count(stage)) continue;
        const Json summary = SummariseStage(baseline, stage);
        if (summary.value("verdict", "") != "measured") {
            ++insufficient;
            frozen[stage] = {{"budget_p95_ms", 0.0},
                             {"verdict", "insufficient_evidence"},
                             {"samples", summary.value("samples", 0)}};
            continue;
        }
        // The budget is the measured p95 with a margin, per scale.  Freezing the p95 rather
        // than the mean means half the interactive runs are expected to be slower than it.
        const double p95 = summary.value("p95_ms", 0.0);
        frozen[stage] = {{"budget_p95_ms", p95 * 1.10},
                         {"baseline_p95_ms", p95},
                         {"samples", summary.value("samples", 0)},
                         {"verdict", "frozen"}};
    }
    return {{"schema", kPerfSchema},
            {"ok", insufficient == 0},
            {"budget", frozen},
            {"scales", scales},
            {"counts", {{"stages", frozen.size()}, {"insufficient", insufficient}}},
            {"note", "the budget is the baseline p95 plus a 10% margin; a stage without "
                     "enough samples freezes nothing, because a budget from two runs is a "
                     "guess"}};
}

Json CheckBudget(const Json& report, const Json& budget) {
    if (!report.is_object() || !budget.is_object()) {
        return Refusal("perf.bad_budget", "the report and the budget must be objects");
    }
    const Json frozen = budget.value("budget", budget);
    Json stages = Json::array();
    int met = 0;
    int missed = 0;
    int insufficient = 0;
    for (const auto& item : frozen.items()) {
        const std::string stage = item.key();
        if (!item.value().is_object()) continue;
        const Json summary = SummariseStage(report, stage);
        if (summary.value("verdict", "") != "measured") {
            ++insufficient;
            stages.push_back({{"stage", stage}, {"verdict", "insufficient_evidence"}});
            continue;
        }
        const double p95 = summary.value("p95_ms", 0.0);
        const double allowed = item.value().value("budget_p95_ms", 0.0);
        const bool ok = allowed > 0.0 && p95 <= allowed;
        if (ok) ++met;
        else ++missed;
        stages.push_back({{"stage", stage},
                          {"p95_ms", p95},
                          {"budget_p95_ms", allowed},
                          {"verdict", ok ? "met" : "missed"}});
    }
    const bool all_met = missed == 0 && insufficient == 0;
    return {{"schema", kPerfSchema},
            {"ok", all_met},
            {"stages", stages},
            {"counts", {{"met", met}, {"missed", missed},
                        {"insufficient", insufficient}}},
            {"verdict", all_met ? "within_budget"
                                : insufficient > 0 ? "insufficient_evidence" : "over_budget"},
            {"note", all_met ? "every stage's p95 is within its frozen budget"
                             : "at least one stage is over budget, or lacks the samples to "
                               "say; both are reported by name"}};
}

Json ClaimSpeedup(const Json& before, const Json& after, int min_samples) {
    if (!before.is_object() || !after.is_object()) {
        return Refusal("perf.bad_budget", "both reports must be objects");
    }
    Json stages = Json::array();
    int claimed = 0;
    int refused = 0;
    int skipped = 0;
    for (const auto& stage : StageNames()) {
        const Json old_summary = SummariseStage(before, stage, min_samples);
        const Json new_summary = SummariseStage(after, stage, min_samples);
        const int old_samples = old_summary.value("samples", 0);
        const int new_samples = new_summary.value("samples", 0);
        // A stage nobody measured is *not measured*, which is different from a stage that
        // was measured too few times.  The second is a gap in the evidence, the first is
        // simply outside the scope of this comparison.
        if (old_samples == 0 && new_samples == 0) {
            ++skipped;
            stages.push_back({{"stage", stage}, {"verdict", "not_measured"}});
            continue;
        }
        if (old_summary.value("verdict", "") != "measured" ||
            new_summary.value("verdict", "") != "measured") {
            ++refused;
            stages.push_back({{"stage", stage},
                              {"verdict", "insufficient_evidence"},
                              {"before_samples", old_samples},
                              {"after_samples", new_samples}});
            continue;
        }
        const double old_p50 = old_summary.value("p50_ms", 0.0);
        const double new_p50 = new_summary.value("p50_ms", 0.0);
        const bool faster = new_p50 < old_p50 && old_p50 > 0.0;
        if (faster) ++claimed;
        stages.push_back({{"stage", stage},
                          {"before_p50_ms", old_p50},
                          {"after_p50_ms", new_p50},
                          {"change", old_p50 > 0.0 ? (new_p50 - old_p50) / old_p50 : 0.0},
                          {"verdict", faster ? "faster" : "not_faster"}});
    }
    return {{"schema", kPerfSchema},
            {"ok", true},
            {"stages", stages},
            {"counts", {{"faster", claimed},
                        {"not_faster", stages.size() - claimed - refused - skipped},
                        {"insufficient", refused},
                        {"not_measured", skipped}}},
            {"claimed_speedup", claimed > 0 && refused == 0},
            {"note", refused > 0
                         ? std::to_string(refused) +
                               " stage(s) do not have enough samples on both sides, so no "
                               "speedup is claimed for them - the best sample is not "
                               "evidence"
                         : "the comparison is on p50 with enough samples on both sides"}};
}

}  // namespace sigflow::graph_edit

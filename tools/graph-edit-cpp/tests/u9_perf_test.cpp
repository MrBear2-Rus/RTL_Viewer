// U9.7: performance records.  p50/p95 with a sample count, never the best run; a budget needs
// enough samples to freeze, and a speedup cannot be claimed from two runs.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u9_perf.h"

using sigflow::graph_edit::CheckBudget;
using sigflow::graph_edit::ClaimSpeedup;
using sigflow::graph_edit::FreezeBudget;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::PerfStages;
using sigflow::graph_edit::RecordSample;
using sigflow::graph_edit::SummariseStage;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

// A record with `count` samples for a stage: 1, 2, ... count milliseconds.
Json Record(const std::string& stage, int count, double scale = 1.0) {
    Json record = Json::object();
    for (int index = 1; index <= count; ++index) {
        record = RecordSample(record, stage, static_cast<double>(index) * scale,
                              10 * index);
    }
    return record;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the stages are named in the order a keystroke passes through them.
        {
            const Json stages = PerfStages();
            Check(stages.value("ok", false), "u9.7/perf: the stages are listed",
                  stages.dump().substr(0, 160));
            Check(stages["counts"].value("stages", 0) == 8,
                  "u9.7/perf: eight stages are measured",
                  stages["counts"].dump());
            bool interaction_first = false;
            bool commit_last = false;
            for (const auto& item : stages["stages"]) {
                const std::string name = item.get<std::string>();
                if (name == "interaction") interaction_first = true;
                if (name == "commit") commit_last = true;
            }
            Check(interaction_first && commit_last,
                  "u9.7/perf: the interactive and commit stages are both there");
        }
        // (b) too few samples means no verdict, not a number that looks like one.
        {
            const Json record = Record("synth", 5);
            const Json summary = SummariseStage(record, "synth");
            Check(summary.value("verdict", "") == "insufficient_evidence",
                  "u9.7/perf: five samples are not evidence",
                  summary.dump().substr(0, 200));
            Check(!summary.contains("p95_ms"),
                  "u9.7/perf: no p95 is reported for an unmeasured stage");
            Check(summary.value("samples", 0) == 5, "u9.7/perf: the count is still reported");
        }
        // (c) with enough samples the summary is p50/p95, and the minimum is not the answer.
        {
            const Json record = Record("synth", 100);
            const Json summary = SummariseStage(record, "synth");
            Check(summary.value("verdict", "") == "measured",
                  "u9.7/perf: a hundred samples are evidence",
                  summary.dump().substr(0, 200));
            Check(summary.value("samples", 0) == 100, "u9.7/perf: the count is reported");
            Check(summary.value("p50_ms", 0.0) > 0.0 && summary.value("p95_ms", 0.0) > 0.0,
                  "u9.7/perf: both quantiles are reported",
                  summary.dump().substr(0, 240));
            Check(summary.value("p95_ms", 0.0) > summary.value("p50_ms", 0.0),
                  "u9.7/perf: p95 is above p50");
            Check(summary.value("min_ms", 0.0) < summary.value("p50_ms", 0.0),
                  "u9.7/perf: the minimum is reported separately, below the median");
            Check(summary.value("percentile_rule", "").find("nearest-rank") !=
                      std::string::npos,
                  "u9.7/perf: the percentile rule is stated so it can be reproduced");
            Check(summary.value("rss_peak_kb", 0) == 1000,
                  "u9.7/perf: peak RSS is the maximum, not the average",
                  std::to_string(summary.value("rss_peak_kb", 0)));
        }
        // (d) a budget freezes the measured p95 and refuses to freeze a guess.
        {
            Json baseline = Record("synth", 100);
            baseline = RecordSample(baseline, "parse", 1.0);      // one sample only
            Json scales = Json::object();
            scales["small"] = {{"files", 5}};
            const Json frozen = FreezeBudget(baseline, scales);
            Check(frozen["budget"]["synth"].value("verdict", "") == "frozen",
                  "u9.7/perf: the measured stage freezes a budget",
                  frozen["budget"]["synth"].dump());
            Check(frozen["budget"]["synth"].value("budget_p95_ms", 0.0) >
                      frozen["budget"]["synth"].value("baseline_p95_ms", 0.0),
                  "u9.7/perf: the budget carries a margin over the baseline p95");
            Check(frozen["budget"]["parse"].value("verdict", "") ==
                      "insufficient_evidence",
                  "u9.7/perf: a stage with one sample freezes nothing");
            Check(!frozen.value("ok", true),
                  "u9.7/perf: the freeze reports that it was incomplete");
        }
        // (e) the budget check is about p95, and it names the stage that missed.
        {
            const Json baseline = Record("synth", 100);
            const Json budget = FreezeBudget(baseline, Json::object());
            Json fast = Json::object();
            for (int index = 1; index <= 100; ++index) {
                fast = RecordSample(fast, "synth", static_cast<double>(index) * 0.5);
            }
            const Json within = CheckBudget(fast, budget);
            Check(within.value("verdict", "") == "within_budget",
                  "u9.7/perf: a faster run is within budget",
                  within.dump().substr(0, 200));
            Json slow = Json::object();
            for (int index = 1; index <= 100; ++index) {
                slow = RecordSample(slow, "synth", static_cast<double>(index) * 4.0);
            }
            const Json over = CheckBudget(slow, budget);
            Check(over.value("verdict", "") == "over_budget",
                  "u9.7/perf: a slower run is over budget",
                  over.dump().substr(0, 200));
            bool named = false;
            for (const auto& item : over["stages"]) {
                if (item.value("stage", "") == "synth" &&
                    item.value("verdict", "") == "missed") {
                    named = true;
                }
            }
            Check(named, "u9.7/perf: the stage that missed is named",
                  over["stages"].dump().substr(0, 200));
        }
        // (f) a speedup cannot be claimed from too few samples on either side.
        {
            const Json few = Record("synth", 3);
            const Json many = Record("synth", 100, 0.5);
            const Json refused = ClaimSpeedup(few, many);
            Check(!refused.value("claimed_speedup", true),
                  "u9.7/perf: a speedup from three samples is refused",
                  refused.dump().substr(0, 240));
            Check(refused["counts"].value("insufficient", 0) >= 1,
                  "u9.7/perf: the insufficient stage is counted",
                  refused["counts"].dump());
            Check(refused.value("note", "").find("best sample is not evidence") !=
                      std::string::npos,
                  "u9.7/perf: the note says exactly why");
        }
        // (g) with enough samples on both sides a speedup is claimed on p50.
        {
            const Json before = Record("synth", 100);
            const Json after = Record("synth", 100, 0.5);
            const Json claim = ClaimSpeedup(before, after);
            Check(claim.value("claimed_speedup", false),
                  "u9.7/perf: a well-sampled speedup is claimed",
                  claim.dump().substr(0, 240));
            bool faster = false;
            bool slower = false;
            for (const auto& item : claim["stages"]) {
                if (item.value("stage", "") != "synth") continue;
                if (item.value("verdict", "") == "faster") faster = true;
                if (item.value("verdict", "") == "not_faster") slower = true;
            }
            Check(faster && !slower, "u9.7/perf: the stage is reported as faster");
            // And a slower run is not claimed as a speedup.
            const Json reversed = ClaimSpeedup(after, before);
            Check(!reversed.value("claimed_speedup", true),
                  "u9.7/perf: a slowdown is not a speedup");
        }
        // (h) a stage that is not measured is refused.
        {
            Check(!RecordSample(Json::object(), "guessing", 1.0).value("ok", true),
                  "u9.7/perf: an unknown stage is refused");
            Check(!SummariseStage(Json::object(), "guessing").value("ok", true),
                  "u9.7/perf: summarising an unknown stage is refused");
            Check(!RecordSample(Json::object(), "synth", -1.0).value("ok", true),
                  "u9.7/perf: a negative sample is refused");
        }
        // (i) determinism.
        {
            const Json record = Record("synth", 50);
            Check(SummariseStage(record, "synth").dump() ==
                      SummariseStage(record, "synth").dump(),
                  "u9.7/perf: two summaries agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u9_perf_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u9_perf_test passed\n");
    return 0;
}

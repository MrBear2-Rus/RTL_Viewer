// Performance U9.1: the staged trace.  A report below the minimum sample count carries no
// verdict, the percentile rule is nearest-rank, sampling and the ring cap are reported
// rather than hidden, and a metadata key that looks like source text is refused.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "graph_edit/u9p_config.h"
#include "graph_edit/u9p_trace.h"

using sigflow::graph_edit::perf::EnvFlag;
using sigflow::graph_edit::perf::GlobalTrace;
using sigflow::graph_edit::perf::IsTraceStage;
using sigflow::graph_edit::perf::Json;
using sigflow::graph_edit::perf::ScopedSpan;
using sigflow::graph_edit::perf::TraceBudget;
using sigflow::graph_edit::perf::TraceRecorder;
using sigflow::graph_edit::perf::TraceStages;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the stage list is the plan's end-to-end order, not an arbitrary set.
        {
            const Json stages = TraceStages();
            Check(stages.is_array() && stages.size() == 16,
                  "u9.1/trace: sixteen stages are measured", stages.dump());
            Check(stages.front().get<std::string>() == "interaction" &&
                      stages.back().get<std::string>() == "io",
                  "u9.1/trace: the order starts at the user action and ends at the disk");
            Check(IsTraceStage("paint") && IsTraceStage("provenance") &&
                      !IsTraceStage("drag"),
                  "u9.1/trace: a known stage is recognised and a typo is not");
        }

        // (b) a disabled recorder costs nothing and records nothing.
        {
            TraceRecorder recorder(false, 1, 100);
            recorder.Record("paint", 4.0, 0.0);
            Check(!recorder.Enabled() && recorder.Size() == 0,
                  "u9.1/trace: a disabled recorder keeps no span");
            const Json report = recorder.Export();
            Check(report.value("enabled", true) == false,
                  "u9.1/trace: the report says it was disabled");
        }

        // (c) percentile rule: nearest-rank on 1..100 means p95 is 95, not 95.5 or 96.
        {
            TraceRecorder recorder(true, 1, 1000);
            for (int index = 1; index <= 100; ++index) {
                recorder.Record("paint", static_cast<double>(index), 0.0);
            }
            const Json report = recorder.Export(20);
            const Json& stage = report["stages"][0];
            Check(stage.value("samples", 0) == 100, "u9.1/trace: a hundred samples arrive",
                  stage.dump());
            Check(stage.value("p50_ms", 0.0) == 50.0 && stage.value("p95_ms", 0.0) == 95.0,
                  "u9.1/trace: p50 and p95 follow nearest-rank",
                  stage.dump().substr(0, 200));
            Check(stage.value("max_ms", 0.0) == 100.0 &&
                      stage.value("min_ms", 0.0) == 1.0,
                  "u9.1/trace: the extremes are the samples, not a smoothed value");
            Check(stage.value("verdict", std::string()) == "measured",
                  "u9.1/trace: a hundred samples support a verdict");
        }

        // (c2) idle is not a stall.  A long gap between two UI spans is an untouched window; the
        // stall number is the longest single block of UI-thread work.  On the first real run the
        // report said "66.8 s" only because nobody moved the mouse for a minute, which is a
        // fabricated alarm, not a measurement.
        {
            TraceRecorder recorder(true, 1, 4096);
            recorder.Record("paint", 4.0, 0.0);
            recorder.Record("paint", 5.0, 100.0);
            const Json report = recorder.Export();
            Check(report.value("ui_max_span_ms", 0.0) == 5.0,
                  "u9.1/trace: idle time is not reported as a stall",
                  report.dump().substr(0, 220));
            Check(report.value("ui_max_span_stage", std::string()) == "paint",
                  "u9.1/trace: the stall names the stage it happened in");
            Check(report.value("ui_idle_gap_max_ms", 0.0) >= 90.0,
                  "u9.1/trace: the untouched window is reported as an idle gap",
                  report.dump().substr(0, 220));
            Check(!report.contains("ui_worst_interval_ms"),
                  "u9.1/trace: the misleading field name is gone");
        }

        // (c3) a synchronous command on the UI thread *is* the stall, and it must be visible even
        // though its stage is `ipc`.  Classifying by stage name hid exactly this case.
        {
            TraceRecorder recorder(true, 1, 4096);
            recorder.Record("paint", 3.0, 0.0);
            recorder.Record("ipc", 66.0, 10.0);
            const Json report = recorder.Export();
            Check(report.value("ui_max_span_ms", 0.0) == 66.0,
                  "u9.1/trace: a synchronous UI-thread command is the stall number",
                  report.dump().substr(0, 220));
            Check(report.value("ui_max_span_stage", std::string()) == "ipc",
                  "u9.1/trace: and it is attributed to the ipc stage");
        }

        // (c4) work on the worker thread is not a UI stall: it is the whole point of moving it
        // there.  The worker stamps its spans, so the report can tell the two apart.
        {
            TraceRecorder recorder(true, 1, 4096);
            Json meta = Json::object();
            meta["thread"] = "worker";
            meta["command"] = "move-layout";
            recorder.Record("ipc", 1800.0, 0.0, 0, meta);
            recorder.Record("paint", 4.0, 1900.0);
            const Json report = recorder.Export();
            Check(report.value("ui_max_span_ms", 0.0) == 4.0,
                  "u9.1/trace: a worker round trip is not a UI stall",
                  report.dump().substr(0, 220));
            Check(report["stages"][0].value("max_ms", 0.0) == 1800.0,
                  "u9.1/trace: but it is still recorded as an ipc sample");
        }


        {
            TraceRecorder recorder(true, 1, 100);
            for (int index = 0; index < 3; ++index) recorder.Record("paint", 1.0, 0.0);
            const Json report = recorder.Export(20);
            const Json& stage = report["stages"][0];
            Check(stage.value("verdict", std::string()) == "insufficient_evidence",
                  "u9.1/trace: three samples are not evidence", stage.dump());
            Check(report["budget"].value("verdict", std::string()) ==
                      "insufficient_evidence",
                  "u9.1/trace: the budget verdict inherits the gap");
            Check(!stage.contains("budget_verdict") ||
                      stage.value("budget_verdict", std::string()) ==
                          "insufficient_evidence",
                  "u9.1/trace: no stage is reported as met from three samples");
        }

        // (e) the frozen budgets are met and missed by the measured p95, and a stage with
        // no budget is measured without being judged.
        {
            TraceRecorder recorder(true, 1, 1000);
            for (int index = 0; index < 40; ++index) {
                recorder.Record("interaction", 5.0, 0.0);
                recorder.Record("commit", 900.0, 0.0);
            }
            const Json report = recorder.Export(20);
            bool interaction_met = false;
            bool commit_judged = true;
            for (const auto& stage : report["stages"]) {
                if (stage.value("stage", std::string()) == "interaction") {
                    interaction_met =
                        stage.value("budget_verdict", std::string()) == "met";
                }
                if (stage.value("stage", std::string()) == "commit") {
                    commit_judged = stage.contains("budget_p95_ms");
                }
            }
            Check(interaction_met, "u9.1/trace: 5 ms interactions are within the 16 ms p95");
            Check(!commit_judged,
                  "u9.1/trace: a commit has no invented millisecond ceiling");
            const Json budget = TraceBudget();
            Check(budget.contains("interaction") && !budget.contains("commit"),
                  "u9.1/trace: the budget table names only interactive stages");
        }

        // (f) sampling is declared, and the kept count is the sampled count.
        {
            TraceRecorder recorder(true, 3, 1000);
            for (int index = 0; index < 10; ++index) recorder.Record("paint", 1.0, 0.0);
            const Json report = recorder.Export();
            const Json& sampling = report["sampling"];
            Check(sampling.value("sample_every", 0) == 3,
                  "u9.1/trace: the sample interval is reported");
            Check(sampling.value("seen", 0) == 10 && sampling.value("kept", 0) == 4,
                  "u9.1/trace: one span in three was kept",
                  sampling.dump());
            Check(sampling.value("note", std::string()).find("sample") != std::string::npos,
                  "u9.1/trace: the report says it describes a sample");
        }

        // (g) the ring keeps the newest spans, drops the oldest half at once, and counts
        // what it dropped instead of silently overwriting.
        {
            TraceRecorder recorder(true, 1, 4);
            for (int index = 0; index < 10; ++index) {
                recorder.Record("paint", static_cast<double>(index), 0.0);
            }
            Check(recorder.Size() <= 4, "u9.1/trace: the cap is respected",
                  std::to_string(recorder.Size()));
            Check(recorder.Dropped() > 0 && recorder.Kept() == 10,
                  "u9.1/trace: dropped spans are counted",
                  std::to_string(recorder.Dropped()) + " dropped, " +
                      std::to_string(recorder.Kept()) + " kept");
            const Json report = recorder.Export();
            Check(report["sampling"].value("dropped", 0) > 0,
                  "u9.1/trace: the report carries the drop count");
        }

        // (h) source text never reaches the trace.
        {
            TraceRecorder recorder(true, 1, 100);
            recorder.Record("parse", 3.0, 0.0, 0,
                            {{"source", "module top; endmodule"}, {"bytes", 24}});
            const Json report = recorder.Export();
            const std::string dumped = report.dump();
            Check(dumped.find("module top") == std::string::npos,
                  "u9.1/trace: a source-text key is not recorded");
            Check(report["sampling"].value("refused_metadata", 0) == 1,
                  "u9.1/trace: the refused key is counted, not silently ignored");
            Check(dumped.find("bytes") != std::string::npos,
                  "u9.1/trace: metadata that is not content still survives");
        }

        // (i) the RAII span records on destruction and an abandoned one does not.
        {
            TraceRecorder recorder(true, 1, 100);
            {
                ScopedSpan span(recorder, "layout");
                span.Annotate("nodes", 120);
                span.SetRssKb(4096);
            }
            {
                ScopedSpan span(recorder, "proof");
                span.Abandon();
            }
            const Json report = recorder.Export();
            Check(report["stages"].size() == 1,
                  "u9.1/trace: only the completed span was recorded", report["stages"].dump());
            Check(report.value("rss_peak_kb", 0) == 4096,
                  "u9.1/trace: the peak RSS is the supplied maximum");
        }

        // (j) counters survive, and the context is what makes a latency attributable.
        {
            TraceRecorder recorder(true, 1, 100);
            recorder.SetContext({{"trace_id", "t-1"},
                                 {"project", "demo"},
                                 {"snapshot_digest", "sha256:abc"},
                                 {"draft_revision", 7}});
            recorder.Counter("ipc_bytes", 1024);
            recorder.Counter("ipc_bytes", 24);
            recorder.SetCounter("cache_hits", 3);
            recorder.Record("ipc", 9.0, 0.0);
            const Json report = recorder.Export();
            Check(report["context"].value("draft_revision", 0) == 7,
                  "u9.1/trace: the draft revision travels with the report");
            Check(report["counters"].value("ipc_bytes", 0.0) == 1048.0 &&
                      report["counters"].value("cache_hits", 0.0) == 3.0,
                  "u9.1/trace: counters accumulate and can also be set",
                  report["counters"].dump());
        }

        // (k) an unknown stage is recorded under its own name and counted, so a typo is
        // visible instead of being folded into a real stage.
        {
            TraceRecorder recorder(true, 1, 100);
            recorder.Record("drag", 1.0, 0.0);
            const Json report = recorder.Export();
            Check(report.value("unknown_stage_spans", 0) == 1,
                  "u9.1/trace: an unknown stage is counted", report.dump().substr(0, 160));
        }

        // (l) the process-wide recorder starts disabled on a normal run.
        {
            TraceRecorder& global = GlobalTrace();
            Check(bool(global.Enabled()) ==
                      sigflow::graph_edit::perf::EnvFlag("SGRAPH_PERF_TRACE", false),
                  "u9.1/trace: the global recorder follows the environment switch");
        }
    } catch (const std::exception& error) {
        std::printf("FAIL u9.1/trace: unexpected exception: %s\n", error.what());
        ++g_failures;
    }

    std::printf("SUMMARY u9.1-trace: %s\n", g_failures == 0 ? "all checks passed" : "failures");
    return g_failures == 0 ? 0 : 1;
}

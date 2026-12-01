#include "graph_edit/u9p_trace.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <utility>

#include "graph_edit/u9p_config.h"

namespace sigflow::graph_edit::perf {
namespace {

const char* const kStageNames[] = {
    "interaction", "queue",   "freeze",   "parse",   "elaborate", "pass",
    "provenance",  "project", "layout",   "ipc",     "ui_merge",  "paint",
    "candidate",   "proof",   "commit",   "io",
};

constexpr std::size_t kStageCount = sizeof(kStageNames) / sizeof(kStageNames[0]);

// Nearest-rank percentile: the value at ceil(p*n)-1 of the sorted samples.  The rule is
// named in the report because a percentile without its rule is not reproducible, and it
// matches u9_perf so two reports can be compared without a conversion.
double Percentile(const std::vector<double>& sorted, double fraction) {
    if (sorted.empty()) return 0.0;
    const std::size_t rank =
        static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(sorted.size())));
    const std::size_t index = rank == 0 ? 0 : std::min(rank - 1, sorted.size() - 1);
    return sorted[index];
}

// Keys whose value would be design content.  The trace is a latency instrument, not a
// second copy of the project: a full netlist in %TEMP% would outlive the session and
// carry user RTL somewhere it was never meant to go.
bool IsContentKey(const std::string& key) {
    static const std::set<std::string> denied = {
        "source", "sources", "text", "content", "contents", "rtl", "code",
        "body",   "snippet", "file_contents", "netlist", "json",
    };
    std::string lowered;
    lowered.reserve(key.size());
    for (const char ch : key)
        lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    return denied.count(lowered) != 0;
}

constexpr std::size_t kMaxMetaBytes = 4096;

}  // namespace

Json TraceStages() {
    Json stages = Json::array();
    for (std::size_t index = 0; index < kStageCount; ++index) {
        stages.push_back(kStageNames[index]);
    }
    return stages;
}

bool IsTraceStage(const std::string& stage) {
    for (std::size_t index = 0; index < kStageCount; ++index) {
        if (stage == kStageNames[index]) return true;
    }
    return false;
}

Json TraceBudget() {
    // Only the interactive stages get a millisecond ceiling, and only because the plan
    // froze them for the small/medium corpus.  Synthesis, proof and commit are measured
    // and reported ("无统一毫秒上限" in the plan), not judged against an invented number.
    return {{"interaction", {{"p95_ms", 16.0}, {"p99_ms", 33.0}}},
            {"ui_merge", {{"p95_ms", 50.0}, {"p99_ms", 0.0}}},
            {"paint", {{"p95_ms", 16.7}, {"p99_ms", 33.0}}},
            {"ipc", {{"p95_ms", 50.0}, {"p99_ms", 0.0}}},
            {"layout", {{"p95_ms", 50.0}, {"p99_ms", 0.0}}},
            {"note", "only the interactive stages carry a budget; synthesis, proof and "
                     "commit are measured and reported, never judged against a universal "
                     "millisecond ceiling"}};
}

// --------------------------------------------------------------------------- //
// TraceRecorder
// --------------------------------------------------------------------------- //
TraceRecorder::TraceRecorder() : base_(std::chrono::steady_clock::now()) {}

TraceRecorder::TraceRecorder(bool enabled, int sample_every, std::size_t max_spans)
    : enabled_(enabled),
      sample_every_(std::max(1, sample_every)),
      max_spans_(std::max<std::size_t>(1, max_spans)),
      base_(std::chrono::steady_clock::now()) {
    spans_.reserve(std::min<std::size_t>(max_spans_, 4096));
}

TraceRecorder TraceRecorder::FromEnvironment() {
    return TraceRecorder(TraceEnabled(), TraceSampleEvery(), TraceMaxSpans());
}

double TraceRecorder::NowMs() const {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                     base_)
        .count();
}

void TraceRecorder::SetContext(Json context) {
    std::lock_guard<std::mutex> lock(mutex_);
    context_ = context.is_object() ? std::move(context) : Json::object();
}

Json TraceRecorder::Context() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return context_;
}

void TraceRecorder::Record(const std::string& stage, double milliseconds) {
    Record(stage, milliseconds, NowMs() - milliseconds);
}

void TraceRecorder::Record(const std::string& stage, double milliseconds,
                           double start_ms) {
    Record(stage, milliseconds, start_ms, 0, Json::object());
}

void TraceRecorder::Record(const std::string& stage, double milliseconds,
                           double start_ms, int rss_kb, Json meta) {
    if (!Enabled()) return;
    AppendLocked(stage, milliseconds, start_ms, rss_kb,
                 meta.is_object() && !meta.empty() ? &meta : nullptr);
}

void TraceRecorder::AppendLocked(const std::string& stage, double milliseconds,
                                double start_ms, int rss_kb, const Json* meta) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::uint64_t seen = ++seen_;
    // Sampling: keep the first of every N.  A skipped span is *not* a dropped one, and
    // the report says which of the two happened.
    if (sample_every_ > 1 &&
        (seen % static_cast<std::uint64_t>(sample_every_)) != 1) {
        return;
    }
    SpanRecord record;
    record.stage = stage;
    record.milliseconds = milliseconds;
    record.start_ms = start_ms;
    record.rss_kb = rss_kb;
    if (meta != nullptr) {
        Json filtered = Json::object();
        for (const auto& item : meta->items()) {
            if (IsContentKey(item.key())) {
                ++refused_meta_;
                continue;
            }
            filtered[item.key()] = item.value();
        }
        if (!filtered.empty()) {
            // A metadata blob bigger than a few kilobytes is a payload that belongs in a
            // file, not in an in-memory latency record.
            if (filtered.dump().size() > kMaxMetaBytes) {
                ++refused_meta_;
            } else {
                record.has_meta = true;
                record.meta = std::move(filtered);
            }
        }
    }
    if (spans_.size() >= max_spans_) {
        // Drop the oldest half in one step.  Erasing one element per span would make the
        // cap itself O(n) per paint, which is exactly the kind of hidden cost this plan
        // is supposed to remove.
        const std::size_t drop = max_spans_ / 2 > 0 ? max_spans_ / 2 : 1;
        spans_.erase(spans_.begin(), spans_.begin() + static_cast<std::ptrdiff_t>(drop));
        dropped_ += drop;
    }
    spans_.push_back(std::move(record));
    ++kept_;
}

void TraceRecorder::Counter(const std::string& name, double delta) {
    if (!Enabled()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    counters_[name] += delta;
}

void TraceRecorder::SetCounter(const std::string& name, double value) {
    if (!Enabled()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    counters_[name] = value;
}

std::size_t TraceRecorder::Size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return spans_.size();
}

std::uint64_t TraceRecorder::Kept() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return kept_;
}

std::uint64_t TraceRecorder::Dropped() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return dropped_;
}

std::uint64_t TraceRecorder::Seen() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return seen_;
}

void TraceRecorder::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    spans_.clear();
    counters_.clear();
    seen_ = kept_ = dropped_ = refused_meta_ = 0;
}

Json TraceRecorder::Export(int min_samples) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const Json budget = TraceBudget();

    // Per-stage samples, plus the UI-thread interval series used for the stall metric.
    std::map<std::string, std::vector<double>> samples;
    std::vector<std::pair<double, double>> ui_intervals;  // start_ms, end_ms
    // A span counts as UI work unless it says it came from the worker thread.  Classifying by
    // stage name was wrong twice: it counted idle time as a stall, and it *excluded* the one
    // block that really freezes the window - a synchronous command recorded as `ipc` on the UI
    // thread.  The worker stamps `thread: worker` on everything it records, so "not worker"
    // is the honest test for "the UI thread could not process events".
    double ui_max_span_ms = 0.0;
    std::string ui_max_span_stage;
    std::uint64_t unknown_stage = 0;
    int rss_peak = 0;
    for (const SpanRecord& record : spans_) {
        samples[record.stage].push_back(record.milliseconds);
        if (!IsTraceStage(record.stage)) ++unknown_stage;
        const bool worker_span =
            record.has_meta && record.meta.is_object() &&
            record.meta.value("thread", std::string()) == "worker";
        if (!worker_span) {
            ui_intervals.emplace_back(record.start_ms,
                                      record.start_ms + record.milliseconds);
            if (record.milliseconds > ui_max_span_ms) {
                ui_max_span_ms = record.milliseconds;
                ui_max_span_stage = record.stage;
            }
        }
        if (record.rss_kb > rss_peak) rss_peak = record.rss_kb;
    }

    Json stages = Json::array();
    int met = 0, missed = 0, insufficient = 0;
    for (const auto& item : samples) {
        const std::string stage = item.first;
        std::vector<double> sorted = item.second;
        std::sort(sorted.begin(), sorted.end());
        double sum = 0.0;
        for (const double value : sorted) sum += value;
        Json entry = {{"stage", stage},
                      {"samples", static_cast<int>(sorted.size())},
                      {"min_ms", sorted.front()},
                      {"max_ms", sorted.back()},
                      {"mean_ms", sum / static_cast<double>(sorted.size())},
                      {"percentile_rule",
                       "nearest-rank: value at ceil(p*n)-1 in sorted order"}};
        if (static_cast<int>(sorted.size()) < min_samples) {
            entry["p50_ms"] = Percentile(sorted, 0.50);
            entry["p95_ms"] = Percentile(sorted, 0.95);
            entry["p99_ms"] = Percentile(sorted, 0.99);
            entry["verdict"] = "insufficient_evidence";
            entry["required_samples"] = min_samples;
            ++insufficient;
        } else {
            entry["p50_ms"] = Percentile(sorted, 0.50);
            entry["p95_ms"] = Percentile(sorted, 0.95);
            entry["p99_ms"] = Percentile(sorted, 0.99);
            entry["verdict"] = "measured";
        }
        const bool has_budget = budget.contains(stage) && budget[stage].is_object();
        if (has_budget) {
            const double allowed = budget.value(stage, Json::object()).value("p95_ms", 0.0);
            entry["budget_p95_ms"] = allowed;
            if (entry["verdict"] == "measured" && allowed > 0.0) {
                const bool within = entry["p95_ms"].get<double>() <= allowed;
                entry["budget_verdict"] = within ? "met" : "missed";
                if (within) ++met; else ++missed;
            } else {
                entry["budget_verdict"] = "insufficient_evidence";
            }
        }
        stages.push_back(std::move(entry));
    }

    // Longest idle gap between two UI spans.  Reported separately and *labelled* as idle: on the
    // first real run this number was 66.8 s only because nobody touched the window between the
    // first frame and the first drag, and reporting that as "the worst UI stall" would have been
    // a fabricated alarm.  The stall number above is what a reader should act on.
    double idle_gap_max = 0.0;
    std::sort(ui_intervals.begin(), ui_intervals.end());
    for (std::size_t index = 1; index < ui_intervals.size(); ++index) {
        const double gap = ui_intervals[index].first - ui_intervals[index - 1].second;
        if (gap > idle_gap_max) idle_gap_max = gap;
    }

    Json counters = Json::object();
    for (const auto& item : counters_) counters[item.first] = item.second;

    // The slowest spans, because a p95 that is over budget is only actionable when the
    // reader can see which individual span dragged it there.  Bounded to five: this is a
    // pointer into the tail, not a second copy of the record.
    Json slowest = Json::array();
    {
        std::vector<std::size_t> order(spans_.size());
        for (std::size_t index = 0; index < order.size(); ++index) order[index] = index;
        const std::size_t take = std::min<std::size_t>(5, order.size());
        std::partial_sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(take),
                          order.end(), [this](std::size_t a, std::size_t b) {
                              return spans_[a].milliseconds > spans_[b].milliseconds;
                          });
        for (std::size_t index = 0; index < take; ++index) {
            const SpanRecord& record = spans_[order[index]];
            Json entry = {{"stage", record.stage},
                          {"ms", record.milliseconds},
                          {"start_ms", record.start_ms}};
            if (record.has_meta) entry["meta"] = record.meta;
            slowest.push_back(std::move(entry));
        }
    }

    const std::string verdict = (insufficient > 0)
                                    ? "insufficient_evidence"
                                    : (missed == 0 ? "within_budget" : "over_budget");

    return {{"schema", kTraceSchema},
            {"ok", true},
            {"enabled", Enabled()},
            {"context", context_},
            {"sampling", {{"sample_every", sample_every_},
                          {"seen", seen_},
                          {"kept", kept_},
                          {"dropped", dropped_},
                          {"refused_metadata", refused_meta_},
                          {"note", sample_every_ > 1
                                       ? "one span in every " +
                                             std::to_string(sample_every_) +
                                             " was kept: the report describes the "
                                             "sample, not every interaction"
                                       : "every span was kept"}}},
            {"counters", counters},
            {"rss_peak_kb", rss_peak},
            {"stages", stages},
            {"slowest_spans", slowest},
            {"unknown_stage_spans", unknown_stage},
            // The number to act on: the longest continuous block of UI-thread work.
            {"ui_max_span_ms", ui_max_span_ms},
            {"ui_max_span_stage", ui_max_span_stage},
            // Idle time between UI spans, explicitly not a stall.
            {"ui_idle_gap_max_ms", idle_gap_max},
            {"budget", {{"met", met},
                        {"missed", missed},
                        {"insufficient", insufficient},
                        {"verdict", verdict},
                        {"min_samples", min_samples}}},
            {"note", "retained spans are the newest; the oldest half is dropped in one "
                     "step when the cap is reached, and `sampling.dropped` counts them"}};
}

// --------------------------------------------------------------------------- //
// ScopedSpan
// --------------------------------------------------------------------------- //
ScopedSpan::ScopedSpan(TraceRecorder& recorder, std::string stage)
    : recorder_(recorder),
      stage_(std::move(stage)),
      started_(std::chrono::steady_clock::now()) {}

ScopedSpan::~ScopedSpan() {
    if (abandoned_) return;
    if (!recorder_.Enabled()) return;
    // A span must never throw: it is destroyed inside paint and event handlers, and an
    // exception from a destructor there would take the window down during a measurement.
    try {
        const double elapsed =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                      started_)
                .count();
        const double end_ms = recorder_.NowMs();
        recorder_.Record(stage_, elapsed, end_ms - elapsed, rss_kb_,
                         has_meta_ ? meta_ : Json::object());
    } catch (...) {
        // Swallowed on purpose: losing one span is cheaper than losing the paint.
    }
}

void ScopedSpan::Annotate(const std::string& key, const Json& value) {
    if (!recorder_.Enabled()) return;
    has_meta_ = true;
    meta_[key] = value;
}

// --------------------------------------------------------------------------- //
// process-wide recorder and file output
// --------------------------------------------------------------------------- //
TraceRecorder& GlobalTrace() {
    static TraceRecorder recorder = TraceRecorder::FromEnvironment();
    return recorder;
}

std::string DefaultTracePath() {
    const std::string configured = TracePath();
    if (!configured.empty()) return configured;
    const char* temp = std::getenv("TEMP");
    if (temp == nullptr || *temp == '\0') temp = std::getenv("TMPDIR");
    std::filesystem::path directory =
        (temp != nullptr && *temp != '\0') ? std::filesystem::path(temp)
                                           : std::filesystem::path(".");
    return (directory / "sgraph-perf.json").string();
}

bool WriteTraceFile(const TraceRecorder& recorder, const std::string& path,
                    int min_samples) {
    if (!recorder.Enabled()) return false;
    try {
        const std::filesystem::path target(path);
        if (target.has_parent_path()) {
            std::error_code ignored;
            std::filesystem::create_directories(target.parent_path(), ignored);
        }
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << recorder.Export(min_samples).dump(2);
        out.flush();
        return static_cast<bool>(out);
    } catch (...) {
        return false;
    }
}

}  // namespace sigflow::graph_edit::perf

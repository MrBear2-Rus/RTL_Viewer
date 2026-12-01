#pragma once

// Performance U9.1 — the staged trace that every other claim in this plan rests on.
//
// Why a class instead of the JSON-in/JSON-out shape the rest of graph_edit uses: the
// hot path here is a *paint*.  A value-semantics recorder would copy the whole growing
// record on every span, so the instrument would cost more than the thing it measures,
// and the numbers would describe the recorder rather than the editor.  The recorder
// therefore appends in place behind a mutex, and the JSON report is produced once, on
// demand.  Everything that consumes the report is ordinary JSON like u9_perf.
//
// Three rules are enforced rather than documented:
//   * the only time source is std::chrono::steady_clock — a wall clock that jumps by a
//     DST hour would report a negative latency;
//   * a report below the minimum sample count carries `insufficient_evidence` and no
//     verdict, because a budget met by three samples is a coincidence;
//   * source text is never recorded.  A metadata key that looks like RTL/source content
//     is dropped and counted, so a caller cannot accidentally turn the trace into a
//     copy of the design in %TEMP%.
//
// Sampling is recorded in the report itself: `sample_every` > 1 means the reader must
// scale nothing and must not claim to have observed every interaction.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit::perf {

using Json = nlohmann::json;

inline constexpr const char* kTraceSchema = "sigflow.ir/perf-trace/1";

// The stages a user action passes through, in order.  The first four are what a person
// feels; the rest explain it.  A span for a name outside this list is still recorded
// (dropping it would hide a typo) but counted as an unknown stage in the report.
Json TraceStages();

bool IsTraceStage(const std::string& stage);

// Frozen first-round budgets from the plan (small/medium scale, p95 in milliseconds).
// A stage without a budget returns 0.0, which means "measured, not judged" - a synthesis
// or a proof run has no honest universal millisecond ceiling.
Json TraceBudget();

struct SpanRecord {
    std::string stage;
    double milliseconds = 0.0;
    double start_ms = 0.0;   // milliseconds since the recorder was created
    int rss_kb = 0;
    bool has_meta = false;
    Json meta = Json::object();
};

class TraceRecorder {
public:
    // A disabled recorder: Record() returns immediately after one relaxed load.
    TraceRecorder();
    explicit TraceRecorder(bool enabled, int sample_every = 1,
                           std::size_t max_spans = 20000);

    // Reads SGRAPH_PERF_TRACE / _SAMPLE / _MAX.  This is the only place an environment
    // variable decides whether the editor is instrumented.
    static TraceRecorder FromEnvironment();

    bool Enabled() const noexcept { return enabled_.load(std::memory_order_relaxed); }
    void SetEnabled(bool enabled) noexcept {
        enabled_.store(enabled, std::memory_order_relaxed);
    }

    // Milliseconds on the recorder's own monotonic base.  Exposed so a caller can time
    // something outside a ScopedSpan and still hand in a comparable start.
    double NowMs() const;

    // trace id, project/session, snapshot digest, graph version, draft revision,
    // config digest.  A record without this cannot be attributed to a revision, and an
    // unattributable latency number is not evidence.
    void SetContext(Json context);
    Json Context() const;

    void Record(const std::string& stage, double milliseconds);
    void Record(const std::string& stage, double milliseconds, double start_ms);
    void Record(const std::string& stage, double milliseconds, double start_ms,
                int rss_kb, Json meta);

    // Monotonic counters: bytes serialised, cache hits/misses, passes run, items drawn.
    void Counter(const std::string& name, double delta);
    void SetCounter(const std::string& name, double value);

    std::size_t Size() const;
    std::uint64_t Kept() const;
    std::uint64_t Dropped() const;
    std::uint64_t Seen() const;

    void Clear();

    // p50/p95/p99 per stage plus counters and the sampling record.  `min_samples`
    // defaults to 20: a percentile from fewer samples is reported as
    // insufficient_evidence.
    Json Export(int min_samples = 20) const;

private:
    void AppendLocked(const std::string& stage, double milliseconds, double start_ms,
                      int rss_kb, const Json* meta);

    std::atomic<bool> enabled_{false};
    int sample_every_ = 1;
    std::size_t max_spans_ = 20000;
    std::uint64_t seen_ = 0;
    std::uint64_t kept_ = 0;
    std::uint64_t dropped_ = 0;
    std::uint64_t refused_meta_ = 0;
    std::vector<SpanRecord> spans_;
    std::map<std::string, double> counters_;
    Json context_ = Json::object();
    std::chrono::steady_clock::time_point base_;
    mutable std::mutex mutex_;
};

// RAII span.  The destructor records and never throws; Annotate() adds metadata that
// survives the source-text filter described above.
class ScopedSpan {
public:
    ScopedSpan(TraceRecorder& recorder, std::string stage);
    ~ScopedSpan();

    ScopedSpan(const ScopedSpan&) = delete;
    ScopedSpan& operator=(const ScopedSpan&) = delete;

    void Annotate(const std::string& key, const Json& value);
    void SetRssKb(int rss_kb) { rss_kb_ = rss_kb; }
    // The work did not happen (cancelled before the first instruction): record nothing.
    void Abandon() { abandoned_ = true; }
    void SetStage(const std::string& stage) { stage_ = stage; }

private:
    TraceRecorder& recorder_;
    std::string stage_;
    std::chrono::steady_clock::time_point started_;
    Json meta_ = Json::object();
    bool has_meta_ = false;
    int rss_kb_ = 0;
    bool abandoned_ = false;
};

// The process-wide recorder the editor and the engine report into.  Constructed on first
// use from the environment, so a run that never reads the trace pays nothing.
TraceRecorder& GlobalTrace();

// Writes the report to `path` (creating the parent directory).  Returns false when the
// file cannot be written; a failed trace write must never fail the run.
bool WriteTraceFile(const TraceRecorder& recorder, const std::string& path,
                    int min_samples = 20);

// Default report path: SGRAPH_PERF_TRACE_PATH, else %TEMP%/sgraph-perf.json.
std::string DefaultTracePath();

}  // namespace sigflow::graph_edit::perf

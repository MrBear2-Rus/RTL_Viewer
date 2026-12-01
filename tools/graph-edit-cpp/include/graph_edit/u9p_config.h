#pragma once

// Performance U9.1-U9.3 tunables (the "performance upgrade" numbering, which is a
// different numbering space from the U9.1/U9.2/U9.3 write-path items of task.md).
//
// Every knob is an environment variable so one measurement run can change one thing
// without a rebuild, and every default *is* the value the shipped path uses: a default
// that differs from the shipped behaviour would make the baseline meaningless.
//
// The SGRAPH_PERF_ prefix keeps these out of the way of the older BEAR2WAVE_* knobs of
// the reference waveform viewer, which are read by different code.
//
// Reading is deliberately forgiving: a malformed value falls back to the default instead
// of throwing, because a typo in an environment variable must not stop the editor.

#include <algorithm>
#include <cstdlib>
#include <string>

namespace sigflow::graph_edit::perf {

inline int EnvInt(const char* name, int fallback) {
    const char* text = std::getenv(name);
    if (text == nullptr || *text == '\0') return fallback;
    try {
        return std::stoi(std::string(text));
    } catch (...) {
        return fallback;
    }
}

inline bool EnvFlag(const char* name, bool fallback) {
    const char* text = std::getenv(name);
    if (text == nullptr || *text == '\0') return fallback;
    const std::string value(text);
    return value != "0" && value != "off" && value != "OFF" && value != "false" &&
           value != "no";
}

inline std::string EnvText(const char* name, const std::string& fallback) {
    const char* text = std::getenv(name);
    if (text == nullptr || *text == '\0') return fallback;
    return std::string(text);
}

// --------------------------------------------------------------------------- //
// U9.1 — staged trace
// --------------------------------------------------------------------------- //
// Off by default: an untraced run pays one relaxed atomic load per span, and a traced
// run is what a measurement campaign turns on explicitly.
inline bool TraceEnabled() { return EnvFlag("SGRAPH_PERF_TRACE", false); }

// Record one span in every N.  Sampling is reported in the trace itself, so a report
// from a sampled run never claims to have seen every interaction.
inline int TraceSampleEvery() {
    return std::max(1, EnvInt("SGRAPH_PERF_TRACE_SAMPLE", 1));
}

// Ring size.  The oldest half is dropped in one step when the cap is hit (see
// u9p_trace.cpp), so the cost of the cap is amortised instead of linear per span.
inline std::size_t TraceMaxSpans() {
    return static_cast<std::size_t>(std::max(1000, EnvInt("SGRAPH_PERF_TRACE_MAX", 20000)));
}

// Where the report is written when the editor exits.  Empty means
// %TEMP%/sgraph-perf.json.
inline std::string TracePath() { return EnvText("SGRAPH_PERF_TRACE_PATH", ""); }

// --------------------------------------------------------------------------- //
// U9.1 — background task scheduler
// --------------------------------------------------------------------------- //
// 150-300 ms is the documented initial range for input debounce; 200 ms sits in it.
inline int DebounceMs() { return std::max(0, EnvInt("SGRAPH_PERF_DEBOUNCE_MS", 200)); }
inline int InteractiveSlots() {
    // One interactive slot: the interaction path must never compete with itself for the
    // foreground, otherwise two clicks arrive out of order on the canvas.
    return std::max(1, std::min(2, EnvInt("SGRAPH_PERF_INTERACTIVE_SLOTS", 1)));
}
inline int BackgroundSlots() {
    return std::max(0, std::min(8, EnvInt("SGRAPH_PERF_BACKGROUND_SLOTS", 2)));
}
inline int QueueCap() { return std::max(4, EnvInt("SGRAPH_PERF_QUEUE_CAP", 64)); }
inline int TaskTimeoutMs() {
    return std::max(1000, EnvInt("SGRAPH_PERF_TASK_TIMEOUT_MS", 120000));
}

// --------------------------------------------------------------------------- //
// U9.2 — canvas and scene
// --------------------------------------------------------------------------- //
// Draw only what the viewport can show (plus a margin).  Turning this off is the
// baseline arm of the A/B measurement, not a supported product mode.
inline bool VisibleOnly() { return EnvFlag("SGRAPH_PERF_VISIBLE_ONLY", true); }

// Draw the background grid.  Off exists to *measure* the grid's share of a frame (it is one
// stroke per line, and at 0.35 zoom that is ~140 strokes); it is not a product mode, and the
// benchmark is the only thing that should turn it off.
inline bool DrawGrid() { return EnvFlag("SGRAPH_PERF_GRID", true); }

// A bitmask that removes whole drawing sections, for attributing a frame's cost:
//   1 grid, 2 wires, 4 node bodies, 8 pin stubs, 16 labels (pin + net), 32 module/collapsed hints.
// Off by default and never a product mode.  It exists because a knob that *removes* work made the
// wx path slower (implementation note §3.11) and guessing which section grew is not diagnosis.
inline int SkipSections() {
    return std::max(0, EnvInt("SGRAPH_PERF_SKIP", 0));
}

// Draw every label in a second pass, grouped by (font, colour) so the whole frame needs a handful
// of font changes instead of one per node.  §3.11 measured that switching the font around every
// node costs ~110 µs per node on GDI+, and the grouped pass is pixel-identical while taking the
// frame p50 from 13.9 to 6.3 ms and p95 from 32.3 to 10.8 ms on a 1000-object design (§3.12).
// Default on; SGRAPH_PERF_LABEL_PASS=0 restores the per-node order.
inline bool LabelPass() { return EnvFlag("SGRAPH_PERF_LABEL_PASS", true); }

// Skip a layout swap whose document is byte-for-byte the geometry the canvas already has (a rename,
// a width change, an issues-only refresh).  Off exists only so the digest's own cost can be
// measured against the work it saves; the product wants it on.
inline bool SkipUnchangedLayout() { return EnvFlag("SGRAPH_PERF_SKIP_UNCHANGED", true); }

// Draw the background grid as one path with many disjoint segments instead of one StrokeLine per
// line.  Off by default: measured slower on GDI+ (§3.14), and the switch stays so the comparison
// can be repeated on another driver instead of being an opinion.
inline bool GridPath() { return EnvFlag("SGRAPH_PERF_GRID_PATH", false); }

// Build the "which ids still exist" set on every view rebuild even when there is nothing to prune.
// Off by default (the skip is the product behaviour); the switch exists so the saving can be A/B'd
// in one build instead of compared across sessions.
inline bool AlwaysBuildAliveSet() { return EnvFlag("SGRAPH_PERF_ALIVE_SET", false); }

// A node just outside the viewport still contributes a wire that is partly visible, so
// the query rectangle is inflated by this margin before culling.
inline int CullMarginPx() { return std::max(0, EnvInt("SGRAPH_PERF_CULL_MARGIN", 96)); }

// Uniform grid cell size in graph units.
inline int GridCellPx() { return std::max(32, EnvInt("SGRAPH_PERF_GRID_CELL", 256)); }

// An item whose bounding box covers more than this many cells goes into the small
// "oversized" list that every query tests, instead of being inserted into hundreds of
// cells.  Long wires are exactly this case.
inline int OversizedCells() { return std::max(4, EnvInt("SGRAPH_PERF_OVERSIZED_CELLS", 64)); }

// Below this scale text is replaced by a decoration (the label would be unreadable and
// costs a GetTextExtent per pin).
inline double LodTextMinScale() {
    return std::max(0.0, static_cast<double>(EnvInt("SGRAPH_PERF_LOD_TEXT", 40)) / 100.0);
}
// Below this scale pin stubs and per-bit rows collapse to the node body.
inline double LodDetailMinScale() {
    return std::max(0.0, static_cast<double>(EnvInt("SGRAPH_PERF_LOD_DETAIL", 25)) / 100.0);
}
// Hard cap on draw items per frame; when exceeded the frame is drawn with detail off and
// says so in the stats rather than silently dropping objects.
inline int MaxDrawItems() {
    return std::max(1000, EnvInt("SGRAPH_PERF_MAX_DRAW_ITEMS", 20000));
}

// --------------------------------------------------------------------------- //
// U9.3 — incremental synthesis / cache / provenance events
// --------------------------------------------------------------------------- //
// Master switch for reusing work.  Off means every build is a full build, which is the
// A/B baseline arm and also the emergency fallback.
inline bool IncrementalEnabled() { return EnvFlag("SGRAPH_PERF_INCREMENTAL", true); }

// Capture create/replace/merge/split events inside the optimisation passes instead of
// scanning the whole design before and after each pass.  Off keeps the
// capture_pass_observations snapshot diff, which is correct but costs a full inventory
// per pass.
inline bool PassEventsEnabled() { return EnvFlag("SGRAPH_PERF_PASS_EVENTS", true); }

// Event budget per build.  On overflow the build is reported as truncated and every
// relation that would have needed a dropped event becomes Unknown - never precise.
inline int EventBudget() { return std::max(1000, EnvInt("SGRAPH_PERF_EVENT_BUDGET", 200000)); }

// How many cache entries the incremental cache keeps (newest first).
inline int CacheKeep() { return std::max(1, EnvInt("SGRAPH_PERF_CACHE_KEEP", 32)); }

// --------------------------------------------------------------------------- //
// U9.2 — rendering backend
// --------------------------------------------------------------------------- //
// 0 = the wxGraphicsContext backend (the default and the only verified path).
// 1 = the wxGL backend prototype, if it was compiled in.
inline int RenderBackend() { return std::max(0, EnvInt("SGRAPH_PERF_BACKEND", 0)); }

}  // namespace sigflow::graph_edit::perf

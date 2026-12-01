#pragma once

// Performance U9.2 — the scene index, damage tracking, level of detail and the shared
// draw list.
//
// This module deliberately does *not* use the JSON-in/JSON-out shape of the policy
// modules next to it.  A hit test runs on every mouse move and a cull runs on every
// paint; routing either through a JSON document would copy the whole scene per event and
// the "optimisation" would cost more than the linear scan it replaced.  So the index is a
// real container, and only its *statistics* are exported as JSON.
//
// The rule it exists for: the cost of a local operation must depend on the area that
// changed and on what is visible, not on the size of the design.
//
//   * nodes and edges are inserted into a uniform grid in graph coordinates;
//   * an item whose bounding box would touch more than `oversized_cells` cells (a wire
//     crossing the whole sheet, typically) goes into a short list that every query tests,
//     because inserting it into hundreds of cells would make *insertion* the new cost;
//   * an edge is visible when its bounding box intersects the query rectangle.  This is
//     conservative on purpose: an edge that crosses the viewport with both endpoints
//     outside it must still be drawn, and a bounding-box test never misses it.  A
//     conservative test can draw one edge too many; a tight test would drop a real wire.
//
// `QueryStats::candidates` is the number of items a query actually examined.  That number
// is what the plan means by "度量实际重绘对象数、重算节点/边数": if it still grows with
// the design while the viewport does not, the index is not doing its job and says so
// instead of only changing the accounting.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit::perf {

using Json = nlohmann::json;

inline constexpr const char* kSceneSchema = "sigflow.ir/perf-scene/1";

// --------------------------------------------------------------------------- //
// rectangle in graph coordinates
// --------------------------------------------------------------------------- //
struct SceneRect {
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;

    static SceneRect FromCorners(double x0, double y0, double x1, double y1);
    // The bounding box of two points: what an edge needs.
    static SceneRect FromPoints(double x0, double y0, double x1, double y1);

    double Right() const { return x + w; }
    double Bottom() const { return y + h; }
    bool Empty() const { return w <= 0.0 || h <= 0.0; }
    bool Contains(double px, double py) const;
    // Touching counts as intersecting: a wire on the viewport border is visible.
    bool Intersects(const SceneRect& other) const;
    SceneRect United(const SceneRect& other) const;
    SceneRect Inflated(double margin) const;
    double Area() const { return Empty() ? 0.0 : w * h; }
};

// --------------------------------------------------------------------------- //
// queries
// --------------------------------------------------------------------------- //
struct QueryStats {
    std::size_t candidates = 0;   // items the query had to test
    std::size_t hits = 0;         // items that passed the exact test
    std::size_t cells = 0;        // grid cells visited
    std::size_t oversized = 0;    // always-tested items examined
};

class SceneIndex {
public:
    SceneIndex();

    // `cell_px` is a graph-space cell size; `oversized_cells` is the cell count above
    // which an item stops being inserted into cells at all.
    void Configure(double cell_px, std::size_t oversized_cells);
    double CellPx() const { return cell_px_; }

    void Clear();
    bool Empty() const { return alive_ == 0; }
    std::size_t Size() const { return alive_; }

    // Insert or replace.  `edge` items are reported separately by QueryRect because the
    // canvas draws wires and bodies in two passes.
    void Add(const std::string& id, const SceneRect& box, bool edge);
    void Remove(const std::string& id);
    bool Contains(const std::string& id) const;
    // Incremental move: only the cells the item leaves and enters are touched.
    void Update(const std::string& id, const SceneRect& box);

    // Everything whose body contains the point, nearest-looking last (the canvas keeps the
    // last hit, matching its existing behaviour).
    QueryStats QueryPoint(double x, double y, std::vector<std::string>* out) const;
    // Everything intersecting `area` (to be inflated by the caller for edge crossings).
    QueryStats QueryRect(const SceneRect& area, std::vector<std::string>* nodes,
                         std::vector<std::string>* edges) const;

    Json Stats() const;

private:
    struct Item {
        std::string id;
        SceneRect box;
        bool edge = false;
        bool alive = true;
        bool oversized = false;
        // Query epoch: an item that overlaps several cells of one query must be tested and
        // reported once, not once per cell.  An epoch stamp costs no allocation, which a
        // per-query `set` would.
        mutable std::uint32_t seen_epoch = 0;
    };

    void Attach(std::size_t slot);
    void Detach(std::size_t slot);
    void CompactIfNeeded();

    std::vector<Item> items_;
    std::unordered_map<std::string, std::size_t> slots_;
    std::unordered_map<std::int64_t, std::vector<std::size_t>> cells_;
    std::vector<std::size_t> oversized_;
    std::size_t alive_ = 0;
    std::size_t dead_since_compaction_ = 0;
    double cell_px_ = 256.0;
    std::size_t oversized_cells_ = 64;
    mutable std::uint32_t epoch_ = 0;
    mutable QueryStats last_query_;
};

// --------------------------------------------------------------------------- //
// damage tracking
// --------------------------------------------------------------------------- //
// Accumulates the regions a change touched, merges the ones that overlap, and hands the
// canvas one repaint area.  When the merge count would exceed the cap the whole set
// collapses into a single bounding box: a full repaint is the safe fallback, and it is
// reported as `collapsed` rather than pretended to be a partial one.
class DamageTracker {
public:
    void SetMaxRects(std::size_t max_rects) { max_rects_ = max_rects < 1 ? 1 : max_rects; }
    void Add(const SceneRect& rect);
    void Clear();
    bool Empty() const { return rects_.empty(); }
    std::size_t InputRects() const { return input_rects_; }
    std::size_t RectCount() const { return rects_.size(); }
    bool Collapsed() const { return collapsed_; }
    // Merged regions, then reset.
    std::vector<SceneRect> Take();
    double Area() const;

private:
    std::vector<SceneRect> rects_;
    std::size_t max_rects_ = 32;
    std::size_t input_rects_ = 0;
    bool collapsed_ = false;
};

// --------------------------------------------------------------------------- //
// level of detail
// --------------------------------------------------------------------------- //
// Zooming out must never change what the graph *means*: the topology, the selection, the
// hit test and the diagnostics stay complete, and only decoration is dropped.
struct LodPolicy {
    double text_min_scale = 0.40;    // below this, labels are not drawn
    double detail_min_scale = 0.25;  // below this, pin stubs and bit rows collapse

    // 0 = everything, 1 = no text, 2 = no pin detail.
    int Level(double scale) const;
    bool DrawText(double scale) const { return scale >= text_min_scale; }
    bool DrawPinDetail(double scale) const { return scale >= detail_min_scale; }
};

// --------------------------------------------------------------------------- //
// draw list shared by both rendering backends
// --------------------------------------------------------------------------- //
// The geometry is built once, by CPU code, and consumed by whichever backend is active,
// so the wxGraphicsContext path and the wxGL path draw the same shapes from the same
// numbers.  Colours are RGBA, not wxColour, because this library must not depend on wx.
enum class DrawKind : int { quad = 0, line = 1, ellipse = 2 };

struct DrawItem {
    DrawKind kind = DrawKind::quad;
    std::uint32_t rgba = 0x000000ffu;
    std::uint32_t border_rgba = 0x00000000u;
    double x = 0.0, y = 0.0, w = 0.0, h = 0.0;   // quad / ellipse box
    double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;  // line
    double width = 1.0;
    bool rounded = false;
};

// A label the canvas wants drawn, in screen pixels.  Geometry goes through DrawBatch; text is a
// separate request because the two backends handle it completely differently (wx draws strings
// inline, GL needs an atlas), and because a label has a font, which a DrawItem does not.  Keeping
// the request in screen space is what makes both backends place labels identically.
struct TextRequest {
    double x = 0.0;
    double y = 0.0;
    std::string text;
    int px = 9;
    bool bold = false;
    bool italic = false;
    std::uint32_t rgba = 0x000000ffu;   // same packing as DrawItem
};

class DrawBatch {
public:
    void Reset();
    void Reserve(std::size_t items);
    std::size_t Size() const { return items_.size(); }
    const std::vector<DrawItem>& Items() const { return items_; }

    void AddQuad(double x, double y, double w, double h, std::uint32_t rgba,
                 double border_width = 0.0, std::uint32_t border_rgba = 0u,
                 bool rounded = false);
    void AddLine(double x0, double y0, double x1, double y1, std::uint32_t rgba,
                 double width);
    // The canvas routes every wire as two elbows; keeping it one call means the GL backend
    // receives three segments instead of one unsupported path primitive.
    void AddElbow(double x0, double y0, double x1, double y1, std::uint32_t rgba,
                  double width);
    void AddEllipse(double x, double y, double w, double h, std::uint32_t rgba);

    Json Stats() const;

private:
    std::vector<DrawItem> items_;
};

// RGBA helpers: the scene uses the same colour numbers as the wx path so a screenshot
// comparison between the two backends is meaningful.
constexpr std::uint32_t Rgba(std::uint8_t r, std::uint8_t g, std::uint8_t b,
                             std::uint8_t a = 255) {
    return (static_cast<std::uint32_t>(r) << 24) |
           (static_cast<std::uint32_t>(g) << 16) |
           (static_cast<std::uint32_t>(b) << 8) | static_cast<std::uint32_t>(a);
}

}  // namespace sigflow::graph_edit::perf

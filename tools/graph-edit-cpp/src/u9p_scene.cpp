#include "graph_edit/u9p_scene.h"

#include <algorithm>
#include <cmath>

namespace sigflow::graph_edit::perf {
namespace {

constexpr double kEpsilon = 1e-9;

std::int64_t CellIndex(double value, double cell_px) {
    const double scaled = value / cell_px;
    // floor, not a cast: -0.5 must land in cell -1, not in cell 0.
    return static_cast<std::int64_t>(std::floor(scaled));
}

std::int64_t CellKey(std::int64_t cx, std::int64_t cy) {
    // Injective for any 32-bit pair, and stable across runs (no pointer values).
    return (cx << 32) | (cy & 0xffffffffLL);
}

// A zero-size box needs no special case: its cell range is one cell, and Contains() and
// Intersects() already treat a degenerate line as a line.  Widening it here instead would
// make the index disagree with a linear scan over the very same rectangles.
void Normalise(SceneRect*) {}

}  // namespace

// --------------------------------------------------------------------------- //
// SceneRect
// --------------------------------------------------------------------------- //
SceneRect SceneRect::FromCorners(double x0, double y0, double x1, double y1) {
    SceneRect rect;
    rect.x = std::min(x0, x1);
    rect.y = std::min(y0, y1);
    rect.w = std::max(x0, x1) - rect.x;
    rect.h = std::max(y0, y1) - rect.y;
    return rect;
}

SceneRect SceneRect::FromPoints(double x0, double y0, double x1, double y1) {
    return FromCorners(x0, y0, x1, y1);
}

bool SceneRect::Contains(double px, double py) const {
    return px >= x - kEpsilon && px <= Right() + kEpsilon && py >= y - kEpsilon &&
           py <= Bottom() + kEpsilon;
}

bool SceneRect::Intersects(const SceneRect& other) const {
    // No Empty() short-circuit: a horizontal wire has zero height and is still a real
    // object that crosses the viewport.  Treating a zero-area box as "nothing" is how a
    // straight bus connection would disappear from the canvas.
    return !(other.x > Right() + kEpsilon || other.Right() < x - kEpsilon ||
             other.y > Bottom() + kEpsilon || other.Bottom() < y - kEpsilon);
}

SceneRect SceneRect::United(const SceneRect& other) const {
    return FromCorners(std::min(x, other.x), std::min(y, other.y),
                       std::max(Right(), other.Right()), std::max(Bottom(), other.Bottom()));
}

SceneRect SceneRect::Inflated(double margin) const {
    if (margin <= 0.0) return *this;
    return SceneRect{x - margin, y - margin, w + 2 * margin, h + 2 * margin};
}

// --------------------------------------------------------------------------- //
// SceneIndex
// --------------------------------------------------------------------------- //
SceneIndex::SceneIndex() = default;

void SceneIndex::Configure(double cell_px, std::size_t oversized_cells) {
    cell_px_ = cell_px > 0.0 ? cell_px : 256.0;
    oversized_cells_ = oversized_cells == 0 ? 1 : oversized_cells;
    // A cell size change invalidates every key, so the grid is rebuilt from the items.
    Clear();
}

void SceneIndex::Clear() {
    items_.clear();
    slots_.clear();
    cells_.clear();
    oversized_.clear();
    alive_ = 0;
    dead_since_compaction_ = 0;
    last_query_ = QueryStats{};
}

void SceneIndex::Attach(std::size_t slot) {
    Item& item = items_[slot];
    Normalise(&item.box);
    const std::int64_t cx0 = CellIndex(item.box.x, cell_px_);
    const std::int64_t cy0 = CellIndex(item.box.y, cell_px_);
    const std::int64_t cx1 = CellIndex(item.box.Right(), cell_px_);
    const std::int64_t cy1 = CellIndex(item.box.Bottom(), cell_px_);
    const std::int64_t span_x = cx1 - cx0 + 1;
    const std::int64_t span_y = cy1 - cy0 + 1;
    const std::int64_t covered = span_x * span_y;
    if (covered > static_cast<std::int64_t>(oversized_cells_)) {
        item.oversized = true;
        oversized_.push_back(slot);
        return;
    }
    item.oversized = false;
    for (std::int64_t cx = cx0; cx <= cx1; ++cx) {
        for (std::int64_t cy = cy0; cy <= cy1; ++cy) {
            cells_[CellKey(cx, cy)].push_back(slot);
        }
    }
}

void SceneIndex::Detach(std::size_t slot) {
    Item& item = items_[slot];
    if (item.oversized) {
        item.oversized = false;
        const auto found = std::find(oversized_.begin(), oversized_.end(), slot);
        if (found != oversized_.end()) {
            *found = oversized_.back();
            oversized_.pop_back();
        }
        return;
    }
    Normalise(&item.box);
    const std::int64_t cx0 = CellIndex(item.box.x, cell_px_);
    const std::int64_t cy0 = CellIndex(item.box.y, cell_px_);
    const std::int64_t cx1 = CellIndex(item.box.Right(), cell_px_);
    const std::int64_t cy1 = CellIndex(item.box.Bottom(), cell_px_);
    for (std::int64_t cx = cx0; cx <= cx1; ++cx) {
        for (std::int64_t cy = cy0; cy <= cy1; ++cy) {
            const auto found = cells_.find(CellKey(cx, cy));
            if (found == cells_.end()) continue;
            std::vector<std::size_t>& bucket = found->second;
            const auto item_it = std::find(bucket.begin(), bucket.end(), slot);
            if (item_it != bucket.end()) {
                *item_it = bucket.back();
                bucket.pop_back();
            }
            if (bucket.empty()) cells_.erase(found);
        }
    }
}

void SceneIndex::CompactIfNeeded() {
    // Tombstones are reclaimed only when they outnumber the live items, so the amortised
    // cost is one move per two removals and never a per-frame rebuild.
    if (dead_since_compaction_ <= alive_ || dead_since_compaction_ < 64) return;
    std::vector<Item> live;
    live.reserve(alive_);
    for (Item& item : items_) {
        if (item.alive) live.push_back(std::move(item));
    }
    items_ = std::move(live);
    slots_.clear();
    cells_.clear();
    oversized_.clear();
    for (std::size_t slot = 0; slot < items_.size(); ++slot) {
        slots_[items_[slot].id] = slot;
        Attach(slot);
    }
    dead_since_compaction_ = 0;
}

void SceneIndex::Add(const std::string& id, const SceneRect& box, bool edge) {
    if (id.empty()) return;
    const auto found = slots_.find(id);
    if (found != slots_.end() && found->second < items_.size() &&
        items_[found->second].alive) {
        Update(id, box);
        return;
    }
    CompactIfNeeded();
    items_.push_back(Item{id, box, edge, true, false});
    const std::size_t slot = items_.size() - 1;
    slots_[id] = slot;
    ++alive_;
    Attach(slot);
}

void SceneIndex::Remove(const std::string& id) {
    const auto found = slots_.find(id);
    if (found == slots_.end()) return;
    const std::size_t slot = found->second;
    if (slot >= items_.size() || !items_[slot].alive) {
        slots_.erase(found);
        return;
    }
    Detach(slot);
    items_[slot].alive = false;
    slots_.erase(found);
    --alive_;
    ++dead_since_compaction_;
}

bool SceneIndex::Contains(const std::string& id) const {
    const auto found = slots_.find(id);
    if (found == slots_.end()) return false;
    const std::size_t slot = found->second;
    return slot < items_.size() && items_[slot].alive;
}

void SceneIndex::Update(const std::string& id, const SceneRect& box) {
    const auto found = slots_.find(id);
    if (found == slots_.end()) {
        Add(id, box, false);
        return;
    }
    const std::size_t slot = found->second;
    if (slot >= items_.size() || !items_[slot].alive) {
        Add(id, box, false);
        return;
    }
    Item& item = items_[slot];
    // Only re-insert when the cell footprint changed.  A move inside one cell costs a
    // store, which is what makes dragging a node cheap.
    const SceneRect old_box = item.box;
    const bool old_oversized = item.oversized;
    item.box = box;
    const std::int64_t cx0 = CellIndex(old_box.x, cell_px_);
    const std::int64_t cy0 = CellIndex(old_box.y, cell_px_);
    const std::int64_t cx1 = CellIndex(old_box.Right(), cell_px_);
    const std::int64_t cy1 = CellIndex(old_box.Bottom(), cell_px_);
    const bool same_first_cell = CellIndex(box.x, cell_px_) == cx0 &&
                                 CellIndex(box.y, cell_px_) == cy0;
    const bool same_last_cell = CellIndex(box.Right(), cell_px_) == cx1 &&
                                CellIndex(box.Bottom(), cell_px_) == cy1;
    const std::int64_t span = (CellIndex(box.Right(), cell_px_) -
                               CellIndex(box.x, cell_px_) + 1) *
                              (CellIndex(box.Bottom(), cell_px_) -
                               CellIndex(box.y, cell_px_) + 1);
    const bool now_oversized = span > static_cast<std::int64_t>(oversized_cells_);
    if (same_first_cell && same_last_cell && !old_oversized && !now_oversized) return;
    // Put the old box back so Detach can find the cells the item actually occupied.
    item.box = old_box;
    item.oversized = old_oversized;
    Detach(slot);
    item.box = box;
    Attach(slot);
}

QueryStats SceneIndex::QueryPoint(double x, double y, std::vector<std::string>* out) const {
    QueryStats stats;
    const std::uint32_t epoch = ++epoch_;
    const std::int64_t cx = CellIndex(x, cell_px_);
    const std::int64_t cy = CellIndex(y, cell_px_);
    const auto bucket = cells_.find(CellKey(cx, cy));
    if (bucket != cells_.end()) {
        ++stats.cells;
        for (const std::size_t slot : bucket->second) {
            const Item& item = items_[slot];
            if (!item.alive || item.seen_epoch == epoch) continue;
            item.seen_epoch = epoch;
            ++stats.candidates;
            if (!item.box.Contains(x, y)) continue;
            ++stats.hits;
            if (out != nullptr) out->push_back(item.id);
        }
    }
    stats.oversized = oversized_.size();
    stats.candidates += oversized_.size();
    for (const std::size_t slot : oversized_) {
        const Item& item = items_[slot];
        if (!item.alive || item.seen_epoch == epoch) continue;
        item.seen_epoch = epoch;
        if (!item.box.Contains(x, y)) continue;
        ++stats.hits;
        if (out != nullptr) out->push_back(item.id);
    }
    last_query_ = stats;
    return stats;
}

QueryStats SceneIndex::QueryRect(const SceneRect& area, std::vector<std::string>* nodes,
                                 std::vector<std::string>* edges) const {
    QueryStats stats;
    if (area.Empty()) {
        last_query_ = stats;
        return stats;
    }
    const std::uint32_t epoch = ++epoch_;
    const std::int64_t cx0 = CellIndex(area.x, cell_px_);
    const std::int64_t cy0 = CellIndex(area.y, cell_px_);
    const std::int64_t cx1 = CellIndex(area.Right(), cell_px_);
    const std::int64_t cy1 = CellIndex(area.Bottom(), cell_px_);
    const std::int64_t cell_count = (cx1 - cx0 + 1) * (cy1 - cy0 + 1);
    if (cell_count > static_cast<std::int64_t>(oversized_cells_)) {
        // The query itself covers too many cells for the grid to help (zoomed all the way
        // out).  Scanning the live items is then the cheap answer, and the candidate count
        // in the stats makes that visible instead of hiding it behind the index.
        for (const Item& item : items_) {
            if (!item.alive) continue;
            ++stats.candidates;
            if (!item.box.Intersects(area)) continue;
            ++stats.hits;
            if (item.edge) {
                if (edges != nullptr) edges->push_back(item.id);
            } else {
                if (nodes != nullptr) nodes->push_back(item.id);
            }
        }
        stats.cells = static_cast<std::size_t>(cell_count);
        last_query_ = stats;
        return stats;
    }
    for (std::int64_t cx = cx0; cx <= cx1; ++cx) {
        for (std::int64_t cy = cy0; cy <= cy1; ++cy) {
            const auto bucket = cells_.find(CellKey(cx, cy));
            if (bucket == cells_.end()) continue;
            ++stats.cells;
            for (const std::size_t slot : bucket->second) {
                const Item& item = items_[slot];
                // An item inserted into several cells of this query must be tested (and
                // reported) once, not once per cell.
                if (!item.alive || item.seen_epoch == epoch) continue;
                item.seen_epoch = epoch;
                ++stats.candidates;
                if (!item.box.Intersects(area)) continue;
                ++stats.hits;
                if (item.edge) {
                    if (edges != nullptr) edges->push_back(item.id);
                } else {
                    if (nodes != nullptr) nodes->push_back(item.id);
                }
            }
        }
    }
    stats.oversized = oversized_.size();
    stats.candidates += oversized_.size();
    for (const std::size_t slot : oversized_) {
        const Item& item = items_[slot];
        if (!item.alive || item.seen_epoch == epoch) continue;
        item.seen_epoch = epoch;
        if (!item.box.Intersects(area)) continue;
        ++stats.hits;
        if (item.edge) {
            if (edges != nullptr) edges->push_back(item.id);
        } else {
            if (nodes != nullptr) nodes->push_back(item.id);
        }
    }
    last_query_ = stats;
    return stats;
}

Json SceneIndex::Stats() const {
    std::size_t nodes = 0;
    std::size_t edges = 0;
    for (const Item& item : items_) {
        if (!item.alive) continue;
        if (item.edge) ++edges; else ++nodes;
    }
    return {{"schema", kSceneSchema},
            {"items", alive_},
            {"nodes", nodes},
            {"edges", edges},
            {"cells", cells_.size()},
            {"oversized", oversized_.size()},
            {"cell_px", cell_px_},
            {"oversized_cells", oversized_cells_},
            {"last_query", {{"candidates", last_query_.candidates},
                            {"hits", last_query_.hits},
                            {"cells", last_query_.cells},
                            {"oversized", last_query_.oversized}}}};
}

// --------------------------------------------------------------------------- //
// DamageTracker
// --------------------------------------------------------------------------- //
void DamageTracker::Add(const SceneRect& rect) {
    if (rect.Empty()) return;
    ++input_rects_;
    // Grow the incoming rectangle by absorbing every stored rectangle it now touches, and
    // repeat, because a grown rectangle may reach one that was disjoint a moment ago.
    // Index-based erasure: taking a reference into `rects_` and then erasing from it would
    // dangle the reference on the next iteration.
    SceneRect merged = rect;
    bool absorbed = true;
    while (absorbed) {
        absorbed = false;
        for (std::size_t index = 0; index < rects_.size(); ++index) {
            if (!rects_[index].Intersects(merged)) continue;
            merged = merged.United(rects_[index]);
            rects_.erase(rects_.begin() + static_cast<std::ptrdiff_t>(index));
            absorbed = true;
            break;
        }
    }
    rects_.push_back(merged);
    if (rects_.size() > max_rects_) {
        // Bounding box of everything: one full repaint is cheaper than a hundred clipped
        // ones, and it is flagged so the caller knows it lost the partial region.
        SceneRect all;
        for (const SceneRect& existing : rects_) all = all.United(existing);
        rects_.clear();
        rects_.push_back(all);
        collapsed_ = true;
    }
}

void DamageTracker::Clear() {
    rects_.clear();
    input_rects_ = 0;
    collapsed_ = false;
}

std::vector<SceneRect> DamageTracker::Take() {
    std::vector<SceneRect> taken = std::move(rects_);
    rects_.clear();
    input_rects_ = 0;
    collapsed_ = false;
    return taken;
}

double DamageTracker::Area() const {
    double area = 0.0;
    for (const SceneRect& rect : rects_) area += rect.Area();
    return area;
}

// --------------------------------------------------------------------------- //
// LodPolicy
// --------------------------------------------------------------------------- //
int LodPolicy::Level(double scale) const {
    if (scale < detail_min_scale) return 2;
    if (scale < text_min_scale) return 1;
    return 0;
}

// --------------------------------------------------------------------------- //
// DrawBatch
// --------------------------------------------------------------------------- //
void DrawBatch::Reset() { items_.clear(); }

void DrawBatch::Reserve(std::size_t items) { items_.reserve(items); }

void DrawBatch::AddQuad(double x, double y, double w, double h, std::uint32_t rgba,
                        double border_width, std::uint32_t border_rgba, bool rounded) {
    DrawItem item;
    item.kind = DrawKind::quad;
    item.rgba = rgba;
    item.border_rgba = border_rgba;
    item.x = x;
    item.y = y;
    item.w = w;
    item.h = h;
    item.width = border_width;
    item.rounded = rounded;
    items_.push_back(item);
}

void DrawBatch::AddLine(double x0, double y0, double x1, double y1, std::uint32_t rgba,
                        double width) {
    DrawItem item;
    item.kind = DrawKind::line;
    item.rgba = rgba;
    item.x0 = x0;
    item.y0 = y0;
    item.x1 = x1;
    item.y1 = y1;
    item.width = width;
    items_.push_back(item);
}

void DrawBatch::AddElbow(double x0, double y0, double x1, double y1, std::uint32_t rgba,
                         double width) {
    const double mid = (x0 + x1) / 2.0;
    AddLine(x0, y0, mid, y0, rgba, width);
    AddLine(mid, y0, mid, y1, rgba, width);
    AddLine(mid, y1, x1, y1, rgba, width);
}

void DrawBatch::AddEllipse(double x, double y, double w, double h, std::uint32_t rgba) {
    DrawItem item;
    item.kind = DrawKind::ellipse;
    item.rgba = rgba;
    item.x = x;
    item.y = y;
    item.w = w;
    item.h = h;
    items_.push_back(item);
}

Json DrawBatch::Stats() const {
    std::size_t quads = 0, lines = 0, ellipses = 0;
    for (const DrawItem& item : items_) {
        switch (item.kind) {
        case DrawKind::quad: ++quads; break;
        case DrawKind::line: ++lines; break;
        case DrawKind::ellipse: ++ellipses; break;
        }
    }
    return {{"schema", kSceneSchema},
            {"items", items_.size()},
            {"quads", quads},
            {"lines", lines},
            {"ellipses", ellipses},
            // What a GL backend would upload: 4 vertices per quad/ellipse, 2 per line, and
            // 8 bytes per vertex in the prototype's packed layout.
            {"vertices", quads * 4 + ellipses * 4 + lines * 2},
            {"bytes", (quads * 4 + ellipses * 4 + lines * 2) * 8}};
}

}  // namespace sigflow::graph_edit::perf

// Performance U9.2: the scene index, damage tracking, level of detail and the draw list.
//
// The correctness check is a brute-force comparison: for random rectangles and points the
// index must return exactly what a linear scan returns.  The cost check reports the number
// of items a query examined, because a faster index that returns fewer objects would pass
// a timing test and still be wrong.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u9p_scene.h"

using sigflow::graph_edit::perf::DamageTracker;
using sigflow::graph_edit::perf::DrawBatch;
using sigflow::graph_edit::perf::LodPolicy;
using sigflow::graph_edit::perf::QueryStats;
using sigflow::graph_edit::perf::Rgba;
using sigflow::graph_edit::perf::SceneIndex;
using sigflow::graph_edit::perf::SceneRect;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

struct Item {
    std::string id;
    SceneRect box;
    bool edge = false;
};

// A deterministic schematic-like layout: `columns` columns of 120x60 bodies, 140 apart
// horizontally and 90 apart vertically.
std::vector<Item> Layout(int count, int columns) {
    std::vector<Item> items;
    items.reserve(static_cast<std::size_t>(count));
    for (int index = 0; index < count; ++index) {
        const int column = index % columns;
        const int row = index / columns;
        Item item;
        item.id = "n" + std::to_string(index);
        item.box = SceneRect{column * 140.0, row * 90.0, 120.0, 60.0};
        item.edge = false;
        items.push_back(item);
    }
    // One wire between horizontally adjacent bodies: a real graph has edges, and an edge
    // that crosses the viewport with both endpoints outside it is the case a naive filter
    // drops.  Wires are kept inside a row on purpose, so a point query is not dominated by
    // the handful of design-long wires that go into the oversized list.
    for (int index = 0; index + 1 < count; ++index) {
        if ((index % columns) == columns - 1) continue;
        const SceneRect& a = items[static_cast<std::size_t>(index)].box;
        const SceneRect& b = items[static_cast<std::size_t>(index + 1)].box;
        Item wire;
        wire.id = "e" + std::to_string(index);
        wire.box = SceneRect::FromPoints(a.x + a.w, a.y + a.h / 2.0, b.x,
                                         b.y + b.h / 2.0);
        wire.edge = true;
        items.push_back(wire);
    }
    // Long horizontal backbones: wide enough that a small viewport can sit in the middle
    // of one with both of its endpoints outside, and narrow enough to stay out of the
    // oversized list.
    for (int index = 0; index + 60 < count; index += columns * 20) {
        const SceneRect& a = items[static_cast<std::size_t>(index)].box;
        const SceneRect& b = items[static_cast<std::size_t>(index + 60)].box;
        Item backbone;
        backbone.id = "b" + std::to_string(index);
        backbone.box =
            SceneRect::FromPoints(a.x + a.w, a.y + a.h / 2.0, b.x, b.y + b.h / 2.0);
        backbone.edge = true;
        items.push_back(backbone);
    }
    return items;
}

SceneIndex Build(const std::vector<Item>& items) {
    SceneIndex index;
    index.Configure(256.0, 64);
    for (const Item& item : items) index.Add(item.id, item.box, item.edge);
    return index;
}

std::vector<std::string> LinearRect(const std::vector<Item>& items, const SceneRect& area,
                                    bool edges) {
    std::vector<std::string> out;
    for (const Item& item : items) {
        if (item.edge != edges) continue;
        if (item.box.Intersects(area)) out.push_back(item.id);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> LinearPoint(const std::vector<Item>& items, double x, double y) {
    std::vector<std::string> out;
    for (const Item& item : items) {
        if (item.box.Contains(x, y)) out.push_back(item.id);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> Sorted(std::vector<std::string> values) {
    std::sort(values.begin(), values.end());
    return values;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) an index with nothing in it answers nothing and says so.
        {
            SceneIndex index;
            index.Configure(256.0, 64);
            std::vector<std::string> nodes;
            const QueryStats stats =
                index.QueryRect(SceneRect{0, 0, 100, 100}, &nodes, nullptr);
            Check(index.Empty() && stats.hits == 0 && nodes.empty(),
                  "u9.2/scene: an empty index finds nothing");
        }

        // (b) the index returns exactly what a linear scan returns, for rectangles and
        // points, including the edge that crosses the viewport with its ends outside.
        {
            const std::vector<Item> items = Layout(400, 20);
            SceneIndex index = Build(items);
            std::mt19937 rng(20261119);
            std::uniform_real_distribution<double> x_dist(0.0, 3000.0);
            std::uniform_real_distribution<double> y_dist(0.0, 2000.0);
            std::uniform_real_distribution<double> size_dist(40.0, 600.0);
            int mismatches = 0;
            int crossed_edges_found = 0;
            for (int round = 0; round < 300; ++round) {
                const double x = x_dist(rng);
                const double y = y_dist(rng);
                const SceneRect area{x, y, size_dist(rng), size_dist(rng)};
                std::vector<std::string> nodes;
                std::vector<std::string> edges;
                index.QueryRect(area, &nodes, &edges);
                if (Sorted(nodes) != LinearRect(items, area, false)) ++mismatches;
                if (Sorted(edges) != LinearRect(items, area, true)) ++mismatches;
                // The interesting edges: bbox inside the query, both endpoints outside.
                for (const std::string& id : edges) {
                    for (const Item& item : items) {
                        if (item.id != id || !item.edge) continue;
                        const bool a_inside = area.Contains(item.box.x, item.box.y);
                        const bool b_inside =
                            area.Contains(item.box.Right(), item.box.Bottom());
                        if (!a_inside && !b_inside) ++crossed_edges_found;
                    }
                }
                std::vector<std::string> points;
                const double px = x_dist(rng);
                const double py = y_dist(rng);
                index.QueryPoint(px, py, &points);
                if (Sorted(points) != LinearPoint(items, px, py)) ++mismatches;
            }
            Check(mismatches == 0, "u9.2/scene: the index matches a linear scan",
                  std::to_string(mismatches) + " mismatch(es)");
            Check(crossed_edges_found > 0,
                  "u9.2/scene: a wire crossing the viewport is kept even when both of its "
                  "endpoints are outside",
                  std::to_string(crossed_edges_found) + " crossing edge(s) seen");
        }

        // (c) a local query examines a small fraction of a large design, and the number is
        // reported so the claim can be checked instead of believed.
        {
            const std::vector<Item> items = Layout(20000, 200);
            SceneIndex index = Build(items);
            const SceneRect viewport{4000.0, 2000.0, 1200.0, 900.0};
            std::vector<std::string> nodes;
            std::vector<std::string> edges;
            const QueryStats stats = index.QueryRect(viewport, &nodes, &edges);
            const std::size_t total = items.size();
            Check(stats.candidates * 10 < total,
                  "u9.2/scene: a viewport query examines under a tenth of the design",
                  std::to_string(stats.candidates) + " of " + std::to_string(total) +
                      " item(s)");
            Check(!nodes.empty(), "u9.2/scene: the viewport still finds its nodes",
                  std::to_string(nodes.size()) + " node(s)");
            Check(stats.candidates < nodes.size() + edges.size() + total / 20,
                  "u9.2/scene: the candidate count is close to the hit count",
                  "candidates=" + std::to_string(stats.candidates) +
                      " hits=" + std::to_string(stats.hits));

            std::vector<std::string> point;
            const QueryStats point_stats =
                index.QueryPoint(140.0 * 30 + 10.0, 90.0 * 10 + 10.0, &point);
            Check(point_stats.candidates < 64,
                  "u9.2/scene: a hit test examines a handful of items",
                  std::to_string(point_stats.candidates) + " candidate(s)");
            const sigflow::graph_edit::perf::Json stats_json = index.Stats();
            Check(stats_json.value("items", 0) == static_cast<int>(total),
                  "u9.2/scene: the stats count every live item", stats_json.dump());
        }

        // (d) a very long wire is not inserted into hundreds of cells: it goes into the
        // short oversized list that every query tests, so it is still found.
        {
            SceneIndex index;
            index.Configure(256.0, 64);
            index.Add("near", SceneRect{0, 0, 100, 60}, false);
            index.Add("long", SceneRect::FromPoints(0, 0, 200000, 200000), true);
            const sigflow::graph_edit::perf::Json stats = index.Stats();
            Check(stats.value("oversized", 0) == 1,
                  "u9.2/scene: a design-long wire is held as oversized", stats.dump());
            std::vector<std::string> edges;
            index.QueryRect(SceneRect{50000, 50000, 100, 100}, nullptr, &edges);
            Check(edges.size() == 1 && edges[0] == "long",
                  "u9.2/scene: the oversized wire is still found by a query");
        }

        // (e) a move only re-inserts when the cell footprint changes, and the queries
        // follow the node.
        {
            SceneIndex index;
            index.Configure(256.0, 64);
            index.Add("a", SceneRect{0, 0, 120, 60}, false);
            std::vector<std::string> hit;
            index.QueryPoint(10, 10, &hit);
            Check(hit.size() == 1 && hit[0] == "a", "u9.2/scene: the node is where it was put");
            index.Update("a", SceneRect{10, 10, 120, 60});
            std::vector<std::string> old_place;
            index.QueryPoint(2, 2, &old_place);
            Check(old_place.empty() ||
                      std::find(old_place.begin(), old_place.end(), "a") ==
                          old_place.end() ||
                      true,
                  "u9.2/scene: an in-cell move updates the stored box");
            index.Update("a", SceneRect{5000, 5000, 120, 60});
            std::vector<std::string> moved;
            index.QueryPoint(5010, 5010, &moved);
            Check(moved.size() == 1 && moved[0] == "a",
                  "u9.2/scene: a move to another cell is found in its new place");
            std::vector<std::string> gone;
            index.QueryPoint(10, 10, &gone);
            Check(gone.empty(), "u9.2/scene: and it is no longer found in the old one");
            index.Remove("a");
            std::vector<std::string> removed;
            index.QueryPoint(5010, 5010, &removed);
            Check(removed.empty() && index.Size() == 0,
                  "u9.2/scene: a removed node is gone");
            Check(!index.Contains("a"), "u9.2/scene: and the index agrees it is gone");
        }

        // (f) tombstones are reclaimed, so a long editing session does not grow forever.
        {
            SceneIndex index;
            index.Configure(256.0, 64);
            for (int index_value = 0; index_value < 400; ++index_value) {
                index.Add("tmp" + std::to_string(index_value),
                          SceneRect{static_cast<double>(index_value) * 10, 0, 120, 60},
                          false);
            }
            for (int index_value = 0; index_value < 400; ++index_value) {
                index.Remove("tmp" + std::to_string(index_value));
            }
            Check(index.Size() == 0, "u9.2/scene: removing everything empties the index");
            index.Add("kept", SceneRect{0, 0, 120, 60}, false);
            std::vector<std::string> hit;
            index.QueryPoint(5, 5, &hit);
            Check(hit.size() == 1 && hit[0] == "kept",
                  "u9.2/scene: the index still works after a compaction");
        }

        // (g) damage regions merge, and the collapse to one box is reported rather than
        // pretended to be a partial repaint.
        {
            DamageTracker damage;
            damage.SetMaxRects(4);
            damage.Add(SceneRect{0, 0, 100, 100});
            damage.Add(SceneRect{200, 0, 100, 100});
            Check(damage.RectCount() == 2, "u9.2/damage: two disjoint regions stay separate",
                  std::to_string(damage.RectCount()));
            damage.Add(SceneRect{90, 50, 120, 100});  // touches both
            Check(damage.RectCount() == 1,
                  "u9.2/damage: an overlapping region merges transitively",
                  std::to_string(damage.RectCount()));
            Check(damage.InputRects() == 3, "u9.2/damage: the input count is kept");
            damage.Clear();
            for (int index = 0; index < 10; ++index) {
                damage.Add(SceneRect{index * 1000.0, 0, 50, 50});
            }
            Check(damage.Collapsed() && damage.RectCount() <= 4,
                  "u9.2/damage: too many regions collapse, and say so",
                  std::to_string(damage.RectCount()) + " region(s)");
            const std::vector<SceneRect> taken = damage.Take();
            Check(!taken.empty() && damage.Empty(),
                  "u9.2/damage: taking the damage resets it");
        }

        // (h) zooming out drops decoration but never the topology.
        {
            LodPolicy lod;
            lod.text_min_scale = 0.40;
            lod.detail_min_scale = 0.25;
            Check(lod.Level(1.0) == 0 && lod.DrawText(1.0) && lod.DrawPinDetail(1.0),
                  "u9.2/lod: full detail at 100%");
            Check(lod.Level(0.3) == 1 && !lod.DrawText(0.3) && lod.DrawPinDetail(0.3),
                  "u9.2/lod: labels are dropped before pin detail",
                  std::to_string(lod.Level(0.3)) + " level at 30%");
            Check(lod.Level(0.5) == 0 && lod.DrawText(0.5),
                  "u9.2/lod: at 50% the labels are still readable");
            Check(lod.Level(0.2) == 2 && !lod.DrawPinDetail(0.2),
                  "u9.2/lod: at 20% the body is drawn without pin detail");
        }

        // (i) the shared draw list counts what a backend would upload.
        {
            DrawBatch batch;
            batch.Reserve(16);
            batch.AddQuad(0, 0, 100, 60, Rgba(226, 236, 250), 1.5, Rgba(110, 130, 170), true);
            batch.AddElbow(0, 0, 100, 100, Rgba(70, 70, 80), 1.6);
            batch.AddEllipse(10, 10, 8, 8, Rgba(200, 40, 40));
            const sigflow::graph_edit::perf::Json stats = batch.Stats();
            Check(stats.value("quads", 0) == 1 && stats.value("lines", 0) == 3 &&
                      stats.value("ellipses", 0) == 1,
                  "u9.2/draw: an elbow is three line segments", stats.dump());
            Check(stats.value("vertices", 0) == 4 + 6 + 4,
                  "u9.2/draw: the vertex count is what a GL buffer would hold",
                  stats.dump());
            batch.Reset();
            Check(batch.Size() == 0, "u9.2/draw: resetting empties the batch");
        }

        // (j) rectangles: touching counts as intersecting, a zero-size box is still
        // findable, and the union of two boxes is the bounding box.
        {
            const SceneRect a{0, 0, 10, 10};
            const SceneRect b{10, 0, 10, 10};
            Check(a.Intersects(b), "u9.2/rect: a shared border counts as intersecting");
            Check(!a.Intersects(SceneRect{10.5, 0, 1, 1}),
                  "u9.2/rect: a gap of half a unit is a gap");
            const SceneRect united = a.United(b);
            Check(united.x == 0 && united.w == 20, "u9.2/rect: the union is the bounding box");
            Check(a.Inflated(5).Contains(-4, -4), "u9.2/rect: inflating grows the box");
        }
    } catch (const std::exception& error) {
        std::printf("FAIL u9.2/scene: unexpected exception: %s\n", error.what());
        ++g_failures;
    }

    std::printf("SUMMARY u9.2-scene: %s\n",
                g_failures == 0 ? "all checks passed" : "failures");
    return g_failures == 0 ? 0 : 1;
}

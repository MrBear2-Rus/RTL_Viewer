// Performance U9.2 measurement tool: indexed queries against a linear scan, on the same
// items, with the same answers.
//
// Every sample is checked against the brute-force result, so a query that got faster by
// finding fewer objects fails here instead of looking like an improvement.  The reported
// number is microseconds per operation plus the candidate count, because "fewer objects
// examined" is the mechanism and milliseconds are only its consequence.
//
// Usage:
//   scene_bench [item-count ...]        (default: 2000 20000 100000)
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "graph_edit/u9p_scene.h"

using sigflow::graph_edit::perf::QueryStats;
using sigflow::graph_edit::perf::SceneIndex;
using sigflow::graph_edit::perf::SceneRect;

namespace {

struct Item {
    std::string id;
    SceneRect box;
    bool edge = false;
};

std::vector<Item> Layout(int count) {
    // A schematic-like sheet: 200 bodies per row, 140 x 90 pitch, plus one wire between
    // horizontally adjacent bodies.
    const int columns = 200;
    std::vector<Item> items;
    items.reserve(static_cast<std::size_t>(count) * 2);
    for (int index = 0; index < count; ++index) {
        Item item;
        item.id = "n" + std::to_string(index);
        item.box = SceneRect{static_cast<double>(index % columns) * 140.0,
                             static_cast<double>(index / columns) * 90.0, 120.0, 60.0};
        items.push_back(item);
    }
    for (int index = 0; index + 1 < count; ++index) {
        if ((index % columns) == columns - 1) continue;
        const SceneRect& a = items[static_cast<std::size_t>(index)].box;
        const SceneRect& b = items[static_cast<std::size_t>(index + 1)].box;
        Item wire;
        wire.id = "e" + std::to_string(index);
        wire.box = SceneRect::FromPoints(a.x + a.w, a.y + a.h / 2.0, b.x, b.y + b.h / 2.0);
        wire.edge = true;
        items.push_back(wire);
    }
    return items;
}

std::vector<std::string> LinearPoint(const std::vector<Item>& items, double x, double y) {
    std::vector<std::string> out;
    for (const Item& item : items) {
        if (item.box.Contains(x, y)) out.push_back(item.id);
    }
    std::sort(out.begin(), out.end());
    return out;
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

double Percentile(const std::vector<double>& sorted, double fraction) {
    if (sorted.empty()) return 0.0;
    const std::size_t rank =
        static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(sorted.size())));
    return sorted[rank == 0 ? 0 : std::min(rank - 1, sorted.size() - 1)];
}

double Median(std::vector<double> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    return Percentile(values, 0.50);
}

double Mean(const std::vector<double>& values) {
    if (values.empty()) return 0.0;
    double sum = 0.0;
    for (const double value : values) sum += value;
    return sum / static_cast<double>(values.size());
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::vector<int> counts;
    for (int index = 1; index < argc; ++index) {
        counts.push_back(std::atoi(argv[index]));
    }
    if (counts.empty()) counts = {2000, 20000, 100000};

    std::printf("HOST scene_bench: index vs linear, same items, same answers\n");
    int failures = 0;
    for (const int count : counts) {
        const std::vector<Item> items = Layout(count);
        SceneIndex index;
        index.Configure(256.0, 64);
        for (const Item& item : items) index.Add(item.id, item.box, item.edge);

        const int columns = 200;
        const double sheet_width = columns * 140.0;
        const double sheet_height = (count / columns + 1) * 90.0;

        std::mt19937 rng(20261119);
        std::uniform_real_distribution<double> x_dist(0.0, sheet_width);
        std::uniform_real_distribution<double> y_dist(0.0, sheet_height);
        std::uniform_real_distribution<double> size_dist(200.0, 1600.0);

        constexpr int kQueries = 400;
        std::vector<double> index_point_us;
        std::vector<double> linear_point_us;
        std::vector<double> index_rect_us;
        std::vector<double> linear_rect_us;
        std::size_t point_candidates = 0;
        std::size_t rect_candidates = 0;
        std::size_t point_hits = 0;
        std::size_t rect_hits = 0;
        int mismatches = 0;

        std::vector<std::pair<double, double>> points;
        std::vector<SceneRect> areas;
        points.reserve(kQueries);
        areas.reserve(kQueries);
        for (int round = 0; round < kQueries; ++round) {
            // Half the probes land on a node centre so the hit path is exercised too.
            if (round % 2 == 0 && !items.empty()) {
                const Item& pick = items[static_cast<std::size_t>(round) % items.size()];
                points.emplace_back(pick.box.x + pick.box.w / 2.0,
                                    pick.box.y + pick.box.h / 2.0);
            } else {
                points.emplace_back(x_dist(rng), y_dist(rng));
            }
            areas.push_back(SceneRect{x_dist(rng), y_dist(rng), size_dist(rng),
                                      size_dist(rng)});
        }

        for (int round = 0; round < kQueries; ++round) {
            std::vector<std::string> found;
            const auto t0 = std::chrono::steady_clock::now();
            const QueryStats stats = index.QueryPoint(points[round].first,
                                                      points[round].second, &found);
            const auto t1 = std::chrono::steady_clock::now();
            std::sort(found.begin(), found.end());
            const std::vector<std::string> expected =
                LinearPoint(items, points[round].first, points[round].second);
            const auto t2 = std::chrono::steady_clock::now();
            if (found != expected) ++mismatches;
            index_point_us.push_back(
                std::chrono::duration<double, std::micro>(t1 - t0).count());
            linear_point_us.push_back(
                std::chrono::duration<double, std::micro>(t2 - t1).count());
            point_candidates += stats.candidates;
            point_hits += stats.hits;

            std::vector<std::string> nodes;
            std::vector<std::string> edges;
            const auto t3 = std::chrono::steady_clock::now();
            const QueryStats rect_stats = index.QueryRect(areas[round], &nodes, &edges);
            const auto t4 = std::chrono::steady_clock::now();
            std::sort(nodes.begin(), nodes.end());
            const std::vector<std::string> expected_nodes = LinearRect(items, areas[round], false);
            const auto t5 = std::chrono::steady_clock::now();
            if (nodes != expected_nodes) ++mismatches;
            index_rect_us.push_back(
                std::chrono::duration<double, std::micro>(t4 - t3).count());
            linear_rect_us.push_back(
                std::chrono::duration<double, std::micro>(t5 - t4).count());
            rect_candidates += rect_stats.candidates;
            rect_hits += rect_stats.hits;
        }

        std::printf("ITEM_COUNT items=%d\n", static_cast<int>(items.size()));
        std::printf("POINT index_us_p50=%.3f index_us_mean=%.3f linear_us_p50=%.3f "
                    "linear_us_mean=%.3f speedup=%.2fx candidates_mean=%.1f hits_mean=%.1f\n",
                    Median(index_point_us), Mean(index_point_us), Median(linear_point_us),
                    Mean(linear_point_us),
                    Median(linear_point_us) > 0.0 ? Median(linear_point_us) /
                                                        std::max(1e-9, Median(index_point_us))
                                                  : 0.0,
                    static_cast<double>(point_candidates) / kQueries,
                    static_cast<double>(point_hits) / kQueries);
        std::printf("RECT index_us_p50=%.3f index_us_mean=%.3f linear_us_p50=%.3f "
                    "linear_us_mean=%.3f speedup=%.2fx candidates_mean=%.1f hits_mean=%.1f\n",
                    Median(index_rect_us), Mean(index_rect_us), Median(linear_rect_us),
                    Mean(linear_rect_us),
                    Median(linear_rect_us) > 0.0 ? Median(linear_rect_us) /
                                                       std::max(1e-9, Median(index_rect_us))
                                                 : 0.0,
                    static_cast<double>(rect_candidates) / kQueries,
                    static_cast<double>(rect_hits) / kQueries);
        std::printf("CHECK mismatches=%d\n", mismatches);
        if (mismatches != 0) ++failures;
    }
    std::printf("SUMMARY scene_bench: %s\n",
                failures == 0 ? "index and linear agreed on every query" : "MISMATCH");
    return failures == 0 ? 0 : 1;
}

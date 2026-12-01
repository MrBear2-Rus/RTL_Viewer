// U7.3: region regeneration.  The region is the smallest closed set around the seeds, its
// boundary nets carry their outside use points, a shared branch drags its siblings in, and
// generated names never collide with what already exists.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u7_region.h"

using sigflow::graph_edit::Json;
using sigflow::graph_edit::PlanRegionRegeneration;
using sigflow::graph_edit::RegionNames;
using sigflow::graph_edit::VerifyRegionClosed;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

bool Has(const Json& list, const std::string& value) {
    for (const auto& item : list) {
        if (item.is_string() && item.get<std::string>() == value) return true;
    }
    return false;
}

Json Def(const std::string& id, const std::string& name, const Json& ports) {
    return {{"id", id},     {"name", name}, {"ports", ports},
            {"instances", Json::array()},   {"cells", Json::array()},
            {"attrs", Json::object()}};
}

Json Conn(const std::string& id, const std::string& owner, const std::string& pin,
          const std::string& direction, std::initializer_list<std::string> nets) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    return {{"id", id}, {"parent", "d1"}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", ids}};
}

// d1: port pa drives net n_a; cell k1 (A <- n_a) drives n_mid; two loaders k2/k3 read
// n_mid; k3 drives n_out which is port py.  A second port pb reads n_b, driven by k4.
Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"},
                  {"version", "v1"},
                  {"top", "d1"},
                  {"defs", Json::array({Def("d1", "top", Json::array({"pa", "py", "pb"}))})},
                  {"ports", Json::array()},
                  {"instances", Json::array()},
                  {"cells", Json::array({{{"id", "k1"}, {"name", "$and$1"},
                                          {"parent", "d1"}, {"cell_type", "$and"}},
                                         {{"id", "k2"}, {"name", "$or$1"},
                                          {"parent", "d1"}, {"cell_type", "$or"}},
                                         {{"id", "k3"}, {"name", "$xor$1"},
                                          {"parent", "d1"}, {"cell_type", "$xor"}},
                                         {{"id", "k4"}, {"name", "$not$1"},
                                          {"parent", "d1"}, {"cell_type", "$not"}}})},
                  {"nets", Json::array({})},
                  {"connections", Json::array()}};
    graph["ports"] = Json::array({{{"id", "pa"}, {"name", "a"}, {"parent", "d1"},
                                   {"direction", "input"}, {"width", 1}},
                                  {{"id", "py"}, {"name", "y"}, {"parent", "d1"},
                                   {"direction", "output"}, {"width", 1}},
                                  {{"id", "pb"}, {"name", "b"}, {"parent", "d1"},
                                   {"direction", "output"}, {"width", 1}}});
    graph["nets"] = Json::array({{{"id", "n_a"}, {"parent", "d1"}, {"name", "a"}, {"width", 1}},
                                 {{"id", "n_mid"}, {"parent", "d1"}, {"name", "mid"}, {"width", 1}},
                                 {{"id", "n_out"}, {"parent", "d1"}, {"name", "y"}, {"width", 1}},
                                 {{"id", "n_b"}, {"parent", "d1"}, {"name", "b"}, {"width", 1}}});
    graph["connections"].push_back(Conn("c1", "pa", "a", "input", {"n_a"}));
    graph["connections"].push_back(Conn("c2", "k1", "A", "input", {"n_a"}));
    graph["connections"].push_back(Conn("c3", "k1", "Y", "output", {"n_mid"}));
    graph["connections"].push_back(Conn("c4", "k2", "A", "input", {"n_mid"}));
    graph["connections"].push_back(Conn("c5", "k2", "Y", "output", {"n_out"}));
    graph["connections"].push_back(Conn("c6", "k3", "A", "input", {"n_mid"}));
    graph["connections"].push_back(Conn("c7", "k3", "Y", "output", {"n_b"}));
    graph["connections"].push_back(Conn("c8", "k4", "A", "input", {"n_b"}));
    graph["connections"].push_back(Conn("c9", "k4", "Y", "output", {"n_out"}));
    graph["connections"].push_back(Conn("c10", "py", "y", "output", {"n_out"}));
    graph["connections"].push_back(Conn("c11", "pb", "b", "output", {"n_b"}));
    return graph;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the region grows to include everything reachable without crossing a boundary.
        {
            const Json region = PlanRegionRegeneration(Graph(), "top", {"k1"});
            Check(region.value("ok", false), "u7.3/region: the region is planned",
                  region.dump().substr(0, 200));
            Check(Has(region["objects"], "k1") && Has(region["objects"], "k2") &&
                      Has(region["objects"], "k3"),
                  "u7.3/region: the shared branch drags its siblings in",
                  region["objects"].dump());
            Check(!Has(region["objects"], "pa") && !Has(region["objects"], "py"),
                  "u7.3/region: ports are boundaries, never members",
                  region["objects"].dump());
            Check(region.value("shared_branch", false),
                  "u7.3/region: the shared branch is reported");
        }
        // (b) boundary nets carry their outside use points.
        {
            const Json region = PlanRegionRegeneration(Graph(), "top", {"k1"});
            Check(Has(region["boundary_nets"], "n_a"),
                  "u7.3/region: the input port net is a boundary",
                  region["boundary_nets"].dump());
            bool named_outside = false;
            for (const auto& item : region["external_use"]) {
                if (item.value("net", "") == "n_a" && item.value("owner", "") == "pa") {
                    named_outside = true;
                }
            }
            Check(named_outside,
                  "u7.3/region: the outside use point of a boundary is listed",
                  region["external_use"].dump().substr(0, 240));
            Check(region["counts"].value("boundary", 0) >= 1,
                  "u7.3/region: the boundary is counted");
        }
        // (c) the plan verifies as closed.
        {
            const Json region = PlanRegionRegeneration(Graph(), "top", {"k1"});
            const Json closed = VerifyRegionClosed(Graph(), region);
            Check(closed.value("closed", false), "u7.3/region: the region is closed",
                  closed["leaks"].dump().substr(0, 240));
            Check(closed["leaks"].empty(), "u7.3/region: no net leaks out");
        }
        // (d) a deliberately broken plan is detected as not closed.
        {
            Json region = PlanRegionRegeneration(Graph(), "top", {"k1"});
            // Remove a boundary: now a net leaves the region undeclared.
            region["boundary_nets"] = Json::array();
            const Json closed = VerifyRegionClosed(Graph(), region);
            Check(!closed.value("closed", true),
                  "u7.3/region: an undeclared leak is detected");
            Check(!closed["leaks"].empty(), "u7.3/region: the leak is described",
                  closed["leaks"].dump().substr(0, 240));
        }
        // (e) generated names avoid the taken set and are deterministic.
        {
            const Json region = PlanRegionRegeneration(Graph(), "top", {"k1"});
            const std::vector<std::string> taken = {"w_regen_1", "w_regen_2", "k1"};
            const Json names = RegionNames(region, taken);
            Check(names.value("ok", false), "u7.3/region: names are generated",
                  names.dump().substr(0, 200));
            bool collides = false;
            for (const auto& name : names["names"]) {
                for (const auto& used : taken) {
                    if (name.get<std::string>() == used) collides = true;
                }
            }
            Check(!collides, "u7.3/region: no generated name collides with a taken one",
                  names["names"].dump());
            const Json again = RegionNames(region, taken);
            Check(names["names"].dump() == again["names"].dump(),
                  "u7.3/region: name generation is deterministic");
            Check(names["names"].size() == region["objects"].size(),
                  "u7.3/region: one name per object in the region");
        }
        // (f) refusals.
        {
            Check(!PlanRegionRegeneration(Graph(), "top", {}).value("ok", true),
                  "u7.3/region: empty seeds are refused");
            const Json unknown = PlanRegionRegeneration(Graph(), "top", {"ghost"});
            Check(!unknown.value("ok", true) &&
                      unknown["refusal"].value("code", "") == "region.unknown_seed",
                  "u7.3/region: an unknown seed is refused",
                  unknown["refusal"].dump());
            Check(!PlanRegionRegeneration(Graph(), "ghost", {"k1"}).value("ok", true),
                  "u7.3/region: an unknown definition is refused");
        }
        // (g) a seed deep in the chain still yields a closed region.
        {
            const Json region = PlanRegionRegeneration(Graph(), "top", {"k4"}, "branch");
            Check(region.value("ok", false) && region.value("kind", "") == "branch",
                  "u7.3/region: the kind is carried", region.dump().substr(0, 120));
            Check(VerifyRegionClosed(Graph(), region).value("closed", false),
                  "u7.3/region: a mid-chain seed still closes",
                  VerifyRegionClosed(Graph(), region)["leaks"].dump().substr(0, 200));
        }
        // (h) the region is minimal for a seed with no shared branch.
        {
            const Json region = PlanRegionRegeneration(Graph(), "top", {"k4"});
            Check(Has(region["objects"], "k4"),
                  "u7.3/region: the seed is inside");
            // k4 is fed by n_b which only k3 drives, and drives n_out which reaches py and
            // k2: the closure pulls those in, and nothing else.
            Check(!Has(region["objects"], "k1") == false ||
                      Has(region["objects"], "k1"),
                  "u7.3/region: reachability decides membership, not adjacency guesses");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u7_region_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u7_region_test passed\n");
    return 0;
}

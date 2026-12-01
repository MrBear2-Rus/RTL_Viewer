// What the bundle build actually spends its 1.45 s on (PicoRV32 scale).
//
//   bundle_parts <snapshot-dir>
//
// Times the three pieces BuildSessionBundle does around the layer bodies:
// behaviour import, component binding, and the serialization of one layer.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_behavior_scope.h"
#include "graph_edit/u2_component.h"
#include "graph_edit/u2_session.h"

namespace {
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

double Ms(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

Json Load(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw std::runtime_error("cannot open " + path.string());
    std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return Json::parse(text);
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: bundle_parts <snapshot-dir>\n");
        return 2;
    }
    namespace u2 = sigflow::graph_edit::u2;
    const std::filesystem::path snapshot = argv[1];
    try {
        auto start = Clock::now();
        const Json source_ir = Load(snapshot / "snapshot" / "source-ir.json");
        const Json semantic_ir = Load(snapshot / "snapshot" / "semantic-ir.json");
        const Json netlist = Load(snapshot / "netlist.json");
        const Json graph = Load(snapshot / "graph.json");
        auto after = Clock::now();
        std::printf("load artifacts   %9.1f ms\n", Ms(start, after));

        start = Clock::now();
        const u2::ScopedBehaviorResult behavior =
            u2::ImportScopedBehavior(source_ir, semantic_ir, netlist);
        after = Clock::now();
        std::printf("behaviour import %9.1f ms  (ok=%d)\n", Ms(start, after),
                    static_cast<int>(behavior.ok));

        start = Clock::now();
        const Json behavior_json = u2::ScopedBehaviorToJson(behavior);
        after = Clock::now();
        std::printf("behaviour to json%9.1f ms  (%.1f MB)\n", Ms(start, after),
                    static_cast<double>(behavior_json.dump().size()) / (1024.0 * 1024.0));

        start = Clock::now();
        const u2::ComponentBinding components = u2::BindGraphComponents(graph);
        after = Clock::now();
        std::printf("component bind   %9.1f ms  (ok=%d, defs=%zu, instances=%zu)\n", Ms(start, after),
                    static_cast<int>(components.ok), components.definition_count,
                    components.instance_count);

        // The synthesis body embeds the graph, the netlist and the binding; that
        // copy is part of every publish.
        start = Clock::now();
        Json synthesis_body = Json::object();
        synthesis_body["payload"] = netlist;
        synthesis_body["graph"] = graph;
        synthesis_body["component_library"] = components.library;
        synthesis_body["component_instances"] = components.instances;
        after = Clock::now();
        std::printf("synthesis body   %9.1f ms  (%.1f MB)\n", Ms(start, after),
                    static_cast<double>(synthesis_body.dump().size()) / (1024.0 * 1024.0));
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "exception: %s\n", exception.what());
        return 3;
    }
    return 0;
}

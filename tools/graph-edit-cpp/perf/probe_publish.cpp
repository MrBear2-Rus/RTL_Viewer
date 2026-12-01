// What carrying the source and elaborated layers forward is worth, measured where it is paid.
//
//   probe_publish <work-directory>
//
// The gain is not in building the bundle (that is probe_bundle_build); it is in the publish,
// which would otherwise dump and hash 30 MB of envelope text to name bytes that are already
// on disk. Two publishes happen in this one process, with the same inputs: the first builds
// everything, the second hands the two layers back the way a session does. The difference is
// the gain, and it does not depend on how busy the machine is.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "graph_edit/u2_session.h"

using namespace sigflow::graph_edit::u2;
using Clock = std::chrono::steady_clock;

static double Ms(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

static nlohmann::json Load(const std::filesystem::path& path, bool* ok) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        *ok = false;
        return nlohmann::json::object();
    }
    const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    try {
        *ok = true;
        return nlohmann::json::parse(text);
    } catch (const std::exception&) {
        *ok = false;
        return nlohmann::json::object();
    }
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: probe_publish <recorded-work-directory>\n");
        return 64;
    }
    const std::filesystem::path source_work = argv[1];
    const std::filesystem::path engine = source_work / "cpp-engine";
    bool ok = false;
    const nlohmann::json current = Load(engine / "CURRENT.json", &ok);
    if (!ok) {
        std::fprintf(stderr, "no CURRENT.json under %s\n", engine.string().c_str());
        return 1;
    }
    const std::filesystem::path snapshot =
        engine / "snapshots" / current.value("generation", std::string{});
    const nlohmann::json source_ir = Load(snapshot / "source-ir.json", &ok);
    const nlohmann::json semantic_ir = Load(snapshot / "semantic-ir.json", &ok);
    const nlohmann::json netlist = Load(snapshot / "netlist.json", &ok);
    const nlohmann::json graph = Load(snapshot / "graph.json", &ok);
    if (!ok) {
        std::fprintf(stderr, "cannot load the recorded inputs under %s\n", snapshot.string().c_str());
        return 1;
    }

    // A fresh directory: the two publishes build their own chain in it.
    const std::filesystem::path work = source_work / "probe-publish";
    std::error_code ignored;
    std::filesystem::remove_all(work, ignored);
    std::filesystem::create_directories(work / "cpp-engine" / "ir-revisions");

    SessionIrInput input;
    input.work_directory = work.string();
    input.snapshot_id = current.value("snapshot_id", std::string{});
    input.config_digest = current.value("config_digest", std::string{});
    input.language = "verilog-2005";
    input.source_ir_ref = &source_ir;
    input.semantic_ir_ref = &semantic_ir;
    input.netlist_ref = &netlist;
    input.graph_ref = &graph;
    BehaviorCache behavior;
    input.behavior_cache = &behavior;
    RelationCache relation;
    input.relation_cache = &relation;

    // Publish 1: everything is built.
    LayeredIrBundle first_built;
    SessionIrState first_state;
    std::string error;
    const auto first_start = Clock::now();
    if (!PublishSessionState(input, "", "probe-1", &first_state, &error, &first_built)) {
        std::fprintf(stderr, "publish 1 failed: %s\n", error.c_str());
        return 1;
    }
    const double first_ms = Ms(first_start, Clock::now());

    // Hand the two layers back the way the engine's session does.
    ReusableLayers reuse;
    if (LayerEnvelope* source = first_built.Find(IrLayer::source))
        reuse.source = std::move(*source);
    if (LayerEnvelope* elaborated = first_built.Find(IrLayer::elaborated))
        reuse.elaborated = std::move(*elaborated);
    reuse.known = true;

    // The blocks of publish 1, the way the engine keeps them.
    GraphBlockCache blocks;

    // Publish 2: the two layers are carried and the graph's blocks are compared, not dumped.
    SessionIrInput carried = input;
    carried.reusable_source = &reuse.source;
    carried.reusable_elaborated = &reuse.elaborated;
    carried.block_cache = &blocks;
    SessionIrState carried_state;
    const auto carried_start = Clock::now();
    if (!PublishSessionState(carried, first_state.revision_id, "probe-2", &carried_state, &error)) {
        std::fprintf(stderr, "publish 2 (carried) failed: %s\n", error.c_str());
        return 1;
    }
    const double carried_ms = Ms(carried_start, Clock::now());

    // Publish 3: the cache now holds the blocks of publish 2, so this one hits it. The two
    // layers are handed back again, exactly as the session does on a second edit.
    SessionIrInput warm = input;
    warm.reusable_source = &reuse.source;
    warm.reusable_elaborated = &reuse.elaborated;
    warm.block_cache = &blocks;
    SessionIrState warm_state;
    const auto warm_start = Clock::now();
    if (!PublishSessionState(warm, carried_state.revision_id, "probe-3", &warm_state, &error)) {
        std::fprintf(stderr, "publish 3 (warm) failed: %s\n", error.c_str());
        return 1;
    }
    const double warm_ms = Ms(warm_start, Clock::now());

    // Publish 4: the same work with nothing carried and no cache, as this process's baseline.
    SessionIrInput plain = input;
    SessionIrState plain_state;
    const auto plain_start = Clock::now();
    if (!PublishSessionState(plain, warm_state.revision_id, "probe-4", &plain_state, &error)) {
        std::fprintf(stderr, "publish 4 (plain) failed: %s\n", error.c_str());
        return 1;
    }
    const double plain_ms = Ms(plain_start, Clock::now());

    std::printf("publish 1 (cold)      %8.1f ms\n", first_ms);
    std::printf("publish 2 (fill)      %8.1f ms   (cache empty, everything encoded)\n", carried_ms);
    std::printf("publish 3 (warm)      %8.1f ms   (blocks and layers reused)\n", warm_ms);
    std::printf("publish 4 (plain)     %8.1f ms   (nothing reused)\n", plain_ms);
    std::printf("warm saves            %8.1f ms   (plain - warm)\n", plain_ms - warm_ms);
    std::printf("revision ids          %s\n", carried_state.revision_id.substr(0, 16).c_str());
    return 0;
}

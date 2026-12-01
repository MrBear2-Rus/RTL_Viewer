// Engine-side session latency, without the CLI's JSON envelope in the way.
//
//   session_bench <project.json> <work-dir> [rounds]
//
// The CLI driver echoes every step's full payload into one output document, and
// that document is tens of megabytes on a real design, so timing it mostly
// measures JSON serialization. This calls the same engine methods the viewer
// calls — Open, State, Apply, Undo, Redo — and times each of them alone.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/engine.h"

namespace {
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

// Runs one engine call, prints how long it took, and hands the result back.
template <typename Call>
auto Timed(const char* label, Call&& call) {
    const auto start = Clock::now();
    auto result = call();
    const double elapsed =
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    std::printf("  %-16s %9.1f ms  ok=%d\n", label, elapsed, static_cast<int>(result.ok));
    return result;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: session_bench <project.json> <work-dir> [rounds]\n");
        return 2;
    }
    const int rounds = argc > 3 ? std::atoi(argv[3]) : 2;
    sigflow::graph_edit::GraphEditEngine engine;
    sigflow::graph_edit::SessionRequest request;
    request.project_config_path = argv[1];
    request.work_directory = argv[2];

    const auto created = engine.CreateSession(request);
    if (!created.ok) {
        std::fprintf(stderr, "create failed: %s\n", created.error.message.c_str());
        return 3;
    }
    const auto handle = created.payload.get<sigflow::graph_edit::SessionHandle>();

    std::printf("Open\n");
    const auto opened = Timed("  Open", [&] { return engine.Open(handle); });
    if (!opened.ok) {
        std::fprintf(stderr, "open failed: %s\n", opened.error.message.c_str());
        return 4;
    }
    auto revision = opened.revision;

    // The edit targets the first port of the first definition, whatever the design.
    const Json graph = opened.payload.value("graph", Json::object());
    const Json definitions = graph.value("defs", Json::array());
    const Json ports = graph.value("ports", Json::array());
    const std::string module =
        definitions.empty() ? std::string() : definitions[0].value("id", std::string());
    std::string port_name;
    if (!definitions.empty()) {
        for (const auto& id : definitions[0].value("ports", Json::array())) {
            for (const auto& port : ports)
                if (port.value("id", std::string()) == id.get<std::string>())
                    port_name = port.value("name", std::string());
            if (!port_name.empty()) break;
        }
    }
    std::printf("module=%s port=%s\n", module.c_str(), port_name.c_str());

    int states = 0, applies = 0, undos = 0, redos = 0;
    for (int round = 0; round < rounds; ++round) {
        for (int repeat = 0; repeat < 2; ++repeat) {
            const auto state = Timed("State", [&] { return engine.State(handle); });
            if (!state.ok) break;
            ++states;
        }
        // A port width change is a real edit: it rewrites the graph, the layout and
        // the published revision, so it covers the whole interactive path.
        Json op = {{"kind", "set_port"},
                   {"module", module},
                   {"name", port_name},
                   {"width", std::to_string(2 + round * 2)}};
        const auto applied = Timed("Apply", [&] { return engine.Apply(handle, op, revision); });
        if (!applied.ok) {
            std::fprintf(stderr, "apply failed: %s\n", applied.error.message.c_str());
            break;
        }
        ++applies;
        revision = applied.revision;
        const auto undone = Timed("Undo", [&] { return engine.Undo(handle, revision); });
        if (!undone.ok) break;
        ++undos;
        revision = undone.revision;
        const auto redone = Timed("Redo", [&] { return engine.Redo(handle, revision); });
        if (!redone.ok) break;
        ++redos;
        // Clear the redo stack so the next round starts from an empty draft.
        const auto cleared = Timed("Undo (clear)", [&] { return engine.Undo(handle, redone.revision); });
        if (cleared.ok) revision = cleared.revision;
    }
    std::printf("counts state=%d apply=%d undo=%d redo=%d\n", states, applies, undos, redos);
    engine.CloseSession(handle);
    return 0;
}

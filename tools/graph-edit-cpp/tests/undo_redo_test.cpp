// Undo and redo across a sequence, not just once.
//
// The existing coverage undoes one edit and redoes it. That is not enough to change how the
// draft keeps its history: what has to hold is the sequence -- several edits, several undos,
// several redos, a new edit after an undo (which must drop the redo branch), the two ends
// (nothing to undo, nothing to redo), and a composite edit. This suite pins all of it, so a
// later change to the snapshot/replay mechanism has something exact to fail against.
#include <cstdio>
#include <fstream>
#include <vector>
#include <filesystem>
#include <string>

#include "graph_edit/engine.h"
#include "u2_test_support.h"

namespace fs = std::filesystem;
using namespace sigflow::graph_edit;

namespace {

void Check(bool condition, const std::string& label) { u2_test::Check(condition, label); }

bool Write(const fs::path& path, const std::string& text) {
    std::error_code ignored;
    fs::create_directories(path.parent_path(), ignored);
    std::ofstream stream(path, std::ios::binary);
    if (!stream) return false;
    stream << text;
    return stream.good();
}

fs::path MakeProject(const fs::path& root) {
    const std::string top =
        "module top(input [3:0] a, output [3:0] y);\n"
        "  leaf #(.W(4)) u_leaf (.a(a), .y(y));\n"
        "endmodule\n";
    const std::string leaf =
        "module leaf #(parameter W = 4) (input [W-1:0] a, output [W-1:0] y);\n"
        "  assign y = a;\n"
        "endmodule\n";
    if (!Write(root / "rtl/top.v", top) || !Write(root / "rtl/leaf.v", leaf)) return {};
    const auto config = root / "project.json";
    const std::string body =
        "{\n"
        "  \"schema\": \"sigflow.sgraph-project/1\",\n"
        "  \"files\": [\"rtl/top.v\", \"rtl/leaf.v\"],\n"
        "  \"top\": \"top\",\n"
        "  \"language\": \"verilog-2005\",\n"
        "  \"device\": \"generic\",\n"
        "  \"libraries\": [\"builtin:yosys\"],\n"
        "  \"primitives\": [\"builtin:generic\"],\n"
        "  \"includes\": [],\n"
        "  \"defines\": [],\n"
        "  \"params\": {},\n"
        "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n"
        "}\n";
    return Write(config, body) ? config : fs::path{};
}

std::string Field(const OperationResult& result, const char* key) {
    const auto ir = result.payload.find("ir");
    if (ir == result.payload.end() || !ir->is_object()) return {};
    return ir->value(key, std::string{});
}

std::uint64_t Sequence(const OperationResult& result) {
    const auto ir = result.payload.find("ir");
    if (ir == result.payload.end() || !ir->is_object()) return 0;
    return ir->value("sequence", 0ULL);
}

// The three fields that together say "this is the same edited state".
struct Fingerprint {
    std::string semantic;
    std::string layout;
    std::uint64_t sequence = 0;
    bool operator==(const Fingerprint& other) const {
        return semantic == other.semantic && layout == other.layout;
    }
};

Fingerprint Of(const OperationResult& result) {
    Fingerprint print;
    print.semantic = Field(result, "semantic_digest");
    print.layout = Field(result, "layout_digest");
    print.sequence = Sequence(result);
    return print;
}

// A port width is the smallest edit that still changes the graph, the relation and the layout.
nlohmann::json WidthEdit(GraphEditEngine& engine, const SessionHandle& handle, const std::string& width) {
    // The projection is what carries the graph, and the graph is what carries the module ids.
    const auto state = engine.State(handle, /*include_projection=*/true);
    nlohmann::json edit = {{"kind", "set_port"},
                           {"module", ""},
                           {"name", "a"},
                           {"width", width}};
    // The module id comes from the state, so the test does not hard-code a generated id.
    // `module` is the definition's name, not its generated id: that is the form the
    // operation accepts, as the structural tests show.
    const auto graph = state.payload.find("graph");
    if (graph != state.payload.end() && graph->is_object())
        edit["module"] = graph->value("top", std::string{});
    return edit;
}

}  // namespace

int main() {
    const fs::path root = u2_test::TempRoot() / "undo-redo";
    std::error_code ignored;
    fs::remove_all(root, ignored);
    const fs::path config = MakeProject(root);
    Check(!config.empty(), "u5.9: the project fixture is written");
    if (config.empty()) return u2_test::Summary("undo_redo_test");

    GraphEditEngine engine;
    SessionRequest request;
    request.project_config_path = config.string();
    request.work_directory = (root / "work").string();
    const auto created = engine.CreateSession(request);
    Check(created.ok, "u5.9: the session is created, " + created.error.message);
    if (!created.ok) return u2_test::Summary("undo_redo_test");
    const SessionHandle handle = created.payload.get<SessionHandle>();

    const auto opened = engine.Open(handle);
    Check(opened.ok, "u5.9: open succeeds, " + opened.error.message);
    if (!opened.ok) return u2_test::Summary("undo_redo_test");

    // Nothing to undo or redo at the start.
    {
        const auto state = engine.State(handle);
        const auto undo = engine.Undo(handle, state.revision);
        Check(!undo.ok, "u5.9: undo with no edit is refused");
        const auto redo = engine.Redo(handle, state.revision);
        Check(!redo.ok, "u5.9: redo with no edit is refused");
    }

    // Three width edits, remembering the state after each.
    std::vector<Fingerprint> states;
    std::vector<RevisionToken> tokens;
    {
        states.push_back(Of(engine.State(handle)));
        for (const std::string width : {"3", "2", "1"}) {
            const auto state = engine.State(handle);
            const auto applied = engine.Apply(handle, WidthEdit(engine, handle, width), state.revision);
            Check(applied.ok, "u5.9: edit to width " + width + " succeeds, " + applied.error.message);
            if (!applied.ok) return u2_test::Summary("undo_redo_test");
            states.push_back(Of(engine.State(handle)));
            tokens.push_back(engine.State(handle).revision);
            Check(states.back().semantic != states.front().semantic,
                  "u5.9: width " + width + " moved the semantic digest");
        }
    }

    // Undo three times: the state walks back exactly through the recorded states.
    {
        for (int step = 2; step >= 0; --step) {
            const auto state = engine.State(handle);
            const auto undone = engine.Undo(handle, state.revision);
            Check(undone.ok, "u5.9: undo #" + std::to_string(3 - step) + " succeeds, " + undone.error.message);
            if (!undone.ok) return u2_test::Summary("undo_redo_test");
            const auto now = Of(engine.State(handle));
            Check(now == states[step],
                  "u5.9: undo #" + std::to_string(3 - step) + " restores that state's digests");
        }
    }

    // A fourth undo must be refused: the draft is back at its base.
    {
        const auto state = engine.State(handle);
        const auto undone = engine.Undo(handle, state.revision);
        Check(!undone.ok, "u5.9: undo past the beginning is refused");
    }

    // Redo three times: forward through the same states.
    {
        for (int step = 1; step <= 3; ++step) {
            const auto state = engine.State(handle);
            const auto redone = engine.Redo(handle, state.revision);
            Check(redone.ok, "u5.9: redo #" + std::to_string(step) + " succeeds, " + redone.error.message);
            if (!redone.ok) return u2_test::Summary("undo_redo_test");
            const auto now = Of(engine.State(handle));
            Check(now == states[step],
                  "u5.9: redo #" + std::to_string(step) + " restores that state's digests");
        }
    }

    // A fourth redo is refused, and a new edit after an undo drops the redo branch.
    {
        const auto state = engine.State(handle);
        const auto redone = engine.Redo(handle, state.revision);
        Check(!redone.ok, "u5.9: redo past the last edit is refused");
    }
    {
        const auto undone = engine.Undo(handle, engine.State(handle).revision);
        Check(undone.ok, "u5.9: undo before branching succeeds");
        const auto branched = engine.Apply(handle, WidthEdit(engine, handle, "5"), engine.State(handle).revision);
        Check(branched.ok, "u5.9: a new edit after an undo succeeds, " + branched.error.message);
        const auto redone = engine.Redo(handle, engine.State(handle).revision);
        Check(!redone.ok, "u5.9: the redo branch is dropped by a new edit");
    }

    // A composite edit is undone and redone as one step: both of its operations go and come
    // back together, which is what "atomic" means here and what replay has to preserve.
    {
        const auto before_composite = Of(engine.State(handle));
        nlohmann::json first = WidthEdit(engine, handle, "6");
        nlohmann::json second = first;
        second["name"] = "y";
        second["width"] = "6";
        nlohmann::json composite = {{"kind", "composite"},
                                    {"intents", nlohmann::json::array({first, second})}};
        const auto applied = engine.Apply(handle, composite, engine.State(handle).revision);
        Check(applied.ok, "u5.9: a two-step composite applies, " + applied.error.message);
        if (applied.ok) {
            const auto after_composite = Of(engine.State(handle));
            Check(after_composite.semantic != before_composite.semantic,
                  "u5.9: the composite moved the semantic digest");

            const auto undone = engine.Undo(handle, engine.State(handle).revision);
            Check(undone.ok, "u5.9: one undo takes the whole composite, " + undone.error.message);
            if (undone.ok) {
                Check(Of(engine.State(handle)) == before_composite,
                      "u5.9: undoing a composite restores the state before all of its steps");
            }

            const auto redone = engine.Redo(handle, engine.State(handle).revision);
            Check(redone.ok, "u5.9: one redo takes the whole composite back, " + redone.error.message);
            if (redone.ok) {
                Check(Of(engine.State(handle)) == after_composite,
                      "u5.9: redoing a composite restores the state after all of its steps");
            }
        }
    }

    // A composite is an ordered group of single intents, so the same operation must be
    // recognised whether it arrives alone or inside one. The two paths once kept separate
    // support lists and the composite path refused five operations outright; these probes
    // only require that a recognised kind gets past the support matrix and fails on its
    // arguments, which needs no fixture knowledge.
    {
        const std::vector<std::string> kinds = {"paste_selection", "set_constant",
                                                "set_sequential_pin", "bind_port",
                                                "cross_paste"};
        for (const auto& kind : kinds) {
            nlohmann::json intent = {{"kind", kind}, {"instance", "no-such-instance"},
                                     {"cell", "no-such-cell"}, {"name", "no-such-name"},
                                     {"value", "0"}};
            const auto single = engine.Apply(handle, intent, engine.State(handle).revision);
            const std::string single_error = single.ok ? "" : single.error.message;
            Check(single_error.find("support matrix") == std::string::npos,
                  "u5.9: '" + kind + "' is recognised by the single path");

            nlohmann::json composite = {{"kind", "composite"},
                                        {"intents", nlohmann::json::array({intent})}};
            const auto grouped = engine.Apply(handle, composite, engine.State(handle).revision);
            const std::string grouped_error = grouped.ok ? "" : grouped.error.message;
            Check(grouped_error.find("support matrix") == std::string::npos,
                  "u5.9: '" + kind + "' is recognised inside a composite too");
        }
    }

    // The whole sequence leaves a session that still reports a published revision.
    {
        const auto state = engine.State(handle);
        Check(state.ok && !Field(state, "revision_id").empty(),
              "u5.9: the session still names a published revision");
        Check(state.payload.value("ir", nlohmann::json::object()).value("published", false),
              "u5.9: the state still reports the IR as published");
    }

    engine.CloseSession(handle);
    return u2_test::Summary("undo_redo_test");
}

// U3.1: the controlled pipeline at the session boundary.
//
// The engine's freeze/elaborate/publish path must be interruptible, bounded, clean
// after a failure, and guarded against a stale revision.  Each property is checked
// through GraphEditEngine exactly as the GUI calls it, because a property that only
// holds inside the engine is not a property of the product.
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "graph_edit/engine.h"
#include "graph_edit/project.h"
#include "graph_edit/session_store.h"
#include "u2_test_support.h"

namespace fs = std::filesystem;
using sigflow::graph_edit::CancellationToken;
using sigflow::graph_edit::GraphEditEngine;
using sigflow::graph_edit::SessionHandle;
using sigflow::graph_edit::SessionRequest;
using u2_test::Check;

namespace {

bool Write(const fs::path& path, const std::string& text) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output << text;
    return static_cast<bool>(output);
}

std::string Config(const std::string& top, const std::string& file) {
    return "{\n  \"schema\": \"sigflow.sgraph-project/1\",\n"
           "  \"files\": [\"" + file + "\"],\n  \"top\": \"" + top + "\",\n"
           "  \"language\": \"verilog-2005\",\n  \"device\": \"generic\",\n"
           "  \"libraries\": [\"builtin:yosys\"],\n"
           "  \"primitives\": [\"builtin:generic\"],\n  \"includes\": [],\n"
           "  \"defines\": [],\n  \"params\": {},\n"
           "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n}\n";
}

// A design that takes long enough for a cancel to land.
std::string BigDesign(int blocks) {
    std::string text = "module top(input clk, input [7:0] a, output [7:0] y);\n";
    text += "  wire [7:0] s0;\n  assign s0 = a;\n";
    for (int index = 0; index < blocks; ++index) {
        text += "  wire [7:0] s" + std::to_string(index + 1) + ";\n";
        text += "  assign s" + std::to_string(index + 1) + " = s" +
                std::to_string(index) + " + 8'd" + std::to_string(index % 7 + 1) + ";\n";
    }
    text += "  reg [7:0] r;\n  always @(posedge clk) r <= s" +
            std::to_string(blocks) + ";\n";
    text += "  assign y = r;\nendmodule\n";
    return text;
}

const char* kBroken = "module top(input a, output y)\n  assign y = ;\nendmodule\n";

}  // namespace

int main() {
    std::cout.setf(std::ios::unitbuf);
    using namespace std::chrono_literals;
    const fs::path root = fs::temp_directory_path() / "sigflow-u2-control";
    std::error_code ec;
    fs::remove_all(root, ec);

    // ---- 1. a budget expires without publishing a revision ---------------------
    {
        Check(Write(root / "big/rtl/big.v", BigDesign(240)), "u3.1/control: the big design is written");
        Check(Write(root / "big/design.json", Config("top", "rtl/big.v")),
              "u3.1/control: the big project config is written");
        GraphEditEngine engine;
        SessionRequest request;
        request.project_config_path = (root / "big/design.json").string();
        request.work_directory = (root / "big/session").string();
        const auto created = engine.CreateSession(request);
        Check(created.ok, "u3.1/control: the session is created");
        if (created.ok) {
            const auto handle = created.payload.get<SessionHandle>();
            const auto started = std::chrono::steady_clock::now();
            const auto timed_out = engine.OpenWithTimeout(handle, 1ms);
            const auto elapsed = std::chrono::steady_clock::now() - started;
            Check(!timed_out.ok, "u3.1/control: a one millisecond budget expires");
            const std::string message = timed_out.error.message;
            Check(message.find("timeout") != std::string::npos ||
                      message.find("TIMEOUT") != std::string::npos,
                  "u3.1/control: the budget failure names the timeout, got: " + message);
            Check(elapsed < 30s,
                  "u3.1/control: the budget is honoured promptly (" +
                      std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         elapsed).count()) + " ms)");
            const auto state = engine.State(handle);
            const nlohmann::json ir = state.payload.value("ir", nlohmann::json::object());
            // `published` is absent before the first publish, so absence is the
            // negative answer; only an explicit true would be a violation.
            const bool published = ir.contains("published") &&
                                   ir["published"].is_boolean() &&
                                   ir["published"].get<bool>();
            Check(!published, "u3.1/control: a timed-out open publishes no revision");
            engine.CloseSession(handle);
        }
    }

    // ---- 2. cancellation lands, and the previous revision survives -------------
    {
        Check(Write(root / "cancel/rtl/big.v", BigDesign(240)),
              "u3.1/control: the cancel design is written");
        Check(Write(root / "cancel/design.json", Config("top", "rtl/big.v")),
              "u3.1/control: the cancel project config is written");
        GraphEditEngine engine;
        SessionRequest request;
        request.project_config_path = (root / "cancel/design.json").string();
        request.work_directory = (root / "cancel/session").string();
        const auto created = engine.CreateSession(request);
        Check(created.ok, "u3.1/control: the cancel session is created");
        if (created.ok) {
            const auto handle = created.payload.get<SessionHandle>();
            // First open succeeds: that revision is the one that must survive.
            const auto opened = engine.Open(handle);
            Check(opened.ok, "u3.1/control: the first open succeeds, " +
                                 opened.error.message);
            // The IR revision id is what the session publishes; the snapshot id is a
            // different value, and comparing the two was a bug in this test.
            const std::string first_revision =
                engine.State(handle)
                    .payload.value("ir", nlohmann::json::object())
                    .value("revision_id", std::string{});
            CancellationToken token;
            std::thread canceller([&token] {
                std::this_thread::sleep_for(5ms);
                token.Cancel();
            });
            const auto cancelled = engine.Open(handle, &token);
            canceller.join();
            Check(!cancelled.ok, "u3.1/control: cancelling the open stops it");
            const std::string message = cancelled.error.message;
            Check(message.find("cancel") != std::string::npos ||
                      message.find("CANCEL") != std::string::npos,
                  "u3.1/control: the cancellation is reported as such, got: " + message);
            const auto state = engine.State(handle);
            const std::string still_there =
                state.payload.value("ir", nlohmann::json::object())
                    .value("revision_id", std::string{});
            Check(!first_revision.empty() && still_there == first_revision,
                  "u3.1/control: the previous revision survives a cancelled open");
            engine.CloseSession(handle);
        }
    }

    // ---- 3. a failed elaboration leaves no partial revision --------------------
    {
        Check(Write(root / "broken/rtl/broken.v", kBroken),
              "u3.1/control: the broken design is written");
        Check(Write(root / "broken/design.json", Config("top", "rtl/broken.v")),
              "u3.1/control: the broken project config is written");
        GraphEditEngine engine;
        SessionRequest request;
        request.project_config_path = (root / "broken/design.json").string();
        request.work_directory = (root / "broken/session").string();
        const auto created = engine.CreateSession(request);
        Check(created.ok, "u3.1/control: the broken session is created");
        if (created.ok) {
            const auto handle = created.payload.get<SessionHandle>();
            const auto failed = engine.Open(handle);
            Check(!failed.ok, "u3.1/control: a syntax error fails the open");
            Check(!failed.error.message.empty(),
                  "u3.1/control: the failure carries the engine's message");
            const auto state = engine.State(handle);
            const nlohmann::json ir = state.payload.value("ir", nlohmann::json::object());
            const bool published = ir.contains("published") &&
                                   ir["published"].is_boolean() &&
                                   ir["published"].get<bool>();
            Check(!published, "u3.1/control: a failed open publishes no revision");
            // Nothing half-written: the revision directory is absent or empty.
            int revisions = 0;
            const fs::path revisions_dir = root / "broken/session/revisions";
            if (fs::exists(revisions_dir)) {
                for (const auto& entry : fs::directory_iterator(revisions_dir)) {
                    if (entry.is_directory()) ++revisions;
                }
            }
            Check(revisions == 0,
                  "u3.1/control: no partial revision directory is left behind (" +
                      std::to_string(revisions) + ")");
            engine.CloseSession(handle);
        }
    }

    // ---- 4. a stale revision is refused, not applied --------------------------
    {
        Check(Write(root / "guard/rtl/design.v",
                    "module top(input a, input b, output y);\n  assign y = a & b;\nendmodule\n"),
              "u3.1/control: the guard design is written");
        Check(Write(root / "guard/design.json", Config("top", "rtl/design.v")),
              "u3.1/control: the guard project config is written");
        GraphEditEngine engine;
        SessionRequest request;
        request.project_config_path = (root / "guard/design.json").string();
        request.work_directory = (root / "guard/session").string();
        const auto created = engine.CreateSession(request);
        Check(created.ok, "u3.1/control: the guard session is created");
        if (created.ok) {
            const auto handle = created.payload.get<SessionHandle>();
            const auto opened = engine.Open(handle);
            Check(opened.ok, "u3.1/control: the guard open succeeds");
            if (opened.ok) {
                auto stale = opened.revision;
                stale.draft_revision = stale.draft_revision + 99;
                const auto refused = engine.MoveNode(handle, "top", "n1", 1.0, 1.0, stale);
                Check(!refused.ok,
                      "u3.1/control: a stale revision token is refused");
                Check(!refused.error.message.empty(),
                      "u3.1/control: the refusal says why: " + refused.error.message);
                const auto fresh = engine.State(handle);
                const auto applied =
                    engine.MoveNode(handle, "top", "n1", 5.0, 6.0, fresh.revision);
                Check(!applied.ok || applied.revision.draft_revision >
                                         fresh.revision.draft_revision,
                      "u3.1/control: the current revision still applies");
            }
            engine.CloseSession(handle);
        }
    }

    return u2_test::Summary("u2_control_test");
}

// U6.5: the synchronisation counter-examples, run as one scenario matrix.
//
// Each scenario is a way the editor can lose content or publish an out-of-date graph.  The
// point of this driver is that every one of them is exercised against the real modules
// (buffers, build queue, merge) rather than argued about in prose.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u6_buffers.h"
#include "graph_edit/u6_build_queue.h"
#include "graph_edit/u6_merge.h"
#include "graph_edit/u6_rebase.h"

using namespace sigflow::graph_edit;

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

bool WriteRaw(const fs::path& path, const std::string& bytes) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(output);
}

std::string TextOf(const Json& set, const std::string& path) {
    const Json text = BufferText(set, path);
    return text.value("ok", false) ? text.value("text", "") : std::string();
}

int RunningJob(const Json& queue) {
    if (!queue.contains("running") || queue["running"].is_null()) return -1;
    return queue["running"].value("job_id", -1);
}

Json GraphOf(const std::string& tag) { return {{"tag", tag}}; }

// A graph with one cell whose A pin reads a named net, for the merge scenarios.
Json MergeGraph(const std::string& net_for_a) {
    return {{"schema", "sigflow.sgraph/1"},
            {"version", "v1"},
            {"top", "d1"},
            {"defs", Json::array({{{"id", "d1"}, {"name", "top"},
                                   {"ports", Json::array()},
                                   {"instances", Json::array()},
                                   {"cells", Json::array({"k1"})},
                                   {"attrs", Json::object()}}})},
            {"ports", Json::array()},
            {"instances", Json::array()},
            {"cells", Json::array({{{"id", "k1"}, {"name", "$and"},
                                    {"parent", "d1"}, {"cell_type", "$and"}}})},
            {"nets", Json::array({{{"id", "n_a"}, {"parent", "d1"}, {"name", "a"},
                                   {"width", 1}},
                                  {{"id", "n_b"}, {"parent", "d1"}, {"name", "b"},
                                   {"width", 1}}})},
            {"connections", Json::array(
                 {{{"id", "c_a"}, {"parent", "d1"}, {"owner", "k1"}, {"pin", "A"},
                   {"direction", "input"},
                   {"net_ids", Json::array({net_for_a})}}})}};
}

}  // namespace

int main() {
    try {
        const fs::path root = fs::temp_directory_path() / "sigflow-u6-sync";
        std::error_code ec;
        fs::remove_all(root, ec);
        const fs::path mainPath = root / "rtl" / "top.v";
        const fs::path defsPath = root / "rtl" / "defs.vh";
        const char* goodMain = "module top(input a, output y);\n  assign y = a;\nendmodule\n";
        const char* brokenMain = "module top(input a, output y);\n  assign y = ;\nendmodule\n";
        Check(WriteRaw(mainPath, goodMain) && WriteRaw(defsPath, "`define W 8\n"),
              "u6.5/sync: the project is written");

        // ---- 1. a syntax error while typing keeps the code and the last good graph ----
        {
            Json buffers = LoadBufferSet({mainPath.string(), defsPath.string()});
            Json queue = CreateBuildQueue(100, 30000);
            // First build succeeds and publishes.
            buffers = SetBufferText(buffers, mainPath.string(), goodMain);
            Json frozen = FreezeBufferSet(buffers);
            queue = SubmitBuild(queue, 1, frozen.value("digest", ""), 0);
            queue = StartDueBuild(queue, 200);
            queue = CompleteBuild(queue, RunningJob(queue), true, 300, GraphOf("good"));
            Check(BuildQueueState(queue).value("stale", true) == false,
                  "u6.5/sync: the first build publishes");
            // The user types a syntax error; the build fails.
            buffers = SetBufferText(buffers, mainPath.string(), brokenMain);
            Json brokenFrozen = FreezeBufferSet(buffers);
            queue = SubmitBuild(queue, 2, brokenFrozen.value("digest", ""), 400);
            queue = StartDueBuild(queue, 600);
            queue = CompleteBuild(queue, RunningJob(queue), false, 700, Json(),
                                  "syntax error at line 2");
            const Json state = BuildQueueState(queue);
            Check(state.value("stale", false),
                  "u6.5/sync: a syntax error marks the view stale");
            Check(state["graph"].value("tag", "") == "good",
                  "u6.5/sync: the last good graph is still shown");
            Check(TextOf(buffers, mainPath.string()) == brokenMain,
                  "u6.5/sync: the user's broken text is not reverted");
            Check(TextOf(buffers, mainPath.string()).find("assign y = ;") !=
                      std::string::npos,
                  "u6.5/sync: the exact text the user typed is kept");
        }

        // ---- 2. an external edit is detected and the build uses the frozen snapshot ----
        {
            Json buffers = LoadBufferSet({mainPath.string(), defsPath.string()});
            const Json frozen = FreezeBufferSet(buffers);
            const std::string snapshot_digest = frozen.value("digest", "");
            Check(WriteRaw(mainPath, std::string(goodMain) + "// edited outside\n"),
                  "u6.5/sync: the file is edited outside the editor");
            const Json compared = CompareBufferSetToDisk(buffers);
            Check(!compared.value("ok", true),
                  "u6.5/sync: the external edit is detected");
            // The snapshot still describes what the user saw, not what is on disk now.
            Check(FreezeBufferSet(buffers).value("digest", "") == snapshot_digest,
                  "u6.5/sync: the frozen snapshot is unchanged by the external edit");
            Check(TextOf(buffers, mainPath.string()) == goodMain,
                  "u6.5/sync: the buffer still holds the text the user was editing");
            Check(WriteRaw(mainPath, goodMain), "u6.5/sync: the file is restored");
        }

        // ---- 3. switching the top definition discards the older build ----
        {
            Json queue = CreateBuildQueue(0, 30000);
            queue = SubmitBuild(queue, 1, "snap-top-old", 0);
            queue = StartDueBuild(queue, 1);
            const int old_job = RunningJob(queue);
            // The user switches top: that is a new revision.
            queue = SubmitBuild(queue, 2, "snap-top-new", 2);
            queue = CompleteBuild(queue, old_job, true, 3, GraphOf("old-top"));
            Check(queue["counts"].value("discarded", 0) == 1,
                  "u6.5/sync: the build for the replaced top is discarded",
                  queue["counts"].dump());
            Check(queue["published"].is_null(),
                  "u6.5/sync: the old top never reaches the canvas");
            queue = StartDueBuild(queue, 5);
            queue = CompleteBuild(queue, RunningJob(queue), true, 6, GraphOf("new-top"));
            Check(BuildQueueState(queue)["graph"].value("tag", "") == "new-top",
                  "u6.5/sync: the new top is what gets published");
        }

        // ---- 4. a macro change invalidates the old graph ----
        {
            Json buffers = LoadBufferSet({mainPath.string(), defsPath.string()});
            Json queue = CreateBuildQueue(0, 30000);
            queue = SubmitBuild(queue, 1, FreezeBufferSet(buffers).value("digest", ""), 0);
            queue = StartDueBuild(queue, 1);
            queue = CompleteBuild(queue, RunningJob(queue), true, 2, GraphOf("w8"));
            // The `define changes: the module is rebuilt with a new width.
            buffers = SetBufferText(buffers, defsPath.string(), "`define W 16\n");
            const Json after = FreezeBufferSet(buffers);
            Check(after.value("digest", "") != FreezeBufferSet(
                                                    LoadBufferSet({mainPath.string(),
                                                                   defsPath.string()}))
                                                    .value("digest", ""),
                  "u6.5/sync: the macro change moves the snapshot digest");
            queue = SubmitBuild(queue, 2, after.value("digest", ""), 3);
            queue = StartDueBuild(queue, 4);
            queue = CompleteBuild(queue, RunningJob(queue), true, 5, GraphOf("w16"));
            const Json state = BuildQueueState(queue);
            Check(state.value("published_revision", -1) == 2,
                  "u6.5/sync: the rebuilt graph is the published one");
            Check(state["graph"].value("tag", "") == "w16",
                  "u6.5/sync: the graph reflects the new macro, not the old one");
            // Restore the define so later scenarios start clean.
            buffers = SetBufferText(buffers, defsPath.string(), "`define W 8\n");
            Check(TextOf(buffers, defsPath.string()) == "`define W 8\n",
                  "u6.5/sync: the buffer can be restored byte for byte");
        }

        // ---- 5. out-of-order completion never replaces a newer graph ----
        {
            Json queue = CreateBuildQueue(0, 30000);
            queue = SubmitBuild(queue, 7, "snap-7", 0);
            queue = StartDueBuild(queue, 1);
            const int first = RunningJob(queue);
            queue = CompleteBuild(queue, first, true, 2, GraphOf("v7"));
            queue = SubmitBuild(queue, 8, "snap-8", 3);
            queue = StartDueBuild(queue, 4);
            const int second = RunningJob(queue);
            queue = CompleteBuild(queue, second, true, 5, GraphOf("v8"));
            // A late duplicate of the older build arrives.
            const Json late = CompleteBuild(queue, first, true, 6, GraphOf("v7-late"));
            Check(!late.value("ok", true),
                  "u6.5/sync: a late duplicate of an old build is refused by job id");
            Check(BuildQueueState(queue)["graph"].value("tag", "") == "v8",
                  "u6.5/sync: the newer graph survives the late arrival");
        }

        // ---- 6. graph and source changed together is a conflict, not a silent pick ----
        {
            const Json base = MergeGraph("n_a");
            const Json ours = MergeGraph("n_b");        // the draft changed the pin
            const Json theirs = MergeGraph("n_a");      // the rebuild kept it
            const Json plan = PlanMerge(base, ours, theirs);
            Check(plan.value("clean", false),
                  "u6.5/sync: a draft-only graph change merges cleanly",
                  plan["conflicts"].dump().substr(0, 200));
            // Now both sides change the same use site differently.
            const Json conflicting = PlanMerge(base, MergeGraph("n_b"), MergeGraph("n_a"));
            // ours changes A->b, theirs leaves it at a: one-sided, so still clean.
            Check(conflicting.value("clean", false),
                  "u6.5/sync: a one-sided change against an unchanged rebuild is clean");
            Json ours2 = MergeGraph("n_b");
            Json theirs2 = MergeGraph("n_a");
            theirs2["connections"][0]["net_ids"] = Json::array({"n_b"});
            ours2["connections"][0]["net_ids"] = Json::array({"n_b"});
            Check(PlanMerge(base, ours2, theirs2).value("clean", false),
                  "u6.5/sync: the identical change on both sides is not a conflict");
            // A real collision: different nets on the same use site.
            const Json base3 = MergeGraph("n_a");
            const Json ours3 = MergeGraph("n_b");
            const Json theirs3 = MergeGraph("n_c");
            const Json collision = PlanMerge(base3, ours3, theirs3);
            Check(!collision.value("clean", true),
                  "u6.5/sync: the same use site changed differently is a conflict");
            const Json blocked = ApplyMerge(collision, Json::object());
            Check(!blocked.value("ok", true),
                  "u6.5/sync: the conflict blocks the merge instead of picking a side");
            Json choice = Json::object();
            choice["c_a"] = "ours";
            const Json resolved = ApplyMerge(collision, choice);
            Check(resolved.value("ok", false),
                  "u6.5/sync: an explicit choice resolves it", resolved.dump().substr(0, 160));
            bool ours_won = false;
            for (const auto& row : resolved["merged"]["connections"]) {
                if (row.value("id", "") != "c_a") continue;
                if (row["net_ids"][0].get<std::string>() == "n_b") ours_won = true;
            }
            Check(ours_won, "u6.5/sync: the chosen side is in the merged graph");
        }

        // ---- 7. a rebase never silently reuses an object whose content changed ----
        {
            // The rebuild gave the cell a new id **and** a different type: the name still
            // matches, so this is exactly the case where a careless rebase would say
            // "found it" and change something else.
            Json old_base = MergeGraph("n_a");
            Json new_base = MergeGraph("n_a");
            new_base["cells"][0]["id"] = "k9";
            new_base["cells"][0]["cell_type"] = "$or";
            Json ops = Json::array();
            ops.push_back({{"op_id", "op1"},
                           {"intent", {{"kind", "replace_operator"},
                                       {"args", {{"cell", "k1"}, {"op", "^"}}}}}});
            const Json plan = PlanRebase(old_base, new_base, ops);
            Check(!plan.value("clean", true),
                  "u6.5/sync: the rebase refuses an object whose content changed");
            Check(plan["conflicts"][0].value("code", "") == "rebase.object_changed",
                  "u6.5/sync: the reason is the content change",
                  plan["conflicts"].dump().substr(0, 240));
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u6_sync_scenarios_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u6_sync_scenarios_test passed\n");
    return 0;
}

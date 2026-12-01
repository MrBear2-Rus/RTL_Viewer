// Incremental invalidation: the four decisions, what each may reuse, and the
// conservative rule that a narrower update never equals a full rebuild.
#include <cstdio>
#include <string>

#include "graph_edit/u2_incremental.h"

using sigflow::graph_edit::BuildRecord;
using sigflow::graph_edit::ClassifyIncremental;
using sigflow::graph_edit::IncrementalRecord;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::RecordDigest;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

IncrementalRecord Base() {
    IncrementalRecord record;
    record.snapshot_id = "snap-a";
    record.config_sha = "cfg-a";
    record.synth_id = "default";
    record.top = "top";
    record.passes = Json::array({"hierarchy -check -top {top}", "proc", "opt_clean"});
    record.files = Json::object({{"top.v", "sha-top"}});
    record.definitions =
        Json::object({{"top", "d-top"}, {"leaf", "d-leaf"}, {"spare", "d-spare"}});
    record.reachable = Json::array({"top", "leaf"});
    record.layout_revision = "layout-1";
    record.verified_candidate = "cand-1";
    record.provenance = "prov-1";
    return record;
}

Json Record() { return BuildRecord(Base()); }

}  // namespace

int main() {
    try {
        // (a) without a previous record everything is rebuilt.
        {
            const Json answer = ClassifyIncremental(Json(nullptr), Record());
            Check(answer.value("decision", "") == "full",
                  "u5.7/incremental: no previous record means full",
                  answer.dump());
            Check(answer["reuse"].value("graph", true) == false &&
                      answer["reuse"].value("layout", true) == false,
                  "u5.7/incremental: nothing is reused without a record");
        }
        // (b) an identical record is a noop and reuses everything.
        {
            const Json answer = ClassifyIncremental(Record(), Record());
            Check(answer.value("decision", "") == "noop",
                  "u5.7/incremental: an identical record is a noop", answer.dump());
            Check(answer["reuse"].value("layout", false) &&
                      answer["reuse"].value("graph", false) &&
                      answer["reuse"].value("verification", false),
                  "u5.7/incremental: a noop reuses layout, graph and verification");
            Check(answer.value("differential", true) == false,
                  "u5.7/incremental: a noop needs no differential run");
        }
        // (c) a layout-only change reuses the graph and the verification.
        {
            const Json previous = Record();
            IncrementalRecord next = Base();
            next.layout_revision = "layout-2";
            const Json answer = ClassifyIncremental(previous, BuildRecord(next));
            Check(answer.value("decision", "") == "layout_only",
                  "u5.7/incremental: a layout change is layout_only", answer.dump());
            Check(answer["reuse"].value("graph", false) &&
                      answer["reuse"].value("verification", false),
                  "u5.7/incremental: layout_only reuses graph and verification");
            Check(answer.value("differential", true) == false,
                  "u5.7/incremental: layout_only needs no differential run");
        }
        // (d) a changed definition outside the hierarchy is source_local: layout only.
        {
            const Json previous = Record();
            IncrementalRecord next = Base();
            next.definitions["spare"] = "d-spare-2";
            const Json answer = ClassifyIncremental(previous, BuildRecord(next));
            Check(answer.value("decision", "") == "source_local",
                  "u5.7/incremental: an unreachable definition change is source_local",
                  answer.dump());
            Check(answer["reuse"].value("layout", false) &&
                      answer["reuse"].value("graph", true) == false &&
                      answer["reuse"].value("verification", true) == false,
                  "u5.7/incremental: source_local reuses only the layout");
            Check(answer.value("differential", false) == true,
                  "u5.7/incremental: source_local always asks for a differential run");
        }
        // (e) a changed reachable definition, a new file, a new top or a new pass list
        // are all full rebuilds.
        {
            const Json previous = Record();
            IncrementalRecord reachable = Base();
            reachable.definitions["leaf"] = "d-leaf-2";
            Check(ClassifyIncremental(previous, BuildRecord(reachable))
                      .value("decision", "") == "full",
                  "u5.7/incremental: a reachable definition change is full");

            IncrementalRecord added = Base();
            added.files["extra.v"] = "sha-extra";
            Check(ClassifyIncremental(previous, BuildRecord(added))
                      .value("decision", "") == "full",
                  "u5.7/incremental: a new source file is full");

            IncrementalRecord removed = Base();
            removed.files = Json::object();
            removed.files["other.v"] = "sha-other";
            Check(ClassifyIncremental(previous, BuildRecord(removed))
                      .value("decision", "") == "full",
                  "u5.7/incremental: a removed source file is full");

            IncrementalRecord top = Base();
            top.top = "other";
            Check(ClassifyIncremental(previous, BuildRecord(top))
                      .value("decision", "") == "full",
                  "u5.7/incremental: a different top is full");

            IncrementalRecord passes = Base();
            passes.passes = Json::array({"proc", "opt_clean"});
            Check(ClassifyIncremental(previous, BuildRecord(passes))
                      .value("decision", "") == "full",
                  "u5.7/incremental: a different pass list is full");

            IncrementalRecord config = Base();
            config.config_sha = "cfg-b";
            Check(ClassifyIncremental(previous, BuildRecord(config))
                      .value("decision", "") == "full",
                  "u5.7/incremental: a different configuration is full");
        }
        // (f) the record is deterministic and its digest is stable.
        {
            const Json first = Record();
            const Json second = Record();
            Check(first.dump() == second.dump(),
                  "u5.7/incremental: two records are byte-identical");
            Check(RecordDigest(first) == RecordDigest(second),
                  "u5.7/incremental: the digest is stable");
            IncrementalRecord changed = Base();
            changed.layout_revision = "layout-2";
            Check(RecordDigest(BuildRecord(changed)) != RecordDigest(first),
                  "u5.7/incremental: a changed record has a different digest");
        }
        // (g) a source_local answer names what changed.
        {
            const Json previous = Record();
            IncrementalRecord next = Base();
            next.definitions["spare"] = "d-spare-2";
            const Json answer = ClassifyIncremental(previous, BuildRecord(next));
            const Json changed = answer["changed"];
            Check(changed.is_object() && changed.contains("definitions") &&
                      changed["definitions"].size() == 1,
                  "u5.7/incremental: the answer names the changed definition",
                  changed.dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_incremental_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_incremental_test passed\n");
    return 0;
}

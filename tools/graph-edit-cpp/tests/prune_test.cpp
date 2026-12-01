// Prune: what it reports, what it removes, and what it refuses to touch.
//
// The tool was verified by hand while it was being built -- and that hand test used the wrong
// fixture once, which is exactly the kind of mistake a suite prevents. This pins the rules:
// a report never changes a byte, an apply removes only what the plan named, an orphan joins
// the removal list only when the caller asks for it, and whatever survives still loads.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_session.h"
#include "graph_edit/u2_store.h"
#include "u2_test_support.h"

using namespace sigflow::graph_edit;
using namespace sigflow::graph_edit::u2;

namespace {

int failures = 0;

void Check(bool condition, const std::string& label) {
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", label.c_str());
    if (!condition) ++failures;
}

std::filesystem::path WorkRoot() {
    const std::filesystem::path root = u2_test::TempRoot() / "prune";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::filesystem::create_directories(root);
    return root;
}

void WriteCurrent(const std::filesystem::path& root, const std::string& revision) {
    nlohmann::json current = {{"schema", "sigflow.sgraph-cpp-current/1"},
                              {"ir_revision_id", revision},
                              {"snapshot_id", "snapshot-a"},
                              {"config_digest", "config-a"}};
    std::filesystem::create_directories(root / "cpp-engine");
    std::ofstream stream(root / "cpp-engine" / "CURRENT.json", std::ios::binary);
    stream << current.dump();
}

int CountRevisions(const std::filesystem::path& revisions) {
    int count = 0;
    std::error_code ignored;
    for (const auto& entry : std::filesystem::directory_iterator(revisions, ignored)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
        std::ifstream stream(entry.path(), std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(stream)),
                               std::istreambuf_iterator<char>());
        if (text.find("sigflow.ir.revision/") != std::string::npos) ++count;
    }
    return count;
}

int CountFiles(const std::filesystem::path& directory) {
    int count = 0;
    std::error_code ignored;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ignored))
        if (entry.is_regular_file()) ++count;
    return count;
}

// A chain of three revisions, one per operation, on top of a single work directory.
struct Store {
    std::filesystem::path root;
    std::filesystem::path revisions;
    std::string head;
};

Store MakeChain(const std::filesystem::path& root, int count) {
    Store store;
    store.root = root;
    store.revisions = root / "cpp-engine" / "ir-revisions";
    std::filesystem::create_directories(store.revisions);
    FileBlobSink sink(store.revisions.string());
    IrRevisionStore revisions(&sink);
    std::string parent;
    std::string error;
    std::string id;
    for (int index = 0; index < count; ++index) {
        LayeredIrBundle bundle;
        if (!u2_test::SampleBundle(&bundle, &error) ||
            !revisions.Commit(bundle, parent, "step" + std::to_string(index), &id, &error)) {
            std::printf("SKIP prune: cannot build the fixture (%s)\n", error.c_str());
            return store;
        }
        parent = id;
    }
    store.head = parent;
    WriteCurrent(root, store.head);
    return store;
}

// A report must not touch the store; an apply must remove exactly what the plan named.
void CheckReportThenApply() {
    const Store store = MakeChain(WorkRoot() / "chain", 3);
    if (store.head.empty()) return;
    const int files_before = CountFiles(store.revisions);
    PrunePlan plan;
    std::string error;
    Check(PlanPrune(store.root.string(), 2, false, &plan, &error),
          "prune: a plan is produced" + (error.empty() ? "" : ": " + error));
    Check(plan.head == store.head, "prune: the plan names the current revision as head");
    Check(plan.kept.size() == 2, "prune: the plan keeps the requested count");
    Check(plan.remove.size() == 1, "prune: the plan removes the one revision past the count");
    Check(plan.orphans.empty(), "prune: a clean chain has no orphans");
    Check(CountFiles(store.revisions) == files_before,
          "prune: reporting changes no file on disk");

    Check(ApplyPrune(store.root.string(), plan, &error), "prune: the plan applies");
    Check(CountFiles(store.revisions) < files_before, "prune: applying removed files");
    Check(CountRevisions(store.revisions) == 2, "prune: two revisions remain");

    // Everything that remains still loads.
    FileBlobSink sink(store.revisions.string());
    IrRevisionStore revisions(&sink);
    IrRevision loaded;
    Check(revisions.Load(plan.kept.front(), nullptr, &loaded, &error),
          "prune: the head still loads after the prune");
    Check(revisions.LoadSummary(plan.kept.front(), &loaded, &error),
          "prune: the manifest check still passes after the prune");
    Check(!revisions.Load(plan.remove.front().revision, nullptr, &loaded, &error),
          "prune: the removed revision is gone");
}

// A revision the chain does not name is reported always and removed only when asked.
void CheckOrphans() {
    const Store store = MakeChain(WorkRoot() / "orphans", 2);
    if (store.head.empty()) return;
    // Point the current session at the root: the newer revision becomes an orphan.
    FileBlobSink sink(store.revisions.string());
    IrRevisionStore revisions(&sink);
    IrRevision head;
    std::string error;
    if (!revisions.LoadSummary(store.head, &head, &error)) return;
    WriteCurrent(store.root, head.parent_revision_id);
    const int files_before = CountFiles(store.revisions);

    PrunePlan plan;
    Check(PlanPrune(store.root.string(), 1, false, &plan, &error),
          "prune: a plan is produced with an orphan present" + (error.empty() ? "" : ": " + error));
    Check(plan.orphans.size() == 1, "prune: the orphan is reported");
    Check(plan.orphans.front().revision == store.head, "prune: the orphan is the newer revision");
    Check(plan.remove.empty(), "prune: without the flag the orphan is not removed");
    Check(CountFiles(store.revisions) == files_before, "prune: reporting leaves the orphan alone");

    PrunePlan with_orphans;
    Check(PlanPrune(store.root.string(), 1, true, &with_orphans, &error),
          "prune: a plan with orphans included is produced");
    Check(with_orphans.remove.size() == 1 && with_orphans.remove.front().revision == store.head,
          "prune: with the flag the orphan joins the removal list");
    Check(ApplyPrune(store.root.string(), with_orphans, &error),
          "prune: the orphan plan applies");
    IrRevision loaded;
    Check(!revisions.Load(store.head, nullptr, &loaded, &error),
          "prune: the orphan is gone");
    Check(revisions.LoadSummary(with_orphans.kept.front(), &loaded, &error),
          "prune: what the chain names still loads");
}

// A request that cannot be honoured is refused instead of doing something surprising.
void CheckRefusals() {
    const Store store = MakeChain(WorkRoot() / "refusals", 1);
    if (store.head.empty()) return;
    PrunePlan plan;
    std::string error;
    Check(!PlanPrune(store.root.string(), 0, false, &plan, &error),
          "prune: keeping nothing is refused");
    Check(!PlanPrune("", 1, false, &plan, &error), "prune: an empty work directory is refused");
    Check(!PlanPrune(store.root.string(), 1, false, nullptr, &error),
          "prune: a missing plan output is refused");
}

}  // namespace

int main() {
    CheckReportThenApply();
    CheckOrphans();
    CheckRefusals();
    if (failures == 0) {
        std::printf("SUMMARY prune_test passed\n");
        return 0;
    }
    std::printf("SUMMARY prune_test failed: %d\n", failures);
    return 1;
}

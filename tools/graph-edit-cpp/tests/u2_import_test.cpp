// Cross-project import: dependency closure, reuse by content, deterministic renaming
// and reference rewriting, all validated before a merge is returned.
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "graph_edit/u2_import.h"

using sigflow::graph_edit::ImportPlan;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::LibraryContentDigest;
using sigflow::graph_edit::PlanImport;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json LoadShipped() {
    std::ifstream input(U2_BASIC_LIBRARY_PATH);
    std::stringstream buffer;
    buffer << input.rdbuf();
    return Json::parse(buffer.str(), nullptr, false);
}

Json* Definition(Json* library, const std::string& name) {
    for (auto& item : (*library)["definitions"]) {
        if (item.is_object() && item.value("name", "") == name) return &item;
    }
    return nullptr;
}

const Json* Definition(const Json& library, const std::string& name) {
    for (const auto& item : library["definitions"]) {
        if (item.is_object() && item.value("name", "") == name) return &item;
    }
    return nullptr;
}

bool HasDefinition(const Json& library, const std::string& name) {
    return Definition(library, name) != nullptr;
}

std::string EntryAction(const Json& entries, const std::string& name) {
    for (const auto& item : entries) {
        if (item.value("name", "") == name) return item.value("action", "");
    }
    return std::string();
}

std::string EntryTarget(const Json& entries, const std::string& name) {
    for (const auto& item : entries) {
        if (item.value("name", "") == name) return item.value("to", "");
    }
    return std::string();
}

}  // namespace

int main() {
    try {
        const Json shipped = LoadShipped();
        Check(shipped.is_object() && shipped.contains("definitions"),
              "u5.12/import: the shipped library loads",
              std::to_string(shipped.value("definitions", Json::array()).size()));

        // (a) importing an entry the target already has, with identical content, is
        // a reuse: nothing is renamed and nothing is duplicated.
        {
            const ImportPlan plan = PlanImport(shipped, shipped, {"and2"});
            Check(plan.ok, "u5.12/import: the plan succeeds", plan.refusal_message);
            Check(EntryAction(plan.entries, "and2") == "reused",
                  "u5.12/import: identical content is reused",
                  plan.entries.dump());
            const Json merged = plan.document["definitions"];
            int count = 0;
            for (const auto& item : merged) {
                if (item.value("name", "") == "and2") ++count;
            }
            Check(count == 1, "u5.12/import: reuse does not duplicate the definition",
                  std::to_string(count));
        }
        // (b) a name that exists with different content is renamed, and a dependent
        // entry is rewritten to the new name.
        {
            Json source = LoadShipped();
            Json target = LoadShipped();
            Json* source_mux = Definition(&source, "mux2");
            Check(source_mux != nullptr, "u5.12/import: mux2 exists in the source");
            (*source_mux)["depends_on"] = Json::array({"and2"});
            Json* target_and = Definition(&target, "and2");
            (*target_and)["version"] = "9.9.9";        // same name, different content
            const ImportPlan plan = PlanImport(source, target, {"mux2"});
            Check(plan.ok, "u5.12/import: the closure plan succeeds",
                  plan.refusal_message);
            Check(EntryAction(plan.entries, "and2") == "renamed",
                  "u5.12/import: a colliding dependency is renamed",
                  plan.entries.dump());
            const std::string renamed = EntryTarget(plan.entries, "and2");
            Check(renamed.rfind("imported_and2", 0) == 0,
                  "u5.12/import: the renamed entry uses the prefix", renamed);
            const Json* merged_mux = Definition(plan.document, EntryTarget(plan.entries,
                                                                          "mux2"));
            Check(merged_mux != nullptr, "u5.12/import: the dependent is imported");
            const Json dependencies = merged_mux->value("depends_on", Json::array());
            Check(dependencies.size() == 1 &&
                      dependencies[0].get<std::string>() == renamed,
                  "u5.12/import: the dependent's reference is rewritten",
                  dependencies.dump());
            Check(HasDefinition(plan.document, renamed),
                  "u5.12/import: the renamed dependency is in the merged library");
            Check(HasDefinition(plan.document, "and2"),
                  "u5.12/import: the target's own definition survives");
        }
        // (c) the closure is transitive and complete.
        {
            Json source = LoadShipped();
            Json target = LoadShipped();
            (*Definition(&source, "mux2"))["depends_on"] = Json::array({"and2"});
            (*Definition(&source, "half_adder"))["dependencies"] =
                Json::array({"mux2"});
            (*Definition(&target, "mux2"))["version"] = "9.9.8";
            (*Definition(&target, "and2"))["version"] = "9.9.7";
            const ImportPlan plan = PlanImport(source, target, {"half_adder"});
            Check(plan.ok, "u5.12/import: the transitive plan succeeds",
                  plan.refusal_message);
            int renamed = 0;
            for (const auto& item : plan.entries) {
                if (item.value("action", "") == "renamed") ++renamed;
            }
            Check(renamed == 2,
                  "u5.12/import: both colliding dependencies are renamed",
                  plan.entries.dump());
        }
        // (d) refusals: unknown name, empty selection, missing dependency.
        {
            const ImportPlan unknown = PlanImport(shipped, shipped, {"ghost"});
            Check(!unknown.ok && unknown.refusal_code == "import.unknown_name",
                  "u5.12/import: an unknown name is refused", unknown.refusal_code);
            const ImportPlan empty = PlanImport(shipped, shipped, {});
            Check(!empty.ok && empty.refusal_code == "import.empty_selection",
                  "u5.12/import: an empty selection is refused", empty.refusal_code);
            Json source = LoadShipped();
            (*Definition(&source, "mux2"))["depends_on"] = Json::array({"ghost"});
            const ImportPlan missing = PlanImport(source, shipped, {"mux2"});
            Check(!missing.ok && missing.refusal_code == "import.unknown_dependency",
                  "u5.12/import: a missing dependency is refused", missing.refusal_code);
        }
        // (e) content identity is what "reused" decides on.
        {
            Check(LibraryContentDigest(shipped, "and2") ==
                      LibraryContentDigest(shipped, "and2"),
                  "u5.12/import: the digest is stable");
            Check(LibraryContentDigest(shipped, "and2") !=
                      LibraryContentDigest(shipped, "xor2"),
                  "u5.12/import: two definitions have different digests");
        }
        // (f) the merged library is a new document, the target is untouched.
        {
            Json target = LoadShipped();
            const Json before = target;
            const ImportPlan plan = PlanImport(shipped, target, {"and2"});
            Check(target.dump() == before.dump(),
                  "u5.12/import: the plan does not mutate the target");
            (void)plan;
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_import_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_import_test passed\n");
    return 0;
}

// U5.12: an editable library with a version lock, and instances that can be upgraded.
// Republishing different content under an existing version is refused; upgrading rewrites
// the pin and records where it came from.
#include <cstdio>
#include <string>

#include "graph_edit/u2_library_ops.h"
#include "graph_edit/u2_template.h"

using sigflow::graph_edit::CheckLibraryEdit;
using sigflow::graph_edit::EmptyLibrary;
using sigflow::graph_edit::IsLibraryScope;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::LibraryScopes;
using sigflow::graph_edit::Publish;
using sigflow::graph_edit::Resolve;
using sigflow::graph_edit::UpgradeInstances;
using sigflow::graph_edit::VerifyLibrary;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

// A minimal but valid fragment as the library validator wants it.
Json Fragment(const std::string& name) {
    return {{"schema", "sigflow.ir/fragment/1"},
            {"name", name},
            {"status", "preview"},
            {"refusal", nullptr},
            {"loop_check", {{"cycles", Json::array()}}},
            {"diagnostics", Json::array()},
            {"limits", Json::array()},
            {"source", {{"schema", "sigflow.ir/fragment-source/1"},
                        {"mode", "frozen-config"},
                        {"graph_version", "v1"},
                        {"definition_name", "top"}}},
            {"definition", {{"id", "dtop"}, {"name", "top"}}},
            {"selection", Json::array({})},
            {"ports", Json::array({{{"schema", "sigflow.ir/fragment-port/1"},
                                    {"name", "a"},
                                    {"direction", "input"},
                                    {"width", 1},
                                    {"bits", Json::array({"b0"})}}})},
            {"nets", Json::array({{{"name", "n1"},
                                   {"width", 1},
                                   {"bits", Json::array({"b0"})}}})},
            {"internal_nets", Json::array()},
            {"constants", Json::array()},
            {"objects", Json::array({{{"kind", "instance"},
                                      {"name", "u1"},
                                      {"type", "leaf"}}})},
            {"capabilities", {{"library_persistence", true},
                              {"semantics", false},
                              {"emission", false},
                              {"proof", false}}},
            {"preview_only", true}};
}

struct Published {
    Json library;
    Json entry;
};

// Publishes version `version` of `name`; the content differs per version so the digest
// differs too.
Published PublishVersion(Json library, const std::string& name, int version) {
    Json fragment = Fragment(name);
    fragment["internal_nets"] = Json::array({"v" + std::to_string(version)});
    const Json built = sigflow::graph_edit::BuildEntry(fragment, name, version);

    Published result;
    result.entry = built.value("ok", false) ? built["entry"] : Json::object();
    const Json published = Publish(library, result.entry, "project");
    result.library = published.value("ok", false) ? published["library"] : library;
    return result;
}

}  // namespace

int main() {
    try {
        // (a) the scopes are declared.
        {
            Check(LibraryScopes().size() == 3, "u5.12/library: three scopes",
                  LibraryScopes().dump());
            Check(IsLibraryScope("project") && IsLibraryScope("user") &&
                      IsLibraryScope("builtin-custom"),
                  "u5.12/library: the declared scopes are accepted");
            Check(!IsLibraryScope("scratch"), "u5.12/library: an undeclared scope is not");
            Check(!EmptyLibrary("scratch").value("ok", true),
                  "u5.12/library: an empty library in an undeclared scope is refused");
        }
        // (b) publishing stores an entry with its scope, and the library verifies.
        {
            Json library = EmptyLibrary("project", "project");
            const Published published = PublishVersion(library, "adder", 1);
            Check(published.library["templates"].size() == 1,
                  "u5.12/library: the entry is stored");
            // The scope is part of the stored document (and therefore of its digest).
            const Json stored = published.library["templates"][0];
            Check(stored.value("scope", "") == "project",
                  "u5.12/library: the stored entry carries its scope",
                  stored.dump().substr(0, 200));
            const Json report = VerifyLibrary(published.library);
            Check(report.value("ok", false), "u5.12/library: the library verifies",
                  report["problems"].dump().substr(0, 200));
            // Republishing the identical entry is a no-op, not a duplicate.
            // Republishing means publishing the *stored* entry: the scope is part of
            // its content, so the unscoped original is legitimately a different entry.
            const Json again = Publish(published.library, stored, "project");
            Check(again.value("ok", false) && !again.value("published", true),
                  "u5.12/library: the identical entry is not stored twice",
                  again.dump().substr(0, 160));
        }
        // (c) a new version keeps the old one; the same version with different content
        //     is refused.
        {
            Json library = EmptyLibrary("project", "project");
            const Published first = PublishVersion(library, "adder", 1);
            const Published second = PublishVersion(first.library, "adder", 2);
            Check(second.library["templates"].size() == 2,
                  "u5.12/library: publishing a new version keeps the old one",
                  std::to_string(second.library["templates"].size()));
            // Same version, different content: change a field and republish.
            Json tampered = second.entry;
            tampered["digest"] = "sha256:different";
            const Json clash = Publish(second.library, tampered, "project");
            Check(!clash.value("ok", true) &&
                      clash["refusal"].value("code", "") == "library.version_conflict",
                  "u5.12/library: a version cannot be rewritten",
                  clash["refusal"].dump());
        }
        // (d) resolve picks the newest version, or an exact one.
        {
            Json library = EmptyLibrary("user", "user");
            library = PublishVersion(library, "pair", 1).library;
            library = PublishVersion(library, "pair", 2).library;
            const Json newest = Resolve(library, "pair");
            Check(newest.value("ok", false) && newest["entry"].value("version", 0) == 2,
                  "u5.12/library: resolve returns the newest version",
                  newest.dump().substr(0, 160));
            const Json exact = Resolve(library, "pair", 1);
            Check(exact.value("ok", false) && exact["entry"].value("version", 0) == 1,
                  "u5.12/library: resolve can pin an exact version");
            Check(!Resolve(library, "pair", 9).value("ok", true),
                  "u5.12/library: an unknown version is refused");
            Check(!Resolve(library, "ghost").value("ok", true),
                  "u5.12/library: an unknown name is refused");
        }
        // (e) upgrading rewrites the pins and records where they came from.
        {
            Json library = EmptyLibrary("project", "project");
            library = PublishVersion(library, "adder", 1).library;
            library = PublishVersion(library, "adder", 2).library;
            const Json entries = library["templates"];
            std::string digest1, digest2;
            for (const auto& entry : entries) {
                if (entry.value("version", 0) == 1) digest1 = entry.value("digest", "");
                if (entry.value("version", 0) == 2) digest2 = entry.value("digest", "");
            }
            Json instances = Json::array(
                {{{"id", "i1"},
                  {"name", "u1"},
                  {"library", {{"name", "adder"}, {"version", 1}, {"digest", digest1}}}},
                 {{"id", "i2"},
                  {"name", "u2"},
                  {"library", {{"name", "adder"}, {"version", 2},
                               {"digest", digest2}}}}});
            const Json upgraded = UpgradeInstances(instances, library, "adder");
            Check(upgraded.value("ok", false), "u5.12/library: the upgrade applies",
                  upgraded.dump().substr(0, 200));
            Check(upgraded["counts"].value("changed", 0) == 1 &&
                      upgraded["counts"].value("already_current", 0) == 1,
                  "u5.12/library: only the stale instance changes",
                  upgraded["counts"].dump());
            const Json next = upgraded["instances"];
            bool linked = false;
            for (const auto& item : next) {
                if (item.value("id", "") != "i1") continue;
                const Json lock = item.value("library", Json::object());
                if (lock.value("version", 0) == 2 &&
                    lock.value("upgraded_from", 0) == 1) {
                    linked = true;
                }
            }
            Check(linked, "u5.12/library: the instance records what it was upgraded from",
                  next.dump().substr(0, 240));
            // Upgrading again is refused as already current.
            const Json again = UpgradeInstances(next, library, "adder");
            Check(!again.value("ok", true) &&
                      again["refusal"].value("code", "") == "library.already_current",
                  "u5.12/library: a second upgrade is a no-op refusal",
                  again["refusal"].dump());
        }
        // (f) a single instance can be upgraded on its own.
        {
            Json library = EmptyLibrary("project", "project");
            library = PublishVersion(library, "adder", 1).library;
            const Json v1 = Resolve(library, "adder", 1)["entry"];
            const std::string digest1 = v1.value("digest", "");
            library = PublishVersion(library, "adder", 2).library;
            Json instances = Json::array(
                {{{"id", "i1"}, {"library", {{"name", "adder"}, {"version", 1},
                                             {"digest", digest1}}}},
                 {{"id", "i2"}, {"library", {{"name", "adder"}, {"version", 1},
                                             {"digest", digest1}}}}});
            const Json single = UpgradeInstances(instances, library, "adder", "i1");
            Check(single.value("ok", false) &&
                      single["counts"].value("changed", 0) == 1,
                  "u5.12/library: one instance can be upgraded alone",
                  single.dump().substr(0, 200));
            Check(single["instances"][1]["library"].value("version", 0) == 1,
                  "u5.12/library: the other instance keeps its version");
            Check(!UpgradeInstances(instances, library, "ghost").value("ok", true),
                  "u5.12/library: upgrading an unknown entry is refused");
        }
        // (g) what may be edited on an entry, and what may not.
        {
            Check(CheckLibraryEdit("symbol").value("ok", false),
                  "u5.12/library: the symbol is editable");
            const Json ports = CheckLibraryEdit("ports");
            Check(ports.value("ok", false) &&
                      ports.value("requires", "") == "a new version",
                  "u5.12/library: port edits require a new version",
                  ports.dump().substr(0, 160));
            const Json behaviour = CheckLibraryEdit("behaviour");
            Check(!behaviour.value("ok", true) &&
                      behaviour.value("state", "") == "refused_by_design",
                  "u5.12/library: behaviour editing is refused by design",
                  behaviour.dump().substr(0, 200));
            Check(behaviour["refusal"].value("code", "") ==
                      "library.behaviour_not_modelled",
                  "u5.12/library: the refusal says why");
            Check(!CheckLibraryEdit("vibes").value("ok", true),
                  "u5.12/library: an unknown aspect is refused");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_library_ops_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_library_ops_test passed\n");
    return 0;
}

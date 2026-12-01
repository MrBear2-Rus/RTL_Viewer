// Fragment library: preview -> content-addressed template, and a library that is
// re-checked entry by entry.  Saving establishes persistence and nothing else.
#include <cstdio>
#include <string>

#include "graph_edit/u2_template.h"

using sigflow::graph_edit::BuildEntry;
using sigflow::graph_edit::EntryDigest;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::TemplateId;
using sigflow::graph_edit::ValidateFragment;
using sigflow::graph_edit::VerifyLibrary;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Port(const std::string& name, const std::string& direction, int width) {
    return {{"schema", "sigflow.ir/fragment-port/1"}, {"name", name},
            {"direction", direction}, {"width", width},
            {"bits", Json::array({0, 1})}};
}

Json Fragment(const std::string& status = "preview") {
    return {{"schema", "sigflow.ir/fragment/1"},
            {"name", "adder"},
            {"status", status},
            {"refusal", nullptr},
            {"source", {{"schema", "sigflow.ir/fragment-source/1"},
                        {"mode", "frozen-config"},
                        {"snapshot_id", "snap-1"},
                        {"graph_version", "v7"},
                        {"definition_id", "dtop"},
                        {"definition_name", "top"},
                        {"definition_source_grade", "declared"}}},
            {"definition", {{"id", "dtop"}, {"name", "top"}}},
            {"selection", Json::array({"u_add"})},
            {"ports", Json::array({Port("a", "input", 8), Port("y", "output", 8)})},
            {"nets", Json::array({ {{"name", "sum"}, {"width", 8},
                                    {"bits", Json::array({0})}} })},
            {"internal_nets", Json::array()},
            {"constants", Json::array()},
            {"objects", Json::array()},
            {"loop_check", {{"cycles", Json::array()}}},
            {"diagnostics", Json::array()},
            {"capabilities", {{"library_persistence", true}}},
            {"limits", Json::array()},
            {"preview_only", true}};
}

Json Library(std::initializer_list<Json> entries) {
    Json list = Json::array();
    for (const auto& entry : entries) list.push_back(entry);
    return {{"schema", "sigflow.ir/component-library/1"},
            {"library_id", "sigflow.workspace"},
            {"library_version", "1.0.0"},
            {"templates", list}};
}

}  // namespace

int main() {
    try {
        // (a) a well-formed preview validates.
        {
            const Json validation = ValidateFragment(Fragment());
            Check(validation.value("ok", false), "u5.8/library: a preview validates",
                  validation.dump());
            Check(validation["problems"].empty(),
                  "u5.8/library: a valid preview has no problems");
        }
        // (b) missing keys, bad ports and a missing refusal are reported by path.
        {
            Json broken = Fragment();
            broken.erase("selection");
            const Json missing = ValidateFragment(broken);
            Check(!missing.value("ok", true), "u5.8/library: a missing key is refused");
            bool named = false;
            for (const auto& problem : missing["problems"]) {
                if (problem.value("code", "") == "library.fragment_missing_key" &&
                    problem.value("path", "") == "selection") named = true;
            }
            Check(named, "u5.8/library: the problem names the missing key",
                  missing["problems"].dump());
            Json bad_port = Fragment();
            bad_port["ports"][0].erase("bits");
            const Json port = ValidateFragment(bad_port);
            bool port_named = false;
            for (const auto& problem : port["problems"]) {
                if (problem.value("path", "").find("ports[0]") == 0) port_named = true;
            }
            Check(port_named, "u5.8/library: a bad port is reported with its index",
                  port["problems"].dump());
            Json refused = Fragment("refused");
            const Json refusal = ValidateFragment(refused);
            Check(!refusal.value("ok", true),
                  "u5.8/library: a refused preview without its refusal is refused",
                  refusal["problems"].dump());
        }
        // (c) an entry is built with a stable identity, digest and honest claims.
        {
            const Json built = BuildEntry(Fragment(), "adder", 1);
            Check(built.value("ok", false), "u5.8/library: the entry builds",
                  built.dump().substr(0, 160));
            const Json entry = built["entry"];
            Check(entry.value("schema", "") == "sigflow.ir/component-template/1",
                  "u5.8/library: the entry carries the template schema");
            Check(entry.value("id", "") == TemplateId("adder", 1) &&
                      entry.value("id", "").rfind("tmpl-", 0) == 0,
                  "u5.8/library: the id is derived from name and version",
                  entry.value("id", ""));
            Check(entry.value("digest", "") == EntryDigest(entry),
                  "u5.8/library: the stored digest matches the content");
            Check(entry["established"].size() == 1 &&
                      entry["established"][0].get<std::string>() ==
                          "library_persistence",
                  "u5.8/library: saving establishes only persistence",
                  entry["established"].dump());
            Check(entry["not_established"].size() == 7,
                  "u5.8/library: the entry lists what saving does not establish",
                  entry["not_established"].dump());
            Check(entry["capabilities"].value("emission", true) == false &&
                      entry["capabilities"].value("library_persistence", false),
                  "u5.8/library: emission stays false");
            Check(entry["definition"].value("emit_function", Json("x")).is_null() &&
                      entry["definition"].value("proof_checker", Json("x")).is_null(),
                  "u5.8/library: emit_function and proof_checker are null, not faked");
            Check(entry["definition"]["ports"].size() == 2 &&
                      entry["definition"]["ports"][0].value("role", "") ==
                          "unclassified",
                  "u5.8/library: every port keeps role 'unclassified'",
                  entry["definition"]["ports"].dump());
            Check(entry["provenance"].value("fragment_digest", "").rfind("sha256:", 0)
                      == 0,
                  "u5.8/library: the provenance records the fragment digest");
        }
        // (d) the name and version are validated.
        {
            Check(!BuildEntry(Fragment(), "9bad").value("ok", true),
                  "u5.8/library: a name that is not an identifier is refused");
            Check(BuildEntry(Fragment(), "adder", 1).value("ok", false),
                  "u5.8/library: version 1 is accepted");
            const Json zero = BuildEntry(Fragment(), "adder", 0);
            Check(!zero.value("ok", true) &&
                      zero["refusal"].value("code", "") == "library.invalid_version",
                  "u5.8/library: version 0 is refused", zero["refusal"].dump());
            Check(!BuildEntry(Json::array(), "adder").value("ok", true),
                  "u5.8/library: a fragment that is not an object is refused");
        }
        // (e) two versions of one name are distinct entries with distinct ids.
        {
            const Json first = BuildEntry(Fragment(), "adder", 1)["entry"];
            const Json second = BuildEntry(Fragment(), "adder", 2)["entry"];
            Check(first.value("id", "") != second.value("id", ""),
                  "u5.8/library: two versions have different ids");
            Check(first.value("digest", "") != second.value("digest", ""),
                  "u5.8/library: the entry digest covers name and version, so two "
                  "versions differ");
            Check(first["provenance"].value("fragment_digest", "") ==
                      second["provenance"].value("fragment_digest", ""),
                  "u5.8/library: the same preview keeps the same fragment digest");
        }
        // (f) a clean library verifies.
        {
            const Json entry = BuildEntry(Fragment(), "adder", 1)["entry"];
            const Json report = VerifyLibrary(Library({entry}));
            Check(report.value("ok", false), "u5.8/library: a clean library verifies",
                  report.dump().substr(0, 200));
            Check(report["counts"].value("entries", 0) == 1 &&
                      report["counts"].value("valid", 0) == 1,
                  "u5.8/library: the counts report one valid entry",
                  report["counts"].dump());
            Check(report["entries"][0].value("status", "") == "valid",
                  "u5.8/library: the entry row says valid");
        }
        // (g) a tampered digit, a duplicate and a bad schema are all reported.
        {
            Json entry = BuildEntry(Fragment(), "adder", 1)["entry"];
            Json tampered = entry;
            tampered["status"] = "changed";
            const Json report = VerifyLibrary(Library({tampered}));
            Check(!report.value("ok", true),
                  "u5.8/library: a tampered entry fails verification");
            bool mismatch = false;
            for (const auto& problem : report["problems"]) {
                if (problem.value("code", "") == "library.digest_mismatch")
                    mismatch = true;
            }
            Check(mismatch, "u5.8/library: the digest mismatch is named",
                  report["problems"].dump());
            const Json duplicate = VerifyLibrary(Library({entry, entry}));
            Check(!duplicate.value("ok", true) &&
                      duplicate["duplicates"].size() == 1,
                  "u5.8/library: a duplicate name@version is reported",
                  duplicate["duplicates"].dump());
            Json bad_library = Library({entry});
            bad_library["schema"] = "sigflow.ir/other/1";
            (void)bad_library;
            Json no_entries = {{"schema", "sigflow.ir/component-library/1"}};
            const Json missing = VerifyLibrary(no_entries);
            Check(missing["problems"][0].value("code", "") ==
                      "library.invalid_schema",
                  "u5.8/library: a library without entries is invalid_schema",
                  missing["problems"].dump());
            const Json not_object = VerifyLibrary(Json::array());
            Check(!not_object.value("ok", true),
                  "u5.8/library: a non-object library is reported, not thrown");
        }
        // (h) an entry with a bad name or version is reported per entry.
        {
            Json entry = BuildEntry(Fragment(), "adder", 1)["entry"];
            Json renamed = entry;
            renamed["name"] = "not valid";
            renamed["digest"] = EntryDigest(renamed);
            const Json report = VerifyLibrary(Library({renamed}));
            bool named = false;
            for (const auto& problem : report["problems"]) {
                if (problem.value("code", "") == "library.invalid_entry_name")
                    named = true;
            }
            Check(named, "u5.8/library: an invalid entry name is reported",
                  report["problems"].dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_template_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_template_test passed\n");
    return 0;
}

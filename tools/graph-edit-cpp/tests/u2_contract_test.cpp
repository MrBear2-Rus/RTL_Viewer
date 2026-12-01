// U2.7: the component contract.  A copy mints a new identity, and an extracted record
// may not pretend to be a source mapping.
#include <cstdio>
#include <string>

#include "graph_edit/u2_contract.h"

using sigflow::graph_edit::CheckInstanceContract;
using sigflow::graph_edit::CheckProvenance;
using sigflow::graph_edit::CloneInstance;
using sigflow::graph_edit::Json;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json SourceRecord(const std::string& file, int start, int end) {
    return {{"kind", "source"},
            {"source", {{"file", file}, {"start", start}, {"end", end}}}};
}

Json ExtractedRecord(const std::string& from) {
    return {{"kind", "extracted"}, {"from", from}, {"source", nullptr}};
}

Json Instance(const std::string& id) {
    return {{"id", id},
            {"library", {{"id", "sigflow.basic"}, {"version", "1.2.0"},
                         {"digest", "sha256:abc"}}},
            {"bindings", {{"a", "n1"}, {"y", "n2"}}},
            {"capabilities", {{"semantics", true}, {"emission", true}}},
            {"provenance", SourceRecord("top.v", 10, 20)}};
}

}  // namespace

int main() {
    try {
        // (a) a source record with a real span is honest.
        {
            const Json ok = CheckProvenance(SourceRecord("top.v", 10, 20));
            Check(ok.value("ok", false), "u2.7/contract: a source record with a span is honest",
                  ok.dump());
            Check(ok.value("kind", "") == "source" && ok.value("has_span", false),
                  "u2.7/contract: the record reports its kind and span");
        }
        // (b) an extracted record without a span is honest, and says it has none.
        {
            const Json ok = CheckProvenance(ExtractedRecord("inst-1"));
            Check(ok.value("ok", false),
                  "u2.7/contract: an extracted record is honest", ok.dump());
            Check(ok.value("note", "").find("must not be given one") !=
                      std::string::npos,
                  "u2.7/contract: the note says it may not be given a span",
                  ok.value("note", ""));
        }
        // (c) THE rule: an extracted record claiming a span is masquerading.
        {
            Json masquerade = ExtractedRecord("inst-1");
            masquerade["source"] = {{"file", "top.v"}, {"start", 10}, {"end", 20}};
            const Json refused = CheckProvenance(masquerade);
            Check(!refused.value("ok", true),
                  "u2.7/contract: an extracted record with a span is refused");
            Check(refused["refusal"].value("code", "") == "contract.masquerade",
                  "u2.7/contract: the refusal names the masquerade",
                  refused["refusal"].dump());
            Check(refused["refusal"].value("message", "").find("history") !=
                      std::string::npos,
                  "u2.7/contract: the refusal explains what is being presented",
                  refused["refusal"].value("message", ""));
        }
        // (d) a source record without a span is not a mapping.
        {
            const Json refused = CheckProvenance({{"kind", "source"}});
            Check(refused["refusal"].value("code", "") == "contract.missing_source",
                  "u2.7/contract: a source record without a span is refused",
                  refused["refusal"].dump());
            const Json half = CheckProvenance(
                {{"kind", "source"}, {"source", {{"file", "top.v"}}}});
            Check(half["refusal"].value("code", "") == "contract.missing_source",
                  "u2.7/contract: a file without a span is not a location");
        }
        // (e) an undeclared kind is refused.
        {
            const Json refused = CheckProvenance({{"kind", "vibes"}});
            Check(refused["refusal"].value("code", "") == "contract.bad_provenance",
                  "u2.7/contract: an undeclared provenance kind is refused");
        }
        // (f) a copy mints a new id, links back, and drops the source mapping.
        {
            const Json original = Instance("inst-1");
            const Json cloned = CloneInstance(original, "inst-2");
            Check(cloned.value("ok", false), "u2.7/contract: the copy is created",
                  cloned.dump().substr(0, 200));
            const Json copy = cloned["instance"];
            Check(copy.value("id", "") == "inst-2" &&
                      copy.value("copied_from", "") == "inst-1",
                  "u2.7/contract: the copy has a new id and records its origin",
                  copy.dump().substr(0, 160));
            Check(copy["provenance"].value("kind", "") == "extracted",
                  "u2.7/contract: the copy's provenance is extracted");
            Check(!copy.contains("source") && !copy.contains("location"),
                  "u2.7/contract: the copy keeps no source mapping of its own");
            Check(copy["provenance"]["source"].is_null(),
                  "u2.7/contract: its provenance points at no source location");
            // The original is untouched.
            Check(original.value("provenance", Json::object()).value("kind", "") ==
                      "source" &&
                      original.contains("provenance"),
                  "u2.7/contract: the original keeps its source provenance");
        }
        // (g) a copy may not reuse the original's id, and needs an id at all.
        {
            const Json original = Instance("inst-1");
            Check(CloneInstance(original, "inst-1")["refusal"].value("code", "") ==
                      "contract.duplicate_identity",
                  "u2.7/contract: a copy with the same id is refused");
            Check(CloneInstance(original, "")["refusal"].value("code", "") ==
                      "contract.bad_instance",
                  "u2.7/contract: a copy without an id is refused");
            Check(CloneInstance(Json::array(), "x")["refusal"].value("code", "") ==
                      "contract.bad_instance",
                  "u2.7/contract: a non-object instance is refused");
        }
        // (h) the instance contract: everything present passes.
        {
            const Json ok = CheckInstanceContract(Instance("inst-1"));
            Check(ok.value("ok", false), "u2.7/contract: a complete instance passes",
                  ok.dump().substr(0, 220));
            Check(ok["library"].value("digest", "") == "sha256:abc",
                  "u2.7/contract: the library lock names id, version and digest");
        }
        // (i) each missing piece is reported with its own code.
        {
            Json missing_lock = Instance("inst-1");
            missing_lock.erase("library");
            Check(CheckInstanceContract(missing_lock)["refusal"]["problems"][0]
                          .value("code", "") == "contract.unlocked_library",
                  "u2.7/contract: a missing library lock is reported");
            Json partial_lock = Instance("inst-1");
            partial_lock["library"] = {{"id", "sigflow.basic"}, {"version", "1.2.0"}};
            Check(CheckInstanceContract(partial_lock)["refusal"]["problems"][0]
                          .value("code", "") == "contract.unlocked_library",
                  "u2.7/contract: a lock without a digest is not a lock");
            Json no_bindings = Instance("inst-1");
            no_bindings.erase("bindings");
            Check(CheckInstanceContract(no_bindings)["refusal"]["problems"][0]
                          .value("code", "") == "contract.missing_bindings",
                  "u2.7/contract: missing bindings are reported");
            Json no_provenance = Instance("inst-1");
            no_provenance.erase("provenance");
            Check(CheckInstanceContract(no_provenance)["refusal"]["problems"][0]
                          .value("code", "") == "contract.missing_provenance",
                  "u2.7/contract: missing provenance is reported");
        }
        // (j) a masquerading instance fails the contract, not just the record.
        {
            Json bad = Instance("inst-1");
            bad["provenance"] = {{"kind", "extracted"},
                                 {"source", {{"file", "top.v"}, {"start", 1}, {"end", 2}}}};
            const Json result = CheckInstanceContract(bad);
            Check(!result.value("ok", true),
                  "u2.7/contract: a masquerading instance fails the contract");
            bool named = false;
            for (const auto& problem : result["refusal"]["problems"]) {
                if (problem.value("code", "") == "contract.masquerade") named = true;
            }
            Check(named, "u2.7/contract: the masquerade is the reported problem",
                  result["refusal"]["problems"].dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_contract_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_contract_test passed\n");
    return 0;
}

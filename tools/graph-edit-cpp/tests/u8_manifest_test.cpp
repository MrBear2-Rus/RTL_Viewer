// U8.6: the proof manifest.  Every binding is required, the result must satisfy the status
// contract, and a change to any bound value voids the whole thing.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u8_manifest.h"

using sigflow::graph_edit::CheckManifestValid;
using sigflow::graph_edit::CreateProofManifest;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::ManifestDigest;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Request() {
    Json request = Json::object();
    request["candidate"] = {{"digest", "sha256:cand"}};
    request["reference"] = {{"digest", "sha256:ref"}, {"kind", "postcondition"}};
    request["baseline"] = {{"graph_digest", "sha256:graph"},
                           {"files_digest", "sha256:files"}};
    request["config"] = {{"digest", "sha256:config"}};
    request["semantic_domain"] = {{"kind", "equivalence"},
                                  {"scope", Json::array({"y"})}};
    request["solver"] = {{"name", "yosys-sat"}, {"version", "0.49"}};
    request["method"] = "bounded-model-check";
    request["assumptions"] = Json::array({"single clock", "no X in inputs"});
    request["budget"] = {{"timeout_ms", 60000}};
    request["result"] = {{"status", "Proved"}, {"unbounded", true},
                         {"method", "induction"}};
    return request;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) a complete request produces a manifest that binds everything.
        {
            const Json manifest = CreateProofManifest(Request());
            Check(manifest.value("ok", false), "u8.6/manifest: the manifest is created",
                  manifest.dump().substr(0, 200));
            Check(manifest.value("manifest_digest", "").size() == 64,
                  "u8.6/manifest: it carries its own digest");
            Check(manifest["bound"].size() == 10,
                  "u8.6/manifest: ten bindings are recorded",
                  std::to_string(manifest["bound"].size()));
            bool has_solver = false;
            for (const auto& item : manifest["bound"]) {
                if (item.get<std::string>() == "solver") has_solver = true;
            }
            Check(has_solver, "u8.6/manifest: the solver version is among them");
        }
        // (b) every binding is required.
        {
            for (const char* key : {"candidate", "reference", "baseline", "config",
                                    "semantic_domain", "solver", "method", "assumptions",
                                    "budget", "result"}) {
                Json request = Request();
                request.erase(key);
                const Json refused = CreateProofManifest(request);
                Check(!refused.value("ok", true) &&
                          refused["refusal"].value("code", "") == "manifest.missing_field",
                      std::string("u8.6/manifest: a manifest without '") + key +
                          "' is refused");
            }
        }
        // (c) a solver without a version is not a binding.
        {
            Json request = Request();
            request["solver"] = {{"name", "yosys-sat"}};
            Check(!CreateProofManifest(request).value("ok", true),
                  "u8.6/manifest: a solver without a version is refused");
        }
        // (d) the result must satisfy the status contract.
        {
            Json request = Request();
            request["result"] = {{"status", "Refuted"}};
            const Json refused = CreateProofManifest(request);
            Check(!refused.value("ok", true) &&
                      refused["refusal"].value("code", "") == "manifest.bad_result",
                  "u8.6/manifest: a Refuted without a witness is refused",
                  refused["refusal"].dump().substr(0, 240));
            request["result"] = {{"status", "Sampled"}};
            Check(!CreateProofManifest(request).value("ok", true),
                  "u8.6/manifest: Sampled without its budget is refused");
        }
        // (e) unchanged inputs validate.
        {
            const Json manifest = CreateProofManifest(Request());
            const Json valid = CheckManifestValid(manifest, Request());
            Check(valid.value("valid", false), "u8.6/manifest: unchanged inputs validate",
                  valid.dump().substr(0, 200));
            Check(valid["changed"].empty(), "u8.6/manifest: nothing is reported as changed");
        }
        // (f) changing any single binding voids the whole manifest.
        {
            const Json manifest = CreateProofManifest(Request());
            struct Case {
                const char* binding;
                Json (*mutate)(Json);
            };
            // Each case changes one binding and expects invalidation.
            auto expect_invalid = [&manifest](const std::string& binding,
                                              Json current) {
                const Json result = CheckManifestValid(manifest, current);
                bool named = false;
                for (const auto& item : result["changed"]) {
                    if (item.value("binding", "") == binding) named = true;
                }
                return result.value("valid", true) == false && named;
            };
            Json candidate_changed = Request();
            candidate_changed["candidate"] = {{"digest", "sha256:other"}};
            Check(expect_invalid("candidate", candidate_changed),
                  "u8.6/manifest: a new candidate voids the manifest");
            Json solver_changed = Request();
            solver_changed["solver"] = {{"name", "yosys-sat"}, {"version", "0.50"}};
            Check(expect_invalid("solver", solver_changed),
                  "u8.6/manifest: a new solver version voids the manifest");
            Json domain_changed = Request();
            domain_changed["semantic_domain"] = {{"kind", "preserve"},
                                                 {"scope", Json::array({"y"})}};
            Check(expect_invalid("semantic_domain", domain_changed),
                  "u8.6/manifest: a new semantic domain voids the manifest");
            Json config_changed = Request();
            config_changed["config"] = {{"digest", "sha256:other-config"}};
            Check(expect_invalid("config", config_changed),
                  "u8.6/manifest: a new configuration voids the manifest");
            Json reference_changed = Request();
            reference_changed["reference"] = {{"digest", "sha256:other-ref"},
                                              {"kind", "postcondition"}};
            Check(expect_invalid("reference", reference_changed),
                  "u8.6/manifest: a new reference voids the manifest");
            Json assumption_changed = Request();
            assumption_changed["assumptions"] = Json::array({"single clock"});
            Check(expect_invalid("assumptions", assumption_changed),
                  "u8.6/manifest: a dropped assumption voids the manifest");
            Json baseline_changed = Request();
            baseline_changed["baseline"] = {{"graph_digest", "sha256:other-graph"},
                                            {"files_digest", "sha256:files"}};
            Check(expect_invalid("baseline", baseline_changed),
                  "u8.6/manifest: a new baseline voids the manifest");
        }
        // (g) a tampered manifest is detected by its own digest.
        {
            Json manifest = CreateProofManifest(Request());
            manifest["solver"]["version"] = "0.50";       // edited after the fact
            const Json checked = CheckManifestValid(manifest, Request());
            Check(!checked.value("valid", true),
                  "u8.6/manifest: an edited manifest is invalid");
            Check(checked.value("tampered", false),
                  "u8.6/manifest: it is reported as tampered");
            Check(checked["refusal"].value("code", "") == "manifest.tampered",
                  "u8.6/manifest: the code names the tampering",
                  checked["refusal"].dump());
        }
        // (h) the digest is stable and independent of key order.
        {
            const Json a = CreateProofManifest(Request());
            const Json b = CreateProofManifest(Request());
            Check(a.value("manifest_digest", "") == b.value("manifest_digest", ""),
                  "u8.6/manifest: two manifests of the same inputs agree");
            // Bind the request to a local: iterating `.items()` of a temporary is the same
            // dangling-iterator trap this codebase keeps re-learning.
            const Json base = Request();
            Json reordered = Json::object();
            for (const auto& item : base.items()) reordered[item.key()] = item.value();
            Check(ManifestDigest(reordered) == a.value("manifest_digest", ""),
                  "u8.6/manifest: the digest does not depend on insertion order");
        }
        // (i) a manifest without a digest is refused.
        {
            Check(!CheckManifestValid(Json::object(), Request()).value("ok", true),
                  "u8.6/manifest: a document that is not a manifest is refused");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u8_manifest_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u8_manifest_test passed\n");
    return 0;
}

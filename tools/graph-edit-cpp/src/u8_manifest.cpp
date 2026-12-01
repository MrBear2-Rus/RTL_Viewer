#include "graph_edit/u8_manifest.h"

#include <algorithm>
#include <string>
#include <vector>

#include "graph_edit/u8_status.h"
#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kManifestSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

std::string Digest(const Json& value) {
    return sigflow::sync::Sha256Hex(value.dump());
}

bool HasText(const Json& object, const char* key) {
    if (!object.is_object() || !object.contains(key)) return false;
    const Json& value = object[key];
    if (value.is_string()) return !value.get<std::string>().empty();
    return false;
}

// The bindings, in a fixed order so the digest is stable.
const char* const kBindings[] = {"candidate", "reference", "baseline", "config",
                                 "semantic_domain", "solver", "method", "assumptions",
                                 "budget", "result"};

}  // namespace

std::string ManifestDigest(const Json& manifest) {
    Json bound = Json::object();
    for (const char* key : kBindings) {
        bound[key] = manifest.contains(key) ? manifest[key] : Json(nullptr);
    }
    return Digest(bound);
}

Json CreateProofManifest(const Json& request) {
    if (!request.is_object()) {
        return Refusal("manifest.missing_field", "the request must be an object");
    }
    // Every binding has to be present: a manifest with a hole cannot be validated later.
    for (const char* key : kBindings) {
        if (!request.contains(key) || request[key].is_null()) {
            return Refusal("manifest.missing_field",
                           std::string("the manifest must bind '") + key + "'");
        }
    }
    if (!HasText(request["solver"], "name") || !HasText(request["solver"], "version")) {
        return Refusal("manifest.missing_field",
                       "the solver binding needs a name and a version; 'some solver' is not "
                       "a binding");
    }
    if (!HasText(request["semantic_domain"], "kind")) {
        return Refusal("manifest.missing_field",
                       "the semantic domain must be named (equivalence, preserve, "
                       "sequential); without it the proof is about nothing in particular");
    }
    // The result has to satisfy the U8.1 contract, so a manifest cannot launder a bad claim.
    const Json contract = CheckStatusContract(request["result"]);
    if (!contract.value("ok", false)) {
        return {{"schema", kManifestSchema},
                {"ok", false},
                {"refusal", {{"code", "manifest.bad_result"},
                             {"message", "the result does not satisfy the status contract"},
                             {"contract", contract["refusal"]}}}};
    }

    Json manifest = Json::object();
    for (const char* key : kBindings) manifest[key] = request[key];
    manifest["schema"] = kManifestSchema;
    manifest["ok"] = true;
    manifest["manifest_digest"] = ManifestDigest(manifest);
    manifest["bound"] = Json::array();
    for (const char* key : kBindings) manifest["bound"].push_back(key);
    manifest["note"] = "any change to a bound value invalidates this manifest; it cannot be "
                       "partially reused";
    return manifest;
}

Json CheckManifestValid(const Json& manifest, const Json& current) {
    if (!manifest.is_object() || !manifest.contains("manifest_digest")) {
        return Refusal("manifest.missing_field", "the manifest has no digest");
    }
    // Tamper check first: the stored digest must match the stored content.
    const std::string stored = manifest.value("manifest_digest", "");
    const std::string recomputed = ManifestDigest(manifest);
    if (stored != recomputed) {
        return {{"schema", kManifestSchema},
                {"ok", false},
                {"valid", false},
                {"tampered", true},
                {"stored_digest", stored},
                {"recomputed_digest", recomputed},
                {"refusal", {{"code", "manifest.tampered"},
                             {"message", "the manifest's own digest does not match its "
                                         "content; it has been edited after the fact"}}}};
    }
    Json changed = Json::array();
    for (const char* key : kBindings) {
        const Json before = manifest.contains(key) ? manifest[key] : Json(nullptr);
        const Json after = current.is_object() && current.contains(key) ? current[key]
                                                                        : Json(nullptr);
        // Compare the digest of each binding: the manifest binds content, so a changed
        // value (including a version string) must invalidate it.
        if (Digest(before) != Digest(after)) {
            changed.push_back({{"binding", key},
                               {"manifest", Digest(before).substr(0, 16)},
                               {"current", Digest(after).substr(0, 16)}});
        }
    }
    const bool valid = changed.empty();
    return {{"schema", kManifestSchema},
            {"ok", valid},
            {"valid", valid},
            {"changed", changed},
            {"counts", {{"bindings", sizeof(kBindings) / sizeof(kBindings[0])},
                        {"changed", changed.size()}}},
            {"note", valid ? "the manifest still describes exactly these inputs"
                           : "at least one bound value changed, so the proof is about "
                             "different inputs and the whole manifest is void"}};
}

}  // namespace sigflow::graph_edit

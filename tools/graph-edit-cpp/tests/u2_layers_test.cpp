// U2.1 runtime acceptance: six layer contracts, validators, adapters and the
// single-authority registry.
//
// Run: graph-edit-u2-layers-test   (exit code 0 == all checks pass)

#include <algorithm>
#include <string>
#include <vector>

#include "graph_edit/u2_layers.h"
#include "u2_test_support.h"

namespace {

using namespace sigflow::graph_edit::u2;
using u2_test::Check;
using u2_test::CheckFails;
using nlohmann::json;

void CheckLayerVocabulary() {
    Check(AllLayers().size() == 6, "u2.1: exactly six layers are declared");
    std::vector<std::string> names;
    std::vector<std::string> schemas;
    for (const IrLayer layer : AllLayers()) {
        names.emplace_back(LayerName(layer));
        schemas.emplace_back(LayerSchemaTag(layer));
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    Check(names.size() == 6, "u2.1: layer names are distinct");
    std::sort(schemas.begin(), schemas.end());
    schemas.erase(std::unique(schemas.begin(), schemas.end()), schemas.end());
    Check(schemas.size() == 6, "u2.1: layer schema tags are distinct");

    IrLayer parsed = IrLayer::source;
    Check(ParseLayer("view_layout", &parsed) && parsed == IrLayer::view_layout,
          "u2.1: layer names parse back");
    Check(!ParseLayer("layout", &parsed), "u2.1: an unknown layer name is rejected");

    const char* expected[] = {"sigflow.ir/source/1",     "sigflow.ir/elaborated/1",
                              "sigflow.ir/synthesis/2",  "sigflow.ir/relation/1",
                              "sigflow.ir/edit/1",       "sigflow.ir/view-layout/1"};
    for (int index = 0; index < 6; ++index) {
        Check(std::string(LayerSchemaTag(static_cast<IrLayer>(index))) == expected[index],
              std::string("u2.1: schema tag for ") + expected[index]);
    }
}

void CheckBundleAndDigests(const LayeredIrBundle& bundle) {
    std::string error;
    Check(ValidateBundle(bundle, &error), "u2.1: a complete six-layer bundle validates");
    Check(bundle.layers.size() == 6, "u2.1: the bundle holds one envelope per layer");

    for (const IrLayer layer : AllLayers()) {
        IrLayer parent = IrLayer::source;
        const LayerEnvelope* envelope = bundle.Find(layer);
        Check(envelope != nullptr, std::string("u2.1: layer '") + LayerName(layer) + "' exists");
        if (!envelope) continue;
        Check(envelope->schema == LayerSchemaTag(layer),
              std::string("u2.1: layer '") + LayerName(layer) + "' carries its own schema");
        if (!RequiredParentLayer(layer, &parent)) {
            Check(envelope->parent_digest.empty(),
                  "u2.1: the source layer declares no parent");
            continue;
        }
        const LayerEnvelope* parent_envelope = bundle.Find(parent);
        Check(parent_envelope != nullptr && envelope->parent_digest == EnvelopeDigest(*parent_envelope),
              std::string("u2.1: layer '") + LayerName(layer) + "' is parented to its producer");
    }

    Check(SemanticDigest(bundle).size() == 64, "u2.1: the semantic digest is a SHA-256");
    Check(CanonicalJson(json{{"b", 1}, {"a", 2}}) == "{\"a\":2,\"b\":1}",
          "u2.1: canonical encoding sorts object keys");
    Check(JsonDigest(json{{"a", 1}}) == JsonDigest(json{{"a", 1}}),
          "u2.1: digests are deterministic");
    Check(JsonDigest(json{{"a", 1}}) != JsonDigest(json{{"a", 2}}),
          "u2.1: different content digests differently");
}

void CheckLayoutIsNotSemantic(LayeredIrBundle bundle) {
    const std::string semantic_before = SemanticDigest(bundle);
    const std::string layout_before = LayoutDigest(bundle);

    LayerEnvelope* layout = bundle.Find(IrLayer::view_layout);
    nlohmann::json body = layout->body;
    nlohmann::json node = nlohmann::json::object();
    node["id"] = "n1";
    node["x"] = 12.0;
    node["y"] = 34.0;
    body["nodes"] = nlohmann::json::array({node});
    layout->body = body;

    Check(SemanticDigest(bundle) == semantic_before,
          "u2.1: a layout change leaves the semantic digest untouched");
    Check(LayoutDigest(bundle) != layout_before,
          "u2.1: a layout change moves the layout digest");
    std::string error;
    Check(ValidateBundle(bundle, &error), "u2.1: the bundle is still valid after a layout change");
}

void CheckAdapters() {
    LayeredIrBundle bundle;
    std::string error;
    Check(u2_test::SampleBundle(&bundle, &error), "u2.1: the frontend adapters build a bundle");

    const LayerEnvelope* source = bundle.Find(IrLayer::source);
    Check(source != nullptr && source->body.at("units").size() == 1,
          "u2.1: the source adapter promotes one unit per frozen file");
    const LayerEnvelope* elaborated = bundle.Find(IrLayer::elaborated);
    Check(elaborated != nullptr && elaborated->body.at("modules").size() == 1,
          "u2.1: the elaborated adapter promotes one module");
    const LayerEnvelope* synthesis = bundle.Find(IrLayer::synthesis);
    Check(synthesis != nullptr && synthesis->body.at("cells").size() == 1,
          "u2.1: the synthesis adapter promotes one cell from the netlist");
    Check(source != nullptr && source->body.at("payload").at("files").size() == 1,
          "u2.1: the source payload is preserved verbatim");

    // Negative: an adapter refuses a payload it cannot promote.
    const AdapterResult not_object = AdaptSourceLayer(json::array(), "verilog-2005", "owner");
    Check(!not_object.ok, "u2.1: the source adapter rejects a non-object payload");
    const AdapterResult no_language = AdaptSourceLayer(json::object(), "", "owner");
    Check(!no_language.ok, "u2.1: the source adapter requires a language");
    const AdapterResult wrong_parent =
        AdaptSynthesisLayer(json::object(), *source, "owner");
    Check(!wrong_parent.ok, "u2.1: the synthesis adapter refuses a non-elaborated parent");
    const AdapterResult bad_cells = AdaptSynthesisLayer(
        json{{"modules", json{{"top", json{{"cells", json::array()}}}}}}, *elaborated, "owner");
    Check(!bad_cells.ok, "u2.1: the synthesis adapter rejects a malformed cells object");
}

void CheckValidatorRejections() {
    LayeredIrBundle bundle;
    std::string error;
    u2_test::SampleBundle(&bundle, &error);

    std::string validator_error;

    LayerEnvelope wrong_schema = *bundle.Find(IrLayer::source);
    wrong_schema.schema = LayerSchemaTag(IrLayer::elaborated);
    CheckFails(ValidateLayerEnvelope(wrong_schema, &validator_error),
               "u2.1 negative: a mismatched schema tag is rejected");

    LayerEnvelope no_owner = *bundle.Find(IrLayer::source);
    no_owner.owner.clear();
    CheckFails(ValidateLayerEnvelope(no_owner, &validator_error),
               "u2.1 negative: an envelope without an owner is rejected");

    LayerEnvelope no_stage = *bundle.Find(IrLayer::source);
    no_stage.producer_stage.clear();
    CheckFails(ValidateLayerEnvelope(no_stage, &validator_error),
               "u2.1 negative: an envelope without a producer stage is rejected");

    LayerEnvelope derived_without_parent = *bundle.Find(IrLayer::elaborated);
    derived_without_parent.parent_digest.clear();
    CheckFails(ValidateLayerEnvelope(derived_without_parent, &validator_error),
               "u2.1 negative: a derived layer without a parent digest is rejected");

    LayerEnvelope source_with_parent = *bundle.Find(IrLayer::source);
    source_with_parent.parent_digest = std::string(64, 'a');
    CheckFails(ValidateLayerEnvelope(source_with_parent, &validator_error),
               "u2.1 negative: the source layer must not declare a parent");

    LayerEnvelope no_identities = *bundle.Find(IrLayer::source);
    no_identities.body.erase("units");
    CheckFails(ValidateLayerEnvelope(no_identities, &validator_error),
               "u2.1 negative: a body without its identity array is rejected");

    LayerEnvelope wrong_tag = *bundle.Find(IrLayer::source);
    wrong_tag.body["layer"] = "synthesis";
    CheckFails(ValidateLayerEnvelope(wrong_tag, &validator_error),
               "u2.1 negative: a body tag that disagrees with the layer is rejected");

    LayerEnvelope duplicate_ids = *bundle.Find(IrLayer::source);
    duplicate_ids.body["units"] = json::array({json{{"id", "same"}}, json{{"id", "same"}}});
    CheckFails(ValidateLayerEnvelope(duplicate_ids, &validator_error),
               "u2.1 negative: duplicate object ids inside one layer are rejected");
}

void CheckBundleRejections() {
    LayeredIrBundle bundle;
    std::string error;
    u2_test::SampleBundle(&bundle, &error);
    std::string bundle_error;

    LayeredIrBundle duplicated = bundle;
    duplicated.layers.push_back(*bundle.Find(IrLayer::source));
    CheckFails(ValidateBundle(duplicated, &bundle_error),
               "u2.1 negative: two authoritative stores for one layer are rejected");

    LayeredIrBundle missing = bundle;
    missing.layers.pop_back();
    CheckFails(ValidateBundle(missing, &bundle_error),
               "u2.1 negative: a bundle missing a layer is rejected");

    LayeredIrBundle reparented = bundle;
    reparented.Find(IrLayer::synthesis)->parent_digest = std::string(64, 'b');
    CheckFails(ValidateBundle(reparented, &bundle_error),
               "u2.1 negative: a silently re-parented layer is rejected");

    LayeredIrBundle no_snapshot = bundle;
    no_snapshot.snapshot_id.clear();
    CheckFails(ValidateBundle(no_snapshot, &bundle_error),
               "u2.1 negative: a bundle without a snapshot id is rejected");

    // The codec refuses a document whose digest no longer matches its content.
    json document = bundle;
    document["layers"][0]["body"]["units"] = json::array();
    bool threw = false;
    try {
        (void)document.get<LayeredIrBundle>();
    } catch (const std::exception&) {
        threw = true;
    }
    Check(threw, "u2.1 negative: tampering with a layer body breaks the digest check");
}

void CheckRoundTrip() {
    LayeredIrBundle bundle;
    std::string error;
    u2_test::SampleBundle(&bundle, &error);
    json document = bundle;
    LayeredIrBundle decoded;
    bool ok = true;
    try {
        decoded = document.get<LayeredIrBundle>();
    } catch (const std::exception& exception) {
        ok = false;
        std::cout << "  exception: " << exception.what() << "\n";
    }
    Check(ok, "u2.1: the bundle codec decodes its own output");
    if (ok) {
        Check(SemanticDigest(decoded) == SemanticDigest(bundle),
              "u2.1: the decoded bundle has the same semantic digest");
        Check(json(decoded) == document, "u2.1: bundle round trip is lossless");
    }
}

void CheckAuthorityRegistry() {
    AuthorityRegistry registry;
    std::string error;
    Check(registry.Claim(IrLayer::source, "frontend/source-ir", &error),
          "u2.1: the first claim on a layer succeeds");
    Check(registry.Claim(IrLayer::source, "frontend/source-ir", &error),
          "u2.1: claiming again as the same owner is idempotent");
    CheckFails(registry.Claim(IrLayer::source, "engine/source-ir", &error),
               "u2.1 negative: a second owner for one layer is refused");
    Check(registry.OwnerOf(IrLayer::source) == "frontend/source-ir",
          "u2.1: the registry reports the authoritative owner");
    Check(!registry.Has(IrLayer::synthesis), "u2.1: an unclaimed layer reports no owner");
    Check(registry.Release(IrLayer::source, "frontend/source-ir"),
          "u2.1: the owning authority can release its layer");
    Check(!registry.Release(IrLayer::source, "someone-else"),
          "u2.1 negative: a non-owner cannot release a layer");
    Check(registry.Snapshot().size() == 6, "u2.1: the registry snapshot covers every layer");
}

}  // namespace

int main() {
    CheckLayerVocabulary();

    LayeredIrBundle bundle;
    std::string error;
    const bool built = u2_test::SampleBundle(&bundle, &error);
    u2_test::Check(built, "u2.1: the sample bundle builds");
    if (!built) {
        std::cout << "  error: " << error << "\n";
        return u2_test::Summary("u2_layers_test");
    }
    CheckBundleAndDigests(bundle);
    CheckLayoutIsNotSemantic(bundle);
    CheckAdapters();
    CheckValidatorRejections();
    CheckBundleRejections();
    CheckRoundTrip();
    CheckAuthorityRegistry();
    return u2_test::Summary("u2_layers_test");
}

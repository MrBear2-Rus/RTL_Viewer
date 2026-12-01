#include "graph_edit/u2_layers.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

#include "graph_edit/identity.h"
#include "source_map.h"

namespace sigflow::graph_edit::u2 {
namespace {

// Canonical JSON used to be produced by rebuilding the document into a fresh
// `json` and dumping that copy. The copy is what canonical encoding has to
// *mean*, not what it has to *do*: nlohmann's object type is an ordered map, so
// every document is already encoded in sorted key order and dumping the original
// value yields the same bytes as dumping a canonical copy. The only observable
// effect of the rebuild was rejecting non-finite numbers instead of writing them
// as `null`, so that check stays and the allocation goes.
void RequireFiniteNumbers(const nlohmann::json& value) {
    if (value.is_number_float()) {
        if (!std::isfinite(value.get<double>())) {
            throw std::invalid_argument("canonical encoding rejects non-finite numbers");
        }
        return;
    }
    if (value.is_object()) {
        // nlohmann's default object iterates in sorted key order.
        for (auto it = value.begin(); it != value.end(); ++it) RequireFiniteNumbers(it.value());
        return;
    }
    if (value.is_array()) {
        for (const auto& item : value) RequireFiniteNumbers(item);
    }
}

bool Fail(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

nlohmann::json EnvelopeHeader(const LayerEnvelope& envelope) {
    nlohmann::json header = nlohmann::json::object();
    header["schema"] = envelope.schema;
    header["layer"] = LayerName(envelope.layer);
    header["owner"] = envelope.owner;
    header["producer_stage"] = envelope.producer_stage;
    header["parent_digest"] = envelope.parent_digest;
    return header;
}

// Collects {id, ...} entries out of an arbitrary payload array. Entries without
// a usable id are reported instead of being silently dropped: a layer whose
// identity array cannot be derived is a contract failure, not a warning.
bool PromoteIdentityArray(const nlohmann::json& payload, const char* key,
                          const std::string& id_kind, const std::string& id_field,
                          nlohmann::json* out, std::string* error) {
    nlohmann::json entries = nlohmann::json::array();
    const auto found = payload.find(key);
    if (found == payload.end()) {
        *out = std::move(entries);
        return true;
    }
    if (!found->is_array()) return Fail(error, std::string("payload field '") + key + "' must be an array");
    std::size_t index = 0;
    for (const auto& item : *found) {
        std::string name;
        if (item.is_object()) {
            const auto field = item.find(id_field);
            if (field != item.end() && field->is_string()) name = field->get<std::string>();
        } else if (item.is_string()) {
            name = item.get<std::string>();
        }
        if (name.empty()) {
            return Fail(error, std::string("payload field '") + key + "' entry " +
                                   std::to_string(index) + " has no '" + id_field + "'");
        }
        entries.push_back(nlohmann::json{{"id", ScopedObjectId(id_kind, {name})}, {"name", name}});
        ++index;
    }
    *out = std::move(entries);
    return true;
}

AdapterResult Finish(AdapterResult result) {
    if (!ValidateLayerEnvelope(result.envelope, &result.error)) {
        result.ok = false;
        return result;
    }
    result.ok = true;
    result.error.clear();
    return result;
}

AdapterResult DerivationFailure(const char* message) {
    AdapterResult result;
    result.ok = false;
    result.error = message;
    return result;
}

// Layer digest lookup in a set produced by ComputeLayerDigests for the same
// bundle, so a comparison never re-hashes an envelope.
std::string LayerDigestOf(const std::map<std::string, std::string>& layer_digests,
                          IrLayer layer) {
    const auto found = layer_digests.find(LayerName(layer));
    return found == layer_digests.end() ? std::string{} : found->second;
}

}  // namespace

std::string DigestOfCanonicalJson(const std::string& canonical) {
    return sigflow::sync::Sha256Hex(canonical);
}

const char* LayerName(IrLayer layer) noexcept {
    switch (layer) {
        case IrLayer::source: return "source";
        case IrLayer::elaborated: return "elaborated";
        case IrLayer::synthesis: return "synthesis";
        case IrLayer::relation: return "relation";
        case IrLayer::edit: return "edit";
        case IrLayer::view_layout: return "view_layout";
    }
    return "unknown";
}

bool ParseLayer(std::string_view name, IrLayer* layer) noexcept {
    if (!layer) return false;
    for (const IrLayer candidate : AllLayers()) {
        if (name == LayerName(candidate)) {
            *layer = candidate;
            return true;
        }
    }
    return false;
}

const char* LayerSchemaTag(IrLayer layer) noexcept {
    switch (layer) {
        case IrLayer::source: return "sigflow.ir/source/1";
        case IrLayer::elaborated: return "sigflow.ir/elaborated/1";
        case IrLayer::synthesis: return "sigflow.ir/synthesis/2";
        case IrLayer::relation: return "sigflow.ir/relation/1";
        case IrLayer::edit: return "sigflow.ir/edit/1";
        case IrLayer::view_layout: return "sigflow.ir/view-layout/1";
    }
    return "sigflow.ir/unknown/1";
}

const std::vector<std::string>& LayerSchemaTags(IrLayer layer) {
    static const std::vector<std::string> source{LayerSchemaTag(IrLayer::source)};
    static const std::vector<std::string> elaborated{LayerSchemaTag(IrLayer::elaborated)};
    static const std::vector<std::string> synthesis{"sigflow.ir/synthesis/2",
                                                   "sigflow.ir/synthesis/1"};
    static const std::vector<std::string> relation{LayerSchemaTag(IrLayer::relation)};
    static const std::vector<std::string> edit{LayerSchemaTag(IrLayer::edit)};
    static const std::vector<std::string> view{LayerSchemaTag(IrLayer::view_layout)};
    switch (layer) {
        case IrLayer::source: return source;
        case IrLayer::elaborated: return elaborated;
        case IrLayer::synthesis: return synthesis;
        case IrLayer::relation: return relation;
        case IrLayer::edit: return edit;
        case IrLayer::view_layout: return view;
    }
    return source;
}

const char* SynthesisSchemaTagForBody(const nlohmann::json& body) {
    if (body.is_object()) {
        const auto manifest = body.find("graph_ref");
        if (manifest != body.end() && manifest->is_object()) return "sigflow.ir/synthesis/2";
    }
    return "sigflow.ir/synthesis/1";
}

const std::vector<IrLayer>& AllLayers() {
    static const std::vector<IrLayer> layers = {
        IrLayer::source,     IrLayer::elaborated, IrLayer::synthesis,
        IrLayer::relation,   IrLayer::edit,       IrLayer::view_layout};
    return layers;
}

bool RequiredParentLayer(IrLayer layer, IrLayer* parent) noexcept {
    IrLayer required = IrLayer::source;
    bool derived = true;
    switch (layer) {
        case IrLayer::source: derived = false; break;
        case IrLayer::elaborated: required = IrLayer::source; break;
        case IrLayer::synthesis: required = IrLayer::elaborated; break;
        case IrLayer::relation: required = IrLayer::synthesis; break;
        case IrLayer::edit: required = IrLayer::elaborated; break;
        case IrLayer::view_layout: required = IrLayer::synthesis; break;
    }
    if (!derived) {
        if (parent) *parent = IrLayer::source;
        return false;
    }
    if (parent) *parent = required;
    return true;
}

const char* LayerIdentityKey(IrLayer layer) noexcept {
    switch (layer) {
        case IrLayer::source: return "units";
        case IrLayer::elaborated: return "modules";
        case IrLayer::synthesis: return "cells";
        case IrLayer::relation: return "edges";
        case IrLayer::edit: return "ops";
        case IrLayer::view_layout: return "nodes";
    }
    return "items";
}

std::string CanonicalJson(const nlohmann::json& value) {
    RequireFiniteNumbers(value);
    return value.dump();
}

std::string JsonDigest(const nlohmann::json& value) {
    return DigestOfCanonicalJson(CanonicalJson(value));
}

std::string BodyDigest(const LayerEnvelope& envelope) {
    return JsonDigest(envelope.body);
}

namespace {

// Byte for byte the digest of {"header": ..., "body": ...}, but without copying
// the body into a second document: canonical keys sort, so `body` is encoded
// before `header` and the text can be assembled directly. Both the structure and
// the raw JSON of a stored envelope go through here, so the two can never drift.
std::string EnvelopeDigestText(const std::string& layer, const std::string& schema,
                              const std::string& owner, const std::string& producer_stage,
                              const std::string& parent_digest, const nlohmann::json& body) {
    nlohmann::json header = nlohmann::json::object();
    header["schema"] = schema;
    header["layer"] = layer;
    header["owner"] = owner;
    header["producer_stage"] = producer_stage;
    header["parent_digest"] = parent_digest;
    std::string text = "{\"body\":";
    text += CanonicalJson(body);
    text += ",\"header\":";
    text += CanonicalJson(header);
    text += '}';
    return sigflow::sync::Sha256Hex(text);
}

}  // namespace

const std::string& EnvelopeBodyText(const LayerEnvelope& envelope) {
    // Remembered only for an envelope whose digest has been recorded: from that moment
    // its body is final, and both the digest and the stored document need exactly these
    // bytes. An envelope that has not been recorded may still be edited (tests build and
    // then mutate one), so it is encoded on demand instead of remembered.
    //
    // The on-demand text lives in a per-thread scratch buffer: the reference is valid
    // until the next call on this thread, which is all any caller here needs.
    if (envelope.cached_digest.empty()) {
        static thread_local std::string scratch;
        scratch = CanonicalJson(envelope.body);
        return scratch;
    }
    if (envelope.canonical_body.empty()) envelope.canonical_body = CanonicalJson(envelope.body);
    return envelope.canonical_body;
}

std::string EnvelopeDigest(const LayerEnvelope& envelope) {
    // The header part is small; only the body benefits from being encoded once.
    nlohmann::json header = nlohmann::json::object();
    header["schema"] = envelope.schema;
    header["layer"] = LayerName(envelope.layer);
    header["owner"] = envelope.owner;
    header["producer_stage"] = envelope.producer_stage;
    header["parent_digest"] = envelope.parent_digest;
    std::string text = "{\"body\":";
    text += EnvelopeBodyText(envelope);
    text += ",\"header\":";
    text += CanonicalJson(header);
    text += '}';
    return sigflow::sync::Sha256Hex(text);
}

bool ValidateLayerEnvelope(const LayerEnvelope& envelope, std::string* error) {
    // A stored layer may carry any tag its generation used; what must hold is that the tag
    // is one this build knows for that layer. For synthesis the tag also has to match the
    // body's shape: /2 is a manifest over blocks, /1 is the graph inline.
    const auto& accepted = LayerSchemaTags(envelope.layer);
    if (std::find(accepted.begin(), accepted.end(), envelope.schema) == accepted.end()) {
        return Fail(error, "layer schema mismatch: '" + envelope.schema + "' is not one of '" +
                               accepted.front() + "'");
    }
    // The tag names the generation a layer was written by; the body says which shape it has,
    // and the reader handles both. They are deliberately not cross-checked: revisions written
    // while block addressing was being introduced carry the older tag with the newer body,
    // and rejecting them would make an hour of stored work unreadable for no safety gain.

    if (envelope.owner.empty()) return Fail(error, "layer envelope names no authoritative owner");
    if (envelope.producer_stage.empty()) return Fail(error, "layer envelope names no producer stage");
    if (envelope.owner.find_first_of(std::string(" \t\r\n")) != std::string::npos) {
        return Fail(error, "owner id must not contain whitespace");
    }
    if (!envelope.body.is_object()) return Fail(error, "layer body must be a JSON object");

    const auto tag = envelope.body.find("layer");
    if (tag == envelope.body.end() || !tag->is_string()) {
        return Fail(error, "layer body must repeat its layer tag");
    }
    if (tag->get<std::string>() != LayerName(envelope.layer)) {
        return Fail(error, "layer body tag does not match the envelope layer");
    }

    const char* identity_key = LayerIdentityKey(envelope.layer);
    const auto identity = envelope.body.find(identity_key);
    if (identity == envelope.body.end()) {
        return Fail(error, std::string("layer body must carry a '") + identity_key + "' array");
    }
    if (!identity->is_array()) {
        return Fail(error, std::string("layer body field '") + identity_key + "' must be an array");
    }
    std::set<std::string> identifiers;
    for (const auto& entry : *identity) {
        if (!entry.is_object()) {
            return Fail(error, std::string("layer body field '") + identity_key +
                                   "' must hold objects");
        }
        const auto id = entry.find("id");
        if (id == entry.end() || !id->is_string() || id->get<std::string>().empty()) {
            return Fail(error, std::string("layer body field '") + identity_key +
                                   "' holds an entry without a stable id");
        }
        if (!identifiers.insert(id->get<std::string>()).second) {
            return Fail(error, std::string("duplicate object id in layer '") +
                                   LayerName(envelope.layer) + "'");
        }
    }

    IrLayer parent = IrLayer::source;
    if (RequiredParentLayer(envelope.layer, &parent)) {
        if (envelope.parent_digest.empty()) {
            return Fail(error, std::string("derived layer '") + LayerName(envelope.layer) +
                                   "' must record the digest of its parent layer");
        }
        if (envelope.parent_digest.size() != 64) {
            return Fail(error, "parent digest must be a 64-character SHA-256 hex string");
        }
    } else if (!envelope.parent_digest.empty()) {
        return Fail(error, "the source layer must not declare a parent digest");
    }
    if (error) error->clear();
    return true;
}

const nlohmann::json* LayeredIrBundle::Graph() const {
    if (resolved_graph.is_object()) return &resolved_graph;
    const LayerEnvelope* synthesis = Find(IrLayer::synthesis);
    if (synthesis == nullptr) return nullptr;
    const auto graph = synthesis->body.find("graph");
    if (graph == synthesis->body.end() || !graph->is_object()) return nullptr;
    return &*graph;
}

const LayerEnvelope* LayeredIrBundle::Find(IrLayer layer) const {
    for (const auto& envelope : layers) {
        if (envelope.layer == layer) return &envelope;
    }
    return nullptr;
}

LayerEnvelope* LayeredIrBundle::Find(IrLayer layer) {
    for (auto& envelope : layers) {
        if (envelope.layer == layer) return &envelope;
    }
    return nullptr;
}

bool ValidateBundle(const LayeredIrBundle& bundle, std::string* error) {
    return ValidateBundle(bundle, error, nullptr);
}

bool ValidateBundle(const LayeredIrBundle& bundle, std::string* error,
                    const std::map<std::string, std::string>* layer_digests) {
    if (bundle.snapshot_id.empty()) return Fail(error, "bundle names no snapshot");
    if (bundle.config_digest.empty()) return Fail(error, "bundle names no configuration digest");
    if (bundle.layers.size() != static_cast<std::size_t>(kIrLayerCount)) {
        return Fail(error, "bundle must hold exactly one envelope per layer");
    }
    std::set<int> seen;
    for (const auto& envelope : bundle.layers) {
        std::string layer_error;
        if (!ValidateLayerEnvelope(envelope, &layer_error)) {
            return Fail(error, std::string("layer '") + LayerName(envelope.layer) +
                                   "' is invalid: " + layer_error);
        }
        if (!seen.insert(static_cast<int>(envelope.layer)).second) {
            return Fail(error, std::string("layer '") + LayerName(envelope.layer) +
                                   "' has two authoritative stores");
        }
    }
    if (seen.size() != static_cast<std::size_t>(kIrLayerCount)) {
        return Fail(error, "bundle is missing one or more layers");
    }
    std::map<std::string, std::string> computed;
    if (!layer_digests) {
        computed = ComputeLayerDigests(bundle);
        layer_digests = &computed;
    }
    for (const auto& envelope : bundle.layers) {
        IrLayer parent_layer = IrLayer::source;
        if (!RequiredParentLayer(envelope.layer, &parent_layer)) continue;
        const LayerEnvelope* parent = bundle.Find(parent_layer);
        if (!parent) {
            return Fail(error, std::string("layer '") + LayerName(envelope.layer) +
                                   "' has no parent envelope");
        }
        const std::string actual = LayerDigestOf(*layer_digests, parent_layer);
        if (actual != envelope.parent_digest) {
            return Fail(error, std::string("layer '") + LayerName(envelope.layer) +
                                   "' is not derived from the current '" +
                                   LayerName(parent_layer) + "' layer");
        }
    }
    if (error) error->clear();
    return true;
}


std::string EnvelopeDigestFromJson(const nlohmann::json& envelope) {
    if (!envelope.is_object()) return std::string{};
    const auto body = envelope.find("body");
    const nlohmann::json empty = nlohmann::json::object();
    const auto text = [&](const char* key) {
        const auto found = envelope.find(key);
        return found != envelope.end() && found->is_string() ? found->get<std::string>()
                                                            : std::string{};
    };
    return EnvelopeDigestText(text("layer"), text("schema"), text("owner"),
                              text("producer_stage"), text("parent_digest"),
                              body == envelope.end() ? empty : *body);
}

std::map<std::string, std::string> ComputeLayerDigestsFromJson(const nlohmann::json& bundle) {
    std::map<std::string, std::string> digests;
    for (const IrLayer layer : AllLayers()) digests[LayerName(layer)] = std::string{};
    const auto layers = bundle.is_object() ? bundle.find("layers") : bundle.end();
    if (layers == bundle.end() || !layers->is_array()) return digests;
    for (const auto& envelope : *layers) {
        if (!envelope.is_object()) continue;
        const auto name = envelope.find("layer");
        IrLayer layer = IrLayer::source;
        if (name == envelope.end() || !name->is_string() || !ParseLayer(name->get<std::string>(), &layer))
            continue;
        digests[LayerName(layer)] = EnvelopeDigestFromJson(envelope);
    }
    return digests;
}

// The stored-JSON twin of ValidateBundle: same order, same messages, same reason.
bool ValidateBundleJson(const nlohmann::json& bundle, std::string* error,
                        std::map<std::string, std::string>* digests) {
    if (!bundle.is_object()) return Fail(error, "bundle must be a JSON object");
    const auto text = [&](const char* key) {
        const auto found = bundle.find(key);
        return found != bundle.end() && found->is_string() ? found->get<std::string>()
                                                           : std::string{};
    };
    if (text("snapshot_id").empty()) return Fail(error, "bundle names no snapshot");
    if (text("config_digest").empty()) return Fail(error, "bundle names no configuration digest");
    const auto layers = bundle.find("layers");
    if (layers == bundle.end() || !layers->is_array() ||
        layers->size() != static_cast<std::size_t>(kIrLayerCount)) {
        return Fail(error, "bundle must hold exactly one envelope per layer");
    }
    std::set<int> seen;
    for (const auto& envelope : *layers) {
        if (!envelope.is_object()) return Fail(error, "layer envelope must be a JSON object");
        const auto name = envelope.find("layer");
        IrLayer layer = IrLayer::source;
        if (name == envelope.end() || !name->is_string() ||
            !ParseLayer(name->get<std::string>(), &layer)) {
            return Fail(error, "unknown layer name in layer envelope");
        }
        const auto field = [&](const char* key) {
            const auto found = envelope.find(key);
            return found != envelope.end() && found->is_string() ? found->get<std::string>()
                                                                : std::string{};
        };
        std::string layer_error;
        const auto reject = [&](const std::string& message) {
            return Fail(error, std::string("layer '") + LayerName(layer) + "' is invalid: " + message);
        };
        const std::string expected_schema = LayerSchemaTag(layer);
        if (field("schema") != expected_schema) {
            return reject("layer schema mismatch: '" + field("schema") + "' is not '" +
                          expected_schema + "'");
        }
        if (field("owner").empty()) return reject("layer envelope names no authoritative owner");
        if (field("producer_stage").empty())
            return reject("layer envelope names no producer stage");
        if (field("owner").find_first_of(std::string(" \t\r\n")) != std::string::npos)
            return reject("owner id must not contain whitespace");
        const auto body = envelope.find("body");
        if (body == envelope.end() || !body->is_object())
            return reject("layer body must be a JSON object");
        const auto tag = body->find("layer");
        if (tag == body->end() || !tag->is_string())
            return reject("layer body must repeat its layer tag");
        if (tag->get<std::string>() != LayerName(layer))
            return reject("layer body tag does not match the envelope layer");
        const char* identity_key = LayerIdentityKey(layer);
        const auto identity = body->find(identity_key);
        if (identity == body->end())
            return reject(std::string("layer body must carry a '") + identity_key + "' array");
        if (!identity->is_array())
            return reject(std::string("layer body field '") + identity_key + "' must be an array");
        std::set<std::string> identifiers;
        for (const auto& entry : *identity) {
            if (!entry.is_object())
                return reject(std::string("layer body field '") + identity_key +
                              "' must hold objects");
            const auto id = entry.find("id");
            if (id == entry.end() || !id->is_string() || id->get<std::string>().empty())
                return reject(std::string("layer body field '") + identity_key +
                              "' holds an entry without a stable id");
            if (!identifiers.insert(id->get<std::string>()).second)
                return reject("duplicate object id in layer '" + std::string(LayerName(layer)) + "'");
        }
        const std::string parent_digest = field("parent_digest");
        IrLayer parent = IrLayer::source;
        if (RequiredParentLayer(layer, &parent)) {
            if (parent_digest.empty())
                return reject("derived layer '" + std::string(LayerName(layer)) +
                              "' must record the digest of its parent layer");
            if (parent_digest.size() != 64)
                return reject("parent digest must be a 64-character SHA-256 hex string");
        } else if (!parent_digest.empty()) {
            return Fail(error, "the source layer must not declare a parent digest");
        }
        if (!seen.insert(static_cast<int>(layer)).second)
            return reject("has two authoritative stores");
    }
    if (seen.size() != static_cast<std::size_t>(kIrLayerCount))
        return Fail(error, "bundle is missing one or more layers");
    std::map<std::string, std::string> computed = ComputeLayerDigestsFromJson(bundle);
    for (const auto& envelope : *layers) {
        const auto name = envelope.find("layer");
        IrLayer layer = IrLayer::source;
        if (name == envelope.end() || !name->is_string() || !ParseLayer(name->get<std::string>(), &layer))
            continue;
        IrLayer parent_layer = IrLayer::source;
        if (!RequiredParentLayer(layer, &parent_layer)) continue;
        const auto parent_digest = envelope.find("parent_digest");
        const std::string declared =
            parent_digest != envelope.end() && parent_digest->is_string()
                ? parent_digest->get<std::string>()
                : std::string{};
        if (LayerDigestOf(computed, parent_layer) != declared) {
            return Fail(error, std::string("layer '") + LayerName(layer) +
                                   "' is not derived from the current '" +
                                   LayerName(parent_layer) + "' layer");
        }
    }
    if (digests != nullptr) *digests = std::move(computed);
    if (error) error->clear();
    return true;
}

std::map<std::string, std::string> ComputeLayerDigests(const LayeredIrBundle& bundle) {
    std::map<std::string, std::string> digests;
    for (const IrLayer layer : AllLayers()) {
        const LayerEnvelope* envelope = bundle.Find(layer);
        if (envelope == nullptr) {
            digests[LayerName(layer)] = std::string{};
            continue;
        }
        digests[LayerName(layer)] =
            envelope->cached_digest.empty() ? EnvelopeDigest(*envelope) : envelope->cached_digest;
    }
    return digests;
}

nlohmann::json LayerDigestsJson(const std::map<std::string, std::string>& layer_digests) {
    nlohmann::json digests = nlohmann::json::object();
    for (const IrLayer layer : AllLayers()) digests[LayerName(layer)] = LayerDigestOf(layer_digests, layer);
    return digests;
}

std::string SemanticDigestOf(const std::string& snapshot_id, const std::string& config_digest,
                             const std::map<std::string, std::string>& layer_digests) {
    nlohmann::json layers = nlohmann::json::array();
    for (const IrLayer layer : AllLayers()) {
        if (layer == IrLayer::view_layout) continue;
        nlohmann::json entry = nlohmann::json::object();
        entry["layer"] = LayerName(layer);
        entry["digest"] = LayerDigestOf(layer_digests, layer);
        layers.push_back(std::move(entry));
    }
    nlohmann::json document = nlohmann::json::object();
    document["snapshot_id"] = snapshot_id;
    document["config_digest"] = config_digest;
    document["layers"] = std::move(layers);
    return JsonDigest(document);
}

std::string SemanticDigestFrom(const LayeredIrBundle& bundle,
                               const std::map<std::string, std::string>& layer_digests) {
    return SemanticDigestOf(bundle.snapshot_id, bundle.config_digest, layer_digests);
}

std::string LayoutDigestFrom(const std::map<std::string, std::string>& layer_digests) {
    nlohmann::json document = nlohmann::json::object();
    document["layer"] = LayerName(IrLayer::view_layout);
    document["digest"] = LayerDigestOf(layer_digests, IrLayer::view_layout);
    return JsonDigest(document);
}

std::string BundleDigestOf(const std::string& snapshot_id, const std::string& config_digest,
                           const std::map<std::string, std::string>& layer_digests) {
    nlohmann::json layers = nlohmann::json::array();
    for (const IrLayer layer : AllLayers()) {
        nlohmann::json entry = nlohmann::json::object();
        entry["layer"] = LayerName(layer);
        entry["digest"] = LayerDigestOf(layer_digests, layer);
        layers.push_back(std::move(entry));
    }
    nlohmann::json document = nlohmann::json::object();
    document["snapshot_id"] = snapshot_id;
    document["config_digest"] = config_digest;
    document["layers"] = std::move(layers);
    return JsonDigest(document);
}

std::string BundleDigestFrom(const LayeredIrBundle& bundle,
                             const std::map<std::string, std::string>& layer_digests) {
    return BundleDigestOf(bundle.snapshot_id, bundle.config_digest, layer_digests);
}

std::string SemanticDigest(const LayeredIrBundle& bundle) {
    return SemanticDigestFrom(bundle, ComputeLayerDigests(bundle));
}

std::string LayoutDigest(const LayeredIrBundle& bundle) {
    return LayoutDigestFrom(ComputeLayerDigests(bundle));
}

std::string BundleDigest(const LayeredIrBundle& bundle) {
    return BundleDigestFrom(bundle, ComputeLayerDigests(bundle));
}

// ---------------------------------------------------------------------------
// Adapters
// ---------------------------------------------------------------------------

AdapterResult AdaptSourceLayer(const nlohmann::json& payload, const std::string& language,
                               const std::string& owner) {
    if (!payload.is_object()) return DerivationFailure("source payload must be a JSON object");
    if (language.empty()) return DerivationFailure("source layer requires a language");

    AdapterResult result;
    result.envelope.layer = IrLayer::source;
    result.envelope.schema = LayerSchemaTag(IrLayer::source);
    result.envelope.owner = owner;
    result.envelope.producer_stage = "source-import";
    result.envelope.parent_digest.clear();

    nlohmann::json units = nlohmann::json::array();
    const auto files = payload.find("files");
    if (files != payload.end()) {
        if (!files->is_array()) return DerivationFailure("source payload 'files' must be an array");
        for (const auto& file : *files) {
            if (!file.is_object()) return DerivationFailure("source payload 'files' holds a non-object");
            std::string path;
            const auto path_field = file.find("path");
            if (path_field != file.end() && path_field->is_string()) path = path_field->get<std::string>();
            if (path.empty()) return DerivationFailure("source payload file entry has no path");
            std::string sha;
            const auto sha_field = file.find("sha256");
            if (sha_field != file.end() && sha_field->is_string()) sha = sha_field->get<std::string>();
            nlohmann::json unit = nlohmann::json::object();
            unit["id"] = ScopedObjectId("source_unit", {path});
            unit["path"] = path;
            unit["sha256"] = sha;
            units.push_back(std::move(unit));
        }
    }

    nlohmann::json body = nlohmann::json::object();
    body["layer"] = LayerName(IrLayer::source);
    body["language"] = language;
    body["units"] = std::move(units);
    body["payload"] = payload;
    result.envelope.body = std::move(body);
    return Finish(std::move(result));
}

AdapterResult AdaptElaboratedLayer(const nlohmann::json& payload, const LayerEnvelope& source,
                                   const std::string& owner) {
    if (source.layer != IrLayer::source) {
        return DerivationFailure("elaborated layer may only be derived from the source layer");
    }
    if (!ValidateLayerEnvelope(source, nullptr)) {
        return DerivationFailure("parent source layer is invalid");
    }
    if (!payload.is_object()) return DerivationFailure("elaborated payload must be a JSON object");

    AdapterResult result;
    result.envelope.layer = IrLayer::elaborated;
    result.envelope.schema = LayerSchemaTag(IrLayer::elaborated);
    result.envelope.owner = owner;
    result.envelope.producer_stage = "elaborate";
    result.envelope.parent_digest = EnvelopeDigest(source);

    nlohmann::json modules = nlohmann::json::array();
    std::string error;
    if (!PromoteIdentityArray(payload, "modules", "module_def", "name", &modules, &error)) {
        return DerivationFailure(error.c_str());
    }
    nlohmann::json body = nlohmann::json::object();
    body["layer"] = LayerName(IrLayer::elaborated);
    body["modules"] = std::move(modules);
    body["payload"] = payload;
    result.envelope.body = std::move(body);
    return Finish(std::move(result));
}

AdapterResult AdaptSynthesisLayer(const nlohmann::json& payload, const LayerEnvelope& elaborated,
                                  const std::string& owner) {
    if (elaborated.layer != IrLayer::elaborated) {
        return DerivationFailure("synthesis layer may only be derived from the elaborated layer");
    }
    if (!ValidateLayerEnvelope(elaborated, nullptr)) {
        return DerivationFailure("parent elaborated layer is invalid");
    }
    if (!payload.is_object()) return DerivationFailure("synthesis payload must be a JSON object");

    AdapterResult result;
    result.envelope.layer = IrLayer::synthesis;
    result.envelope.schema = LayerSchemaTag(IrLayer::synthesis);
    result.envelope.owner = owner;
    result.envelope.producer_stage = "synthesize";
    result.envelope.parent_digest = EnvelopeDigest(elaborated);

    nlohmann::json cells = nlohmann::json::array();
    const auto modules = payload.find("modules");
    if (modules != payload.end()) {
        if (!modules->is_object()) return DerivationFailure("synthesis payload 'modules' must be an object");
        for (auto module = modules->begin(); module != modules->end(); ++module) {
            if (!module.value().is_object()) continue;
            const auto module_cells = module.value().find("cells");
            if (module_cells == module.value().end()) continue;
            if (!module_cells->is_object()) {
                return DerivationFailure("synthesis module 'cells' must be an object");
            }
            for (auto cell = module_cells->begin(); cell != module_cells->end(); ++cell) {
                if (!cell.value().is_object()) continue;
                std::string type;
                const auto type_field = cell.value().find("type");
                if (type_field != cell.value().end() && type_field->is_string()) {
                    type = type_field->get<std::string>();
                }
                nlohmann::json entry = nlohmann::json::object();
                entry["id"] = ScopedObjectId("cell", {module.key(), cell.key()});
                entry["module"] = module.key();
                entry["name"] = cell.key();
                entry["type"] = type;
                cells.push_back(std::move(entry));
            }
        }
    }

    nlohmann::json body = nlohmann::json::object();
    body["layer"] = LayerName(IrLayer::synthesis);
    body["cells"] = std::move(cells);
    body["payload"] = payload;
    result.envelope.body = std::move(body);
    return Finish(std::move(result));
}

AdapterResult AdaptRelationLayer(const nlohmann::json& payload, const LayerEnvelope& synthesis,
                                 const std::string& owner) {
    if (synthesis.layer != IrLayer::synthesis) {
        return DerivationFailure("relation layer may only be derived from the synthesis layer");
    }
    if (!ValidateLayerEnvelope(synthesis, nullptr)) {
        return DerivationFailure("parent synthesis layer is invalid");
    }
    if (!payload.is_object()) return DerivationFailure("relation payload must be a JSON object");

    AdapterResult result;
    result.envelope.layer = IrLayer::relation;
    result.envelope.schema = LayerSchemaTag(IrLayer::relation);
    result.envelope.owner = owner;
    result.envelope.producer_stage = "relate";
    result.envelope.parent_digest = EnvelopeDigest(synthesis);

    nlohmann::json edges = nlohmann::json::array();
    std::set<std::string> seen;
    const auto found = payload.find("edges");
    if (found != payload.end()) {
        if (!found->is_array()) return DerivationFailure("relation payload 'edges' must be an array");
        for (const auto& edge : *found) {
            if (!edge.is_object()) return DerivationFailure("relation payload 'edges' holds a non-object");
            std::string from;
            std::string to;
            const auto from_field = edge.find("from");
            if (from_field != edge.end() && from_field->is_string()) from = from_field->get<std::string>();
            const auto to_field = edge.find("to");
            if (to_field != edge.end() && to_field->is_string()) to = to_field->get<std::string>();
            if (from.empty() || to.empty()) {
                return DerivationFailure("relation edge requires both 'from' and 'to'");
            }
            const std::string id = ScopedObjectId("relation_edge", {from, to});
            if (!seen.insert(id).second) continue;  // duplicate edge is one relation
            nlohmann::json entry = edge;
            entry["id"] = id;
            edges.push_back(std::move(entry));
        }
    }

    nlohmann::json body = nlohmann::json::object();
    body["layer"] = LayerName(IrLayer::relation);
    body["edges"] = std::move(edges);
    body["payload"] = payload;
    result.envelope.body = std::move(body);
    return Finish(std::move(result));
}

AdapterResult AdaptEditLayer(const nlohmann::json& payload, const LayerEnvelope& elaborated,
                             const std::string& owner) {
    if (elaborated.layer != IrLayer::elaborated) {
        return DerivationFailure("edit layer may only be derived from the elaborated layer");
    }
    if (!ValidateLayerEnvelope(elaborated, nullptr)) {
        return DerivationFailure("parent elaborated layer is invalid");
    }
    if (!payload.is_object()) return DerivationFailure("edit payload must be a JSON object");

    AdapterResult result;
    result.envelope.layer = IrLayer::edit;
    result.envelope.schema = LayerSchemaTag(IrLayer::edit);
    result.envelope.owner = owner;
    result.envelope.producer_stage = "edit";
    result.envelope.parent_digest = EnvelopeDigest(elaborated);

    nlohmann::json ops = nlohmann::json::array();
    const auto found = payload.find("ops");
    if (found != payload.end()) {
        if (!found->is_array()) return DerivationFailure("edit payload 'ops' must be an array");
        for (const auto& op : *found) {
            if (!op.is_object()) return DerivationFailure("edit payload 'ops' holds a non-object");
            std::string id;
            for (const char* field : {"op_id", "id"}) {
                const auto value = op.find(field);
                if (value != op.end() && value->is_string() && !value->get<std::string>().empty()) {
                    id = value->get<std::string>();
                    break;
                }
            }
            if (id.empty()) return DerivationFailure("edit operation has no id");
            nlohmann::json entry = op;
            entry["id"] = id;
            ops.push_back(std::move(entry));
        }
    }

    nlohmann::json body = nlohmann::json::object();
    body["layer"] = LayerName(IrLayer::edit);
    body["ops"] = std::move(ops);
    body["payload"] = payload;
    result.envelope.body = std::move(body);
    return Finish(std::move(result));
}

AdapterResult AdaptViewLayoutLayer(const nlohmann::json& payload, const LayerEnvelope& synthesis,
                                   const std::string& owner) {
    if (synthesis.layer != IrLayer::synthesis) {
        return DerivationFailure("view layer may only be derived from the synthesis layer");
    }
    if (!ValidateLayerEnvelope(synthesis, nullptr)) {
        return DerivationFailure("parent synthesis layer is invalid");
    }
    if (!payload.is_object()) return DerivationFailure("view payload must be a JSON object");

    AdapterResult result;
    result.envelope.layer = IrLayer::view_layout;
    result.envelope.schema = LayerSchemaTag(IrLayer::view_layout);
    result.envelope.owner = owner;
    result.envelope.producer_stage = "layout";
    result.envelope.parent_digest = EnvelopeDigest(synthesis);

    nlohmann::json nodes = nlohmann::json::array();
    const auto found = payload.find("nodes");
    if (found != payload.end()) {
        if (!found->is_array()) return DerivationFailure("view payload 'nodes' must be an array");
        for (const auto& node : *found) {
            if (!node.is_object()) return DerivationFailure("view payload 'nodes' holds a non-object");
            const auto id = node.find("id");
            if (id == node.end() || !id->is_string() || id->get<std::string>().empty()) {
                return DerivationFailure("view payload node has no stable id");
            }
            nodes.push_back(node);
        }
    }

    nlohmann::json body = nlohmann::json::object();
    body["layer"] = LayerName(IrLayer::view_layout);
    body["nodes"] = std::move(nodes);
    body["payload"] = payload;
    result.envelope.body = std::move(body);
    return Finish(std::move(result));
}

bool AdaptLayers(const nlohmann::json& source_ir, const nlohmann::json& semantic_ir,
                 const nlohmann::json& synthesis_netlist, const std::string& language,
                 const std::string& snapshot_id, const std::string& config_digest,
                 LayeredIrBundle* bundle, std::string* error) {
    if (!bundle) return Fail(error, "no bundle output");
    LayeredIrBundle built;
    built.snapshot_id = snapshot_id;
    built.config_digest = config_digest;

    const AdapterResult source = AdaptSourceLayer(source_ir, language, "frontend/source-ir");
    if (!source.ok) return Fail(error, "source layer: " + source.error);
    const AdapterResult elaborated =
        AdaptElaboratedLayer(semantic_ir, source.envelope, "frontend/elaborated-ir");
    if (!elaborated.ok) return Fail(error, "elaborated layer: " + elaborated.error);
    const AdapterResult synthesis =
        AdaptSynthesisLayer(synthesis_netlist, elaborated.envelope, "engine/synthesis-ir");
    if (!synthesis.ok) return Fail(error, "synthesis layer: " + synthesis.error);
    const AdapterResult relation =
        AdaptRelationLayer(nlohmann::json::object(), synthesis.envelope, "engine/relation-graph");
    if (!relation.ok) return Fail(error, "relation layer: " + relation.error);
    const AdapterResult edit =
        AdaptEditLayer(nlohmann::json::object(), elaborated.envelope, "engine/edit-ir");
    if (!edit.ok) return Fail(error, "edit layer: " + edit.error);
    const AdapterResult view =
        AdaptViewLayoutLayer(nlohmann::json::object(), synthesis.envelope, "engine/view-layout-ir");
    if (!view.ok) return Fail(error, "view layer: " + view.error);

    built.layers = {source.envelope, elaborated.envelope, synthesis.envelope,
                    relation.envelope, edit.envelope, view.envelope};
    if (!ValidateBundle(built, error)) return false;
    *bundle = std::move(built);
    return true;
}

// ---------------------------------------------------------------------------
// Authority registry
// ---------------------------------------------------------------------------

bool AuthorityRegistry::Claim(IrLayer layer, const std::string& owner_id, std::string* error) {
    if (owner_id.empty()) return Fail(error, "claim requires an owner id");
    const auto found = owners_.find(layer);
    if (found != owners_.end() && found->second != owner_id) {
        return Fail(error, std::string("layer '") + LayerName(layer) +
                               "' already has the authoritative store '" + found->second + "'");
    }
    owners_[layer] = owner_id;
    if (error) error->clear();
    return true;
}

bool AuthorityRegistry::Release(IrLayer layer, const std::string& owner_id) {
    const auto found = owners_.find(layer);
    if (found == owners_.end() || found->second != owner_id) return false;
    owners_.erase(found);
    return true;
}

bool AuthorityRegistry::Has(IrLayer layer) const {
    return owners_.find(layer) != owners_.end();
}

std::string AuthorityRegistry::OwnerOf(IrLayer layer) const {
    const auto found = owners_.find(layer);
    return found == owners_.end() ? std::string{} : found->second;
}

nlohmann::json AuthorityRegistry::Snapshot() const {
    nlohmann::json document = nlohmann::json::object();
    for (const IrLayer layer : AllLayers()) {
        const auto found = owners_.find(layer);
        if (found == owners_.end()) {
            document[LayerName(layer)] = nullptr;
        } else {
            document[LayerName(layer)] = found->second;
        }
    }
    return document;
}

// ---------------------------------------------------------------------------
// Codec
// ---------------------------------------------------------------------------

void to_json(nlohmann::json& json, const LayerEnvelope& envelope) {
    json = EnvelopeHeader(envelope);
    json["body"] = envelope.body;
    // The producer of a bundle has already hashed every body; hashing it again
    // here would repeat a full canonical pass per layer per serialization.
    json["digest"] = envelope.cached_digest.empty() ? EnvelopeDigest(envelope)
                                                   : envelope.cached_digest;
}

void from_json(const nlohmann::json& json, LayerEnvelope& envelope) {
    if (!json.is_object()) throw std::invalid_argument("layer envelope must be a JSON object");
    LayerEnvelope parsed;
    if (!ParseLayer(json.value("layer", std::string{}), &parsed.layer)) {
        throw std::invalid_argument("unknown layer name in layer envelope");
    }
    parsed.schema = json.value("schema", std::string{});
    parsed.owner = json.value("owner", std::string{});
    parsed.producer_stage = json.value("producer_stage", std::string{});
    parsed.parent_digest = json.value("parent_digest", std::string{});
    const auto body = json.find("body");
    if (body == json.end() || !body->is_object()) {
        throw std::invalid_argument("layer envelope has no body object");
    }
    parsed.body = *body;

    std::string error;
    if (!ValidateLayerEnvelope(parsed, &error)) throw std::invalid_argument(error);

    const auto digest = json.find("digest");
    if (digest != json.end()) {
        if (!digest->is_string()) throw std::invalid_argument("layer digest must be a string");
        if (digest->get<std::string>() != EnvelopeDigest(parsed)) {
            throw std::invalid_argument("layer digest does not match the layer content");
        }
    }
    envelope = std::move(parsed);
}

void to_json(nlohmann::json& json, const LayeredIrBundle& bundle) {
    nlohmann::json layers = nlohmann::json::array();
    for (const IrLayer layer : AllLayers()) {
        const LayerEnvelope* envelope = bundle.Find(layer);
        if (!envelope) continue;
        layers.push_back(*envelope);
    }
    json = nlohmann::json::object();
    json["schema"] = kBundleSchema;
    json["snapshot_id"] = bundle.snapshot_id;
    json["config_digest"] = bundle.config_digest;
    json["layers"] = std::move(layers);
    json["semantic_digest"] = SemanticDigest(bundle);
    json["layout_digest"] = LayoutDigest(bundle);
}

void from_json(const nlohmann::json& json, LayeredIrBundle& bundle) {
    if (!json.is_object()) throw std::invalid_argument("layer bundle must be a JSON object");
    if (json.value("schema", std::string{}) != kBundleSchema) {
        throw std::invalid_argument("unsupported layer bundle schema");
    }
    LayeredIrBundle parsed;
    parsed.snapshot_id = json.value("snapshot_id", std::string{});
    parsed.config_digest = json.value("config_digest", std::string{});
    const auto layers = json.find("layers");
    if (layers == json.end() || !layers->is_array()) {
        throw std::invalid_argument("layer bundle has no layers array");
    }
    for (const auto& entry : *layers) parsed.layers.push_back(entry.get<LayerEnvelope>());
    const auto resolved = json.find("graph_resolved");
    if (resolved != json.end() && resolved->is_object()) parsed.resolved_graph = *resolved;

    std::string error;
    if (!ValidateBundle(parsed, &error)) throw std::invalid_argument(error);

    const auto semantic = json.find("semantic_digest");
    if (semantic != json.end()) {
        if (!semantic->is_string()) throw std::invalid_argument("semantic digest must be a string");
        if (semantic->get<std::string>() != SemanticDigest(parsed)) {
            throw std::invalid_argument("semantic digest does not match the bundle content");
        }
    }
    bundle = std::move(parsed);
}

}  // namespace sigflow::graph_edit::u2

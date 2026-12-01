#pragma once

// U2.1 -- the six layer contracts.
//
// The upgrade needs exactly six layers, each with one schema tag, one validator
// and one authoritative store. A layer is transport-neutral JSON *plus* a small
// header the U2 core owns:
//
//   IrLayer::source       lossless source import (files, units, byte origins)
//   IrLayer::elaborated   typed/elaborated semantic IR (definitions, instances)
//   IrLayer::synthesis    synthesis-facing netlist/IR (cells, nets, ports)
//   IrLayer::relation     many-to-many source<->synthesis relation graph
//   IrLayer::edit         edit history / draft edits applied on elaborated IR
//   IrLayer::view_layout  layout + rendering hints (never semantic)
//
// Rules this module enforces:
//   * an envelope's schema tag must agree with its layer;
//   * an envelope names exactly one owner (the authority instance);
//   * body must carry the layer tag and the layer's identity array;
//   * a bundle holds all six layers once, and every derived layer records the
//     digest of the layer it was derived from (no silent re-parenting);
//   * a layout layer never contributes to the semantic digest.
//
// What this module deliberately does NOT do: it does not interpret the payload
// of a layer. Unknown payload keys are preserved verbatim so a later slice can
// widen a body without a schema break. Enforced structure is exactly what is
// listed above plus per-layer type checks on keys U2 owns.

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit::u2 {

enum class IrLayer {
    source = 0,
    elaborated = 1,
    synthesis = 2,
    relation = 3,
    edit = 4,
    view_layout = 5,
};

inline constexpr int kIrLayerCount = 6;

const char* LayerName(IrLayer layer) noexcept;
bool ParseLayer(std::string_view name, IrLayer* layer) noexcept;
// "sigflow.ir/source/1", "sigflow.ir/elaborated/1", ...
const char* LayerSchemaTag(IrLayer layer) noexcept;

// Every tag a stored layer may carry. The current tag is LayerSchemaTag(); a tag from an
// earlier generation stays readable so that an older revision is never a dead end. The
// synthesis layer has two: /1 carries the graph inline, /2 carries a manifest over blocks.
const std::vector<std::string>& LayerSchemaTags(IrLayer layer);

// Which tag a synthesis body of this shape must carry: a body with a graph manifest is /2,
// one with the graph inline is /1.
const char* SynthesisSchemaTagForBody(const nlohmann::json& body);
// Layer identities in dependency order (source first).
const std::vector<IrLayer>& AllLayers();
// The single layer a derived layer must be parented to, or false for source.
bool RequiredParentLayer(IrLayer layer, IrLayer* parent) noexcept;
// The identity array key the body must carry, e.g. "units" for source.
const char* LayerIdentityKey(IrLayer layer) noexcept;

// Deterministic, whitespace-free encoding. Object keys are sorted (nlohmann's
// default object is a std::map), arrays keep their order, and non-finite
// floats are rejected instead of being encoded as null.
std::string CanonicalJson(const nlohmann::json& value);
// SHA-256 over CanonicalJson. Stable across processes and platforms.
std::string JsonDigest(const nlohmann::json& value);
// SHA-256 over text that is already the canonical encoding. A caller that both
// writes and identifies a document encodes it once and hashes that text, instead
// of paying for a second canonical pass over the same bytes.
std::string DigestOfCanonicalJson(const std::string& canonical);

// Schema tag of the serialized bundle document.
inline constexpr const char* kBundleSchema = "sigflow.ir/bundle/1";

struct LayerEnvelope {
    IrLayer layer = IrLayer::source;
    std::string schema;
    // Authority instance that owns this layer, e.g. "frontend/source-ir". Two
    // different owners for one layer is the competing-store defect U2.1 forbids.
    std::string owner;
    std::string producer_stage;
    // Declared parent digest ("" for source). ValidateBundle recomputes the
    // parent digest and rejects a mismatch.
    std::string parent_digest;
    nlohmann::json body = nlohmann::json::object();
    // Digest of this envelope's canonical bytes, when the code that produced it
    // has already computed one. `to_json` writes the digest into the stored
    // document and `ComputeLayerDigests` reports it, so without this the same
    // body is hashed again for every serialization pass of one publish (build,
    // store, validate). It is never serialized itself; deserialization leaves it
    // empty and the digest is recomputed on demand.
    std::string cached_digest;

    // The canonical text of `body`, filled on first use and reused for the rest of the
    // publish. Both the envelope digest and the stored document are defined over
    // exactly these bytes, so without it a 10 MB body is encoded twice per publish.
    // Like `cached_digest` it is never serialized.
    mutable std::string canonical_body;
};

std::string EnvelopeDigest(const LayerEnvelope& envelope);
// The digest of the same envelope as it is stored, so a reader can check
// a revision without decoding it first.
std::string EnvelopeDigestFromJson(const nlohmann::json& envelope);
// The canonical text of an envelope's body, computed once and remembered on the
// envelope for the rest of the publish.
const std::string& EnvelopeBodyText(const LayerEnvelope& envelope);
// Digest of the layer payload only (header excluded).
std::string BodyDigest(const LayerEnvelope& envelope);

bool ValidateLayerEnvelope(const LayerEnvelope& envelope, std::string* error);

struct LayeredIrBundle {
    std::string snapshot_id;
    std::string config_digest;
    std::vector<LayerEnvelope> layers;
    // The graph, cut into content addressed blocks: digest -> block document text. The
    // synthesis layer carries a manifest over these instead of the whole graph, so a publish
    // that changes one array writes one block. Not part of the stored envelope.
    std::map<std::string, std::string> graph_blocks;
    // The graph assembled from the blocks, when the synthesis layer carries a manifest
    // instead of the document. Lives beside the layers, never inside one: writing it into
    // the synthesis body would change the bytes that were just verified against the
    // manifest and break the "relation is derived from synthesis" chain.
    nlohmann::json resolved_graph = nlohmann::json(nullptr);

    // The graph this bundle describes: the resolved blocks when the synthesis layer names a
    // manifest, otherwise the document the layer carries inline.
    const nlohmann::json* Graph() const;

    const LayerEnvelope* Find(IrLayer layer) const;
    LayerEnvelope* Find(IrLayer layer);
};

bool ValidateBundle(const LayeredIrBundle& bundle, std::string* error);

// ---------------------------------------------------------------------------
// One bundle, one set of layer digests.
//
// Every validity and derivation check compares a layer digest, and the same six
// envelopes are compared repeatedly inside one publish (parent checks, semantic
// digest, bundle digest, layer digest table, then the same again when the stored
// revision is validated). Computing the six digests once and passing the set
// along is the difference between one and roughly forty canonical passes over a
// bundle that can be tens of megabytes.
// ---------------------------------------------------------------------------

// Layer name -> digest, for all six layers of `bundle`.
std::map<std::string, std::string> ComputeLayerDigests(const LayeredIrBundle& bundle);
std::map<std::string, std::string> ComputeLayerDigestsFromJson(const nlohmann::json& bundle);

// The same checks as ValidateBundle, applied to the stored JSON of a bundle.
//
// A reader holds the revision document, not a decoded bundle: decoding copies
// every layer body only to look at a few fields and re-hash it, and on a large
// design that is the most expensive single step of opening a session. Every
// check here is the one ValidateBundle performs, and every digest comes from
// the same canonical-text builder, so this is not a weaker gate — only a
// cheaper one. On success `digests` (when given) receives the six layer
// digests computed from these bytes.
bool ValidateBundleJson(const nlohmann::json& bundle, std::string* error,
                        std::map<std::string, std::string>* digests = nullptr);
// The same set as the JSON object a revision stores.
nlohmann::json LayerDigestsJson(const std::map<std::string, std::string>& layer_digests);

// `ValidateBundle` with a digest set that was computed from the same bundle. The
// set must come from `ComputeLayerDigests(bundle)`: a stale set would weaken the
// parent check, so only callers that just computed it pass one.
bool ValidateBundle(const LayeredIrBundle& bundle, std::string* error,
                    const std::map<std::string, std::string>* layer_digests);

// Semantic digest: every layer except view_layout, in canonical layer order.
std::string SemanticDigest(const LayeredIrBundle& bundle);
std::string SemanticDigestFrom(const LayeredIrBundle& bundle,
                               const std::map<std::string, std::string>& layer_digests);
// Layout digest: view_layout only, so a pure layout change cannot move the
// semantic digest.
std::string LayoutDigest(const LayeredIrBundle& bundle);
std::string SemanticDigestOf(const std::string& snapshot_id,
                             const std::string& config_digest,
                             const std::map<std::string, std::string>& layer_digests);
std::string BundleDigestOf(const std::string& snapshot_id,
                           const std::string& config_digest,
                           const std::map<std::string, std::string>& layer_digests);
std::string LayoutDigestFrom(const std::map<std::string, std::string>& layer_digests);
// Whole-bundle digest, used for round-trip and inverse-operation checks.
std::string BundleDigest(const LayeredIrBundle& bundle);
std::string BundleDigestFrom(const LayeredIrBundle& bundle,
                             const std::map<std::string, std::string>& layer_digests);

// ---------------------------------------------------------------------------
// Adapters. Each adapter promotes the fields U2 contracts on and keeps the
// incoming artifact verbatim under "payload". Nothing is invented: a promoted
// array is empty when the payload does not carry it.
// ---------------------------------------------------------------------------

struct AdapterResult {
    bool ok = false;
    std::string error;
    LayerEnvelope envelope;
};

AdapterResult AdaptSourceLayer(const nlohmann::json& payload, const std::string& language,
                               const std::string& owner);
AdapterResult AdaptElaboratedLayer(const nlohmann::json& payload,
                                   const LayerEnvelope& source, const std::string& owner);
AdapterResult AdaptSynthesisLayer(const nlohmann::json& payload,
                                  const LayerEnvelope& elaborated, const std::string& owner);
AdapterResult AdaptRelationLayer(const nlohmann::json& payload,
                                 const LayerEnvelope& synthesis, const std::string& owner);
AdapterResult AdaptEditLayer(const nlohmann::json& payload, const LayerEnvelope& elaborated,
                             const std::string& owner);
AdapterResult AdaptViewLayoutLayer(const nlohmann::json& payload,
                                   const LayerEnvelope& synthesis, const std::string& owner);

// Builds the canonical six-layer bundle from one frontend run. Any adapter
// failure fails the whole bundle: a partially populated bundle is never
// published as if it were complete.
bool AdaptLayers(const nlohmann::json& source_ir, const nlohmann::json& semantic_ir,
                 const nlohmann::json& synthesis_netlist, const std::string& language,
                 const std::string& snapshot_id, const std::string& config_digest,
                 LayeredIrBundle* bundle, std::string* error);

// ---------------------------------------------------------------------------
// Single-authority registry. The bundle guarantees one envelope per layer; this
// registry guarantees one *live owner* per layer while the engine is running.
// ---------------------------------------------------------------------------

class AuthorityRegistry {
public:
    // Idempotent for the same owner. A different owner for a claimed layer is
    // refused: that is the competing-authoritative-store case.
    bool Claim(IrLayer layer, const std::string& owner_id, std::string* error);
    bool Release(IrLayer layer, const std::string& owner_id);
    bool Has(IrLayer layer) const;
    std::string OwnerOf(IrLayer layer) const;
    nlohmann::json Snapshot() const;

private:
    std::map<IrLayer, std::string> owners_;
};

void to_json(nlohmann::json& json, const LayerEnvelope& envelope);
void from_json(const nlohmann::json& json, LayerEnvelope& envelope);
void to_json(nlohmann::json& json, const LayeredIrBundle& bundle);
void from_json(const nlohmann::json& json, LayeredIrBundle& bundle);

}  // namespace sigflow::graph_edit::u2

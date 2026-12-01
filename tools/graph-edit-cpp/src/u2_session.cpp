#include "graph_edit/u2_session.h"
#include "graph_edit/u2_graph_blocks.h"
#include "graph_edit/transaction.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "graph_edit/u2_behavior_scope.h"

namespace sigflow::graph_edit::u2 {
namespace {


bool Fail(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

nlohmann::json MakeBody(IrLayer layer) {
    nlohmann::json body = nlohmann::json::object();
    body["layer"] = LayerName(layer);
    return body;
}

// The engine's object tables share one identity space; entries are copied with
// the id the rest of the engine uses so a reference resolves to the same object.
// A port carries no `parent` field of its own, so its scope comes from the
// definition that lists it; without that, two modules declaring a port with the
// same name would look like one scope.
void AppendEntries(const nlohmann::json& table, const char* kind,
                   const std::map<std::string, std::string>& scope_by_id,
                   std::set<std::string>* seen, nlohmann::json* entries) {
    if (!table.is_array()) return;
    for (const auto& item : table) {
        if (!item.is_object()) continue;
        const std::string id = item.value("id", std::string{});
        if (id.empty()) continue;
        if (!seen->insert(id).second) continue;
        std::string definition = item.value("parent", std::string{});
        if (definition.empty()) {
            const auto scoped = scope_by_id.find(id);
            if (scoped != scope_by_id.end()) definition = scoped->second;
        }
        nlohmann::json entry = nlohmann::json::object();
        entry["id"] = id;
        entry["name"] = item.value("name", std::string{});
        entry["kind"] = kind;
        entry["definition"] = definition;
        entries->push_back(std::move(entry));
    }
}

LayerEnvelope MakeEnvelope(IrLayer layer, std::string owner, std::string stage,
                           std::string parent_digest, nlohmann::json body) {
    LayerEnvelope envelope;
    envelope.layer = layer;
    envelope.schema = LayerSchemaTag(layer);
    envelope.owner = std::move(owner);
    envelope.producer_stage = std::move(stage);
    envelope.parent_digest = std::move(parent_digest);
    envelope.body = std::move(body);
    return envelope;
}

bool Publish(const SessionIrInput& input, const std::string& parent_revision_id,
             const std::string& op, SessionIrState* state, std::string* error,
             LayeredIrBundle* built = nullptr) {
    if (input.work_directory.empty()) return Fail(error, "session has no work directory");
    if (input.snapshot_id.empty()) return Fail(error, "session has no frozen snapshot");
    if (input.config_digest.empty()) return Fail(error, "session has no configuration digest");
    if (op.empty()) return Fail(error, "a revision must record the operation that produced it");

    LayeredIrBundle bundle;
    std::string bundle_error;
    if (!BuildSessionBundle(input, &bundle, &bundle_error)) {
        return Fail(error, "cannot build the layered IR: " + bundle_error);
    }
    FileBlobSink sink(SessionRevisionDirectory(input.work_directory));
    IrRevisionStore store(&sink);
    std::string revision_id;
    // The publisher reads the revision it just wrote from the store's own commit
    // result: re-loading it would deserialize and re-validate the document a
    // second time for no new information. The bytes were already verified when
    // they were written (canonical text, round trip, digest), and any other
    // reader still goes through LoadSessionState.
    IrRevision revision;
    const ParentRevisionSummary summary{parent_revision_id, input.parent_schema,
                                        input.parent_sequence};
    if (!store.Commit(bundle, parent_revision_id, op, &revision_id, error, input.migration,
                      &revision, input.parent_known ? &summary : nullptr)) {
        return false;
    }
    // The layer digests the commit just recorded are also the identity of the envelopes it
    // built. Writing them back means the next publish of this session can name a carried
    // layer without dumping and hashing it again -- which is where the 30 MB of text and
    // 100 ms of hashing go.
    for (const auto& entry : revision.bundle.value("layers", nlohmann::json::array())) {
        if (!entry.is_object()) continue;
        IrLayer layer = IrLayer::source;
        if (!ParseLayer(entry.value("layer", std::string{}), &layer)) continue;
        LayerEnvelope* envelope = bundle.Find(layer);
        const std::string digest = entry.value("digest", std::string{});
        if (envelope != nullptr && envelope->cached_digest.empty() && digest.size() == 64)
            envelope->cached_digest = digest;
    }
    // The caller may keep the bundle it just published: moving two envelopes out of it is
    // free, while reading them back from the store would cost two blob loads.
    if (built != nullptr) *built = std::move(bundle);
    if (state) {
        state->revision_id = revision.revision_id;
        state->sequence = revision.sequence;
        state->schema = revision.schema;
        state->parent_revision_id = revision.parent_revision_id;
        state->snapshot_id = revision.snapshot_id;
        state->config_digest = revision.config_digest;
        state->semantic_digest = revision.semantic_digest;
        state->layout_digest = revision.layout_digest;
    }
    if (error) error->clear();
    return true;
}

}  // namespace

std::string SessionRevisionDirectory(const std::string& work_directory) {
    return (std::filesystem::path(work_directory) / "cpp-engine" / "ir-revisions").string();
}

bool BuildSessionBundle(const SessionIrInput& input, LayeredIrBundle* bundle,
                        std::string* error) {
    if (!bundle) return Fail(error, "no bundle output");
    if (input.snapshot_id.empty()) return Fail(error, "the bundle needs a snapshot id");
    if (input.config_digest.empty()) return Fail(error, "the bundle needs a configuration digest");

    // One name for the graph this bundle describes: the caller's document when it
    // passed one, otherwise the copy it placed here.
    const nlohmann::json& graph = input.graph_ref != nullptr ? *input.graph_ref : input.graph;
    // The borrowed inputs, resolved the same way: the caller's documents when it passed
    // pointers, otherwise the copies it placed here.
    const nlohmann::json& source_ir =
        input.source_ir_ref != nullptr ? *input.source_ir_ref : input.source_ir;
    const nlohmann::json& semantic_ir =
        input.semantic_ir_ref != nullptr ? *input.semantic_ir_ref : input.semantic_ir;
    const nlohmann::json& layout = input.layout_ref != nullptr ? *input.layout_ref : input.layout;
    const nlohmann::json& netlist = input.netlist_ref != nullptr ? *input.netlist_ref : input.netlist;
    LayeredIrBundle built;
    built.snapshot_id = input.snapshot_id;
    built.config_digest = input.config_digest;
    // Envelopes are moved into the bundle as they are built. Assembling them
    // into a vector afterwards would copy every layer body again, and on a
    // large design that copy is most of the bundle build.
    built.layers.reserve(static_cast<std::size_t>(kIrLayerCount));
    // Each layer is hashed exactly once, here, and its digest is reused both as
    // the next layer's parent digest and by the closing bundle validation.
    std::map<std::string, std::string> layer_digests;
    auto record = [&layer_digests](LayerEnvelope& envelope) {
        // Keep the digest on the envelope as well: serializing the bundle writes
        // it into the stored document, and the validation pass reads it again.
        envelope.cached_digest = EnvelopeDigest(envelope);
        layer_digests[LayerName(envelope.layer)] = envelope.cached_digest;
    };
    auto digest_of = [&layer_digests](IrLayer layer) {
        const auto found = layer_digests.find(LayerName(layer));
        return found == layer_digests.end() ? std::string{} : found->second;
    };

    // ---- source -----------------------------------------------------------
    // The source layer is a function of the frozen snapshot and the configuration alone. A
    // caller that verified both are unchanged hands over the envelope it published last time,
    // and the whole assembly -- 9.5 MB of body, then its digest -- is skipped.
    const bool carry_source = input.reusable_source != nullptr &&
                              input.reusable_source->layer == IrLayer::source &&
                              !input.reusable_source->body.is_null();
    if (carry_source) {
        built.layers.push_back(std::move(*input.reusable_source));
        record(built.layers.back());
    }
    nlohmann::json source_body = MakeBody(IrLayer::source);
    nlohmann::json units = nlohmann::json::array();
    const auto files = source_ir.find("files");
    if (files != source_ir.end()) {
        if (!files->is_array()) return Fail(error, "the source IR 'files' field must be an array");
        for (const auto& file : *files) {
            if (!file.is_object()) continue;
            const std::string path = file.value("path", std::string{});
            if (path.empty()) continue;
            nlohmann::json unit = nlohmann::json::object();
            unit["id"] = ScopedObjectId("source_unit", {path});
            unit["name"] = path;
            unit["path"] = path;
            unit["sha256"] = file.value("sha256", std::string{});
            units.push_back(std::move(unit));
        }
    }
    source_body["units"] = std::move(units);
    if (!carry_source) {
        source_body["language"] = input.language;
        source_body["payload"] = source_ir;
        built.layers.push_back(MakeEnvelope(IrLayer::source, "engine/source-ir", "source-import", {},
                                            std::move(source_body)));
        record(built.layers.back());
    }

    // ---- elaborated -------------------------------------------------------
    // Same argument as source: it depends on the snapshot and the configuration only.
    nlohmann::json elaborated_body = MakeBody(IrLayer::elaborated);
    nlohmann::json modules = nlohmann::json::array();
    std::set<std::string> module_names;
    const auto definitions = semantic_ir.find("definitions");
    if (definitions != semantic_ir.end()) {
        if (!definitions->is_array()) {
            return Fail(error, "the semantic IR 'definitions' field must be an array");
        }
        for (const auto& definition : *definitions) {
            if (!definition.is_object()) continue;
            const std::string name = definition.value("name", std::string{});
            if (name.empty() || !module_names.insert(name).second) continue;
            nlohmann::json entry = nlohmann::json::object();
            // The engine addresses a definition as StableObjectId("def", {name});
            // adopting that id is what keeps the IR and the GUI on one identity.
            entry["id"] = StableObjectId("def", {name});
            entry["name"] = name;
            entry["kind"] = "definition";
            modules.push_back(std::move(entry));
        }
    }
    elaborated_body["modules"] = std::move(modules);
    elaborated_body["payload"] = semantic_ir;
    // The behavioural model is part of the semantic layer, so it is versioned
    // with the revision it belongs to: two revisions of the same design that
    // differ in a process, a reset kind or an assignment order cannot share a
    // digest. Objects are scoped by definition, so a design with several modules
    // cannot collapse two `q` signals into one object.
    // The behaviour model is a pure function of the frozen frontend artifacts. When
    // the caller keeps it (a session does), an edit reuses it instead of walking the
    // AST again; the key is the snapshot plus the configuration, because nothing else
    // that feeds this import can change within one session.
    const bool cached_behavior =
        input.behavior_cache != nullptr &&
        input.behavior_cache->snapshot_id == input.snapshot_id &&
        input.behavior_cache->config_digest == input.config_digest &&
        !input.behavior_cache->behavior.is_null();
    if (cached_behavior) {
        elaborated_body["behavior"] = input.behavior_cache->behavior;
    } else {
        const ScopedBehaviorResult behavior =
            ImportScopedBehavior(source_ir, semantic_ir, netlist);
        elaborated_body["behavior"] = ScopedBehaviorToJson(behavior);
        if (input.behavior_cache != nullptr) {
            input.behavior_cache->snapshot_id = input.snapshot_id;
            input.behavior_cache->config_digest = input.config_digest;
            input.behavior_cache->behavior = elaborated_body["behavior"];
        }
    }
    const bool carry_elaborated =
        input.reusable_elaborated != nullptr &&
        input.reusable_elaborated->layer == IrLayer::elaborated &&
        !input.reusable_elaborated->body.is_null() &&
        // The chain has to still hold: an envelope that names another source digest cannot
        // be carried forward, whatever the caller believes.
        input.reusable_elaborated->parent_digest == digest_of(IrLayer::source);
    if (carry_elaborated) {
        built.layers.push_back(std::move(*input.reusable_elaborated));
        record(built.layers.back());
    } else {
        built.layers.push_back(MakeEnvelope(IrLayer::elaborated, "engine/elaborated-ir", "elaborate",
                                            digest_of(IrLayer::source), std::move(elaborated_body)));
        record(built.layers.back());
    }
    record(built.layers.back());

    // ---- synthesis --------------------------------------------------------
    nlohmann::json synthesis_body = MakeBody(IrLayer::synthesis);
    nlohmann::json objects = nlohmann::json::array();
    std::set<std::string> object_ids;
    std::map<std::string, std::string> scope_by_id;
    const auto definitions_for_scope = graph.find("defs");
    if (definitions_for_scope != graph.end() && definitions_for_scope->is_array()) {
        for (const auto& definition : *definitions_for_scope) {
            if (!definition.is_object()) continue;
            const std::string definition_id = definition.value("id", std::string{});
            if (definition_id.empty()) continue;
            for (const char* key : {"ports", "instances", "cells"}) {
                const auto children = definition.find(key);
                if (children == definition.end() || !children->is_array()) continue;
                for (const auto& child : *children) {
                    if (!child.is_string()) continue;
                    scope_by_id.emplace(child.get<std::string>(), definition_id);
                }
            }
        }
    }
    AppendEntries(graph.value("ports", nlohmann::json::array()), "port", scope_by_id,
                  &object_ids, &objects);
    AppendEntries(graph.value("nets", nlohmann::json::array()), "net", scope_by_id,
                  &object_ids, &objects);
    AppendEntries(graph.value("instances", nlohmann::json::array()), "instance", scope_by_id,
                  &object_ids, &objects);
    AppendEntries(graph.value("cells", nlohmann::json::array()), "cell", scope_by_id,
                  &object_ids, &objects);
    synthesis_body["cells"] = std::move(objects);
    synthesis_body["graph_version"] = graph.value("version", std::string{});
    synthesis_body["payload"] = netlist;
    // The graph travels as content addressed blocks and the layer records a manifest over
    // them: one port-width edit changes one element of one array, so a publish only has to
    // write the block that moved. Each block is stored as an object (the sink refuses
    // anything else) and named by the digest of that object.
    std::size_t diagnostics_reused_blocks = 0;
    {
        // The blocks are views into the caller's graph: comparing and dumping read it, and
        // nothing is copied unless a block actually moved. Copying the document to be able to
        // move arrays out of it cost 52 ms per publish on a real design, all of it for blocks
        // that did not change.
        std::vector<std::pair<std::string, const nlohmann::json*>> blocks;
        {
            std::vector<std::string> array_keys;
            for (const auto& item : graph.items()) {
                if (item.value().is_array()) array_keys.push_back(item.key());
            }
            blocks.reserve(array_keys.size() + 1);
            for (const auto& key : array_keys) blocks.emplace_back("array:" + key, &graph.at(key));
            blocks.emplace_back("meta", nullptr);  // the scalars, gathered below
        }
        std::map<std::string, std::string> digests;
        std::map<std::string, std::string> refs;
        std::map<std::string, std::uintmax_t> sizes;
        // The blocks of the previous publish, when the caller kept them. A block whose value
        // is unchanged reuses its text and digest: an edit usually moves one array, and
        // dumping 10.3 MB to rediscover that costs 147 ms per publish.
        GraphBlockCache* cache = input.block_cache;
        GraphBlockCache next;
        if (cache != nullptr) next.known = true;
        std::size_t reused_blocks = 0;
        nlohmann::json meta_block = nlohmann::json::object();
        for (const auto& [key, value] : blocks) {
            std::string text;
            std::string digest;
            // `meta` gathers the scalars and objects, which change on every publish anyway.
            const bool is_meta = value == nullptr;
            const bool unchanged =
                !is_meta && cache != nullptr && cache->known && cache->values.count(key) != 0 &&
                cache->values.at(key) == *value && cache->texts.count(key) != 0 &&
                cache->digests.count(key) != 0;
            if (unchanged) {
                // Everything the block needs is already in the cache: move it forward.
                text = std::move(cache->texts.at(key));
                digest = std::move(cache->digests.at(key));
                next.values[key] = std::move(cache->values.at(key));
                ++reused_blocks;
            } else {
                nlohmann::json document;
                if (is_meta) {
                    for (const auto& item : graph.items()) {
                        if (item.value().is_array()) continue;
                        meta_block[item.key()] = item.value();
                    }
                    document = GraphBlockDocument(key, meta_block);
                } else {
                    document = GraphBlockDocument(key, *value);
                }
                text = CanonicalJson(document);
                // The digest of the bytes we are about to store, hashed from those bytes.
                // JsonDigest(document) would dump the same 10 MB a second time, and
                // digest_identity_test pins the two to the same value.
                digest = Sha256Hex(text);
                if (!is_meta) next.values[key] = *value;
            }
            digests[key] = digest;
            refs[key] = digest;  // the blob's key is the digest of its own bytes
            sizes[key] = text.size();
            next.texts[key] = text;
            next.digests[key] = digest;
            if (!unchanged) built.graph_blocks[digest] = std::move(text);
        }
        if (cache != nullptr) *cache = std::move(next);
        diagnostics_reused_blocks = reused_blocks;
        synthesis_body["graph_ref"] = GraphBlockManifest(digests, refs, sizes);
    }   // block form reverted again: see report 64.
    // Component binding is part of the published state: a definition per cell
    // type and one instance per graph object, so copy identity and provenance
    // rules apply to the objects the editor actually shows.
    const ComponentBinding components = BindGraphComponents(graph);
    if (components.ok) {
        synthesis_body["component_library"] = components.library;
        synthesis_body["component_instances"] = components.instances;
        if (!components.unbound_object_ids.empty()) {
            synthesis_body["unbound_objects"] = components.unbound_object_ids;
        }
    } else {
        synthesis_body["component_binding_error"] = components.error;
    }
    if (!input.authored_library.is_null()) {
        if (!input.authored_library.is_object() || !input.authored_instances.is_array())
            return Fail(error, "authored component binding is malformed");
        nlohmann::json by_object = nlohmann::json::object();
        for (const auto& instance : input.authored_instances) {
            if (!instance.is_object()) return Fail(error, "authored component instance is malformed");
            const std::string object_id = instance.value("object_id", std::string{});
            const std::string instance_id = instance.value("id", std::string{});
            if (instance_id.empty()) return Fail(error, "authored component instance has no id");
            if (object_id.empty()) continue;
            if (!object_ids.count(object_id))
                return Fail(error, "authored component references an absent graph object: " + object_id);
            if (!by_object.contains(object_id)) by_object[object_id] = nlohmann::json::array();
            by_object[object_id].push_back(instance_id);
        }
        synthesis_body["authored_component_library"] = input.authored_library;
        synthesis_body["authored_component_instances"] = input.authored_instances;
        synthesis_body["authored_object_bindings"] = std::move(by_object);
    }
    built.layers.push_back(MakeEnvelope(IrLayer::synthesis, "engine/synthesis-ir", "synthesize",
                                        digest_of(IrLayer::elaborated), std::move(synthesis_body)));
    record(built.layers.back());

    // ---- relation ---------------------------------------------------------
    // A use site is the honest relation evidence this engine has: one instance
    // pin consuming one net at one bit. Nothing is inferred beyond that.
    nlohmann::json relation_body = MakeBody(IrLayer::relation);
    nlohmann::json edges = nlohmann::json::array();
    std::set<std::string> edge_ids;
    const auto usesites = graph.find("usesites");
    // The derived arrays depend only on the graph's connectivity, so they are identified
    // by a digest over exactly the three arrays they are built from. Hashing them costs a
    // fraction of rebuilding 20,000 objects, and on an edit that does not touch
    // connectivity (a port width, a direction, a name) nothing has to be rebuilt at all.
    const std::string connectivity = ConnectivityDigest(graph);
    const bool reuse = input.relation_cache != nullptr &&
                       !input.relation_cache->connectivity_digest.empty() &&
                       input.relation_cache->connectivity_digest == connectivity &&
                       input.relation_cache->edges.is_array() &&
                       input.relation_cache->connections.is_array() &&
                       input.relation_cache->relations.is_array();
    if (input.relation_cache != nullptr) input.relation_cache->reused = reuse;
    if (reuse) {
        // The digest matched: every derived array is already in hand.
        edges = input.relation_cache->edges;
    } else if (usesites != graph.end()) {
        if (!usesites->is_array()) return Fail(error, "the graph 'usesites' field must be an array");
        for (const auto& site : *usesites) {
            if (!site.is_object()) continue;
            const std::string id = site.value("id", std::string{});
            const std::string owner = site.value("owner", std::string{});
            const std::string net = site.value("net", std::string{});
            if (id.empty() || owner.empty() || net.empty() || !site.contains("bit")) continue;
            if (!edge_ids.insert(id).second) continue;
            nlohmann::json edge = nlohmann::json::object();
            edge["id"] = id;
            edge["from"] = owner;
            edge["to"] = net;
            edge["pin"] = site.value("pin", std::string{});
            // Preserve the graph bit value, including its negative constant
            // encoding; repeated values remain distinct by bit index.
            edge["bit"] = site.at("bit");
            if (site.at("bit").is_number_integer()) {
                const auto bit = site.at("bit").get<std::int64_t>();
                if (bit >= -4 && bit <= -1) {
                    edge["bit_kind"] = "constant";
                    edge["constant_value"] = std::string(1, "01xz"[-bit - 1]);
                } else edge["bit_kind"] = "signal";
            } else edge["bit_kind"] = "unknown";
            edge["bit_index"] = site.value("bit_index", nlohmann::json(nullptr));
            edge["declared_index"] = site.value("declared_index", nlohmann::json(nullptr));
            edge["connection"] = site.value("connection", std::string{});
            edge["definition"] = site.value("parent", std::string{});
            edge["direction"] = site.value("direction", std::string{});
            edge["evidence"] = "graph-connectivity";
            edges.push_back(std::move(edge));
        }
    }
    relation_body["edges"] = std::move(edges);
    if (reuse) {
        relation_body["relations"] = input.relation_cache->relations;
        relation_body["connections"] = input.relation_cache->connections;
    } else {
        relation_body["relations"] = graph.value("relations", nlohmann::json::array());
        relation_body["connections"] = graph.value("connections", nlohmann::json::array());
    }
    // These are before/after name inventories captured around a pass, not
    // pass-internal provenance events. They describe only the frozen baseline;
    // any draft edit requires the caller to treat them as historical evidence.
    const auto elaboration = semantic_ir.find("elaboration");
    if (elaboration != semantic_ir.end() && elaboration->is_object()) {
        const auto observed = elaboration->find("executed_passes");
        if (observed != elaboration->end()) {
            if (!observed->is_array()) return Fail(error, "pass observations must be an array");
            relation_body["pass_observations"] = {
                {"schema", "sigflow.ir/pass-observations/1"},
                {"snapshot_id", input.snapshot_id}, {"config_digest", input.config_digest},
                {"scope", "frozen-baseline"},
                {"status", input.operations.is_array() && !input.operations.empty() ? "stale" : "current"},
                {"evidence", "before-after-name-inventory"}, {"precise", false},
                {"source_write_authorized", false}, {"passes", *observed}};
        }
        const auto events = elaboration->find("transformation_events");
        if (events != elaboration->end()) {
            if (!events->is_object() ||
                events->value("schema", std::string{}) != "sigflow.ir/transformation-events/1" ||
                !events->contains("events") || !events->at("events").is_array())
                return Fail(error, "transformation event envelope is malformed");
            nlohmann::json recorded = *events;
            recorded["snapshot_id"] = input.snapshot_id;
            recorded["config_digest"] = input.config_digest;
            recorded["status"] = input.operations.is_array() && !input.operations.empty() ? "stale" : "current";
            recorded["coverage"] = "partial-opt-expr-helper";
            recorded["source_write_authorized"] = false;
            relation_body["transformation_events"] = std::move(recorded);
        }
    }
    if (input.relation_cache != nullptr) {
        if (!reuse) {
            // Remember what this publish derived, keyed by the connectivity it came from.
            input.relation_cache->connectivity_digest = connectivity;
        }
        input.relation_cache->edges = relation_body["edges"];
        input.relation_cache->relations = relation_body["relations"];
        input.relation_cache->connections = relation_body["connections"];
    }
    // The relation layer cannot be carried across an edit even when its edges did not move:
    // its parent is the synthesis layer, whose digest changes with any graph change, so the
    // chain would break. What saves the work instead is reusing the derived arrays
    // (RelationCache), which skips the derivation and leaves only the encoding.
    built.layers.push_back(MakeEnvelope(IrLayer::relation, "engine/relation-graph", "relate",
                                        digest_of(IrLayer::synthesis), std::move(relation_body)));
    record(built.layers.back());

    // ---- edit -------------------------------------------------------------
    // The edit layer records the *effect* of each operation, not the request:
    // the request lives in the session document, which is what replay reads. The
    // intent is deliberately excluded because it is re-normalised on replay, so
    // keeping it here would make the same logical state digest differently on a
    // reopen. Effects are a function of the pre-edit graph and therefore stable.
    nlohmann::json edit_body = MakeBody(IrLayer::edit);
    nlohmann::json operations = nlohmann::json::array();
    std::set<std::string> operation_ids;
    if (!input.operations.is_null()) {
        if (!input.operations.is_array()) return Fail(error, "the edit history must be an array");
        for (const auto& operation : input.operations) {
            if (!operation.is_object()) continue;
            std::string id = operation.value("op_id", std::string{});
            if (id.empty()) id = operation.value("id", std::string{});
            if (id.empty()) continue;
            if (!operation_ids.insert(id).second) continue;
            nlohmann::json entry = nlohmann::json::object();
            entry["id"] = id;
            entry["kind"] = operation.value("intent", nlohmann::json::object())
                                .value("kind", operation.value("kind", std::string{}));
            entry["revision"] = operation.value("revision", std::uint64_t{0});
            entry["composite"] = operation.value("composite", std::string{});
            entry["effect"] = operation.value("effect", nlohmann::json::object());
            entry["inverse"] = operation.value("inverse", nlohmann::json::object());
            operations.push_back(std::move(entry));
        }
    }
    edit_body["ops"] = std::move(operations);
    built.layers.push_back(MakeEnvelope(IrLayer::edit, "engine/edit-ir", "edit",
                                        digest_of(IrLayer::elaborated), std::move(edit_body)));
    record(built.layers.back());

    // ---- view
    nlohmann::json view_body = MakeBody(IrLayer::view_layout);
    nlohmann::json nodes = nlohmann::json::array();
    std::set<std::string> node_ids;
    // `preserved`/`placed` are per-run placement diagnostics, not geometry.
    // Keeping them in the authoritative layout would make the same positions
    // digest differently on the next open, because the second pass re-places
    // nothing.
    nlohmann::json stored_layout = layout;
    if (stored_layout.is_object()) {
        stored_layout.erase("preserved");
        stored_layout.erase("placed");
    }
    const auto layout_defs = stored_layout.find("defs");
    if (layout_defs != stored_layout.end() && layout_defs->is_object()) {
        for (auto definition = layout_defs->begin(); definition != layout_defs->end();
             ++definition) {
            if (!definition.value().is_object()) continue;
            const auto layout_nodes = definition.value().find("nodes");
            if (layout_nodes == definition.value().end() || !layout_nodes->is_object()) continue;
            for (auto node = layout_nodes->begin(); node != layout_nodes->end(); ++node) {
                const std::string id = definition.key() + "/" + node.key();
                if (!node_ids.insert(id).second) continue;
                nlohmann::json entry = nlohmann::json::object();
                entry["id"] = id;
                entry["name"] = node.key();
                entry["kind"] = "layout_node";
                entry["definition"] = definition.key();
                nodes.push_back(std::move(entry));
            }
        }
    }
    view_body["nodes"] = std::move(nodes);
    view_body["layout"] = std::move(stored_layout);
    built.layers.push_back(MakeEnvelope(IrLayer::view_layout, "engine/view-layout-ir", "layout",
                                        digest_of(IrLayer::synthesis), std::move(view_body)));
    record(built.layers.back());

    std::string bundle_error;
    if (!ValidateBundle(built, &bundle_error, &layer_digests)) {
        return Fail(error, "the session bundle is not valid: " + bundle_error);
    }
    *bundle = std::move(built);
    if (error) error->clear();
    return true;
}

bool PublishSessionState(const SessionIrInput& input, const std::string& parent_revision_id,
                         const std::string& op, SessionIrState* state, std::string* error,
                         LayeredIrBundle* built) {
    return Publish(input, parent_revision_id, op, state, error, built);
}

bool LoadSessionState(const std::string& work_directory, const std::string& revision_id,
                      LayeredIrBundle* bundle, IrRevision* revision, std::string* error) {
    if (work_directory.empty()) return Fail(error, "session has no work directory");
    if (revision_id.empty()) return Fail(error, "no revision id was given");
    FileBlobSink sink(SessionRevisionDirectory(work_directory));
    IrRevisionStore store(&sink);
    return store.Load(revision_id, bundle, revision, error);
}

namespace {

// The layer blob references a stored revision names, or an empty set for a revision this
// build cannot parse (an inline older form carries its bodies, so it references nothing).
std::vector<std::string> BlobRefsOf(const nlohmann::json& document) {
    std::vector<std::string> refs;
    const auto bundle = document.find("bundle");
    if (bundle == document.end() || !bundle->is_object()) return refs;
    const auto layers = bundle->find("layers");
    if (layers == bundle->end() || !layers->is_array()) return refs;
    for (const auto& entry : *layers) {
        if (!entry.is_object()) continue;
        const std::string ref = entry.value("ref", std::string{});
        if (ref.size() == 64) refs.push_back(ref);
    }
    return refs;
}

bool ReadJsonFile(const std::filesystem::path& path, nlohmann::json* value) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return false;
    std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (text.empty()) return false;
    try {
        *value = nlohmann::json::parse(text);
    } catch (const std::exception&) {
        return false;
    }
    return true;
}

}  // namespace

bool PlanPrune(const std::string& work_directory, int keep, bool include_orphans,
                PrunePlan* plan, std::string* error) {
    if (plan == nullptr) return Fail(error, "no plan was given");
    if (work_directory.empty()) return Fail(error, "session has no work directory");
    if (keep < 1) return Fail(error, "keep must be at least 1");
    const std::filesystem::path engine = std::filesystem::path(work_directory) / "cpp-engine";
    const std::filesystem::path revisions = engine / "ir-revisions";

    nlohmann::json current;
    if (!ReadJsonFile(engine / "CURRENT.json", &current)) {
        return Fail(error, "the work directory has no current revision");
    }
    PrunePlan result;
    result.keep = keep;
    result.head = current.value("ir_revision_id", std::string{});
    if (result.head.empty()) return Fail(error, "CURRENT.json names no IR revision");

    // Walk the chain from the head through its parents.
    std::vector<std::string> chain;
    std::string cursor = result.head;
    while (!cursor.empty()) {
        const std::filesystem::path path = revisions / (cursor + ".json");
        nlohmann::json document;
        if (!ReadJsonFile(path, &document)) {
            if (chain.empty()) return Fail(error, "the current revision is missing from the store");
            break;  // a chain that stops early is fine: keep what is there
        }
        chain.push_back(cursor);
        cursor = document.value("parent_revision_id", std::string{});
        if (cursor.size() != 64) cursor.clear();
    }

    for (std::size_t index = 0; index < chain.size(); ++index) {
        if (static_cast<int>(index) < keep) result.kept.push_back(chain[index]);
    }
    // Revisions the chain does not name are an abandoned line of history: they are reported
    // so the caller can see what they cost, and they join the removal list only when asked.
    {
        const std::set<std::string> on_chain(chain.begin(), chain.end());
        std::error_code ignored_entries;
        for (const auto& entry : std::filesystem::directory_iterator(revisions, ignored_entries)) {
            if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
            const std::string id = entry.path().stem().string();
            if (id.size() != 64 || on_chain.count(id) != 0) continue;
            nlohmann::json document;
            if (!ReadJsonFile(entry.path(), &document)) continue;
            if (document.value("schema", std::string{}) != kRevisionBlobSchema) continue;
            PruneEntry orphan;
            orphan.revision = id;
            orphan.bytes = entry.file_size(ignored_entries);
            result.orphan_bytes += orphan.bytes;
            result.orphans.push_back(std::move(orphan));
        }
    }
    // Nothing to remove from the chain -- but orphans may still be there, and when the
    // caller asked for them they are the whole point of the call.
    if (static_cast<int>(chain.size()) <= keep && !(include_orphans && !result.orphans.empty())) {
        *plan = std::move(result);
        if (error) error->clear();
        return true;
    }

    // Everything still stored that is not going away keeps its blobs alive.
    std::set<std::string> live_blobs;
    std::set<std::string> doomed_blobs;
    std::set<std::string> doomed(chain.begin() + keep, chain.end());
    if (include_orphans) {
        for (const auto& orphan : result.orphans) doomed.insert(orphan.revision);
    }
    std::error_code ignored;
    for (const auto& entry : std::filesystem::directory_iterator(revisions, ignored)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
        const std::string id = entry.path().stem().string();
        if (id.size() != 64) continue;
        nlohmann::json document;
        if (!ReadJsonFile(entry.path(), &document)) continue;
        const auto refs = BlobRefsOf(document);
        for (const auto& ref : refs) {
            if (doomed.count(id) != 0) doomed_blobs.insert(ref);
            else live_blobs.insert(ref);
        }
    }
    for (const auto& id : doomed) {
        const std::filesystem::path path = revisions / (id + ".json");
        PruneEntry entry_record;
        entry_record.revision = id;
        entry_record.bytes = std::filesystem::file_size(path, ignored);
        result.revision_bytes += entry_record.bytes;
        result.remove.push_back(std::move(entry_record));
    }
    // Graph blocks: a revision names its blocks inside the synthesis layer's manifest, so
    // the synthesis blob of every revision that stays has to be read to know which blocks are
    // still in use. Its size is the payload and the cells, not the graph.
    std::set<std::string> live_blocks;
    for (const auto& entry : std::filesystem::directory_iterator(revisions, ignored)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
        const std::string id = entry.path().stem().string();
        if (id.size() != 64 || doomed.count(id) != 0) continue;
        nlohmann::json document;
        if (!ReadJsonFile(entry.path(), &document)) continue;
        if (document.value("schema", std::string{}) != kRevisionBlobSchema) continue;
        const auto bundle = document.find("bundle");
        if (bundle == document.end() || !bundle->is_object()) continue;
        const auto layers = bundle->find("layers");
        if (layers == bundle->end() || !layers->is_array()) continue;
        for (const auto& layer : *layers) {
            if (!layer.is_object() || layer.value("layer", std::string{}) != "synthesis") continue;
            const std::string ref = layer.value("ref", std::string{});
            if (ref.size() != 64) continue;
            nlohmann::json envelope;
            if (!ReadJsonFile(revisions / (ref + ".json"), &envelope)) continue;
            const auto body = envelope.find("body");
            if (body == envelope.end() || !body->is_object()) continue;
            const auto manifest = body->find("graph_ref");
            if (manifest == body->end() || !manifest->is_object()) continue;
            for (const auto& block : manifest->value("blocks", nlohmann::json::array())) {
                if (!block.is_object()) continue;
                const std::string block_ref = block.value("ref", std::string{});
                if (block_ref.size() == 64) live_blocks.insert(block_ref);
            }
        }
    }
    for (const auto& entry : std::filesystem::directory_iterator(revisions, ignored)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
        const std::string id = entry.path().stem().string();
        if (id.size() != 64 || live_blocks.count(id) != 0) continue;
        nlohmann::json document;
        if (!ReadJsonFile(entry.path(), &document)) continue;
        if (document.value("schema", std::string{}) != kGraphBlockSchema) continue;
        result.blocks.push_back(id);
        result.block_bytes += std::filesystem::file_size(entry.path(), ignored);
    }
    for (const auto& ref : doomed_blobs) {
        if (live_blobs.count(ref) != 0) continue;
        result.blobs.push_back(ref);
        result.blob_bytes += std::filesystem::file_size(revisions / (ref + ".json"), ignored);
    }
    *plan = std::move(result);
    if (error) error->clear();
    return true;
}

bool ApplyPrune(const std::string& work_directory, const PrunePlan& plan, std::string* error) {
    if (work_directory.empty()) return Fail(error, "session has no work directory");
    const std::filesystem::path revisions =
        std::filesystem::path(work_directory) / "cpp-engine" / "ir-revisions";
    const std::filesystem::path backups = revisions / ".backups";
    std::error_code ignored;
    for (const auto& entry : plan.remove) {
        std::filesystem::remove(revisions / (entry.revision + ".json"), ignored);
        std::filesystem::remove(backups / (entry.revision + ".json"), ignored);
        if (std::filesystem::exists(revisions / (entry.revision + ".json")))
            return Fail(error, "cannot remove revision " + entry.revision);
    }
    for (const auto& block : plan.blocks) {
        std::filesystem::remove(revisions / (block + ".json"), ignored);
        std::filesystem::remove(backups / (block + ".json"), ignored);
        if (std::filesystem::exists(revisions / (block + ".json")))
            return Fail(error, "cannot remove graph block " + block);
    }
    for (const auto& blob : plan.blobs) {
        std::filesystem::remove(revisions / (blob + ".json"), ignored);
        std::filesystem::remove(backups / (blob + ".json"), ignored);
        if (std::filesystem::exists(revisions / (blob + ".json")))
            return Fail(error, "cannot remove layer blob " + blob);
    }
    if (error) error->clear();
    return true;
}

bool LoadSessionRevisionSummary(const std::string& work_directory, const std::string& revision_id,
                                IrRevision* revision, std::string* error) {
    if (work_directory.empty()) return Fail(error, "session has no work directory");
    if (revision_id.empty()) return Fail(error, "no revision id was given");
    FileBlobSink sink(SessionRevisionDirectory(work_directory));
    IrRevisionStore store(&sink);
    return store.LoadSummary(revision_id, revision, error);
}

std::string ConnectivityDigest(const nlohmann::json& graph) {
    const auto part_of = [&graph](const char* field) {
        const auto found = graph.find(field);
        return found != graph.end() && found->is_array() ? Sha256Hex(found->dump()) : std::string{};
    };
    return Sha256Hex(part_of("usesites") + part_of("connections") + part_of("relations"));
}

bool LoadSessionRevisionLayer(const std::string& work_directory, const std::string& revision_id,
                              IrLayer layer, nlohmann::json* body, std::string* error) {
    if (work_directory.empty()) return Fail(error, "session has no work directory");
    if (revision_id.empty()) return Fail(error, "no revision id was given");
    FileBlobSink sink(SessionRevisionDirectory(work_directory));
    // Only that one layer's blob is read: loading the whole revision to take a single
    // layer back out cost 2.4 s on a real design and made every reopen three times slower.
    nlohmann::json manifest;
    if (!sink.Get(revision_id, &manifest, error)) return false;
    const std::string name = LayerName(layer);
    const auto bundle = manifest.find("bundle");
    if (bundle == manifest.end() || !bundle->is_object()) {
        return Fail(error, "the revision carries no layer list");
    }
    const auto layers = bundle->find("layers");
    if (layers == bundle->end() || !layers->is_array()) {
        return Fail(error, "the revision carries no layer list");
    }
    const std::string wanted = LayerName(layer);
    for (const auto& entry : *layers) {
        if (!entry.is_object() || entry.value("layer", std::string{}) != wanted) continue;
        const std::string ref = entry.value("ref", std::string{});
        const std::string digest = entry.value("digest", std::string{});
        if (ref.size() != 64 || digest.size() != 64) {
            return Fail(error, "the revision's layer entry is incomplete");
        }
        nlohmann::json envelope;
        if (!sink.Get(ref, &envelope, error)) return false;
        if (EnvelopeDigestFromJson(envelope) != digest) {
            return Fail(error, "layer '" + name + "' does not encode to its recorded digest");
        }
        if (body != nullptr) *body = envelope.value("body", nlohmann::json::object());
        if (error) error->clear();
        return true;
    }
    return Fail(error, "the revision does not carry layer '" + name + "'");
    if (error) error->clear();
    return true;
}

bool SessionRevisionExists(const std::string& work_directory, const std::string& revision_id) {
    if (work_directory.empty() || revision_id.empty()) return false;
    FileBlobSink sink(SessionRevisionDirectory(work_directory));
    return sink.Has(revision_id);
}

GraphUseSiteResult ResolveGraphUseSites(const std::string& work_directory,
                                        const GraphUseSiteQuery& query) {
    GraphUseSiteResult result;
    if (query.revision_id.empty() || query.snapshot_id.empty() || query.config_digest.empty() ||
        query.definition_id.empty() || (query.net_id.empty() && query.connection_id.empty()) ||
        query.bit_index < -1) {
        result.reason = "revision, snapshot, configuration, definition and an object selector are required";
        return result;
    }
    LayeredIrBundle bundle;
    IrRevision revision;
    if (!LoadSessionState(work_directory, query.revision_id, &bundle, &revision, &result.reason)) {
        result.status = "stale";
        return result;
    }
    if (revision.snapshot_id != query.snapshot_id || revision.config_digest != query.config_digest) {
        result.status = "stale";
        result.reason = "the query belongs to another snapshot or configuration";
        return result;
    }
    const LayerEnvelope* relation = bundle.Find(IrLayer::relation);
    if (!relation || !relation->body.contains("edges") || !relation->body.at("edges").is_array()) {
        result.status = "error";
        result.reason = "the relation layer has no edge array";
        return result;
    }
    std::vector<nlohmann::json> matches;
    for (const auto& edge : relation->body.at("edges")) {
        if (!edge.is_object() || edge.value("evidence", std::string{}) != "graph-connectivity" ||
            edge.value("definition", std::string{}) != query.definition_id ||
            (!query.net_id.empty() && edge.value("to", std::string{}) != query.net_id) ||
            (!query.connection_id.empty() && edge.value("connection", std::string{}) != query.connection_id))
            continue;
        if (query.bit_index >= 0) {
            const auto index = edge.find("bit_index");
            if (index == edge.end() || !index->is_number_integer() ||
                index->get<std::int64_t>() != query.bit_index) continue;
        }
        matches.push_back(edge);
    }
    std::sort(matches.begin(), matches.end(), [](const nlohmann::json& left, const nlohmann::json& right) {
        return left.value("id", std::string{}) < right.value("id", std::string{});
    });
    for (auto& match : matches) result.candidates.push_back(std::move(match));
    result.status = matches.empty() ? "unknown" : matches.size() == 1 ? "unique" : "multiple";
    result.reason = matches.empty() ? "no matching recorded graph connectivity" :
                                     "graph connectivity only; RTL source mapping is not established";
    return result;
}

bool IssueSessionReference(const std::string& work_directory, const std::string& revision_id,
                           const std::string& kind, const std::string& stable_id,
                           const std::string& definition_id, const std::string& old_value_digest,
                           ObjectRef* ref, std::string* error) {
    if (!ref) return Fail(error, "no reference output");
    IrRevision revision;
    if (!LoadSessionState(work_directory, revision_id, nullptr, &revision, error)) return false;

    IrLayer layer = IrLayer::source;
    if (!RevisionContainsObject(revision, stable_id, &layer)) {
        return Fail(error, "the object is not present in the current revision");
    }
    ObjectRef built;
    built.snapshot_id = revision.snapshot_id;
    built.config_digest = revision.config_digest;
    built.kind = kind;
    built.stable_id = stable_id;
    built.definition_id = definition_id;
    built.specialization_absent_reason = "definition-scope edit";
    built.revision = revision.sequence;
    built.expected_old_value_digest = old_value_digest;
    std::string ref_error;
    if (!ValidateObjectRef(built, &ref_error)) return Fail(error, ref_error);
    if (!ValidatePersistedRef(built, revision, revision.config_digest, &ref_error)) {
        return Fail(error, ref_error);
    }
    *ref = built;
    if (error) error->clear();
    return true;
}

bool ValidateSessionReference(const std::string& work_directory, const std::string& revision_id,
                              const ObjectRef& ref, std::string* error) {
    IrRevision revision;
    if (!LoadSessionState(work_directory, revision_id, nullptr, &revision, error)) return false;
    return ValidatePersistedRef(ref, revision, revision.config_digest, error);
}

ComponentBinding BindGraphComponents(const nlohmann::json& graph) {
    ComponentBinding binding;
    constexpr const char* kLibraryId = "derived:netlist";
    constexpr const char* kLibraryVersion = "1";

    struct GraphObject {
        std::string id;
        std::string name;
        std::string parent;
        std::string type;
    };
    std::vector<GraphObject> objects;
    const auto collect = [&](const nlohmann::json& table, const char* type_key) {
        if (!table.is_array()) return;
        for (const auto& item : table) {
            if (!item.is_object()) continue;
            GraphObject object;
            object.id = item.value("id", std::string{});
            if (object.id.empty()) continue;
            object.name = item.value("name", std::string{});
            if (object.name.empty()) object.name = object.id;
            object.parent = item.value("parent", std::string{});
            object.type = item.value(type_key, std::string{});
            objects.push_back(std::move(object));
        }
    };
    collect(graph.value("instances", nlohmann::json::array()), "module_ref");
    collect(graph.value("cells", nlohmann::json::array()), "type");

    std::map<std::string, std::vector<const nlohmann::json*>> pins_by_owner;
    const auto connections = graph.find("connections");
    if (connections != graph.end() && connections->is_array()) {
        for (const auto& connection : *connections) {
            if (!connection.is_object()) continue;
            pins_by_owner[connection.value("owner", std::string{})].push_back(&connection);
        }
    }

    // Ports are whatever the netlist actually connects; no role is invented.
    const auto port_of = [](const nlohmann::json& connection) {
        PortDecl port;
        port.name = connection.value("pin", std::string{});
        // A pin with no recorded direction is left unknown rather than guessed.
        port.direction = PortDirection::unknown;
        const std::string direction = connection.value("direction", std::string{});
        if (direction == "input") port.direction = PortDirection::input;
        else if (direction == "output") port.direction = PortDirection::output;
        else if (direction == "inout") port.direction = PortDirection::inout;
        port.role = PortRole::data;
        port.type.klass = TypeClass::bit_vector;
        // A missing or unresolved range is not evidence of a one-bit pin.
        port.type.width = 0;
        port.type.is_four_state = true;
        if (connection.contains("bit_range") && connection.at("bit_range").is_object()) {
            const auto width = connection.at("bit_range").value("width", std::size_t{0});
            if (width > 0 && width <= std::numeric_limits<std::uint32_t>::max())
                port.type.width = static_cast<std::uint32_t>(width);
        }
        port.required = false;
        return port;
    };

    std::map<std::string, ComponentDefinition> by_type;
    std::set<std::string> incompatible_objects;
    for (const auto& object : objects) {
        if (object.type.empty()) {
            binding.unbound_object_ids.push_back(object.id);
            continue;
        }
        auto& definition = by_type[object.type];
        if (definition.id.empty()) {
            definition.library_id = kLibraryId;
            definition.library_version = kLibraryVersion;
            definition.name = object.type;
            definition.version = "1.0.0";
            definition.capabilities = {ComponentCapability::semantics};
        }
        const auto pins = pins_by_owner.find(object.id);
        if (pins == pins_by_owner.end()) continue;
        // Apply each object's observed interface as one unit. A conflicting
        // specialisation must not partially mutate the shared definition.
        auto candidate_ports = definition.ports;
        bool compatible = true;
        for (const nlohmann::json* connection : pins->second) {
            PortDecl port = port_of(*connection);
            if (port.name.empty()) continue;
            // A pin whose direction the netlist did not record is left
            // undeclared: claiming a direction would be an invention.
            if (port.direction == PortDirection::unknown || port.type.width == 0) continue;
            const auto known = std::find_if(
                candidate_ports.begin(), candidate_ports.end(),
                [&](const PortDecl& existing) { return existing.name == port.name; });
            if (known == candidate_ports.end()) candidate_ports.push_back(std::move(port));
            else if (known->direction != port.direction || known->type.width != port.type.width)
                compatible = false;
        }
        if (compatible) definition.ports = std::move(candidate_ports);
        else incompatible_objects.insert(object.id);
    }

    if (by_type.empty()) {
        binding.ok = true;
        binding.library = {{"id", kLibraryId}, {"version", kLibraryVersion}, {"definitions", 0}};
        return binding;
    }

    std::vector<ComponentDefinition> definitions;
    definitions.reserve(by_type.size());
    for (auto& entry : by_type) {
        entry.second.id =
            ComponentDefinitionId(entry.second.library_id, entry.second.name, entry.second.version);
        entry.second.semantic_digest = ComponentSemanticDigest(entry.second);
        definitions.push_back(entry.second);
    }

    LockedLibrary locked;
    std::string error;
    if (!LockLibrary(kLibraryId, kLibraryVersion, definitions, &locked, &error)) {
        binding.error = "cannot lock the derived component library: " + error;
        return binding;
    }

    nlohmann::json definition_ids = nlohmann::json::array();
    for (const auto& definition : locked.definitions) definition_ids.push_back(definition.id);

    nlohmann::json instances = nlohmann::json::array();
    for (const auto& object : objects) {
        if (object.type.empty()) continue;
        if (incompatible_objects.count(object.id)) {
            binding.unbound_object_ids.push_back(object.id);
            continue;
        }
        const auto definition = by_type.find(object.type);
        if (definition == by_type.end()) continue;
        ComponentInstance instance;
        instance.definition_id = definition->second.id;
        instance.library_id = locked.library_id;
        instance.library_version = locked.library_version;
        instance.instance_path.segments = {object.parent, object.name};
        instance.id = ComponentInstanceId(instance.definition_id, instance.instance_path);
        const auto pins = pins_by_owner.find(object.id);
        if (pins != pins_by_owner.end()) {
            for (const nlohmann::json* connection : pins->second) {
                const std::string pin = connection->value("pin", std::string{});
                if (pin.empty()) continue;
                const bool declared = std::any_of(
                    definition->second.ports.begin(), definition->second.ports.end(),
                    [&](const PortDecl& port) { return port.name == pin; });
                if (!declared) continue;
                std::string nets;
                for (const auto& net : connection->value("net_ids", nlohmann::json::array())) {
                    if (!nets.empty()) nets.push_back(',');
                    nets += net.is_string() ? net.get<std::string>() : net.dump();
                }
                instance.port_bindings.push_back({pin, nets});
            }
        }
        if (!ValidateComponentInstance(instance, locked, &error)) {
            binding.error = "component instance for '" + object.id + "' is invalid: " + error;
            return binding;
        }
        nlohmann::json record = nlohmann::json::object();
        record["id"] = instance.id;
        record["definition_id"] = instance.definition_id;
        record["object_id"] = object.id;
        record["path"] = instance.instance_path.ToString();
        record["type"] = object.type;
        instances.push_back(std::move(record));
    }

    binding.library_id = locked.library_id;
    binding.library_version = locked.library_version;
    binding.library_digest = locked.library_digest;
    binding.definition_count = locked.definitions.size();
    binding.instance_count = instances.size();
    binding.library = {{"id", locked.library_id},
                       {"version", locked.library_version},
                       {"digest", locked.library_digest},
                       {"definitions", std::move(definition_ids)},
                       {"provenance", "derived from the synthesis netlist; semantics capability only"}};
    binding.instances = std::move(instances);
    binding.locked = std::move(locked);
    binding.ok = true;
    return binding;
}

}  // namespace sigflow::graph_edit::u2

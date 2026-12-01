#pragma once

// The session adapter: the one place where the layered IR meets the live
// graph-edit session.
//
// Before this module existed the U2 layers were only exercised by their own
// tests. They are now the authoritative store of a session's six layers:
//
//   * PublishSessionState is the only writer. Open, Apply, Undo, Redo, Discard
//     and MoveNode all go through it, so there is exactly one owner of the
//     layered IR and no parallel writer.
//   * The session document keeps the replay inputs (edit intents, redo stack,
//     layout hints) and the revision id it points at; it never carries a second
//     copy of the layers.
//   * Reopen loads the revision by id and revalidates its digests. A missing or
//     damaged revision is reported, never silently replaced.
//   * References issued to a caller are bound to that revision's sequence,
//     snapshot and configuration digest, and are revalidated against the stored
//     revision when they are used.
//
// The session adopts the engine's existing object ids (they are content derived
// from definition and instance names, not byte offsets), so the GUI, the CLI and
// the transaction layer address the same objects the IR does.

#include <cstdint>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

#include "graph_edit/identity.h"
#include "graph_edit/u2_component.h"
#include "graph_edit/u2_layers.h"
#include "graph_edit/u2_store.h"

namespace sigflow::graph_edit::u2 {

// <work>/cpp-engine/ir-revisions
std::string SessionRevisionDirectory(const std::string& work_directory);

struct SessionIrState {
    std::string revision_id;
    std::uint64_t sequence = 0;
    // Schema tag of the published revision, so the next publish can tell whether
    // its parent needs a schema migration without loading it.
    std::string schema;
    std::string parent_revision_id;
    std::string snapshot_id;
    std::string config_digest;
    std::string semantic_digest;
    std::string layout_digest;
};

// Everything one published state is derived from. `graph` is the current draft
// graph, not the frozen baseline, so an object removed by an edit disappears
// from the revision and can no longer be referenced.
// The behavioural model of a session's frozen artifacts.
//
// It depends only on the source IR, the semantic IR and the netlist, and none of
// those change while a session lives: an edit rewrites the graph, not the frontend
// output. Importing it costs a few hundred milliseconds on a real design, so a
// caller that publishes repeatedly (open, then every edit) can keep the result here
// and hand it back on the next publish.
struct BehaviorCache {
    std::string snapshot_id;
    std::string config_digest;
    nlohmann::json behavior = nlohmann::json(nullptr);
};

// The relation layer derives one edge per graph use site: about 20,000 objects and
// 11 MB on a real design, built from scratch on every publish. An edit that only changes
// something about a port (its width, direction, name) leaves every edge identical, so the
// derived arrays are kept together with a digest of the connectivity they came from, and
// reused when that digest still matches.
struct RelationCache {
    std::string connectivity_digest;
    nlohmann::json edges = nlohmann::json(nullptr);
    nlohmann::json relations = nlohmann::json(nullptr);
    nlohmann::json connections = nlohmann::json(nullptr);
    // What the last publish actually built, so the caller can report the reuse.
    bool reused = false;
};

// The two layers a session may hand back on its next publish. Both are functions of the
// frozen snapshot and the configuration alone, so a session -- bound to one of each -- can
// keep them across publishes instead of assembling 17 MB again. The library digest travels
// with them: a component-library change invalidates them.
struct ReusableLayers {
    bool known = false;
    std::string library_digest;
    LayerEnvelope source;
    LayerEnvelope elaborated;
};

// What the last publish already produced for each of the graph's blocks.
//
// A publish re-derives the whole graph, but an edit usually moves one array: a port-width
// edit changes one element of `ports` and nothing else. Splitting the graph costs 54 ms of
// walking plus 147 ms of dumping and hashing 10.3 MB; comparing each block's *value* against
// the previous publish costs nothing like that, and is exact -- no block is reused unless it
// is equal, so a stale block cannot be written.
struct GraphBlockCache {
    bool known = false;
    std::map<std::string, nlohmann::json> values;
    std::map<std::string, std::string> texts;
    std::map<std::string, std::string> digests;
};

struct SessionIrInput {
    std::string work_directory;
    std::string snapshot_id;
    std::string config_digest;
    std::string language;
    nlohmann::json source_ir = nlohmann::json::object();
    nlohmann::json semantic_ir = nlohmann::json::object();
    nlohmann::json netlist = nlohmann::json::object();
    nlohmann::json graph = nlohmann::json::object();
    // The same graph, by reference. A caller that already holds the document (the
    // engine holds the draft's graph) publishes it without copying it first: on a
    // real design this is the largest single value in the bundle, and it used to be
    // copied twice before it was written.
    const nlohmann::json* graph_ref = nullptr;
    // Optional: the blocks of the previous publish. Blocks whose value is unchanged reuse
    // their text and digest instead of being dumped and hashed again. Refilled in place.
    GraphBlockCache* block_cache = nullptr;
    // Optional: reused relation payloads and the digest to compare against.
    RelationCache* relation_cache = nullptr;
    // The other large inputs, borrowed the same way. A session already owns the frozen
    // source IR, the semantic IR, the layout and the parsed netlist; copying them and
    // re-parsing the netlist text on every publish costs about 60 ms on a real design,
    // and every open and every edit pays it. When a `*_ref` is set the member above it
    // is ignored.
    const nlohmann::json* source_ir_ref = nullptr;
    const nlohmann::json* semantic_ir_ref = nullptr;
    const nlohmann::json* layout_ref = nullptr;
    const nlohmann::json* netlist_ref = nullptr;
    nlohmann::json operations = nlohmann::json::array();
    nlohmann::json layout = nlohmann::json::object();
    // Validated author-library instances, locked to the same session revision.
    nlohmann::json authored_library = nullptr;
    nlohmann::json authored_instances = nlohmann::json::array();
    // Recorded inside the revision when the state is a rebuild rather than a
    // plain successor, so a recovered revision cannot be confused with the one
    // it replaces.
    nlohmann::json migration = nullptr;
    // Set when the caller already loaded and validated the parent revision (the
    // reopen path does, to check its snapshot and configuration). The store then
    // reuses the sequence and schema instead of parsing the parent again.
    bool parent_known = false;
    std::uint64_t parent_sequence = 0;
    std::string parent_schema;
    // Optional: carry these two layers forward instead of assembling them again. They are
    // pure functions of (snapshot_id, config_digest), so a caller that has verified both are
    // unchanged may hand over the envelopes it published last time. The builder only checks
    // that each envelope belongs to the layer it is used for and carries a known schema; the
    // snapshot/configuration guard is the caller's, because only it knows what changed.
    // Taken by non-const pointer because the builder *moves* the envelope into the bundle:
    // copying a layer costs its body and its cached text (about 34 MB for the two), which
    // is more than the dump the carry is meant to save.
    LayerEnvelope* reusable_source = nullptr;
    LayerEnvelope* reusable_elaborated = nullptr;
    // Optional: reuse (and refill) the behavioural model when both the snapshot and
    // the configuration are the same as when it was built.
    BehaviorCache* behavior_cache = nullptr;
};

bool BuildSessionBundle(const SessionIrInput& input, LayeredIrBundle* bundle, std::string* error);

// Commits one immutable revision. `parent_revision_id` must be the revision the
// caller considers current ("" for the first one); it is never inferred from
// whatever happens to be newest in the store.
bool PublishSessionState(const SessionIrInput& input, const std::string& parent_revision_id,
                         const std::string& op, SessionIrState* state, std::string* error,
                           LayeredIrBundle* built = nullptr);

bool LoadSessionState(const std::string& work_directory, const std::string& revision_id,
                      LayeredIrBundle* bundle, IrRevision* revision, std::string* error);

bool SessionRevisionExists(const std::string& work_directory, const std::string& revision_id);

// Pruning a work directory trades history for disk. A split revision is a manifest plus
// content addressed layer blobs, so a chain of revisions shares every layer that did not
// change: deleting the oldest revisions reclaims their manifests and any blob nothing
// else references.
struct PruneEntry {
    std::string revision;
    std::uintmax_t bytes = 0;  // the revision file itself
};

struct PrunePlan {
    std::string head;               // the revision CURRENT.json names
    int keep = 0;
    std::vector<std::string> kept;  // newest first, including the head
    std::vector<PruneEntry> remove; // oldest last
    // Revisions on disk that the current chain does not name (an abandoned line of history).
    // They are reported always, and removed only when the caller asks for them.
    std::vector<PruneEntry> orphans;
    std::uintmax_t orphan_bytes = 0;
    std::vector<std::string> blobs; // layer blobs only `remove` references
    // Graph blocks that nothing still stored references. Since block addressing a revision
    // names its graph through blocks, so a prune has to know about them or they pile up.
    std::vector<std::string> blocks;
    std::uintmax_t block_bytes = 0;
    std::uintmax_t revision_bytes = 0;
    std::uintmax_t blob_bytes = 0;
    std::uintmax_t total_bytes() const { return revision_bytes + blob_bytes + block_bytes; }
};

// Reads the chain from CURRENT.json through parent links and works out what could go.
// It never writes: ApplyPrune does that, and only with the plan it was given.
bool PlanPrune(const std::string& work_directory, int keep, bool include_orphans,
                PrunePlan* plan, std::string* error);

// Deletes the revisions and blobs the plan names. Revisions outside the chain are left
// alone, and a blob that anything still stored references is never removed.
bool ApplyPrune(const std::string& work_directory, const PrunePlan& plan, std::string* error);



// Identifies the part of a graph the relation layer is derived from (its use sites, its
// connections and its relations). A cache whose digest still matches may serve the derived
// arrays instead of rebuilding them.
std::string ConnectivityDigest(const nlohmann::json& graph);

// Reads one layer's body out of a stored revision, verifying it against the digest the
// revision names for that layer. Used to carry a recorded layer forward instead of
// recomputing it from inputs that provably did not change.
bool LoadSessionRevisionLayer(const std::string& work_directory, const std::string& revision_id,
                              IrLayer layer, nlohmann::json* body, std::string* error);

// Identity of a stored revision (schema, sequence, snapshot, configuration) without
// reading its layer bodies. See IrRevisionStore::LoadSummary.
bool LoadSessionRevisionSummary(const std::string& work_directory, const std::string& revision_id,
                                IrRevision* revision, std::string* error);

// Issues a reference that the current revision can actually resolve.
bool IssueSessionReference(const std::string& work_directory, const std::string& revision_id,
                           const std::string& kind, const std::string& stable_id,
                           const std::string& definition_id, const std::string& old_value_digest,
                           ObjectRef* ref, std::string* error);

// Revalidates a reference against the revision that is current now: same
// snapshot, same configuration digest, same sequence, object still present.
bool ValidateSessionReference(const std::string& work_directory, const std::string& revision_id,
                              const ObjectRef& ref, std::string* error);

// Query graph connectivity, not RTL source provenance. A request is tied to a
// specific immutable revision and definition; no matching connection is never
// treated as evidence of a unique source mapping.
struct GraphUseSiteQuery {
    std::string revision_id;
    std::string snapshot_id;
    std::string config_digest;
    std::string definition_id;
    std::string net_id;
    std::string connection_id;
    // -1 means all bits; otherwise this is the offset in the connection.
    std::int64_t bit_index = -1;
};
struct GraphUseSiteResult {
    // unique / multiple / unknown / stale / error
    std::string status = "unknown";
    std::string reason;
    nlohmann::json candidates = nlohmann::json::array();
};
GraphUseSiteResult ResolveGraphUseSites(const std::string& work_directory,
                                        const GraphUseSiteQuery& query);

// ---------------------------------------------------------------------------
// Component binding
// ---------------------------------------------------------------------------

// Binds the graph's cells and instances to component definitions so the
// component contract is part of the published IR rather than a separate model.
//
// The library is *derived* from the netlist and says so: its id is
// "derived:netlist", every definition carries only the semantics capability,
// ports come from the connection pins, and no clock/reset/enable role is claimed
// because the netlist does not carry that evidence. A cell whose type is unknown
// is reported instead of being given an invented definition.
struct ComponentBinding {
    bool ok = false;
    std::string error;
    std::string library_id;
    std::string library_version;
    std::string library_digest;
    std::size_t definition_count = 0;
    std::size_t instance_count = 0;
    std::vector<std::string> unbound_object_ids;
    nlohmann::json library = nlohmann::json::object();
    nlohmann::json instances = nlohmann::json::array();
    // Locked library for callers that want to validate a fragment or a copy.
    LockedLibrary locked;
};

ComponentBinding BindGraphComponents(const nlohmann::json& graph);

}  // namespace sigflow::graph_edit::u2

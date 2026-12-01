#pragma once

// U2.5 -- immutable revisions, digests, schema migration and reference checks.
//
// A revision is content addressed: its id is the SHA-256 of the revision
// document, so two identical states share one revision and a mutated document
// cannot keep its id. Layout is digested separately from semantics, so moving a
// node never moves the semantic digest.
//
// Storage is behind a BlobSink so the same logic runs in memory (tests) and on
// disk (product). A sink refuses to overwrite an existing key with different
// content: that refusal is what makes "immutable" true rather than aspirational.
//
// Legacy data is imported, never rewritten: ImportLegacyDocument recognises the
// schemas that actually exist in this repository, marks the result read-only, and
// refuses an unknown schema instead of pretending the load succeeded.

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

#include "graph_edit/identity.h"
#include "graph_edit/u2_layers.h"

namespace sigflow::graph_edit::u2 {

// Revisions whose layer bodies live in separate blobs, one per envelope digest.
//
// A revision is then a manifest: it names each layer and its digest, and the bytes are
// content addressed in the same store. A publish writes only the layers whose digest is
// not already there -- a reopen changes none of them -- and a reader reassembles exactly
// the bundle document the inline form carried, so every existing check still applies.
// Named in the same dotted family as the inline forms (`sigflow.ir.revision/1`,
// `sigflow.ir.revision/2`) and one generation after them: the tag has to be readable at
// a glance next to them, and a slash-versus-dot difference is not.
inline constexpr const char* kRevisionBlobSchema = "sigflow.ir.revision/3";
inline constexpr const char* kBundleBlobSchema = "sigflow.ir.bundle/3";
inline constexpr const char* kRevisionSchema = "sigflow.ir.revision/2";
inline constexpr const char* kPreviousRevisionSchema = "sigflow.ir.revision/1";

struct IrRevision {
    std::string schema = kRevisionSchema;
    std::string revision_id;
    std::string parent_revision_id;
    std::string snapshot_id;
    std::string config_digest;
    std::string semantic_digest;
    std::string layout_digest;
    std::string bundle_digest;
    nlohmann::json layer_digests = nlohmann::json::object();
    // The complete serialized bundle, so a revision is self-contained.
    nlohmann::json bundle = nlohmann::json::object();
    std::string op;
    std::uint64_t sequence = 0;
    nlohmann::json migration = nullptr;
};

// Digest over every field except revision_id itself.
std::string ComputeRevisionId(const IrRevision& revision);
// Validates the revision fields and re-derives every layer digest from the
// bundle it carries.
//
// A publisher that has just built the bundle can pass it as `built_from`: the
// revision's copy of the bundle is that object's serialization, so decode and
// re-hash work that only repeats what the caller already did is skipped. The
// parameter is a caller assertion ? it must be the bundle this revision was
// built from ? and readers (Load, references) pass nothing and keep the full
// decode-based check.
bool ValidateRevision(const IrRevision& revision, std::string* error,
                      const LayeredIrBundle* built_from = nullptr,
                      bool content_id_checked = false);

// ---------------------------------------------------------------------------
// Blob sinks
// ---------------------------------------------------------------------------

class BlobSink {
public:
    virtual ~BlobSink() = default;
    // A key is a 64-character SHA-256 hex digest and must equal the digest of
    // the document; anything else is refused before a path is derived from it.
    // Implementations publish atomically and never overwrite an existing key
    // with different content: identical content is idempotent success, different
    // content is a refusal that leaves the stored bytes untouched.
    virtual bool Put(const std::string& key, const nlohmann::json& document,
                     std::string* error) = 0;
    // Store bytes whose canonical encoding and digest the caller already has.
    // A publisher that had to encode the document to identify it would otherwise
    // encode a multi-megabyte revision a second time just to store it.
    virtual bool PutCanonical(const std::string& key, const std::string& canonical,
                              std::string* error);
    // `verified` (optional) is set to true when this sink has checked that the
    // stored bytes hash to `key`, so a caller does not repeat that hash over a
    // document of tens of megabytes.
    virtual bool Get(const std::string& key, nlohmann::json* document,
                     std::string* error, bool* verified = nullptr) const = 0;
    virtual bool Has(const std::string& key) const = 0;
};

class MemoryBlobSink final : public BlobSink {
public:
    bool Put(const std::string& key, const nlohmann::json& document, std::string* error) override;
    bool Get(const std::string& key, nlohmann::json* document, std::string* error,
             bool* verified = nullptr) const override;
    bool Has(const std::string& key) const override;
    std::size_t Size() const { return blobs_.size(); }

private:
    std::map<std::string, nlohmann::json> blobs_;
};

class FileBlobSink final : public BlobSink {
public:
    explicit FileBlobSink(std::string directory);
    bool Put(const std::string& key, const nlohmann::json& document, std::string* error) override;
    bool PutCanonical(const std::string& key, const std::string& canonical,
                      std::string* error) override;
    bool Get(const std::string& key, nlohmann::json* document, std::string* error,
             bool* verified = nullptr) const override;
    bool Has(const std::string& key) const override;
    const std::string& Directory() const { return directory_; }
    // Recover only an absent revision; an existing file is never replaced.
    bool RestoreMissing(const std::string& key, std::string* error);

private:
    bool PutUnbacked(const std::string& key, const nlohmann::json& document,
                     std::string* error);
    std::string PathFor(const std::string& key) const;
    std::string directory_;
};

// ---------------------------------------------------------------------------
// Revision store
// ---------------------------------------------------------------------------

// What a caller already knows about the parent revision because it loaded and
// validated it a moment earlier. Revisions are immutable and addressed by the
// digest of their content, so a summary that names the exact parent id cannot
// go stale; a publisher uses it to avoid reading the same multi-megabyte
// document a second time.
struct ParentRevisionSummary {
    std::string revision_id;
    std::string schema;
    std::uint64_t sequence = 0;
};

class IrRevisionStore {
public:
    explicit IrRevisionStore(BlobSink* sink);

    // Publishes one revision. The parent must already exist; a bundle that fails
    // validation is never stored. `migration` records how this revision came to
    // be when it is not a plain successor (for example a rebuild after a damaged
    // predecessor); it is part of the digested content, so a recovered state can
    // never be mistaken for the revision it replaces.
    //
    // `stored` hands the caller the revision it just published, so a publisher
    // does not have to read its own write back. The write already verifies the
    // stored bytes against the id (canonical text, file round trip, digest), so
    // the only thing a read-back adds is a second deserialization of the very
    // same content. Readers that are not the publisher still load and validate.
    bool Commit(const LayeredIrBundle& bundle, const std::string& parent_revision_id,
                const std::string& op, std::string* revision_id, std::string* error,
                const nlohmann::json& migration = nlohmann::json(nullptr),
                IrRevision* stored = nullptr,
                const ParentRevisionSummary* known_parent = nullptr);

    bool Load(const std::string& revision_id, LayeredIrBundle* bundle, IrRevision* revision,
              std::string* error) const;

    // Reads a revision's manifest without fetching the layer blobs, and checks everything
    // a manifest can prove about itself: the six layer digests, and the bundle, semantic
    // and layout digests, are all functions of (snapshot, configuration, layer digests),
    // so a manifest that disagrees with any of them is rejected here.
    //
    // What moves is only *when* the bytes are checked: a layer blob is verified against
    // its digest when it is read, instead of during every open. `revision->bundle` is the
    // manifest's layer list, so a caller must not read bodies from it. An inline revision
    // (revision/1, revision/2) carries its bodies, so this simply loads it in full.
    bool LoadSummary(const std::string& revision_id, IrRevision* revision,
                     std::string* error) const;
    // Publish a schema-upgraded child without rewriting the old revision.
    bool Migrate(const std::string& revision_id, std::string* migrated_id, std::string* error);
    bool Has(const std::string& revision_id) const;
    // In-process commit log, oldest first. Persistent ordering stays the caller's
    // index; the store deliberately keeps no mutable history object.
    const std::vector<std::string>& CommitLog() const { return log_; }

private:
    BlobSink* sink_ = nullptr;
    std::vector<std::string> log_;
};

// True when `stable_id` appears in any layer identity array of the revision.
bool RevisionContainsObject(const IrRevision& revision, const std::string& stable_id,
                            IrLayer* layer);

// A persisted reference is only usable when the revision it names still exists,
// still describes the same snapshot and configuration, and still contains the
// object, and the authoritative graph still proves its kind, owning definition
// and expected old value. Definitions, instances, graph declarations and
// use-sites can be checked where graph evidence exists; unsupported scopes are
// refused until modelled.
bool ValidatePersistedRef(const ObjectRef& ref, const IrRevision& revision,
                          const std::string& config_digest, std::string* error);

// ---------------------------------------------------------------------------
// Legacy schemas and migration
// ---------------------------------------------------------------------------

struct LegacySchema {
    std::string schema;
    IrLayer target_layer;
    std::string description;
    std::vector<std::string> limitations;
};

// Only schemas that exist in this repository are listed. An unknown schema is
// rejected by ImportLegacyDocument rather than guessed at.
const std::vector<LegacySchema>& KnownLegacySchemas();
const LegacySchema* FindLegacySchema(const std::string& schema);

struct LegacyImport {
    bool ok = false;
    std::string error;
    std::string schema;
    IrLayer target_layer = IrLayer::edit;
    std::string owner;
    std::string document_digest;
    bool read_only = true;
    std::vector<std::string> limitations;
    // Body of the imported record. It is not a bundle layer: a legacy document
    // has no parent layer in this bundle, so RecordLegacyImport attaches it to
    // the edit layer instead of inventing a parent digest.
    nlohmann::json body = nlohmann::json::object();
};

bool ImportLegacyDocument(const nlohmann::json& document, const std::string& owner,
                          LegacyImport* result, std::string* error);

// Records an import inside the edit layer without touching the semantic layers.
// Refuses to import the same document twice.
bool RecordLegacyImport(const LegacyImport& import, LayeredIrBundle* bundle,
                        std::string* error);

// Explicit schema migration. Identity migration (same schema) validates and
// returns the document only after validating it. Legacy data must instead use
// ImportLegacyDocument and RecordLegacyImport: it is not a valid layer or bundle
// and must not be given a current schema tag. Unsupported migrations fail.
bool MigrateDocument(const nlohmann::json& source, const std::string& to_schema,
                     nlohmann::json* target, std::string* error);

}  // namespace sigflow::graph_edit::u2

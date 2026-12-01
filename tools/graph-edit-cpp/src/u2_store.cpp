#include "graph_edit/u2_store.h"
#include "graph_edit/u2_graph_blocks.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdlib>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <utility>

namespace sigflow::graph_edit::u2 {
namespace {





bool Fail(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

bool IsDigest(const std::string& text) {
    if (text.size() != 64) return false;
    for (const char character : text) {
        const bool hex = (character >= '0' && character <= '9') ||
                         (character >= 'a' && character <= 'f') ||
                         (character >= 'A' && character <= 'F');
        if (!hex) return false;
    }
    return true;
}

// The stored document is exactly the content the revision id digests: the id
// itself is not part of the payload, so the file name and the bytes can be
// cross-checked by any reader (and by the blob sink on write).
nlohmann::json RevisionHeader(const IrRevision& revision) {
    nlohmann::json document = nlohmann::json::object();
    document["schema"] = revision.schema;
    if (revision.schema == kRevisionSchema) document["schema_generation"] = 2;
    if (revision.schema == kRevisionBlobSchema) document["schema_generation"] = 3;
    document["parent_revision_id"] = revision.parent_revision_id;
    document["snapshot_id"] = revision.snapshot_id;
    document["config_digest"] = revision.config_digest;
    document["semantic_digest"] = revision.semantic_digest;
    document["layout_digest"] = revision.layout_digest;
    document["bundle_digest"] = revision.bundle_digest;
    document["layer_digests"] = revision.layer_digests;
    document["op"] = revision.op;
    document["sequence"] = revision.sequence;
    document["migration"] = revision.migration;
    return document;
}

nlohmann::json RevisionToJson(const IrRevision& revision) {
    nlohmann::json document = RevisionHeader(revision);
    document["bundle"] = revision.bundle;
    return document;
}

bool RevisionFromJson(const nlohmann::json& document, IrRevision* revision, std::string* error) {
    if (!revision) return Fail(error, "no revision output");
    if (!document.is_object()) return Fail(error, "revision must be a JSON object");
    const std::string schema = document.value("schema", std::string{});
    if (schema != kRevisionSchema && schema != kPreviousRevisionSchema &&
        schema != kRevisionBlobSchema) {
        return Fail(error, "unsupported revision schema");
    }
    if ((schema == kRevisionSchema || schema == kRevisionBlobSchema) &&
        (!document.contains("schema_generation") || !document.at("schema_generation").is_number_integer() ||
         document.at("schema_generation") != (schema == kRevisionSchema ? 2 : 3)))
        return Fail(error, "revision schema generation is invalid");
    IrRevision parsed;
    parsed.schema = schema;
    parsed.revision_id = document.value("revision_id", std::string{});
    parsed.parent_revision_id = document.value("parent_revision_id", std::string{});
    parsed.snapshot_id = document.value("snapshot_id", std::string{});
    parsed.config_digest = document.value("config_digest", std::string{});
    parsed.semantic_digest = document.value("semantic_digest", std::string{});
    parsed.layout_digest = document.value("layout_digest", std::string{});
    parsed.bundle_digest = document.value("bundle_digest", std::string{});
    parsed.layer_digests = document.value("layer_digests", nlohmann::json::object());
    parsed.bundle = document.value("bundle", nlohmann::json::object());
    parsed.op = document.value("op", std::string{});
    parsed.sequence = document.value("sequence", std::uint64_t{0});
    const auto migration = document.find("migration");
    parsed.migration = (migration == document.end()) ? nlohmann::json(nullptr) : *migration;
    *revision = std::move(parsed);
    return true;
}

nlohmann::json LayerDigestsOf(const LayeredIrBundle& bundle) {
    return LayerDigestsJson(ComputeLayerDigests(bundle));
}

std::string ReadFile(const std::string& path, bool* ok) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        *ok = false;
        return {};
    }
    std::string contents((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    *ok = true;
    return contents;
}

// A revision id is a SHA-256 hex digest and nothing else. Accepting any other
// string would let a caller address a path outside the revision directory, so
// the key is validated before it is ever turned into a path component.
bool IsBlobKey(const std::string& key) {
    if (key.size() != 64) return false;
    for (const char character : key) {
        const bool hex = (character >= '0' && character <= '9') ||
                         (character >= 'a' && character <= 'f') ||
                         (character >= 'A' && character <= 'F');
        if (!hex) return false;
    }
    return true;
}

// Consuming decoder: the bundle is taken out of the document before the field
// validation runs, so it is moved into the revision instead of copied. On a large
// design the bundle is the document.
bool RevisionFromJsonMove(nlohmann::json document, IrRevision* revision, std::string* error) {
    if (!document.is_object()) return Fail(error, "revision must be a JSON object");
    nlohmann::json bundle = nlohmann::json::object();
    const auto found = document.find("bundle");
    if (found != document.end()) bundle = std::move(*found);
    if (!RevisionFromJson(document, revision, error)) return false;
    revision->bundle = std::move(bundle);
    return true;
}


// Staging files are prefixed so they can never be mistaken for a published
// revision: `Get` only ever reads "<key>.json".
std::string StagingPath(const std::string& directory, const std::string& key) {
    static std::atomic<std::uint64_t> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return (std::filesystem::path(directory) /
            (".staging-" + key + "-" + std::to_string(stamp) + "-" +
             std::to_string(counter.fetch_add(1, std::memory_order_relaxed)) + ".tmp"))
        .string();
}

bool VerifyExisting(const std::string& target, const std::string& canonical, std::string* error) {
    bool read_ok = false;
    const std::string existing = ReadFile(target, &read_ok);
    if (!read_ok) {
        return Fail(error, "cannot read the existing revision '" + target +
                               "'; it is retained untouched");
    }
    if (existing != canonical) {
        return Fail(error, "revision already exists with different content; the existing file '" +
                               target + "' is retained untouched");
    }
    if (error) error->clear();
    return true;
}

// One blob is identified by the digest of its canonical encoding and stored as
// exactly those bytes, so the encoding is produced once: it is both the payload
// and the digest pre-image. Serializing the same document a second time to hash
// it again only doubles the cost of the largest document in the store.
bool CanonicalBlob(const std::string& key, const nlohmann::json& document,
                   std::string* canonical, std::string* error) {
    if (!IsBlobKey(key)) {
        return Fail(error, "blob key must be a 64-character SHA-256 hex digest");
    }
    if (!document.is_object()) return Fail(error, "a revision blob must be a JSON object");
    try {
        *canonical = CanonicalJson(document);
    } catch (const std::exception& exception) {
        return Fail(error, exception.what());
    }
    if (DigestOfCanonicalJson(*canonical) != key) {
        return Fail(error, "blob key does not match the content digest");
    }
    return true;
}

// Writes `canonical` under `<directory>/<key>.json` unless that name already
// holds exactly those bytes.
bool PublishCanonicalFile(const std::string& directory, const std::string& key,
                          const std::string& canonical, std::string* error) {
    std::error_code ignored;
    std::filesystem::create_directories(directory, ignored);
    if (!std::filesystem::is_directory(directory, ignored)) {
        return Fail(error, "revision directory is unavailable: " + directory);
    }
    const std::string target = (std::filesystem::path(directory) / (key + ".json")).string();
    if (std::filesystem::exists(target)) return VerifyExisting(target, canonical, error);

    const std::string staging = StagingPath(directory, key);
    {
        std::ofstream output(staging, std::ios::binary | std::ios::trunc);
        if (!output) {
            return Fail(error, "cannot open a staging file in '" + directory + "'");
        }
        output << canonical;
        output.flush();
        if (!output) {
            output.close();
            std::filesystem::remove(staging, ignored);
            return Fail(error, "failed writing the staging file for revision '" + key + "'");
        }
    }
    bool staged_ok = false;
    const std::string staged = ReadFile(staging, &staged_ok);
    if (!staged_ok || staged != canonical) {
        std::filesystem::remove(staging, ignored);
        return Fail(error, "the staging file did not round trip for revision '" + key + "'");
    }

    std::error_code link_error;
    std::filesystem::create_hard_link(staging, target, link_error);
    std::filesystem::remove(staging, ignored);
    if (!link_error) {
        if (error) error->clear();
        return true;
    }
    // The name may have appeared while we were staging: a concurrent publisher
    // wins, and we only accept that outcome when the bytes are identical.
    if (std::filesystem::exists(target)) return VerifyExisting(target, canonical, error);
    return Fail(error, "cannot publish the revision atomically: " + link_error.message());
}

}  // namespace

// ---------------------------------------------------------------------------
// Revisions
// ---------------------------------------------------------------------------

std::string ComputeRevisionId(const IrRevision& revision) {
    // One definition of the payload, shared with the writer, so the id can never
    // drift from the bytes that get stored.
    return JsonDigest(RevisionToJson(revision));
}

bool ValidateRevision(const IrRevision& revision, std::string* error,
                      const LayeredIrBundle* built_from, bool content_id_checked) {
    if (revision.schema != kRevisionSchema && revision.schema != kPreviousRevisionSchema &&
        revision.schema != kRevisionBlobSchema) {
        return Fail(error, "unsupported revision schema '" + revision.schema + "'");
    }
    if (!IsDigest(revision.revision_id)) return Fail(error, "revision id is not a SHA-256 digest");
    // A reader holds the document it just parsed, so re-deriving the id is a real
    // check. A publisher derived it from the exact canonical text it is about to
    // write, and the sink refuses to store bytes whose digest is not the key, so
    // re-deriving it from a document that was never materialized would only test a
    // copy the publisher deliberately does not build.
    // A reader that hashed the bytes it stored or parsed has already established this,
    // and for a split revision the manifest is what the id names, not the /1 rendering.
    if (built_from == nullptr && !content_id_checked &&
        ComputeRevisionId(revision) != revision.revision_id) {
        return Fail(error, "revision content does not match its id");
    }
    if (revision.snapshot_id.empty()) return Fail(error, "revision names no snapshot");
    if (revision.config_digest.empty()) return Fail(error, "revision names no configuration");
    if (!IsDigest(revision.semantic_digest)) return Fail(error, "semantic digest is malformed");
    if (!IsDigest(revision.layout_digest)) return Fail(error, "layout digest is malformed");
    if (!IsDigest(revision.bundle_digest)) return Fail(error, "bundle digest is malformed");
    if (revision.op.empty()) return Fail(error, "revision records no operation");
    if (revision.parent_revision_id.empty()) {
        if (revision.sequence != 0) {
            return Fail(error, "a root revision must have sequence zero");
        }
    } else {
        if (!IsDigest(revision.parent_revision_id)) {
            return Fail(error, "parent revision id is malformed");
        }
        if (revision.sequence == 0) {
            return Fail(error, "a child revision must have a positive sequence");
        }
    }

    // Decoding the bundle copies every layer body and is the single most
    // expensive step of a publish on a large design, so a publisher that has the
    // bundle in hand validates that object instead of a decode of its own
    // serialization. Everything below runs the same way either way.
    std::string snapshot_id;
    std::string config_digest;
    std::map<std::string, std::string> layer_digests;
    std::string bundle_error;
    if (built_from != nullptr) {
        snapshot_id = built_from->snapshot_id;
        config_digest = built_from->config_digest;
        layer_digests = ComputeLayerDigests(*built_from);
        if (!ValidateBundle(*built_from, &bundle_error, &layer_digests)) {
            return Fail(error, "revision bundle is invalid: " + bundle_error);
        }
    } else {
        // A reader holds the stored bytes, not a decoded bundle: the same checks
        // run on the JSON, and the layer digests come from the same canonical
        // builder, so nothing is skipped — only the decode is.
        if (!ValidateBundleJson(revision.bundle, &bundle_error, &layer_digests)) {
            return Fail(error, "revision bundle is invalid: " + bundle_error);
        }
        snapshot_id = revision.bundle.value("snapshot_id", std::string{});
        config_digest = revision.bundle.value("config_digest", std::string{});
    }
    if (snapshot_id != revision.snapshot_id) {
        return Fail(error, "revision snapshot does not match its bundle");
    }
    if (config_digest != revision.config_digest) {
        return Fail(error, "revision configuration does not match its bundle");
    }
    if (SemanticDigestOf(snapshot_id, config_digest, layer_digests) != revision.semantic_digest) {
        return Fail(error, "revision semantic digest does not match its bundle");
    }
    if (LayoutDigestFrom(layer_digests) != revision.layout_digest) {
        return Fail(error, "revision layout digest does not match its bundle");
    }
    if (BundleDigestOf(snapshot_id, config_digest, layer_digests) != revision.bundle_digest) {
        return Fail(error, "revision bundle digest does not match its bundle");
    }
    if (CanonicalJson(LayerDigestsJson(layer_digests)) != CanonicalJson(revision.layer_digests)) {
        return Fail(error, "revision layer digests do not match its bundle");
    }
    if (error) error->clear();
    return true;
}

// ---------------------------------------------------------------------------
// Blob sinks
// ---------------------------------------------------------------------------

bool BlobSink::PutCanonical(const std::string& key, const std::string& canonical,
                            std::string* error) {
    // A sink that keeps documents rather than bytes has to decode them again;
    // sinks that write files override this and store the bytes directly.
    nlohmann::json document;
    try {
        document = nlohmann::json::parse(canonical);
    } catch (const std::exception& exception) {
        return Fail(error, std::string("stored bytes are not valid JSON: ") + exception.what());
    }
    return Put(key, document, error);
}

bool MemoryBlobSink::Put(const std::string& key, const nlohmann::json& document,
                         std::string* error) {
    std::string canonical;
    if (!CanonicalBlob(key, document, &canonical, error)) return false;
    const auto existing = blobs_.find(key);
    if (existing != blobs_.end()) {
        if (CanonicalJson(existing->second) == canonical) {
            if (error) error->clear();
            return true;
        }
        return Fail(error, "blob '" + key + "' already holds different content");
    }
    blobs_[key] = document;
    if (error) error->clear();
    return true;
}

bool MemoryBlobSink::Get(const std::string& key, nlohmann::json* document, std::string* error,
                         bool* verified) const {
    if (verified) *verified = false;
    if (!document) return Fail(error, "no document output");
    const auto found = blobs_.find(key);
    if (found == blobs_.end()) return Fail(error, "blob '" + key + "' is not stored");
    *document = found->second;
    if (error) error->clear();
    return true;
}

bool MemoryBlobSink::Has(const std::string& key) const {
    return blobs_.find(key) != blobs_.end();
}

FileBlobSink::FileBlobSink(std::string directory) : directory_(std::move(directory)) {}

namespace {

// The backup name for an already published file. A hard link is the same bytes under a
// second name: it costs no data, keeps the "the primary can be deleted and restored"
// guarantee, and turns a publish from two writes of the content into one. Where the
// link cannot be made (a filesystem without links, a different volume) the bytes are
// copied, which is what this used to do unconditionally.
bool LinkBackup(const std::string& published, const std::string& backup, const std::string& canonical,
                std::string* error) {
    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(backup).parent_path(), ignored);
    if (!std::filesystem::is_directory(std::filesystem::path(backup).parent_path(), ignored)) {
        return Fail(error, "revision directory is unavailable: " +
                               std::filesystem::path(backup).parent_path().string());
    }
    if (std::filesystem::exists(backup)) {
        // Already there: it must hold the same bytes, exactly like a repeated publish.
        std::ifstream stream(backup, std::ios::binary);
        const std::string existing((std::istreambuf_iterator<char>(stream)),
                                   std::istreambuf_iterator<char>());
        if (existing == canonical) {
            if (error) error->clear();
            return true;
        }
        return Fail(error, "backup holds different content under the same key");
    }
    std::error_code link_error;
    std::filesystem::create_hard_link(published, backup, link_error);
    if (!link_error) {
        if (error) error->clear();
        return true;
    }
    // Fall back to a copy so the guarantee never depends on the filesystem.
    std::ifstream source(published, std::ios::binary);
    if (!source) return Fail(error, "cannot read the published file to back it up");
    std::ofstream target(backup, std::ios::binary | std::ios::trunc);
    if (!target) return Fail(error, "cannot write the backup of the published file");
    target << source.rdbuf();
    target.flush();
    if (!target) return Fail(error, "cannot finish the backup of the published file");
    if (error) error->clear();
    return true;
}

}  // namespace

bool FileBlobSink::PutCanonical(const std::string& key, const std::string& canonical,
                                std::string* error) {
    if (!IsBlobKey(key)) {
        return Fail(error, "blob key must be a 64-character SHA-256 hex digest");
    }
    if (DigestOfCanonicalJson(canonical) != key) {
        return Fail(error, "blob key does not match the content digest");
    }
    // Publish first, then name the backup: a reader opens the primary, and a hard link
    // makes the backup free instead of a second copy of every byte. The recovery
    // guarantee is unchanged -- the backup still holds the bytes under its own name.
    if (!PublishCanonicalFile(directory_, key, canonical, error)) return false;
    const std::string published = (std::filesystem::path(directory_) / (key + ".json")).string();
    const std::string backup =
        (std::filesystem::path(directory_) / ".backups" / (key + ".json")).string();
    return LinkBackup(published, backup, canonical, error);
}

std::string FileBlobSink::PathFor(const std::string& key) const {
    if (!IsBlobKey(key)) return {};
    return (std::filesystem::path(directory_) / (key + ".json")).string();
}

// Publishing never truncates and never overwrites:
//   1. the exact bytes are written to a `.staging-*` file and read back;
//   2. the staging file is hard-linked to the final name, which fails atomically
//      when the name already exists;
//   3. a loser of the race compares bytes with the winner and only then reports
//      idempotent success.
// A crash therefore leaves either the previous revision or one inert staging
// file, never a half-written revision under a published name.
bool FileBlobSink::Put(const std::string& key, const nlohmann::json& document,
                       std::string* error) {
    // The canonical encoding is shared by the writer and by its independent
    // backup: both must hold the same bytes, so it is produced once here.
    std::string canonical;
    if (!CanonicalBlob(key, document, &canonical, error)) return false;
    const std::string backup_directory =
        (std::filesystem::path(directory_) / ".backups").string();
    if (!PublishCanonicalFile(backup_directory, key, canonical, error)) return false;
    return PublishCanonicalFile(directory_, key, canonical, error);
}

bool FileBlobSink::PutUnbacked(const std::string& key, const nlohmann::json& document,
                               std::string* error) {
    std::string canonical;
    if (!CanonicalBlob(key, document, &canonical, error)) return false;
    return PublishCanonicalFile(directory_, key, canonical, error);
}

bool FileBlobSink::Get(const std::string& key, nlohmann::json* document, std::string* error,
                       bool* verified) const {
    if (verified) *verified = false;
    if (!document) return Fail(error, "no document output");
    const std::string path = PathFor(key);
    if (path.empty()) {
        return Fail(error, "blob key must be a 64-character SHA-256 hex digest");
    }
    bool read_ok = false;
    const std::string contents = ReadFile(path, &read_ok);
    if (!read_ok) return Fail(error, "revision '" + key + "' is not stored");
    try {
        nlohmann::json parsed = nlohmann::json::parse(contents);
        if (!parsed.is_object() || JsonDigest(parsed) != key)
            return Fail(error, "revision blob content does not match its key and is retained");
        *document = std::move(parsed);
        if (verified) *verified = true;
    } catch (const std::exception& exception) {
        // The corrupt file is deliberately left in place: a damaged revision is
        // evidence, and a later store must not overwrite it either.
        return Fail(error, std::string("revision blob is not valid JSON and is retained: ") +
                               exception.what());
    }
    if (error) error->clear();
    return true;
}

bool FileBlobSink::Has(const std::string& key) const {
    const std::string path = PathFor(key);
    return !path.empty() && std::filesystem::exists(path);
}

bool FileBlobSink::RestoreMissing(const std::string& key, std::string* error) {
    const std::string target = PathFor(key);
    if (target.empty()) return Fail(error, "blob key must be a 64-character SHA-256 hex digest");
    std::error_code ec;
    if (std::filesystem::exists(target, ec))
        return Fail(error, "existing revision is retained; refusing to overwrite it");
    if (ec) return Fail(error, "cannot inspect revision: " + ec.message());
    FileBlobSink backup((std::filesystem::path(directory_) / ".backups").string());
    nlohmann::json document;
    if (!backup.Get(key, &document, error)) return false;
    std::string canonical;
    if (!CanonicalBlob(key, document, &canonical, error)) {
        return Fail(error, "backup content does not match the requested revision id");
    }
    return PublishCanonicalFile(directory_, key, canonical, error);
}

// ---------------------------------------------------------------------------
// Revision store
// ---------------------------------------------------------------------------


// ---------------------------------------------------------------------------
// The stored document as text
// ---------------------------------------------------------------------------
namespace {

std::string JsonText(const std::string& value) { return nlohmann::json(value).dump(); }

// `dump()` of a sorted-keys object is its members in key order, so an envelope's
// canonical text is a concatenation: the body is already a JSON value and the digest
// is already known by the time a bundle is stored.
std::string EnvelopeCanonicalText(const LayerEnvelope& envelope) {
    const std::string digest =
        envelope.cached_digest.empty() ? EnvelopeDigest(envelope) : envelope.cached_digest;
    std::string text = "{\"body\":";
    text += EnvelopeBodyText(envelope);  // already encoded by the digest pass
    text += ",\"digest\":";
    text += JsonText(digest);
    text += ",\"layer\":";
    text += JsonText(LayerName(envelope.layer));
    text += ",\"owner\":";
    text += JsonText(envelope.owner);
    text += ",\"parent_digest\":";
    text += JsonText(envelope.parent_digest);
    text += ",\"producer_stage\":";
    text += JsonText(envelope.producer_stage);
    text += ",\"schema\":";
    text += JsonText(envelope.schema);
    text += '}';
    return text;
}

std::string BundleCanonicalText(const LayeredIrBundle& bundle,
                                const std::map<std::string, std::string>& layer_digests) {
    std::string text = "{\"config_digest\":";
    text += JsonText(bundle.config_digest);
    text += ",\"layers\":[";
    bool first = true;
    // to_json walks AllLayers(), so the array follows the layer order, not the
    // order the envelopes happen to sit in.
    for (const IrLayer layer : AllLayers()) {
        const LayerEnvelope* envelope = bundle.Find(layer);
        if (envelope == nullptr) continue;
        if (!first) text += ',';
        first = false;
        text += EnvelopeCanonicalText(*envelope);
    }
    // to_json also records the two bundle-level digests, so they are part of the
    // stored bytes and have to be reassembled here from the same layer digests.
    text += "],\"layout_digest\":";
    text += JsonText(LayoutDigestFrom(layer_digests));
    text += ",\"schema\":";
    text += JsonText(kBundleSchema);
    text += ",\"semantic_digest\":";
    text += JsonText(SemanticDigestFrom(bundle, layer_digests));
    text += ",\"snapshot_id\":";
    text += JsonText(bundle.snapshot_id);
    text += '}';
    return text;
}

// The exact bytes the store writes for a revision: `dump()` of the document that
// RevisionToJson would build, assembled from parts instead of from a copy.
// The layer digest out of a digest table, by layer name.
std::string LayerDigestOf(const std::map<std::string, std::string>& digests, IrLayer layer) {
    const auto found = digests.find(LayerName(layer));
    return found == digests.end() ? std::string{} : found->second;
}

// The manifest of a split revision: the same document the inline form carried, with
// each layer body replaced by the digest that names the blob holding it.
std::string ManifestCanonicalText(const IrRevision& revision, const LayeredIrBundle& bundle,
                                  const std::map<std::string, std::string>& layer_digests,
                                  const std::map<IrLayer, std::string>& blob_refs) {
    std::string text = "{\"bundle\":{\"config_digest\":";
    text += JsonText(bundle.config_digest);
    text += ",\"layers\":[";
    bool first = true;
    for (const IrLayer layer : AllLayers()) {
        const LayerEnvelope* envelope = bundle.Find(layer);
        if (envelope == nullptr) continue;
        if (!first) text += ',';
        first = false;
        const std::string digest = LayerDigestOf(layer_digests, layer);
        text += "{\"digest\":";
        text += JsonText(digest);
        text += ",\"layer\":";
        text += JsonText(LayerName(layer));
        text += ",\"owner\":";
        text += JsonText(envelope->owner);
        text += ",\"parent_digest\":";
        text += JsonText(envelope->parent_digest);
        text += ",\"producer_stage\":";
        text += JsonText(envelope->producer_stage);
        // The reference is the digest of the blob's own bytes, so the store can tell
        // whether those bytes are already there; `digest` stays the envelope digest,
        // which ties the bytes back to the layer.
        text += ",\"ref\":";
        const auto ref = blob_refs.find(layer);
        text += JsonText(ref == blob_refs.end() ? std::string{} : ref->second);
        text += ",\"schema\":";
        text += JsonText(envelope->schema);
        text += '}';
    }
    text += "],\"layout_digest\":";
    text += JsonText(LayoutDigestFrom(layer_digests));
    text += ",\"schema\":";
    text += JsonText(kBundleBlobSchema);
    text += ",\"semantic_digest\":";
    text += JsonText(SemanticDigestFrom(bundle, layer_digests));
    text += ",\"snapshot_id\":";
    text += JsonText(bundle.snapshot_id);
    text += "},\"bundle_digest\":";
    text += JsonText(revision.bundle_digest);
    text += ",\"config_digest\":";
    text += JsonText(revision.config_digest);
    text += ",\"layer_digests\":";
    text += CanonicalJson(revision.layer_digests);
    text += ",\"layout_digest\":";
    text += JsonText(revision.layout_digest);
    text += ",\"migration\":";
    text += CanonicalJson(revision.migration);
    text += ",\"op\":";
    text += JsonText(revision.op);
    text += ",\"parent_revision_id\":";
    text += JsonText(revision.parent_revision_id);
    text += ",\"schema\":";
    text += JsonText(revision.schema);
    text += ",\"schema_generation\":3";
    text += ",\"semantic_digest\":";
    text += JsonText(revision.semantic_digest);
    text += ",\"sequence\":";
    text += nlohmann::json(revision.sequence).dump();
    text += ",\"snapshot_id\":";
    text += JsonText(revision.snapshot_id);
    text += '}';
    return text;
}

std::string RevisionCanonicalText(const IrRevision& revision, const LayeredIrBundle& bundle,
                                  const std::map<std::string, std::string>& layer_digests) {
    std::string text = "{\"bundle\":";
    text += BundleCanonicalText(bundle, layer_digests);
    text += ",\"bundle_digest\":";
    text += JsonText(revision.bundle_digest);
    text += ",\"config_digest\":";
    text += JsonText(revision.config_digest);
    text += ",\"layer_digests\":";
    text += CanonicalJson(revision.layer_digests);
    text += ",\"layout_digest\":";
    text += JsonText(revision.layout_digest);
    text += ",\"migration\":";
    text += CanonicalJson(revision.migration);
    text += ",\"op\":";
    text += JsonText(revision.op);
    text += ",\"parent_revision_id\":";
    text += JsonText(revision.parent_revision_id);
    text += ",\"schema\":";
    text += JsonText(revision.schema);
    if (revision.schema == kRevisionSchema) {
        text += ",\"schema_generation\":2";
    }
    text += ",\"semantic_digest\":";
    text += JsonText(revision.semantic_digest);
    text += ",\"sequence\":";
    text += nlohmann::json(revision.sequence).dump();
    text += ",\"snapshot_id\":";
    text += JsonText(revision.snapshot_id);
    text += '}';
    return text;
}

}  // namespace

IrRevisionStore::IrRevisionStore(BlobSink* sink) : sink_(sink) {}

bool IrRevisionStore::Has(const std::string& revision_id) const {
    return sink_ != nullptr && sink_->Has(revision_id);
}

bool IrRevisionStore::Commit(const LayeredIrBundle& bundle,
                             const std::string& parent_revision_id, const std::string& op,
                             std::string* revision_id, std::string* error,
                             const nlohmann::json& migration, IrRevision* stored,
                             const ParentRevisionSummary* known_parent) {
    if (!sink_) return Fail(error, "revision store has no sink");
    if (op.empty()) return Fail(error, "a revision must record the operation that produced it");
    // One digest set for the whole commit: validation, the four stored digest
    // fields and the layer table all read it instead of re-hashing each layer.
    const std::map<std::string, std::string> layer_digests = ComputeLayerDigests(bundle);
    std::string bundle_error;
    if (!ValidateBundle(bundle, &bundle_error, &layer_digests)) {
        return Fail(error, "refusing to store an invalid bundle: " + bundle_error);
    }

    IrRevision revision;
    // What this commit stores: the split form. Decided before the parent comparison, so
    // a parent of the same form is not mistaken for an older schema.
    revision.schema = kRevisionBlobSchema;
    revision.snapshot_id = bundle.snapshot_id;
    revision.config_digest = bundle.config_digest;
    revision.semantic_digest = SemanticDigestFrom(bundle, layer_digests);
    revision.layout_digest = LayoutDigestFrom(layer_digests);
    revision.bundle_digest = BundleDigestFrom(bundle, layer_digests);
    revision.layer_digests = LayerDigestsJson(layer_digests);
    revision.op = op;
    revision.parent_revision_id = parent_revision_id;
    revision.migration = migration;

    if (parent_revision_id.empty()) {
        revision.sequence = 0;
    } else {
        // Only the parent's sequence and schema are needed here. A caller that
        // just loaded and validated that exact revision (the reopen path does)
        // hands over a summary, so the parent document is not parsed twice; a
        // revision is content addressed, so a summary naming this id is current
        // by construction.
        IrRevision parent;
        const bool summarised =
            known_parent != nullptr && known_parent->revision_id == parent_revision_id;
        if (summarised) {
            // The summary replaces reading the parent, not checking that it is
            // still there: a store whose parent was removed underneath the
            // session must still refuse to extend the chain.
            if (!sink_->Has(parent_revision_id)) {
                return Fail(error, "parent revision is not available: it is not in the store");
            }
            parent.revision_id = known_parent->revision_id;
            parent.schema = known_parent->schema;
            parent.sequence = known_parent->sequence;
        } else if (!Load(parent_revision_id, nullptr, &parent, error)) {
            return Fail(error, "parent revision is not available: " +
                                   (error ? *error : std::string("unknown error")));
        }
        if (parent.sequence == std::numeric_limits<std::uint64_t>::max())
            return Fail(error, "parent revision sequence is exhausted");
        revision.sequence = parent.sequence + 1;
        if (parent.schema != revision.schema) {
            // Migrating the parent needs its full document, not just the summary.
            if (summarised && !Load(parent_revision_id, nullptr, &parent, error)) {
                return Fail(error, "cannot load the prior schema revision: " +
                                       (error ? *error : std::string("unknown error")));
            }
            // File sinks make an independent backup before accepting a put;
            // this also refuses noncanonical or damaged older stored bytes.
            if (!sink_->Put(parent_revision_id, RevisionToJson(parent), error))
                return Fail(error, "cannot retain the prior schema revision: " +
                                       (error ? *error : std::string("unknown error")));
            revision.migration = {{"kind", "schema_upgrade"}, {"from_schema", parent.schema},
                                  {"from_revision", parent_revision_id}, {"details", migration}};
        }
    }

    // The stored document is built as canonical text straight from the bundle, so the
    // bundle is never copied into a second tree just to be encoded.
    revision.bundle = nlohmann::json::object();
    // Split form: every layer body becomes a content addressed blob, written only when
    // that digest is not stored yet, and the revision is a manifest over them. A reopen
    // changes no layer at all, and an edit rewrites only the layers it touched.
    revision.schema = kRevisionBlobSchema;
    std::map<IrLayer, std::string> blob_refs;
    for (const IrLayer layer : AllLayers()) {
        const LayerEnvelope* envelope = bundle.Find(layer);
        if (envelope == nullptr) continue;
        // The blob is the envelope's canonical text, named by its own digest: unchanged
        // layers keep their bytes, so a publish writes only what it changed.
        //
        // A layer that carries its digest and whose blob is already stored needs neither its
        // text nor a second hash -- the reference *is* the digest. Without this short cut a
        // publish would still dump 30 MB just to name bytes that are already on disk, which
        // is what carrying a layer forward is meant to avoid.
        std::string ref;
        if (!envelope->cached_digest.empty() && sink_->Has(envelope->cached_digest)) {
            ref = envelope->cached_digest;
            blob_refs[layer] = ref;
            continue;
        }
        const std::string body_text = EnvelopeCanonicalText(*envelope);
        ref = DigestOfCanonicalJson(body_text);
        blob_refs[layer] = ref;
        if (sink_->Has(ref)) continue;
        if (!sink_->PutCanonical(ref, body_text, error)) return false;
    }
    // The digest identifies the very bytes that get stored, so the text is built once
    // and used both to name the revision and to write it.
    // The blocks the synthesis manifest names travel before the revision that names them.
    // A block that is already stored -- every block but the one that moved -- costs a Has().
    for (const auto& [block_digest, block_text] : bundle.graph_blocks) {
        if (sink_->Has(block_digest)) continue;
        if (!sink_->PutCanonical(block_digest, block_text, error)) return false;
    }
    std::string canonical = ManifestCanonicalText(revision, bundle, layer_digests, blob_refs);
    revision.revision_id = DigestOfCanonicalJson(canonical);

    std::string revision_error;
    if (!ValidateRevision(revision, &revision_error, &bundle)) {
        return Fail(error, "refusing to store an invalid revision: " + revision_error);
    }
    if (!sink_->PutCanonical(revision.revision_id, canonical, error)) return false;
    log_.push_back(revision.revision_id);
    if (revision_id) *revision_id = revision.revision_id;
    if (stored) *stored = std::move(revision);
    if (error) error->clear();
    return true;
}

bool IrRevisionStore::Migrate(const std::string& revision_id, std::string* migrated_id,
                              std::string* error) {
    LayeredIrBundle bundle;
    IrRevision revision;
    if (!Load(revision_id, &bundle, &revision, error)) return false;
    // Already in the current (split) form: the migration is the identity.
    if (revision.schema == kRevisionBlobSchema) {
        if (migrated_id) *migrated_id = revision_id;
        if (error) error->clear();
        return true;
    }
    // The inline forms are read as they are and re-stored in the split form; the old
    // document is retained as the parent and the semantic content does not change.
    if (revision.schema != kRevisionSchema && revision.schema != kPreviousRevisionSchema)
        return Fail(error, "no migration exists for the revision schema");
    return Commit(bundle, revision_id, "schema_upgrade", migrated_id, error);
}

bool IrRevisionStore::LoadSummary(const std::string& revision_id, IrRevision* revision,
                                  std::string* error) const {
    if (!sink_) return Fail(error, "revision store has no sink");
    nlohmann::json document;
    bool verified = false;
    if (!sink_->Get(revision_id, &document, error, &verified)) return false;
    if (!verified && JsonDigest(document) != revision_id) {
        return Fail(error, "stored revision bytes do not match the requested revision id");
    }
    if (document.value("schema", std::string{}) != kRevisionBlobSchema) {
        // Inline forms carry their bodies, so reading them is already the whole check.
        IrRevision loaded;
        if (!Load(revision_id, nullptr, &loaded, error)) return false;
        if (revision) *revision = std::move(loaded);
        return true;
    }
    if (!document.contains("schema_generation") ||
        !document.at("schema_generation").is_number_integer() ||
        document.at("schema_generation") != 3) {
        return Fail(error, "revision schema generation is invalid");
    }
    const auto bundle = document.find("bundle");
    if (bundle == document.end() || !bundle->is_object()) {
        return Fail(error, "split revision carries no bundle manifest");
    }
    if (bundle->value("schema", std::string{}) != kBundleBlobSchema) {
        return Fail(error, "split revision names an unsupported bundle schema");
    }
    const auto layers = bundle->find("layers");
    if (layers == bundle->end() || !layers->is_array()) {
        return Fail(error, "split revision carries no layer list");
    }
    std::map<std::string, std::string> digests;
    std::map<std::string, std::string> refs;
    for (const auto& entry : *layers) {
        if (!entry.is_object()) return Fail(error, "split revision has a malformed layer entry");
        const std::string name = entry.value("layer", std::string{});
        IrLayer layer = IrLayer::source;
        if (!ParseLayer(name, &layer)) return Fail(error, "split revision names an unknown layer");
        if (digests.count(name) != 0) return Fail(error, "split revision repeats a layer");
        const std::string tag = entry.value("schema", std::string{});
        const auto& accepted = LayerSchemaTags(layer);
        if (std::find(accepted.begin(), accepted.end(), tag) == accepted.end()) {
            return Fail(error, "layer schema mismatch: '" + name + "'");
        }
        if (entry.value("owner", std::string{}).empty())
            return Fail(error, "layer envelope names no authoritative owner");
        if (entry.value("producer_stage", std::string{}).empty())
            return Fail(error, "layer envelope names no producer stage");
        const std::string digest = entry.value("digest", std::string{});
        const std::string ref = entry.value("ref", std::string{});
        if (digest.size() != 64 || ref.size() != 64) {
            return Fail(error, "split revision has a layer without a digest or blob reference");
        }
        digests[name] = digest;
        refs[name] = ref;
    }
    if (digests.size() != AllLayers().size()) {
        return Fail(error, "split revision does not carry every layer");
    }
    // The recorded table has to agree with the entries, and the three derived digests are
    // functions of these six values alone, so the manifest can be checked in full here.
    LayeredIrBundle identity;
    identity.snapshot_id = bundle->value("snapshot_id", std::string{});
    identity.config_digest = bundle->value("config_digest", std::string{});
    if (identity.snapshot_id.empty() || identity.config_digest.empty()) {
        return Fail(error, "split revision names no snapshot or configuration");
    }
    if (LayoutDigestFrom(digests) != document.value("layout_digest", std::string{})) {
        return Fail(error, "split revision layout digest does not match its layers");
    }
    if (SemanticDigestFrom(identity, digests) != document.value("semantic_digest", std::string{})) {
        return Fail(error, "split revision semantic digest does not match its layers");
    }
    if (BundleDigestFrom(identity, digests) != document.value("bundle_digest", std::string{})) {
        return Fail(error, "split revision bundle digest does not match its layers");
    }
    if (bundle->value("layout_digest", std::string{}) !=
            document.value("layout_digest", std::string{}) ||
        bundle->value("semantic_digest", std::string{}) !=
            document.value("semantic_digest", std::string{})) {
        return Fail(error, "split revision bundle disagrees with the revision digests");
    }
    const auto recorded = document.find("layer_digests");
    if (recorded != document.end() && recorded->is_object()) {
        for (const IrLayer layer : AllLayers()) {
            const std::string name = LayerName(layer);
            const auto found = recorded->find(name);
            if (found != recorded->end() && found->is_string() &&
                found->get<std::string>() != digests[name]) {
                return Fail(error, "split revision layer digest table does not match its layers");
            }
        }
    }
    if (document.value("op", std::string{}).empty()) {
        return Fail(error, "a revision must record the operation that produced it");
    }
    if (revision != nullptr) {
        IrRevision summary;
        summary.schema = kRevisionBlobSchema;
        summary.snapshot_id = identity.snapshot_id;
        summary.config_digest = identity.config_digest;
        summary.semantic_digest = document.value("semantic_digest", std::string{});
        summary.layout_digest = document.value("layout_digest", std::string{});
        summary.bundle_digest = document.value("bundle_digest", std::string{});
        summary.layer_digests = LayerDigestsJson(digests);
        summary.op = document.value("op", std::string{});
        summary.parent_revision_id = document.value("parent_revision_id", std::string{});
        summary.migration = document.value("migration", nlohmann::json(nullptr));
        summary.sequence = document.value("sequence", std::uint64_t{0});
        summary.revision_id = revision_id;
        summary.bundle = *bundle;  // layer references only: no bodies
        *revision = std::move(summary);
    }
    if (error) error->clear();
    return true;
}

bool IrRevisionStore::Load(const std::string& revision_id, LayeredIrBundle* bundle,
                           IrRevision* revision, std::string* error) const {
    if (!sink_) return Fail(error, "revision store has no sink");
    nlohmann::json document;
    bool verified = false;
    if (!sink_->Get(revision_id, &document, error, &verified)) return false;

    // The requested id is the content digest of the stored bytes: a file edited on
    // disk must not load under its old id. A sink that already hashed the bytes
    // against this key has done that work, so it is not repeated here.
    if (!verified && JsonDigest(document) != revision_id) {
        return Fail(error, "stored revision bytes do not match the requested revision id");
    }
    // A split revision is a manifest: pull each layer blob and rebuild exactly the
    // bundle document the inline form carried, so every check below and every caller
    // sees the same thing it always did. Each blob is verified against the digest that
    // named it, which is the same "bytes must hash to their name" guard as before.
    const bool split = document.value("schema", std::string{}) == kRevisionBlobSchema;
    if (split) {
        const auto stored_bundle = document.find("bundle");
        if (stored_bundle == document.end() || !stored_bundle->is_object()) {
            return Fail(error, "split revision carries no bundle manifest");
        }
        const auto layers = stored_bundle->find("layers");
        if (layers == stored_bundle->end() || !layers->is_array()) {
            return Fail(error, "split revision carries no layer list");
        }
        nlohmann::json assembled = {{"config_digest", stored_bundle->value("config_digest", std::string{})},
                                    {"layers", nlohmann::json::array()},
                                    {"layout_digest", stored_bundle->value("layout_digest", std::string{})},
                                    {"schema", kBundleSchema},
                                    {"semantic_digest", stored_bundle->value("semantic_digest", std::string{})},
                                    {"snapshot_id", stored_bundle->value("snapshot_id", std::string{})}};
        for (const auto& entry : *layers) {
            if (!entry.is_object()) return Fail(error, "split revision has a malformed layer entry");
            const std::string ref = entry.value("ref", std::string{});
            const std::string envelope_digest = entry.value("digest", std::string{});
            if (ref.size() != 64 || envelope_digest.size() != 64) {
                return Fail(error, "split revision has a layer without a blob reference or digest");
            }
            nlohmann::json envelope;
            bool blob_verified = false;
            if (!sink_->Get(ref, &envelope, error, &blob_verified)) {
                return Fail(error, "cannot read the stored layer '" +
                                       entry.value("layer", std::string{}) + "': " +
                                       (error ? *error : std::string("unknown error")));
            }
            if (!blob_verified && JsonDigest(envelope) != ref) {
                return Fail(error, "stored layer blob does not match its digest");
            }
            // The bytes must hash to their own name (checked by the sink) and their
            // body must still hash to the envelope digest the manifest records.
            if (EnvelopeDigestFromJson(envelope) != envelope_digest) {
                return Fail(error, "stored layer '" + entry.value("layer", std::string{}) +
                                       "' does not hash to the digest the revision names");
            }
            // A synthesis layer written after block addressing names its graph by a
            // manifest; the blocks are read back here and assembled beside the layers, so
            // every consumer keeps seeing a graph document. Each block is verified against
            // the digest the manifest records for it.
            if (entry.value("layer", std::string{}) == LayerName(IrLayer::synthesis)) {
                const auto body = envelope.find("body");
                if (body != envelope.end() && body->is_object()) {
                    const auto manifest = body->find("graph_ref");
                    if (manifest != body->end() && manifest->is_object() &&
                        manifest->value("schema", std::string{}) == kGraphBlocksSchema) {
                        std::vector<std::pair<std::string, nlohmann::json>> blocks;
                        for (const auto& block : manifest->value("blocks", nlohmann::json::array())) {
                            if (!block.is_object()) {
                                return Fail(error, "a graph block entry is malformed");
                            }
                            const std::string key = block.value("key", std::string{});
                            const std::string ref = block.value("ref", std::string{});
                            const std::string digest = block.value("digest", std::string{});
                            if (key.empty() || ref.size() != 64 || digest.size() != 64) {
                                return Fail(error, "a graph block entry is incomplete");
                            }
                            nlohmann::json document;
                            if (!sink_->Get(ref, &document, error)) {
                                return Fail(error, "cannot read graph block '" + key + "'");
                            }
                            if (JsonDigest(document) != digest) {
                                return Fail(error, "graph block '" + key +
                                                       "' does not match the digest the revision names");
                            }
                            std::string read_key;
                            nlohmann::json value;
                            if (!ReadGraphBlockDocument(document, &read_key, &value) ||
                                read_key != key) {
                                return Fail(error, "graph block '" + key + "' is not that block");
                            }
                            blocks.emplace_back(key, std::move(value));
                        }
                        nlohmann::json graph;
                        std::string assemble_error;
                        if (!AssembleGraph(blocks, &graph, &assemble_error)) {
                            return Fail(error, "cannot assemble the graph: " + assemble_error);
                        }
                        // Beside the layers, never inside one: the synthesis envelope's bytes
                        // were verified against the manifest and must stay as they are.
                        assembled["graph_resolved"] = std::move(graph);
                    }
                }
            }
            assembled["layers"].push_back(std::move(envelope));
        }
        document["bundle"] = std::move(assembled);
    }
    IrRevision parsed;
    if (!RevisionFromJsonMove(std::move(document), &parsed, error)) return false;
    parsed.revision_id = revision_id;
    std::string revision_error;
    // The id was checked against the bytes above, and for a split revision it names the
    // manifest, not the reassembled document.
    if (!ValidateRevision(parsed, &revision_error, nullptr, true)) {
        return Fail(error, "stored revision is corrupt: " + revision_error);
    }
    if (revision) *revision = parsed;
    if (bundle) {
        try {
            *bundle = parsed.bundle.get<LayeredIrBundle>();
        } catch (const std::exception& exception) {
            return Fail(error, std::string("stored bundle does not decode: ") + exception.what());
        }
    }
    if (error) error->clear();
    return true;
}

// ---------------------------------------------------------------------------
// Persistent references
// ---------------------------------------------------------------------------

bool RevisionContainsObject(const IrRevision& revision, const std::string& stable_id,
                            IrLayer* layer) {
    if (stable_id.empty()) return false;
    const auto layers = revision.bundle.find("layers");
    if (layers == revision.bundle.end() || !layers->is_array()) return false;
    for (const auto& envelope : *layers) {
        if (!envelope.is_object()) continue;
        IrLayer current = IrLayer::source;
        if (!ParseLayer(envelope.value("layer", std::string{}), &current)) continue;
        const auto body = envelope.find("body");
        if (body == envelope.end() || !body->is_object()) continue;
        const auto identities = body->find(LayerIdentityKey(current));
        if (identities == body->end() || !identities->is_array()) continue;
        for (const auto& entry : *identities) {
            if (!entry.is_object()) continue;
            if (entry.value("id", std::string{}) != stable_id) continue;
            if (layer) *layer = current;
            return true;
        }
    }
    return false;
}

bool ValidatePersistedRef(const ObjectRef& ref, const IrRevision& revision,
                          const std::string& config_digest, std::string* error) {
    std::string ref_error;
    if (!ValidateObjectRef(ref, &ref_error)) return Fail(error, ref_error);
    std::string revision_error;
    // The revision came from Load, which checked its bytes against the id it was read
    // under; for a split revision that id names the manifest, not the /1 rendering.
    if (!ValidateRevision(revision, &revision_error, nullptr, true)) {
        return Fail(error, "the revision the reference names is not valid: " + revision_error);
    }
    if (ref.snapshot_id != revision.snapshot_id) {
        return Fail(error, "the reference names a different snapshot than the revision");
    }
    if (ref.config_digest != config_digest) {
        return Fail(error, "the reference names a different configuration");
    }
    if (config_digest != revision.config_digest) {
        return Fail(error, "the revision was produced under a different configuration");
    }
    if (ref.revision != revision.sequence) {
        return Fail(error, "the reference names revision " + std::to_string(ref.revision) +
                               " but the revision is " + std::to_string(revision.sequence));
    }
    IrLayer layer = IrLayer::source;
    if (!RevisionContainsObject(revision, ref.stable_id, &layer)) {
        return Fail(error, "the referenced object is not present in the revision");
    }
    // Mere occurrence of an id in a layer is insufficient to prove its kind,
    // parent or old value. Resolve only graph objects that carry that evidence.
    if (!ref.instance_path.empty() || !ref.specialization_id.empty() || !ref.bit_range.is_null())
        return Fail(error, "this instance or bit scope has no verifiable old-value evidence");
    LayeredIrBundle bundle;
    try {
        bundle = revision.bundle.get<LayeredIrBundle>();
        // The graph may live inside the synthesis layer or be assembled from its blocks;
        // Graph() answers both, so reference validation does not care which form is stored.
        const nlohmann::json* graph = bundle.Graph();
        if (graph == nullptr)
            return Fail(error, "the revision has no authoritative graph for reference validation");
        std::vector<std::string> tables;
        if (ref.kind == "definition") tables = {"defs"};
        else if (ref.kind == "instance") tables = {"instances"};
        else if (ref.kind == "declaration") tables = {"ports", "nets"};
        else if (ref.kind == "expression") tables = {"exprs"};
        else if (ref.kind == "use_site") tables = {"usesites"};
        else return Fail(error, "this reference kind has no authoritative graph representation");
        const nlohmann::json* matched = nullptr;
        std::string matched_table;
        for (const auto& table : tables) {
            const auto entries = graph->find(table);
            if (entries == graph->end() || !entries->is_array()) continue;
            for (const auto& entry : *entries) {
                if (!entry.is_object() || entry.value("id", std::string{}) != ref.stable_id) continue;
                if (matched) return Fail(error, "the reference identity is ambiguous");
                matched = &entry;
                matched_table = table;
            }
        }
        if (!matched) return Fail(error, "the reference kind does not match a graph object");
        bool scoped = ref.kind == "definition" && ref.stable_id == ref.definition_id;
        if (matched->value("parent", std::string{}) == ref.definition_id) scoped = true;
        if (matched_table == "ports") {
            const auto definitions = graph->find("defs");
            if (definitions != graph->end() && definitions->is_array()) {
                for (const auto& definition : *definitions) {
                    if (!definition.is_object() || definition.value("id", std::string{}) != ref.definition_id) continue;
                    const auto ports = definition.find("ports");
                    if (ports == definition.end() || !ports->is_array()) continue;
                    for (const auto& port : *ports) if (port == ref.stable_id) scoped = true;
                }
            }
        }
        if (!scoped) return Fail(error, "the referenced object is not in the requested definition");
        if (JsonDigest(*matched) != ref.expected_old_value_digest)
            return Fail(error, "the referenced object no longer has the expected old value");
    } catch (const std::exception& exception) {
        return Fail(error, std::string("cannot validate reference evidence: ") + exception.what());
    }
    if (error) error->clear();
    return true;
}

// ---------------------------------------------------------------------------
// Legacy schemas
// ---------------------------------------------------------------------------

const std::vector<LegacySchema>& KnownLegacySchemas() {
    static const std::vector<LegacySchema> schemas = {
        {"sigflow.sgraph-snapshot/1", IrLayer::source,
         "frozen project snapshot manifest written by the graph-edit engine",
         {"manifest contains file names and digests, not file contents or parsed source IR",
          "include resolution is recorded but not re-checked"}},
        {"sigflow.sgraph-cpp-session-store/1", IrLayer::edit,
         "persisted single-graph C++ session (operations, redo stack, layout)",
         {"draft edits are imported verbatim and not re-validated",
          "layout is kept separate from the semantic digest"}},
        {"sigflow.sgraph-cpp-revision/1", IrLayer::synthesis,
         "legacy API revision token",
         {"a revision token does not contain a netlist or per-layer digests"}},
        {"sigflow.sgraph-revision/1", IrLayer::edit,
         "legacy content-addressed session history record",
         {"draft operations are retained without being revalidated against the current graph"}},
        {"sigflow.seir-view/0.1", IrLayer::relation,
         "read-only structural projection from the seir-core prototype",
         {"nodes and edges only; no synthesis cells",
          "prototype identity is uuid5(snapshot, path) and is not cross-version stable"}},
    };
    return schemas;
}

const LegacySchema* FindLegacySchema(const std::string& schema) {
    for (const auto& entry : KnownLegacySchemas()) {
        if (entry.schema == schema) return &entry;
    }
    return nullptr;
}

bool ImportLegacyDocument(const nlohmann::json& document, const std::string& owner,
                          LegacyImport* result, std::string* error) {
    if (!result) return Fail(error, "no import output");
    if (!document.is_object()) return Fail(error, "legacy document must be a JSON object");
    const auto schema_field = document.find("schema");
    if (schema_field == document.end() || !schema_field->is_string())
        return Fail(error, "legacy document names no valid schema");
    const std::string schema = schema_field->get<std::string>();
    if (schema.empty()) return Fail(error, "legacy document names no schema");
    const LegacySchema* known = FindLegacySchema(schema);
    if (!known) {
        return Fail(error, "unsupported legacy schema '" + schema +
                               "'; refusing to import it as if it were understood");
    }
    if (owner.empty()) return Fail(error, "import requires an owner id");
    const auto field_is = [&](const char* key, nlohmann::json::value_t type) {
        const auto field = document.find(key);
        return field != document.end() && field->type() == type;
    };
    if (schema == "sigflow.seir-view/0.1" &&
        (!field_is("version", nlohmann::json::value_t::string) ||
         !field_is("nodes", nlohmann::json::value_t::array) ||
         !field_is("edges", nlohmann::json::value_t::array)))
        return Fail(error, "legacy SEIR view is missing version, nodes or edges");
    if (schema == "sigflow.sgraph-snapshot/1" &&
        (!field_is("id", nlohmann::json::value_t::string) ||
         !field_is("files", nlohmann::json::value_t::array)))
        return Fail(error, "legacy snapshot is missing id or files");
    if ((schema == "sigflow.sgraph-cpp-session-store/1" ||
         schema == "sigflow.sgraph-revision/1") &&
        (!field_is("snapshot_id", nlohmann::json::value_t::string) ||
         !field_is("ops", nlohmann::json::value_t::array) ||
         !field_is("redo", nlohmann::json::value_t::array)))
        return Fail(error, "legacy session is missing snapshot_id, ops or redo");
    if (schema == "sigflow.sgraph-cpp-revision/1" &&
        (!field_is("snapshot_id", nlohmann::json::value_t::string) ||
         !document.contains("draft_revision") ||
         !(document.at("draft_revision").is_number_unsigned() ||
           (document.at("draft_revision").is_number_integer() &&
            document.at("draft_revision").get<std::int64_t>() >= 0)) ||
         !field_is("candidate_hash", nlohmann::json::value_t::string)))
        return Fail(error, "legacy revision token is missing required fields");

    LegacyImport parsed;
    parsed.schema = schema;
    parsed.target_layer = known->target_layer;
    parsed.owner = owner;
    parsed.document_digest = JsonDigest(document);
    parsed.read_only = true;
    parsed.limitations = known->limitations;
    parsed.body = nlohmann::json::object();
    parsed.body["layer"] = LayerName(known->target_layer);
    parsed.body["legacy_schema"] = schema;
    parsed.body["legacy_owner"] = owner;
    parsed.body["legacy_read_only"] = true;
    parsed.body["legacy_document_digest"] = parsed.document_digest;
    parsed.body["legacy_description"] = known->description;
    parsed.body["legacy_limitations"] = known->limitations;
    parsed.body["legacy_document"] = document;
    parsed.ok = true;
    *result = std::move(parsed);
    if (error) error->clear();
    return true;
}

bool RecordLegacyImport(const LegacyImport& import, LayeredIrBundle* bundle,
                        std::string* error) {
    if (!bundle) return Fail(error, "no bundle output");
    if (!import.ok) return Fail(error, "the legacy import did not succeed");
    if (!import.read_only) return Fail(error, "a legacy import must stay read-only");
    const auto document = import.body.find("legacy_document");
    if (document == import.body.end()) return Fail(error, "the legacy document is missing");
    LegacyImport checked;
    if (!ImportLegacyDocument(*document, import.owner, &checked, error)) return false;
    if (checked.schema != import.schema || checked.target_layer != import.target_layer ||
        checked.document_digest != import.document_digest || checked.body != import.body ||
        checked.limitations != import.limitations)
        return Fail(error, "legacy import evidence does not match the preserved document");
    LayeredIrBundle candidate = *bundle;
    LayerEnvelope* edit = candidate.Find(IrLayer::edit);
    if (!edit) return Fail(error, "the bundle has no edit layer to record the import in");

    nlohmann::json imports = nlohmann::json::array();
    const auto existing = edit->body.find("legacy_imports");
    if (existing != edit->body.end()) {
        if (!existing->is_array()) return Fail(error, "edit layer legacy_imports is malformed");
        imports = *existing;
    }
    for (const auto& entry : imports) {
        if (entry.value("legacy_document_digest", std::string{}) == import.document_digest) {
            return Fail(error, "this legacy document is already recorded in the bundle");
        }
    }
    nlohmann::json record = import.body;
    record["id"] = ScopedObjectId("legacy_import",
                                  {import.schema, import.document_digest, import.owner});
    imports.push_back(std::move(record));
    edit->body["legacy_imports"] = std::move(imports);

    std::string bundle_error;
    if (!ValidateBundle(candidate, &bundle_error)) {
        return Fail(error, "recording the import broke the bundle: " + bundle_error);
    }
    *bundle = std::move(candidate);
    if (error) error->clear();
    return true;
}

bool MigrateDocument(const nlohmann::json& source, const std::string& to_schema,
                     nlohmann::json* target, std::string* error) {
    if (!target) return Fail(error, "no migration output");
    if (!source.is_object()) return Fail(error, "document must be a JSON object");
    const auto schema = source.find("schema");
    if (schema == source.end() || !schema->is_string())
        return Fail(error, "document names no valid schema");
    const std::string from_schema = schema->get<std::string>();
    if (from_schema.empty()) return Fail(error, "document names no schema");
    if (from_schema == to_schema) {
        try {
            bool recognized = false;
            for (const IrLayer layer : AllLayers()) {
                if (from_schema == LayerSchemaTag(layer)) {
                    const LayerEnvelope envelope = source.get<LayerEnvelope>();
                    if (envelope.layer != layer) return Fail(error, "layer schema mismatch");
                    recognized = true;
                    break;
                }
            }
            if (from_schema == "sigflow.ir/bundle/1") {
                (void)source.get<LayeredIrBundle>();
                recognized = true;
            } else if (from_schema == kRevisionSchema || from_schema == kPreviousRevisionSchema) {
                IrRevision revision;
                if (!RevisionFromJson(source, &revision, error)) return false;
                revision.revision_id = JsonDigest(source);
                if (!ValidateRevision(revision, error)) return false;
                recognized = true;
            }
            if (!recognized) return Fail(error, "unsupported identity migration schema '" + from_schema + "'");
        } catch (const std::exception& exception) {
            return Fail(error, std::string("invalid migration document: ") + exception.what());
        }
        *target = source;
        if (error) error->clear();
        return true;
    }
    const LegacySchema* known = FindLegacySchema(from_schema);
    if (!known) {
        return Fail(error, "no migration from '" + from_schema + "' to '" + to_schema + "'");
    }
    if (to_schema != LayerSchemaTag(known->target_layer) &&
        to_schema != "sigflow.ir/bundle/1") {
        return Fail(error, "legacy schema '" + from_schema + "' migrates to '" +
                               LayerSchemaTag(known->target_layer) +
                               "', not to '" + to_schema + "'");
    }
    return Fail(error, "legacy document cannot be converted directly to a valid '" +
                           to_schema + "'; use the explicit read-only legacy importer");
}

}  // namespace sigflow::graph_edit::u2

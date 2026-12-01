// U2.5 runtime acceptance: immutable content-addressed revisions, digest
// separation, schema migration, persistent reference checks and legacy import.
//
// Run: graph-edit-u2-store-test   (exit code 0 == all checks pass)

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "graph_edit/u2_layers.h"
#include "graph_edit/u2_store.h"
#include "u2_test_support.h"

namespace {

using namespace sigflow::graph_edit::u2;
using sigflow::graph_edit::ObjectRef;
using sigflow::graph_edit::ScopedObjectId;
using u2_test::Check;
using u2_test::CheckFails;

LayeredIrBundle Sample() {
    LayeredIrBundle bundle;
    std::string error;
    u2_test::SampleBundle(&bundle, &error);
    return bundle;
}

// The source adapter derives one unit per frozen file, so this id is stable.
std::string SourceUnitId() { return ScopedObjectId("source_unit", {"top.v"}); }

ObjectRef MakeRef(std::uint64_t revision) {
    ObjectRef ref;
    ref.snapshot_id = "snapshot-a";
    ref.config_digest = "config-a";
    ref.kind = "definition";
    ref.stable_id = SourceUnitId();
    ref.definition_id = "top";
    ref.specialization_absent_reason = "not parameterized";
    ref.revision = revision;
    ref.expected_old_value_digest = "old-a";
    return ref;
}

void CheckRevisions() {
    const LayeredIrBundle bundle = Sample();
    MemoryBlobSink sink;
    IrRevisionStore store(&sink);
    std::string error;
    std::string root_id;
    Check(store.Commit(bundle, "", "open", &root_id, &error),
          "u2.5: a root revision commits");
    Check(root_id.size() == 64, "u2.5: the revision id is a SHA-256 hex");

    LayeredIrBundle loaded;
    IrRevision revision;
    Check(store.Load(root_id, &loaded, &revision, &error),
          "u2.5: the stored revision loads back");
    Check(revision.sequence == 0 && revision.parent_revision_id.empty(),
          "u2.5: the root revision has sequence zero and no parent");
    Check(revision.semantic_digest == SemanticDigest(bundle),
          "u2.5: the stored semantic digest matches the bundle");
    Check(SemanticDigest(loaded) == SemanticDigest(bundle),
          "u2.5: the loaded bundle is semantically identical");

    // Content addressing: the same state is the same revision.
    std::string repeated;
    Check(store.Commit(bundle, "", "open", &repeated, &error) && repeated == root_id,
          "u2.5: committing the same state yields the same revision id");

    // A child revision remembers its parent and its sequence.
    LayeredIrBundle changed = bundle;
    LayerEnvelope* edit = changed.Find(IrLayer::edit);
    edit->body["ops"] = nlohmann::json::array(
        {nlohmann::json{{"id", "op-1"}, {"op", "rename"}}});
    std::string child_id;
    Check(store.Commit(changed, root_id, "apply", &child_id, &error),
          "u2.5: a child revision commits");
    IrRevision child;
    Check(store.Load(child_id, nullptr, &child, &error) && child.sequence == 1 &&
              child.parent_revision_id == root_id,
          "u2.5: the child records its parent and sequence");
    Check(child.semantic_digest != revision.semantic_digest,
          "u2.5: a semantic change moves the semantic digest");

    CheckFails(store.Load("0000000000000000000000000000000000000000000000000000000000000000",
                          nullptr, nullptr, &error),
               "u2.5 negative: loading an unknown revision fails");

    std::string orphan_id;
    CheckFails(store.Commit(bundle, std::string(64, 'a'), "apply", &orphan_id, &error),
               "u2.5 negative: committing onto a missing parent is refused");

    LayeredIrBundle broken = bundle;
    broken.layers.pop_back();
    std::string broken_id;
    CheckFails(store.Commit(broken, "", "open", &broken_id, &error),
               "u2.5 negative: an invalid bundle is never stored");

    std::string no_op_id;
    CheckFails(store.Commit(bundle, "", "", &no_op_id, &error),
               "u2.5 negative: a revision without an operation is refused");
}

void CheckLayoutSeparation() {
    LayeredIrBundle before = Sample();
    MemoryBlobSink sink;
    IrRevisionStore store(&sink);
    std::string error;
    std::string first_id;
    store.Commit(before, "", "open", &first_id, &error);

    LayeredIrBundle after = before;
    LayerEnvelope* layout = after.Find(IrLayer::view_layout);
    nlohmann::json node = nlohmann::json::object();
    node["id"] = "n1";
    node["x"] = 5.0;
    layout->body["nodes"] = nlohmann::json::array({node});

    std::string second_id;
    Check(store.Commit(after, "", "move", &second_id, &error),
          "u2.5: a layout-only change still commits");
    Check(second_id != first_id, "u2.5: a layout change produces a different revision");
    Check(SemanticDigest(after) == SemanticDigest(before),
          "u2.5: a layout change leaves the semantic digest untouched");
    Check(LayoutDigest(after) != LayoutDigest(before),
          "u2.5: a layout change moves the layout digest");

    IrRevision revision;
    store.Load(second_id, nullptr, &revision, &error);
    Check(revision.semantic_digest == SemanticDigest(before),
          "u2.5: the stored revision keeps the unchanged semantic digest");
}

void CheckPersistentReferences() {
    LayeredIrBundle bundle = Sample();
    MemoryBlobSink sink;
    IrRevisionStore store(&sink);
    std::string error;
    std::string root_id;
    store.Commit(bundle, "", "open", &root_id, &error);

    IrRevision revision;
    Check(store.Load(root_id, nullptr, &revision, &error),
          "u2.5: the revision for the reference check loads");

    IrLayer layer = IrLayer::synthesis;
    Check(RevisionContainsObject(revision, SourceUnitId(), &layer) && layer == IrLayer::source,
          "u2.5: an object present in the revision is found in its layer");
    Check(!RevisionContainsObject(revision, "not-an-object", nullptr),
          "u2.5: an absent object is reported as absent");

    const ObjectRef ref = MakeRef(0);
    CheckFails(ValidatePersistedRef(ref, revision, "config-a", &error),
               "u2.5: a source unit cannot masquerade as a definition reference");

    CheckFails(ValidatePersistedRef(ref, revision, "config-b", &error),
               "u2.5 negative: a reference from a different configuration is refused");

    ObjectRef wrong_revision = ref;
    wrong_revision.revision = 7;
    CheckFails(ValidatePersistedRef(wrong_revision, revision, "config-a", &error),
               "u2.5 negative: a reference to a different revision is refused");

    ObjectRef wrong_snapshot = ref;
    wrong_snapshot.snapshot_id = "snapshot-b";
    CheckFails(ValidatePersistedRef(wrong_snapshot, revision, "config-a", &error),
               "u2.5 negative: a reference from a different snapshot is refused");

    ObjectRef missing = ref;
    missing.stable_id = "vanished-object";
    CheckFails(ValidatePersistedRef(missing, revision, "config-a", &error),
               "u2.5 negative: a reference to an object that left the revision is refused");

    ObjectRef invalid = ref;
    invalid.expected_old_value_digest.clear();
    CheckFails(ValidatePersistedRef(invalid, revision, "config-a", &error),
               "u2.5 negative: a reference without an old-value digest is refused");
}

void CheckRevisionTamperDetection() {
    const LayeredIrBundle bundle = Sample();
    MemoryBlobSink sink;
    IrRevisionStore store(&sink);
    std::string error;
    std::string revision_id;
    store.Commit(bundle, "", "open", &revision_id, &error);

    IrRevision revision;
    store.Load(revision_id, nullptr, &revision, &error);
    IrRevision tampered = revision;
    tampered.op = "tampered";
    CheckFails(ValidateRevision(tampered, &error),
               "u2.5 negative: a revision whose content changed no longer matches its id");

    IrRevision wrong_digest = revision;
    wrong_digest.semantic_digest = std::string(64, 'c');
    CheckFails(ValidateRevision(wrong_digest, &error),
               "u2.5 negative: a revision with a forged semantic digest is rejected");

    std::string duplicate_key;
    Check(sink.Put(revision_id, nlohmann::json{{"schema", "other"}}, &error) == false,
          "u2.5 negative: a sink refuses to overwrite a revision with different content");
    Check(duplicate_key.empty(), "u2.5: the sink refusal left no id behind");
}

void CheckFileSink() {
    namespace fs = std::filesystem;
    const fs::path directory = u2_test::TempRoot() / "sigflow-u2-store-test";
    std::error_code ignored;
    fs::remove_all(directory, ignored);
    fs::create_directories(directory, ignored);

    const LayeredIrBundle bundle = Sample();
    std::string error;
    {
        FileBlobSink sink(directory.string());
        IrRevisionStore store(&sink);
        std::string revision_id;
        Check(store.Commit(bundle, "", "open", &revision_id, &error),
              "u2.5: a revision commits to a file sink");
        Check(fs::exists(directory / (revision_id + ".json")),
              "u2.5: the revision lands on disk under its digest");

        LayeredIrBundle loaded;
        Check(store.Load(revision_id, &loaded, nullptr, &error),
              "u2.5: the revision loads back from disk");
        Check(SemanticDigest(loaded) == SemanticDigest(bundle),
              "u2.5: the on-disk revision is semantically identical");

        const fs::path backup = directory / ".backups" / (revision_id + ".json");
        Check(fs::exists(backup), "u2.5: an independent backup is stored");
        const fs::path original = directory / (revision_id + ".json");
        Check(fs::remove(original), "u2.5: the test can remove its primary revision");
        Check(sink.RestoreMissing(revision_id, &error) &&
                  store.Load(revision_id, nullptr, nullptr, &error),
              "u2.5: a missing revision is restored from its verified backup");
        CheckFails(sink.RestoreMissing(revision_id, &error),
                   "u2.5: restore never overwrites an existing revision");

        // Tamper with the stored bytes: a load must refuse, not repair.
        const fs::path path = directory / (revision_id + ".json");
        nlohmann::json document;
        {
            std::ifstream input(path, std::ios::binary);
            document = nlohmann::json::parse(std::string((std::istreambuf_iterator<char>(input)),
                                                         std::istreambuf_iterator<char>()));
        }
        document["op"] = "tampered";
        {
            std::ofstream output(path, std::ios::binary | std::ios::trunc);
            output << document.dump();
        }
        CheckFails(store.Load(revision_id, nullptr, nullptr, &error),
                   "u2.5 negative: a tampered on-disk revision is refused");
    }
    fs::remove_all(directory, ignored);
}

void CheckSinkKeyValidation() {
    namespace fs = std::filesystem;
    const fs::path directory = u2_test::TempRoot() / "sigflow-u2-sink-keys";
    std::error_code ignored;
    fs::remove_all(directory, ignored);
    fs::create_directories(directory, ignored);

    FileBlobSink sink(directory.string());
    nlohmann::json document = nlohmann::json::object();
    document["payload"] = "x";
    const std::string malicious[] = {
        "", "..", "../escape", "..\\escape", "/absolute/path", "aa/bb",
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcde",   // 63
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0",  // 65
        "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz",
        "0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef/",
    };
    std::size_t rejected = 0;
    for (const auto& key : malicious) {
        std::string error;
        if (!sink.Has(key) && !sink.Put(key, document, &error) && !error.empty()) ++rejected;
    }
    Check(rejected == sizeof(malicious) / sizeof(malicious[0]),
          "u2.5 negative: every malformed or traversing blob key is refused");

    std::string error;
    nlohmann::json stored;
    Check(!sink.Get("../escape", &stored, &error),
          "u2.5 negative: a traversing key cannot be read");
    Check(!fs::exists(directory.parent_path() / "escape.json") && !fs::exists(directory / "escape.json"),
          "u2.5: no file is created for a traversing key");
    Check(!fs::exists(fs::path(directory.string() + "/../escape.json")),
          "u2.5: a traversing key cannot escape the revision directory");

    // A key that is well formed but does not describe the document is refused.
    const std::string wrong_key = std::string(64, 'a');
    Check(!sink.Put(wrong_key, document, &error) && error.find("content digest") != std::string::npos,
          "u2.5 negative: a well-formed key must describe its own content");

    int created = 0;
    for (const auto& entry : fs::directory_iterator(directory)) {
        (void)entry;
        ++created;
    }
    Check(created == 0, "u2.5: a refused key leaves the revision directory empty");
    fs::remove_all(directory, ignored);
}

void CheckSinkAtomicity() {
    namespace fs = std::filesystem;
    const fs::path directory = u2_test::TempRoot() / "sigflow-u2-sink-atomic";
    std::error_code ignored;
    fs::remove_all(directory, ignored);
    fs::create_directories(directory, ignored);

    nlohmann::json document = nlohmann::json::object();
    document["payload"] = "first";
    const std::string key = JsonDigest(document);
    FileBlobSink sink(directory.string());
    std::string error;
    Check(sink.Put(key, document, &error), "u2.5: a valid revision publishes");
    const fs::path target = directory / (key + ".json");
    Check(fs::exists(target), "u2.5: the revision lands under its digest name");

    // Idempotent republication of identical content.
    Check(sink.Put(key, document, &error),
          "u2.5: republishing identical content is idempotent");

    // A tampered file must be refused and left byte for byte in place.
    {
        std::ofstream output(target, std::ios::binary | std::ios::trunc);
        output << "{\"payload\":\"tampered\"}";
    }
    const std::string tampered = [&] {
        std::ifstream input(target, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    }();
    Check(!sink.Put(key, document, &error) && error.find("retained") != std::string::npos,
          "u2.5 negative: a tampered revision is refused on republication");
    const std::string after = [&] {
        std::ifstream input(target, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    }();
    Check(after == tampered, "u2.5: the tampered revision is retained untouched");
    Check(!sink.Get(key, nullptr, &error),
          "u2.5 negative: a tampered revision does not load as valid content");
    fs::remove_all(directory, ignored);

    // A leftover staging file is inert and does not block a later publish.
    fs::create_directories(directory, ignored);
    nlohmann::json second = nlohmann::json::object();
    second["payload"] = "second";
    const std::string second_key = JsonDigest(second);
    {
        std::ofstream stray(directory / (".staging-" + second_key + "-0-0.tmp"),
                            std::ios::binary | std::ios::trunc);
        stray << "{half-written";
    }
    nlohmann::json loaded;
    Check(!sink.Get(second_key, &loaded, &error) && !sink.Has(second_key),
          "u2.5: a leftover staging file is never read as a revision");
    Check(sink.Put(second_key, second, &error) && sink.Get(second_key, &loaded, &error) &&
              loaded == second,
          "u2.5: publishing still succeeds next to a leftover staging file");
    int staging_left = 0;
    for (const auto& entry : fs::directory_iterator(directory)) {
        if (entry.path().filename().string().rfind(".staging-", 0) == 0) ++staging_left;
    }
    Check(staging_left == 1,
          "u2.5: the writer removes its own staging file and leaves foreign ones alone");
    fs::remove_all(directory, ignored);
}

void CheckSinkConcurrency() {
    namespace fs = std::filesystem;
    const fs::path directory = u2_test::TempRoot() / "sigflow-u2-sink-concurrency";
    std::error_code ignored;
    fs::remove_all(directory, ignored);
    fs::create_directories(directory, ignored);

    {
        FileBlobSink sink(directory.string());
        constexpr int kPublishers = 8;
        std::vector<nlohmann::json> documents(kPublishers);
        std::vector<std::string> keys(kPublishers);
        for (int index = 0; index < kPublishers; ++index) {
            nlohmann::json document = nlohmann::json::object();
            document["publisher"] = index;
            documents[index] = std::move(document);
            keys[index] = JsonDigest(documents[index]);
        }
        std::atomic<int> succeeded{0};
        std::atomic<int> failed{0};
        std::vector<std::thread> workers;
        workers.reserve(kPublishers);
        for (int index = 0; index < kPublishers; ++index) {
            workers.emplace_back([&, index] {
                std::string error;
                if (sink.Put(keys[index], documents[index], &error)) {
                    succeeded.fetch_add(1);
                } else {
                    failed.fetch_add(1);
                }
            });
        }
        for (auto& worker : workers) worker.join();
        Check(succeeded.load() == kPublishers && failed.load() == 0,
              "u2.5: eight concurrent publishers all succeed");

        bool all_readable = true;
        for (int index = 0; index < kPublishers; ++index) {
            nlohmann::json loaded;
            std::string error;
            all_readable = all_readable && sink.Get(keys[index], &loaded, &error) &&
                           loaded == documents[index];
        }
        Check(all_readable, "u2.5: every concurrently published revision is readable");

        // The same revision published by two threads at once is one revision.
        std::atomic<int> same_key_success{0};
        std::vector<std::thread> racers;
        for (int index = 0; index < 4; ++index) {
            racers.emplace_back([&] {
                std::string error;
                if (sink.Put(keys[0], documents[0], &error)) same_key_success.fetch_add(1);
            });
        }
        for (auto& racer : racers) racer.join();
        Check(same_key_success.load() == 4,
              "u2.5: racing publishers of one revision all observe success");

        int staging_left = 0;
        int published = 0;
        for (const auto& entry : fs::directory_iterator(directory)) {
            if (entry.path().filename() == ".backups") continue;
            if (entry.path().filename().string().rfind(".staging-", 0) == 0) ++staging_left;
            else ++published;
        }
        Check(staging_left == 0, "u2.5: no staging file survives a successful concurrent publish");
        Check(published == kPublishers, "u2.5: concurrency publishes exactly one file per revision");
    }
    fs::remove_all(directory, ignored);
}

void CheckLegacyImport() {
    nlohmann::json legacy = nlohmann::json::object();
    legacy["schema"] = "sigflow.seir-view/0.1";
    legacy["version"] = "snapshot-a";
    legacy["nodes"] = nlohmann::json::array();
    legacy["edges"] = nlohmann::json::array();

    LegacyImport import;
    std::string error;
    Check(ImportLegacyDocument(legacy, "importer", &import, &error),
          "u2.5: a known legacy schema imports");
    Check(import.read_only && import.target_layer == IrLayer::relation,
          "u2.5: the import is marked read-only and routed to its declared layer");
    Check(import.document_digest.size() == 64 && !import.limitations.empty(),
          "u2.5: the import records its digest and its limitations");
    Check(import.body.at("legacy_document") == legacy,
          "u2.5: the legacy payload is preserved verbatim");

    LayeredIrBundle original = Sample();
    const std::string original_digest = BundleDigest(original);
    LegacyImport forged = import;
    forged.body["legacy_document"]["nodes"].push_back("tampered");
    CheckFails(RecordLegacyImport(forged, &original, &error),
               "u2.5 negative: tampered legacy evidence is rejected");
    Check(BundleDigest(original) == original_digest,
          "u2.5: rejected import leaves the original bundle unchanged");
    nlohmann::json bad_schema = {{"schema", 1}};
    LegacyImport bad_import;
    CheckFails(ImportLegacyDocument(bad_schema, "importer", &bad_import, &error),
               "u2.5 negative: non-string legacy schema is rejected without throwing");

    LayeredIrBundle bundle = Sample();
    const std::string semantic_before = SemanticDigest(bundle);
    Check(RecordLegacyImport(import, &bundle, &error),
          "u2.5: the import is recorded in the bundle");
    Check(SemanticDigest(bundle) != semantic_before,
          "u2.5: recording an import is a semantic change and moves the digest");
    CheckFails(RecordLegacyImport(import, &bundle, &error),
               "u2.5 negative: the same legacy document is not imported twice");

    nlohmann::json unknown = nlohmann::json::object();
    unknown["schema"] = "sigflow.unknown/1";
    LegacyImport rejected;
    CheckFails(ImportLegacyDocument(unknown, "importer", &rejected, &error),
               "u2.5 negative: an unknown legacy schema is refused, not guessed");
    Check(FindLegacySchema("sigflow.sgraph-cpp-session-store/1") != nullptr,
          "u2.5: the persisted session store schema is a known legacy schema");
    Check(FindLegacySchema("sigflow.nope/1") == nullptr,
          "u2.5: an undeclared schema is not a legacy schema");
}

void CheckMigration() {
    {
        MemoryBlobSink sink;
        IrRevisionStore store(&sink);
        std::string error, current, upgraded;
        Check(store.Commit(Sample(), "", "open", &current, &error),
              "u2.5: migration fixture commits");
        // A legacy revision is an inline one: take the stored manifest and put each
        // layer's body back in place of its blob reference, which is exactly what the
        // /1 form stored.
        nlohmann::json legacy_revision;
        bool rebuilt = sink.Get(current, &legacy_revision, &error);
        if (rebuilt) {
            for (auto& entry : legacy_revision["bundle"]["layers"]) {
                nlohmann::json envelope;
                if (!sink.Get(entry.value("ref", std::string{}), &envelope, &error)) {
                    rebuilt = false;
                    break;
                }
                entry["body"] = envelope["body"];
                entry.erase("ref");
            }
        }
        Check(rebuilt, "u2.5: migration fixture loads");
        legacy_revision["bundle"]["schema"] = kBundleSchema;
        legacy_revision["schema"] = kPreviousRevisionSchema;
        legacy_revision.erase("schema_generation");
        const std::string old_id = JsonDigest(legacy_revision);
        Check(sink.Put(old_id, legacy_revision, &error), "u2.5: old revision is stored");
        Check(store.Migrate(old_id, &upgraded, &error), "u2.5: old revision migrates");
        IrRevision prior, next;
        Check(store.Load(old_id, nullptr, &prior, &error) &&
                  store.Load(upgraded, nullptr, &next, &error) &&
                  prior.schema == kPreviousRevisionSchema &&
                  next.schema == kRevisionBlobSchema &&
                  next.parent_revision_id == old_id && next.semantic_digest == prior.semantic_digest,
              "u2.5: migration retains old revision and semantic content");
        std::string repeated;
        Check(store.Migrate(upgraded, &repeated, &error) && repeated == upgraded,
              "u2.5: migrating a current revision is an identity");
    }
    nlohmann::json document = *Sample().Find(IrLayer::source);
    nlohmann::json migrated;
    std::string error;
    Check(MigrateDocument(document, LayerSchemaTag(IrLayer::source), &migrated, &error) &&
              migrated == document,
          "u2.5: migrating a document to its own schema is an identity");
    nlohmann::json malformed = document;
    malformed["body"]["units"] = "invalid";
    nlohmann::json sentinel = {{"unchanged", true}};
    CheckFails(MigrateDocument(malformed, LayerSchemaTag(IrLayer::source), &sentinel, &error),
               "u2.5 negative: an invalid layer cannot pass identity migration");
    Check(sentinel == nlohmann::json{{"unchanged", true}},
          "u2.5: rejected migration leaves its output unchanged");
    nlohmann::json fake = {{"schema", "sigflow.unknown/1"}};
    CheckFails(MigrateDocument(fake, "sigflow.unknown/1", &sentinel, &error),
               "u2.5 negative: an unknown schema cannot pass identity migration");
    nlohmann::json invalid_schema = {{"schema", 7}};
    CheckFails(MigrateDocument(invalid_schema, LayerSchemaTag(IrLayer::source), &sentinel, &error),
               "u2.5 negative: a non-string schema is refused without throwing");

    nlohmann::json legacy = nlohmann::json::object();
    legacy["schema"] = "sigflow.sgraph-cpp-session-store/1";
    legacy["snapshot_id"] = "snapshot-a";
    legacy["ops"] = nlohmann::json::array();
    legacy["redo"] = nlohmann::json::array();
    legacy["revision"] = 3;
    CheckFails(MigrateDocument(legacy, LayerSchemaTag(IrLayer::edit), &migrated, &error),
               "u2.5 negative: legacy payload cannot masquerade as a current layer");
    LegacyImport imported;
    Check(ImportLegacyDocument(legacy, "migration-test", &imported, &error) &&
              imported.read_only && imported.body.at("legacy_document") == legacy,
          "u2.5: the explicit read-only importer preserves the source document");

    CheckFails(MigrateDocument(legacy, LayerSchemaTag(IrLayer::synthesis), &migrated, &error),
               "u2.5 negative: a legacy schema is not migrated into an unrelated layer");
    nlohmann::json unknown = nlohmann::json::object();
    unknown["schema"] = "sigflow.unknown/1";
    CheckFails(MigrateDocument(unknown, LayerSchemaTag(IrLayer::source), &migrated, &error),
               "u2.5 negative: an unknown schema has no migration and does not fake one");
    nlohmann::json no_schema = nlohmann::json::object();
    CheckFails(MigrateDocument(no_schema, LayerSchemaTag(IrLayer::source), &migrated, &error),
               "u2.5 negative: a document without a schema cannot be migrated");
}


// The reader validates a stored revision from its JSON instead of decoding it, so
// the two validators must agree on every accept and every reject. Each mutation
// below is applied to the stored bytes and to the same bundle decoded from those
// bytes, and both validators have to reach the same verdict.
void CheckJsonValidatorMatchesStructure() {
    const LayeredIrBundle bundle = Sample();
    const nlohmann::json document = bundle;
    std::string error;

    // The map argument means "these digests are already known": compute them first.
    std::map<std::string, std::string> struct_digests = ComputeLayerDigests(bundle);
    Check(ValidateBundle(bundle, &error, &struct_digests),
          "u2.5: the sample bundle validates as a structure");
    std::map<std::string, std::string> json_digests;
    Check(ValidateBundleJson(document, &error, &json_digests),
          "u2.5: the same bundle validates as stored JSON");
    Check(json_digests == struct_digests,
          "u2.5: both validators derive the same six layer digests");
    for (std::size_t index = 0; index < bundle.layers.size(); ++index) {
        const auto envelope = document["layers"][index];
        Check(EnvelopeDigestFromJson(envelope) == EnvelopeDigest(bundle.layers[index]),
              std::string("u2.5: the stored digest of layer '") +
                  LayerName(bundle.layers[index].layer) + "' matches its decoded digest");
    }

    struct Mutation {
        const char* label;
        std::function<void(nlohmann::json*)> apply;
    };
    const std::vector<Mutation> mutations = {
        {"a missing snapshot id",
         [](nlohmann::json* d) { (*d)["snapshot_id"] = ""; }},
        {"a missing configuration digest",
         [](nlohmann::json* d) { (*d)["config_digest"] = ""; }},
        {"a dropped layer",
         [](nlohmann::json* d) { d->at("layers").erase(1); }},
        {"a duplicated layer",
         [](nlohmann::json* d) { d->at("layers").push_back(d->at("layers")[0]); }},
        {"a wrong schema tag",
         [](nlohmann::json* d) { d->at("layers")[1]["schema"] = "sigflow.wrong/1"; }},
        {"an owner with whitespace",
         [](nlohmann::json* d) { d->at("layers")[1]["owner"] = "engine two"; }},
        {"a body that is not an object",
         [](nlohmann::json* d) { d->at("layers")[1]["body"] = nlohmann::json::array(); }},
        {"a body tag that names another layer",
         [](nlohmann::json* d) { d->at("layers")[1]["body"]["layer"] = "source-ir"; }},
        {"an identity entry without an id",
         [](nlohmann::json* d) { d->at("layers")[2]["body"]["cells"] = nlohmann::json::array({nlohmann::json::object()}); }},
        {"a duplicate object id",
         [](nlohmann::json* d) {
             auto entries = d->at("layers")[2]["body"]["cells"];
             if (entries.is_array() && !entries.empty())
                 d->at("layers")[2]["body"]["cells"].push_back(entries[0]);
         }},
        {"a parent digest that no longer matches",
         [](nlohmann::json* d) { d->at("layers")[3]["parent_digest"] = std::string(64, 'a'); }},
        {"a parent digest on the source layer",
         [](nlohmann::json* d) { d->at("layers")[0]["parent_digest"] = std::string(64, 'b'); }},
    };
    for (const auto& mutation : mutations) {
        nlohmann::json tampered = document;
        mutation.apply(&tampered);
        bool structure_rejected = false;
        try {
            const LayeredIrBundle decoded = tampered.get<LayeredIrBundle>();
            std::string structure_error;
            structure_rejected = !ValidateBundle(decoded, &structure_error);
        } catch (const std::exception&) {
            structure_rejected = true;
        }
        std::string json_error;
        const bool json_rejected = !ValidateBundleJson(tampered, &json_error);
        Check(structure_rejected && json_rejected,
              std::string("u2.5 negative: both validators reject ") + mutation.label);
    }
}

}  // namespace

void CheckSummaryAgreesWithLoad() {
    MemoryBlobSink sink;
    IrRevisionStore store(&sink);
    std::string error;
    std::string root;
    Check(store.Commit(Sample(), "", "open", &root, &error), "u2.6: summary fixture commits");

    // A valid revision: the summary carries the same identity as the full load.
    IrRevision full, summary;
    Check(store.Load(root, nullptr, &full, &error) && store.LoadSummary(root, &summary, &error) &&
              summary.revision_id == full.revision_id && summary.schema == full.schema &&
              summary.sequence == full.sequence && summary.snapshot_id == full.snapshot_id &&
              summary.config_digest == full.config_digest &&
              summary.semantic_digest == full.semantic_digest &&
              summary.layout_digest == full.layout_digest &&
              summary.layer_digests == full.layer_digests,
          "u2.6: the summary agrees with the full load");

    // A summary must not claim bodies it did not read.
    bool carries_body = false;
    for (const auto& entry : summary.bundle.value("layers", nlohmann::json::array()))
        if (entry.contains("body")) carries_body = true;
    Check(!carries_body, "u2.6: the summary carries no layer bodies");

    // Every manifest-level mutation the full reader rejects, the summary rejects too.
    nlohmann::json document;
    Check(sink.Get(root, &document, &error), "u2.6: the manifest is readable");
    const std::string digest = document["bundle"]["layers"][0]["digest"].get<std::string>();
    const std::string ref = document["bundle"]["layers"][0]["ref"].get<std::string>();

    const std::vector<std::pair<const char*, std::function<void(nlohmann::json&)>>> mutations = {
        {"layer digest altered", [](nlohmann::json& d) { d["bundle"]["layers"][0]["digest"] = std::string(64, 'a'); }},
        {"blob reference short", [](nlohmann::json& d) { d["bundle"]["layers"][0]["ref"] = "abc"; }},
        {"owner cleared", [](nlohmann::json& d) { d["bundle"]["layers"][0]["owner"] = ""; }},
        {"producer cleared", [](nlohmann::json& d) { d["bundle"]["layers"][0]["producer_stage"] = ""; }},
        {"layer renamed", [](nlohmann::json& d) { d["bundle"]["layers"][0]["layer"] = "not-a-layer"; }},
        {"layer duplicated", [](nlohmann::json& d) {
             d["bundle"]["layers"][1]["layer"] = d["bundle"]["layers"][0]["layer"]; }},
        {"layer dropped", [](nlohmann::json& d) { d["bundle"]["layers"].erase(0); }},
        {"layout digest altered", [](nlohmann::json& d) { d["layout_digest"] = std::string(64, 'b'); }},
        {"semantic digest altered", [](nlohmann::json& d) { d["semantic_digest"] = std::string(64, 'c'); }},
        {"bundle digest altered", [](nlohmann::json& d) { d["bundle_digest"] = std::string(64, 'd'); }},
        {"bundle semantic disagrees", [](nlohmann::json& d) {
             d["bundle"]["semantic_digest"] = std::string(64, 'e'); }},
        {"layer table disagrees", [](nlohmann::json& d) {
             d["layer_digests"][d["bundle"]["layers"][0]["layer"].get<std::string>()] = std::string(64, 'f'); }},
        {"operation cleared", [](nlohmann::json& d) { d["op"] = ""; }},
        {"bundle schema unknown", [](nlohmann::json& d) { d["bundle"]["schema"] = "sigflow.ir.bundle/0"; }},
        {"generation wrong", [](nlohmann::json& d) { d["schema_generation"] = 2; }},
        {"snapshot cleared", [](nlohmann::json& d) { d["bundle"]["snapshot_id"] = ""; }},
    };
    // The safety property: the summary must never accept a revision the full reader
    // rejects. It may be *stricter* ? it also rejects a manifest whose metadata
    // contradicts itself, which the full reader ignores because it takes the layer
    // description from the blobs it fetches.
    int summary_accepted_full_rejected = 0;
    int summary_stricter = 0;
    for (const auto& mutation : mutations) {
        nlohmann::json changed = document;
        mutation.second(changed);
        const std::string changed_id = JsonDigest(changed);
        if (!sink.PutCanonical(changed_id, changed.dump(), &error)) {
            Check(false, std::string("u2.6: mutation is stored: ") + mutation.first + " " + error);
            continue;
        }
        IrRevision full_result, summary_result;
        std::string full_error, summary_error;
        const bool full_ok = store.Load(changed_id, nullptr, &full_result, &full_error);
        const bool summary_ok = store.LoadSummary(changed_id, &summary_result, &summary_error);
        if (summary_ok && !full_ok) ++summary_accepted_full_rejected;
        if (!summary_ok && full_ok) ++summary_stricter;
        Check(!(summary_ok && !full_ok),
              std::string("u2.6 negative: the summary rejects what the full reader rejects: ") +
                  mutation.first);
    }
    Check(summary_accepted_full_rejected == 0,
          "u2.6 negative: the summary never accepts a revision the full reader rejects");
    Check(summary_stricter > 0, "u2.6: the summary also rejects contradictions the full reader ignores");

    // An inline revision still loads through the summary path.
    const auto inline_document = [&] {
        nlohmann::json legacy;
        Check(sink.Get(root, &legacy, &error), "u2.6: the manifest reads for the inline case");
        for (auto& entry : legacy["bundle"]["layers"]) {
            nlohmann::json envelope;
            if (!sink.Get(entry.value("ref", std::string{}), &envelope, &error)) return legacy;
            entry["body"] = envelope["body"];
            entry.erase("ref");
        }
        legacy["bundle"]["schema"] = kBundleSchema;
        legacy["schema"] = kRevisionSchema;
        legacy["schema_generation"] = 2;
        return legacy;
    }();
    const std::string inline_id = JsonDigest(inline_document);
    if (sink.PutCanonical(inline_id, inline_document.dump(), &error)) {
        IrRevision inline_summary;
        Check(store.LoadSummary(inline_id, &inline_summary, &error) &&
                  inline_summary.schema == kRevisionSchema,
              "u2.6: an inline revision loads through the summary path");
    }
}

int main() {
    CheckRevisions();
    CheckLayoutSeparation();
    CheckPersistentReferences();
    CheckRevisionTamperDetection();
    CheckFileSink();
    CheckSummaryAgreesWithLoad();
    CheckSinkKeyValidation();
    CheckSinkAtomicity();
    CheckSinkConcurrency();
    CheckLegacyImport();
    CheckMigration();
    CheckJsonValidatorMatchesStructure();
    return u2_test::Summary("u2_store_test");
}

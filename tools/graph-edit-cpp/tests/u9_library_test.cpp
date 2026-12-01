// U9.8: library and clipboard persistence.  Schema migration, a rebuilt index, a bundle with
// digests, a stale clipboard, and a write conflict that is reported rather than decided.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u9_library.h"

using sigflow::graph_edit::ImportLibrary;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::LibrarySchema;
using sigflow::graph_edit::MigrateLibrary;
using sigflow::graph_edit::PackageLibrary;
using sigflow::graph_edit::PutLibraryEntry;
using sigflow::graph_edit::RebuildIndex;
using sigflow::graph_edit::RefreshClipboard;
using sigflow::graph_edit::ResolveWriteConflict;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Entry(const std::string& id, const std::string& name) {
    Json entry = Json::object();
    entry["id"] = id;
    entry["name"] = name;
    entry["kind"] = "component";
    entry["body"] = "module " + name + "; endmodule";
    return entry;
}

Json Library() {
    Json library = Json::object();
    library["schema_version"] = "2";
    library["entries"] = Json::array();
    return library;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the schema declares its versions and what the current one is.
        {
            const Json schema = LibrarySchema();
            Check(schema.value("ok", false), "u9.8/library: the schema is described",
                  schema.dump().substr(0, 160));
            Check(schema.value("current", "") == "2",
                  "u9.8/library: the current schema is v2");
            Check(schema.value("note", "").find("refused") != std::string::npos,
                  "u9.8/library: a newer schema is refused rather than guessed");
        }
        // (b) putting an entry stamps its digest; a lying digest is refused.
        {
            Json library = PutLibraryEntry(Library(), Entry("c1", "adder"));
            Check(library.value("ok", false), "u9.8/library: the entry is stored",
                  library.dump().substr(0, 160));
            Check(library["entries"][0].value("content_digest", "").size() == 64,
                  "u9.8/library: the entry carries a content digest");
            Json lying = Entry("c2", "mux");
            lying["content_digest"] = "sha256:not-it";
            const Json refused = PutLibraryEntry(library, lying);
            Check(refused["refusal"].value("code", "") == "library.digest_mismatch",
                  "u9.8/library: a lying digest is refused",
                  refused["refusal"].dump().substr(0, 200));
        }
        // (c) the same id replaces, it does not duplicate.
        {
            Json library = PutLibraryEntry(Library(), Entry("c1", "adder"));
            library = PutLibraryEntry(library, Entry("c1", "adder_v2"));
            Check(library["counts"].value("entries", 0) == 1,
                  "u9.8/library: the same id replaces",
                  library["counts"].dump());
            Check(library["entries"][0].value("name", "") == "adder_v2",
                  "u9.8/library: the newer entry wins");
        }
        // (d) a schema newer than the build is refused.
        {
            Json library = Library();
            library["schema_version"] = "99";
            const Json refused = PutLibraryEntry(library, Entry("c1", "adder"));
            Check(refused["refusal"].value("code", "") == "library.schema_too_new",
                  "u9.8/library: a newer library is refused",
                  refused["refusal"].dump().substr(0, 200));
        }
        // (e) migration from v1 adds the digest and records what moved.
        {
            Json v1 = Json::object();
            v1["schema_version"] = "1";
            v1["entries"] = Json::array({Entry("c1", "adder")});
            const Json migrated = MigrateLibrary(v1, "2");
            Check(migrated.value("ok", false), "u9.8/library: the migration runs",
                  migrated.dump().substr(0, 160));
            Check(migrated.value("schema_version", "") == "2",
                  "u9.8/library: the version is bumped");
            Check(migrated["counts"].value("migrated", 0) == 1,
                  "u9.8/library: the entry is recorded as migrated",
                  migrated["counts"].dump());
            Check(migrated["entries"][0].contains("content_digest") &&
                      migrated["entries"][0].value("source_kind", "") == "unknown",
                  "u9.8/library: the entry gained the new fields");
            Check(!MigrateLibrary(migrated, "99").value("ok", true),
                  "u9.8/library: migrating to a future schema is refused");
        }
        // (f) the index is rebuilt from the entries, duplicates and all.
        {
            Json library = PutLibraryEntry(Library(), Entry("c1", "adder"));
            library = PutLibraryEntry(library, Entry("c2", "mux"));
            const Json indexed = RebuildIndex(library);
            Check(indexed["index_counts"].value("entries", 0) == 2,
                  "u9.8/library: the index lists both entries",
                  indexed["index_counts"].dump());
            Check(indexed["index"][0].value("digest", "").size() == 64,
                  "u9.8/library: the index carries the digests");
            // A hand-written duplicate is reported, not hidden.
            Json duplicated = library;
            duplicated["entries"].push_back(duplicated["entries"][0]);
            const Json with_dupes = RebuildIndex(duplicated);
            Check(with_dupes["index_counts"].value("duplicates", 0) == 1,
                  "u9.8/library: a duplicate is reported",
                  with_dupes["duplicates"].dump());
        }
        // (g) a bundle carries digests, and importing it keeps both on a conflict.
        {
            Json library = PutLibraryEntry(Library(), Entry("c1", "adder"));
            const Json bundle = PackageLibrary(library, Json::array());
            Check(bundle.value("ok", false), "u9.8/library: the bundle is built",
                  bundle.dump().substr(0, 160));
            Check(bundle["bundle"]["entries"][0].value("content_digest", "").size() == 64,
                  "u9.8/library: the bundle carries the digest");
            // Import into an empty library: added.
            const Json imported = ImportLibrary(Library(), bundle["bundle"], "keep_both");
            Check(imported["counts"].value("added", 0) == 1,
                  "u9.8/library: the bundle imports",
                  imported["counts"].dump());
            // Import the same bundle again: identical, no duplicate.
            const Json again = ImportLibrary(imported, bundle["bundle"], "keep_both");
            Check(again["counts"].value("identical", 0) == 1,
                  "u9.8/library: a re-import is recognised as identical",
                  again["counts"].dump());
            Check(again["counts"].value("entries", 0) == 1,
                  "u9.8/library: and nothing is duplicated");
        }
        // (h) a conflicting import keeps both, or refuses - never overwrites.
        {
            Json mine = PutLibraryEntry(Library(), Entry("c1", "adder"));
            Json theirs = Library();
            theirs["entries"] = Json::array({Entry("c1", "adder_other")});
            const Json bundle = PackageLibrary(theirs, Json::array());
            const Json kept = ImportLibrary(mine, bundle["bundle"], "keep_both");
            Check(kept["counts"].value("kept_both", 0) == 1,
                  "u9.8/library: a conflict keeps both",
                  kept["counts"].dump());
            Check(kept["kept_both"][0].value("imported", "") == "c1-imported",
                  "u9.8/library: the newcomer gets a new id");
            const Json refused = ImportLibrary(mine, bundle["bundle"], "refuse");
            Check(refused["refusal"].value("code", "") == "library.conflict",
                  "u9.8/library: refusing the conflict stops the import",
                  refused["refusal"].dump().substr(0, 220));
            // And the existing entry was not touched.
            Check(mine["entries"][0].value("name", "") == "adder",
                  "u9.8/library: the existing entry is untouched");
        }
        // (i) a tampered bundle is refused.
        {
            Json library = PutLibraryEntry(Library(), Entry("c1", "adder"));
            Json bundle = PackageLibrary(library, Json::array());
            bundle["bundle"]["entries"][0]["body"] = "module evil; endmodule";
            const Json refused = ImportLibrary(Library(), bundle["bundle"], "keep_both");
            Check(refused["refusal"].value("code", "") == "library.digest_mismatch",
                  "u9.8/library: a tampered bundle is refused",
                  refused["refusal"].dump().substr(0, 200));
        }
        // (j) the clipboard tells fresh from stale from missing.
        {
            Json library = PutLibraryEntry(Library(), Entry("c1", "adder"));
            const std::string digest = library["entries"][0].value("content_digest", "");
            Json clipboard = Json::object();
            clipboard["items"] = Json::array({{{"id", "c1"}, {"content_digest", digest}},
                                              {{"id", "ghost"}, {"content_digest", "x"}}});
            const Json refreshed = RefreshClipboard(clipboard, library);
            Check(refreshed["counts"].value("fresh", 0) == 1,
                  "u9.8/library: a matching clipboard entry is fresh",
                  refreshed["counts"].dump());
            Check(refreshed["counts"].value("missing", 0) == 1,
                  "u9.8/library: an entry that no longer exists is missing");
            // The library entry changes: the clipboard becomes stale.
            library = PutLibraryEntry(library, Entry("c1", "adder_v2"));
            const Json after = RefreshClipboard(clipboard, library);
            Check(after["counts"].value("stale", 0) == 1,
                  "u9.8/library: a changed entry makes the clipboard stale",
                  after["counts"].dump());
            bool explained = false;
            for (const auto& item : after["items"]) {
                if (item.value("state", "") == "stale" && item.contains("library")) {
                    explained = true;
                }
            }
            Check(explained, "u9.8/library: the stale item carries both digests");
        }
        // (k) two writes from the same base conflict, and the conflict is reported.
        {
            Json mine = {{"base_revision", 3}, {"body", "mine"}};
            Json theirs = {{"base_revision", 3}, {"body", "theirs"}};
            const Json conflict = ResolveWriteConflict(mine, theirs);
            Check(!conflict.value("ok", true),
                  "u9.8/library: the same base with different content conflicts");
            Check(conflict.value("outcome", "") == "conflict",
                  "u9.8/library: the outcome is a conflict",
                  conflict.value("outcome", ""));
            Check(conflict["refusal"].value("code", "") == "library.conflict",
                  "u9.8/library: the refusal says one must be chosen explicitly",
                  conflict["refusal"].dump().substr(0, 220));
            // Identical writes are not a conflict.
            const Json same = ResolveWriteConflict(mine, mine);
            Check(same.value("outcome", "") == "identical",
                  "u9.8/library: identical writes are not a conflict");
            // A later base wins, and says so.
            Json later = {{"base_revision", 4}, {"body", "later"}};
            const Json fast = ResolveWriteConflict(later, mine);
            Check(fast.value("outcome", "") == "fast_forward" &&
                      fast.value("winner", "") == "mine",
                  "u9.8/library: the newer base fast-forwards",
                  fast.dump().substr(0, 160));
        }
        // (l) refusals and determinism.
        {
            Check(!PutLibraryEntry(Json::array(), Entry("c1", "x")).value("ok", true),
                  "u9.8/library: a non-object library is refused");
            Check(!PutLibraryEntry(Library(), Json::object()).value("ok", true),
                  "u9.8/library: an entry without an id is refused");
            Check(!PackageLibrary(Library(), Json::array()).value("ok", true),
                  "u9.8/library: packaging an empty library is refused");
            Check(!ImportLibrary(Library(), Json::object(), "keep_both").value("ok", true),
                  "u9.8/library: a bundle without entries is refused");
            Json mine = {{"base_revision", 1}, {"body", "a"}};
            Check(ResolveWriteConflict(mine, mine).dump() ==
                      ResolveWriteConflict(mine, mine).dump(),
                  "u9.8/library: the resolution is deterministic");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u9_library_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u9_library_test passed\n");
    return 0;
}

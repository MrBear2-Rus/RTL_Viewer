#include "graph_edit/u9_library.h"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kLibraryStoreSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

std::string ContentDigest(const Json& entry) {
    Json payload = Json::object();
    for (const char* key : {"kind", "name", "ports", "body", "parameters", "source_kind"}) {
        if (entry.contains(key)) payload[key] = entry[key];
    }
    return sigflow::sync::Sha256Hex(payload.dump());
}

int VersionOf(const Json& library) {
    const std::string version = library.value("schema_version", "1");
    return std::atoi(version.c_str());
}

}  // namespace

Json LibrarySchema() {
    Json versions = Json::array();
    versions.push_back({{"version", "1"},
                        {"changes", Json::array({"kind/name/body/ports"})},
                        {"migrated_by", "adding the source_kind field and the content "
                                        "digest"}});
    versions.push_back({{"version", "2"},
                        {"changes", Json::array({"source_kind", "content_digest"})},
                        {"migrated_by", ""}});
    return {{"schema", kLibraryStoreSchema},
            {"ok", true},
            {"current", kCurrentLibraryVersion},
            {"versions", versions},
            {"note", "a library written by a newer schema is refused, not partially "
                     "understood: guessing the meaning of an unknown field is how data is "
                     "silently corrupted"}};
}

Json PutLibraryEntry(const Json& library, const Json& entry) {
    if (!library.is_object()) {
        return Refusal("library.bad_library", "the library must be an object");
    }
    if (VersionOf(library) > std::atoi(kCurrentLibraryVersion)) {
        return Refusal("library.schema_too_new",
                       "the library was written by schema v" +
                           library.value("schema_version", "?") +
                           ", which this build does not understand");
    }
    if (!entry.is_object() || !entry.contains("id")) {
        return Refusal("library.bad_entry", "an entry needs an id");
    }
    const std::string declared = entry.value("content_digest", "");
    if (!declared.empty() && declared != ContentDigest(entry)) {
        return Refusal("library.digest_mismatch",
                       "the entry's content_digest does not match its content");
    }
    Json next = library;
    if (!next.contains("entries") || !next["entries"].is_array()) {
        next["entries"] = Json::array();
    }
    Json stored = entry;
    stored["content_digest"] = ContentDigest(entry);
    Json entries = Json::array();
    bool replaced = false;
    for (const auto& item : next["entries"]) {
        if (item.is_object() && item.value("id", "") == stored.value("id", "")) {
            entries.push_back(stored);
            replaced = true;
        } else {
            entries.push_back(item);
        }
    }
    if (!replaced) entries.push_back(stored);
    next["entries"] = entries;
    next["ok"] = true;
    next["counts"] = {{"entries", entries.size()}};
    return next;
}

Json MigrateLibrary(const Json& library, const std::string& target) {
    if (!library.is_object()) {
        return Refusal("library.bad_library", "the library must be an object");
    }
    const int wanted = std::atoi(target.c_str());
    const int current = VersionOf(library);
    if (current > std::atoi(kCurrentLibraryVersion)) {
        return Refusal("library.schema_too_new",
                       "the library is newer than this build and cannot be migrated down");
    }
    if (wanted > std::atoi(kCurrentLibraryVersion)) {
        return Refusal("library.schema_too_new",
                       "migrating to v" + target + " needs a newer build");
    }
    Json next = library;
    Json migrated = Json::array();
    if (current < wanted) {
        for (auto& entry : next["entries"]) {
            if (!entry.is_object()) continue;
            if (current < 2) {
                // v1 -> v2: the digest becomes an explicit field and the source kind is
                // recorded, so a later import can tell an extracted component from a
                // hand-written one.
                if (!entry.contains("source_kind")) entry["source_kind"] = "unknown";
                entry["content_digest"] = ContentDigest(entry);
                migrated.push_back(entry.value("id", ""));
            }
        }
        next["schema_version"] = target;
    }
    next["ok"] = true;
    next["migrated"] = migrated;
    next["counts"] = {{"entries", next.value("entries", Json::array()).size()},
                      {"migrated", migrated.size()}};
    next["note"] = "the migration rewrites the entries in place and records which ones "
                   "moved; nothing is left half-migrated";
    return next;
}

Json RebuildIndex(const Json& library) {
    if (!library.is_object() || !library.contains("entries")) {
        return Refusal("library.bad_library", "the library has no entries");
    }
    Json index = Json::array();
    std::map<std::string, int> seen;
    for (const auto& entry : library["entries"]) {
        if (!entry.is_object()) continue;
        const std::string id = entry.value("id", "");
        ++seen[id];
        index.push_back({{"id", id},
                         {"name", entry.value("name", "")},
                         {"kind", entry.value("kind", "")},
                         {"digest", entry.value("content_digest", "")}});
    }
    Json duplicates = Json::array();
    for (const auto& item : seen) {
        if (item.second > 1) duplicates.push_back(item.first);
    }
    Json next = library;
    next["ok"] = true;
    next["index"] = index;
    next["index_counts"] = {{"entries", index.size()},
                            {"duplicates", duplicates.size()}};
    next["duplicates"] = duplicates;
    next["note"] = "the index is derived from the entries every time; a stored index that "
                   "disagrees with them is the bug, not the source of truth";
    return next;
}

Json PackageLibrary(const Json& library, const Json& selection) {
    if (!library.is_object() || !library.contains("entries")) {
        return Refusal("library.bad_library", "the library has no entries");
    }
    std::vector<std::string> wanted;
    if (selection.is_array()) {
        for (const auto& item : selection) {
            if (item.is_string()) wanted.push_back(item.get<std::string>());
        }
    }
    Json picked = Json::array();
    for (const auto& entry : library["entries"]) {
        if (!entry.is_object()) continue;
        const std::string id = entry.value("id", "");
        if (!wanted.empty() &&
            std::find(wanted.begin(), wanted.end(), id) == wanted.end()) {
            continue;
        }
        picked.push_back(entry);
    }
    if (picked.empty()) {
        return Refusal("library.empty_selection", "no entry matched the selection");
    }
    return {{"schema", kLibraryStoreSchema},
            {"ok", true},
            {"bundle", {{"schema_version", library.value("schema_version", "1")},
                        {"entries", picked}}},
            {"counts", {{"entries", picked.size()}}},
            {"note", "the bundle carries each entry's digest, so an import can tell whether "
                     "it received what was sent"}};
}

Json ImportLibrary(const Json& library, const Json& bundle, const std::string& on_conflict) {
    if (!library.is_object()) {
        return Refusal("library.bad_library", "the library must be an object");
    }
    if (!bundle.is_object() || !bundle.contains("entries")) {
        return Refusal("library.bad_bundle", "the bundle has no entries");
    }
    const std::string mode = on_conflict.empty() ? "keep_both" : on_conflict;
    if (mode != "keep_both" && mode != "refuse") {
        return Refusal("library.bad_bundle",
                       "'" + mode + "' is not a conflict policy (keep_both or refuse)");
    }
    Json next = library;
    if (!next.contains("entries") || !next["entries"].is_array()) {
        next["entries"] = Json::array();
    }
    std::map<std::string, std::string> existing;
    for (const auto& entry : next["entries"]) {
        if (!entry.is_object()) continue;
        existing[entry.value("id", "")] = entry.value("content_digest", "");
    }
    Json added = Json::array();
    Json kept_both = Json::array();
    Json identical = Json::array();
    for (const auto& incoming : bundle["entries"]) {
        if (!incoming.is_object()) continue;
        const std::string id = incoming.value("id", "");
        const std::string digest = ContentDigest(incoming);
        const std::string declared = incoming.value("content_digest", "");
        if (!declared.empty() && declared != digest) {
            return Refusal("library.digest_mismatch",
                           "the bundle entry '" + id + "' does not match its digest",
                           {{"id", id}});
        }
        const auto found = existing.find(id);
        if (found == existing.end()) {
            next["entries"].push_back(incoming);
            added.push_back(id);
            continue;
        }
        if (found->second == digest) {
            identical.push_back(id);
            continue;
        }
        if (mode == "refuse") {
            return Refusal("library.conflict",
                           "the library already holds a different entry with id '" + id + "'",
                           {{"id", id}, {"existing", found->second}, {"incoming", digest}});
        }
        Json renamed = incoming;
        renamed["id"] = id + "-imported";
        renamed["content_digest"] = digest;
        next["entries"].push_back(renamed);
        kept_both.push_back({{"existing", id}, {"imported", id + "-imported"}});
    }
    next["ok"] = true;
    next["added"] = added;
    next["identical"] = identical;
    next["kept_both"] = kept_both;
    next["counts"] = {{"entries", next["entries"].size()},
                      {"added", added.size()},
                      {"identical", identical.size()},
                      {"kept_both", kept_both.size()}};
    next["note"] = "an import never silently overwrites a different entry: it either keeps "
                   "both under a new id or refuses";
    return next;
}

Json RefreshClipboard(const Json& clipboard, const Json& library) {
    if (!clipboard.is_object()) {
        return Refusal("library.bad_clipboard", "the clipboard must be an object");
    }
    std::map<std::string, std::string> digests;
    if (library.is_object()) {
        for (const auto& entry : library.value("entries", Json::array())) {
            if (!entry.is_object()) continue;
            digests[entry.value("id", "")] = entry.value("content_digest", "");
        }
    }
    Json items = Json::array();
    int fresh = 0;
    int stale = 0;
    int missing = 0;
    for (const auto& item : clipboard.value("items", Json::array())) {
        if (!item.is_object()) continue;
        const std::string id = item.value("id", "");
        const std::string held = item.value("content_digest", "");
        const auto found = digests.find(id);
        if (found == digests.end()) {
            ++missing;
            items.push_back({{"id", id}, {"state", "missing"}});
            continue;
        }
        if (!held.empty() && found->second != held) {
            ++stale;
            items.push_back({{"id", id},
                             {"state", "stale"},
                             {"held", held},
                             {"library", found->second}});
            continue;
        }
        ++fresh;
        items.push_back({{"id", id}, {"state", "fresh"}});
    }
    return {{"schema", kLibraryStoreSchema},
            {"ok", true},
            {"items", items},
            {"counts", {{"items", items.size()},
                        {"fresh", fresh},
                        {"stale", stale},
                        {"missing", missing}}},
            {"note", "a stale clipboard entry is reported so the paste can be re-bound "
                     "instead of pasting a component that no longer exists as it was"}};
}

Json ResolveWriteConflict(const Json& mine, const Json& theirs) {
    if (!mine.is_object() || !theirs.is_object()) {
        return Refusal("library.bad_library", "both sides must be objects");
    }
    if (!mine.contains("base_revision") || !theirs.contains("base_revision")) {
        return Refusal("library.conflict",
                       "a write without a base revision cannot be ordered against another");
    }
    const int my_base = mine.value("base_revision", -1);
    const int their_base = theirs.value("base_revision", -1);
    const std::string my_digest = ContentDigest(mine);
    const std::string their_digest = ContentDigest(theirs);
    if (my_digest == their_digest) {
        return {{"schema", kLibraryStoreSchema},
                {"ok", true},
                {"outcome", "identical"},
                {"note", "the two writes are the same change"}};
    }
    if (my_base == their_base) {
        // Same base, different content: a real conflict.  Choosing for the user is how one
        // window loses an edit, so the answer is a conflict and both sides are shown.
        return {{"schema", kLibraryStoreSchema},
                {"ok", false},
                {"outcome", "conflict"},
                {"base_revision", my_base},
                {"mine", my_digest},
                {"theirs", their_digest},
                {"refusal",
                 {{"code", "library.conflict"},
                  {"message", "two writes started from revision " +
                                  std::to_string(my_base) +
                                  " and they differ; one of them has to be chosen "
                                  "explicitly"},
                  {"mine", my_digest},
                  {"theirs", their_digest}}}};
    }
    // Different bases: the later one is a superset in time, and it wins - but the answer
    // says so rather than pretending nothing happened.
    const bool mine_wins = my_base > their_base;
    return {{"schema", kLibraryStoreSchema},
            {"ok", true},
            {"outcome", "fast_forward"},
            {"winner", mine_wins ? "mine" : "theirs"},
            {"note", "the newer base wins, and the outcome is reported"}};
}

}  // namespace sigflow::graph_edit

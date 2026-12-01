#include "graph_edit/u9_cache.h"

#include <algorithm>
#include <string>
#include <vector>

#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kCacheSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

// The five bindings, in a fixed order so the key is stable.
const char* const kBindings[] = {"config", "schema", "tool", "library", "content"};

Json BindingOf(const Json& request) {
    Json binding = Json::object();
    for (const char* key : kBindings) {
        if (!request.is_object()) return Json::object();
        binding[key] = request.contains(key) ? request[key] : Json(nullptr);
    }
    return binding;
}

bool MissingBinding(const Json& request, std::string* missing) {
    if (!request.is_object()) {
        *missing = "the request is not an object";
        return true;
    }
    for (const char* key : kBindings) {
        if (!request.contains(key) || request[key].is_null() ||
            Text(request[key]).empty()) {
            *missing = key;
            return true;
        }
    }
    return false;
}

}  // namespace

Json CacheKeyOf(const Json& request) {
    std::string missing;
    if (MissingBinding(request, &missing)) {
        return Refusal("cache.incomplete_key",
                       "the cache key is missing '" + missing +
                           "'; a key without it would match a different question");
    }
    Json binding = BindingOf(request);
    return {{"schema", kCacheSchema},
            {"ok", true},
            {"binding", binding},
            {"key", sigflow::sync::Sha256Hex(binding.dump())},
            {"note", "the key binds the configuration, the schema, the tool version, the "
                     "library version and the content"}};
}

Json PutCacheEntry(const Json& cache, const Json& entry) {
    if (!cache.is_object()) {
        return Refusal("cache.bad_cache", "the cache must be an object");
    }
    if (!entry.is_object()) {
        return Refusal("cache.bad_cache", "the entry must be an object");
    }
    std::string missing;
    if (MissingBinding(entry, &missing)) {
        return Refusal("cache.incomplete_key",
                       "the entry's key is missing '" + missing + "'");
    }
    const Json keyed = CacheKeyOf(entry);
    if (!keyed.value("ok", false)) return keyed;
    const std::string key = keyed.value("key", "");
    const std::string content = Text(entry["content"]);
    // The entry's own digest must match the content it carries, or the cache would return
    // something other than what was stored.
    const std::string declared = entry.value("content_digest", "");
    if (!declared.empty() &&
        declared != sigflow::sync::Sha256Hex(content)) {
        return Refusal("cache.digest_mismatch",
                       "the entry's content_digest does not match its content");
    }
    Json next = cache;
    if (!next.contains("entries") || !next["entries"].is_array()) {
        next["entries"] = Json::array();
    }
    Json stored = entry;
    stored["key"] = key;
    stored["content_digest"] = sigflow::sync::Sha256Hex(content);
    // A newer entry for the same key replaces the old one; the order is by insertion.
    Json entries = Json::array();
    bool replaced = false;
    for (const auto& item : next["entries"]) {
        if (!item.is_object()) continue;
        if (item.value("key", "") == key) {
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

Json GetCacheEntry(const Json& cache, const Json& request) {
    if (!cache.is_object() || !cache.contains("entries") || !cache["entries"].is_array()) {
        return Refusal("cache.bad_cache", "the cache has no entries");
    }
    const Json keyed = CacheKeyOf(request);
    if (!keyed.value("ok", false)) return keyed;
    const std::string key = keyed.value("key", "");
    for (const auto& item : cache["entries"]) {
        if (!item.is_object()) continue;
        if (item.value("key", "") != key) continue;
        return {{"schema", kCacheSchema},
                {"ok", true},
                {"hit", true},
                {"entry", item},
                {"note", "the key matches exactly, so the entry answers this question"}};
    }
    // A miss: say which binding differs from the closest entry, so the reason is visible.
    Json differing = Json::array();
    const Json binding = keyed["binding"];
    for (const auto& item : cache["entries"]) {
        if (!item.is_object()) continue;
        for (const char* field : kBindings) {
            if (Text(item.value(field, Json())) == Text(binding.value(field, Json()))) {
                continue;
            }
            differing.push_back({{"field", field},
                                 {"cached", Text(item.value(field, "")).substr(0, 24)},
                                 {"wanted", Text(binding.value(field, "")).substr(0, 24)}});
            break;
        }
        if (!differing.empty()) break;
    }
    return {{"schema", kCacheSchema},
            {"ok", true},
            {"hit", false},
            {"differing", differing},
            {"note", "no entry has this key; the first difference from a stored entry is "
                     "reported so the miss is explicable"}};
}

Json MigrateCache(const Json& cache, const Json& target) {
    if (!cache.is_object() || !cache.contains("entries")) {
        return Refusal("cache.bad_cache", "the cache has no entries");
    }
    if (!target.is_object()) {
        return Refusal("cache.bad_cache", "the target must be an object");
    }
    const std::string target_tool = target.value("tool", "");
    const std::string target_schema = target.value("schema", "");
    const std::string target_library = target.value("library", "");
    Json kept = Json::array();
    Json dropped = Json::array();
    Json migrated = Json::array();
    for (const auto& item : cache["entries"]) {
        if (!item.is_object()) continue;
        const std::string tool = Text(item.value("tool", ""));
        const std::string schema = Text(item.value("schema", ""));
        const std::string library = Text(item.value("library", ""));
        // A different tool version cannot be reused: the results it produced are not the
        // results this tool produces.  A different schema is migrated by recording the new
        // version, because the payload shape is the editor's own.
        if (!target_tool.empty() && tool != target_tool) {
            dropped.push_back({{"key", item.value("key", "")},
                               {"reason", "tool version changed"}});
            continue;
        }
        Json entry = item;
        bool changed = false;
        if (!target_schema.empty() && schema != target_schema) {
            entry["schema"] = target_schema;
            changed = true;
        }
        if (!target_library.empty() && library != target_library) {
            dropped.push_back({{"key", item.value("key", "")},
                               {"reason", "library version changed"}});
            continue;
        }
        kept.push_back(entry);
        if (changed) migrated.push_back(item.value("key", ""));
    }
    return {{"schema", kCacheSchema},
            {"ok", true},
            {"entries", kept},
            {"migrated", migrated},
            {"dropped", dropped},
            {"counts", {{"kept", kept.size()},
                        {"migrated", migrated.size()},
                        {"dropped", dropped.size()}}},
            {"note", "entries produced by another tool or library version are dropped, not "
                     "reused; a schema change is recorded on the entry"}};
}

Json GcCache(const Json& cache, int keep) {
    if (!cache.is_object() || !cache.contains("entries")) {
        return Refusal("cache.bad_cache", "the cache has no entries");
    }
    if (keep < 0) {
        return Refusal("cache.bad_cache", "the retention count cannot be negative");
    }
    const Json entries = cache["entries"];
    Json next = cache;
    Json dropped = Json::array();
    Json kept = Json::array();
    const int total = static_cast<int>(entries.size());
    for (int index = 0; index < total; ++index) {
        const Json& item = entries[index];
        if (index < total - keep) {
            dropped.push_back(item.is_object() ? item.value("key", "") : std::string());
        } else {
            kept.push_back(item);
        }
    }
    next["entries"] = kept;
    next["ok"] = true;
    next["counts"] = {{"entries", kept.size()}, {"dropped", dropped.size()}};
    next["dropped"] = dropped;
    next["note"] = "the cache keeps the newest entries and drops the rest; the dropped keys "
                   "are listed so nothing disappears silently";
    return next;
}

Json PublishResult(const Json& current, const Json& result) {
    if (!current.is_object() || !result.is_object()) {
        return Refusal("cache.bad_cache", "both arguments must be objects");
    }
    if (!current.contains("draft_revision") || !result.contains("draft_revision")) {
        return Refusal("cache.no_revision",
                       "publishing needs a draft revision on both sides; without it a stale "
                       "result cannot be recognised");
    }
    const int wanted = current.value("draft_revision", -1);
    const int produced = result.value("draft_revision", -1);
    if (produced != wanted) {
        return {{"schema", kCacheSchema},
                {"ok", false},
                {"published", false},
                {"refusal",
                 {{"code", "cache.stale_result"},
                  {"message", "the result was produced for revision " +
                                  std::to_string(produced) + ", but the draft is at " +
                                  std::to_string(wanted) +
                                  "; publishing it would show a graph that no longer matches "
                                  "the text"},
                  {"produced", produced},
                  {"current", wanted}}}};
    }
    return {{"schema", kCacheSchema},
            {"ok", true},
            {"published", true},
            {"draft_revision", wanted},
            {"payload", result.value("payload", Json())},
            {"note", "the result belongs to the current draft revision"}};
}

}  // namespace sigflow::graph_edit

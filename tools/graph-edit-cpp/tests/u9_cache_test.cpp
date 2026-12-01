// U9.6: the cache and the publish gate.  A key binds five things, a miss says what differed,
// a version change migrates or drops, and a stale result cannot be published.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u9_cache.h"

using sigflow::graph_edit::CacheKeyOf;
using sigflow::graph_edit::GcCache;
using sigflow::graph_edit::GetCacheEntry;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::MigrateCache;
using sigflow::graph_edit::PublishResult;
using sigflow::graph_edit::PutCacheEntry;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Request(const std::string& content = "cfg-hash") {
    Json request = Json::object();
    request["config"] = "sha256:config";
    request["schema"] = "sgraph/1";
    request["tool"] = "yosys-0.49";
    request["library"] = "builtin/1";
    request["content"] = content;
    return request;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the key binds five things.
        {
            const Json keyed = CacheKeyOf(Request());
            Check(keyed.value("ok", false), "u9.6/cache: the key is built",
                  keyed.dump().substr(0, 200));
            Check(keyed.value("key", "").size() == 64, "u9.6/cache: the key is a digest");
            Check(keyed["binding"].size() == 5, "u9.6/cache: five bindings are recorded",
                  keyed["binding"].dump());
            // A key that omits a binding is refused, one by one.
            for (const char* missing : {"config", "schema", "tool", "library", "content"}) {
                Json request = Request();
                request.erase(missing);
                const Json refused = CacheKeyOf(request);
                Check(!refused.value("ok", true) &&
                          refused["refusal"].value("code", "") == "cache.incomplete_key",
                      std::string("u9.6/cache: a key without '") + missing +
                          "' is refused");
            }
        }
        // (b) putting and getting: an exact key hits, a changed binding misses loudly.
        {
            Json cache = {{"entries", Json::array()}};
            cache = PutCacheEntry(cache, Request("payload-1"));
            Check(cache.value("ok", false), "u9.6/cache: the entry is stored",
                  cache.dump().substr(0, 160));
            Check(cache["counts"].value("entries", 0) == 1, "u9.6/cache: one entry");
            const Json hit = GetCacheEntry(cache, Request("payload-1"));
            Check(hit.value("hit", false), "u9.6/cache: the exact key hits",
                  hit.dump().substr(0, 160));
            for (const char* field : {"config", "schema", "tool", "library", "content"}) {
                Json request = Request("payload-1");
                request[field] = std::string("something-else");
                const Json miss = GetCacheEntry(cache, request);
                Check(!miss.value("hit", true),
                      std::string("u9.6/cache: a changed '") + field + "' misses");
                bool named = false;
                for (const auto& item : miss["differing"]) {
                    if (item.value("field", "") == field) named = true;
                }
                Check(named, std::string("u9.6/cache: the miss names '") + field + "'",
                      miss["differing"].dump().substr(0, 160));
            }
        }
        // (c) an entry whose digest does not match its content is refused.
        {
            Json cache = {{"entries", Json::array()}};
            Json entry = Request("payload");
            entry["content_digest"] = "sha256:not-the-content";
            const Json refused = PutCacheEntry(cache, entry);
            Check(!refused.value("ok", true) &&
                      refused["refusal"].value("code", "") == "cache.digest_mismatch",
                  "u9.6/cache: a lying digest is refused",
                  refused["refusal"].dump().substr(0, 200));
        }
        // (d) storing the same key twice replaces, it does not duplicate.
        {
            Json cache = {{"entries", Json::array()}};
            cache = PutCacheEntry(cache, Request("payload-1"));
            Json newer = Request("payload-1");
            newer["result"] = "second";
            cache = PutCacheEntry(cache, newer);
            Check(cache["counts"].value("entries", 0) == 1,
                  "u9.6/cache: the same key replaces the entry",
                  cache["counts"].dump());
            const Json hit = GetCacheEntry(cache, Request("payload-1"));
            Check(hit["entry"].value("result", "") == "second",
                  "u9.6/cache: the newer entry is the one returned");
        }
        // (e) a tool or library version change drops entries instead of reusing them.
        {
            Json cache = {{"entries", Json::array()}};
            cache = PutCacheEntry(cache, Request("payload-1"));
            Json target = Json::object();
            target["tool"] = "yosys-0.50";
            const Json migrated = MigrateCache(cache, target);
            Check(migrated.value("ok", false), "u9.6/cache: the migration runs",
                  migrated.dump().substr(0, 200));
            Check(migrated["counts"].value("kept", -1) == 0 &&
                      migrated["counts"].value("dropped", 0) == 1,
                  "u9.6/cache: a new tool version drops the entry",
                  migrated["counts"].dump());
            bool explained = false;
            for (const auto& item : migrated["dropped"]) {
                if (item.value("reason", "").find("tool version") != std::string::npos) {
                    explained = true;
                }
            }
            Check(explained, "u9.6/cache: the drop says why");
        }
        // (f) a schema change is migrated and recorded, not silently reused.
        {
            Json cache = {{"entries", Json::array()}};
            cache = PutCacheEntry(cache, Request("payload-1"));
            Json target = Json::object();
            target["schema"] = "sgraph/2";
            const Json migrated = MigrateCache(cache, target);
            Check(migrated["counts"].value("migrated", 0) == 1,
                  "u9.6/cache: the entry is migrated to the new schema",
                  migrated["counts"].dump());
            Check(migrated["entries"][0].value("schema", "") == "sgraph/2",
                  "u9.6/cache: the entry carries the new schema");
        }
        // (g) GC keeps the newest and reports what it dropped.
        {
            Json cache = {{"entries", Json::array()}};
            for (int index = 0; index < 5; ++index) {
                cache = PutCacheEntry(cache, Request("payload-" + std::to_string(index)));
            }
            Check(cache["counts"].value("entries", 0) == 5, "u9.6/cache: five entries");
            const Json trimmed = GcCache(cache, 2);
            Check(trimmed["counts"].value("entries", 0) == 2,
                  "u9.6/cache: GC keeps two",
                  trimmed["counts"].dump());
            Check(trimmed["counts"].value("dropped", 0) == 3,
                  "u9.6/cache: three were dropped");
            Check(trimmed["dropped"].size() == 3,
                  "u9.6/cache: the dropped keys are listed");
            const Json hit = GetCacheEntry(trimmed, Request("payload-4"));
            Check(hit.value("hit", false), "u9.6/cache: the newest entry survived");
            Check(!GetCacheEntry(trimmed, Request("payload-0")).value("hit", true),
                  "u9.6/cache: the oldest entry is gone");
        }
        // (h) the publish gate: an old result cannot overwrite a new draft.
        {
            Json current = {{"draft_revision", 7}};
            Json fresh = {{"draft_revision", 7}, {"payload", "graph-7"}};
            const Json published = PublishResult(current, fresh);
            Check(published.value("published", false), "u9.6/cache: a current result publishes",
                  published.dump().substr(0, 160));
            Json stale = {{"draft_revision", 5}, {"payload", "graph-5"}};
            const Json refused = PublishResult(current, stale);
            Check(!refused.value("published", true),
                  "u9.6/cache: a stale result is refused");
            Check(refused["refusal"].value("code", "") == "cache.stale_result",
                  "u9.6/cache: the refusal names the staleness",
                  refused["refusal"].dump().substr(0, 220));
            Check(refused["refusal"].value("message", "").find("no longer matches") !=
                      std::string::npos,
                  "u9.6/cache: and says what publishing it would do");
            Json no_revision = {{"payload", "x"}};
            Check(PublishResult(current, no_revision)["refusal"].value("code", "") ==
                      "cache.no_revision",
                  "u9.6/cache: a result without a revision is refused");
        }
        // (i) refusals and determinism.
        {
            Check(!CacheKeyOf(Json::object()).value("ok", true),
                  "u9.6/cache: an empty request is refused");
            Check(!PutCacheEntry(Json::array(), Request()).value("ok", true),
                  "u9.6/cache: a non-object cache is refused");
            Check(!GetCacheEntry({{"entries", Json::array()}}, Json::object())
                       .value("ok", true),
                  "u9.6/cache: an incomplete lookup key is refused");
            Check(!GcCache({{"entries", Json::array()}}, -1).value("ok", true),
                  "u9.6/cache: a negative retention is refused");
            Check(CacheKeyOf(Request()).value("key", "") ==
                      CacheKeyOf(Request()).value("key", ""),
                  "u9.6/cache: the key is stable");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u9_cache_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u9_cache_test passed\n");
    return 0;
}

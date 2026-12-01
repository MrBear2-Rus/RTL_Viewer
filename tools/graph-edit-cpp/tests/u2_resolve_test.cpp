// Candidate resolution: the four states, and the tier rule that decides them.
#include <cstdio>
#include <string>

#include "graph_edit/u2_resolve.h"

using sigflow::graph_edit::EvidenceTiers;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::ResolveProvenance;
using sigflow::graph_edit::ResolveQuery;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Object(const std::string& id, const std::string& kind, const std::string& name,
            std::initializer_list<Json> relations,
            const std::string& revision = "v1") {
    Json list = Json::array();
    for (const auto& relation : relations) list.push_back(relation);
    return {{"id", id}, {"kind", kind}, {"name", name}, {"relations", list},
            {"revision", revision}};
}

Json Relation(const std::string& evidence, const std::string& file = "top.v") {
    return {{"evidence", evidence}, {"grade", "located"}, {"complete", false},
            {"file", file}, {"start", 10}, {"end", 20}};
}

}  // namespace

int main() {
    try {
        // (a) the tier order is declared and used.
        {
            const Json tiers = EvidenceTiers();
            Check(tiers.size() == 4 && tiers[0].get<std::string>() == "pass_json" &&
                      tiers[3].get<std::string>() == "unknown",
                  "u4.5/resolve: the evidence tiers are ordered",
                  tiers.dump());
        }
        // (b) one object with one authoritative relation is unique.
        {
            Json objects = Json::array(
                {Object("c1", "cell", "$and", {Relation("pass_json")})});
            ResolveQuery query;
            query.kind = "cell";
            query.id = "c1";
            const Json answer = ResolveProvenance(objects, query);
            Check(answer.value("state", "") == "unique",
                  "u4.5/resolve: a single authoritative relation is unique",
                  answer.dump().substr(0, 200));
            Check(answer.value("tier", "") == "pass_json",
                  "u4.5/resolve: the winning tier is reported",
                  answer.value("tier", ""));
            Check(!answer["relation"].is_null(),
                  "u4.5/resolve: the unique answer carries its relation");
        }
        // (c) two objects with the same name are multiple, never "first wins".
        {
            Json objects = Json::array(
                {Object("c1", "cell", "$and", {Relation("pass_json")}),
                 Object("c2", "cell", "$and", {Relation("pass_json")})});
            ResolveQuery query;
            query.kind = "cell";
            query.name = "$and";
            const Json answer = ResolveProvenance(objects, query);
            Check(answer.value("state", "") == "multiple",
                  "u4.5/resolve: two matching objects are multiple",
                  answer.dump().substr(0, 160));
            Check(answer["candidates"].size() == 2,
                  "u4.5/resolve: both candidates are listed");
            Check(answer["reason"].value("code", "") == "provenance.multiple_objects",
                  "u4.5/resolve: the multiple answer carries its code");
        }
        // (d) one object with two relations at the same tier is also multiple.
        {
            Json objects = Json::array({Object(
                "c1", "cell", "$and",
                {Relation("src_declared"), Relation("src_declared", "other.v")})});
            ResolveQuery query;
            query.id = "c1";
            const Json answer = ResolveProvenance(objects, query);
            Check(answer.value("state", "") == "multiple" &&
                      answer["reason"].value("code", "") == "provenance.tied_evidence",
                  "u4.5/resolve: a tie at the best tier is multiple",
                  answer["reason"].dump());
        }
        // (e) a better tier wins over a lower one without becoming a tie.
        {
            Json objects = Json::array({Object(
                "c1", "cell", "$and",
                {Relation("src_located"), Relation("pass_json"),
                 Relation("src_declared", "b.v")})});
            ResolveQuery query;
            query.id = "c1";
            const Json answer = ResolveProvenance(objects, query);
            Check(answer.value("state", "") == "unique" &&
                      answer.value("tier", "") == "pass_json",
                  "u4.5/resolve: the best tier wins", answer.dump().substr(0, 160));
        }
        // (f) an object with no relation, or only unknown evidence, is unknown.
        {
            Json objects = Json::array({Object("c1", "cell", "$and", {})});
            ResolveQuery query;
            query.id = "c1";
            const Json empty = ResolveProvenance(objects, query);
            Check(empty.value("state", "") == "unknown" &&
                      empty["reason"].value("code", "") == "provenance.no_relation",
                  "u4.5/resolve: no relation is unknown", empty["reason"].dump());
            Json with_unknown = Json::array(
                {Object("c2", "cell", "$xor", {Relation("unknown")})});
            ResolveQuery query2;
            query2.id = "c2";
            const Json unknown = ResolveProvenance(with_unknown, query2);
            Check(unknown.value("state", "") == "unknown" &&
                      unknown["reason"].value("code", "") ==
                          "provenance.unknown_evidence",
                  "u4.5/resolve: unknown evidence is unknown",
                  unknown["reason"].dump());
        }
        // (g) a revision or config mismatch is stale, with what was recorded.
        {
            Json objects = Json::array(
                {Object("c1", "cell", "$and", {Relation("pass_json")}, "v1")});
            ResolveQuery query;
            query.id = "c1";
            query.revision = "v2";
            const Json stale = ResolveProvenance(objects, query);
            Check(stale.value("state", "") == "stale" &&
                      stale["reason"].value("code", "") ==
                          "provenance.stale_revision",
                  "u4.5/resolve: a revision mismatch is stale",
                  stale["reason"].dump());
            Check(stale["recorded"].value("revision", "") == "v1",
                  "u4.5/resolve: the stale answer says what was recorded");
            Json configured = Json::array(
                {Object("c1", "cell", "$and", {Relation("pass_json")}, "v1")});
            configured[0]["config"] = "cfg-a";
            ResolveQuery query2;
            query2.id = "c1";
            query2.config = "cfg-b";
            const Json stale_config = ResolveProvenance(configured, query2);
            Check(stale_config["reason"].value("code", "") ==
                      "provenance.stale_config",
                  "u4.5/resolve: a config mismatch is stale",
                  stale_config["reason"].dump());
        }
        // (h) refusals: no match, and a query that names both id and name.
        {
            Json objects = Json::array(
                {Object("c1", "cell", "$and", {Relation("pass_json")})});
            ResolveQuery missing;
            missing.id = "ghost";
            Check(ResolveProvenance(objects, missing)["reason"].value("code", "") ==
                      "provenance.no_object",
                  "u4.5/resolve: an unknown id is reported as no_object");
            ResolveQuery both;
            both.id = "c1";
            both.name = "$and";
            Check(ResolveProvenance(objects, both)["reason"].value("code", "") ==
                      "provenance.ambiguous_query",
                  "u4.5/resolve: naming both id and name is refused");
            ResolveQuery empty;
            Check(ResolveProvenance(objects, empty)["reason"].value("code", "") ==
                      "provenance.empty_query",
                  "u4.5/resolve: an empty query is refused");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_resolve_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_resolve_test passed\n");
    return 0;
}

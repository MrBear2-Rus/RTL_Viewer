// U4.4: cross-layer queries.  A name is not an identity: the query must carry the
// definition, the instance and the specialisation, and an ambiguous query returns its
// candidates instead of picking one.
#include <cstdio>
#include <string>

#include "graph_edit/u2_query.h"

using sigflow::graph_edit::CrossLayerChain;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::ObjectQuery;
using sigflow::graph_edit::ObjectScope;
using sigflow::graph_edit::QueryObject;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

// Two definitions that both contain a cell called `$and`, one instance of each, and a
// parameterised instance of `leaf`.
Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"top", "dtop"},
                  {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                         {"ports", Json::array()}},
                                        {{"id", "dleaf"}, {"name", "leaf"},
                                         {"ports", Json::array()}}})},
                  {"ports", Json::array()},
                  {"instances", Json::array({{{"id", "i1"}, {"name", "u_leaf"},
                                              {"parent", "dtop"},
                                              {"module_ref", "leaf"}},
                                             {{"id", "i2"}, {"name", "u_leaf_p"},
                                              {"parent", "dtop"},
                                              {"module_ref", "leaf"},
                                              {"specialization", "leaf_W8"}}})},
                  {"cells", Json::array({{{"id", "c1"}, {"name", "$and"},
                                          {"parent", "dtop"}, {"cell_type", "$and"}},
                                         {{"id", "c2"}, {"name", "$and"},
                                          {"parent", "dleaf"}, {"cell_type", "$and"}}})},
                  {"nets", Json::array()},
                  {"connections", Json::array()}};
    return graph;
}

}  // namespace

int main() {
    try {
        const Json graph = Graph();

        // (a) a bare name that occurs twice is ambiguous, and says so with candidates.
        {
            ObjectQuery query;
            query.kind = "cell";
            query.name = "$and";
            const Json answer = QueryObject(graph, query);
            Check(!answer.value("ok", true) &&
                      answer["refusal"].value("code", "") == "query.ambiguous",
                  "u4.4/query: a name in two definitions is ambiguous",
                  answer["refusal"].dump().substr(0, 200));
            const Json candidates = answer["refusal"].value("candidates", Json::array());
            Check(candidates.size() == 2,
                  "u4.4/query: both candidates are returned", candidates.dump());
            Check(answer["refusal"].value("message", "").find("specialisation") !=
                      std::string::npos,
                  "u4.4/query: the refusal says which scope to add",
                  answer["refusal"].value("message", ""));
        }
        // (b) adding the definition makes it unique, and the scope says where it lives.
        {
            ObjectQuery query;
            query.kind = "cell";
            query.name = "$and";
            query.definition = "leaf";
            const Json answer = QueryObject(graph, query);
            Check(answer.value("ok", false), "u4.4/query: a scoped query resolves",
                  answer.dump().substr(0, 200));
            Check(answer["object"].value("id", "") == "c2",
                  "u4.4/query: the leaf cell is the answer",
                  answer["object"].value("id", ""));
            Check(answer["scope"].value("definition_name", "") == "leaf" &&
                      answer["scope"].value("layer", "") == "elaborated",
                  "u4.4/query: the scope names the definition and the layer",
                  answer["scope"].dump());
        }
        // (c) a specialisation is part of the identity.
        {
            ObjectQuery query;
            query.kind = "instance";
            query.name = "u_leaf_p";
            query.specialization = "leaf_W8";
            const Json answer = QueryObject(graph, query);
            Check(answer.value("ok", false),
                  "u4.4/query: a specialised instance resolves by its specialisation",
                  answer.dump().substr(0, 160));
            ObjectQuery wrong;
            wrong.kind = "instance";
            wrong.name = "u_leaf_p";
            wrong.specialization = "leaf_W16";
            const Json mismatch = QueryObject(graph, wrong);
            Check(!mismatch.value("ok", true) &&
                      mismatch["refusal"].value("code", "") == "query.not_found",
                  "u4.4/query: the wrong specialisation does not match",
                  mismatch["refusal"].dump());
        }
        // (d) refusals: empty query, unknown kind, unknown definition, absent object.
        {
            ObjectQuery empty;
            Check(QueryObject(graph, empty)["refusal"].value("code", "") ==
                      "query.empty_query",
                  "u4.4/query: an empty query is refused");
            ObjectQuery kind;
            kind.kind = "sprocket";
            kind.name = "x";
            Check(QueryObject(graph, kind)["refusal"].value("code", "") ==
                      "query.unknown_kind",
                  "u4.4/query: an unknown kind is refused");
            ObjectQuery definition;
            definition.kind = "cell";
            definition.name = "$and";
            definition.definition = "ghost";
            Check(QueryObject(graph, definition)["refusal"].value("code", "") ==
                      "query.unknown_definition",
                  "u4.4/query: an unknown definition is refused");
            ObjectQuery absent;
            absent.name = "nothing";
            Check(QueryObject(graph, absent)["refusal"].value("code", "") ==
                      "query.not_found",
                  "u4.4/query: an absent object is not found");
        }
        // (e) a query by id resolves without a scope.
        {
            ObjectQuery query;
            query.id = "i2";
            const Json answer = QueryObject(graph, query);
            Check(answer.value("ok", false) &&
                      answer["object"].value("name", "") == "u_leaf_p",
                  "u4.4/query: an id is already unambiguous",
                  answer.dump().substr(0, 160));
        }
        // (f) the cross-layer chain names the definition and its instances.
        {
            const Json chain = CrossLayerChain(graph, "c2");
            Check(chain.value("ok", false), "u4.4/query: the chain resolves",
                  chain.dump().substr(0, 200));
            Check(chain.value("definition_name", "") == "leaf",
                  "u4.4/query: the chain names the definition");
            Check(chain["instances"].size() == 2,
                  "u4.4/query: both instances of the definition are listed",
                  chain["instances"].dump());
            bool specialised = false;
            for (const auto& instance : chain["instances"]) {
                if (instance.value("specialization", "") == "leaf_W8")
                    specialised = true;
            }
            Check(specialised,
                  "u4.4/query: the parameterised instance keeps its specialisation");
            Check(chain.value("note", "").find("specialisation") != std::string::npos,
                  "u4.4/query: the chain says what an unambiguous query needs");
        }
        // (g) an instance's own scope lists what it elaborates.
        {
            const Json scope = ObjectScope(graph, "i1");
            Check(scope.value("kind", "") == "instance",
                  "u4.4/query: the instance scope names its kind", scope.dump());
            Check(scope.contains("elaborates") && scope["elaborates"].size() == 1 &&
                      scope["elaborates"][0].get<std::string>() == "dleaf",
                  "u4.4/query: the instance names the definition it elaborates",
                  scope["elaborates"].dump());
        }
        // (h) an unknown id is refused by ObjectScope and the chain.
        {
            const Json scope = ObjectScope(graph, "ghost");
            Check(scope.value("ok", true) == false,
                  "u4.4/query: an unknown id has no scope");
            const Json chain = CrossLayerChain(graph, "ghost");
            Check(!chain.value("ok", true),
                  "u4.4/query: an unknown id has no chain");
        }
        // (i) queries are deterministic.
        {
            ObjectQuery query;
            query.kind = "cell";
            query.name = "$and";
            query.definition = "top";
            Check(QueryObject(graph, query).dump() == QueryObject(graph, query).dump(),
                  "u4.4/query: two identical queries agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_query_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_query_test passed\n");
    return 0;
}

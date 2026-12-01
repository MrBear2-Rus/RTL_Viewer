#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U4.4: cross-layer and hierarchical queries.
//
// A cell name is not an identity.  The same name occurs in several definitions, a
// definition is instantiated several times, and a parameterised instance is a
// specialisation of one module.  A query therefore carries the scope it means -
// definition, instance path, specialisation and configuration - and the answer says
// which layer it came from.  A query that cannot be answered uniquely returns the
// candidates instead of picking one.
using Json = nlohmann::json;

inline constexpr const char* kQuerySchema = "sigflow.ir/object-query/1";

struct ObjectQuery {
    std::string kind;            // def | port | instance | cell | net | "" (any)
    std::string id;              // exact id, or
    std::string name;            // exact name within the scope
    std::string definition;      // definition id or name the object lives in
    std::string instance;        // instance path (the instance the object belongs to)
    std::string specialization;  // the parameterised base of an instance
    std::string config;          // configuration identity the answer must match
};

// Answers the query: {"ok":true,"object":{...},"scope":{...}} or a refusal
// (`query.not_found`, `query.ambiguous`, `query.scope_mismatch`,
// `query.empty_query`, `query.unknown_kind`).
Json QueryObject(const Json& graph, const ObjectQuery& query);

// The layer an object belongs to, and the scope needed to name it again.
Json ObjectScope(const Json& graph, const std::string& object_id);

// The cross-layer chain of one object: the object, its definition, the instances
// that elaborate that definition and, for a parameterised instance, the
// specialisation.  This is what a query has to carry to be unambiguous.
Json CrossLayerChain(const Json& graph, const std::string& object_id);

}  // namespace sigflow::graph_edit

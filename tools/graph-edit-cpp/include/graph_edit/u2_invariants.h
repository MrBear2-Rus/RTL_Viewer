#pragma once

// U2.6 -- cross-layer invariants and the independent semantic comparison entry.
//
// Every check here answers a question the layers alone cannot: is an object
// visible exactly once, does a cross-layer reference resolve, do two bit slices
// overlap, does a stored reference still belong to this revision, does a layout
// change leave semantics untouched, and does an operation plus its inverse
// return to the same state.
//
// The semantic comparison is genuinely two implementations: EvaluateReference
// drives the bit-vector primitives, EvaluateIndependent recomputes the same
// answer from machine arithmetic and an explicit four-state table. They must
// agree over a corpus, which is what makes the corpus evidence rather than
// assertion.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

#include "graph_edit/identity.h"
#include "graph_edit/u2_behavior.h"
#include "graph_edit/u2_identity.h"
#include "graph_edit/u2_layers.h"
#include "graph_edit/u2_types.h"

namespace sigflow::graph_edit::u2 {

struct InvariantViolation {
    std::string code;
    std::string message;
    std::vector<std::string> object_ids;
};

struct InvariantReport {
    std::vector<InvariantViolation> violations;

    bool ok() const { return violations.empty(); }
    nlohmann::json ToJson() const;
};

struct InvariantOptions {
    // Objects the caller believes exist in this bundle.
    std::vector<ObjectIdentity> identities;
    // References issued earlier; each must still be valid for this bundle.
    std::vector<ObjectRef> references;
    // Behavioural model to fold in.
    std::vector<ProcessModel> processes;
    std::vector<StorageModel> storage;
};

// Runs every check. Returns false only for a programming error (null output);
// a failed invariant is reported in `report`, never thrown.
bool CheckInvariants(const LayeredIrBundle& bundle, const InvariantOptions& options,
                     InvariantReport* report, std::string* error);

// An operation followed by its inverse must restore the exact prior state.
bool CheckInverseOperation(const LayeredIrBundle& before,
                           const LayeredIrBundle& after_forward,
                           const LayeredIrBundle& after_inverse, std::string* error);

// A layout-only edit must leave the semantic digest untouched.
bool CheckLayoutIndependence(const LayeredIrBundle& before, const LayeredIrBundle& after,
                             std::string* error);

// Encoding, decoding and re-encoding must be byte identical, and the decoded
// bundle must still validate.
bool CheckCanonicalRoundTrip(const LayeredIrBundle& bundle, nlohmann::json* encoded,
                             std::string* error);

// ---------------------------------------------------------------------------
// Independent semantic comparison
// ---------------------------------------------------------------------------

struct DifferentialCase {
    BinaryOp op = BinaryOp::add;
    std::string lhs;
    std::string rhs;
};

struct DifferentialResult {
    std::size_t cases = 0;
    std::size_t mismatches = 0;
    std::vector<std::string> examples;
};

// Reference path: bit-vector primitives.
LogicValue EvaluateReference(BinaryOp op, const LogicValue& lhs, const LogicValue& rhs);
// Independent path: machine arithmetic plus an explicit four-state table. It
// shares no code with EvaluateReference on purpose.
LogicValue EvaluateIndependent(BinaryOp op, const LogicValue& lhs, const LogicValue& rhs);

DifferentialResult CompareSemantics(const std::vector<DifferentialCase>& cases);
// Every value pair of a fully known `width`-bit operand for each operator.
std::vector<DifferentialCase> ExhaustiveKnownCases(std::uint32_t width,
                                                   const std::vector<BinaryOp>& ops);
// Bitwise cases that include x and z, plus arithmetic cases that must poison.
std::vector<DifferentialCase> FourStateCases();

}  // namespace sigflow::graph_edit::u2

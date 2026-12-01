// The one definition of "a document's identity".
//
// The store, the layer envelopes and the graph blocks all name content by a digest, and the
// code base offers three spellings of it:
//
//   CanonicalJson(value)              = the canonical text (value.dump(), finite numbers only)
//   DigestOfCanonicalJson(text)       = Sha256Hex(text)
//   JsonDigest(value)                 = DigestOfCanonicalJson(CanonicalJson(value))
//
// Block addressing failed once because two of these were assumed to disagree. This suite
// pins the relation so that assumption can never come back: on any value, the three spellings
// agree, re-parsing does not change the answer, and key order does not matter.
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "graph_edit/transaction.h"
#include "graph_edit/u2_layers.h"

using namespace sigflow::graph_edit;
using namespace sigflow::graph_edit::u2;

namespace {

int failures = 0;

void Check(bool condition, const std::string& label) {
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", label.c_str());
    if (!condition) ++failures;
}

// Values chosen for the places a JSON writer can differ: key order, nesting, numbers,
// unicode, empty containers, and a string that looks like JSON.
std::vector<nlohmann::json> Corpus() {
    return {
        nlohmann::json::object(),
        nlohmann::json::array(),
        nlohmann::json(0),
        nlohmann::json(-17),
        nlohmann::json(3.5),
        nlohmann::json(true),
        nlohmann::json(nullptr),
        nlohmann::json(""),
        nlohmann::json("含中文 ✓ \u00e9"),
        nlohmann::json("{\"looks\":\"like json\"}"),
        nlohmann::json::parse(R"({"b":1,"a":2})"),
        nlohmann::json::parse(R"({"a":2,"b":1})"),
        nlohmann::json::parse(R"({"nested":{"list":[1,{"deep":[true,null]}],"empty":{}}})"),
        nlohmann::json::parse(R"({"usesites":[{"id":"u1","bit":3},{"id":"u2","bit":-1}]})"),
        nlohmann::json::parse(R"([[],{},[{}],""])"),
    };
}

void CheckAgreement() {
    for (const auto& value : Corpus()) {
        const std::string canonical = CanonicalJson(value);
        const std::string via_text = DigestOfCanonicalJson(canonical);
        const std::string via_value = JsonDigest(value);
        const std::string via_bytes = sigflow::graph_edit::Sha256Hex(canonical);
        Check(canonical == value.dump(), "identity: canonical text is the dropped form");
        Check(via_text == via_value, "identity: DigestOfCanonicalJson == JsonDigest");
        Check(via_bytes == via_value, "identity: Sha256Hex(canonical) == JsonDigest");
        Check(via_value.size() == 64, "identity: a digest is a 64 character hex string");
    }
}

void CheckIdempotence() {
    for (const auto& value : Corpus()) {
        const nlohmann::json reparsed = nlohmann::json::parse(value.dump());
        Check(JsonDigest(reparsed) == JsonDigest(value),
              "identity: re-parsing does not change the digest");
        Check(DigestOfCanonicalJson(reparsed.dump()) == JsonDigest(value),
              "identity: hashing the re-dumped text gives the same digest");
    }
}

void CheckKeyOrder() {
    const nlohmann::json left = nlohmann::json::parse(R"({"a":1,"b":2,"c":3})");
    const nlohmann::json right = nlohmann::json::parse(R"({"c":3,"a":1,"b":2})");
    Check(left.dump() == right.dump(), "identity: key order does not reach the text");
    Check(JsonDigest(left) == JsonDigest(right), "identity: key order does not reach the digest");
}

void CheckArrayOrderMatters() {
    const nlohmann::json left = nlohmann::json::parse(R"({"a":[1,2]})");
    const nlohmann::json right = nlohmann::json::parse(R"({"a":[2,1]})");
    Check(JsonDigest(left) != JsonDigest(right), "identity: array order is part of the digest");
}

void CheckNonFiniteRefused() {
    nlohmann::json value = {{"x", 1.0}};
    value["x"] = std::numeric_limits<double>::infinity();
    std::string message;
    bool refused = false;
    try {
        (void)CanonicalJson(value);
    } catch (const std::exception& exception) {
        refused = true;
        message = exception.what();
    }
    Check(refused, "identity: a non-finite number is refused, not silently hashed");
    Check(!message.empty(), "identity: the refusal says why");
}

// The block contract itself: a block's identity is JsonDigest(block value), and the blob that
// carries it is stored under the same digest, so a block can be checked from either side.
void CheckBlockContract() {
    const nlohmann::json graph = nlohmann::json::parse(
        R"({"schema":"sigflow.sgraph/1","top":"t","defs":[{"id":"d"}],"ports":[],"usesites":[{"id":"u"},"x"]})");
    const nlohmann::json block = graph.at("usesites");
    const std::string digest = JsonDigest(block);
    const std::string text = CanonicalJson(block);
    Check(DigestOfCanonicalJson(text) == digest, "identity: a block's digest names its bytes");
    Check(JsonDigest(nlohmann::json::parse(text)) == digest,
          "identity: a block read back from its bytes has the same digest");
}

}  // namespace

int main() {
    CheckAgreement();
    CheckIdempotence();
    CheckKeyOrder();
    CheckArrayOrderMatters();
    CheckNonFiniteRefused();
    CheckBlockContract();
    if (failures == 0) {
        std::printf("SUMMARY digest_identity_test passed\n");
        return 0;
    }
    std::printf("SUMMARY digest_identity_test failed: %d\n", failures);
    return 1;
}

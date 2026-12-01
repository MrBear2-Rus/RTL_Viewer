// U8.5: four-state and library-model capabilities.  A 2-state proof cannot authorise a
// four-state claim, and an unmodelled primitive cannot authorise anything about its insides.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u8_fourstate.h"

using sigflow::graph_edit::CheckStateCoverage;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::RequirementOf;
using sigflow::graph_edit::StateCapabilities;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Request(Json required, Json capabilities) {
    Json request = Json::object();
    request["required"] = required;
    request["proof"] = {{"capabilities", capabilities}};
    return request;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the capabilities are separate, not summed.
        {
            const Json matrix = StateCapabilities();
            Check(matrix.value("ok", false), "u8.5/state: the matrix is produced",
                  matrix.dump().substr(0, 160));
            Check(matrix["capabilities"].size() == 5,
                  "u8.5/state: there are five capabilities",
                  std::to_string(matrix["capabilities"].size()));
            bool has_two = false, has_x = false, has_z = false, has_full = false;
            for (const auto& item : matrix["capabilities"]) {
                const std::string name = item.value("name", "");
                if (name == "two_state") has_two = true;
                if (name == "x_aware") has_x = true;
                if (name == "z_aware") has_z = true;
                if (name == "four_state") has_full = true;
            }
            Check(has_two && has_x && has_z && has_full,
                  "u8.5/state: 2-state, X, Z and four-state are all named");
            // 2-state explicitly says it cannot see X or Z.
            bool two_state_blind = false;
            for (const auto& item : matrix["capabilities"]) {
                if (item.value("name", "") != "two_state") continue;
                for (const auto& cannot : item["cannot"]) {
                    if (cannot.get<std::string>() == "X") two_state_blind = true;
                }
            }
            Check(two_state_blind, "u8.5/state: 2-state declares that it cannot see X");
        }
        // (b) requirements map to the capabilities they need.
        {
            Check(RequirementOf("2-state").value("needs", Json::array()).empty(),
                  "u8.5/state: a 2-state edit needs no four-state coverage");
            const Json x = RequirementOf("x");
            Check(x["needs"].size() == 1 && x["needs"][0].get<std::string>() == "x_aware",
                  "u8.5/state: an X requirement needs x_aware",
                  x["needs"].dump());
            const Json z = RequirementOf("z");
            Check(z["needs"][0].get<std::string>() == "z_aware",
                  "u8.5/state: a Z requirement needs z_aware");
            const Json primitive = RequirementOf("primitive");
            Check(primitive["needs"][0].get<std::string>() == "primitive_model",
                  "u8.5/state: a primitive requirement needs the library model");
            Check(!RequirementOf("magic").value("ok", true),
                  "u8.5/state: an unknown requirement is refused");
        }
        // (c) THE rule: a 2-state proof cannot cover a four-state requirement.
        {
            Json required = Json::array();
            required.push_back("x");
            Json covered = Json::array();
            covered.push_back("two_state");
            const Json refused = CheckStateCoverage(Request(required, covered));
            Check(!refused.value("ok", true),
                  "u8.5/state: a 2-state proof cannot cover an X requirement");
            Check(refused["refusal"].value("code", "") == "state.coverage_missing",
                  "u8.5/state: the refusal says coverage is missing",
                  refused["refusal"].dump());
            Check(refused["refusal"].value("message", "").find("2-state only") !=
                      std::string::npos,
                  "u8.5/state: the refusal says exactly why it is not a four-state claim",
                  refused["refusal"].value("message", ""));
            Check(refused["missing"].size() == 1,
                  "u8.5/state: the missing requirement is listed",
                  refused["missing"].dump());
        }
        // (d) an x_aware proof covers X but still not Z.
        {
            Json required = Json::array();
            required.push_back("x");
            Json covered = Json::array();
            covered.push_back("x_aware");
            Check(CheckStateCoverage(Request(required, covered)).value("ok", false),
                  "u8.5/state: x_aware covers an X requirement");
            Json both = Json::array();
            both.push_back("x");
            both.push_back("z");
            const Json partial = CheckStateCoverage(Request(both, covered));
            Check(!partial.value("ok", true),
                  "u8.5/state: x_aware does not cover Z");
            Check(partial["missing"].size() == 1 &&
                      partial["missing"][0].value("requirement", "") == "z",
                  "u8.5/state: only the Z requirement is missing",
                  partial["missing"].dump());
        }
        // (e) four_state covers both X and Z.
        {
            Json required = Json::array();
            required.push_back("x");
            required.push_back("z");
            required.push_back("2-state");
            Json covered = Json::array();
            covered.push_back("four_state");
            const Json ok = CheckStateCoverage(Request(required, covered));
            Check(ok.value("ok", false), "u8.5/state: four_state covers X and Z",
                  ok.dump().substr(0, 200));
            Check(ok["satisfied"].size() == 3,
                  "u8.5/state: every requirement is satisfied",
                  ok["satisfied"].dump());
        }
        // (f) a primitive without a library model cannot be covered.
        {
            Json required = Json::array();
            required.push_back("primitive");
            Json covered = Json::array();
            covered.push_back("four_state");       // even the full model is not a library model
            const Json refused = CheckStateCoverage(Request(required, covered));
            Check(!refused.value("ok", true),
                  "u8.5/state: four_state is not a library model for a primitive");
            Json with_model = Json::array();
            with_model.push_back("primitive_model");
            Check(CheckStateCoverage(Request(required, with_model)).value("ok", false),
                  "u8.5/state: a declared library model covers a primitive");
        }
        // (g) a 2-state requirement is satisfied by anything.
        {
            Json required = Json::array();
            required.push_back("2-state");
            Json covered = Json::array();
            covered.push_back("two_state");
            Check(CheckStateCoverage(Request(required, covered)).value("ok", false),
                  "u8.5/state: a 2-state edit is covered by a 2-state proof");
        }
        // (h) bad requests are refused.
        {
            Check(!CheckStateCoverage(Json::object()).value("ok", true),
                  "u8.5/state: a request without requirements is refused");
            Json required = Json::array();
            required.push_back("x");
            Json no_proof = {{"required", required}};
            Check(!CheckStateCoverage(no_proof).value("ok", true) ||
                      !CheckStateCoverage(no_proof).value("covered", true),
                  "u8.5/state: a request without a proof does not cover anything");
        }
        // (i) the answer is deterministic.
        {
            Json required = Json::array();
            required.push_back("z");
            Json covered = Json::array();
            covered.push_back("z_aware");
            const Json a = CheckStateCoverage(Request(required, covered));
            const Json b = CheckStateCoverage(Request(required, covered));
            Check(a.dump() == b.dump(), "u8.5/state: two checks agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u8_fourstate_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u8_fourstate_test passed\n");
    return 0;
}

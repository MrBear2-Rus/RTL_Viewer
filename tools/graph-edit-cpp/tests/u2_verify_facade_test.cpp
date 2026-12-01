// The verification façade: a verdict only claims the checks that were requested, and
// an empty request is refused instead of passed.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_verify_facade.h"

using sigflow::graph_edit::Json;
using sigflow::graph_edit::VerifyCandidate;
using sigflow::graph_edit::VerifyRequest;

namespace {

namespace fs = std::filesystem;

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Net(const std::string& id, const std::string& name) {
    return {{"id", id}, {"parent", "dtop"}, {"name", name}, {"width", 1}};
}

Json Conn(const std::string& owner, const std::string& pin, const std::string& direction,
          std::initializer_list<std::string> nets) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    return {{"parent", "dtop"}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", ids}};
}

// top(a -> y, v): u1 drives y, an unrelated u2 drives v, and every connection has
// an id (ObservationPoints keys driver observations by connection id).
Json Graph(const std::string& version = "v1") {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"top", "dtop"}, {"version", version},
                  {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                         {"ports", Json::array({"pa", "py", "pv"})}}})},
                  {"ports", Json::array({{{"id", "pa"}, {"name", "a"},
                                          {"parent", "dtop"}, {"direction", "input"},
                                          {"width", 1}},
                                         {{"id", "py"}, {"name", "y"},
                                          {"parent", "dtop"}, {"direction", "output"},
                                          {"width", 1}},
                                         {{"id", "pv"}, {"name", "v"},
                                          {"parent", "dtop"}, {"direction", "output"},
                                          {"width", 1}}})},
                  {"instances", Json::array({{{"id", "i1"}, {"name", "u1"},
                                              {"parent", "dtop"},
                                              {"module_ref", "inv"}},
                                             {{"id", "i2"}, {"name", "u2"},
                                              {"parent", "dtop"},
                                              {"module_ref", "inv"}}})},
                  {"cells", Json::array()},
                  {"nets", Json::array({Net("na", "a"), Net("ny", "y"),
                                        Net("nv", "v")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("i1", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("i1", "y", "output", {"ny"}));
    graph["connections"].push_back(Conn("py", "y", "output", {"ny"}));
    graph["connections"].push_back(Conn("i2", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("i2", "y", "output", {"nv"}));
    graph["connections"].push_back(Conn("pv", "v", "output", {"nv"}));
    int id = 0;
    for (auto& connection : graph["connections"]) {
        connection["id"] = "c" + std::to_string(++id);
    }
    return graph;
}

bool HasCheck(const Json& result, const std::string& id) {
    for (const auto& check : result["checks"]) {
        if (check.value("id", "") == id) return true;
    }
    return false;
}

bool Skipped(const Json& result, const std::string& id) {
    for (const auto& item : result["skipped"]) {
        if (item.value("id", "") == id) return true;
    }
    return false;
}

}  // namespace

int main() {
    try {
        // (a) an empty request is refused, not passed.
        {
            VerifyRequest request;
            const Json result = VerifyCandidate(request);
            Check(!result.value("ok", true) &&
                      result.value("verdict", "") == "refused",
                  "u4.4/verify: an empty request is refused",
                  result.dump().substr(0, 200));
            Check(result["refusal"].value("code", "") ==
                      "verification.nothing_requested",
                  "u4.4/verify: the refusal says nothing was requested");
        }
        // (b) a structure-only request proves, and lists what it did not run.
        {
            VerifyRequest request;
            request.base_graph = Graph();
            request.candidate_graph = Graph();
            const Json result = VerifyCandidate(request);
            Check(result.value("ok", false) && result.value("verdict", "") == "proved",
                  "u4.4/verify: an identical candidate proves structurally",
                  result.dump().substr(0, 200));
            Check(HasCheck(result, "structure"), "u4.4/verify: the structure check ran");
            Check(Skipped(result, "equivalence") && Skipped(result, "preserve"),
                  "u4.4/verify: the checks that were not run are listed as skipped",
                  result["skipped"].dump());
            Check(result.value("claim", "").find("not claimed") != std::string::npos,
                  "u4.4/verify: the claim says the skipped checks are not claimed",
                  result.value("claim", ""));
        }
        // (c) a differing candidate fails, and names the failing check.
        {
            Json candidate = Graph("v2");
            candidate["instances"][0]["module_ref"] = "inv2";
            VerifyRequest request;
            request.base_graph = Graph();
            request.candidate_graph = candidate;
            const Json result = VerifyCandidate(request);
            Check(!result.value("ok", true) && result.value("verdict", "") == "failed",
                  "u4.4/verify: a structural difference fails the verdict");
            const Json failed = result["refusal"].value("failed", Json::array());
            Check(failed.size() == 1 &&
                      failed[0].get<std::string>() == "structure",
                  "u4.4/verify: the failing check is named", failed.dump());
            Check(result["checks"][0]["differences"].size() > 0,
                  "u4.4/verify: the difference is carried into the report");
        }
        // (d) a postcondition plus a preserve domain both run.
        {
            VerifyRequest request;
            request.candidate_graph = Graph();
            request.intent = {{"owner", "u1"}, {"pin", "a"},
                              {"src_owner", "pa"}, {"src_pin", "a"}};
            request.preserve_requested = true;
            request.preserve_definition = "top";
            request.edited_owner = "u1";
            const Json result = VerifyCandidate(request);
            Check(HasCheck(result, "postcondition"),
                  "u4.4/verify: the postcondition ran", result.dump().substr(0, 200));
            Check(result["checks"][0].value("ok", false),
                  "u4.4/verify: the declared connect is confirmed",
                  result["checks"][0].dump());
            bool preserve = false;
            bool preserve_ok = false;
            for (const auto& check : result["checks"]) {
                if (check.value("id", "") != "preserve") continue;
                preserve = true;
                preserve_ok = check.value("ok", false);
            }
            Check(preserve, "u4.4/verify: the preserve check ran");
            // `y` is driven by the edited instance, so the only observable left is
            // the port pair; the check must still be a real, non-empty domain.
            Check(preserve_ok,
                  "u4.4/verify: the preserve domain is non-empty and reported",
                  result["checks"].dump().substr(0, 300));
        }
        // (e) an incomplete intent fails instead of silently passing.
        {
            VerifyRequest request;
            request.candidate_graph = Graph();
            request.intent = {{"owner", "u1"}};
            const Json result = VerifyCandidate(request);
            Check(!result.value("ok", true),
                  "u4.4/verify: an incomplete connect fails the verdict");
            bool failed_postcondition = false;
            for (const auto& check : result["checks"]) {
                if (check.value("id", "") == "postcondition" &&
                    !check.value("ok", true)) {
                    failed_postcondition = true;
                }
            }
            Check(failed_postcondition,
                  "u4.4/verify: the incomplete postcondition is the failing one");
        }
        // (f) equivalence-only requests run the engine and report its method.
        {
            namespace fs2 = std::filesystem;
            const fs2::path root = fs2::temp_directory_path() / "sigflow-u2-facade";
            std::error_code ec;
            fs2::remove_all(root, ec);
            fs2::create_directories(root / "rtl", ec);
            std::ofstream(root / "rtl/design.v") <<
                "module top(input a, input b, output y);\n  assign y = a & b;\nendmodule\n";
            std::ofstream(root / "design.json") <<
                "{\"schema\":\"sigflow.sgraph-project/1\",\"files\":[\"rtl/design.v\"],"
                "\"top\":\"top\",\"language\":\"verilog-2005\",\"device\":\"generic\","
                "\"libraries\":[\"builtin:yosys\"],\"primitives\":[\"builtin:generic\"],"
                "\"includes\":[],\"defines\":[],\"params\":{},"
                "\"synth\":{\"id\":\"hier-proc-optclean\"}}";
            VerifyRequest request;
            request.equivalence_config = (root / "design.json").string();
            request.candidate_sources = Json::array(
                {{{"name", "design.v"},
                  {"text", "module top(input a, input b, output y);\n"
                           "  wire t;\n  assign t = a & b;\n  assign y = t;\n"
                           "endmodule\n"}}});
            const Json result = VerifyCandidate(request);
            Check(HasCheck(result, "equivalence"),
                  "u4.4/verify: the equivalence check ran",
                  result.dump().substr(0, 240));
            bool equivalent = false;
            std::string method;
            for (const auto& check : result["checks"]) {
                if (check.value("id", "") != "equivalence") continue;
                equivalent = check.value("equivalent", false);
                method = check.value("method", "");
            }
            Check(equivalent, "u4.4/verify: the candidate is proved equivalent");
            Check(method == "miter+sat", "u4.4/verify: the method is miter+sat", method);
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_verify_facade_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_verify_facade_test passed\n");
    return 0;
}

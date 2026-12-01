// U8.4: sequential proofs.  The assumptions are read off the design, an edit that changes
// what state means needs a checked state mapping, and an insufficient proof may only preview.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u8_sequential.h"

using sigflow::graph_edit::CheckSequentialProof;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::SequentialAssumptions;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Net(const std::string& id, const std::string& name) {
    return {{"id", id}, {"parent", "d1"}, {"name", name}, {"width", 1}};
}

Json Cell(const std::string& id, const std::string& type) {
    return {{"id", id}, {"name", "$" + type + "$" + id}, {"parent", "d1"},
            {"cell_type", type}};
}

Json Conn(const std::string& owner, const std::string& pin, const std::string& direction,
          const std::string& net) {
    return {{"id", "c_" + owner + "_" + pin}, {"parent", "d1"}, {"owner", owner},
            {"pin", pin}, {"direction", direction}, {"net_ids", Json::array({net})}};
}

// One clocked register with an async reset, and optionally a second clock domain.
Json Graph(bool second_domain = false, bool latch = false) {
    Json cells = Json::array({Cell("k1", "$adff")});
    if (second_domain) cells.push_back(Cell("k2", "$adff"));
    if (latch) cells.push_back(Cell("k3", "$dlatch"));
    Json graph = {{"schema", "sigflow.sgraph/1"},
                  {"version", "v1"},
                  {"top", "d1"},
                  {"defs", Json::array({{{"id", "d1"}, {"name", "top"},
                                         {"ports", Json::array()},
                                         {"instances", Json::array()},
                                         {"cells", Json::array()}}})},
                  {"ports", Json::array()},
                  {"instances", Json::array()},
                  {"cells", cells},
                  {"nets", Json::array({Net("n_clk", "clk"), Net("n_clk2", "clk2"),
                                        Net("n_rst", "rst"), Net("n_q", "q"),
                                        Net("n_d", "d"), Net("n_en", "en")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("k1", "CLK", "input", "n_clk"));
    graph["connections"].push_back(Conn("k1", "ARST", "input", "n_rst"));
    graph["connections"].push_back(Conn("k1", "D", "input", "n_d"));
    graph["connections"].push_back(Conn("k1", "Q", "output", "n_q"));
    if (second_domain) {
        graph["connections"].push_back(Conn("k2", "CLK", "input", "n_clk2"));
        graph["connections"].push_back(Conn("k2", "D", "input", "n_q"));
        graph["connections"].push_back(Conn("k2", "Q", "output", "n_d"));
    }
    if (latch) {
        graph["connections"].push_back(Conn("k3", "EN", "input", "n_en"));
        graph["connections"].push_back(Conn("k3", "D", "input", "n_d"));
        graph["connections"].push_back(Conn("k3", "Q", "output", "n_q"));
    }
    return graph;
}

Json Proof(const std::string& status, bool mapping_present, bool mapping_checked) {
    Json proof = Json::object();
    proof["status"] = status;
    Json mapping = Json::object();
    mapping["present"] = mapping_present;
    mapping["checked"] = mapping_checked;
    proof["state_mapping"] = mapping;
    return proof;
}

Json Request(const std::string& edit_class, const Json& proof) {
    Json request = Json::object();
    request["edit_class"] = edit_class;
    request["proof"] = proof;
    return request;
}

Json CdcProof() {
    Json proof = Proof("Proved", false, false);
    Json cdc = Json::object();
    cdc["declared"] = true;
    proof["cdc"] = cdc;
    return proof;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the assumptions are read off the design.
        {
            const Json assumptions = SequentialAssumptions(Graph(), "top");
            Check(assumptions.value("ok", false), "u8.4/seq: the assumptions are extracted",
                  assumptions.dump().substr(0, 200));
            Check(assumptions["counts"].value("clocks", 0) == 1,
                  "u8.4/seq: one clock is found",
                  assumptions["counts"].dump());
            Check(assumptions["counts"].value("resets", 0) == 1,
                  "u8.4/seq: the async reset is found");
            Check(assumptions["counts"].value("registers", 0) == 1,
                  "u8.4/seq: the register is counted");
            Check(!assumptions.value("multi_clock", true),
                  "u8.4/seq: a single domain is not multi-clock");
        }
        // (b) a second clock domain is reported, with the CDC assumption stated as missing.
        {
            const Json assumptions = SequentialAssumptions(Graph(true), "top");
            Check(assumptions.value("multi_clock", false),
                  "u8.4/seq: two clocks are reported");
            bool cdc_missing = false;
            for (const auto& item : assumptions["assumptions"]) {
                if (item.value("kind", "") == "cdc" && !item.value("declared", true)) {
                    cdc_missing = true;
                }
            }
            Check(cdc_missing, "u8.4/seq: the missing CDC assumption is stated");
        }
        // (c) a latch is named as unmodelled storage.
        {
            const Json assumptions = SequentialAssumptions(Graph(false, true), "top");
            Check(assumptions["counts"].value("latches", 0) == 1,
                  "u8.4/seq: the latch is counted");
            bool named = false;
            for (const auto& item : assumptions["assumptions"]) {
                if (item.value("kind", "") == "latch" &&
                    item.value("note", "").find("not modelled") != std::string::npos) {
                    named = true;
                }
            }
            Check(named, "u8.4/seq: the latch assumption says it is not modelled");
        }
        // (d) a pure combinational-class edit with a proof may commit.
        {
            const Json plan = CheckSequentialProof(
                Request("single_clock", Proof("Proved", false, false)));
            Check(plan.value("commit_allowed", false),
                  "u8.4/seq: a single-clock edit with a proof commits",
                  plan.dump().substr(0, 200));
            Check(plan.value("decision", "") == "commit",
                  "u8.4/seq: the decision is commit");
        }
        // (e) an async-reset edit without a state mapping is preview-only.
        {
            const Json plan = CheckSequentialProof(
                Request("async_reset", Proof("Proved", false, false)));
            Check(!plan.value("commit_allowed", true),
                  "u8.4/seq: async reset without a state mapping cannot commit");
            Check(plan.value("decision", "") == "preview_only",
                  "u8.4/seq: it stays a preview", plan.value("decision", ""));
            bool named = false;
            for (const auto& item : plan["reasons"]) {
                if (item.value("code", "") == "sequential.no_state_mapping") named = true;
            }
            Check(named, "u8.4/seq: the missing state mapping is the reason",
                  plan["reasons"].dump().substr(0, 240));
            Check(plan["refusal"].value("code", "") == "sequential.preview_only",
                  "u8.4/seq: the refusal says preview only");
        }
        // (f) with a checked mapping it commits; with an unchecked one it does not.
        {
            Check(CheckSequentialProof(Request("async_reset", Proof("Proved", true, true)))
                      .value("commit_allowed", false),
                  "u8.4/seq: a checked state mapping allows the commit");
            const Json unchecked =
                CheckSequentialProof(Request("fsm_recoding", Proof("Proved", true, false)));
            Check(!unchecked.value("commit_allowed", true),
                  "u8.4/seq: an unchecked mapping does not");
            bool named = false;
            for (const auto& item : unchecked["reasons"]) {
                if (item.value("code", "") == "sequential.state_mapping_unchecked")
                    named = true;
            }
            Check(named, "u8.4/seq: the unchecked mapping is named");
        }
        // (g) every state-changing class needs the mapping.
        {
            for (const char* edit_class : {"async_reset", "init_state", "fsm_recoding",
                                           "memory"}) {
                const Json plan = CheckSequentialProof(
                    Request(edit_class, Proof("Proved", false, false)));
                Check(!plan.value("commit_allowed", true),
                      std::string("u8.4/seq: ") + edit_class +
                          " cannot commit without a state mapping",
                      plan["reasons"].dump().substr(0, 160));
            }
        }
        // (h) multi-clock needs the CDC assumptions.
        {
            const Json without = CheckSequentialProof(
                Request("multi_clock", Proof("Proved", false, false)));
            Check(!without.value("commit_allowed", true),
                  "u8.4/seq: a multi-clock edit without CDC assumptions cannot commit");
            const Json with = CheckSequentialProof(Request("multi_clock", CdcProof()));
            Check(with.value("commit_allowed", false),
                  "u8.4/seq: with them it can", with["reasons"].dump().substr(0, 160));
        }
        // (i) a proof that is not Proved can never authorise a commit.
        {
            for (const char* status : {"Sampled", "Unknown", "Timeout", "Refuted"}) {
                const Json plan = CheckSequentialProof(
                    Request("single_clock", Proof(status, true, true)));
                Check(!plan.value("commit_allowed", true),
                      std::string("u8.4/seq: a ") + status + " proof cannot commit");
            }
        }
        // (j) a liveness claim without fairness is refused.
        {
            Json proof = Proof("Proved", false, false);
            proof["claims_liveness"] = true;
            const Json plan = CheckSequentialProof(Request("single_clock", proof));
            Check(!plan.value("commit_allowed", true),
                  "u8.4/seq: a liveness claim without fairness cannot commit");
            bool named = false;
            for (const auto& item : plan["reasons"]) {
                if (item.value("code", "") == "sequential.no_fairness") named = true;
            }
            Check(named, "u8.4/seq: the missing fairness assumption is named");
        }
        // (k) an unknown edit class is refused.
        {
            Check(!CheckSequentialProof(Request("mystery", Proof("Proved", false, false)))
                       .value("ok", true),
                  "u8.4/seq: an unknown edit class is refused");
            Check(!SequentialAssumptions(Graph(), "ghost").value("ok", true),
                  "u8.4/seq: an unknown definition is refused");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u8_sequential_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u8_sequential_test passed\n");
    return 0;
}

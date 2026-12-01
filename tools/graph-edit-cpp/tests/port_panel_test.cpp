// The port property panel's model: what it shows and what it refuses to offer.
//
// The panel itself is layout. Everything a person reads there -- the facts, the connections, the
// problems and which fields may be edited -- comes from PortPanelModel, so that is what this suite
// holds to account. Two properties matter most: a field the engine will refuse must be reported as
// not editable BEFORE the user types anything, and a connection problem must be visible rather than
// discovered at commit time.
#include <cstdio>
#include <string>

#include "graph_edit/u2_port_panel.h"
#include "u2_test_support.h"

using namespace sigflow::graph_edit::u2;
using Json = nlohmann::json;

namespace {

void Check(bool condition, const std::string& label) { u2_test::Check(condition, label); }

// leaf declares `din` literally as [3:0]; top instantiates it and binds all four bits.
Json Graph() {
    return {
        {"schema", "sigflow.sgraph/1"},
        {"version", "v1"},
        {"top", "dtop"},
        {"defs",
         Json::array({{{"id", "dtop"}, {"name", "top"}, {"file", "top.v"},
                       {"ports", Json::array({"pa", "py"})},
                       {"instances", Json::array({"i0"})}, {"cells", Json::array()}},
                      {{"id", "dleaf"}, {"name", "$paramod\\leaf\\W=s32'4"}, {"file", "leaf.v"},
                       {"ports", Json::array({"pdin", "py2"})},
                       {"instances", Json::array()}, {"cells", Json::array()}}})},
        {"ports", Json::array({{{"id", "pa"}, {"name", "a"}, {"direction", "input"}, {"width", 4}},
                               {{"id", "py"}, {"name", "y"}, {"direction", "output"}, {"width", 4}},
                               {{"id", "pdin"}, {"name", "din"}, {"direction", "input"}, {"width", 4}},
                               {{"id", "py2"}, {"name", "y"}, {"direction", "output"}, {"width", 4}}})},
        {"instances", Json::array({{{"id", "i0"}, {"name", "u_leaf"}, {"parent", "dtop"},
                                    {"module_ref", "$paramod\\leaf\\W=s32'4"},
                                    {"params", {{"W", "4"}}}}})},
        {"cells", Json::array()},
        {"nets", Json::array({{{"id", "na"}, {"name", "a"}, {"parent", "dtop"}, {"width", 4}},
                              {{"id", "ndin"}, {"name", "din"}, {"parent", "dleaf"}, {"width", 4}}})},
        {"connections", Json::array({{{"id", "pa_c"}, {"parent", "dtop"}, {"owner", "pa"}, {"pin", "a"},
                                      {"direction", "input"}, {"net_ids", Json::array({"na"})},
                                      {"bits", Json::array({0, 1, 2, 3})}, {"expr", "a"}},
                                     {{"id", "i0_c"}, {"parent", "dtop"}, {"owner", "i0"}, {"pin", "a"},
                                      {"direction", "input"}, {"net_ids", Json::array({"na"})},
                                      {"bits", Json::array({0, 1, 2, 3})}, {"expr", "a"}},
                                     {{"id", "pdin_c"}, {"parent", "dleaf"}, {"owner", "pdin"}, {"pin", "din"},
                                      {"direction", "input"}, {"net_ids", Json::array({"ndin"})},
                                      {"bits", Json::array({0, 1, 2, 3})}, {"expr", "din"}}})},
        {"usesites", Json::array()}};
}

Json Files() {
    return Json{{"top.v", "module top(input [3:0] a, output [3:0] y);\n  leaf #(.W(4)) u_leaf (.din(a), .y(y));\nendmodule\n"},
                {"leaf.v", "module leaf #(parameter W = 4) (input [3:0] din, output [3:0] y);\n  assign y = din;\nendmodule\n"}};
}

const Json* Field(const Json& editability, const std::string& name) {
    for (const auto& entry : editability)
        if (entry.value("field", std::string{}) == name) return &entry;
    return nullptr;
}

bool HasProblem(const Json& model, const std::string& code) {
    for (const auto& problem : model.value("problems", Json::array()))
        if (problem.value("code", std::string{}) == code) return true;
    return false;
}

}  // namespace

int main() {
    // ---- the panel shows a port with its module, range and connections ------
    {
        const Json model = PortPanelModel(Graph(), Files(), "pdin");
        Check(model.value("ok", false), "u7.1: the model is built for a known port");
        const Json& facts = model.at("facts");
        Check(facts.value("name", std::string{}) == "din", "u7.1: the name is reported");
        Check(facts.value("direction", std::string{}) == "input", "u7.1: the direction is reported");
        Check(facts.value("width", 0) == 4, "u7.1: the width is reported");
        Check(facts.value("signed_represented", true) == false,
              "u7.1: signedness is reported as NOT represented, because the IR does not carry it");
        Check(model.value("source_module", std::string{}) == "leaf",
              "u7.1: the elaboration name is mapped to the source module name, got '" +
                  model.value("source_module", std::string{}) + "'");
        Check(model.at("bindings").size() >= 1, "u7.1: the port's own connection is listed");
    }

    // ---- a field the planner would refuse is offered as not editable --------
    {
        // `din` is declared literally, so its width IS editable; the enclosed parameter case is
        // covered by the editability probe below.
        const Json model = PortPanelModel(Graph(), Files(), "pdin");
        const Json* width = Field(model.at("editability"), "width");
        Check(width != nullptr && width->value("allowed", false),
              "u7.1: a literal width is offered for editing");
        const Json* name = Field(model.at("editability"), "name");
        Check(name != nullptr && name->value("allowed", false), "u7.1: the name is offered");
        const Json* direction = Field(model.at("editability"), "direction");
        Check(direction != nullptr && direction->value("allowed", false),
              "u7.1: the direction is offered");
    }

    // ---- a parameterised width is refused with the parameter named ---------
    {
        Json graph = Graph();
        Json files = Files();
        files["leaf.v"] = "module leaf #(parameter W = 4) (input [W-1:0] din, output [W-1:0] y);\n  assign y = din;\nendmodule\n";
        const Json model = PortPanelModel(graph, files, "pdin");
        const Json* width = Field(model.at("editability"), "width");
        Check(width != nullptr && !width->value("allowed", true),
              "u7.1: a parameterised width is not offered");
        Check(width != nullptr && width->value("reason", std::string{}).find("parameter") != std::string::npos,
              "u7.1: the reason names the parameter, got '" +
                  (width ? width->value("reason", std::string{}) : std::string{"<missing>"}) + "'");
    }

    // ---- a connection that carries the wrong number of bits is reported ----
    {
        Json graph = Graph();
        // the port's own connection now carries two bits against a four bit declaration
        for (auto& connection : graph["connections"])
            if (connection.value("id", std::string{}) == "pdin_c")
                connection["bits"] = Json::array({0, 1});
        const Json model = PortPanelModel(graph, Files(), "pdin");
        Check(HasProblem(model, "WIDTH_MISMATCH"),
              "u7.1: a short connection shows up as a width mismatch");
    }

    // ---- the trace lists every object that shares the port's net ------------
    // "Trace the connection object" is a requirement, so the model has to answer it: from this pin,
    // which pins and ports are on the same wire? In this fixture the top port `a` and the instance
    // `u_leaf` share net `a` -- those two ends are what the trace must name.
    {
        const Json model = PortPanelModel(Graph(), Files(), "pa");
        const auto trace = model.value("trace", Json::array());
        Check(!trace.empty(), "u7.1: the model traces the port's nets");
        bool saw_net_name = false;
        bool saw_this_port = false;
        bool saw_instance = false;
        for (const auto& entry : trace) {
            if (entry.value("net", std::string{}) == "a") saw_net_name = true;
            for (const auto& endpoint : entry.value("endpoints", Json::array())) {
                if (endpoint.value("is_this_port", false) &&
                    endpoint.value("owner", std::string{}) == "a")
                    saw_this_port = true;
                if (endpoint.value("kind", std::string{}) == "instance" &&
                    endpoint.value("owner", std::string{}) == "u_leaf")
                    saw_instance = true;
            }
        }
        Check(saw_net_name, "u7.1: the trace names the net the port reaches");
        Check(saw_this_port, "u7.1: the trace includes the port itself");
        Check(saw_instance, "u7.1: the trace includes the instance end of the same wire");
        // A port whose net only reaches itself still answers, with one endpoint.
        const Json alone = PortPanelModel(Graph(), Files(), "pdin");
        const auto alone_trace = alone.value("trace", Json::array());
        Check(!alone_trace.empty() &&
                  alone_trace[0].value("net", std::string{}) == "din" &&
                  alone_trace[0].value("endpoints", Json::array()).size() == 1,
              "u7.1: a port alone on its net traces to one endpoint");
    }

    // ---- the declared RANGE is reported as the source spells it -------------
    // The requirement asks for the width RANGE, not only the number of bits. A resolved integer
    // cannot say "ascending" or "comes from a parameter", so the model carries the text too.
    {
        const Json model = PortPanelModel(Graph(), Files(), "pdin");
        Check(model.contains("declared_range"), "u7.1: the model reports the declared range");
        const Json range = model.value("declared_range", Json::object());
        Check(range.value("text", std::string{}) == "[3:0]",
              "u7.1: the range text is what the source says, got '" +
                  range.value("text", std::string{}) + "'");
        Check(!range.value("parameterised", true), "u7.1: a literal range is not parameterised");
        Check(!range.value("ascending", true) && range.value("msb", -1) == 3 &&
                  range.value("lsb", -1) == 0,
              "u7.1: the range carries msb/lsb and the direction");

        // an ascending declaration and a parameterised one, on the same port name
        Json ascending = Files();
        ascending["leaf.v"] = "module leaf (input [0:1] din);\nendmodule\n";
        const Json asc_model = PortPanelModel(Graph(), ascending, "pdin");
        Check(asc_model.value("declared_range", Json::object()).value("ascending", false),
              "u7.1: an ascending range is reported as ascending");
        Json parameterised = Files();
        parameterised["leaf.v"] =
            "module leaf #(parameter W = 2) (input [W-1:0] din);\nendmodule\n";
        const Json param_model = PortPanelModel(Graph(), parameterised, "pdin");
        const Json param_range = param_model.value("declared_range", Json::object());
        Check(param_range.value("parameterised", false),
              "u7.1: a parameterised range says so");
        Check(param_range.value("text", std::string{}).find("W") != std::string::npos,
              "u7.1: the parameterised text keeps the parameter, got '" +
                  param_range.value("text", std::string{}) + "'");
    }

    // ---- reconnect candidates carry the planner's own verdict ---------------
    {
        // `top` holds the instance and declares `a`, `y` and their nets. `a` and `y` are siblings of
        // the port; connecting to `y` (an output, same width) is legal, and to nothing else here.
        const Json model = PortPanelModel(Graph(), Files(), "pdin");
        const auto candidates = model.value("reconnect_candidates", Json::array());
        Check(!candidates.empty(), "u7.1: reconnect candidates are offered");
        bool saw_allowed = false;
        bool saw_refused_with_reason = false;
        for (const auto& candidate : candidates) {
            if (candidate.value("allowed", false)) saw_allowed = true;
            else if (!candidate.value("reason", std::string{}).empty()) saw_refused_with_reason = true;
        }
        Check(saw_allowed, "u7.1: at least one candidate is legal");
        // Narrow one candidate so a refusal must appear, with its reason. `y` exists here as a
        // parent port (the fixture has no net of that name), so that is what gets narrowed.
        Json graph = Graph();
        for (auto& port : graph["ports"])
            if (port.value("name", std::string{}) == "y") port["width"] = 2;
        const Json narrowed = PortPanelModel(graph, Files(), "pdin");
        bool refused = false;
        for (const auto& candidate : narrowed.value("reconnect_candidates", Json::array()))
            if (candidate.value("signal", std::string{}) == "y" && !candidate.value("allowed", true) &&
                candidate.value("reason", std::string{}).find("bit(s)") != std::string::npos)
                refused = true;
        Check(refused, "u7.1: a candidate of the wrong width is refused with its reason");
        (void)saw_refused_with_reason;
    }

    // ---- the panel's own decision: one kind per apply ---------------------
    // The dialog used to decide this in a run of `if`s, which made it the only untested part of the
    // feature. It is a pure function now and the order is asserted, because a bundled change could
    // not be attributed when the engine refuses it.
    {
        const Json model = PortPanelModel(Graph(), Files(), "pdin");
        Check(model.value("ok", false), "u7.1: the model is available for the choice");
        // nothing changed
        Check(PortPanelChoice(model, Json::object()).empty(),
              "u7.1: an untouched panel produces no edit");
        // the fields as the panel would hold them, unchanged
        const Json untouched = {{"name", "din"}, {"direction", "input"}, {"width", 4},
                                {"datatype", ""}, {"signed", false}, {"reconnect", ""}};
        Check(PortPanelChoice(model, untouched).empty(),
              "u7.1: a panel holding the same values produces no edit");
        // a rename wins over a direction change
        Json both = untouched;
        both["name"] = "data_in";
        both["direction"] = "output";
        const Json rename = PortPanelChoice(model, both);
        Check(rename.value("kind", std::string{}) == "port_rename",
              "u7.1: a rename outranks a direction change, got '" +
                  rename.value("kind", std::string{}) + "'");
        Check(rename.value("new_name", std::string{}) == "data_in", "u7.1: the new name travels");
        // a reconnect outranks everything
        Json with_reconnect = both;
        with_reconnect["reconnect"] = "y";
        Check(PortPanelChoice(model, with_reconnect).value("kind", std::string{}) == "port_reconnect",
              "u7.1: a reconnect outranks the rest");
        // direction alone
        Json direction_only = untouched;
        direction_only["direction"] = "output";
        Check(PortPanelChoice(model, direction_only).value("kind", std::string{}) == "port_direction",
              "u7.1: a direction change alone is its own kind");
        // width alone
        Json width_only = untouched;
        width_only["width"] = 16;
        Check(PortPanelChoice(model, width_only).value("kind", std::string{}) == "port_width",
              "u7.1: a width change alone is its own kind");
        // signedness alone
        Json signed_only = untouched;
        signed_only["signed"] = true;
        Check(PortPanelChoice(model, signed_only).value("kind", std::string{}) == "port_signed",
              "u7.1: a signedness change alone is its own kind");
        // datatype alone
        Json datatype_only = untouched;
        datatype_only["datatype"] = "reg";
        Check(PortPanelChoice(model, datatype_only).value("kind", std::string{}) == "port_datatype",
              "u7.1: a net type change alone is its own kind");
    }

    // ---- an unknown port is refused, not guessed --------------------------
    {
        const Json model = PortPanelModel(Graph(), Files(), "nosuch");
        Check(!model.value("ok", true), "u7.1: an unknown port is refused");
        Check(HasProblem(model, "PORT_NOT_FOUND"), "u7.1: and the problem says so");
    }

    // ---- a port with no declaration in the sources offers no editing ------
    {
        Json files = Files();
        files.erase("leaf.v");
        const Json model = PortPanelModel(Graph(), files, "pdin");
        for (const auto& field : model.at("editability"))
            Check(!field.value("allowed", true),
                  "u7.1: '" + field.value("field", std::string{}) +
                      "' is not offered when the source is missing");
    }

    return u2_test::Summary("port_panel_test");
}

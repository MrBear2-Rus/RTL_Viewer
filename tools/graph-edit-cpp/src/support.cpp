#include "graph_edit/support.h"

namespace sigflow::graph_edit {
namespace {
using Json = nlohmann::json;

Json Entry(const char* state, const char* domain, const char* note) {
    return {{"state", state}, {"domain", domain}, {"note", note}};
}
}  // namespace

Json SupportMatrix() {
    Json matrix = Json::object();
    // Order matters only for readability; consumers must treat the table as a map.
    matrix["connect"] = Entry("editable", "same-definition input pin",
                              "replaces an existing connection by default");
    matrix["disconnect"] = Entry("editable", "same-definition input pin",
                                 "leaves the pin dangling, never bypasses");
    matrix["delete_instance"] = Entry("editable", "instance in one definition",
                                      "connections become dangling, never auto-bypassed");
    matrix["add_instance"] = Entry("editable", "existing definition, unique name",
                                   "ports start unconnected");
    matrix["add_module"] = Entry("editable", "new definition in a file",
                                 "empty body, ports added afterwards");
    // U5.10: a paste is an edit like any other, so it is declared here and goes
    // through the same transaction path instead of a second write path.
    // U5.4: tying a consuming pin to a constant is an edit, and it references the
    // synthetic 1'b0/1'b1 net instead of inventing a driver.
    // U5.6: a sequential pin has its own intent, because a plain connect cannot say
    // which clock domain the edit lands in.
    // U5.3: binding a signal to a module port is its own edit, because it changes the
    // definition's interface rather than one instance's wiring.
    // U5.12: a paste from another project brings its dependency closure, so it is a
    // draft operation of its own rather than a loop of add_module/add_instance calls.
    matrix["cross_paste"] = Entry(
        "editable", "selection in another project, pasted into this one",
        "identical definitions are reused, conflicting ones renamed, a missing "
        "dependency refuses the whole paste");

    matrix["bind_port"] = Entry(
        "editable", "port of a definition and a signal inside it",
        "creates the net only when it does not exist; an inout port is refused");

    matrix["set_sequential_pin"] = Entry(
        "editable", "D/EN/RST/CLK pin of a sequential cell",
        "a general connect into the same pin is refused");

    matrix["set_constant"] = Entry(
        "editable", "consuming pin of an instance or cell",
        "binds the pin to the synthetic constant net; a driving pin is refused");

    matrix["paste_selection"] = Entry(
        "editable", "selection of instances in one definition",
        "new identities, one shared internal net, boundary pins stay unconnected");
    matrix["delete_module"] = Entry("editable", "unreferenced definition",
                                    "refused while instantiated");
    matrix["add_port"] = Entry("editable", "module definition",
                               "existing instances are reported as incompatible");
    matrix["delete_port"] = Entry("editable", "module definition",
                                  "instance bindings are removed and reported");
    matrix["set_port"] = Entry("editable", "module definition",
                               "width/direction change reports incompatible instances");
    matrix["set_param"] = Entry("editable", "instance parameter",
                                "parameter specialisation is re-elaborated");
    matrix["replace_operator"] = Entry("editable", "leaf operator with one source",
                                       "refused when provenance is ambiguous or missing");
    matrix["rewire_use_site"] = Entry("editable", "one operand occurrence",
                                      "refused when the operand occurrence is ambiguous");
    matrix["split_definition"] = Entry(
        "editable", "leaf definition + one instance",
        "clone/rename a leaf module and retarget one instance; never silently changes the shared definition");
    matrix["split_shared_branch"] = Entry("editable", "one merged branch",
                                          "only the selected branch changes");
    matrix["move_layout"] = Entry("layout_only", "layout only",
                                  "layout is stored separately and never changes semantics; it is not an IR operation");
    matrix["techmap_cell"] = Entry("view_only", "technology mapped cell",
                                   "outside the declared edit range");
    matrix["memory_cell"] = Entry("view_only", "memory cell",
                                  "outside the declared edit range");
    matrix["flatten"] = Entry("refused", "global flatten",
                              "hierarchy is a product requirement of the single graph");
    matrix["macro_body"] = Entry("refused", "text inside a macro/ifdef branch",
                                 "source position cannot be resolved reliably");
    matrix["generate_body"] = Entry("refused", "generate branch body",
                                    "source position cannot be resolved reliably");
    return matrix;
}

Json StrategyOrder() {
    return Json::array({"local_patch", "region_regenerate", "module_regenerate"});
}

Json VerifyStatuses() {
    // The seven statuses of the U8.1 contract, worst-to-best.  `Sampled` was added with the
    // contract: a bounded exploration that found no counterexample is evidence, and it used
    // to have nowhere to go but "Unknown", which read as a failed proof.
    return Json::array({"Error", "Unsupported", "Timeout", "Unknown", "Sampled",
                        "Refuted", "Proved"});
}

Json SupportResponse() {
    return {{"ok", true}, {"matrix", SupportMatrix()},
            {"strategies", StrategyOrder()}, {"statuses", VerifyStatuses()}};
}

}  // namespace sigflow::graph_edit

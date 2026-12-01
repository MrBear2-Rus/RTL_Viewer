// The Port Inspector panel: right-click a port in the canvas, read everything the engine knows
// about it, and change its name, direction or width from one place.
//
// The panel is deliberately thin. Everything it shows comes from `u2::PortPanelModel` (facts,
// connections, problems and which fields may be edited, each with the planner's own reason), and
// every change goes through the same transaction the command line uses:
//
//     BuildCandidate -> VerifyWriteback -> Commit -> Reload
//
// so a field the engine would refuse is disabled here with the reason the engine gave, and a
// refusal during the transaction is displayed instead of being swallowed.
#include <memory>
#include <chrono>
#include <string>
#include <vector>

#include <wx/checkbox.h>
#include <wx/dialog.h>
#include <wx/spinctrl.h>
#include <wx/stattext.h>

#include "graph_edit/u2_port_edit.h"
#include "graph_edit/u2_port_panel.h"
#include "sg_editor.h"

namespace {

// The project's source texts, keyed the way the graph names them (paths relative to the
// configuration file), which is exactly what the write-back units expect.
sgjson LoadProjectFiles(const std::string& projectPath) {
    sgjson files = sgjson::object();
    const std::string text = SgReadFile(sgfs::path(projectPath));
    if (text.empty()) return files;
    const sgjson config = sgjson::parse(text, nullptr, false);
    if (config.is_discarded() || !config.is_object()) return files;
    const sgfs::path root = sgfs::path(projectPath).parent_path();
    for (const auto& item : config.value("files", sgjson::array())) {
        if (!item.is_string()) continue;
        const std::string relative = item.get<std::string>();
        bool ok = false;
        const std::string source = SgReadFile(root / sgfs::path(relative), &ok);
        if (ok) files[relative] = source;
    }
    return files;
}

const sgjson* EditableField(const sgjson& editability, const std::string& name) {
    for (const auto& entry : editability)
        if (entry.value("field", std::string{}) == name) return &entry;
    return nullptr;
}

std::string FieldReason(const sgjson& editability, const std::string& name) {
    const sgjson* entry = EditableField(editability, name);
    if (entry == nullptr) return "the field is not described";
    if (entry->value("allowed", false)) return {};
    return entry->value("reason", std::string{"not editable"});
}

bool FieldAllowed(const sgjson& editability, const std::string& name) {
    const sgjson* entry = EditableField(editability, name);
    return entry != nullptr && entry->value("allowed", false);
}

}  // namespace

// The dialog lives here, not in a header: nothing else needs to know its shape.
class SgPortInspectorDialog : public wxDialog {
  public:
    SgPortInspectorDialog(wxWindow* parent, SgView* view, const std::string& portId,
                          sgjson model);

  private:
    void OnApply(wxCommandEvent&);
    void OnRevert(wxCommandEvent&);

  public:
    // What the controls hold, for the offscreen self-test. A test hook, not a feature: it lets the
    // one part of the panel nobody could check (model -> control) be checked without a person.
    sgjson SelftestReport() const;

    SgView* view_ = nullptr;
    std::string port_id_;
    sgjson model_;
    wxTextCtrl* name_ = nullptr;
    wxChoice* direction_ = nullptr;
    wxSpinCtrl* width_ = nullptr;
    wxChoice* reconnect_ = nullptr;
    wxCheckBox* signed_ = nullptr;
    wxTextCtrl* checks_ = nullptr;
    wxTextCtrl* connections_ = nullptr;
    wxTextCtrl* range_ = nullptr;
    wxChoice* datatype_ = nullptr;
    std::vector<std::string> datatype_words_;
    std::vector<std::string> reconnect_signals_;
    wxStaticText* status_ = nullptr;
};

SgPortInspectorDialog::SgPortInspectorDialog(wxWindow* parent, SgView* view,
                                            const std::string& portId, sgjson model)
    : wxDialog(parent, wxID_ANY, SgFromUtf8("Port properties"), wxDefaultPosition,
               wxSize(620, 640), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
      view_(view),
      port_id_(portId),
      model_(std::move(model)) {
    const sgjson& facts = model_["facts"];
    const sgjson& editability = model_["editability"];
    auto* root = new wxBoxSizer(wxVERTICAL);

    const std::string module = model_.value("source_module", std::string{});
    auto* title = new wxStaticText(this, wxID_ANY,
                                   SgFromUtf8(module + "." + facts.value("name", std::string{})));
    wxFont titleFont = title->GetFont();
    titleFont.SetPointSize(titleFont.GetPointSize() + 3);
    titleFont.SetWeight(wxFONTWEIGHT_BOLD);
    title->SetFont(titleFont);
    root->Add(title, 0, wxALL, 10);

    // ---- what the port is ---------------------------------------------------
    auto* grid = new wxFlexGridSizer(2, 6, 10);
    auto row = [&](const std::string& label, const std::string& value) {
        grid->Add(new wxStaticText(this, wxID_ANY, SgFromUtf8(label)), 0, wxALIGN_CENTRE_VERTICAL);
        grid->Add(new wxStaticText(this, wxID_ANY, SgFromUtf8(value)), 0, wxEXPAND);
    };
    row("Direction", facts.value("direction", std::string{}));
    row("Width", std::to_string(facts.value("width", 0)) + " bit(s)");
    row("Range",
        "[" + std::to_string(facts.value("msb", 0)) + ":" + std::to_string(facts.value("lsb", 0)) +
            "]" + (facts.value("ascending", false) ? " ascending" : ""));
    row("Signed", facts.value("signed_represented", false)
                      ? (facts.value("signed", false) ? "yes" : "no")
                      : "not represented in the IR (no field exists)");
    row("Datatype", facts.value("datatype_represented", false)
                        ? facts.value("datatype", std::string{})
                        : "not represented in the IR (derived: " +
                              facts.value("datatype", std::string{"unknown"}) + ")");
    row("Module", facts.value("module_name", std::string{}) + "  (source: " +
                      model_.value("source_module", std::string{}) + ")");
    row("Declaration",
        facts.value("declaration_located", false)
            ? ("line " + std::to_string(facts.value("declaration_line", 0)) + " of " +
               facts.value("file", std::string{}))
            : "not found in the loaded sources");
    std::string instances;
    for (const auto& instance : facts.value("instance_names", sgjson::array())) {
        if (!instances.empty()) instances += ", ";
        instances += instance.get<std::string>();
    }
    row("Instances", instances.empty() ? "(none bind this port)" : instances);
    root->Add(grid, 0, wxALL | wxEXPAND, 10);

    // ---- what it is connected to -------------------------------------------
    root->Add(new wxStaticText(this, wxID_ANY, SgFromUtf8("Connections")), 0, wxLEFT | wxTOP, 10);
    connections_ = new wxTextCtrl(this, wxID_ANY, "", wxDefaultPosition, wxSize(-1, 150),
                                  wxTE_MULTILINE | wxTE_READONLY | wxTE_RICH2);
    auto* connections = connections_;
    std::string connectionText;
    for (const auto& binding : model_.value("bindings", sgjson::array())) {
        const std::string expression = binding.value("expression", std::string{});
        connectionText += binding.value("kind", std::string{}) + " " +
                          binding.value("owner", std::string{}) + "." +
                          binding.value("pin", std::string{}) + "  " +
                          binding.value("direction", std::string{}) + "  expr=" +
                          (expression.empty() ? std::string{"-"} : expression) + "  width " +
                          std::to_string(binding.value("actual_width", 0)) + "/" +
                          std::to_string(binding.value("declared_width", 0)) +
                          (binding.value("width_matches", false) ? "" : "  MISMATCH");
        const auto nets = binding.value("nets", sgjson::array());
        connectionText += "  nets:";
        for (const auto& net : nets) connectionText += " " + net.get<std::string>();
        const auto drivers = binding.value("drivers", sgjson::array());
        if (!drivers.empty()) {
            connectionText += "  driven by:";
            for (const auto& driver : drivers) connectionText += " " + driver.get<std::string>();
        }
        connectionText += "\n";
    }
    // ---- trace: who else is on this wire -------------------------------------
    // The bindings above say what the port is bound to from the outside; the trace says what shares
    // its net from the inside. Together they answer "trace the connection object".
    for (const auto& entry : model_.value("trace", sgjson::array())) {
        const std::string net = entry.value("net", std::string{});
        const int width = entry.value("width", 0);
        connectionText += "\ntrace net '" + net + "' (" + std::to_string(width) + " bit): ";
        bool first = true;
        for (const auto& endpoint : entry.value("endpoints", sgjson::array())) {
            if (!first) connectionText += ", ";
            first = false;
            const std::string kind = endpoint.value("kind", std::string{});
            const std::string owner = endpoint.value("owner", std::string{});
            const std::string pin = endpoint.value("pin", std::string{});
            const std::string direction = endpoint.value("direction", std::string{});
            const bool here = endpoint.value("is_this_port", false);
            connectionText += (here ? "[this] " : "") + kind + " " + owner;
            if (!pin.empty() && pin != owner) connectionText += "." + pin;
            if (!direction.empty()) connectionText += "(" + direction + ")";
        }
        if (first) connectionText += "(nothing else)";
    }
    connections->SetValue(SgFromUtf8(connectionText.empty() ? "(nothing binds this port)" : connectionText));
    root->Add(connections, 0, wxEXPAND | wxLEFT | wxRIGHT, 10);

    // ---- what is wrong with it --------------------------------------------
    root->Add(new wxStaticText(this, wxID_ANY, SgFromUtf8("Checks")), 0, wxLEFT | wxTOP, 10);
    auto* problems = new wxTextCtrl(this, wxID_ANY, "", wxDefaultPosition, wxSize(-1, 110),
                                    wxTE_MULTILINE | wxTE_READONLY | wxTE_RICH2);
    checks_ = problems;
    std::string problemText;
    for (const auto& problem : model_.value("problems", sgjson::array()))
        problemText += problem.value("severity", std::string{"error"}) + ": " +
                       problem.value("code", std::string{}) + "  " +
                       problem.value("message", std::string{}) + "\n";
    problems->SetValue(SgFromUtf8(problemText.empty() ? "(no findings)" : problemText));
    root->Add(problems, 0, wxEXPAND | wxLEFT | wxRIGHT, 10);

    // ---- the three editable fields ----------------------------------------
    root->Add(new wxStaticText(this, wxID_ANY, SgFromUtf8("Edit")), 0, wxLEFT | wxTOP, 10);
    auto* edit = new wxFlexGridSizer(2, 8, 10);
    auto fieldRow = [&](const wxString& label, wxWindow* control, const std::string& field) {
        edit->Add(new wxStaticText(this, wxID_ANY, label), 0, wxALIGN_CENTRE_VERTICAL);
        auto* column = new wxBoxSizer(wxVERTICAL);
        const bool allowed = FieldAllowed(editability, field);
        control->Enable(allowed);
        column->Add(control, 0, wxEXPAND);
        if (!allowed) {
            // The reason comes from the planner that would refuse it, so the panel cannot offer
            // something the engine will reject two steps later.
            auto* why = new wxStaticText(this, wxID_ANY, SgFromUtf8(FieldReason(editability, field)));
            why->SetForegroundColour(wxColour(0x9A, 0x34, 0x12));
            column->Add(why, 0, wxEXPAND);
        }
        edit->Add(column, 1, wxEXPAND);
    };
    name_ = new wxTextCtrl(this, wxID_ANY, SgFromUtf8(facts.value("name", std::string{})));
    fieldRow("Name", name_, "name");
    direction_ = new wxChoice(this, wxID_ANY);
    direction_->Append("input");
    direction_->Append("output");
    direction_->Append("inout");
    direction_->SetSelection(facts.value("direction", std::string{}) == "output"   ? 1
                             : facts.value("direction", std::string{}) == "inout" ? 2
                                                                                  : 0);
    fieldRow("Direction", direction_, "direction");
    width_ = new wxSpinCtrl(this, wxID_ANY, "", wxDefaultPosition, wxSize(120, -1),
                            wxSP_ARROW_KEYS, 1, 65536, facts.value("width", 1));
    fieldRow("Width", width_, "width");

    // The width RANGE as the source spells it (`[7:0]`, `[0:7]`, `[W-1:0]`). Read-only: a range is
    // edited through the width, and a parameterised one cannot be edited here at all.
    {
        const sgjson range = model_.value("declared_range", sgjson::object());
        const std::string text = range.value("text", std::string{});
        const bool parameterised = range.value("parameterised", false);
        const bool ascending = range.value("ascending", false);
        std::string shown = text.empty() ? "(single bit)" : text;
        if (ascending && !text.empty()) shown += "  (ascending)";
        if (parameterised) shown += "  (from a parameter)";
        range_ = new wxTextCtrl(this, wxID_ANY, SgFromUtf8(shown), wxDefaultPosition,
                                wxSize(-1, -1), wxTE_READONLY);
        fieldRow("Range", range_, "");
    }

    // Reconnect: the candidates are exactly the signals the planner would accept, and each entry
    // shows the planner's sentence when it would refuse. No second opinion is coded here.
    // Signedness is a source keyword the IR does not carry, so the label says where the value
    // comes from and the checkbox can be disabled with the parser's own reason.
    signed_ = new wxCheckBox(this, wxID_ANY, "Declared signed (source keyword)");
    signed_->SetValue(model_.value("declared_signed", false));
    fieldRow("Signed", signed_, "signed");

    // Net type: the words this build can write, with the declaration's own value preselected.
    datatype_ = new wxChoice(this, wxID_ANY);
    datatype_words_ = {"", "wire", "reg"};
    datatype_->Append("(as written)");
    datatype_->Append("wire");
    datatype_->Append("reg");
    {
        const std::string declared = model_.value("declared_net_type", std::string{});
        datatype_->SetSelection(declared == "wire" ? 1 : declared == "reg" ? 2 : 0);
    }
    fieldRow("Datatype", datatype_, "datatype");

    reconnect_ = new wxChoice(this, wxID_ANY);
    reconnect_signals_.clear();
    const wxString kNoReconnect = "\u2014 (keep as is) \u2014";
    reconnect_->Append(kNoReconnect);
    reconnect_signals_.push_back(std::string{});
    for (const auto& candidate : model_.value("reconnect_candidates", sgjson::array())) {
        const std::string name = candidate.value("signal", std::string{});
        const bool allowed = candidate.value("allowed", false);
        std::string label = name;
        if (!allowed) label += "  \u2014 unavailable: " + candidate.value("reason", std::string{});
        reconnect_->Append(SgFromUtf8(label));
        reconnect_signals_.push_back(allowed ? name : std::string{});
    }
    reconnect_->SetSelection(0);
    {
        auto* column = new wxBoxSizer(wxVERTICAL);
        column->Add(reconnect_, 0, wxEXPAND);
        edit->Add(new wxStaticText(this, wxID_ANY, "Reconnect to"), 0, wxALIGN_CENTRE_VERTICAL);
        edit->Add(column, 1, wxEXPAND);
    }
    root->Add(edit, 1, wxEXPAND | wxALL, 10);

    status_ = new wxStaticText(this, wxID_ANY, "");
    root->Add(status_, 0, wxEXPAND | wxLEFT | wxRIGHT, 10);

    auto* buttons = new wxBoxSizer(wxHORIZONTAL);
    auto* apply = new wxButton(this, wxID_ANY, "Apply");
    auto* revert = new wxButton(this, wxID_ANY, "Revert last commit");
    auto* close = new wxButton(this, wxID_CANCEL, "Close");
    apply->Bind(wxEVT_BUTTON, &SgPortInspectorDialog::OnApply, this);
    revert->Bind(wxEVT_BUTTON, &SgPortInspectorDialog::OnRevert, this);
    buttons->Add(apply, 0, wxRIGHT, 8);
    buttons->Add(revert, 0, wxRIGHT, 8);
    buttons->Add(close, 0);
    root->Add(buttons, 0, wxALL | wxALIGN_RIGHT, 10);

    SetSizer(root);
    CentreOnParent();
}

sgjson SgPortInspectorDialog::SelftestReport() const {
    sgjson enable = sgjson::object();
    enable["name"] = name_ != nullptr && name_->IsEnabled();
    enable["direction"] = direction_ != nullptr && direction_->IsEnabled();
    enable["width"] = width_ != nullptr && width_->IsEnabled();
    enable["signed"] = signed_ != nullptr && signed_->IsEnabled();
    enable["datatype"] = datatype_ != nullptr && datatype_->IsEnabled();
    return {{"name", name_ != nullptr ? SgToUtf8(name_->GetValue()) : std::string{}},
            {"width", width_ != nullptr ? width_->GetValue() : 0},
            {"direction", direction_ != nullptr ? SgToUtf8(direction_->GetStringSelection()) : std::string{}},
            {"signed_checked", signed_ != nullptr && signed_->GetValue()},
            {"datatype_selection", datatype_ != nullptr ? datatype_->GetSelection() : -1},
            {"reconnect_choices", reconnect_ != nullptr ? reconnect_->GetCount() : 0},
            {"range", range_ != nullptr ? SgToUtf8(range_->GetValue()) : std::string{}},
            {"connections", connections_ != nullptr ? SgToUtf8(connections_->GetValue()) : std::string{}},
            {"enabled", enable},
            {"checks", checks_ != nullptr ? SgToUtf8(checks_->GetValue()) : std::string{}},
            {"title", SgToUtf8(GetTitle())}};
}

void SgPortInspectorDialog::OnRevert(wxCommandEvent&) {
    const auto step = view_->RevertLastCommit();
    if (!step.ok) {
        status_->SetLabel(SgFromUtf8(step.message));
        status_->SetForegroundColour(wxColour(0x9A, 0x34, 0x12));
        return;
    }
    status_->SetLabel(SgFromUtf8("Reverted: " + step.message));
    status_->SetForegroundColour(wxColour(0x15, 0x6B, 0x2E));
    // The port this dialog was opened on may be back to its old name: rebuild and show that.
    model_ = std::move(step.model);
    if (model_.contains("facts")) {
        name_->SetValue(SgFromUtf8(model_["facts"].value("name", std::string{})));
        width_->SetValue(model_["facts"].value("width", 1));
        signed_->SetValue(model_.value("declared_signed", false));
        const std::string declared = model_.value("declared_net_type", std::string{});
        datatype_->SetSelection(declared == "wire" ? 1 : declared == "reg" ? 2 : 0);
        reconnect_->SetSelection(0);
    }
}

void SgPortInspectorDialog::OnApply(wxCommandEvent&) {
    // The decision lives in PortPanelChoice (tested by port_panel_test); this method only reads the
    // controls and reports the outcome. Keeping it that way is what stops the panel's own logic from
    // being the one part of the feature nobody can test.
    sgjson state = {{"name", SgToUtf8(name_->GetValue())},
                    {"direction", SgToUtf8(direction_->GetStringSelection())},
                    {"width", width_->GetValue()},
                    {"datatype", datatype_->GetSelection() > 0
                                     ? datatype_words_[static_cast<std::size_t>(datatype_->GetSelection())]
                                     : model_.value("declared_net_type", std::string{})},
                    {"signed", signed_->GetValue()},
                    {"reconnect", std::string{}},
                    {"instance", model_.value("reconnect_instance", std::string{})}};
    const int reconnect_index = reconnect_->GetSelection();
    if (reconnect_index > 0 && static_cast<std::size_t>(reconnect_index) < reconnect_signals_.size())
        state["reconnect"] = reconnect_signals_[static_cast<std::size_t>(reconnect_index)];

    const sgjson options = sigflow::graph_edit::u2::PortPanelChoice(model_, state);
    if (options.empty()) {
        status_->SetLabel(SgFromUtf8("Nothing to apply."));
        return;
    }
    const auto step = view_->ApplyPortEdit(port_id_, options);
    if (!step.ok) {
        // The refusal is the interesting part: it names the object and the reason.
        status_->SetLabel(SgFromUtf8(step.message));
        status_->SetForegroundColour(wxColour(0x9A, 0x34, 0x12));
        return;
    }
    status_->SetLabel(SgFromUtf8("Applied: " + step.message));
    status_->SetForegroundColour(wxColour(0x15, 0x6B, 0x2E));
    model_ = std::move(step.model);
    if (model_.contains("facts")) {
        name_->SetValue(SgFromUtf8(model_["facts"].value("name", std::string{})));
        width_->SetValue(model_["facts"].value("width", 1));
        reconnect_->SetSelection(0);
        signed_->SetValue(model_.value("declared_signed", false));
        const std::string declared = model_.value("declared_net_type", std::string{});
        datatype_->SetSelection(declared == "wire" ? 1 : declared == "reg" ? 2 : 0);
    }
}

// Offscreen self-test for the panel: build the model from the real engine, construct the dialog
// without showing it, and compare what the controls hold with what the model said. This is the
// part of the feature that had no test at all -- the model was covered, the controls were "a person
// will look at it".
bool RunPortPanelSelfTest(const std::string& projectPath, const std::string& module,
                          const std::string& port, std::string* report) {
    auto fail = [report](const std::string& why) {
        if (report != nullptr) *report = "FAIL " + why;
        return false;
    };

    sigflow::graph_edit::GraphEditEngine engine;
    sigflow::graph_edit::SessionRequest request;
    request.project_config_path = projectPath;
    // A unique work directory per run: two self-tests back to back on the same directory race
    // with each other's teardown, and the loser sees "Permission denied" instead of a verdict.
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    request.work_directory = projectPath + ".panel-selftest-" + std::to_string(stamp);
    std::error_code ignored;
    sgfs::remove_all(sgfs::path(request.work_directory), ignored);
    const auto created = engine.CreateSession(request);
    if (!created.ok) return fail("CreateSession: " + created.error.message);
    const auto handle = created.payload.get<sigflow::graph_edit::SessionHandle>();
    const auto opened = engine.Open(handle);
    if (!opened.ok) return fail("Open: " + opened.error.message);

    const auto state = engine.State(handle, /*include_projection=*/true);
    if (!state.ok || !state.payload.contains("graph")) return fail("State returned no graph");
    const sgjson& graph = state.payload.at("graph");
    const sgjson files = LoadProjectFiles(projectPath);

    // Resolve the port id the way the canvas would: by definition name and port name.
    std::string port_id;
    for (const auto& definition : graph.value("defs", sgjson::array())) {
        if (!definition.is_object()) continue;
        const std::string def_name = definition.value("name", std::string{});
        if (def_name != module &&
            sigflow::graph_edit::u2::SourceModuleName(def_name) != module)
            continue;
        for (const auto& id : definition.value("ports", sgjson::array())) {
            if (!id.is_string()) continue;
            for (const auto& entry : graph.value("ports", sgjson::array())) {
                if (!entry.is_object() || entry.value("id", std::string{}) != id.get<std::string>())
                    continue;
                if (entry.value("name", std::string{}) == port) port_id = id.get<std::string>();
            }
        }
    }
    if (port_id.empty()) return fail("the graph has no port " + module + "." + port);

    const sgjson model = sigflow::graph_edit::u2::PortPanelModel(graph, files, port_id);
    if (!model.value("ok", false)) return fail("the panel model is not ok for " + port_id);

    SgPortInspectorDialog dialog(nullptr, nullptr, port_id, model);
    const sgjson shown = dialog.SelftestReport();
    engine.CloseSession(handle);

    const sgjson& facts = model.at("facts");
    std::string problems;
    auto check = [&problems](bool condition, const std::string& label) {
        if (condition) return;
        if (!problems.empty()) problems += "; ";
        problems += label;
    };
    check(shown.value("name", std::string{}) == facts.value("name", std::string{}),
          "the name field does not show the port name");
    check(shown.value("width", 0) == facts.value("width", 0),
          "the width field does not show the port width");
    check(shown.value("direction", std::string{}) == facts.value("direction", std::string{}),
          "the direction field does not show the port direction");
    check(shown.value("signed_checked", !model.value("declared_signed", false)) ==
              model.value("declared_signed", false),
          "the signed checkbox does not show the declaration");
    // The range row must say what the declaration says, including the two things a resolved width
    // cannot: that it is ascending, and that it comes from a parameter.
    {
        const sgjson range = model.value("declared_range", sgjson::object());
        const std::string text = range.value("text", std::string{});
        std::string expected = text.empty() ? "(single bit)" : text;
        if (range.value("ascending", false) && !text.empty()) expected += "  (ascending)";
        if (range.value("parameterised", false)) expected += "  (from a parameter)";
        check(shown.value("range", std::string{}) == expected,
              "the range row says '" + shown.value("range", std::string{}) + "', expected '" +
                  expected + "'");
    }
    // The Connections box must carry the trace for every net the port reaches: a port with a sibling
    // on its wire is the case the requirement cares about, and it must be visible, not just present
    // in the model.
    {
        const std::string text = shown.value("connections", std::string{});
        for (const auto& entry : model.value("trace", sgjson::array())) {
            const std::string net = entry.value("net", std::string{});
            check(text.find("trace net '" + net + "'") != std::string::npos,
                  "the connections box does not trace net '" + net + "'");
            for (const auto& endpoint : entry.value("endpoints", sgjson::array())) {
                if (endpoint.value("is_this_port", false)) continue;
                const std::string owner = endpoint.value("owner", std::string{});
                check(text.find(owner) != std::string::npos,
                      "the trace does not mention '" + owner + "' on net '" + net + "'");
            }
        }
    }
    const std::string net_type = model.value("declared_net_type", std::string{});
    check(shown.value("datatype_selection", -1) == (net_type == "wire" ? 1 : net_type == "reg" ? 2 : 0),
          "the datatype choice does not show the declaration");
    check(shown.value("reconnect_choices", 0) ==
              static_cast<int>(model.value("reconnect_candidates", sgjson::array()).size()) + 1,
          "the reconnect list does not carry one entry per candidate");
    for (const auto& field : model.at("editability")) {
        const std::string name = field.value("field", std::string{});
        if (name.empty()) continue;
        const bool allowed = field.value("allowed", false);
        const bool enabled = shown.at("enabled").value(name, !allowed);
        check(allowed == enabled, "the '" + name + "' control is not in the state the planner allows");
    }
    const bool has_problems = !model.value("problems", sgjson::array()).empty();
    const std::string checks_text = shown.value("checks", std::string{});
    check(has_problems == (checks_text.find("(no findings)") == std::string::npos),
          "the checks box does not agree with the model's findings");
    if (shown.value("title", std::string{}).empty()) problems += "; the dialog has no title";

    if (report != nullptr) {
        if (problems.empty()) {
            // The trace goes into the report: a reader should be able to see the wire's endpoints,
            // not only be told that they agree with the model.
            std::string trace_text;
            for (const auto& entry : model.value("trace", sgjson::array())) {
                if (!trace_text.empty()) trace_text += " | ";
                trace_text += entry.value("net", std::string{}) + ":";
                for (const auto& endpoint : entry.value("endpoints", sgjson::array()))
                    trace_text += " " + endpoint.value("owner", std::string{});
            }
            *report = "OK " + module + "." + port + " name=" + shown.value("name", std::string{}) +
                      " width=" + std::to_string(shown.value("width", 0)) + " direction=" +
                      shown.value("direction", std::string{}) + " range='" +
                      shown.value("range", std::string{}) + "' trace=[" + trace_text +
                      "] checks='" + checks_text + "'";
        } else {
            *report = "FAIL " + problems;
        }
    }
    return problems.empty();
}

void SgView::ShowPortInspector(const std::string& portId) {
    const sgjson* graph = nullptr;
    sgjson session_graph;
    if (graphEngine_ && !graphSession_.id.empty()) {
        const auto state = graphEngine_->State(graphSession_, /*include_projection=*/true);
        if (state.ok && state.payload.contains("graph")) session_graph = state.payload.at("graph");
    }
    if (!session_graph.is_null() && session_graph.is_object())
        graph = &session_graph;
    else if (state_.contains("graph") && state_["graph"].is_object())
        graph = &state_["graph"];
    if (graph == nullptr) return;
    inspectorPort_ = portId;
    const sgjson files = LoadProjectFiles(projectPath_);
    sgjson model = sigflow::graph_edit::u2::PortPanelModel(*graph, files, portId);
    if (!model.value("ok", false)) {
        std::string why = "the port cannot be inspected";
        for (const auto& problem : model.value("problems", sgjson::array()))
            why += "\n  " + problem.value("message", std::string{});
        wxMessageBox(SgFromUtf8(why), SgFromUtf8("Port properties"), wxOK | wxICON_WARNING, this);
        return;
    }
    SgPortInspectorDialog dialog(this, this, portId, std::move(model));
    dialog.ShowModal();
}

SgView::PortEditOutcome SgView::RevertLastCommit() {
    PortEditOutcome outcome;
    if (!graphEngine_ || graphSession_.id.empty()) {
        outcome.message = "this view has no editing session";
        return outcome;
    }
    const auto reverted = graphEngine_->RevertLastCommit(graphSession_);
    if (!reverted.ok) {
        outcome.message = reverted.error.message;
        return outcome;
    }
    const auto reloaded = graphEngine_->Reload(graphSession_);
    if (!reloaded.ok) {
        outcome.message = "the sources were restored but the view could not reload: " +
                          reloaded.error.message;
        return outcome;
    }
    RefreshAll();
    const auto after = graphEngine_->State(graphSession_, /*include_projection=*/true);
    const sgjson& graph = after.ok && after.payload.contains("graph") ? after.payload.at("graph")
                                                                     : state_["graph"];
    const sgjson files = LoadProjectFiles(projectPath_);
    // The view knows which port its last inspection was about; after a revert that id may no
    // longer resolve, and the model says so instead of pretending the port is gone from the design.
    outcome.model = sigflow::graph_edit::u2::PortPanelModel(graph, files, InspectorPortId());
    outcome.ok = true;
    outcome.message = "the sources are back to the state before the commit";
    return outcome;
}

// The transaction the panel and the context menu both use: plan, verify, commit, reload.
SgView::PortEditOutcome SgView::ApplyPortEdit(const std::string& portId, const sgjson& options) {
    PortEditOutcome outcome;
    if (!graphEngine_ || graphSession_.id.empty()) {
        outcome.message = "this view has no editing session";
        return outcome;
    }
    // One call, whose sequence the suites also exercise: plan, verify, commit, reload. The panel
    // keeps no opinion about the order -- that lived here until round 28, which made the clicked
    // path the only untested one.
    sgjson steps = sgjson::array();
    const auto applied = graphEngine_->ApplyPortIntent(graphSession_, options, &steps);
    if (!applied.ok) {
        outcome.message = applied.error.message;
        return outcome;
    }
    // The canvas re-reads the session through its normal path, so what the person sees is what
    // the sources now say rather than a cached copy.
    RefreshAll();
    const auto after = graphEngine_->State(graphSession_, /*include_projection=*/true);
    const sgjson& graph = after.ok && after.payload.contains("graph") ? after.payload.at("graph")
                                                                     : state_["graph"];
    const sgjson files = LoadProjectFiles(projectPath_);
    outcome.model = sigflow::graph_edit::u2::PortPanelModel(graph, files, portId);
    outcome.ok = true;
    outcome.message = "written, verified and reloaded";
    return outcome;
}

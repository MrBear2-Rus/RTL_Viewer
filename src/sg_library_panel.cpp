#include "sg_library_panel.h"

#include <wx/filedlg.h>
#include <wx/filename.h>

#include <array>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "graph_edit/u2_template.h"

namespace {

// What the panel shows, derived from the library report.
struct LibraryReportView {
    bool ok = false;
    std::string path;
    std::string schema = "(none)";
    int entries = 0;
    int valid = 0;
    int invalid = 0;
    int problems = 0;
    std::string error;                            // file/parse problem, if any
    std::vector<std::array<std::string, 5>> rows;  // name, version, status, digest, problems
};

std::string ReadAll(const std::string& path, bool* ok) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        *ok = false;
        return {};
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    *ok = true;
    return buffer.str();
}

LibraryReportView Analyse(const std::string& path) {
    LibraryReportView view;
    view.path = path;
    bool read = false;
    const std::string text = ReadAll(path, &read);
    if (!read) {
        view.error = "cannot read " + path;
        return view;
    }
    const nlohmann::json document = nlohmann::json::parse(text, nullptr, false);
    if (document.is_discarded() || !document.is_object()) {
        view.error = "the file is not a JSON object";
        return view;
    }
    const nlohmann::json report = sigflow::graph_edit::VerifyLibrary(document);
    view.ok = report.value("ok", false);
    if (report.contains("schema") && report["schema"].is_string()) {
        view.schema = report["schema"].get<std::string>();
    }
    const nlohmann::json counts = report.value("counts", nlohmann::json::object());
    view.entries = counts.value("entries", 0);
    view.valid = counts.value("valid", 0);
    view.invalid = counts.value("invalid", 0);
    view.problems = counts.value("problems", 0);
    for (const auto& row : report.value("entries", nlohmann::json::array())) {
        std::string problems;
        for (const auto& item : row.value("problems", nlohmann::json::array())) {
            if (!problems.empty()) problems += "; ";
            problems += item.value("code", "");
        }
        view.rows.push_back({row.value("name", ""),
                             std::to_string(row.value("version", 0)),
                             row.value("status", ""),
                             row.value("digest", ""),
                             problems});
    }
    return view;
}

}  // namespace

SgLibraryPanel::SgLibraryPanel(wxWindow* parent) : wxPanel(parent, wxID_ANY) {
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    summary_ = new wxStaticText(this, wxID_ANY, "Library: none loaded");
    summary_->SetFont(wxFontInfo(9));
    list_ = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                           wxLC_REPORT | wxLC_SINGLE_SEL);
    list_->InsertColumn(0, "Name", wxLIST_FORMAT_LEFT, 170);
    list_->InsertColumn(1, "Version", wxLIST_FORMAT_RIGHT, 70);
    list_->InsertColumn(2, "Status", wxLIST_FORMAT_LEFT, 80);
    list_->InsertColumn(3, "Digest", wxLIST_FORMAT_LEFT, 210);
    list_->InsertColumn(4, "Problems", wxLIST_FORMAT_LEFT, 260);
    auto* buttons = new wxBoxSizer(wxHORIZONTAL);
    open_ = new wxButton(this, wxID_ANY, "Load library...");
    reload_ = new wxButton(this, wxID_ANY, "Re-check");
    buttons->Add(open_, 0, wxRIGHT, 6);
    buttons->Add(reload_, 0);
    sizer->Add(summary_, 0, wxEXPAND | wxALL, 6);
    sizer->Add(list_, 1, wxEXPAND | wxLEFT | wxRIGHT, 6);
    sizer->Add(buttons, 0, wxALL, 6);
    SetSizer(sizer);
    open_->Bind(wxEVT_BUTTON, &SgLibraryPanel::OnOpen, this);
    reload_->Bind(wxEVT_BUTTON, &SgLibraryPanel::OnReload, this);
    reload_->Enable(false);
}

bool SgLibraryPanel::Load(const std::string& path) {
    path_ = path;
    list_->DeleteAllItems();
    valid_ = invalid_ = 0;
    if (path.empty()) {
        summary_->SetLabel("Library: none loaded");
        reload_->Enable(false);
        return false;
    }
    const LibraryReportView view = Analyse(path);
    if (!view.error.empty()) {
        summary_->SetLabel(wxString::FromUTF8("Library: " + view.error));
        reload_->Enable(true);
        return false;
    }
    for (const auto& row : view.rows) {
        const long index =
            list_->InsertItem(list_->GetItemCount(), wxString::FromUTF8(row[0]));
        list_->SetItem(index, 1, wxString::FromUTF8(row[1]));
        list_->SetItem(index, 2, wxString::FromUTF8(row[2]));
        list_->SetItem(index, 3, wxString::FromUTF8(row[3]));
        list_->SetItem(index, 4, wxString::FromUTF8(row[4]));
    }
    valid_ = view.valid;
    invalid_ = view.invalid;
    std::string text = "Library: " + view.path + "  [" + view.schema + "]  " +
                       std::to_string(view.entries) + " entries, " +
                       std::to_string(view.valid) + " valid, " +
                       std::to_string(view.invalid) + " invalid";
    if (view.problems > 0) {
        text += ", " + std::to_string(view.problems) + " problems";
    }
    text += view.ok ? "  - verified" : "  - NOT verified";
    summary_->SetLabel(wxString::FromUTF8(text));
    reload_->Enable(true);
    return view.ok;
}

bool SgLibraryPanel::LoadBesideProject(const std::string& project_config_path) {
    if (project_config_path.empty()) return false;
    wxFileName config(wxString::FromUTF8(project_config_path));
    wxFileName library(config.GetPath(), "fragment-library.json");
    if (!library.FileExists()) return false;
    return Load(library.GetFullPath().ToStdString());
}

void SgLibraryPanel::OnReload(wxCommandEvent&) {
    if (!path_.empty()) Load(path_);
}

void SgLibraryPanel::OnOpen(wxCommandEvent&) {
    wxFileDialog dialog(this, "Open a fragment library", "", "fragment-library.json",
                        "JSON files (*.json)|*.json|All files (*.*)|*.*",
                        wxFD_OPEN | wxFD_FILE_MUST_EXIST);
    if (dialog.ShowModal() != wxID_OK) return;
    Load(dialog.GetPath().ToStdString());
}

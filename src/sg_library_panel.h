#pragma once

#include <wx/wx.h>
#include <wx/listctrl.h>

#include <string>
#include <vector>

// U5.8: the fragment library panel.
//
// The data layer is the C++ template library (`graph_edit::VerifyLibrary`): a library
// file is re-checked entry by entry and this panel shows what the check found -
// name, version, schema/digest status and the problems - instead of a list that
// looks fine because nobody looked.
class SgLibraryPanel : public wxPanel {
public:
    explicit SgLibraryPanel(wxWindow* parent);

    // Re-checks `path` and fills the list.  A missing or malformed file is shown as a
    // problem in the panel, never as an empty success.
    bool Load(const std::string& path);

    // Loads the library a project would use, if present: `<project dir>/fragment-library.json`
    bool LoadBesideProject(const std::string& project_config_path);

    const std::string& Path() const { return path_; }
    int ValidCount() const { return valid_; }
    int InvalidCount() const { return invalid_; }

private:
    void OnReload(wxCommandEvent& event);
    void OnOpen(wxCommandEvent& event);

    wxStaticText* summary_ = nullptr;
    wxListCtrl* list_ = nullptr;
    wxButton* reload_ = nullptr;
    wxButton* open_ = nullptr;
    std::string path_;
    int valid_ = 0;
    int invalid_ = 0;
};

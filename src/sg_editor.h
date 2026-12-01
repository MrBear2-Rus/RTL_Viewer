// sg_editor.h — declarations for the single editable optimized-graph page.
#pragma once

#include <wx/wx.h>
#include <wx/listctrl.h>
#include <wx/checklst.h>
#include <wx/srchctrl.h>
#include <wx/stattext.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "graph_edit/engine.h"
#include "graph_edit/u9p_config.h"
#include "graph_edit/u9p_scene.h"
#include "graph_edit/u9p_trace.h"
#include "graph_edit/u9p_worker.h"

#ifdef _WIN32
#include <windows.h>
#include "sg_gesture.h"
#endif

namespace sgfs = std::filesystem;
using sgjson = nlohmann::json;

// --------------------------------------------------------------------------- //
// shared helpers (header-inline so both translation units agree)
// --------------------------------------------------------------------------- //
inline std::string SgQuoteArg(const std::string& text) {
    std::string out = "\"";
    for (char ch : text) {
        if (ch == '"') out += "\\\"";
        else out += ch;
    }
    out += "\"";
    return out;
}

inline std::string SgReadFile(const sgfs::path& path, bool* ok = nullptr) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        if (ok) *ok = false;
        return {};
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    if (ok) *ok = true;
    return buffer.str();
}

inline bool SgWriteFile(const sgfs::path& path, const std::string& text) {
    std::error_code ec;
    if (!path.parent_path().empty()) sgfs::create_directories(path.parent_path(), ec);
    sgfs::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << text;
        out.flush();
    }
    std::error_code renameError;
    sgfs::rename(tmp, path, renameError);
    if (renameError) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << text;
    }
    return true;
}

inline sgfs::path SgRepoRoot() {
    wchar_t buffer[MAX_PATH * 4];
    DWORD size = GetModuleFileNameW(nullptr, buffer, sizeof(buffer) / sizeof(buffer[0]));
    sgfs::path dir;
    if (size > 0) dir = sgfs::path(std::wstring(buffer, size)).parent_path();
    // The marker is the C++ tree, not the retired Python one: the editor must not look
    // for a file that no longer ships.
    for (int depth = 0; depth < 8 && !dir.empty(); ++depth) {
        if (sgfs::exists(dir / "Lab_Bear2" / "RTL_Viewer_Bear2" / "tools" /
                         "graph-edit-cpp" / "src" / "draft.cpp")) {
            return dir;
        }
        sgfs::path parent = dir.parent_path();
        if (parent == dir) break;
        dir = parent;
    }
    return {};
}

// The C++ editing CLI.  The editor drives this binary; it never spawns Python.
inline std::string SgCppCliPath() {
    if (const char* env = std::getenv("SGRAPH_CPP_CLI")) {
        if (*env) return env;
    }
    wchar_t buffer[MAX_PATH * 4];
    const DWORD size =
        GetModuleFileNameW(nullptr, buffer, sizeof(buffer) / sizeof(buffer[0]));
    if (size > 0) {
        const sgfs::path beside =
            sgfs::path(std::wstring(buffer, size)).parent_path() / "graph-edit-cli.exe";
        if (sgfs::exists(beside)) return beside.string();
    }
    const sgfs::path root = SgRepoRoot();
    if (!root.empty()) {
        for (const char* candidate : {"build-local/graph-edit-cli.exe",
                                      "build/graph-edit-cli.exe"}) {
            const sgfs::path path = root / candidate;
            if (sgfs::exists(path)) return path.string();
        }
    }
    return {};
}


inline wxString SgFromUtf8(const std::string& text) {
    return wxString::FromUTF8(text.c_str());
}

inline std::string SgToUtf8(const wxString& text) {
    return std::string(text.utf8_str());
}

// Startup trace: a WIN32 GUI has no stdout, so the single-graph page writes its
// startup steps to %TEMP%/sgraph-gui.log (SGRAPH_GUI_LOG overrides the path).
inline void SgTrace(const std::string& message) {
    const char* override_path = std::getenv("SGRAPH_GUI_LOG");
    sgfs::path path = override_path && *override_path
        ? sgfs::path(override_path)
        : sgfs::path(std::getenv("TEMP") ? std::getenv("TEMP") : ".")
            / "sgraph-gui.log";
    std::ofstream out(path, std::ios::app);
    if (out) out << message << "\n";
}

inline wxColour SgBg() { return wxColour(250, 250, 252); }
inline wxColour SgGrid() { return wxColour(232, 234, 240); }
inline wxColour SgNodeFill() { return wxColour(226, 236, 250); }
inline wxColour SgNodeEdge() { return wxColour(110, 130, 170); }
inline wxColour SgInstFill() { return wxColour(214, 236, 214); }
inline wxColour SgInstEdge() { return wxColour(90, 150, 90); }
inline wxColour SgPortFill() { return wxColour(248, 248, 248); }
inline wxColour SgPortEdge() { return wxColour(110, 110, 110); }
inline wxColour SgCellFill() { return wxColour(236, 228, 250); }
inline wxColour SgCellEdge() { return wxColour(140, 110, 180); }
inline wxColour SgWire() { return wxColour(70, 70, 80); }
inline wxColour SgWireHot() { return wxColour(225, 120, 30); }
inline wxColour SgSel() { return wxColour(230, 126, 34); }
inline wxColour SgText() { return wxColour(20, 20, 25); }
inline wxColour SgIssue() { return wxColour(200, 40, 40); }
inline wxColour SgWarn() { return wxColour(200, 140, 0); }
// T8.3 view-only decorations: fan-in/fan-out highlight and search matches.
inline wxColour SgHighlight() { return wxColour(16, 130, 110); }
inline wxColour SgHighlightEdge() { return wxColour(12, 110, 150); }
inline wxColour SgMatch() { return wxColour(236, 176, 24); }
inline wxColour SgMatchCurrent() { return wxColour(214, 96, 8); }

// --------------------------------------------------------------------------- //
// layout model
// --------------------------------------------------------------------------- //
struct SgPin {
    std::string name;
    std::string side;
    int width = 1;
    double x = 0, y = 0;
    // Only set on the view copy when a multi-bit port was expanded (T8.3): the
    // bit index and the name of the bus pin this row was split from.  The
    // layout/semantic objects never carry these fields.
    int bit = -1;
    std::string bitOf;
    std::string displayName;
    bool hasDeclaredRange = false;
    int declaredLeft = 0;
    bool declaredAscending = false;
};

// Offscreen self-test of the port inspector panel (model -> controls), used by
// `rtlviewer --port-panel-selftest <project> <module> <port> [report]`.
bool RunPortPanelSelfTest(const std::string& projectPath, const std::string& module,
                          const std::string& port, std::string* report);

struct SgNode {
    std::string id;
    std::string kind;      // instance | cell | port
    std::string name;
    std::string module;
    std::string cellType;
    std::string definition;
    double x = 0, y = 0, w = 120, h = 60;
    std::map<std::string, SgPin> pins;
    // View flags (never written back to the layout or the session).
    bool collapsed = false;
    bool busExpanded = false;
};

struct SgEdge {
    std::string id;
    std::string net;
    std::string fromOwner, fromPin, toOwner, toPin;
    double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    int width = 1;
};

struct SgDefinitionLayout {
    std::string id;
    std::string name;
    double width = 800, height = 600;
    std::map<std::string, SgNode> nodes;
    std::vector<SgEdge> edges;
};

struct SgLayout {
    std::string graphVersion;
    std::string top;
    std::map<std::string, SgDefinitionLayout> definitions;
};

class SgView;
class SgSaveDialog;
// performance U9.2: the wxGL rendering prototype (src/sg_gl_canvas.h).  Declared here so the page
// can hold a pointer to it without this header requiring the prototype to be built.
class SgGlCanvas;

// --------------------------------------------------------------------------- //
// canvas
// --------------------------------------------------------------------------- //
class SgCanvas : public wxPanel {
public:
    explicit SgCanvas(wxWindow* parent, SgView* frame);

    // A window/zoom change the benchmark drives without a mouse, so the frame cost is measured
    // through the same pan/zoom path a user exercises.  Only the benchmark calls it.
    void BenchCamera(double dx, double dy, double scale);
    int NodeCount() const;
    int EdgeCount() const;
    // performance U9.2: the draw batch the GL backend consumes - the same geometry the
    // wxGraphicsContext path draws, in screen pixels, minus text (a glyph atlas is a separate
    // problem).  Both backends therefore see identical numbers, which is what makes a timing or
    // pixel comparison meaningful.  Returns the item count.
    std::size_t BuildBatch(sigflow::graph_edit::perf::DrawBatch* batch);
    // The labels the GL backend should draw, in screen pixels.  The wx path draws the same strings
    // with wxGraphicsContext; keeping them as data is what lets the two backends be compared.
    void BuildTexts(std::vector<sigflow::graph_edit::perf::TextRequest>* texts);
    // Measured with the same fonts the wx path uses, cached per (text, size, style): creating a
    // wxMemoryDC per pin per frame would cost more than the drawing it serves.
    void MeasureLabel(const std::string& text, int px, bool bold, bool italic, double* width,
                      double* height) const;
    // Adds the node's box and every wire attached to it, in screen space, to the damage tracker.
    void DamageNode(const std::string& nodeId);
    // Repaints the pending damage, or the whole window when the damage is too large to be worth
    // the per-rect calls.  Returns the repainted area in device pixels.
    double FlushDamage();
    // --- performance U9.2: damaged-region repaint --------------------------------- //
    // One drag step: damage the places the node and its wires will leave, move them, damage the
    // places they now occupy, and repaint only the union.  The mouse handler and the benchmark
    // call the *same* function, so the benchmark cannot verify a path the product does not use.
    // Returns the repainted area in device pixels (0 means it fell back to a full repaint).
    double MoveNodeTo(const std::string& nodeId, double x, double y);
    // The benchmark's drag: a relative step, so it needs no pointer maths.
    double BenchDragBy(const std::string& nodeId, double dx, double dy);
    void SetLayout(const SgLayout& layout, const std::string& definitionId);
    // performance U9.2: the same swap, but the camera (pan and zoom) survives - what a hierarchy
    // switch needs.  A selection whose id is not in the new definition is dropped.
    void SetLayoutKeepView(const SgLayout& layout, const std::string& definitionId);
    void EnterBlockGroup(const std::string& groupId);
    bool ExitBlockGroup();
    const std::string& ActiveBlockGroup() const { return activeGroupId_; }
    // The camera and identity state, for the benchmark and the probe.
    std::string ViewStateJson() const;
    // performance U9.2: does the hit test still find a node after it moved?  The index is updated
    // incrementally on a drag, so "the box moved but the index did not" is a real failure mode that
    // a screenshot cannot show.
    std::string HitTestProbeJson(const std::string& nodeId) const;
    // performance U9.2 diagnostics: how many drawing calls a frame actually makes, accumulated
    // across frames.  Needed because a knob that removes work made the wx path *slower*
    // (implementation note §3.11) and counts are the only way to see what really changed.
    struct PaintCounters {
        long set_font = 0;
        long get_text_extent = 0;
        long draw_text = 0;
        long rounded_rect = 0;
        long create_path = 0;
        long draw_path = 0;
        long stroke_path = 0;
        long set_pen = 0;
        long set_brush = 0;
        long frames = 0;
    };
    std::string PaintCountersJson() const;
    // Seconds spent in each drawing section, accumulated across frames.  The call counters showed
    // that removing labels does not explain the slowdown in §3.11, so the remaining question is
    // *which section* absorbs the time - and only per-section timing answers that.
    struct PaintSections {
        double grid = 0.0;
        double wires = 0.0;
        double labels = 0.0;
        double nodes = 0.0;
        double tail = 0.0;
        long frames = 0;
    };
    std::string PaintSectionsJson() const;
    // performance U9.2 / plan §4.6: what a layout swap costs, split into the copy, the view rebuild
    // and the index rebuild, plus how often a swap found the layout unchanged and could be skipped.
    struct LayoutTimings {
        double copy_ms = 0.0;
        double view_ms = 0.0;
        double index_ms = 0.0;
        long applies = 0;
        long skips = 0;
        long last_nodes = 0;
        long last_edges = 0;
    };
    std::string LayoutTimingsJson() const;
    // performance U9.2 / plan §4.5: what the canvas holds, in bytes, so "memory budget" is a number
    // instead of a wish.  Estimates: structural bytes plus the characters in the strings that are
    // owned per node/pin/edge.
    std::string MemoryJson() const;
    // The digest the canvas currently believes in, so a report can prove which document it holds.
    std::uint64_t LayoutDigestForBench() const { return layout_digest_; }
    // The first node of the current definition, so a scenario can name a target without depending
    // on another scenario having run first.
    std::string BenchFirstNodeId() const;
    const SgDefinitionLayout* CurrentDefinition() const;
    void SetIssues(const std::map<std::string, std::string>& issues);
    void SelectNode(const std::string& nodeId);
    void ZoomBy(double factor, const wxPoint& anchor);
    void ResetView();
    void CentreOnNode(const std::string& nodeId);

    // --- T8.3 view-only operations -------------------------------------- //
    // Search: highlight the matching nodes of the current definition and mark
    // the current hit.  No graph object and no layout file is touched.
    void SetSearchMatches(const std::vector<std::string>& nodeIds,
                          const std::string& currentId);
    std::vector<std::string> SearchMatchIds() const;
    std::string SearchCurrentId() const { return searchCurrent_; }

    // Collapse / expand: per-node view state, remembered for the session.
    void CollapseSelected();
    void ExpandSelected();
    bool IsCollapsed(const std::string& nodeId) const;
    std::vector<std::string> CollapsedIds() const;

    // Bus bit expansion: split the selected node's multi-bit pins into one row
    // per bit (rendering only; the semantic port keeps its width).
    void ToggleBusExpand();
    bool BusExpanded() const;
    const std::string& BusNode() const { return busNode_; }

    // Fan-in / fan-out highlight of the selected node.
    void ToggleHighlight(bool incoming);
    void ClearHighlight();
    const std::string& HighlightMode() const { return highlightMode_; }
    const std::vector<std::string>& HighlightNodes() const { return highlightNodes_; }
    const std::vector<std::string>& HighlightEdgeIds() const { return highlightEdges_; }
    bool NodeHighlighted(const std::string& nodeId) const;
    bool EdgeHighlighted(const SgEdge& edge) const;

    std::map<std::string, wxPoint> PinScreenPositions() const;
    wxPoint PinScreenPosition(const std::string& nodeId, const std::string& pin) const;
    wxRect NodeScreenRect(const SgNode& node) const;
    std::string SelectedNode() const { return selected_; }
    std::vector<std::string> Selection() const {
        std::vector<std::string> ids(selection_.begin(), selection_.end());
        return ids;
    }
    bool IsSelected(const std::string& id) const { return selection_.count(id) != 0; }
    // Marquee state, published in the probe so a run can see it.
    bool MarqueeActive() const { return marquee_; }
    sigflow::viewer::SgGesture::Mode CurrentGesture() const { return gesture_.Current(); }
    std::pair<std::string, std::string> HoveredPin() const {
        return {hoverPinNode_, hoverPin_};
    }

    // Performance U9.2: what the last frame and the last hit test actually touched.  The
    // point of the index is that these numbers stay small while the design grows; a
    // faster frame that visited fewer objects than it drew would be a bug, so the numbers
    // are published rather than asserted.
    struct FrameStats {
        std::size_t nodes_visible = 0;
        std::size_t edges_visible = 0;
        // Candidates examined by the last *hit test* (mouse), kept separate from the cull
        // query: one is a pointer event, the other is a frame, and a single counter would
        // report whichever happened last.
        std::size_t hit_candidates = 0;
        std::size_t cull_candidates = 0;
        std::size_t drawn_items = 0;
        bool culled = false;
        bool detail_dropped = false;
    };
    const FrameStats& LastFrame() const { return frameStats_; }
    std::string IndexStatsJson() const;

private:
    void OnPaint(wxPaintEvent& event);
    void OnLeftDown(wxMouseEvent& event);
    void OnLeftUp(wxMouseEvent& event);
    void OnMotion(wxMouseEvent& event);
    void OnWheel(wxMouseEvent& event);
    void OnKeyDown(wxKeyEvent& event);
    void FinishMarquee();
    void OnCaptureLost(wxMouseCaptureLostEvent& event);
    void OnFocusLost(wxFocusEvent& event);
    void CancelGesture(bool releaseCapture);
    void OnDoubleClick(wxMouseEvent& event);
  void OnRightUp(wxMouseEvent& event);

    // Rebuild the *view* copy of the current definition from the parsed layout
    // plus the view state (collapse / bus expansion).  Nothing here mutates
    // layout_, the session or any semantic object.
    void RebuildView();
    void RecomputeHighlight();
    bool NodeHasWidePin(const std::string& nodeId) const;

    // --- performance U9.2 --------------------------------------------------- //
    // The index is rebuilt whenever the view copy changes and updated in place while a
    // node is dragged, so a local edit costs the node and its own edges, not the design.
    void RebuildIndex();
    void ReindexNode(const std::string& nodeId);
    // The region a paint may touch, in graph coordinates, inflated by the crossing margin.
    sigflow::graph_edit::perf::SceneRect ViewportRect(double margin) const;
    // Ids of the visible objects, in the order the un-culled loop would draw them.
    void CollectVisible(std::vector<std::string>* nodes, std::vector<std::string>* edges);

    wxPoint2DDouble ToScreen(double x, double y) const;
    wxPoint2DDouble ToGraph(const wxPoint& point) const;
    SgNode* HitTestNode(const wxPoint& point) const;
    bool HitTestPin(const wxPoint& point, std::string* nodeId, std::string* pin,
                    bool* isOutput) const;

    SgView* frame_ = nullptr;
    SgLayout layout_;
    SgDefinitionLayout view_;   // effective geometry actually drawn / hit-tested
    std::string definitionId_;
    double scale_ = 1.0;
    double offsetX_ = 0, offsetY_ = 0;
    // U5.10/U5.11: a selection is a set; `selected_` stays the primary (the node the
    // single-node commands act on) so nothing that reads it has to change.
    std::set<std::string> selection_;
    std::string selected_;
    std::string hoverPinNode_, hoverPin_;
    std::map<std::string, std::string> issues_;

    // T8.3 view state (session-scoped, never persisted to the project).
    std::set<std::string> collapsed_;
    std::set<std::string> busExpanded_;
    std::string busNode_;
    std::set<std::string> searchMatches_;
    std::string searchCurrent_;
    std::string highlightMode_;              // "" | "in" | "out"
    std::vector<std::string> highlightNodes_;
    std::vector<std::string> highlightEdges_;
    std::string activeGroupId_;              // "" = block overview, non-empty = drilled into block

    // U5.2: the gesture machine is the authority; the flags below mirror it
    // for the painting code, which only asks "is something running".
    sigflow::viewer::SgGesture gesture_;
    bool dragging_ = false;
    bool panning_ = false;
    bool movingNode_ = false;
    bool marquee_ = false;
    wxPoint marqueeStart_, marqueeEnd_;
    std::string movingNodeId_;
    wxPoint nodeDragStart_;
    double nodeStartX_ = 0, nodeStartY_ = 0;
    std::string dragNode_, dragPin_;
    bool dragIsOutput_ = false;
    wxPoint dragStart_;
    wxPoint dragCurrent_;
    wxPoint panStart_;
    double panOffsetX_ = 0, panOffsetY_ = 0;

    // --- performance U9.2 state --------------------------------------------- //
    sigflow::graph_edit::perf::SceneIndex scene_;
    sigflow::graph_edit::perf::LodPolicy lod_;
    // scene edge key ("e#<index>") -> index into view_.edges, and the reverse adjacency
    // used to re-index only the wires a dragged node touches.
    std::vector<std::string> edgeKeys_;
    std::map<std::string, std::vector<std::size_t>> nodeEdges_;
    mutable std::vector<std::string> queryScratch_;
    // performance U9.2: pending damaged regions, merged and capped so a long drag cannot turn
    // into a thousand RefreshRect calls.
    sigflow::graph_edit::perf::DamageTracker damage_;
    // performance U9.2: the last selection seen in each definition, so a hierarchy round trip
    // restores it by node id rather than losing it.
    std::map<std::string, std::string> selectionByDefinition_;
    // Text metrics for the GL label pass, cached per (text, size, style).
    mutable std::map<std::string, std::pair<double, double>> labelMetrics_;
    // performance U9.2 diagnostics, see PaintCountersJson.
    mutable PaintCounters paintCounters_;
    mutable PaintSections paintSections_;
    mutable LayoutTimings layoutTimings_;
    // A cheap digest of the layout document.  A refresh that returns the same geometry - a rename,
    // a width change, an issue-only update - must not pay for a second deep copy and a full index
    // rebuild, so the digest decides.
    std::uint64_t layout_digest_ = 0;
    // Mutable because a const hit test still has to publish how many candidates it
    // examined; the counter is instrumentation, not view state.
    mutable FrameStats frameStats_;
};

// --------------------------------------------------------------------------- //
// frame
// --------------------------------------------------------------------------- //
class SgView : public wxPanel {
public:
    struct InProcessSession {
        std::mutex mutex;
        std::shared_ptr<sigflow::graph_edit::GraphEditEngine> engine;
        sigflow::graph_edit::SessionHandle handle;
        sigflow::graph_edit::RevisionToken revision;
        bool opened = false;
    };

    // `parent` is the embedding window.  When it is a wxFrame the view adopts
    // that frame's menu bar and status bar (the standalone --single-graph host);
    // otherwise it draws its own command row and status label (the main window's
    // RTL tab).
    SgView(wxWindow* parent, const std::string& projectPath,
           const std::string& workDir, const std::string& probePath);
    ~SgView() override;

    // Port Inspector. `ShowPortInspector` opens the panel for one port node; the panel and the
  // canvas context menu both change ports through `ApplyPortEdit`, which runs the same
  // plan/verify/commit/reload transaction the command line uses and reports refusals verbatim.
  struct PortEditOutcome {
    bool ok = false;
    std::string message;
    sgjson model;
  };
  void ShowPortInspector(const std::string& portId);
  PortEditOutcome ApplyPortEdit(const std::string& portId, const sgjson& options);
  // Take back the last committed port edit through the backups it wrote. The panel's button and
  // the command line both end up here; refusals are reported verbatim.
  PortEditOutcome RevertLastCommit();
  // The port the inspector was last opened on, so a refresh after a revert has something to name.
  std::string inspectorPort_;
  const std::string& InspectorPortId() const { return inspectorPort_; }

  void RefreshAll();
    void ApplyOp(const sgjson& op);
    void Undo();
    void Redo();
    void DeleteSelected(const std::string& nodeId);
    bool CopyInstance(const std::string& nodeId, bool forCut = false);
    bool CopyInstance(const std::vector<std::string>& nodeIds, bool forCut);
    void PasteInstance();
    void ChooseModule();
    void MoveNode(const std::string& nodeId, double x, double y);
    void EnterDefinition(const std::string& nodeId);
    void OpenModuleByName(const std::string& moduleName);
    void OpenBlockGroupForCellType(const std::string& cellType);
    void GoUp();
    void OpenSavePage();
    void WriteProbe();
    void SetStatus(const wxString& text);
    wxString StatusText() const;
    bool Busy() const { return busy_; }
    bool Loaded() const { return loaded_; }
    SgCanvas* Canvas() { return canvas_; }
    void RegisterPinDrag(const std::string& node, const std::string& pin, bool isOutput);
    // U5.1: the canvas asks for the reference of the pin under the cursor.
    void ShowPinReference(const std::string& nodeId, const std::string& pin);

    // --- T8.3 page-level view commands ---------------------------------- //
    void SearchChanged();
    void SearchNext();
    void SearchClear();
    void CollapseSelected();
    void ExpandSelected();
    void ToggleBusExpand();
    void ToggleHighlight(bool incoming);
    void ClearHighlight();

private:
    void BuildUi();
    void PlaceModule(const std::string& module, const std::string& copyFrom = {});
    void PlaceNewInstance(const std::string& name);
    void LoadLayoutFromJson(const sgjson& layoutJson);
    void BuildLayoutModel();
    void AttachNames();
    // Performance U9.1: install a state+layout envelope that a command already returned.
    // Every mutating command answers with the new state *and* the layout, so re-fetching
    // them with two more child processes per edit was pure latency.  One envelope, one
    // adoption.
    void AdoptResult(const sgjson& out);
    void ApplySearchState(bool centre);
    // A command that arrives while a synchronous CLI call is running (wx keeps
    // dispatching events during wxExecute) must be queued, not re-entered: two
    // concurrent `undo` child processes race on the same session file and one
    // keystroke would be lost.  DrainPending() runs the queued commands one at
    // a time once the current one has finished.
    void DrainPending();
    void OnSave(wxCommandEvent& event);
    void OnUndo(wxCommandEvent& event);
    void OnRedo(wxCommandEvent& event);
    void OnRefresh(wxCommandEvent& event);
    void OnUp(wxCommandEvent& event);
    void OnDiscard(wxCommandEvent& event);
    void OnDelete(wxCommandEvent& event);
    void OnExit(wxCommandEvent& event);
    void OnSearchText(wxCommandEvent& event);
    void OnSearchEnter(wxCommandEvent& event);
    void OnSearchCancel(wxCommandEvent& event);
    void OnSearchKey(wxKeyEvent& event);
    void OnMenuCollapse(wxCommandEvent& event);
    void OnMenuExtract(wxCommandEvent& event);
    void OnMenuCrossPaste(wxCommandEvent& event);
    void CrossPasteFromProject();
    void OnMenuBindPort(wxCommandEvent& event);
    void OnMenuReplaceSource(wxCommandEvent& event);
    void BindSelectedPort();
    void ReplaceSelectedSource();
    int crossCounter_ = 0;
    void ExtractSelection();
    void ShowSelectionReference();
    void OnMenuExpand(wxCommandEvent& event);
    void OnMenuBus(wxCommandEvent& event);
    void OnMenuFanIn(wxCommandEvent& event);
    void OnMenuFanOut(wxCommandEvent& event);
    void OnMenuFind(wxCommandEvent& event);

    bool RunCli(const std::vector<std::string>& args, sgjson* out, std::string* error);
    void RefreshIssues();

    // --- performance U9.1: the command runs off the UI thread ------------------ //
    // `RunScriptNow` is the process + file + JSON part, with no wx and no UI state, so it is
    // safe on a worker thread.  `RunCli` is the synchronous wrapper the first frame and the
    // save page still use.  The standalone form takes everything it needs as parameters so a
    // worker that outlives the page cannot touch it.
    bool RunScriptNow(const sgjson& script, const std::string& command, sgjson* out,
                      std::string* error);
    sgjson RunScriptOffThread(const sgjson& task,
                              sigflow::graph_edit::CancellationToken* cancel);
    void EnsureBridge();
    void SubmitAsync(const std::string& kind, const std::vector<std::string>& args,
                     const wxString& ok_status, const std::string& command);
    // A cosmetic query (the pin reference under the cursor) runs off the UI thread too, with
    // its own task tag and an in-memory cache: hovering must never cost a project open.
    void SubmitQueryAsync(const std::string& tag, const std::vector<std::string>& args,
                          const std::string& command, const std::string& label);
    void OnJobDelivered(const sgjson& decision, const wxString& ok_status);
    // Runs whatever was coalesced while a command was in flight.  Separate from
    // OnJobDelivered so a throw inside the adoption step can never strand a queued edit.
    void ReplayPendingWork();
    // The generic submit: sets `busy_`, bumps the request generation, publishes the identity and
    // hands the scheduler's decision to `on_decision` on the UI thread.  Everything else in this
    // section is built on it.
    void SubmitWith(const std::string& kind, const std::vector<std::string>& args,
                    const std::string& command,
                    std::function<void(const sgjson&)> on_decision);
    // The save flow's first half: candidate and verify run in the background, and only then the
    // review dialog opens.  The commit itself stays synchronous (see ShowSaveDialog).
    void RequestSaveCandidate(const std::vector<std::string>& selection);
    void RequestSaveVerify(const sgjson& candidate, const std::vector<std::string>& selection);
    void ShowSaveDialog(const sgjson& candidate, const sgjson& report,
                        const std::vector<std::string>& selection);
    // U5.11 extract: the preview and the save are two full project opens, so they run in the
    // background like every other command; the review box appears when the preview arrives.
    void ShowExtractPreview(const sgjson& preview);
    void FinishExtractSave(const sgjson& saved);
    // --- performance U9.2: the canvas frame benchmark -------------------------- //
    // A measurement mode, never a product feature.  `SGRAPH_PERF_BENCH_LAYOUT` names a
    // layout.json to load *without* synthesis, because the end-to-end open path cannot produce a
    // large graph in acceptable time (202 objects already cost 33 s, measured 2026-11-20) while
    // the canvas still has to be measured at scale.  `SGRAPH_PERF_BENCH` is the frame count and
    // `SGRAPH_PERF_BENCH_OUT` the report path.  With none of them set, nothing here runs.
    bool LoadBenchLayout(const std::string& path);
    // The measurement cores, returning their report instead of writing it, so the acceptance run
    // can reuse exactly the same code the individual benchmarks use.
    sgjson MeasureFrames(int frames);
    sgjson MeasureDamage(int frames, bool forceFull);
    // One frame through whichever backend is active.  Runs on the UI thread and drives the same
    // paint path a user gets, which is why the benchmarks and the inspection shot share it.
    void BenchPaint();
    void RunFrameBench(int frames, const std::string& outPath);
    // performance U9.2: does a hierarchy switch keep the camera?  Enters a sub-definition through
    // the same function a double-click uses, comes back up, and compares the view state - the plan
    // requires the viewport to survive that, and a human eye cannot tell 1 px of drift from 0.
    void RunDefinitionBench(const std::string& outPath);
    // performance U9.2: the consolidated acceptance.  Runs the scenarios that can be driven from
    // code - frame cost, damaged-repaint correctness and cost, hit test after an incremental move,
    // and a wire that crosses the viewport with both endpoints outside - at more than one window
    // size, and writes one pass/fail report.  Scenarios it cannot drive are listed as not covered,
    // with the reason, instead of being silently skipped.
    void RunAcceptance(const std::string& outPath);
    // performance U9.2 / plan §4.6: what one layout swap costs, with and without an actual change.
    void RunRefreshBench(int rounds, const std::string& outPath);
    // performance U9.2: does a damaged-region repaint leave anything behind?  It drags a node for
    // N steps with partial repaints, then forces one full repaint of the same scene and compares
    // the two images pixel by pixel.  Zero differing pixels is the proof; a screenshot or a human
    // eye cannot give that.
    void RunDamageBench(int frames, const std::string& outPath);
    wxBitmap CaptureCanvas();
    // performance U9.2: the GL prototype, when it is built in and the benchmark asks for it.  A
    // forward declaration keeps this header usable in a build without the prototype.
    SgGlCanvas* glCanvas_ = nullptr;
    // The one place the UI may briefly wait: `commit` writes the session and a background query
    // re-opens it, so the two must never overlap.  Cancels the queue and waits (bounded) for a
    // running query to finish.
    void DrainBridgeForCommit();
    void PublishIdentity();
    std::string SessionEpoch() const;
    std::string SnapshotDigest() const;
    void UpdateAsyncStatus();

    std::string projectPath_;
    std::string workDir_;
    std::string probePath_;
    std::shared_ptr<sigflow::graph_edit::GraphEditEngine> graphEngine_;
    sigflow::graph_edit::SessionHandle graphSession_;
    std::shared_ptr<InProcessSession> inProcessSession_;
    std::string currentDefinition_;
    std::vector<std::string> navStack_;
    SgLayout layout_;
    sgjson state_ = sgjson::object();
    // View-local clipboard: no connection or source identity is copied.
    sgjson instanceClipboard_ = sgjson::object();
    bool busy_ = false;
    bool loaded_ = false;
    // Shared so the worker can keep using the counter after the page is gone (a detached
    // shutdown of an uninterruptible runner).
    std::shared_ptr<std::atomic<int>> cliCounter_ = std::make_shared<std::atomic<int>>(0);
    int pendingUndo_ = 0;
    int pendingRedo_ = 0;
    int pendingRefresh_ = 0;
    bool pendingSave_ = false;
    // One coalescing slot for an edit that arrived while a command was in flight.  Bounded on
    // purpose: a burst of clicks must not queue forty CLI processes behind one another.
    bool hasPendingOp_ = false;
    sgjson pendingOp_ = sgjson::object();
    // The layout write of a drag that finished while a command was in flight.  Dropping it (the
    // old behaviour) made the node snap back on the next refresh, because the canvas had already
    // moved it locally.
    bool hasPendingMove_ = false;
    sgjson pendingMove_ = sgjson::object();
    // A pasted instance that could not be placed yet because its `add_instance` was still in
    // flight.  Placed right after the add is adopted.
    std::string pendingPlaceName_;

    // --- performance U9.1 background pipeline -------------------------------- //
    std::unique_ptr<sigflow::graph_edit::perf::AsyncBridge> bridge_;
    // Lifetime token: a completion posted just before the window closed must not touch it.
    std::shared_ptr<std::atomic<bool>> alive_;
    int requestGeneration_ = 0;
    int draftRevision_ = 0;
    int jobsPublished_ = 0;
    int jobsDiscarded_ = 0;
    std::map<std::string, sgjson> referenceCache_;
    std::set<std::string> referenceInFlight_;

    // Search state lives in the view only (never in the session JSON).
    std::string searchQuery_;
    std::vector<std::pair<std::string, std::string>> searchMatches_;  // id, name
    int searchCurrent_ = -1;
    std::string pendingFocusQuery_;

    SgCanvas* canvas_ = nullptr;
    // U9.1: deadlines are checked on the UI thread, because that is where a timeout becomes a
    // visible state; the worker only honours the cancellation token.
    wxTimer statusTimer_;
    wxSearchCtrl* search_ = nullptr;
    wxStaticText* searchInfo_ = nullptr;
    wxListCtrl* problems_ = nullptr;
    wxPanel* problemsPanel_ = nullptr;
    wxStaticText* revision_ = nullptr;
    wxStatusBar* bar_ = nullptr;      // owned by the hosting frame, may be null
    wxMenuBar* menu_ = nullptr;
    wxStaticText* status_ = nullptr;  // embedded status label
    bool embedded_ = false;
};

// Standalone host for SgView: keeps the 1400x900 window that
// `rtlviewer.exe --single-graph ...` and the launcher script expect, while the
// editor itself is a plain panel so the main window can host it as a tab.
class SgFrame : public wxFrame {
public:
    SgFrame(const std::string& projectPath, const std::string& workDir,
            const std::string& probePath);
    SgView* View() { return view_; }
private:
    SgView* view_ = nullptr;
};

// save page: semantic change groups + RTL diff + verification, one dialog.
class SgSaveDialog : public wxDialog {
public:
    SgSaveDialog(wxWindow* parent, const sgjson& candidate, const sgjson& report,
                 const std::vector<std::string>& selection,
                 const std::string& probePath = "");

    std::vector<std::string> SelectedGroups() const;
    int RegenerateId() const { return regenerateId_; }
    // Widget geometry for the real-mouse harness (same idea as the pin probe).
    void WriteProbe();

private:
    void OnRegenerate(wxCommandEvent& event) { EndModal(regenerateId_); }
    wxCheckListBox* groups_ = nullptr;
    wxTextCtrl* detail_ = nullptr;
    wxButton* regenerate_ = nullptr;
    wxButton* commit_ = nullptr;
    wxButton* cancel_ = nullptr;
    std::vector<std::string> ids_;
    std::string probePath_;
    int regenerateId_ = wxID_HIGHEST + 42;
};

wxFrame* CreateSingleGraphFrame(const wxString& projectPath, const wxString& workDir,
                                const wxString& probePath);

// Embeds the editable single graph into an existing window (main-frame RTL tab).
SgView* CreateSingleGraphView(wxWindow* parent, const wxString& projectPath,
                              const wxString& workDir, const wxString& probePath);

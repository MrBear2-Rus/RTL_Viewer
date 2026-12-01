#include "RtlWorkbenchPanel.h"
#include "RtlWorkbenchBridge.h"

#include "eda-platform/Platform.h"
#include "eda-rtl-sim/CxxrtlSimBackend.h"
#include "eda-rtl-sim/VerilatorSimBackend.h"
#include "engine.h"

#include <wx/button.h>
#include <wx/dcbuffer.h>
#include <wx/dialog.h>
#include <wx/graphics.h>
#include <wx/menu.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/textdlg.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <thread>

namespace sigflow::workbench {
namespace {

struct WorkbenchPalette {
    wxColour canvas{252, 253, 255};
    wxColour surfaceOnPanel{244, 246, 250};
    wxColour surfaceOnCanvas{255, 255, 255};
    wxColour sunkenOnCanvas{236, 240, 247};
    wxColour strokeOnPanel{180, 190, 206};
    wxColour accent{37, 99, 235};
    wxColour text1{24, 30, 41};
    wxColour text2{68, 78, 96};
    wxColour text3{116, 126, 145};
};

const WorkbenchPalette& Palette() {
    static const WorkbenchPalette kPal;
    return kPal;
}

wxFont UiFont(int pt) {
    return wxFontInfo(pt);
}

wxFont MonoFont(int pt) {
    return wxFontInfo(pt).Family(wxFONTFAMILY_TELETYPE);
}

wxColour SimValueColor(const eda::sim::ObservedSignalValue& obs, const WorkbenchPalette& pal) {
    if (obs.status != eda::sim::ObservationStatus::Observed) return pal.text3;
    if (obs.value.hasX) return wxColour(220, 72, 68);
    if (obs.value.hasZ) return wxColour(215, 160, 48);
    if (obs.value.width == 1) {
        return (obs.value.bitsMsbFirst == "1") ? wxColour(46, 175, 92) : wxColour(76, 138, 198);
    }
    return wxColour(45, 162, 168);
}

std::string CompactSimBadgeText(const eda::sim::ObservedSignalValue& obs, eda::sim::SimRadix radix) {
    if (obs.status != eda::sim::ObservationStatus::Observed) return "?";
    if (obs.value.width == 1) return obs.value.bitsMsbFirst;
    return obs.value.Format(radix);
}

class TreeInstData final : public wxTreeItemData {
public:
    explicit TreeInstData(std::string id, bool dummy = false)
        : instId(std::move(id)), isPlaceholder(dummy) {}
    std::string instId;
    bool isPlaceholder = false;
};

class TreeRangeData final : public wxTreeItemData {
public:
    TreeRangeData(std::string pid, std::size_t s, std::size_t e)
        : parentInstId(std::move(pid)), startIdx(s), endIdx(e) {}
    std::string parentInstId;
    std::size_t startIdx = 0;
    std::size_t endIdx = 0;
};

const char* HopKindLabel(eda::rtl::TraceHopKind k) {
    switch (k) {
    case eda::rtl::TraceHopKind::PortDown: return "PortDown";
    case eda::rtl::TraceHopKind::PortUp: return "PortUp";
    case eda::rtl::TraceHopKind::AliasOrSlice: return "Alias/Slice";
    case eda::rtl::TraceHopKind::CombCell: return "CombCell";
    case eda::rtl::TraceHopKind::SeqBoundary: return "SeqReg";
    case eda::rtl::TraceHopKind::Constant: return "Const";
    case eda::rtl::TraceHopKind::Undriven: return "Undriven";
    }
    return "Hop";
}

std::string FormatSlice(const eda::rtl::BitSliceRef& r) {
    if (r.fullWidth <= 1) return r.hierPath + "." + r.signalName;
    if (r.msb == r.lsb) {
        return r.hierPath + "." + r.signalName + "[" + std::to_string(r.lsb) + "]";
    }
    return r.hierPath + "." + r.signalName + "[" + std::to_string(r.msb) + ":" +
           std::to_string(r.lsb) + "]";
}

} // namespace

class SemanticSceneCanvas final : public wxPanel {
public:
    SemanticSceneCanvas(wxWindow* parent, RtlWorkbenchPanel* owner)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE),
          owner_(owner) {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, &SemanticSceneCanvas::OnPaint, this);
        Bind(wxEVT_LEFT_DOWN, &SemanticSceneCanvas::OnLeftDown, this);
        Bind(wxEVT_LEFT_UP, &SemanticSceneCanvas::OnLeftUp, this);
        Bind(wxEVT_LEFT_DCLICK, &SemanticSceneCanvas::OnLeftDClick, this);
        Bind(wxEVT_MOTION, &SemanticSceneCanvas::OnMotion, this);
        Bind(wxEVT_MOUSEWHEEL, &SemanticSceneCanvas::OnWheel, this);
    }

    void SetScene(const eda::rtl::SemanticViewScene& scene, bool resetView) {
        scene_ = scene;
        if (resetView) {
            zoom_ = 1.0;
            panX_ = 16.0;
            panY_ = 16.0;
        }
        Refresh(false);
    }

    void SetSelectedNode(const std::string& id) {
        selectedNodeId_ = id;
        Refresh(false);
    }

    double Zoom() const { return zoom_; }
    double PanX() const { return panX_; }
    double PanY() const { return panY_; }
    void RestoreCamera(double x, double y, double z) {
        panX_ = x;
        panY_ = y;
        zoom_ = std::clamp(z, 0.25, 3.0);
        Refresh(false);
    }

private:
    wxPoint2DDouble ToWorld(const wxPoint& pt) const {
        return wxPoint2DDouble((pt.x - panX_) / zoom_, (pt.y - panY_) / zoom_);
    }

    const eda::rtl::SemanticNodeBox* HitNode(const wxPoint2DDouble& wpt) const {
        for (auto it = scene_.nodes.rbegin(); it != scene_.nodes.rend(); ++it) {
            if (wpt.m_x >= it->x && wpt.m_x <= it->x + it->w &&
                wpt.m_y >= it->y && wpt.m_y <= it->y + it->h) {
                return &(*it);
            }
        }
        return nullptr;
    }

    const eda::rtl::BoundaryPortAnchor* HitBoundaryPort(const wxPoint2DDouble& wpt) const {
        for (const auto& bp : scene_.externalBoundaryPorts) {
            if (wpt.m_x >= bp.x && wpt.m_x <= bp.x + 152.0 &&
                wpt.m_y >= bp.y && wpt.m_y <= bp.y + 26.0) {
                return &bp;
            }
        }
        return nullptr;
    }

    void OnPaint(wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(this);
        const auto& pal = Palette();
        dc.SetBackground(wxBrush(pal.canvas));
        dc.Clear();
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (!gc) return;

        if (scene_.focusInstId.empty()) {
            gc->SetFont(UiFont(10), pal.text3);
            gc->DrawText(wxString::FromUTF8("打开或导入多文件 RTL 工程后，在此处查看 L0-L3 语义层次原理图"),
                         24, 24);
            return;
        }

        gc->Translate(panX_, panY_);
        gc->Scale(zoom_, zoom_);

        // Build lookup for wire endpoints
        std::unordered_map<std::string, const eda::rtl::SemanticNodeBox*> nodeMap;
        for (const auto& n : scene_.nodes) nodeMap[n.nodeId] = &n;
        std::unordered_map<std::string, const eda::rtl::BoundaryPortAnchor*> bpMap;
        for (const auto& bp : scene_.externalBoundaryPorts) bpMap[bp.localPortName] = &bp;

        // 1. Draw wires
        for (const auto& e : scene_.edges) {
            double x1 = 0.0, y1 = 0.0, x2 = 0.0, y2 = 0.0;
            bool ok = false;
            if (e.fromNode == "__boundary_in__") {
                if (auto it = bpMap.find(e.fromPort); it != bpMap.end()) {
                    x1 = it->second->x + 152.0;
                    y1 = it->second->y + 13.0;
                    ok = true;
                }
            } else if (auto it = nodeMap.find(e.fromNode); it != nodeMap.end()) {
                x1 = it->second->x + it->second->w;
                y1 = it->second->y + it->second->h * 0.5;
                for (const auto& pin : it->second->pins) {
                    if (pin.name == e.fromPort) {
                        x1 = it->second->x + pin.relX;
                        y1 = it->second->y + pin.relY;
                        break;
                    }
                }
                ok = true;
            }
            if (!ok) continue;

            bool ok2 = false;
            if (e.toNode == "__boundary_out__") {
                if (auto it = bpMap.find(e.toPort); it != bpMap.end()) {
                    x2 = it->second->x;
                    y2 = it->second->y + 13.0;
                    ok2 = true;
                }
            } else if (auto it = nodeMap.find(e.toNode); it != nodeMap.end()) {
                x2 = it->second->x;
                y2 = it->second->y + it->second->h * 0.5;
                for (const auto& pin : it->second->pins) {
                    if (pin.name == e.toPort) {
                        x2 = it->second->x + pin.relX;
                        y2 = it->second->y + pin.relY;
                        break;
                    }
                }
                ok2 = true;
            }
            if (!ok2) continue;

            const bool interActive =
                (owner_ && (owner_->interactiveMode_ || owner_->timeTravelMode_) &&
                 owner_->simController_.IsLoaded());
            wxColour wireCol = e.isBundle ? pal.accent : pal.text2;
            double strokeW = e.isBundle ? 2.4 : 1.3;
            bool isFlashing = false;
            bool isDashedUnobs = false;
            if (interActive) {
                const auto obs = owner_->QueryEdgeValue(e);
                if (obs.status == eda::sim::ObservationStatus::Observed) {
                    wireCol = SimValueColor(obs, pal);
                    strokeW = e.isBundle ? 2.6 : 1.8;
                } else {
                    wireCol = pal.text3;
                    isDashedUnobs = true;
                }
                if (const std::string sid = owner_->ResolveEdgeSignalId(e); !sid.empty()) {
                    if (owner_->recentChangedSignals_.count(sid) ||
                        owner_->impactConeSignals_.count(sid)) {
                        isFlashing = true;
                        strokeW += 1.4;
                    }
                }
            }
            if (isFlashing) {
                gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(wxColour(255, 160, 40)).Width(strokeW + 2.0)));
                const double midX = (x1 + x2) * 0.5;
                auto glow = gc->CreatePath();
                glow.MoveToPoint(x1, y1);
                glow.AddLineToPoint(midX, y1);
                glow.AddLineToPoint(midX, y2);
                glow.AddLineToPoint(x2, y2);
                gc->StrokePath(glow);
            }
            wxGraphicsPenInfo penInfo(wireCol);
            penInfo.Width(strokeW);
            if (isDashedUnobs) penInfo.Style(wxPENSTYLE_SHORT_DASH);
            gc->SetPen(gc->CreatePen(penInfo));
            const double midX = (x1 + x2) * 0.5;
            auto path = gc->CreatePath();
            path.MoveToPoint(x1, y1);
            path.AddLineToPoint(midX, y1);
            path.AddLineToPoint(midX, y2);
            path.AddLineToPoint(x2, y2);
            gc->StrokePath(path);
        }

        // 2. Draw Persistent External Boundary Ports (P0 invariant + Phase 3/5 4-state & Unobserved overlay)
        const bool interActive =
            (owner_ && (owner_->interactiveMode_ || owner_->timeTravelMode_) &&
             owner_->simController_.IsLoaded());
        for (const auto& bp : scene_.externalBoundaryPorts) {
            const bool isIn = (bp.direction == eda::rtl::ModulePortSummary::Dir::Input);
            wxColour borderCol = pal.accent;
            std::string badgeStr;
            wxColour badgeCol = pal.text3;
            bool isFlashing = false;
            if (interActive) {
                const auto obs = owner_->QueryBoundaryPortValue(bp);
                if (obs.status == eda::sim::ObservationStatus::Observed) {
                    borderCol = SimValueColor(obs, pal);
                    badgeCol = borderCol;
                    badgeStr = CompactSimBadgeText(obs, owner_->simRadix_);
                } else {
                    borderCol = pal.text3;
                    badgeCol = wxColour(110, 115, 125);
                    badgeStr = "? (Unobs)";
                }
                if (const auto* frame = owner_->navigator_.Current()) {
                    const std::string sid = "sig:" + frame->instId + ":" + bp.localPortName;
                    isFlashing = (owner_->recentChangedSignals_.count(sid) > 0 ||
                                  owner_->impactConeSignals_.count(sid) > 0);
                }
            }

            gc->SetBrush(wxBrush(pal.surfaceOnPanel));
            gc->SetPen(gc->CreatePen(
                wxGraphicsPenInfo(isFlashing ? wxColour(255, 200, 60) : borderCol)
                    .Width(isFlashing ? 2.6 : 1.5)));
            gc->DrawRoundedRectangle(bp.x, bp.y, 152.0, 26.0, 4.0);
            gc->SetFont(MonoFont(9), pal.text1);
            const std::string lbl = (isIn ? "IN  " : "OUT ") + bp.localPortName +
                                    (bp.width > 1 ? ("[" + std::to_string(bp.width - 1) + ":0]") : "");
            gc->DrawText(wxString::FromUTF8(lbl), bp.x + 6.0, bp.y + 5.0);

            if (!badgeStr.empty()) {
                double bw = 0.0, bh = 0.0;
                const wxString bwx = wxString::FromUTF8(badgeStr);
                gc->SetFont(MonoFont(9), wxColour(255, 255, 255));
                gc->GetTextExtent(bwx, &bw, &bh);
                const double pillW = std::max(22.0, bw + 10.0);
                const double pillX = std::max(bp.x + 76.0, bp.x + 148.0 - pillW);
                gc->SetBrush(wxBrush(badgeCol));
                gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(badgeCol).Width(1.0)));
                gc->DrawRoundedRectangle(pillX, bp.y + 3.0, pillW, 20.0, 3.0);
                gc->DrawText(bwx, pillX + (pillW - bw) * 0.5, bp.y + 5.0);
            }

            if (!bp.parentConnectedNet.empty()) {
                gc->SetFont(UiFont(9), pal.text3);
                gc->DrawText(wxString::FromUTF8(bp.parentConnectedNet), bp.x + 2.0, bp.y - 14.0);
            }
        }

        // 3. Draw Semantic Nodes
        for (const auto& node : scene_.nodes) {
            const bool sel = (node.nodeId == selectedNodeId_);
            wxColour fill = pal.surfaceOnCanvas;
            wxColour border = sel ? pal.accent : pal.strokeOnPanel;
            if (node.kind == "blackbox") border = wxColour(210, 120, 40);
            else if (node.kind == "fsm_block") fill = pal.sunkenOnCanvas;

            gc->SetBrush(wxBrush(fill));
            gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(border).Width(sel ? 2.4 : 1.3)));
            gc->DrawRoundedRectangle(node.x, node.y, node.w, node.h, 6.0);

            gc->SetFont(UiFont(10), pal.text1);
            gc->DrawText(wxString::FromUTF8(node.title), node.x + 10.0, node.y + 8.0);
            gc->SetFont(UiFont(9), pal.text3);
            gc->DrawText(wxString::FromUTF8(node.subtitle), node.x + 10.0, node.y + 24.0);

            gc->SetFont(MonoFont(9), pal.text2);
            for (const auto& pin : node.pins) {
                const bool isIn = (pin.direction == eda::rtl::ModulePortSummary::Dir::Input);
                const double py = node.y + pin.relY;
                const double px = node.x + pin.relX;
                gc->SetBrush(wxBrush(pal.accent));
                gc->DrawEllipse(px - 3.0, py - 3.0, 6.0, 6.0);
                double tw = 0, th = 0;
                const wxString pl = wxString::FromUTF8(pin.name);
                gc->GetTextExtent(pl, &tw, &th);
                gc->DrawText(pl, isIn ? (px + 7.0) : (px - tw - 7.0), py - th * 0.5);
            }
        }
    }

    void OnLeftDown(wxMouseEvent& evt) {
        const wxPoint2DDouble wpt = ToWorld(evt.GetPosition());
        if (const auto* bp = HitBoundaryPort(wpt)) {
            if (owner_) {
                if (owner_->interactiveMode_ && !evt.ShiftDown() &&
                    bp->direction == eda::rtl::ModulePortSummary::Dir::Input) {
                    owner_->OnBoundaryPortClickedInteractive(*bp);
                } else {
                    owner_->RunTraceForSignal(bp->localPortName,
                                              eda::rtl::SignalTraceResult::Direction::Both);
                }
            }
            return;
        }
        if (const auto* node = HitNode(wpt)) {
            selectedNodeId_ = node->nodeId;
            Refresh(false);
            if (owner_ && !node->defId.empty()) {
                const auto& defs = owner_->projectService_->Model().definitions;
                auto dit = defs.find(node->defId);
                if (dit != defs.end() && owner_->onNavigateSource_ &&
                    owner_->fileIdToAbsPath_.count(dit->second.fileId)) {
                    owner_->onNavigateSource_(
                        owner_->fileIdToAbsPath_[dit->second.fileId], 1, dit->second.headerStartByte);
                }
            }
            return;
        }
        panning_ = true;
        panStart_ = evt.GetPosition();
        panOrigX_ = panX_;
        panOrigY_ = panY_;
        CaptureMouse();
    }

    void OnLeftUp(wxMouseEvent&) {
        if (panning_) {
            panning_ = false;
            if (HasCapture()) ReleaseMouse();
        }
    }

    void OnMotion(wxMouseEvent& evt) {
        if (!panning_) return;
        const wxPoint d = evt.GetPosition() - panStart_;
        panX_ = panOrigX_ + d.x;
        panY_ = panOrigY_ + d.y;
        Refresh(false);
    }

    void OnLeftDClick(wxMouseEvent& evt) {
        if (!owner_ || !owner_->projectService_) return;
        const auto* node = HitNode(ToWorld(evt.GetPosition()));
        if (!node || node->instId.empty()) return;
        owner_->navigator_.EnterInstance(
            owner_->projectService_->Model(), node->instId, panX_, panY_, zoom_);
        owner_->RebuildScene();
        owner_->PopulateSignalsList();
        owner_->UpdateBreadcrumbUi();
    }

    void OnWheel(wxMouseEvent& evt) {
        const double factor = (evt.GetWheelRotation() > 0) ? 1.12 : (1.0 / 1.12);
        const double newZoom = std::clamp(zoom_ * factor, 0.25, 3.0);
        const wxPoint pt = evt.GetPosition();
        panX_ = pt.x - (pt.x - panX_) * (newZoom / zoom_);
        panY_ = pt.y - (pt.y - panY_) * (newZoom / zoom_);
        zoom_ = newZoom;
        Refresh(false);
    }

    RtlWorkbenchPanel* owner_ = nullptr;
    eda::rtl::SemanticViewScene scene_;
    std::string selectedNodeId_;
    double zoom_ = 1.0;
    double panX_ = 16.0;
    double panY_ = 16.0;
    bool panning_ = false;
    wxPoint panStart_;
    double panOrigX_ = 0.0;
    double panOrigY_ = 0.0;
};

RtlWorkbenchPanel::RtlWorkbenchPanel(wxWindow* parent)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE),
      flashTimer_(this) {
    BuildUi();
    Bind(wxEVT_TIMER, &RtlWorkbenchPanel::OnFlashTimer, this, flashTimer_.GetId());
    ReapplyTheme();
}

RtlWorkbenchPanel::~RtlWorkbenchPanel() {
    flashTimer_.Stop();
    if (alive_) alive_->store(false);
    if (cancelElab_) cancelElab_->store(true);
}

void RtlWorkbenchPanel::BuildUi() {
    auto* root = new wxBoxSizer(wxVERTICAL);

    // Top control bar
    auto* bar = new wxBoxSizer(wxHORIZONTAL);
    bar->Add(new wxStaticText(this, wxID_ANY, "Mode:"), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
    modeChoice_ = new wxChoice(this, wxID_ANY);
    modeChoice_->Append("Design");
    modeChoice_->Append("Interactive");
    modeChoice_->Append("Waveform (P1)");
    modeChoice_->SetSelection(0);
    bar->Add(modeChoice_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);

    bar->Add(new wxStaticText(this, wxID_ANY, "Top:"), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    topChoice_ = new wxChoice(this, wxID_ANY);
    bar->Add(topChoice_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);

    bar->Add(new wxStaticText(this, wxID_ANY, "Zoom:"), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    zoomChoice_ = new wxChoice(this, wxID_ANY);
    zoomChoice_->Append("L0 Project");
    zoomChoice_->Append("L1 Subsystem");
    zoomChoice_->Append("L2 Functional");
    zoomChoice_->Append("L3 Synth Cells");
    zoomChoice_->SetSelection(0);
    bar->Add(zoomChoice_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);

    backBtn_ = new wxButton(this, wxID_ANY, "< Back", wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
    upBtn_ = new wxButton(this, wxID_ANY, "^ Up", wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
    elabBtn_ = new wxButton(this, wxID_ANY, "Elaborate Netlist", wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
    resetSimBtn_ = new wxButton(this, wxID_ANY, "Reset 0", wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
    batchCheck_ = new wxCheckBox(this, wxID_ANY, "Batch");
    applyBatchBtn_ = new wxButton(this, wxID_ANY, "Apply", wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
    radixChoice_ = new wxChoice(this, wxID_ANY);
    radixChoice_->Append("Hex");
    radixChoice_->Append("Bin");
    radixChoice_->Append("UDec");
    radixChoice_->Append("SDec");
    radixChoice_->SetSelection(0);

    engineChoice_ = new wxChoice(this, wxID_ANY);
    engineChoice_->Append("RTLIL 4-State");
    engineChoice_->Append("CXXRTL 2-State");
    engineChoice_->Append("Verilator 2-State");
    engineChoice_->SetSelection(0);

    clockChoice_ = new wxChoice(this, wxID_ANY);
    stepClkBtn_ = new wxButton(this, wxID_ANY, "Step 1 Clk", wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
    runNClkBtn_ = new wxButton(this, wxID_ANY, "Run N...", wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
    stepTimeBtn_ = new wxButton(this, wxID_ANY, "Step 10ns", wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
    memInspectBtn_ = new wxButton(this, wxID_ANY, "Memories...", wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);

    bar->Add(backBtn_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    bar->Add(upBtn_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);
    bar->Add(elabBtn_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    bar->Add(resetSimBtn_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    bar->Add(batchCheck_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
    bar->Add(applyBatchBtn_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);
    bar->Add(radixChoice_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);

    breadcrumbLabel_ = new wxStaticText(this, wxID_ANY, "");
    statusLabel_ = new wxStaticText(this, wxID_ANY, "");
    bar->Add(breadcrumbLabel_, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, 10);
    bar->Add(statusLabel_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    root->Add(bar, 0, wxEXPAND | wxTOP | wxBOTTOM, 4);

    // Phase 4 Sequential / Engine Bar (shown in Interactive Mode)
    auto* simBar = new wxBoxSizer(wxHORIZONTAL);
    simBar->Add(engineChoice_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
    simBar->Add(clockChoice_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
    simBar->Add(stepClkBtn_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);
    simBar->Add(runNClkBtn_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);
    simBar->Add(stepTimeBtn_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);
    simBar->Add(memInspectBtn_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
    timeSlider_ = new wxSlider(this, wxID_ANY, 0, 0, 100, wxDefaultPosition, wxSize(140, -1));
    timeLabel_ = new wxStaticText(this, wxID_ANY, "t = 0 ps");
    impactConeBtn_ = new wxButton(this, wxID_ANY, "Impact Cone", wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
    simBar->Add(timeSlider_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    simBar->Add(timeLabel_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);
    simBar->Add(impactConeBtn_, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);
    root->Add(simBar, 0, wxEXPAND | wxBOTTOM, 2);

    resetSimBtn_->Show(false);
    batchCheck_->Show(false);
    applyBatchBtn_->Show(false);
    radixChoice_->Show(false);
    engineChoice_->Show(false);
    clockChoice_->Show(false);
    stepClkBtn_->Show(false);
    runNClkBtn_->Show(false);
    stepTimeBtn_->Show(false);
    memInspectBtn_->Show(false);
    timeSlider_->Show(false);
    timeLabel_->Show(false);
    impactConeBtn_->Show(false);

    // Main horizontal split: Left (Hierarchy/Modules/Signals/Sim I/O) | Right (Canvas + Signal Trace)
    auto* mainSplit = new wxSplitterWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxSP_LIVE_UPDATE);
    leftBook_ = new wxNotebook(mainSplit, wxID_ANY);

    hierarchyTree_ = new wxTreeCtrl(leftBook_, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                    wxTR_HAS_BUTTONS | wxTR_LINES_AT_ROOT | wxTR_DEFAULT_STYLE);
    modulesTree_ = new wxTreeCtrl(leftBook_, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                  wxTR_HAS_BUTTONS | wxTR_LINES_AT_ROOT | wxTR_DEFAULT_STYLE);
    signalsList_ = new wxListCtrl(leftBook_, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                  wxLC_REPORT | wxLC_SINGLE_SEL);
    signalsList_->AppendColumn("Signal", wxLIST_FORMAT_LEFT, 130);
    signalsList_->AppendColumn("Dir/Kind", wxLIST_FORMAT_LEFT, 75);
    signalsList_->AppendColumn("Width", wxLIST_FORMAT_LEFT, 55);

    simIoPanel_ = new wxPanel(leftBook_, wxID_ANY);
    auto* ioSizer = new wxBoxSizer(wxVERTICAL);
    ioSizer->Add(new wxStaticText(simIoPanel_, wxID_ANY, "Top Inputs (dbl-click toggle/edit)"),
                 0, wxALL, 3);
    simInputsList_ = new wxListCtrl(simIoPanel_, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                    wxLC_REPORT | wxLC_SINGLE_SEL);
    simInputsList_->AppendColumn("Input", wxLIST_FORMAT_LEFT, 105);
    simInputsList_->AppendColumn("W", wxLIST_FORMAT_LEFT, 36);
    simInputsList_->AppendColumn("Value", wxLIST_FORMAT_LEFT, 110);
    ioSizer->Add(simInputsList_, 1, wxEXPAND | wxLEFT | wxRIGHT, 2);
    ioSizer->Add(new wxStaticText(simIoPanel_, wxID_ANY, "Outputs & Watch (right-clk Signal to Watch)"),
                 0, wxALL, 3);
    simOutputsList_ = new wxListCtrl(simIoPanel_, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                     wxLC_REPORT | wxLC_SINGLE_SEL);
    simOutputsList_->AppendColumn("Signal", wxLIST_FORMAT_LEFT, 105);
    simOutputsList_->AppendColumn("Role", wxLIST_FORMAT_LEFT, 48);
    simOutputsList_->AppendColumn("Value", wxLIST_FORMAT_LEFT, 98);
    ioSizer->Add(simOutputsList_, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 2);
    simIoPanel_->SetSizer(ioSizer);

    leftBook_->AddPage(hierarchyTree_, "Hierarchy");
    leftBook_->AddPage(modulesTree_, "Modules");
    leftBook_->AddPage(signalsList_, "Signals");
    leftBook_->AddPage(simIoPanel_, "Sim I/O");

    auto* rightSplit = new wxSplitterWindow(mainSplit, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxSP_LIVE_UPDATE);
    canvas_ = new SemanticSceneCanvas(rightSplit, this);

    traceList_ = new wxListCtrl(rightSplit, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                wxLC_REPORT | wxLC_SINGLE_SEL);
    traceList_->AppendColumn("Hop", wxLIST_FORMAT_LEFT, 85);
    traceList_->AppendColumn("From", wxLIST_FORMAT_LEFT, 210);
    traceList_->AppendColumn("To", wxLIST_FORMAT_LEFT, 210);
    traceList_->AppendColumn("Via", wxLIST_FORMAT_LEFT, 140);

    rightSplit->SplitHorizontally(canvas_, traceList_, -140);
    rightSplit->SetSashGravity(0.78);
    mainSplit->SplitVertically(leftBook_, rightSplit, 270);
    mainSplit->SetSashGravity(0.22);

    root->Add(mainSplit, 1, wxEXPAND);
    SetSizer(root);

    // Event bindings
    modeChoice_->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
        const int sel = modeChoice_->GetSelection();
        if (sel == 2) {
            SetInteractiveMode(false);
            SetTimeTravelMode(true);
        } else {
            SetTimeTravelMode(false);
            SetInteractiveMode(sel == 1);
        }
    });

    timeSlider_->Bind(wxEVT_SLIDER, [this](wxCommandEvent&) {
        playheadTimePs_ = static_cast<uint64_t>(timeSlider_->GetValue()) * 1000ULL;
        if (timeLabel_) {
            timeLabel_->SetLabel(wxString::FromUTF8("t = " + std::to_string(playheadTimePs_) + " ps"));
        }
        if (canvas_) canvas_->Refresh(false);
    });

    impactConeBtn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (!simTopOutputs_.empty()) {
            RunBackwardImpactCone(simTopOutputs_.front().name);
        }
    });

    resetSimBtn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (!simController_.IsLoaded()) return;
        ApplySimStepResult(simController_.Reset(false));
    });

    batchCheck_->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) {
        batchStageMode_ = batchCheck_->IsChecked();
        if (!batchStageMode_) simController_.ClearStagedInputs();
    });

    applyBatchBtn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (!simController_.IsLoaded()) return;
        ApplySimStepResult(simController_.CommitStagedInputs());
    });

    radixChoice_->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
        const int sel = radixChoice_->GetSelection();
        switch (sel) {
        case 1: simRadix_ = eda::sim::SimRadix::Binary; break;
        case 2: simRadix_ = eda::sim::SimRadix::UnsignedDec; break;
        case 3: simRadix_ = eda::sim::SimRadix::SignedDec; break;
        default: simRadix_ = eda::sim::SimRadix::Hex; break;
        }
        RefreshTimeSliderRange();
    RefreshSimIoLists();
        if (canvas_) canvas_->Refresh(false);
    });

    engineChoice_->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { OnEngineChanged(); });
    stepClkBtn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { OnStepClockCycles(1); });
    runNClkBtn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        const wxString s = wxGetTextFromUser("Clock cycles to run:", "Run N Cycles", "10", this);
        if (s.IsEmpty()) return;
        long n = 0;
        if (s.ToLong(&n) && n > 0) OnStepClockCycles(static_cast<uint64_t>(n));
    });
    stepTimeBtn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (simController_.IsLoaded()) ApplySimStepResult(simController_.StepTimePs(10000));
    });
    memInspectBtn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { OnOpenMemoryInspector(); });

    topChoice_->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
        if (!projectService_) return;
        const int sel = topChoice_->GetSelection();
        if (sel == wxNOT_FOUND) return;
        const std::string name = topChoice_->GetString(sel).ToStdString(wxConvUTF8);
        if (projectService_->SetActiveTop(name)) {
            hasNetlist_ = false;
            RefreshFromProject();
        }
    });

    zoomChoice_->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
        const int sel = zoomChoice_->GetSelection();
        if (sel >= 0 && sel <= 3) {
            userSelectedZoom_ = true;
            zoomLevel_ = static_cast<eda::rtl::SemanticZoomLevel>(sel);
            RebuildScene();
        }
    });

    backBtn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (navigator_.GoBack()) {
            RebuildScene();
            PopulateSignalsList();
            UpdateBreadcrumbUi();
        }
    });

    upBtn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (navigator_.GoUp()) {
            RebuildScene();
            if (const auto* f = navigator_.Current()) {
                canvas_->RestoreCamera(f->camX, f->camY, f->zoom);
            }
            PopulateSignalsList();
            UpdateBreadcrumbUi();
        }
    });

    elabBtn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { RunAsyncElaboration(); });

    hierarchyTree_->Bind(wxEVT_TREE_ITEM_EXPANDING, &RtlWorkbenchPanel::OnHierarchyExpanding, this);
    hierarchyTree_->Bind(wxEVT_TREE_ITEM_ACTIVATED, &RtlWorkbenchPanel::OnHierarchyActivated, this);
    modulesTree_->Bind(wxEVT_TREE_ITEM_ACTIVATED, &RtlWorkbenchPanel::OnModuleTreeActivated, this);
    signalsList_->Bind(wxEVT_LIST_ITEM_ACTIVATED, &RtlWorkbenchPanel::OnSignalActivated, this);
    signalsList_->Bind(wxEVT_LIST_ITEM_RIGHT_CLICK, &RtlWorkbenchPanel::OnSignalRightClick, this);
    traceList_->Bind(wxEVT_LIST_ITEM_ACTIVATED, &RtlWorkbenchPanel::OnTraceActivated, this);
    simInputsList_->Bind(wxEVT_LIST_ITEM_ACTIVATED, &RtlWorkbenchPanel::OnSimInputActivated, this);
    simOutputsList_->Bind(wxEVT_LIST_ITEM_ACTIVATED, &RtlWorkbenchPanel::OnSimOutputActivated, this);
}

void RtlWorkbenchPanel::ReapplyTheme() {
    const auto& pal = Palette();
    SetBackgroundColour(pal.surfaceOnPanel);
    if (canvas_) canvas_->Refresh(false);
    Refresh(false);
}

void RtlWorkbenchPanel::SetProjectService(eda::rtl::RtlProjectService* service) {
    projectService_ = service;
    userSelectedZoom_ = false;
    hasNetlist_ = false;
    RefreshFromProject();
}

void RtlWorkbenchPanel::SetSourceNavigateCallback(SourceNavigateCallback cb) {
    onNavigateSource_ = std::move(cb);
}

void RtlWorkbenchPanel::RefreshFromProject() {
    if (!projectService_) return;
    const auto& model = projectService_->Model();
    fileIdToAbsPath_.clear();
    for (const auto& f : model.files) {
        fileIdToAbsPath_[f.id] = f.absolutePath;
    }

    if (!userSelectedZoom_) {
        zoomLevel_ = eda::rtl::SemanticZoomProjector::DefaultLevelForProject(model);
        zoomChoice_->SetSelection(static_cast<int>(zoomLevel_));
    }

    auto rootIt = model.topRoots.find(model.activeTopId);
    if (rootIt != model.topRoots.end()) {
        navigator_.SetRoot(model, rootIt->second);
    }

    PopulateTopSelector();
    PopulateHierarchyTree();
    PopulateModulesTree();
    PopulateSignalsList();
    RebuildScene();
    UpdateBreadcrumbUi();
    if (interactiveMode_ && hasNetlist_) {
        LoadSimulationFromCurrentNetlist();
    } else {
        RefreshTimeSliderRange();
        RefreshSimIoLists();
    }
    if (!hasNetlist_ && !model.activeTopId.empty()) {
        RunAsyncElaboration();
    }
}

void RtlWorkbenchPanel::PopulateTopSelector() {
    topChoice_->Clear();
    if (!projectService_) return;
    const auto& model = projectService_->Model();
    int activeIdx = 0;
    for (std::size_t i = 0; i < model.topModules.size(); ++i) {
        topChoice_->Append(wxString::FromUTF8(model.topModules[i].moduleName));
        if (model.topModules[i].topId == model.activeTopId) {
            activeIdx = static_cast<int>(i);
        }
    }
    if (topChoice_->GetCount() > 0) topChoice_->SetSelection(activeIdx);
}

void RtlWorkbenchPanel::PopulateHierarchyTree() {
    hierarchyTree_->Freeze();
    hierarchyTree_->DeleteAllItems();
    if (!projectService_) {
        hierarchyTree_->Thaw();
        return;
    }
    const auto& model = projectService_->Model();
    auto rootIt = model.topRoots.find(model.activeTopId);
    if (rootIt == model.topRoots.end()) {
        hierarchyTree_->AddRoot("No active top module");
        hierarchyTree_->Thaw();
        return;
    }
    auto instIt = model.instances.find(rootIt->second);
    if (instIt == model.instances.end()) {
        hierarchyTree_->Thaw();
        return;
    }
    const auto& inst = instIt->second;
    std::string label = inst.instanceName;
    if (auto sit = model.specializations.find(inst.specId); sit != model.specializations.end()) {
        label += " : " + sit->second.displayName;
    }
    const wxTreeItemId rootItem =
        hierarchyTree_->AddRoot(wxString::FromUTF8(label), -1, -1, new TreeInstData(inst.instId));
    if (!inst.children.empty()) {
        hierarchyTree_->AppendItem(rootItem, "...", -1, -1, new TreeInstData("", true));
    }
    hierarchyTree_->Expand(rootItem);
    hierarchyTree_->Thaw();
}

void RtlWorkbenchPanel::OnHierarchyExpanding(wxTreeEvent& evt) {
    if (!projectService_) return;
    const wxTreeItemId item = evt.GetItem();
    if (!item.IsOk()) return;

    wxTreeItemIdValue cookie;
    wxTreeItemId first = hierarchyTree_->GetFirstChild(item, cookie);
    if (first.IsOk()) {
        auto* firstData = dynamic_cast<TreeInstData*>(hierarchyTree_->GetItemData(first));
        if (!firstData || !firstData->isPlaceholder) return;
    } else {
        return;
    }

    hierarchyTree_->Freeze();
    hierarchyTree_->DeleteChildren(item);
    const auto& model = projectService_->Model();

    if (auto* rangeData = dynamic_cast<TreeRangeData*>(hierarchyTree_->GetItemData(item))) {
        const std::size_t count = rangeData->endIdx - rangeData->startIdx + 1;
        const auto page = eda::rtl::HierarchyService::GetChildren(
            model, rangeData->parentInstId, rangeData->startIdx, count);
        for (const auto& child : page.items) {
            std::string label = child.instanceName;
            if (auto sit = model.specializations.find(child.specId);
                sit != model.specializations.end()) {
                label += " : " + sit->second.displayName;
            }
            wxTreeItemId ci = hierarchyTree_->AppendItem(
                item, wxString::FromUTF8(label), -1, -1, new TreeInstData(child.instId));
            if (!child.children.empty()) {
                hierarchyTree_->AppendItem(ci, "...", -1, -1, new TreeInstData("", true));
            }
        }
        hierarchyTree_->Thaw();
        return;
    }

    auto* instData = dynamic_cast<TreeInstData*>(hierarchyTree_->GetItemData(item));
    if (!instData || instData->instId.empty()) {
        hierarchyTree_->Thaw();
        return;
    }
    const auto page = eda::rtl::HierarchyService::GetChildren(model, instData->instId, 0, 200);
    if (!page.rangeGroups.empty()) {
        for (const auto& rg : page.rangeGroups) {
            wxTreeItemId ri = hierarchyTree_->AppendItem(
                item, wxString::FromUTF8(rg.label), -1, -1,
                new TreeRangeData(instData->instId, rg.startIndex, rg.endIndex));
            hierarchyTree_->AppendItem(ri, "...", -1, -1, new TreeInstData("", true));
        }
    } else {
        for (const auto& child : page.items) {
            std::string label = child.instanceName;
            if (auto sit = model.specializations.find(child.specId);
                sit != model.specializations.end()) {
                label += " : " + sit->second.displayName;
            }
            if (child.isBlackbox) label += " [blackbox]";
            wxTreeItemId ci = hierarchyTree_->AppendItem(
                item, wxString::FromUTF8(label), -1, -1, new TreeInstData(child.instId));
            if (!child.children.empty()) {
                hierarchyTree_->AppendItem(ci, "...", -1, -1, new TreeInstData("", true));
            }
        }
    }
    hierarchyTree_->Thaw();
}

void RtlWorkbenchPanel::OnHierarchyActivated(wxTreeEvent& evt) {
    if (!projectService_) return;
    auto* data = dynamic_cast<TreeInstData*>(hierarchyTree_->GetItemData(evt.GetItem()));
    if (!data || data->instId.empty()) return;
    if (navigator_.JumpToPath(projectService_->Model(), data->instId)) {
        RebuildScene();
        PopulateSignalsList();
        UpdateBreadcrumbUi();
    }
}

void RtlWorkbenchPanel::PopulateModulesTree() {
    modulesTree_->Freeze();
    modulesTree_->DeleteAllItems();
    if (!projectService_) {
        modulesTree_->Thaw();
        return;
    }
    const auto& model = projectService_->Model();
    wxTreeItemId root = modulesTree_->AddRoot("Module Definitions");
    for (const auto& kv : model.defsByName) {
        for (const auto& did : kv.second) {
            const auto& def = model.definitions.at(did);
            auto insts = eda::rtl::HierarchyService::GetInstancesOfDef(model, did);
            std::string label = def.name + " (" + std::to_string(insts.size()) + " insts)";
            if (def.isBlackbox) label += " [blackbox]";
            if (def.hasDuplicateConflict) label += " [DUP]";
            wxTreeItemId modItem = modulesTree_->AppendItem(root, wxString::FromUTF8(label));
            for (const auto& inst : insts) {
                modulesTree_->AppendItem(modItem, wxString::FromUTF8(inst.hierPath), -1, -1,
                                         new TreeInstData(inst.instId));
            }
        }
    }
    modulesTree_->Expand(root);
    modulesTree_->Thaw();
}

void RtlWorkbenchPanel::OnModuleTreeActivated(wxTreeEvent& evt) {
    if (!projectService_) return;
    auto* data = dynamic_cast<TreeInstData*>(modulesTree_->GetItemData(evt.GetItem()));
    if (!data || data->instId.empty()) return;
    if (navigator_.JumpToPath(projectService_->Model(), data->instId)) {
        RebuildScene();
        PopulateSignalsList();
        UpdateBreadcrumbUi();
    }
}

void RtlWorkbenchPanel::PopulateSignalsList() {
    signalsList_->Freeze();
    signalsList_->DeleteAllItems();
    currentSignals_.clear();
    if (!projectService_) {
        signalsList_->Thaw();
        return;
    }
    const auto* cur = navigator_.Current();
    if (!cur) {
        signalsList_->Thaw();
        return;
    }
    currentSignals_ = eda::rtl::HierarchyService::GetSignalsOfInstance(
        projectService_->Model(), cur->instId, hasNetlist_ ? &netlistJson_ : nullptr);
    for (std::size_t i = 0; i < currentSignals_.size(); ++i) {
        const auto& s = currentSignals_[i];
        const long row = signalsList_->InsertItem(static_cast<long>(i), wxString::FromUTF8(s.name));
        const char* kindStr = "net";
        switch (s.kind) {
        case eda::rtl::InstanceSignalSummary::Kind::InputPort: kindStr = "input"; break;
        case eda::rtl::InstanceSignalSummary::Kind::OutputPort: kindStr = "output"; break;
        case eda::rtl::InstanceSignalSummary::Kind::InoutPort: kindStr = "inout"; break;
        case eda::rtl::InstanceSignalSummary::Kind::Register: kindStr = "reg"; break;
        case eda::rtl::InstanceSignalSummary::Kind::Memory: kindStr = "mem"; break;
        case eda::rtl::InstanceSignalSummary::Kind::InternalNet: kindStr = "wire"; break;
        }
        signalsList_->SetItem(row, 1, kindStr);
        signalsList_->SetItem(row, 2, s.width > 0 ? std::to_string(s.width) : "?");
    }
    signalsList_->Thaw();
}

void RtlWorkbenchPanel::OnSignalActivated(wxListEvent& evt) {
    const long idx = evt.GetIndex();
    if (idx < 0 || static_cast<std::size_t>(idx) >= currentSignals_.size()) return;
    const auto& s = currentSignals_[static_cast<std::size_t>(idx)];
    if (onNavigateSource_ && fileIdToAbsPath_.count(s.declFileId)) {
        onNavigateSource_(fileIdToAbsPath_[s.declFileId], 1, s.declStartByte);
    }
    RunTraceForSignal(s.name, eda::rtl::SignalTraceResult::Direction::Both);
}

void RtlWorkbenchPanel::RunTraceForSignal(const std::string& signalName,
                                          eda::rtl::SignalTraceResult::Direction dir) {
    if (!projectService_ || !hasNetlist_) {
        if (statusLabel_) {
            statusLabel_->SetLabel("Click 'Elaborate Netlist' for cross-module bit tracing");
        }
        return;
    }
    const auto* cur = navigator_.Current();
    if (!cur) return;
    eda::rtl::BitSliceRef target;
    target.instId = cur->instId;
    target.hierPath = cur->hierPath;
    target.signalName = signalName;
    target.fullWidth = 1;
    for (const auto& s : currentSignals_) {
        if (s.name == signalName && s.width > 1) {
            target.fullWidth = s.width;
            target.msb = s.width - 1;
            target.lsb = 0;
            break;
        }
    }

    lastTrace_ = eda::rtl::ConnectivityTraceService::TraceSignal(
        projectService_->Model(), netlistJson_, target, dir, true, 16, 256);

    traceList_->Freeze();
    traceList_->DeleteAllItems();
    for (std::size_t i = 0; i < lastTrace_.edges.size(); ++i) {
        const auto& e = lastTrace_.edges[i];
        const long row = traceList_->InsertItem(static_cast<long>(i), HopKindLabel(e.kind));
        traceList_->SetItem(row, 1, wxString::FromUTF8(FormatSlice(e.from)));
        traceList_->SetItem(row, 2, wxString::FromUTF8(FormatSlice(e.to)));
        traceList_->SetItem(row, 3, wxString::FromUTF8(e.viaLabel));
    }
    traceList_->Thaw();
    if (statusLabel_) {
        statusLabel_->SetLabel(wxString::Format(
            "Traced %lu hops", static_cast<unsigned long>(lastTrace_.edges.size())));
    }
}

void RtlWorkbenchPanel::OnTraceActivated(wxListEvent& evt) {
    if (!projectService_) return;
    const long idx = evt.GetIndex();
    if (idx < 0 || static_cast<std::size_t>(idx) >= lastTrace_.edges.size()) return;
    const auto& e = lastTrace_.edges[static_cast<std::size_t>(idx)];
    if (navigator_.JumpToPath(projectService_->Model(), e.from.instId)) {
        RebuildScene();
        PopulateSignalsList();
        UpdateBreadcrumbUi();
    }
    if (onNavigateSource_ && fileIdToAbsPath_.count(e.from.fileId)) {
        onNavigateSource_(fileIdToAbsPath_[e.from.fileId], e.from.declLine, 0);
    }
}

void RtlWorkbenchPanel::RebuildScene() {
    if (!projectService_) return;
    currentScene_ = eda::rtl::SemanticZoomProjector::BuildScene(
        projectService_->Model(), navigator_, zoomLevel_, hasNetlist_ ? &netlistJson_ : nullptr);
    if (canvas_) canvas_->SetScene(currentScene_, true);
}

void RtlWorkbenchPanel::UpdateBreadcrumbUi() {
    std::string text;
    const auto& bc = navigator_.Breadcrumb();
    for (std::size_t i = 0; i < bc.size(); ++i) {
        if (i > 0) text += "  >  ";
        text += bc[i].label;
    }
    if (breadcrumbLabel_) breadcrumbLabel_->SetLabel(wxString::FromUTF8(text));
    if (backBtn_) backBtn_->Enable(navigator_.CanGoBack());
    if (upBtn_) upBtn_->Enable(navigator_.CanGoUp());
}

void RtlWorkbenchPanel::FocusSourceLocation(const std::string& absFilePath, uint32_t byteOffset) {
    if (!projectService_) return;
    eda::rtl::FileId fid;
    for (const auto& f : projectService_->Model().files) {
        if (f.absolutePath == absFilePath) {
            fid = f.id;
            break;
        }
    }
    if (fid.empty()) return;
    const auto* cur = navigator_.Current();
    const auto matches = eda::rtl::ConnectivityTraceService::LocateSignalsFromSource(
        projectService_->Model(), fid, byteOffset,
        cur ? std::optional<eda::rtl::InstId>(cur->instId) : std::nullopt);
    if (!matches.empty() && navigator_.JumpToPath(projectService_->Model(), matches.front().instId)) {
        RebuildScene();
        PopulateSignalsList();
        UpdateBreadcrumbUi();
    }
}

void RtlWorkbenchPanel::RunAsyncElaboration() {
    if (!projectService_) return;
    const auto& model = projectService_->Model();
    std::string topName;
    for (const auto& t : model.topModules) {
        if (t.topId == model.activeTopId) {
            topName = t.moduleName;
            break;
        }
    }
    if (topName.empty()) return;

    if (cancelElab_) cancelElab_->store(true);
    cancelElab_ = std::make_shared<std::atomic<bool>>(false);
    const uint64_t gen = ++elabGeneration_;

    sigflow::rtl::ProjectConfig cfg;
    cfg.top = topName;
    cfg.include_dirs = model.compileConfig.includeDirs;
    for (const auto& d : model.compileConfig.defines) {
        cfg.defines.push_back(d.second.empty() ? d.first : (d.first + "=" + d.second));
    }
    cfg.passes = {"hierarchy -check -top " + topName, "proc", "memory_collect", "opt_clean"};
    cfg.assert_check = false;

    const auto reachable = projectService_->GetReachableFilesForActiveTop();
    std::unordered_map<std::string, const eda::rtl::SourceFileEntry*> byId;
    for (const auto& f : model.files) byId[f.id] = &f;

    std::vector<eda::rtl::FileId> feedFiles = reachable;
    if (feedFiles.empty()) {
        for (const auto& f : model.files) {
            if (f.enabled) feedFiles.push_back(f.id);
        }
    }
    for (const auto& fid : feedFiles) {
        auto it = byId.find(fid);
        if (it == byId.end()) continue;
        const auto* f = it->second;
        if (f->role == eda::rtl::SourceRole::Header) continue;
        if (f->language == eda::rtl::LanguageStd::SystemVerilog2012) cfg.systemverilog = true;
        std::ifstream in(eda::platform::PathFromUtf8(f->absolutePath), std::ios::binary);
        if (!in) continue;
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        cfg.sources.push_back({f->absolutePath, std::move(content), f->logicalPath, "source"});
    }

    if (statusLabel_) statusLabel_->SetLabel("Elaborating " + wxString::FromUTF8(topName) + "...");

    std::thread([this, cfg = std::move(cfg), topName, gen, alive = alive_,
                 cancel = cancelElab_]() mutable {
        cfg.cancelled = [cancel]() { return cancel && cancel->load(); };
        const auto res = sigflow::rtl::GenerateProject(cfg);
        if (!alive || !alive->load()) return;
        this->CallAfter([this, res, topName, gen, alive]() {
            if (!alive || !alive->load() || gen != elabGeneration_.load()) return;
            if (!res.ok) {
                if (statusLabel_) {
                    statusLabel_->SetLabel("Elaboration error: " + wxString::FromUTF8(res.diagnostics));
                }
                return;
            }
            try {
                netlistJson_ = eda::Json::parse(res.netlist_json);
                hasNetlist_ = true;
                elaboratedTop_ = topName;
                if (statusLabel_) statusLabel_->SetLabel("Elaborated: " + wxString::FromUTF8(topName));
                RebuildScene();
                PopulateSignalsList();
                if (interactiveMode_ || pendingEnterInteractive_) {
                    pendingEnterInteractive_ = false;
                    LoadSimulationFromCurrentNetlist();
                }
            } catch (const std::exception& e) {
                if (statusLabel_) statusLabel_->SetLabel(wxString::FromUTF8(e.what()));
            }
        });
    }).detach();
}

void RtlWorkbenchPanel::SetInteractiveMode(bool enabled) {
    interactiveMode_ = enabled;
    if (modeChoice_ && !timeTravelMode_) modeChoice_->SetSelection(enabled ? 1 : 0);
    if (resetSimBtn_) resetSimBtn_->Show(enabled);
    if (batchCheck_) batchCheck_->Show(enabled);
    if (applyBatchBtn_) applyBatchBtn_->Show(enabled);
    if (radixChoice_) radixChoice_->Show(enabled);
    if (engineChoice_) engineChoice_->Show(enabled);
    if (clockChoice_) clockChoice_->Show(enabled);
    if (stepClkBtn_) stepClkBtn_->Show(enabled);
    if (runNClkBtn_) runNClkBtn_->Show(enabled);
    if (stepTimeBtn_) stepTimeBtn_->Show(enabled);
    if (memInspectBtn_) memInspectBtn_->Show(enabled);
    Layout();

    if (!enabled) {
        pendingEnterInteractive_ = false;
        recentChangedSignals_.clear();
        flashTimer_.Stop();
        if (canvas_) canvas_->Refresh(false);
        return;
    }

    if (leftBook_ && leftBook_->GetPageCount() >= 4) {
        leftBook_->SetSelection(3); // Switch to Sim I/O tab
    }
    if (!hasNetlist_) {
        pendingEnterInteractive_ = true;
        RunAsyncElaboration();
        return;
    }
    LoadSimulationFromCurrentNetlist();
}

void RtlWorkbenchPanel::LoadSimulationFromCurrentNetlist() {
    if (!projectService_ || !hasNetlist_) return;
    std::string err;
    if (!simController_.LoadProjectNetlist(projectService_->Model(), netlistJson_,
                                           projectService_->Model().activeTopId, err)) {
        if (statusLabel_) statusLabel_->SetLabel("Sim load error: " + wxString::FromUTF8(err));
        return;
    }
    PopulateClockSelector();
    ApplySimStepResult(simController_.Reset(false));
}

void RtlWorkbenchPanel::ApplySimStepResult(const eda::sim::SimStepResult& res) {
    recentChangedSignals_.clear();
    for (const auto& ch : res.changes) {
        if (!ch.signalId.empty()) recentChangedSignals_.insert(ch.signalId);
    }
    if (!recentChangedSignals_.empty()) {
        flashTimer_.StartOnce(450);
    }

    if (statusLabel_) {
        std::string msg = "[" + simController_.Profile().backendId + "] " +
                          std::to_string(res.totalCycles) + " cyc / " +
                          std::to_string(res.simTimePs) + " ps (" +
                          std::to_string(res.changes.size()) + " chg)";
        if (!res.warnings.empty()) {
            msg += " [" + res.warnings.front() + "]";
        }
        statusLabel_->SetLabel(wxString::FromUTF8(msg));
    }
    RefreshTimeSliderRange();
    RefreshSimIoLists();
    if (canvas_) canvas_->Refresh(false);
}

void RtlWorkbenchPanel::RefreshSimIoLists() {
    if (!simInputsList_ || !simOutputsList_) return;
    simInputsList_->Freeze();
    simInputsList_->DeleteAllItems();
    simTopInputs_.clear();

    simOutputsList_->Freeze();
    simOutputsList_->DeleteAllItems();
    simTopOutputs_.clear();
    simWatches_.clear();

    if (simController_.IsLoaded()) {
        simTopInputs_ = simController_.TopInputs();
        for (std::size_t i = 0; i < simTopInputs_.size(); ++i) {
            const auto& p = simTopInputs_[i];
            const long row = simInputsList_->InsertItem(static_cast<long>(i), wxString::FromUTF8(p.name));
            simInputsList_->SetItem(row, 1, std::to_string(p.width));
            const auto obs = simController_.ReadSignalValue(p.signalId);
            simInputsList_->SetItem(row, 2, wxString::FromUTF8(
                obs.status == eda::sim::ObservationStatus::Observed
                    ? obs.value.Format(simRadix_)
                    : std::string("?")));
        }

        simTopOutputs_ = simController_.TopOutputs();
        long rowIdx = 0;
        for (const auto& p : simTopOutputs_) {
            const long row = simOutputsList_->InsertItem(rowIdx++, wxString::FromUTF8(p.name));
            simOutputsList_->SetItem(row, 1, "OUT");
            const auto obs = simController_.ReadSignalValue(p.signalId);
            simOutputsList_->SetItem(row, 2, wxString::FromUTF8(
                obs.status == eda::sim::ObservationStatus::Observed
                    ? obs.value.Format(simRadix_)
                    : std::string("?")));
        }

        simWatches_ = simController_.GetWatches();
        for (const auto& w : simWatches_) {
            const long row = simOutputsList_->InsertItem(rowIdx++, wxString::FromUTF8(w.signalId));
            simOutputsList_->SetItem(row, 1, "WATCH");
            simOutputsList_->SetItem(row, 2, wxString::FromUTF8(w.currentValue.Format(simRadix_)));
        }
    }

    simInputsList_->Thaw();
    simOutputsList_->Thaw();
}

void RtlWorkbenchPanel::EditInputSignalValue(const eda::rtl::SignalId& sigId,
                                             const std::string& displayName,
                                             uint32_t width) {
    if (!simController_.IsLoaded()) return;
    if (width <= 1 && !batchStageMode_) {
        ApplySimStepResult(simController_.ToggleInputBitAndEval(sigId, 0));
        return;
    }

    const auto curObs = simController_.ReadSignalValue(sigId);
    const std::string curTxt = (curObs.status == eda::sim::ObservationStatus::Observed)
                                   ? curObs.value.Format(simRadix_)
                                   : std::string("0");
    const wxString prompt = wxString::FromUTF8(
        "Enter " + std::to_string(width) + "-bit value for " + displayName +
        " (e.g. 8'hFF, 4'b10x1, 42):");
    const wxString entered = wxGetTextFromUser(prompt, "Set Input Signal",
                                               wxString::FromUTF8(curTxt), this);
    if (entered.IsEmpty()) return;

    const auto parsed = eda::sim::SimValue::ParseLiteral(entered.ToStdString(wxConvUTF8), width);
    if (!parsed.has_value()) {
        wxMessageBox("Invalid 4-state literal format.", "Signal Edit", wxOK | wxICON_WARNING, this);
        return;
    }

    if (batchStageMode_) {
        simController_.StageInput(sigId, *parsed);
        if (statusLabel_) {
            statusLabel_->SetLabel("Staged " + wxString::FromUTF8(displayName) + " = " +
                                   wxString::FromUTF8(parsed->Format(simRadix_)));
        }
        return;
    }
    ApplySimStepResult(simController_.SetInputAndEval(sigId, *parsed));
}

eda::sim::ObservedSignalValue RtlWorkbenchPanel::QueryBoundaryPortValue(
    const eda::rtl::BoundaryPortAnchor& bp) const {
    const auto* cur = navigator_.Current();
    if (!cur || !simController_.IsLoaded()) return {};
    const std::string sid = "sig:" + cur->instId + ":" + bp.localPortName;
    if (timeTravelMode_) return simController_.ReadSignalAtTime(sid, playheadTimePs_);
    return simController_.ReadSignalValue(sid);
}

eda::rtl::SignalId RtlWorkbenchPanel::ResolveEdgeSignalId(
    const eda::rtl::SemanticWireEdge& edge) const {
    const auto* cur = navigator_.Current();
    if (!cur) return {};
    if (edge.fromNode == "__boundary_in__" && !edge.fromPort.empty()) {
        return "sig:" + cur->instId + ":" + edge.fromPort;
    }
    if (edge.toNode == "__boundary_out__" && !edge.toPort.empty()) {
        return "sig:" + cur->instId + ":" + edge.toPort;
    }
    for (const auto& n : currentScene_.nodes) {
        if (n.nodeId == edge.fromNode && !n.instId.empty() && !edge.fromPort.empty()) {
            return "sig:" + n.instId + ":" + edge.fromPort;
        }
    }
    if (!edge.label.empty()) {
        return "sig:" + cur->instId + ":" + edge.label;
    }
    return {};
}

eda::sim::ObservedSignalValue RtlWorkbenchPanel::QueryEdgeValue(
    const eda::rtl::SemanticWireEdge& edge) const {
    if (!simController_.IsLoaded()) return {};
    const std::string sid = ResolveEdgeSignalId(edge);
    if (sid.empty()) return {};
    if (timeTravelMode_) return simController_.ReadSignalAtTime(sid, playheadTimePs_);
    return simController_.ReadSignalValue(sid);
}

void RtlWorkbenchPanel::OnBoundaryPortClickedInteractive(const eda::rtl::BoundaryPortAnchor& bp) {
    if (!projectService_ || !simController_.IsLoaded()) return;
    const auto* cur = navigator_.Current();
    if (!cur) return;

    // Top-level root input port toggles or edits directly; internal instance input offers Force
    const auto& model = projectService_->Model();
    auto topIt = model.topRoots.find(model.activeTopId);
    const bool isTopRoot = (topIt != model.topRoots.end() && topIt->second == cur->instId);
    const eda::rtl::SignalId sigId = "sig:" + cur->instId + ":" + bp.localPortName;
    if (isTopRoot) {
        EditInputSignalValue(sigId, bp.localPortName,
                             bp.width > 0 ? static_cast<uint32_t>(bp.width) : 1u);
    } else {
        RunTraceForSignal(bp.localPortName, eda::rtl::SignalTraceResult::Direction::Both);
    }
}

void RtlWorkbenchPanel::OnSignalRightClick(wxListEvent& evt) {
    const long idx = evt.GetIndex();
    if (idx < 0 || static_cast<std::size_t>(idx) >= currentSignals_.size()) return;
    const auto& s = currentSignals_[static_cast<std::size_t>(idx)];
    const auto* cur = navigator_.Current();
    if (!cur) return;
    const eda::rtl::SignalId sigId = "sig:" + cur->instId + ":" + s.name;

    wxMenu menu;
    enum { ID_TRACE = 1001, ID_WATCH = 1002, ID_FORCE = 1003, ID_RELEASE = 1004 };
    menu.Append(ID_TRACE, "Trace Signal");
    if (interactiveMode_ && simController_.IsLoaded()) {
        menu.Append(ID_WATCH, "Add to Watch List");
        menu.Append(ID_FORCE, "Force Value...");
        menu.Append(ID_RELEASE, "Release Force");
    }
    const int choice = GetPopupMenuSelectionFromUser(menu);
    if (choice == ID_TRACE) {
        RunTraceForSignal(s.name, eda::rtl::SignalTraceResult::Direction::Both);
    } else if (choice == ID_WATCH) {
        simController_.AddWatch(sigId, simRadix_);
        RefreshTimeSliderRange();
    RefreshSimIoLists();
        if (leftBook_ && leftBook_->GetPageCount() >= 4) leftBook_->SetSelection(3);
    } else if (choice == ID_FORCE) {
        const uint32_t w = (s.width > 0) ? static_cast<uint32_t>(s.width) : 1u;
        const wxString entered = wxGetTextFromUser(
            wxString::FromUTF8("Force " + s.name + " (" + std::to_string(w) + " bits):"),
            "Force Signal", "0", this);
        if (!entered.IsEmpty()) {
            if (auto v = eda::sim::SimValue::ParseLiteral(entered.ToStdString(wxConvUTF8), w)) {
                ApplySimStepResult(simController_.ForceSignalAndEval(sigId, *v));
            }
        }
    } else if (choice == ID_RELEASE) {
        ApplySimStepResult(simController_.ReleaseSignalAndEval(sigId));
    }
}

void RtlWorkbenchPanel::OnSimInputActivated(wxListEvent& evt) {
    const long idx = evt.GetIndex();
    if (idx < 0 || static_cast<std::size_t>(idx) >= simTopInputs_.size()) return;
    const auto& p = simTopInputs_[static_cast<std::size_t>(idx)];
    EditInputSignalValue(p.signalId, p.name, p.width);
}

void RtlWorkbenchPanel::OnSimOutputActivated(wxListEvent& evt) {
    const long idx = evt.GetIndex();
    if (idx < 0) return;
    const std::size_t uIdx = static_cast<std::size_t>(idx);
    if (uIdx < simTopOutputs_.size()) {
        RunTraceForSignal(simTopOutputs_[uIdx].name, eda::rtl::SignalTraceResult::Direction::Drivers);
        return;
    }
    const std::size_t wIdx = uIdx - simTopOutputs_.size();
    if (wIdx < simWatches_.size()) {
        simController_.RemoveWatch(simWatches_[wIdx].signalId);
        RefreshTimeSliderRange();
    RefreshSimIoLists();
    }
}

void RtlWorkbenchPanel::OnFlashTimer(wxTimerEvent&) {
    recentChangedSignals_.clear();
    if (canvas_) canvas_->Refresh(false);
}

void RtlWorkbenchPanel::PopulateClockSelector() {
    if (!clockChoice_) return;
    clockChoice_->Clear();
    simClockSignals_.clear();
    if (!simController_.IsLoaded()) return;

    const auto detected = simController_.DetectedClocks();
    const auto inputs = simController_.TopInputs();
    for (const auto& sid : detected) {
        for (const auto& p : inputs) {
            if (p.signalId == sid) {
                clockChoice_->Append(wxString::FromUTF8(p.name));
                simClockSignals_.push_back(sid);
                break;
            }
        }
    }
    for (const auto& p : inputs) {
        if (p.width == 1 &&
            std::find(simClockSignals_.begin(), simClockSignals_.end(), p.signalId) ==
                simClockSignals_.end()) {
            clockChoice_->Append(wxString::FromUTF8(p.name));
            simClockSignals_.push_back(p.signalId);
        }
    }
    if (clockChoice_->GetCount() > 0) clockChoice_->SetSelection(0);
}

void RtlWorkbenchPanel::OnEngineChanged() {
    if (!engineChoice_ || !projectService_ || !hasNetlist_) return;
    const int targetIdx = engineChoice_->GetSelection();
    if (targetIdx == activeEngineIdx_ || targetIdx == wxNOT_FOUND) return;

    std::unique_ptr<eda::sim::ISimulationBackend> nextBackend;
    if (targetIdx == 0) nextBackend = std::make_unique<eda::sim::RtlilNetlistSim>();
    else if (targetIdx == 1) nextBackend = std::make_unique<eda::sim::CxxrtlSimBackend>();
    else nextBackend = std::make_unique<eda::sim::VerilatorSimBackend>();

    if (targetIdx != 0) {
        const auto xz = simController_.CollectXZCoercionSignals();
        if (!xz.empty()) {
            std::string list;
            for (std::size_t i = 0; i < xz.size() && i < 8; ++i) list += "\n  - " + xz[i];
            if (xz.size() > 8) list += "\n  ... (+" + std::to_string(xz.size() - 8) + " more)";
            const int ans = wxMessageBox(
                wxString::FromUTF8(
                    "X_TO_2STATE_COERCION: Switching to a 2-state compiled backend will coerce "
                    "unknown (X/Z) signals to 0:" + list + "\n\nContinue?"),
                "Semantic Domain Disclosure", wxYES_NO | wxICON_WARNING, this);
            if (ans != wxYES) {
                engineChoice_->SetSelection(activeEngineIdx_);
                return;
            }
        }
    }

    if (statusLabel_) statusLabel_->SetLabel("Compiling / loading backend...");
    std::string err;
    std::vector<std::string> warnings;
    if (!simController_.SwitchBackend(std::move(nextBackend), projectService_->Model(),
                                      netlistJson_, projectService_->Model().activeTopId,
                                      err, warnings)) {
        engineChoice_->SetSelection(activeEngineIdx_);
        wxMessageBox(wxString::FromUTF8(err), "Backend Switch Failed", wxOK | wxICON_ERROR, this);
        return;
    }
    activeEngineIdx_ = targetIdx;
    PopulateClockSelector();
    RefreshTimeSliderRange();
    RefreshSimIoLists();
    if (canvas_) canvas_->Refresh(false);
    if (statusLabel_) {
        std::string msg = "Active Engine: " + simController_.Profile().backendId;
        if (!warnings.empty()) msg += " [" + warnings.front() + "]";
        statusLabel_->SetLabel(wxString::FromUTF8(msg));
    }
}

void RtlWorkbenchPanel::OnStepClockCycles(uint64_t cycles) {
    if (!simController_.IsLoaded() || !clockChoice_) return;
    const int sel = clockChoice_->GetSelection();
    if (sel == wxNOT_FOUND || static_cast<std::size_t>(sel) >= simClockSignals_.size()) {
        wxMessageBox("No 1-bit clock port available to step.", "Clock Step", wxOK | wxICON_INFORMATION, this);
        return;
    }
    ApplySimStepResult(simController_.StepClockCycles(simClockSignals_[static_cast<std::size_t>(sel)], cycles));
}

void RtlWorkbenchPanel::OnOpenMemoryInspector() {
    if (!simController_.IsLoaded()) return;
    const auto mems = simController_.ListMemories();
    if (mems.empty()) {
        wxMessageBox("No RAM/ROM ($mem_v2) instances found in current netlist.",
                     "Memory Inspector", wxOK | wxICON_INFORMATION, this);
        return;
    }

    wxDialog dlg(this, wxID_ANY, "Memory Inspector", wxDefaultPosition, wxSize(480, 380));
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    auto* memChoice = new wxChoice(&dlg, wxID_ANY);
    for (const auto& m : mems) {
        memChoice->Append(wxString::FromUTF8(
            m.hierName + " (" + std::to_string(m.size) + " x " + std::to_string(m.width) + "b)"));
    }
    memChoice->SetSelection(0);
    sizer->Add(memChoice, 0, wxEXPAND | wxALL, 6);

    auto* list = new wxListCtrl(&dlg, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                wxLC_REPORT | wxLC_SINGLE_SEL);
    list->AppendColumn("Addr", wxLIST_FORMAT_LEFT, 90);
    list->AppendColumn("Value (Hex)", wxLIST_FORMAT_LEFT, 180);
    list->AppendColumn("Value (Bin)", wxLIST_FORMAT_LEFT, 180);
    sizer->Add(list, 1, wxEXPAND | wxLEFT | wxRIGHT, 6);

    auto populate = [&]() {
        list->DeleteAllItems();
        const int idx = memChoice->GetSelection();
        if (idx < 0 || static_cast<std::size_t>(idx) >= mems.size()) return;
        const auto& m = mems[static_cast<std::size_t>(idx)];
        const uint32_t showCount = static_cast<uint32_t>(std::min<uint64_t>(m.size, 256));
        const auto words = simController_.ReadMemorySlice(m.memHandle, m.offset, showCount);
        for (uint32_t i = 0; i < words.size(); ++i) {
            const long r = list->InsertItem(static_cast<long>(i), std::to_string(m.offset + i));
            list->SetItem(r, 1, wxString::FromUTF8(words[i].Format(eda::sim::SimRadix::Hex)));
            list->SetItem(r, 2, wxString::FromUTF8(words[i].Format(eda::sim::SimRadix::Binary)));
        }
    };
    populate();

    memChoice->Bind(wxEVT_CHOICE, [&](wxCommandEvent&) { populate(); });
    list->Bind(wxEVT_LIST_ITEM_ACTIVATED, [&](wxListEvent& evt) {
        const int idx = memChoice->GetSelection();
        if (idx < 0 || static_cast<std::size_t>(idx) >= mems.size()) return;
        const auto& m = mems[static_cast<std::size_t>(idx)];
        const uint64_t addr = m.offset + static_cast<uint64_t>(evt.GetIndex());
        const wxString entered = wxGetTextFromUser(
            wxString::FromUTF8("New value at addr " + std::to_string(addr) + ":"),
            "Edit Memory Word", "0", &dlg);
        if (entered.IsEmpty()) return;
        if (auto v = eda::sim::SimValue::ParseLiteral(entered.ToStdString(wxConvUTF8), m.width)) {
            if (simController_.WriteMemoryWord(m.memHandle, addr, *v)) {
                populate();
                RefreshTimeSliderRange();
    RefreshSimIoLists();
                if (canvas_) canvas_->Refresh(false);
            }
        }
    });

    auto* closeBtn = new wxButton(&dlg, wxID_CLOSE, "Close");
    closeBtn->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { dlg.EndModal(wxID_CLOSE); });
    sizer->Add(closeBtn, 0, wxALIGN_RIGHT | wxALL, 6);
    dlg.SetSizer(sizer);
    dlg.ShowModal();
}

void RtlWorkbenchPanel::SetTimeTravelMode(bool enabled) {
    timeTravelMode_ = enabled;
    if (timeSlider_) timeSlider_->Show(enabled);
    if (timeLabel_) timeLabel_->Show(enabled);
    if (impactConeBtn_) impactConeBtn_->Show(enabled);
    Layout();

    if (!enabled) {
        impactConeSignals_.clear();
        if (canvas_) canvas_->Refresh(false);
        return;
    }

    if (!simController_.IsLoaded() && hasNetlist_) {
        LoadSimulationFromCurrentNetlist();
    }
    RefreshTimeSliderRange();
    if (canvas_) canvas_->Refresh(false);
}

void RtlWorkbenchPanel::RefreshTimeSliderRange() {
    if (!timeSlider_ || !timeLabel_) return;
    const uint64_t maxPs = simController_.MaxRecordedTimePs();
    const int maxTicks = static_cast<int>(std::max<uint64_t>(1, maxPs / 1000ULL));
    timeSlider_->SetRange(0, maxTicks);
    if (playheadTimePs_ > maxPs) playheadTimePs_ = maxPs;
    timeSlider_->SetValue(static_cast<int>(playheadTimePs_ / 1000ULL));
    timeLabel_->SetLabel(wxString::FromUTF8("t = " + std::to_string(playheadTimePs_) + " ps"));
}

void RtlWorkbenchPanel::RunBackwardImpactCone(const std::string& signalName) {
    if (!projectService_ || !hasNetlist_ || !simController_.IsLoaded()) return;
    const auto* cur = navigator_.Current();
    if (!cur) return;

    eda::sim::BackwardImpactConeRequest req;
    req.mismatchSignal.instId = cur->instId;
    req.mismatchSignal.hierPath = cur->hierPath;
    req.mismatchSignal.signalName = signalName;
    req.mismatchTimePs = playheadTimePs_;
    req.clockPeriodPs = 10000;

    const auto cone = eda::sim::BackwardImpactConeService::Analyze(
        projectService_->Model(), &netlistJson_, req,
        [this](const eda::rtl::SignalId& sid, uint64_t tPs) {
            return simController_.ReadSignalAtTime(sid, tPs);
        });

    impactConeSignals_.clear();
    for (const auto& kv : cone.nodeValuesAtTime) {
        impactConeSignals_.insert(kv.first);
    }

    if (traceList_) {
        traceList_->Freeze();
        traceList_->DeleteAllItems();
        lastTrace_.edges = cone.activeEdges;
        for (std::size_t i = 0; i < cone.activeEdges.size(); ++i) {
            const auto& e = cone.activeEdges[i];
            const long row = traceList_->InsertItem(static_cast<long>(i), HopKindLabel(e.kind));
            traceList_->SetItem(row, 1, wxString::FromUTF8(FormatSlice(e.from)));
            traceList_->SetItem(row, 2, wxString::FromUTF8(FormatSlice(e.to)));
            traceList_->SetItem(row, 3, wxString::FromUTF8(e.viaLabel));
        }
        traceList_->Thaw();
    }

    if (!cone.activeRtlLines.empty() && onNavigateSource_) {
        const auto& sp = cone.activeRtlLines.front();
        if (fileIdToAbsPath_.count(sp.fileId)) {
            onNavigateSource_(fileIdToAbsPath_[sp.fileId], sp.line, 0);
        }
    }
    if (statusLabel_) {
        statusLabel_->SetLabel(wxString::FromUTF8(
            "Impact Cone @ " + std::to_string(playheadTimePs_) + " ps: " +
            std::to_string(cone.activeEdges.size()) + " edges, " +
            std::to_string(cone.prunedBranches.size()) + " pruned"));
    }
    if (canvas_) canvas_->Refresh(false);
}

struct RtlWorkbenchHandle {
    std::unique_ptr<eda::rtl::RtlProjectService> service;
    RtlWorkbenchPanel* panel = nullptr;
};

std::unique_ptr<RtlWorkbenchHandle> CreateRtlWorkbenchHandle(
    wxWindow* parent, RtlSourceNavigateCallback onNavigateSource) {
    auto handle = std::make_unique<RtlWorkbenchHandle>();
    handle->service = std::make_unique<eda::rtl::RtlProjectService>();
    handle->panel = new RtlWorkbenchPanel(parent);
    handle->panel->SetProjectService(handle->service.get());
    if (onNavigateSource) {
        handle->panel->SetSourceNavigateCallback(std::move(onNavigateSource));
    }
    return handle;
}

void DestroyRtlWorkbenchHandle(RtlWorkbenchHandle* handle) {
    delete handle;
}

wxPanel* GetRtlWorkbenchPanel(RtlWorkbenchHandle* handle) {
    return handle ? handle->panel : nullptr;
}

bool OpenRtlWorkbenchProject(RtlWorkbenchHandle* handle, const std::string& projectFile, std::string& outErr) {
    if (!handle || !handle->service) {
        outErr = "Workbench service unavailable";
        return false;
    }
    if (!handle->service->OpenProject(projectFile, outErr)) return false;
    handle->service->ReindexIncremental();
    if (handle->panel) handle->panel->RefreshFromProject();
    return true;
}

bool ImportRtlWorkbenchFiles(RtlWorkbenchHandle* handle,
                             const std::string& defaultRoot,
                             const std::vector<std::string>& files,
                             bool createIfEmpty,
                             std::string& outErr) {
    if (!handle || !handle->service || files.empty()) return false;
    if (createIfEmpty || handle->service->Model().rootDir.empty()) {
        const std::filesystem::path root = defaultRoot.empty()
            ? std::filesystem::u8path(files.front()).parent_path()
            : std::filesystem::u8path(defaultRoot);
        const std::string projFile = (root / "sigflow.project").string();
        if (!handle->service->CreateEmptyProject(root.string(), projFile, outErr)) {
            handle->service->OpenProject(projFile, outErr);
        }
    }
    if (!handle->service->ImportFiles(files, eda::rtl::SourceRole::Design, outErr)) return false;
    handle->service->ReindexIncremental();
    if (handle->panel) handle->panel->RefreshFromProject();
    return true;
}

bool ImportRtlWorkbenchFilelist(RtlWorkbenchHandle* handle,
                                const std::string& flistPath,
                                std::string& outErr) {
    if (!handle || !handle->service || flistPath.empty()) return false;
    if (handle->service->Model().rootDir.empty()) {
        const std::filesystem::path root = std::filesystem::u8path(flistPath).parent_path();
        handle->service->CreateEmptyProject(root.string(), (root / "sigflow.project").string(), outErr);
    }
    if (!handle->service->ImportFilelist(flistPath, outErr)) return false;
    handle->service->ReindexIncremental();
    if (handle->panel) handle->panel->RefreshFromProject();
    return true;
}

} // namespace sigflow::workbench

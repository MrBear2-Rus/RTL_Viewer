#pragma once

#include "eda-rtl-project/ConnectivityTraceService.h"
#include "eda-rtl-project/HierarchyService.h"
#include "eda-rtl-project/RtlProjectService.h"
#include "eda-rtl-project/SemanticZoomProjector.h"
#include "eda-rtl-sim/BackwardImpactCone.h"
#include "eda-rtl-sim/SimulationSessionController.h"
#include "eda/api/Types.h"

#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/listctrl.h>
#include <wx/notebook.h>
#include <wx/panel.h>
#include <wx/slider.h>
#include <wx/splitter.h>
#include <wx/stattext.h>
#include <wx/timer.h>
#include <wx/treectrl.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sigflow::workbench {

class SemanticSceneCanvas;

// Embedded Multi-RTL Hierarchical Workbench (Phase 2).
// Hosts:
// - Top bar: Active Top selector, P0 Semantic Zoom selector (L0-L3), Back/Up, Elaborate
// - Left: Hierarchy (lazy), Modules (Def -> All Instances), Signals
// - Center: SemanticSceneCanvas (persistent external boundary ports + L0-L3 zoom + drill-down)
// - Bottom/Right: Cross-module bit-accurate Signal Trace list
class RtlWorkbenchPanel final : public wxPanel {
public:
    using SourceNavigateCallback =
        std::function<void(const std::string& absFilePath, uint32_t line, uint32_t byteOffset)>;

    explicit RtlWorkbenchPanel(wxWindow* parent);
    ~RtlWorkbenchPanel() override;

    void SetProjectService(eda::rtl::RtlProjectService* service);
    void RefreshFromProject();
    void SetSourceNavigateCallback(SourceNavigateCallback cb);
    void FocusSourceLocation(const std::string& absFilePath, uint32_t byteOffset);

    void RunAsyncElaboration();

private:
    friend class SemanticSceneCanvas;

    void BuildUi();
    void ReapplyTheme();
    void PopulateTopSelector();
    void PopulateHierarchyTree();
    void PopulateModulesTree();
    void PopulateSignalsList();
    void RebuildScene();
    void UpdateBreadcrumbUi();
    void RunTraceForSignal(const std::string& signalName,
                           eda::rtl::SignalTraceResult::Direction dir);

    // Phase 3 Interactive Simulation helpers
    void SetInteractiveMode(bool enabled);
    void LoadSimulationFromCurrentNetlist();
    void RefreshSimIoLists();
    void ApplySimStepResult(const eda::sim::SimStepResult& res);
    void EditInputSignalValue(const eda::rtl::SignalId& sigId,
                              const std::string& displayName,
                              uint32_t width);
    eda::sim::ObservedSignalValue QueryBoundaryPortValue(
        const eda::rtl::BoundaryPortAnchor& bp) const;
    eda::rtl::SignalId ResolveEdgeSignalId(const eda::rtl::SemanticWireEdge& edge) const;
    eda::sim::ObservedSignalValue QueryEdgeValue(
        const eda::rtl::SemanticWireEdge& edge) const;
    void OnBoundaryPortClickedInteractive(const eda::rtl::BoundaryPortAnchor& bp);
    void PopulateClockSelector();
    void OnEngineChanged();
    void OnStepClockCycles(uint64_t cycles);
    void OnOpenMemoryInspector();
    void SetTimeTravelMode(bool enabled);
    void RefreshTimeSliderRange();
    void RunBackwardImpactCone(const std::string& signalName);

    void OnHierarchyExpanding(wxTreeEvent& evt);
    void OnHierarchyActivated(wxTreeEvent& evt);
    void OnModuleTreeActivated(wxTreeEvent& evt);
    void OnSignalActivated(wxListEvent& evt);
    void OnSignalRightClick(wxListEvent& evt);
    void OnTraceActivated(wxListEvent& evt);
    void OnSimInputActivated(wxListEvent& evt);
    void OnSimOutputActivated(wxListEvent& evt);
    void OnFlashTimer(wxTimerEvent& evt);

    eda::rtl::RtlProjectService* projectService_ = nullptr;
    eda::rtl::HierarchyNavigator navigator_;
    eda::rtl::SemanticZoomLevel zoomLevel_ = eda::rtl::SemanticZoomLevel::L0_ProjectSystem;
    bool userSelectedZoom_ = false;

    eda::Json netlistJson_;
    bool hasNetlist_ = false;
    std::string elaboratedTop_;
    std::atomic<uint64_t> elabGeneration_{0};
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<std::atomic<bool>> cancelElab_;

    eda::rtl::SemanticViewScene currentScene_;
    eda::rtl::SignalTraceResult lastTrace_;
    SourceNavigateCallback onNavigateSource_;

    // Phase 3 Interactive Simulation state
    eda::sim::SimulationSessionController simController_;
    bool interactiveMode_ = false;
    bool pendingEnterInteractive_ = false;
    bool batchStageMode_ = false;
    eda::sim::SimRadix simRadix_ = eda::sim::SimRadix::Hex;
    std::unordered_set<eda::rtl::SignalId> recentChangedSignals_;
    std::vector<eda::sim::SimPortEntry> simTopInputs_;
    std::vector<eda::sim::SimPortEntry> simTopOutputs_;
    std::vector<eda::sim::WatchEntry> simWatches_;
    std::vector<eda::rtl::SignalId> simClockSignals_;
    int activeEngineIdx_ = 0; // 0=RTLIL, 1=CXXRTL, 2=Verilator
    bool timeTravelMode_ = false;
    uint64_t playheadTimePs_ = 0;
    std::unordered_set<eda::rtl::SignalId> impactConeSignals_;
    wxTimer flashTimer_;

    wxChoice* topChoice_ = nullptr;
    wxChoice* zoomChoice_ = nullptr;
    wxChoice* modeChoice_ = nullptr;
    wxChoice* engineChoice_ = nullptr;
    wxChoice* clockChoice_ = nullptr;
    wxChoice* radixChoice_ = nullptr;
    wxButton* backBtn_ = nullptr;
    wxButton* upBtn_ = nullptr;
    wxButton* elabBtn_ = nullptr;
    wxButton* resetSimBtn_ = nullptr;
    wxButton* stepClkBtn_ = nullptr;
    wxButton* runNClkBtn_ = nullptr;
    wxButton* stepTimeBtn_ = nullptr;
    wxButton* memInspectBtn_ = nullptr;
    wxButton* impactConeBtn_ = nullptr;
    wxSlider* timeSlider_ = nullptr;
    wxStaticText* timeLabel_ = nullptr;
    wxButton* applyBatchBtn_ = nullptr;
    wxCheckBox* batchCheck_ = nullptr;
    wxStaticText* breadcrumbLabel_ = nullptr;
    wxStaticText* statusLabel_ = nullptr;

    wxNotebook* leftBook_ = nullptr;
    wxTreeCtrl* hierarchyTree_ = nullptr;
    wxTreeCtrl* modulesTree_ = nullptr;
    wxListCtrl* signalsList_ = nullptr;
    wxPanel* simIoPanel_ = nullptr;
    wxListCtrl* simInputsList_ = nullptr;
    wxListCtrl* simOutputsList_ = nullptr;
    wxListCtrl* traceList_ = nullptr;
    SemanticSceneCanvas* canvas_ = nullptr;

    std::vector<eda::rtl::InstanceSignalSummary> currentSignals_;
    std::unordered_map<std::string, std::string> fileIdToAbsPath_;
};

} // namespace sigflow::workbench

// sg_editor_frame.cpp — the single-graph page: frame, save page and CLI bridge.
//
// The GUI owns no semantics.  Every gesture from SgCanvas becomes an edit
// operation that this frame forwards to the C++ editing CLI (tools/graph-edit-cpp/
// graph-edit-cli.exe); the frame renders what comes back.  Ctrl+S builds a candidate,
// shows the semantic change groups / RTL diff / verification, and commits only
// the selected groups — the commit is refused unless the core's verification
// says the candidate is ready (there is no bypass in this UI).
#include "sg_editor.h"
#include "graph_edit/analysis_cli.h"
#include "graph_edit/u2_session.h"
#include "graph_edit/session_store.h"
#include "graph_edit/support.h"
#if defined(SIGFLOW_RTL_VIEWER_WXGL)
// performance U9.2: the wxGL prototype, compiled only with -DSIGFLOW_RTL_VIEWER_WXGL=ON.
#include "sg_gl_canvas.h"
#endif

#include <wx/splitter.h>
#include <wx/notebook.h>
#include <wx/dialog.h>
#include <wx/checklst.h>
#include <wx/choicdlg.h>
#include <wx/log.h>

#include <cctype>
#include <chrono>
#include <thread>
#include <set>

// Menu command ids for the T8.3 view-only operations (kept out of wxID_HIGHEST's
// stock range so they cannot collide with the standard commands).
namespace {
const int ID_SG_FIND = wxID_HIGHEST + 101;
const int ID_SG_COLLAPSE = wxID_HIGHEST + 102;
const int ID_SG_EXPAND = wxID_HIGHEST + 103;
const int ID_SG_BUS = wxID_HIGHEST + 104;
const int ID_SG_FANIN = wxID_HIGHEST + 105;
const int ID_SG_FANOUT = wxID_HIGHEST + 106;
const int ID_SG_HIGHLIGHT_OFF = wxID_HIGHEST + 107;
const int ID_SG_PLACE_MODULE = wxID_HIGHEST + 108;
const int ID_SG_EXTRACT = wxID_HIGHEST + 109;
const int ID_SG_CROSS_PASTE = wxID_HIGHEST + 110;
const int ID_SG_BIND_PORT = wxID_HIGHEST + 111;
const int ID_SG_REPLACE_SOURCE = wxID_HIGHEST + 112;

std::string SgLower(const std::string& text) {
    std::string out = text;
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

// Run the graph-edit CLI synchronously *without* wxExecute.
//
// wxExecute(wxEXEC_SYNC) disables the application's windows while the child
// runs, so a keystroke pressed in that window is discarded by Windows instead
// of being queued (two quick Ctrl+Z presses then lose one undo).  Creating the
// child ourselves and waiting on its handle keeps the frame enabled: keys are
// queued by the OS and delivered when the command returns, so no user input is
// dropped.  stdout/stderr are still captured for the error messages.
bool SgRunChildProcess(const std::wstring& commandLine, std::string* output,
                       long* exitCode) {
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    HANDLE readPipe = nullptr, writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &attributes, 0)) return false;
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    startup.hStdOutput = writePipe;
    startup.hStdError = writePipe;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION info{};
    std::vector<wchar_t> buffer(commandLine.begin(), commandLine.end());
    buffer.push_back(L'\0');
    const BOOL started = CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                                        &info);
    CloseHandle(writePipe);
    if (!started) {
        CloseHandle(readPipe);
        return false;
    }
    std::string collected;
    char chunk[4096];
    DWORD available = 0;
    for (;;) {
        if (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) &&
            available) {
            DWORD got = 0;
            if (ReadFile(readPipe, chunk, sizeof(chunk) - 1, &got, nullptr) && got) {
                collected.append(chunk, got);
                continue;
            }
        }
        if (WaitForSingleObject(info.hProcess, 15) == WAIT_OBJECT_0) {
            while (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) &&
                   available) {
                DWORD got = 0;
                if (!ReadFile(readPipe, chunk, sizeof(chunk) - 1, &got, nullptr) || !got)
                    break;
                collected.append(chunk, got);
            }
            break;
        }
    }
    DWORD code = 0;
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    CloseHandle(info.hThread);
    CloseHandle(readPipe);
    if (exitCode) *exitCode = static_cast<long>(code);
    if (output) *output = collected;
    return true;
}
}  // namespace

// --------------------------------------------------------------------------- //
// performance U9.2: the canvas frame benchmark
//
// The plan asks for frame p95/p99 at frozen sizes and for "the work of a local change to scale
// with the changed region, not the design".  Both need a large graph *and* repeatable frames.
// The end-to-end path gives neither today: opening 202 objects already costs 33 s, and driving
// frames with a real mouse is not reproducible.  So this mode loads a layout document straight
// into the canvas and moves the camera from code.  It is measurement scaffolding: it draws
// through the shipping paint path, and it is only reachable when SGRAPH_PERF_BENCH_LAYOUT is set.
// --------------------------------------------------------------------------- //
bool SgView::LoadBenchLayout(const std::string& path) {
    const std::string text = SgReadFile(path);
    if (text.empty()) {
        SetStatus(SgFromUtf8("bench: cannot read " + path));
        return false;
    }
    const sgjson document = sgjson::parse(text, nullptr, false);
    if (document.is_discarded() || !document.is_object() || !document.contains("defs")) {
        SetStatus(SgFromUtf8("bench: " + path + " is not a layout document"));
        return false;
    }
    LoadLayoutFromJson(document);
    if (layout_.definitions.empty()) {
        SetStatus("bench: the layout has no definitions");
        return false;
    }
    currentDefinition_ = layout_.definitions.count(layout_.top) != 0
                             ? layout_.top
                             : layout_.definitions.begin()->first;
    // The canvas takes node *labels* from the semantic graph, not from the layout, so a bare
    // layout would draw anonymous boxes and understate the text cost.  Synthesising the names is
    // part of the fixture, and it is stated as such in the report.
    sgjson instances = sgjson::array();
    int index = 0;
    for (const auto& item : layout_.definitions[currentDefinition_].nodes) {
        instances.push_back({{"id", item.first},
                             {"name", item.second.name.empty() ? "u" + std::to_string(index)
                                                               : item.second.name},
                             {"parent", currentDefinition_},
                             {"module_ref", item.second.module}});
        ++index;
    }
    // The definitions array lets the benchmark drive a real hierarchy switch: EnterDefinition
    // looks the target up here, exactly as it does for a project opened by the CLI.
    sgjson definitions = sgjson::array();
    for (const auto& pair : layout_.definitions) {
        definitions.push_back({{"id", pair.first}, {"name", pair.second.name}});
    }
    state_ = {{"revision", 0},
              {"definitions", definitions},
              {"graph", {{"instances", instances},
                         {"cells", sgjson::array()},
                         {"ports", sgjson::array()},
                         {"connections", sgjson::array()}}},
              {"issues", sgjson::array()}};
    AttachNames();
    loaded_ = true;
    canvas_->SetLayout(layout_, currentDefinition_);
    canvas_->ResetView();
    RefreshIssues();
    return true;
}

// The measurement itself, factored out so the acceptance run can ask for the same numbers without
// going through a file: one implementation, two callers.
// One frame through the active backend: the GL arm packs the same DrawBatch the wx arm draws, so
// both measure the same scene.  Factored out because the inspection shot ("hold") needs the same
// routing after the camera has been reset to a known scale.
void SgView::BenchPaint() {
#if defined(SIGFLOW_RTL_VIEWER_WXGL)
    if (glCanvas_ != nullptr) {
        sigflow::graph_edit::perf::DrawBatch batch;
        std::vector<sigflow::graph_edit::perf::TextRequest> texts;
        canvas_->BuildBatch(&batch);
        canvas_->BuildTexts(&texts);
        SgTrace("BenchPaint: gl batch=" + std::to_string(batch.Size()) + " texts=" +
                std::to_string(texts.size()) + " nodes=" + std::to_string(canvas_->NodeCount()) +
                " edges=" + std::to_string(canvas_->EdgeCount()));
        // A GL surface cannot be captured with PrintWindow or BitBlt, so the only way to look at
        // what it drew is to read the framebuffer inside the paint that follows.
        if (const char* shot = std::getenv("SGRAPH_PERF_GL_SHOT"); shot && *shot) {
            glCanvas_->SaveNextFrame(shot);
        }
        static std::uint64_t revision = 0;
        glCanvas_->SetScene(sgviewer::gl::Pack(batch, ++revision));
        glCanvas_->SetTexts(texts);
        glCanvas_->Refresh();
        glCanvas_->Update();
        return;
    }
#endif
    SgTrace("BenchPaint: wx");
    canvas_->Refresh();
    canvas_->Update();
}

sgjson SgView::MeasureFrames(int frames) {
    using clock = std::chrono::steady_clock;
    std::vector<double> frameMs;
    frameMs.reserve(static_cast<std::size_t>(frames));
    // The GL arm packs the same DrawBatch the wx arm draws, so both measure the same scene.
    sigflow::graph_edit::perf::DrawBatch batch;
    std::vector<sigflow::graph_edit::perf::TextRequest> texts;
    std::uint64_t batchRevision = 0;
    sgjson glStats = sgjson::object();
    const auto paintOnce = [&]() {
#if defined(SIGFLOW_RTL_VIEWER_WXGL)
        if (glCanvas_ != nullptr) {
            canvas_->BuildBatch(&batch);
            canvas_->BuildTexts(&texts);
            glCanvas_->SetScene(sgviewer::gl::Pack(batch, ++batchRevision));
            glCanvas_->SetTexts(texts);
            glCanvas_->Refresh();
            glCanvas_->Update();
            return;
        }
#endif
        canvas_->Refresh();
        canvas_->Update();
    };    const bool glArm = glCanvas_ != nullptr;
    // Warm up on a couple of frames first: the first paint after a layout change legitimately
    // pays for glyph and graphics-context setup, and folding that into p50 would hide the frame
    // cost this benchmark exists to report.  The warm-up is reported separately.
    for (int warm = 0; warm < 2; ++warm) {
        canvas_->BenchCamera(warm == 0 ? 1.0 : -1.0, 0.0, 0.0);
        paintOnce();
    }
    int drawnLast = 0;
    int culledLast = 0;
    int paintedFrames = 0;
    std::vector<double> drawnPerFrame;
    drawnPerFrame.reserve(static_cast<std::size_t>(frames));
    for (int frame = 0; frame < frames; ++frame) {
        // A repeatable camera path: pan on every frame, and sweep the zoom twice so the LOD
        // thresholds are crossed (that is where "merge detail when zoomed out" has to hold).
        const double phase = static_cast<double>(frame) / static_cast<double>(frames);
        const double dx = (frame % 2 == 0) ? 6.0 : -6.0;
        const double dy = (frame % 3 == 0) ? 3.0 : -3.0;
        double targetScale = 0.35 + 1.30 * (0.5 - 0.5 * std::cos(4.0 * 3.14159265358979 * phase));
        // SGRAPH_PERF_BENCH_SCALE pins the zoom instead of sweeping it, which is how the worst case
        // (a very zoomed-out view with thousands of boxes on screen) is measured rather than
        // guessed at.
        if (const char* pinned = std::getenv("SGRAPH_PERF_BENCH_SCALE"); pinned && *pinned) {
            const double value = std::atof(pinned);
            if (value > 0.0) targetScale = value;
        }
        canvas_->BenchCamera(dx, dy, targetScale);
        const clock::time_point start = clock::now();
        paintOnce();
        const clock::time_point end = clock::now();
        frameMs.push_back(std::chrono::duration<double, std::milli>(end - start).count());
        // The item count is the batch size on the GL arm (nothing else knows what was drawn) and
        // the canvas's own frame stats on the wx arm; both mean "items handed to the backend".
        const int items = glArm ? static_cast<int>(batch.Size())
                                : canvas_->LastFrame().drawn_items;
        drawnLast = items;
        culledLast = canvas_->LastFrame().culled ? 1 : 0;
        drawnPerFrame.push_back(static_cast<double>(items));
        if (items > 0) ++paintedFrames;
    }
#if defined(SIGFLOW_RTL_VIEWER_WXGL)
    if (glCanvas_ != nullptr) {
        const std::string stats = glCanvas_->StatsJson();
        glStats = sgjson::parse(stats, nullptr, false);
        if (glStats.is_discarded()) glStats = sgjson::object();
    }
#endif

    std::vector<double> sorted = frameMs;
    std::sort(sorted.begin(), sorted.end());
    std::vector<double> sortedDrawn = drawnPerFrame;
    std::sort(sortedDrawn.begin(), sortedDrawn.end());
    auto pick = [](const std::vector<double>& data, double p) {
        if (data.empty()) return 0.0;
        const std::size_t index = static_cast<std::size_t>(
            std::ceil(p * static_cast<double>(data.size()))) - 1;
        return data[std::min(index, data.size() - 1)];
    };
    auto percentile = [&sorted, &pick](double p) { return pick(sorted, p); };
    double sum = 0.0;
    for (const double value : frameMs) sum += value;

    const sgjson report = {
        {"schema", "sigflow.ir/perf-bench/1"},
        {"frames", frames},
        // Which renderer produced these numbers: the verified wxGraphicsContext path, or the wxGL
        // prototype fed from the same DrawBatch.
        {"backend", glArm ? "gl" : "wx"},
        {"gl", glStats},
        // A minimised or fully obscured window does not paint: Refresh()+Update() then returns in
        // microseconds and a naive report would publish "p50 = 0.00 ms" as a result.  That is a
        // fabricated number, so the report says whether it measured anything at all and the
        // reader is expected to discard runs with valid=false.
        {"painted_frames", paintedFrames},
        {"valid", paintedFrames == frames},
        {"invalid_reason", paintedFrames == frames
                               ? std::string()
                               : "the canvas did not paint on " +
                                     std::to_string(frames - paintedFrames) +
                                     " frame(s): a minimised or fully covered window measures "
                                     "nothing, not zero"},
        {"objects", canvas_->NodeCount()},
        {"edges", canvas_->EdgeCount()},
        {"visible_only", sigflow::graph_edit::perf::VisibleOnly()},
        {"lod_text_min_scale", sigflow::graph_edit::perf::LodTextMinScale()},
        {"lod_detail_min_scale", sigflow::graph_edit::perf::LodDetailMinScale()},
        {"max_draw_items", sigflow::graph_edit::perf::MaxDrawItems()},
        {"frame_ms", {{"p50", percentile(0.50)},
                      {"p95", percentile(0.95)},
                      {"p99", percentile(0.99)},
                      {"max", sorted.empty() ? 0.0 : sorted.back()},
                      {"mean", frameMs.empty() ? 0.0 : sum / static_cast<double>(frameMs.size())}}},
        {"drawn_items_last_frame", drawnLast},
        // Per-frame drawn counts, so a p95 frame time can be traced to the number of items that
        // frame actually drew instead of being an unexplained outlier.
        {"drawn_items", {{"p50", pick(sortedDrawn, 0.50)},
                         {"p95", pick(sortedDrawn, 0.95)},
                         {"max", sortedDrawn.empty() ? 0.0 : sortedDrawn.back()}}},
        {"culled", culledLast != 0},
        {"index", canvas_->IndexStatsJson()},
        // Drawing-call counts per frame, for attributing a frame's cost when a knob that removes
        // work makes the frame slower (implementation note §3.11).
        {"paint_counters", sgjson::parse(canvas_->PaintCountersJson(), nullptr, false)},
        {"paint_sections", sgjson::parse(canvas_->PaintSectionsJson(), nullptr, false)},
        {"note", "frames are Refresh()+Update() on the shipping paint path; the camera is moved "
                 "from code, so no mouse is involved.  Node labels are synthesised by the bench "
                 "fixture because a bare layout carries no names."}};
    return report;
}

void SgView::RunFrameBench(int frames, const std::string& outPath) {
    const sgjson report = MeasureFrames(frames);
    if (!SgWriteFile(outPath, report.dump(2))) {
        SetStatus(SgFromUtf8("bench: cannot write " + outPath));
        return;
    }
    const sgjson& frameMs = report["frame_ms"];
    SetStatus(SgFromUtf8("bench: " + std::to_string(frames) + " frames, p95 " +
                         std::to_string(frameMs.value("p95", 0.0)) + " ms -> " + outPath));
}

// --------------------------------------------------------------------------- //
// performance U9.2: the damaged-region benchmark
//
// A partial repaint is only a win if it is also *correct*: if the union of damaged rectangles
// misses a pixel, that pixel keeps the previous frame's colour and nothing in a timing number
// would show it.  Comparing against a full repaint of the identical scene is the only check that
// can be automated, so it is the check that runs.
// --------------------------------------------------------------------------- //
wxBitmap SgView::CaptureCanvas() {
    const wxSize size = canvas_->GetClientSize();
    wxBitmap bitmap(std::max(1, size.x), std::max(1, size.y));
    wxMemoryDC memory(bitmap);
    wxClientDC client(canvas_);
    memory.Blit(0, 0, bitmap.GetWidth(), bitmap.GetHeight(), &client, 0, 0);
    memory.SelectObject(wxNullBitmap);
    return bitmap;
}

sgjson SgView::MeasureDamage(int frames, bool forceFull) {
    using clock = std::chrono::steady_clock;
    // A known camera, so the dragged node is on screen and the damage rects are meaningful.
    canvas_->ResetView();
    canvas_->Refresh();
    canvas_->Update();

    // The node to drag: the first one in the definition, or SGRAPH_PERF_BENCH_NODE when the
    // fixture's ordering is not what the caller wants to move.
    std::string nodeId;
    if (const char* wanted = std::getenv("SGRAPH_PERF_BENCH_NODE"); wanted && *wanted) {
        nodeId = wanted;
    }
    if (nodeId.empty()) {
        if (const SgDefinitionLayout* definition = canvas_->CurrentDefinition())
            if (!definition->nodes.empty()) nodeId = definition->nodes.begin()->first;
    }
    if (nodeId.empty()) {
        SetStatus("bench: no node to drag");
        return sgjson::object();
    }

    const wxBitmap before = CaptureCanvas();
    std::vector<double> stepMs;
    stepMs.reserve(static_cast<std::size_t>(frames));
    double damageArea = 0.0;
    int fullRepaints = 0;
    for (int frame = 0; frame < frames; ++frame) {
        const clock::time_point start = clock::now();
        // A small diagonal step, alternating, so the node stays inside the viewport and both the
        // old and the new position are damaged every step.
        const double dx = (frame % 2 == 0) ? 4.0 : -4.0;
        const double dy = (frame % 3 == 0) ? 2.0 : -2.0;
        const double area = canvas_->BenchDragBy(nodeId, dx, dy);
        if (area <= 0.0) ++fullRepaints;
        damageArea += area;
        if (forceFull) canvas_->Refresh();
        canvas_->Update();   // process the RefreshRect calls now, so the pixels are real
        const clock::time_point end = clock::now();
        stepMs.push_back(std::chrono::duration<double, std::milli>(end - start).count());
    }
    const wxBitmap partial = CaptureCanvas();

    // The same scene, repainted in full.  Anything the damaged repaint missed shows up here.
    canvas_->Refresh();
    canvas_->Update();
    const wxBitmap full = CaptureCanvas();

    const auto differing = [](const wxBitmap& a, const wxBitmap& b) -> long {
        if (a.GetWidth() != b.GetWidth() || a.GetHeight() != b.GetHeight()) return -1;
        const wxImage left = a.ConvertToImage();
        const wxImage right = b.ConvertToImage();
        if (!left.IsOk() || !right.IsOk()) return -2;
        const unsigned char* leftData = left.GetData();
        const unsigned char* rightData = right.GetData();
        const std::size_t pixels = static_cast<std::size_t>(left.GetWidth()) *
                                   static_cast<std::size_t>(left.GetHeight());
        long count = 0;
        for (std::size_t index = 0; index < pixels; ++index) {
            const std::size_t at = index * 3u;
            if (leftData[at] != rightData[at] || leftData[at + 1] != rightData[at + 1] ||
                leftData[at + 2] != rightData[at + 2]) {
                ++count;
            }
        }
        return count;
    };
    const long missed = differing(partial, full);
    // Sanity: the scene really did change, otherwise "no difference" would be trivially true.
    const long sceneChanged = differing(before, full);

    std::vector<double> sorted = stepMs;
    std::sort(sorted.begin(), sorted.end());
    auto pick = [](const std::vector<double>& data, double p) {
        if (data.empty()) return 0.0;
        const std::size_t index = static_cast<std::size_t>(
            std::ceil(p * static_cast<double>(data.size()))) - 1;
        return data[std::min(index, data.size() - 1)];
    };
    // Does a merge window have anything to do?  Issue 20 damage requests without Update() and then
    // one Update(): if the platform already coalesces them into a single paint, a timer would only
    // add latency and the plan's "merged refresh" is a no-op here.
    long coalesceSteps = 0;
    long coalescePaints = -1;
    {
        const sgjson before = sgjson::parse(canvas_->PaintSectionsJson(), nullptr, false);
        const long framesBefore = before.value("frames", 0L);
        for (int step = 0; step < 20; ++step) {
            canvas_->BenchDragBy(nodeId, 0.5, 0.25);
            ++coalesceSteps;
        }
        canvas_->Update();
        const sgjson after = sgjson::parse(canvas_->PaintSectionsJson(), nullptr, false);
        coalescePaints = after.value("frames", 0L) - framesBefore;
    }
    const wxSize size = canvas_->GetClientSize();
    const double clientArea = static_cast<double>(std::max(1, size.x)) *
                              static_cast<double>(std::max(1, size.y));
    const sgjson report = {
        {"schema", "sigflow.ir/perf-damage/1"},
        {"frames", frames},
        {"node", nodeId},
        {"client_area_px", clientArea},
        {"damage_area_px_total", damageArea},
        {"damage_area_px_mean", frames > 0 ? damageArea / frames : 0.0},
        {"damage_fraction", clientArea > 0 ? (damageArea / frames) / clientArea : 0.0},
        {"full_repaint_fallbacks", fullRepaints},
        {"coalesce_steps", coalesceSteps},
        {"coalesce_paints", coalescePaints},
        {"arm", forceFull ? "full" : "damaged"},
        {"step_ms", {{"p50", pick(sorted, 0.50)}, {"p95", pick(sorted, 0.95)},
                     {"max", sorted.empty() ? 0.0 : sorted.back()}}},
        // The proof: partial-vs-full after the same scene.  0 is the only acceptable value.
        {"missed_pixels", missed},
        {"scene_changed_pixels", sceneChanged},
        {"correct", missed == 0 && sceneChanged > 0},
        {"note", "partial = damaged RefreshRect calls processed; full = one Refresh() of the same "
                 "scene.  missed_pixels must be 0, and scene_changed_pixels must be > 0 or the "
                 "comparison proved nothing."}};
    return report;
}

void SgView::RunDamageBench(int frames, const std::string& outPath) {
    const bool forceFull = std::getenv("SGRAPH_PERF_BENCH_DAMAGE_FULL") != nullptr;
    const sgjson report = MeasureDamage(frames, forceFull);
    if (!SgWriteFile(outPath, report.dump(2))) {
        SetStatus(SgFromUtf8("damage bench: cannot write " + outPath));
        return;
    }
    SetStatus(SgFromUtf8("damage bench: missed " +
                         std::to_string(report.value("missed_pixels", -1L)) + " px, step p50 " +
                         std::to_string(report["step_ms"].value("p50", 0.0)) + " ms -> " +
                         outPath));
}

// --------------------------------------------------------------------------- //
// performance U9.2: does a hierarchy switch keep the camera?
//
// The plan asks for the viewport, collapse flags, selection and positions to survive a hierarchy
// switch and a graph refresh "by reliable identity".  The camera is the part that used to be
// thrown away (EnterDefinition called ResetView), and it is the one a user notices immediately.
// This bench arranges a specific camera and selection, enters a sub-definition through the same
// function the double-click uses, comes back, and compares the numbers - a drift of one pixel would
// be invisible in a screenshot but shows up here as a difference.
// --------------------------------------------------------------------------- //
void SgView::RunDefinitionBench(const std::string& outPath) {
    if (!layout_.definitions.count(currentDefinition_)) {
        SetStatus("bench: no definition loaded");
        return;
    }
    // Find a box that expands into another definition the way a double-click would.
    std::string instanceId;
    std::string targetName;
    for (const auto& node : layout_.definitions[currentDefinition_].nodes) {
        if (node.second.module.empty()) continue;
        for (const auto& pair : layout_.definitions) {
            if (pair.second.name == node.second.module && pair.first != currentDefinition_) {
                instanceId = node.first;
                targetName = node.second.module;
                break;
            }
        }
        if (!instanceId.empty()) break;
    }
    if (instanceId.empty()) {
        SetStatus("bench: the fixture has no nested definition to enter");
        return;
    }

    // A camera the user could have arranged, and a selection that will not survive the switch.
    canvas_->BenchCamera(37.0, -19.0, 1.35);
    canvas_->SelectNode(instanceId);
    // Collapse is kept in the canvas by node id, so it is expected to survive both the switch and
    // the refresh; the report records it instead of asserting it.
    canvas_->CollapseSelected();
    canvas_->Refresh();
    canvas_->Update();
    const sgjson before = sgjson::parse(canvas_->ViewStateJson(), nullptr, false);
    const sgjson topDefinition = before.is_object() ? before.value("definition", sgjson())
                                                    : sgjson();

    const std::string parentDefinition = currentDefinition_;
    EnterDefinition(instanceId);
    canvas_->Update();
    const sgjson entered = sgjson::parse(canvas_->ViewStateJson(), nullptr, false);

    GoUp();
    canvas_->Update();
    const sgjson after = sgjson::parse(canvas_->ViewStateJson(), nullptr, false);

    // The other half of the plan's sentence: a *graph refresh* (what AdoptResult does after an
    // edit) must keep the same things.  It goes through SetLayout with the same layout document,
    // so that is exactly what is exercised here.
    canvas_->SetLayout(layout_, currentDefinition_);
    canvas_->Update();
    const sgjson refreshed = sgjson::parse(canvas_->ViewStateJson(), nullptr, false);

    const auto number = [](const sgjson& object, const char* key) {
        if (!object.is_object()) return 0.0;
        return object.value(key, 0.0);
    };
    const bool enteredSomething = entered.is_object() &&
                                  entered.value("definition", std::string()) != parentDefinition;
    const bool cameBack = after.is_object() &&
                          after.value("definition", std::string()) == parentDefinition;
    const double scaleDrift = std::abs(number(after, "scale") - number(before, "scale"));
    const double panDrift = std::max(std::abs(number(after, "offset_x") - number(before, "offset_x")),
                                     std::abs(number(after, "offset_y") - number(before, "offset_y")));
    const double refreshScaleDrift =
        std::abs(number(refreshed, "scale") - number(before, "scale"));
    const double refreshPanDrift =
        std::max(std::abs(number(refreshed, "offset_x") - number(before, "offset_x")),
                 std::abs(number(refreshed, "offset_y") - number(before, "offset_y")));
    // Entering must also keep the camera *at that moment*, not only round-trip.
    const double enteredScaleDrift =
        std::abs(number(entered, "scale") - number(before, "scale"));
    const double enteredPanDrift =
        std::max(std::abs(number(entered, "offset_x") - number(before, "offset_x")),
                 std::abs(number(entered, "offset_y") - number(before, "offset_y")));
    const sgjson report = {
        {"schema", "sigflow.ir/perf-definition/1"},
        {"instance", instanceId},
        {"target_definition", targetName},
        {"entered", enteredSomething},
        {"came_back", cameBack},
        {"before", before},
        {"entered_state", entered},
        {"after", after},
        // 1e-9, not 0: the camera is carried through two float round trips, and demanding
        // bit equality would fail on a value that is identical on screen.
        {"scale_drift", enteredScaleDrift},
        {"pan_drift_px", enteredPanDrift},
        {"scale_drift_after_round_trip", scaleDrift},
        {"pan_drift_after_round_trip_px", panDrift},
        // The selection is expected to be dropped *inside* the sub-definition (that id lives in the
        // parent) and restored on the way back, by node id.
        {"selection_restored",
         after.is_object() && before.is_object() &&
             after.value("selected", std::string()) == before.value("selected", std::string())},
        // Collapse lives in the canvas by node id (collapsed_), so one collapsed node before the
        // round trip means one collapsed node after it.
        {"collapse_preserved",
         before.is_object() && after.is_object() &&
             before.value("collapsed", 0) > 0 &&
             after.value("collapsed", 0) == before.value("collapsed", 0)},
        {"refresh_state", refreshed},
        {"refresh_scale_drift", refreshScaleDrift},
        {"refresh_pan_drift_px", refreshPanDrift},
        {"refresh_preserved",
         refreshed.is_object() && before.is_object() && refreshScaleDrift < 1e-9 &&
             refreshPanDrift < 1e-9 &&
             refreshed.value("selected", std::string()) == before.value("selected", std::string()) &&
             refreshed.value("collapsed", 0) == before.value("collapsed", 0)},
        {"correct", enteredSomething && cameBack && enteredScaleDrift < 1e-9 &&
                        enteredPanDrift < 1e-9 && scaleDrift < 1e-9 && panDrift < 1e-9 &&
                        after.is_object() && before.is_object() &&
                        after.value("selected", std::string()) ==
                            before.value("selected", std::string()) &&
                        after.value("collapsed", 0) == before.value("collapsed", 0) &&
                        refreshScaleDrift < 1e-9 && refreshPanDrift < 1e-9 &&
                        refreshed.is_object() &&
                        refreshed.value("selected", std::string()) ==
                            before.value("selected", std::string()) &&
                        refreshed.value("collapsed", 0) == before.value("collapsed", 0)},
        {"note", "entered_state is captured while inside the sub-definition: if the camera is "
                 "reset on entry, that is where the drift appears, not in the round trip.  The "
                 "selection is expected to disappear inside and to come back by node id."}};
    if (!SgWriteFile(outPath, report.dump(2))) {
        SetStatus(SgFromUtf8("definition bench: cannot write " + outPath));
        return;
    }
    SetStatus(SgFromUtf8("definition bench: entered " + targetName +
                         (report.value("correct", false) ? ", camera kept" : ", CAMERA MOVED")));
}

// --------------------------------------------------------------------------- //
// performance U9.2: the consolidated acceptance
//
// The plan's §4 bullet 7 asks for eight scenarios, a comparison of incremental against full, and a
// record of redrawn area, frame p95/p99, memory, stalls and cache hits, at more than one DPI and
// window size.  Half of that can be driven from code and half cannot (it needs a mouse, or an edit
// that costs a CLI round trip).  This runs the drivable half at three window sizes and writes down
// the other half with the reason, so the report is a checklist with an honest status rather than a
// summary that quietly skips what it did not do.
// --------------------------------------------------------------------------- //
void SgView::RunAcceptance(const std::string& outPath) {
    struct Size {
        const char* name;
        int width;
        int height;
    };
    const Size sizes[] = {{"800x600", 800, 600}, {"1400x900", 1400, 900},
                          {"1920x1080", 1920, 1080}};
    sgjson scenarios = sgjson::array();
    bool allOk = true;
    std::string draggedNode;
    // The GL prototype repaints its whole surface; damaged regions are a wx-path feature.  Skipping
    // the scenario is the honest option - running it would read the hidden wx canvas and report a
    // failure that is an artefact of the harness, not of the code.
    const bool glArm = glCanvas_ != nullptr;
    for (const Size& size : sizes) {
        canvas_->SetSize(wxSize(size.width, size.height));
        if (wxWindow* parent = canvas_->GetParent()) parent->Layout();
        canvas_->Refresh();
        canvas_->Update();

        // (a) frame cost under a moving camera
        const sgjson frames = MeasureFrames(40);
        const double frameP95 = frames["frame_ms"].value("p95", 0.0);
        const double frameP50 = frames["frame_ms"].value("p50", 0.0);
        const bool framesValid = frames.value("valid", false);
        // The plan's budget table is indexed by *design* size (small/medium vs large), not by how
        // many items happen to be on screen, so the tier comes from the object count.  Judging by
        // drawn items made the same run flip between the two budgets, which is not a measurement.
        const double budget = frames.value("objects", 0) <= 1000 ? 16.7 : 33.0;
        const bool framesOk = framesValid && frameP95 <= budget;
        allOk = allOk && framesOk;
        scenarios.push_back({{"size", size.name},
                             {"scenario", "frame_cost"},
                             {"p50_ms", frameP50},
                             {"p95_ms", frameP95},
                             {"p99_ms", frames["frame_ms"].value("p99", 0.0)},
                             {"drawn_p95", frames["drawn_items"].value("p95", 0.0)},
                             {"budget_ms", budget},
                             {"valid", framesValid},
                             {"ok", framesOk}});

        // (b) damaged repaint: correctness and cost
        if (glArm) {
            scenarios.push_back({{"size", size.name},
                                 {"scenario", "damaged_repaint"},
                                 {"skipped", true},
                                 {"reason", "the GL prototype repaints the whole surface"}});
        } else {
            const sgjson damage = MeasureDamage(24, false);
            const bool damageOk = damage.is_object() && damage.value("correct", false);
            allOk = allOk && damageOk;
            scenarios.push_back({{"size", size.name},
                                 {"scenario", "damaged_repaint"},
                                 {"step_p50_ms", damage["step_ms"].value("p50", 0.0)},
                                 {"step_p95_ms", damage["step_ms"].value("p95", 0.0)},
                                 {"missed_pixels", damage.value("missed_pixels", -1L)},
                                 {"damage_fraction", damage.value("damage_fraction", 0.0)},
                                 {"ok", damageOk}});
            if (draggedNode.empty()) draggedNode = damage.value("node", std::string());
        }

        // (c) the index followed the move.  The node is named here rather than taken from the
        // damage report, so the scenario runs even when damaged_repaint was skipped.
        if (draggedNode.empty()) draggedNode = canvas_->BenchFirstNodeId();
        if (!draggedNode.empty()) {
            const sgjson hit = sgjson::parse(canvas_->HitTestProbeJson(draggedNode), nullptr, false);
            const bool hitOk = hit.is_object() && hit.value("correct", false);
            allOk = allOk && hitOk;
            scenarios.push_back({{"size", size.name},
                                 {"scenario", "hit_after_incremental_move"},
                                 {"node", draggedNode},
                                 {"hit", hit.value("hit", std::string())},
                                 {"ok", hitOk}});
        }
    }

    // (d) a wire that crosses the viewport while both endpoints are outside it.  This one replaces
    // the layout, so it runs last; the fixture is written from code so the corpus does not need a
    // special file.
    bool longEdgeOk = false;
    bool longEdgeRan = false;
    sgjson longEdgeDetail = sgjson::object();
    {
        const sgfs::path fixture = sgfs::path(workDir_) / "accept-longedge.json";
        const std::string document =
            R"({"schema":"sigflow.ir/layout/1","top":"def0","defs":{"def0":{"name":"longedge",)"
            R"("width":5200,"height":200,"nodes":{)"
            R"("left":{"kind":"port","x":-2000,"y":40,"w":120,"h":60,"pins":{"out":{"side":"left","width":1,"x":-2000,"y":70}}},)"
            R"("right":{"kind":"port","x":3000,"y":40,"w":120,"h":60,"pins":{"in":{"side":"left","width":1,"x":3000,"y":70}}}},)"
            R"("edges":[{"id":"span","net":"spanning","width":8,)";
            std::string json = std::string(document) +
                               R"("from":{"owner":"left","pin":"out","x":-1880,"y":70},)"
                               R"("to":{"owner":"right","pin":"in","x":3000,"y":70}}]}}})";
        if (SgWriteFile(fixture.string(), json) && LoadBenchLayout(fixture.string())) {
            canvas_->SetSize(wxSize(800, 600));
            if (wxWindow* parent = canvas_->GetParent()) parent->Layout();
            canvas_->ResetView();
            canvas_->BenchCamera(0.0, 0.0, 0.35);   // 800 px shows ~2285 graph units
            canvas_->Refresh();
            canvas_->Update();
            const sgjson index = sgjson::parse(canvas_->IndexStatsJson(), nullptr, false);
            const int visibleEdges = index.value("visible_edges", 0);
            const int visibleNodes = index.value("visible_nodes", 0);
            longEdgeRan = true;
            // Both endpoints sit at x = -2000 and x = +3000 while the viewport shows x in roughly
            // [-57, 2228], so "the edge is kept although no endpoint is visible" is exactly what
            // this asserts - the plan's "边穿越视口而端点在外仍可见".
            longEdgeOk = visibleEdges >= 1 && visibleNodes == 0;
            longEdgeDetail = {{"visible_edges", visibleEdges},
                              {"visible_nodes", visibleNodes},
                              {"scale", 0.35},
                              {"width_units_shown", 800.0 / 0.35},
                              {"endpoints_units", {-2000.0, 3000.0}}};
        }
    }
    allOk = allOk && longEdgeOk;
    scenarios.push_back({{"size", "800x600"},
                         {"scenario", "wire_crossing_viewport"},
                         {"detail", longEdgeDetail},
                         {"ran", longEdgeRan},
                         {"ok", longEdgeOk}});

    const sgjson report = {
        {"schema", "sigflow.ir/perf-acceptance/1"},
        {"scenarios", scenarios},
        {"all_ok", allOk},
        // What this harness cannot do.  Written down rather than omitted: the plan's bullet 7 lists
        // these, and a report that only contains what passed is a sales document.
        {"not_covered",
         {{{"scenario", "batch paste / local wiring / bus bit expansion"},
           {"reason", "needs a real edit, which costs a CLI round trip and a session; not driven "
                      "from code in this harness"}},
          {{"scenario", "high DPI"},
           {"reason", "changing the display scale factor is a system setting; the process would "
                      "have to be restarted under a different manifest.  Not tested."}},
          {{"scenario", "memory / cache-hit accounting"},
           {"reason", "frame RSS and cache counters are in the trace, not in this harness"}},
          {{"scenario", "interactive stalls during a CLI round trip"},
           {"reason", "requires the async bridge and a real project open (recorded once in "
                      "the implementation note, section 2.5)"}}}},
        {"note", "frame_cost compares p95 against 16.7 ms for a design of up to 1000 objects and "
                 "33 ms above that, because the plan's budget table is indexed by design size; "
                 "damaged_repaint requires missed_pixels == 0 against a full repaint; "
                 "hit_after_incremental_move asks the index where the node is after a drag; "
                 "wire_crossing_viewport requires an edge to survive with no endpoint on screen."}};
    if (!SgWriteFile(outPath, report.dump(2))) {
        SetStatus(SgFromUtf8("acceptance: cannot write " + outPath));
        return;
    }
    SetStatus(SgFromUtf8(std::string("acceptance: ") + (allOk ? "all covered scenarios passed"
                                                             : "SOME SCENARIOS FAILED") +
                         " -> " + outPath));
}

// --------------------------------------------------------------------------- //
// performance U9.2 / plan §4.6: the cost of one layout swap
//
// The plan asks to "avoid a whole-graph deep copy, a full serialisation, a repeated rebuild and a
// global re-layout on every edit, and to measure the objects actually redrawn, the nodes and edges
// actually recomputed and the allocations, rather than only changing the bookkeeping".  This
// measures the canvas side of that: one swap where the document is identical (a rename, a width
// change, an issues-only refresh) and one where a single node moved.
// --------------------------------------------------------------------------- //
void SgView::RunRefreshBench(int rounds, const std::string& outPath) {
    using clock = std::chrono::steady_clock;
    if (!layout_.definitions.count(currentDefinition_)) {
        SetStatus("refresh bench: no definition loaded");
        return;
    }
    const auto measure = [&](bool perturb, std::vector<double>* samples) {
        for (int round = 0; round < rounds; ++round) {
            SgLayout candidate = layout_;   // what a refresh hands over: the whole document
            if (perturb) {
                // A *different* nudge every round: perturbing to the same value each time would
                // make every call after the first one a digest hit, and the "changed" arm would
                // silently measure the skip path instead of the rebuild.
                auto& nodes = candidate.definitions[currentDefinition_].nodes;
                if (!nodes.empty()) nodes.begin()->second.x += 0.01 * (round + 1);
            }
            const clock::time_point start = clock::now();
            canvas_->SetLayout(candidate, currentDefinition_);
            samples->push_back(
                std::chrono::duration<double, std::milli>(clock::now() - start).count());
        }
    };
    std::vector<double> same;
    std::vector<double> moved;
    same.reserve(static_cast<std::size_t>(rounds));
    moved.reserve(static_cast<std::size_t>(rounds));
    measure(false, &same);
    measure(true, &moved);
    // Leave the canvas consistent with the document the rest of the page believes in.
    canvas_->SetLayout(layout_, currentDefinition_);

    const auto pick = [](const std::vector<double>& sorted, double q) {
        if (sorted.empty()) return 0.0;
        const double index = q * static_cast<double>(sorted.size() - 1);
        const std::size_t low = static_cast<std::size_t>(std::floor(index));
        const std::size_t high = std::min(low + 1, sorted.size() - 1);
        const double fraction = index - static_cast<double>(low);
        return sorted[low] * (1.0 - fraction) + sorted[high] * fraction;
    };
    const auto summary = [&pick](std::vector<double> values) {
        std::sort(values.begin(), values.end());
        return sigflow::graph_edit::perf::Json{
            {"p50", pick(values, 0.50)},
            {"p95", pick(values, 0.95)},
            {"max", values.empty() ? 0.0 : values.back()}};
    };
    const sgjson report = {
        {"schema", "sigflow.ir/perf-refresh/1"},
        {"rounds", rounds},
        // Identical document: only the digits check, no copy and no rebuild.
        {"unchanged_ms", summary(same)},
        // One node moved: the full path (deep copy + view rebuild + index rebuild).
        {"changed_ms", summary(moved)},
        {"timings", sgjson::parse(canvas_->LayoutTimingsJson(), nullptr, false)},
        {"memory", sgjson::parse(canvas_->MemoryJson(), nullptr, false)},
        {"alive_set_forced", sigflow::graph_edit::perf::AlwaysBuildAliveSet()},
        {"digest_enabled", sigflow::graph_edit::perf::SkipUnchangedLayout()},
        {"layout_digest", static_cast<long long>(canvas_->LayoutDigestForBench())},
        {"nodes", canvas_->NodeCount()},
        {"edges", canvas_->EdgeCount()},
        {"note", "unchanged = the same document handed over again (a rename, a width change or an "
                 "issues-only refresh); changed = one node moved by 0.01, which is the cheapest "
                 "possible real change and therefore the worst case for the digest check."}};
    if (!SgWriteFile(outPath, report.dump(2))) {
        SetStatus(SgFromUtf8("refresh bench: cannot write " + outPath));
        return;
    }
    SetStatus(SgFromUtf8("refresh bench: unchanged " +
                         std::to_string(report["unchanged_ms"].value("p50", 0.0)) +
                         " ms, changed " + std::to_string(report["changed_ms"].value("p50", 0.0)) +
                         " ms -> " + outPath));
}

// --------------------------------------------------------------------------- //
// layout parsing
// --------------------------------------------------------------------------- //
void SgView::LoadLayoutFromJson(const sgjson& layoutJson) {
    SgLayout layout;
    layout.graphVersion = layoutJson.value("graph_version", std::string());
    layout.top = layoutJson.value("top", std::string());
    for (auto it = layoutJson["defs"].begin(); it != layoutJson["defs"].end(); ++it) {
        SgDefinitionLayout definition;
        definition.id = it.key();
        definition.name = it.value().value("name", std::string());
        definition.width = it.value().value("width", 800.0);
        definition.height = it.value().value("height", 600.0);
        for (auto nit = it.value()["nodes"].begin();
             nit != it.value()["nodes"].end(); ++nit) {
            SgNode node;
            node.id = nit.key();
            node.kind = nit.value().value("kind", std::string("cell"));
            node.x = nit.value().value("x", 0.0);
            node.y = nit.value().value("y", 0.0);
            node.w = nit.value().value("w", 120.0);
            node.h = nit.value().value("h", 60.0);
            node.definition = definition.id;
            // The real layout document carries no module name (AttachNames takes it from the
            // semantic graph), but a layout-only fixture has to say which definition a box
            // expands into, or the benchmark could not exercise a hierarchy switch at all.
            node.module = nit.value().value("module", std::string());
            node.collapsed = nit.value().value("collapsed", false);
            for (auto pit = nit.value()["pins"].begin();
                 pit != nit.value()["pins"].end(); ++pit) {
                SgPin pin;
                pin.name = pit.key();
                pin.side = pit.value().value("side", std::string("left"));
                pin.width = pit.value().value("width", 1);
                pin.x = pit.value().value("x", 0.0);
                pin.y = pit.value().value("y", 0.0);
                node.pins[pin.name] = pin;
            }
            definition.nodes[node.id] = node;
        }
        for (const auto& edge : it.value()["edges"]) {
            SgEdge parsed;
            parsed.id = edge.value("id", std::string());
            parsed.net = edge.value("net", std::string());
            parsed.width = edge.value("width", 1);
            parsed.fromOwner = edge["from"].value("owner", std::string());
            parsed.fromPin = edge["from"].value("pin", std::string());
            parsed.toOwner = edge["to"].value("owner", std::string());
            parsed.toPin = edge["to"].value("pin", std::string());
            parsed.x1 = edge["from"].value("x", 0.0);
            parsed.y1 = edge["from"].value("y", 0.0);
            parsed.x2 = edge["to"].value("x", 0.0);
            parsed.y2 = edge["to"].value("y", 0.0);
            definition.edges.push_back(parsed);
        }
        layout.definitions[definition.id] = definition;
    }
    layout_ = layout;
}

void SgView::BuildLayoutModel() {
    // The layout model is parsed from the last `layout` CLI answer; nothing to do.
}

void SgView::AttachNames() {
    if (!state_.contains("graph")) return;
    for (const auto& instance : state_["graph"].value("instances", sgjson::array())) {
        for (auto& pair : layout_.definitions) {
            auto found = pair.second.nodes.find(instance.value("id", std::string()));
            if (found != pair.second.nodes.end()) {
                found->second.name = instance.value("name", std::string());
                found->second.module = instance.value("module_ref", std::string());
            }
        }
    }
    for (const auto& cell : state_["graph"].value("cells", sgjson::array())) {
        for (auto& pair : layout_.definitions) {
            auto found = pair.second.nodes.find(cell.value("id", std::string()));
            if (found != pair.second.nodes.end()) {
                found->second.name = cell.value("name", std::string());
                found->second.cellType = cell.value("cell_type", std::string());
            }
        }
    }
    for (const auto& port : state_["graph"].value("ports", sgjson::array())) {
        for (auto& pair : layout_.definitions) {
            auto found = pair.second.nodes.find(port.value("id", std::string()));
            if (found != pair.second.nodes.end()) {
                found->second.name = port.value("name", std::string());
            }
        }
    }
    for (const auto& connection : state_["graph"].value("connections", sgjson::array())) {
        const auto range = connection.value("declared_range", sgjson());
        if (!range.is_object() || !range.contains("msb") || !range.at("msb").is_number_integer() ||
            !range.contains("lsb") || !range.at("lsb").is_number_integer()) continue;
        const std::string owner = connection.value("owner", std::string{});
        const std::string name = connection.value("pin", std::string{});
        for (auto& pair : layout_.definitions) {
            auto node = pair.second.nodes.find(owner);
            if (node == pair.second.nodes.end()) continue;
            auto pin = node->second.pins.find(name);
            if (pin == node->second.pins.end()) continue;
            const int left = range.at("msb").get<int>();
            const int right = range.at("lsb").get<int>();
            if (std::abs(left - right) + 1 != pin->second.width) continue;
            pin->second.hasDeclaredRange = true;
            pin->second.declaredLeft = left;
            pin->second.declaredAscending = left < right;
        }
    }
}

// --------------------------------------------------------------------------- //
// save page
// --------------------------------------------------------------------------- //
SgSaveDialog::SgSaveDialog(wxWindow* parent, const sgjson& candidate,
                           const sgjson& report,
                           const std::vector<std::string>& selection,
                           const std::string& probePath)
    : wxDialog(parent, wxID_ANY, "Save: semantic change groups",
               wxDefaultPosition, wxSize(1080, 720),
               wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
      probePath_(probePath) {
    auto* root = new wxBoxSizer(wxVERTICAL);
    std::set<std::string> chosen(selection.begin(), selection.end());
    bool use_all = selection.empty();
    std::string overall = report.value("overall", "Unknown");
    auto* summary = new wxStaticText(
        this, wxID_ANY,
        SgFromUtf8("Verification: " + overall + "    groups: " +
                   std::to_string(candidate.value("groups", sgjson::array()).size()) +
                   "    conflicts: " +
                   std::to_string(candidate.value("conflicts",
                                                  sgjson::array()).size())));
    summary->SetFont(wxFont(11, wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
                            wxFONTWEIGHT_BOLD));
    root->Add(summary, 0, wxALL, 8);

    auto* split = new wxSplitterWindow(this, wxID_ANY, wxDefaultPosition,
                                       wxDefaultSize, wxSP_LIVE_UPDATE);
    auto* left = new wxPanel(split);
    auto* leftSizer = new wxBoxSizer(wxVERTICAL);
    leftSizer->Add(new wxStaticText(left, wxID_ANY,
        "Semantic change groups (unselected ones stay in the draft):"),
        0, wxALL, 4);
    wxArrayString labels;
    for (const auto& group : candidate.value("groups", sgjson::array())) {
        ids_.push_back(group.value("id", std::string()));
        std::string title = group.value("title", group.value("id", std::string()));
        std::string depends;
        if (group.contains("depends_on") && !group["depends_on"].empty()) {
            depends = "  [needs " + group["depends_on"][0].get<std::string>() + "]";
        }
        labels.Add(SgFromUtf8(title + depends));
    }
    groups_ = new wxCheckListBox(left, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                 labels);
    for (size_t index = 0; index < ids_.size(); ++index) {
        groups_->Check(index, use_all || chosen.count(ids_[index]) > 0);
    }
    leftSizer->Add(groups_, 1, wxEXPAND | wxALL, 4);
    left->SetSizer(leftSizer);

    detail_ = new wxTextCtrl(split, wxID_ANY, "", wxDefaultPosition, wxDefaultSize,
                             wxTE_MULTILINE | wxTE_READONLY | wxTE_RICH2);
    std::string text = "== RTL DIFF ==\n" + candidate.value("diff", std::string()) + "\n";
    if (candidate.contains("impact")) {
        text += "== IMPACT ==\n  " +
                candidate["impact"].value("summary", std::string()) + "\n";
    }
    text += "== VERIFICATION ==\n";
    for (const auto& check : report.value("checks", sgjson::array())) {
        text += "  " + check.value("id", std::string()) + ": " +
                check.value("status", std::string()) + "  [" +
                check.value("method", std::string()) + "]  " +
                check.value("detail", std::string()) + "\n";
    }
    if (candidate.contains("merge")) {
        text += "\n== THREE-WAY MERGE ==\n  mode: " +
                candidate["merge"].value("mode", std::string()) + "\n";
    }
    if (candidate.contains("conflicts") && !candidate["conflicts"].empty()) {
        text += "\n== CONFLICTS (both sides kept) ==\n";
        for (const auto& conflict : candidate["conflicts"]) {
            text += "  " + conflict.value("file", std::string()) + ": " +
                    conflict.value("reason", std::string()) + "\n";
        }
    }
    text += "\n== EDITS ==\n";
    for (const auto& edit : candidate.value("edits", sgjson::array())) {
        text += "  " + edit.value("file", std::string()) + " @" +
                std::to_string(edit.value("start", 0)) + ".." +
                std::to_string(edit.value("end", 0)) + "  " +
                edit.value("note", std::string()) + "\n";
    }
    text += "\n== SCOPE ==\n" + SgToUtf8(
        "Commit is refused unless the verification above reports Proved for "
        "structure, ir_match, intent and preserve.  Unverified candidates cannot be "
        "saved from this dialog (T4 policy is not closed).") + "\n";
    detail_->SetValue(SgFromUtf8(text));
    split->SplitVertically(left, detail_, 420);
    root->Add(split, 1, wxEXPAND | wxALL, 8);

    auto* buttons = new wxBoxSizer(wxHORIZONTAL);
    regenerate_ = new wxButton(this, regenerateId_, "Regenerate candidate");
    commit_ = new wxButton(this, wxID_OK, "Commit selected groups");
    cancel_ = new wxButton(this, wxID_CANCEL, "Keep draft");
    buttons->Add(regenerate_, 0, wxALL, 6);
    buttons->AddStretchSpacer();
    buttons->Add(cancel_, 0, wxALL, 6);
    buttons->Add(commit_, 0, wxALL, 6);
    root->Add(buttons, 0, wxEXPAND | wxALL, 6);
    SetSizer(root);
    Bind(wxEVT_BUTTON, &SgSaveDialog::OnRegenerate, this, regenerateId_);
    commit_->SetDefault();
    CentreOnParent();
    // Publish geometry after the dialog is really laid out; the harness clicks
    // the same pixels a user would.
    Bind(wxEVT_SHOW, [this](wxShowEvent& event) {
        event.Skip();
        if (event.IsShown() && !probePath_.empty()) {
            CallAfter([this] { WriteProbe(); });
        }
    });
    groups_->Bind(wxEVT_CHECKLISTBOX, [this](wxCommandEvent& event) {
        event.Skip();
        WriteProbe();
    });
}

void SgSaveDialog::WriteProbe() {
    if (probePath_.empty() || groups_ == nullptr) return;
    sgjson probe;
    probe["schema"] = "sigflow.sgraph-save-dialog/1";
    const wxRect dialog = GetScreenRect();
    probe["dialog"] = {{"x", dialog.x}, {"y", dialog.y},
                       {"w", dialog.width}, {"h", dialog.height}};
    probe["groups"] = sgjson::array();
    for (unsigned int index = 0; index < groups_->GetCount(); ++index) {
        wxRect item;
        groups_->GetItemRect(index, item);
        const wxPoint origin = groups_->ClientToScreen(wxPoint(0, 0));
        probe["groups"].push_back({
            {"id", ids_[index]},
            {"label", SgToUtf8(groups_->GetString(index))},
            {"checked", groups_->IsChecked(index)},
            {"x", origin.x + item.x + 9},
            {"y", origin.y + item.y + item.height / 2},
            {"label_x", origin.x + item.x + item.width / 3}});
    }
    auto rect_of = [](wxWindow* window) {
        const wxRect rect = window->GetScreenRect();
        return sgjson{{"x", rect.x + rect.width / 2},
                      {"y", rect.y + rect.height / 2},
                      {"w", rect.width}, {"h", rect.height}};
    };
    probe["buttons"] = {{"regenerate", rect_of(regenerate_)},
                        {"commit", rect_of(commit_)},
                        {"cancel", rect_of(cancel_)}};
    SgWriteFile(sgfs::path(probePath_), probe.dump(1));
}

std::vector<std::string> SgSaveDialog::SelectedGroups() const {
    std::vector<std::string> out;
    for (unsigned int index = 0; index < groups_->GetCount(); ++index) {
        if (groups_->IsChecked(index)) out.push_back(ids_[index]);
    }
    return out;
}

// --------------------------------------------------------------------------- //
// frame
// --------------------------------------------------------------------------- //
SgView::SgView(wxWindow* parent, const std::string& projectPath,
               const std::string& workDir, const std::string& probePath)
    : wxPanel(parent, wxID_ANY),
      projectPath_(projectPath), workDir_(workDir), probePath_(probePath),
      graphEngine_(std::make_shared<sigflow::graph_edit::GraphEditEngine>(
          [](sigflow::graph_edit::LogLevel level, std::string_view message) {
              SgTrace(std::string("graph-engine[") +
                      sigflow::graph_edit::ToString(level) + "]: " +
                      std::string(message));
          })),
      inProcessSession_(std::make_shared<InProcessSession>()) {
    SgTrace("ctor: project=" + projectPath + " work=" + workDir);
    inProcessSession_->engine = graphEngine_;
    sigflow::graph_edit::SessionRequest request;
    request.project_config_path = projectPath_;
    request.work_directory = workDir_;
    const auto created = graphEngine_->CreateSession(request);
    if (created.ok) {
        try {
            graphSession_ = created.payload.get<sigflow::graph_edit::SessionHandle>();
            inProcessSession_->handle = graphSession_;
        } catch (const std::exception& error) {
            SgTrace(std::string("graph-engine session decode failed: ") + error.what());
        }
    } else {
        SgTrace("graph-engine session creation failed: " + created.error.message);
    }
    BuildUi();
    SgTrace("ctor: done");
}

SgView::~SgView() {
    // U9.1: stop the worker before anything else.  The flag makes a delivery that was already
    // posted a no-op, and Shutdown joins the thread, so no completion can touch this page
    // while it is being torn down or after it is gone.
    statusTimer_.Stop();
    if (alive_) alive_->store(false);
    if (bridge_) {
        bridge_->Shutdown();
        bridge_.reset();
    }
    // Performance U9.1: the staged trace is written when the page goes away, and only when
    // it was switched on.  A failed write must never fail the close, so the result is
    // ignored on purpose.
    if (sigflow::graph_edit::perf::GlobalTrace().Enabled()) {
        (void)sigflow::graph_edit::perf::WriteTraceFile(
            sigflow::graph_edit::perf::GlobalTrace(),
            sigflow::graph_edit::perf::DefaultTracePath());
    }
    if (graphEngine_ && !graphSession_.id.empty())
        (void)graphEngine_->CloseSession(graphSession_);
}

void SgView::BuildUi() {
    SgTrace("BuildUi: start");
    auto* menu = new wxMenuBar;
    auto* file = new wxMenu;
    file->Append(wxID_SAVE, "&Save candidate\tCtrl+S");
    file->Append(wxID_REFRESH, "Re&fresh\tF5");
    file->AppendSeparator();
    file->Append(wxID_EXIT, "E&xit\tAlt+F4");
    menu->Append(file, "&File");
    auto* edit = new wxMenu;
    edit->Append(wxID_UNDO, "&Undo\tCtrl+Z");
    edit->Append(wxID_REDO, "&Redo\tCtrl+Y");
    edit->AppendSeparator();
    edit->Append(ID_SG_PLACE_MODULE, "&Place project module...");
    edit->Append(wxID_DELETE, "&Delete selected instance\tDel");
    edit->AppendSeparator();
    // U5.11: a selection becomes a component through a preview, never straight into the
    // library.
    edit->Append(ID_SG_EXTRACT, "E&xtract selection to component...");
    // U5.12: the closure comes with the selection, so this is one command, not a copy
    // followed by a pile of "missing module" errors.
    edit->Append(ID_SG_CROSS_PASTE, "Paste from &another project...");
    edit->AppendSeparator();
    // U5.3: the two connection-family edits that are not a drag.
    edit->Append(ID_SG_BIND_PORT, "&Bind port to signal...");
    edit->Append(ID_SG_REPLACE_SOURCE, "Replace &source signal...");
    edit->Append(wxID_CLEAR, "&Discard draft");
    menu->Append(edit, "&Edit");
    auto* view = new wxMenu;
    view->Append(wxID_UP, "&Up one level\tAlt+Up");
    view->AppendSeparator();
    // T8.3 view-only commands.  Collapse/expand carry real accelerators; the
    // fan-in/fan-out and bus toggles are shown with their canvas keys but do not
    // take a bare-letter accelerator (that would steal typing from the search
    // box); the canvas handles I/O/B itself when it has the focus.
    view->Append(ID_SG_FIND, "&Find node\tCtrl+F");
    view->AppendSeparator();
    view->Append(ID_SG_COLLAPSE, "&Collapse selected\tCtrl+E");
    view->Append(ID_SG_EXPAND, "E&xpand selected\tCtrl+Shift+E");
    view->Append(ID_SG_BUS, "Show &bus bits (B)");
    view->AppendSeparator();
    view->Append(ID_SG_FANIN, "Fan-&in highlight (I)");
    view->Append(ID_SG_FANOUT, "Fan-&out highlight (O)");
    view->Append(ID_SG_HIGHLIGHT_OFF, "&Clear highlight (Esc)");
    menu->Append(view, "&View");
    menu_ = menu;
    // A wxPanel cannot own a menu bar: hand it to the hosting frame when there
    // is one, and delete it immediately when embedded so we never leak an unattached wxMenuBar.
    if (auto* host = wxDynamicCast(GetParent(), wxFrame)) {
        host->SetMenuBar(menu);
    } else {
        menu_ = nullptr;
        delete menu;
    }

    auto* splitter = new wxSplitterWindow(this, wxID_ANY, wxDefaultPosition,
                                          wxDefaultSize, wxSP_LIVE_UPDATE);
    canvas_ = new SgCanvas(splitter, this);
    problemsPanel_ = new wxPanel(splitter);
    auto* problemsSizer = new wxBoxSizer(wxVERTICAL);
    revision_ = new wxStaticText(problemsPanel_, wxID_ANY, "draft revision 0");
    problemsSizer->Add(revision_, 0, wxALL, 4);
    problems_ = new wxListCtrl(problemsPanel_, wxID_ANY, wxDefaultPosition,
                               wxDefaultSize, wxLC_REPORT | wxLC_SINGLE_SEL);
    problems_->AppendColumn("severity", wxLIST_FORMAT_LEFT, 90);
    problems_->AppendColumn("code", wxLIST_FORMAT_LEFT, 160);
    problems_->AppendColumn("message", wxLIST_FORMAT_LEFT, 760);
    problemsSizer->Add(problems_, 1, wxEXPAND | wxALL, 4);
    problemsPanel_->SetSizer(problemsSizer);
    splitter->SplitHorizontally(canvas_, problemsPanel_, 620);

    // Real search input: typing filters/highlights the nodes of the current
    // definition, Enter/next centres the following match, Escape clears.
    auto* tools = new wxPanel(this);
    auto* toolsSizer = new wxBoxSizer(wxHORIZONTAL);
    auto* searchLabel = new wxStaticText(tools, wxID_ANY, "Search:");
    search_ = new wxSearchCtrl(tools, wxID_ANY, wxEmptyString, wxDefaultPosition,
                               wxSize(280, -1));
    search_->ShowCancelButton(true);
    search_->SetDescriptiveText("find a node by name (Enter centres)");
    searchInfo_ = new wxStaticText(tools, wxID_ANY,
                                   "I/O fan-in-fan-out - B bus bits - Ctrl+E collapse");
    toolsSizer->Add(searchLabel, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, 8);
    toolsSizer->Add(search_, 0, wxALIGN_CENTER_VERTICAL | wxTOP | wxBOTTOM, 4);
    auto* placeModule = new wxButton(tools, wxID_ANY, "Place module");
    placeModule->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { ChooseModule(); });
    toolsSizer->Add(placeModule, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    toolsSizer->Add(searchInfo_, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, 12);
    tools->SetSizer(toolsSizer);

    auto* root = new wxBoxSizer(wxVERTICAL);
    root->Add(tools, 0, wxEXPAND);
    root->Add(splitter, 1, wxEXPAND);
    SetSizer(root);

    int widths[] = {-3, -2};
    if (auto* host = wxDynamicCast(GetParent(), wxFrame)) {
        host->CreateStatusBar(2);
        host->SetStatusWidths(2, widths);
        bar_ = host->GetStatusBar();
        embedded_ = false;
    } else {
        embedded_ = true;
        status_ = new wxStaticText(this, wxID_ANY, "");
        root->Add(status_, 0, wxEXPAND | wxALL, 4);
        // The embedded view has no menu bar, so the same commands are offered
        // as a button row above the search field.
        auto* buttons = new wxPanel(this);
        auto* buttonSizer = new wxBoxSizer(wxHORIZONTAL);
        auto add = [&](wxWindowID id, const wxString& label,
                       void (SgView::*handler)(wxCommandEvent&)) {
            auto* button = new wxButton(buttons, id, label);
            button->Bind(wxEVT_BUTTON, [this, handler](wxCommandEvent& event) {
                (this->*handler)(event);
            });
            buttonSizer->Add(button, 0, wxALL, 3);
        };
        add(wxID_SAVE, "Save candidate", &SgView::OnSave);
        add(wxID_REFRESH, "Refresh", &SgView::OnRefresh);
        add(wxID_UNDO, "Undo", &SgView::OnUndo);
        add(wxID_REDO, "Redo", &SgView::OnRedo);
        add(wxID_DELETE, "Delete instance", &SgView::OnDelete);
        add(wxID_CLEAR, "Discard draft", &SgView::OnDiscard);
        add(wxID_UP, "Up one level", &SgView::OnUp);
        buttons->SetSizer(buttonSizer);
        root->Insert(0, buttons, 0, wxEXPAND);
    }

    Bind(wxEVT_MENU, &SgView::OnSave, this, wxID_SAVE);
    Bind(wxEVT_MENU, &SgView::OnRefresh, this, wxID_REFRESH);
    Bind(wxEVT_MENU, &SgView::OnUndo, this, wxID_UNDO);
    Bind(wxEVT_MENU, &SgView::OnRedo, this, wxID_REDO);
    Bind(wxEVT_MENU, &SgView::OnUp, this, wxID_UP);
    Bind(wxEVT_MENU, &SgView::OnDiscard, this, wxID_CLEAR);
    Bind(wxEVT_MENU, &SgView::OnDelete, this, wxID_DELETE);
    Bind(wxEVT_MENU, [this](wxCommandEvent&) { ChooseModule(); }, ID_SG_PLACE_MODULE);
    Bind(wxEVT_MENU, &SgView::OnMenuExtract, this, ID_SG_EXTRACT);
    Bind(wxEVT_MENU, &SgView::OnMenuCrossPaste, this, ID_SG_CROSS_PASTE);
    Bind(wxEVT_MENU, &SgView::OnMenuBindPort, this, ID_SG_BIND_PORT);
    Bind(wxEVT_MENU, &SgView::OnMenuReplaceSource, this, ID_SG_REPLACE_SOURCE);
    Bind(wxEVT_MENU, &SgView::OnExit, this, wxID_EXIT);
    Bind(wxEVT_MENU, &SgView::OnMenuFind, this, ID_SG_FIND);
    Bind(wxEVT_MENU, &SgView::OnMenuCollapse, this, ID_SG_COLLAPSE);
    Bind(wxEVT_MENU, &SgView::OnMenuExpand, this, ID_SG_EXPAND);
    Bind(wxEVT_MENU, &SgView::OnMenuBus, this, ID_SG_BUS);
    Bind(wxEVT_MENU, &SgView::OnMenuFanIn, this, ID_SG_FANIN);
    Bind(wxEVT_MENU, &SgView::OnMenuFanOut, this, ID_SG_FANOUT);
    Bind(wxEVT_MENU, [this](wxCommandEvent&) { ClearHighlight(); },
         ID_SG_HIGHLIGHT_OFF);
    search_->Bind(wxEVT_TEXT, &SgView::OnSearchText, this);
    search_->Bind(wxEVT_SEARCHCTRL_SEARCH_BTN, &SgView::OnSearchEnter, this);
    search_->Bind(wxEVT_SEARCHCTRL_CANCEL_BTN, &SgView::OnSearchCancel, this);
    search_->Bind(wxEVT_KEY_DOWN, &SgView::OnSearchKey, this);
    // Publish focus changes so a real-input harness can tell its click on the
    // search box landed before it types.
    search_->Bind(wxEVT_SET_FOCUS, [this](wxFocusEvent& event) {
        event.Skip();
        WriteProbe();
    });
    canvas_->Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& event) {
        event.Skip();
        // After the canvas has updated its selection, name the object in the status bar.
        CallAfter([this] { ShowSelectionReference(); });
    });
    Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& event) {
        const int key = event.GetKeyCode();
        if (event.ControlDown() && (key == 'S' || key == 's')) { OpenSavePage(); return; }
        if (event.ControlDown() && (key == 'Z' || key == 'z')) {
            event.ShiftDown() ? Redo() : Undo();
            return;
        }
        if (event.ControlDown() && (key == 'Y' || key == 'y')) { Redo(); return; }
        // U5.10: the clipboard shortcuts the task book names.  Copy captures the
        // selection, cut copies and then removes it, paste creates a new instance.
        if (event.ControlDown() && (key == 'C' || key == 'c')) {
            if (canvas_ && !canvas_->Selection().empty()) CopyInstance(canvas_->Selection(), false);
            else SetStatus("select an instance to copy");
            return;
        }
        if (event.ControlDown() && (key == 'X' || key == 'x')) {
            if (!canvas_ || canvas_->Selection().empty()) {
                SetStatus("select an instance to cut");
                return;
            }
            const std::vector<std::string> nodes = canvas_->Selection();
            if (CopyInstance(nodes, true)) {
                for (const auto& node : nodes) DeleteSelected(node);
            }
            return;
        }
        if (event.ControlDown() && (key == 'V' || key == 'v')) { PasteInstance(); return; }
        if (event.AltDown() && key == WXK_UP) { GoUp(); return; }
        event.Skip();
    });
    Bind(wxEVT_MOVE, [this](wxMoveEvent& event) { WriteProbe(); event.Skip(); });
    Bind(wxEVT_SIZE, [this](wxSizeEvent& event) { WriteProbe(); event.Skip(); });
    // This page is a child panel: wx does not forward the frame's move to it, so a
    // moved window would keep publishing its old screen origin and every
    // window-anchored probe check would measure a stale rect.  Republish on the
    // top-level window's move/size too (WriteProbe is a no-op until loaded).
    //
    // The handlers are bound on the *frame*, which outlives this page when the RTL tab is
    // closed and reopened; they therefore capture the lifetime flag by value and check it
    // first, so a moved window after the page is gone does not call WriteProbe on a
    // destroyed panel.
    if (!alive_) alive_ = std::make_shared<std::atomic<bool>>(true);
    if (wxWindow* top = wxGetTopLevelParent(this)) {
        std::shared_ptr<std::atomic<bool>> alive = alive_;
        top->Bind(wxEVT_MOVE, [this, alive](wxMoveEvent& event) {
            if (alive && alive->load()) WriteProbe();
            event.Skip();
        });
        top->Bind(wxEVT_SIZE, [this, alive](wxSizeEvent& event) {
            if (alive && alive->load()) WriteProbe();
            event.Skip();
        });
    }
    SgTrace("BuildUi: ui built");
    Centre();
    Show();
    SgTrace("BuildUi: shown");

    sgjson out;
    std::string error;
    // ---- performance U9.2: the canvas frame benchmark ------------------------- //
    // Measurement mode only: with SGRAPH_PERF_BENCH_LAYOUT set, the page loads a layout document
    // directly and never touches the CLI, because the open path cannot produce a large graph in
    // reasonable time (202 objects measured at 33 s on 2026-11-20) while the canvas still needs
    // to be measured at scale.  With the variable unset this branch does not run.
    if (const char* benchLayout = std::getenv("SGRAPH_PERF_BENCH_LAYOUT"); benchLayout && *benchLayout) {
        if (!LoadBenchLayout(benchLayout)) return;
        SgTrace("BuildUi: bench layout loaded");
        SetStatus("bench: layout loaded without synthesis");
        WriteProbe();
        // The comparison arm: SGRAPH_PERF_BACKEND=gl builds the same DrawBatch and hands it to the
        // wxGL prototype instead of the wxGraphicsContext path.  Only the benchmark honours it -
        // the product keeps the verified backend - and only when the prototype was compiled in.
        bool wantGl = false;
        if (const char* backend = std::getenv("SGRAPH_PERF_BACKEND"); backend && *backend) {
            const std::string name(backend);
            wantGl = name == "gl" || name == "1";
        }
        if (wantGl) {
#if defined(SIGFLOW_RTL_VIEWER_WXGL)
            // A child of the canvas, covering its client area: the benchmark drives frames from
            // code, so there is no interaction to route and the GL surface can sit on top.
            glCanvas_ = new SgGlCanvas(canvas_);
            const wxSize size = canvas_->GetClientSize();
            glCanvas_->SetSize(0, 0, std::max(1, size.x), std::max(1, size.y));
            glCanvas_->SetCanvasBackground(SgBg());
            glCanvas_->Raise();
            SgTrace("BuildUi: gl bench canvas created");
#else
            SetStatus("bench: this build has no wxGL prototype (-DSIGFLOW_RTL_VIEWER_WXGL=OFF)");
            SgTrace("BuildUi: gl backend requested but the prototype is not compiled in");
#endif
        }
        // Two independent benchmarks can be asked for in one run: the frame series
        // (SGRAPH_PERF_BENCH) and the damaged-region check (SGRAPH_PERF_BENCH_DAMAGE).  Either
        // one alone is enough to schedule the work, and the window is only closed once all of it
        // has finished.
        const auto envInt = [](const char* name) {
            const char* text = std::getenv(name);
            if (text == nullptr || *text == '\0') return 0;
            return std::atoi(text);
        };
        const int frames = envInt("SGRAPH_PERF_BENCH");
        const int damageFrames = envInt("SGRAPH_PERF_BENCH_DAMAGE");
        const bool definitionBench = std::getenv("SGRAPH_PERF_BENCH_DEF") != nullptr;
        const bool acceptance = std::getenv("SGRAPH_PERF_BENCH_ACCEPT") != nullptr;
        const int refreshRounds = envInt("SGRAPH_PERF_BENCH_REFRESH");
        if (frames > 0 || damageFrames > 0 || definitionBench || acceptance ||
            refreshRounds > 0) {
            const char* outPath = std::getenv("SGRAPH_PERF_BENCH_OUT");
            const std::string base =
                outPath && *outPath ? std::string(outPath)
                                    : (sgfs::path(workDir_) / "bench.json").string();
            const auto beside = [&base](const std::string& suffix) {
                const std::size_t dot = base.rfind(".json");
                return (dot == std::string::npos ? base : base.substr(0, dot)) + suffix;
            };
            // Each report sits beside the frame report instead of overwriting it.
            const std::string damagePath = beside(".damage.json");
            const std::string definitionPath = beside(".definition.json");
            const std::string acceptPath = beside(".acceptance.json");
            const std::string refreshPath = beside(".refresh.json");
            // After Show(): the paint needs a realised window, or every frame measures a
            // no-op and reports a flattering zero.
            const bool hold = std::getenv("SGRAPH_PERF_BENCH_HOLD") != nullptr;
            CallAfter([this, frames, damageFrames, definitionBench, acceptance, refreshRounds,
                       base, damagePath, definitionPath, acceptPath, refreshPath, hold] {
                if (frames > 0) RunFrameBench(frames, base);
                if (damageFrames > 0) RunDamageBench(damageFrames, damagePath);
                if (definitionBench) RunDefinitionBench(definitionPath);
                if (acceptance) RunAcceptance(acceptPath);
                if (refreshRounds > 0) RunRefreshBench(refreshRounds, refreshPath);
                if (hold) {
                    // Leave the window up so the drawn result can be captured and looked at; a
                    // timing number without a picture is exactly the claim the plan refuses.  The
                    // camera is reset first: the frame benchmark ends wherever its zoom sweep left
                    // it, and a screenshot of the sweep's endpoint says nothing about labels.
                    canvas_->ResetView();
                    BenchPaint();
                    // A capture taken from inside the process, so a comparison cannot be spoiled by
                    // somebody clicking on the window while it sits on the desktop.
                    if (const char* capture = std::getenv("SGRAPH_PERF_CAPTURE");
                        capture && *capture) {
                        static bool pngReady = false;
                        if (!pngReady) {
                            wxImage::AddHandler(new wxPNGHandler());
                            pngReady = true;
                        }
                        const wxBitmap shot = CaptureCanvas();
                        const bool saved = shot.IsOk() && shot.ConvertToImage().SaveFile(
                                                              wxString::FromUTF8(capture),
                                                              wxBITMAP_TYPE_PNG);
                        SetStatus(saved ? std::string("bench: captured ") + capture
                                        : std::string("bench: capture FAILED"));
                    }
                    SetStatus("bench: holding the window for inspection (close it yourself)");
                    return;
                }
                // This page is a panel inside the frame, so closing `this` would leave the
                // top-level window (and the process) alive while orphaning the canvas the
                // report was just measured on.  Close the frame.
                wxWindow* top = wxGetTopLevelParent(this);
                if (top != nullptr) top->Close(true);
            });
        }
        return;
    }
    if (!RunCli({"open", "--config", projectPath_}, &out, &error)) {
        SetStatus(SgFromUtf8("cannot open the project: " + error));
        return;
    }
    SgTrace("BuildUi: open cli returned");
    state_ = out.value("state", sgjson::object());
    if (out.contains("layout")) LoadLayoutFromJson(out["layout"]);
    SgTrace("BuildUi: layout parsed");
    AttachNames();
    currentDefinition_ = layout_.top;
    loaded_ = true;
    canvas_->SetLayout(layout_, currentDefinition_);
    canvas_->ResetView();
    RefreshIssues();
    SgTrace("BuildUi: issues refreshed");
    // The first frame keeps the synchronous open: there is nothing on screen yet to keep
    // usable, and the caller needs to know whether the project opened at all before the page
    // claims to be ready.  Everything after this point is asynchronous.
    draftRevision_ = state_.value("revision", 0);
    EnsureBridge();
    ++requestGeneration_;
    PublishIdentity();
    // U9.1: the background pipeline never blocks the UI, so its deadlines have to be checked
    // from the UI.  The handler captures the lifetime flag *by value*: a timer event that is
    // already in the queue when the page closes then reads a flag that is still alive and
    // returns, instead of touching a destroyed SgView.  Bound after EnsureBridge because that
    // is what creates the flag.
    if (alive_) {
        std::shared_ptr<std::atomic<bool>> alive = alive_;
        Bind(wxEVT_TIMER, [this, alive](wxTimerEvent&) {
            if (!alive->load()) return;
            if (!bridge_) return;
            const sgjson expired = bridge_->Tick();
            if (expired.is_array() && !expired.empty()) {
                SetStatus("a background command timed out; the canvas shows the last "
                          "published graph");
            }
            if (busy_) UpdateAsyncStatus();
        });
        statusTimer_.SetOwner(this);
        statusTimer_.Start(700);
    }
    SetStatus("ready: drag an output pin onto an input pin, Ctrl+S to review and save");
    WriteProbe();
    SgTrace("BuildUi: probe written");
}

namespace {

// The editor's commands, expressed as one C++ CLI script.  Every call re-opens the
// project first, because each call is its own process: the CLI has no session that
// survives a process, and pretending otherwise would make `state` depend on which
// command ran before it.
sgjson SgScriptFor(const std::vector<std::string>& args, const std::string& config,
                   const std::string& work, std::string* error) {
    sgjson steps = sgjson::array();
    if (config.empty()) {
        if (error) *error = "the editor has no project config to open";
        return sgjson::object();
    }
    steps.push_back({{"cmd", "open"}, {"config", config}, {"work", work}});
    if (args.empty()) {
        if (error) *error = "the editor command is missing";
        return sgjson::object();
    }
    const std::string command = args.front();
    auto arg_of = [&args](const char* flag) -> std::string {
        for (std::size_t index = 1; index + 1 < args.size(); ++index) {
            if (args[index] == flag) return args[index + 1];
        }
        return {};
    };
    if (command == "open") {
        // The open step is already the first step; nothing else to add.
    } else if (command == "layout" && args.size() >= 6 && args[1] == "--move") {
        // A move must be tested before the plain `layout` query, otherwise the move
        // silently becomes a read and the node snaps back to its stored position.
        steps.push_back({{"cmd", "move-layout"},
                         {"def", args[2]},
                         {"node", args[3]},
                         {"x", std::stod(args[4])},
                         {"y", std::stod(args[5])}});
    } else if (command == "state" || command == "layout") {
        steps.push_back({{"cmd", "state"}});
    } else if (command == "undo") {
        steps.push_back({{"cmd", "undo"}});
    } else if (command == "redo") {
        steps.push_back({{"cmd", "redo"}});
    } else if (command == "discard") {
        steps.push_back({{"cmd", "discard"}});
    } else if (command == "verify") {
        steps.push_back({{"cmd", "verify"}});
    } else if (command == "reference-object") {
        std::string graph_text = SgReadFile(arg_of("--graph"));
        if (graph_text.empty()) {
            if (error) *error = "the graph file is missing";
            return sgjson::object();
        }
        sgjson doc = sgjson::parse(graph_text, nullptr, false);
        if (doc.is_discarded() || !doc.is_object()) {
            if (error) *error = "the graph file is not a JSON object";
            return sgjson::object();
        }
        steps.push_back({{"cmd", "reference-object"},
                         {"graph", doc},
                         {"definition", arg_of("--definition")},
                         {"kind", arg_of("--kind")},
                         {"name", arg_of("--name")},
                         {"revision", 0}});
    } else if (command == "reference") {
        // U5.1: the editor asks the engine for the object reference of a selection
        // instead of computing one itself.
        steps.push_back({{"cmd", "reference"},
                         {"instance", arg_of("--instance")},
                         {"revision", std::stoll(arg_of("--revision").empty()
                                                     ? std::string("0")
                                                     : arg_of("--revision"))}});
    } else if (command == "extract-preview") {
        std::string graph_text = SgReadFile(arg_of("--graph"));
        std::string selection_text = SgReadFile(arg_of("--selection"));
        if (graph_text.empty() || selection_text.empty()) {
            if (error) *error = "the extraction input files are missing";
            return sgjson::object();
        }
        sgjson selection = sgjson::parse(selection_text, nullptr, false);
        if (selection.is_discarded()) {
            if (error) *error = "the selection file is not JSON";
            return sgjson::object();
        }
        sgjson graph_doc = sgjson::parse(graph_text, nullptr, false);
        if (graph_doc.is_discarded() || !graph_doc.is_object()) {
            if (error) *error = "the graph file is not a JSON object";
            return sgjson::object();
        }
        steps.push_back({{"cmd", "extract-preview"},
                         {"graph", graph_doc},
                         {"definition", arg_of("--definition")},
                         {"mode", arg_of("--mode")},
                         {"name", arg_of("--name")},
                         {"selection", selection}});
    } else if (command == "extract-save") {
        const std::string preview_text = SgReadFile(arg_of("--preview"));
        if (preview_text.empty()) {
            if (error) *error = "the preview file is missing";
            return sgjson::object();
        }
        sgjson preview = sgjson::parse(preview_text, nullptr, false);
        if (preview.is_discarded() || !preview.is_object()) {
            if (error) *error = "the preview file is not a JSON object";
            return sgjson::object();
        }
        steps.push_back({{"cmd", "extract-save"},
                         {"preview", preview},
                         {"name", arg_of("--name")},
                         {"version", 1}});
    } else if (command == "apply") {
        std::string op_text;
        const std::string path = arg_of("--op");
        if (!path.empty() && path.size() > 1 && path.front() == '@') {
            op_text = SgReadFile(path.substr(1));
        } else if (!path.empty()) {
            op_text = SgReadFile(path);
        }
        if (op_text.empty()) {
            if (error) *error = "cannot read the operation to apply";
            return sgjson::object();
        }
        sgjson op = sgjson::parse(op_text, nullptr, false);
        if (op.is_discarded() || !op.is_object()) {
            if (error) *error = "the operation file is not a JSON object";
            return sgjson::object();
        }
        steps.push_back({{"cmd", "apply"}, {"op", op}});
    } else if (command == "candidate") {
        sgjson selected = sgjson::array();
        for (std::size_t index = 1; index + 1 < args.size(); ++index) {
            if (args[index] == "--select") selected.push_back(args[++index]);
        }
        sgjson options = sgjson::object();
        if (!selected.empty()) options["select"] = selected;
        steps.push_back({{"cmd", "candidate"}, {"options", options}});
    } else if (command == "commit") {
        sgjson selected = sgjson::array();
        for (std::size_t index = 1; index + 1 < args.size(); ++index) {
            if (args[index] == "--select") selected.push_back(args[++index]);
        }
        sgjson selection = sgjson::object();
        if (!selected.empty()) selection["groups"] = selected;
        steps.push_back({{"cmd", "commit"}, {"selection", selection}});
    } else {
        if (error) *error = "the editor command is not wired to the C++ CLI: " + command;
        return sgjson::object();
    }
    return {{"schema", "sigflow.sgraph-cpp-script/1"},
            {"keep_going", false},
            {"steps", steps}};
}

}  // namespace

bool SgView::RunCli(const std::vector<std::string>& args, sgjson* out,
                     std::string* error) {
    const std::string cli = SgCppCliPath();
    if (cli.empty()) {
        if (error) *error = "graph-edit-cli.exe not found (set SGRAPH_CPP_CLI)";
        return false;
    }
    // U9.1: one span and three counters per child process.  The counters are what make the
    // "one round trip instead of three" claim checkable instead of asserted.
    sigflow::graph_edit::perf::ScopedSpan ipcSpan(
        sigflow::graph_edit::perf::GlobalTrace(), "ipc");
    ipcSpan.Annotate("command", args.empty() ? std::string("?") : args.front());
    ipcSpan.Annotate("thread", "ui");
    sigflow::graph_edit::perf::GlobalTrace().Counter("ipc_round_trips", 1);
    // SgScriptFor signals failure with an empty object and a message in `error`; a dumped
    // empty object is "{}", which is *not* the string "null", so the old guard let it
    // through and the child reported "unsupported script schema" instead of the real reason.
    const sgjson script = SgScriptFor(args, projectPath_, workDir_, error);
    if (!script.is_object() || script.empty()) {
        ipcSpan.Abandon();
        return false;
    }
    const std::string command = args.empty() ? std::string("?") : args.front();
    wxLogNull silence;
    return RunScriptNow(script, command, out, error);
}

// Declared before the worker helper that uses it; defined after the helper so the two cannot
// drift apart.
static bool SgRunScriptNow(const sgjson& script, const std::string& command,
                           const std::string& work_dir,
                           const std::shared_ptr<std::atomic<int>>& counter,
                           const std::shared_ptr<SgView::InProcessSession>& in_process,
                           sigflow::graph_edit::CancellationToken* cancel,
                           sgjson* out, std::string* error);

bool SgView::RunScriptNow(const sgjson& script, const std::string& command, sgjson* out,
                          std::string* error) {
    return SgRunScriptNow(script, command, workDir_, cliCounter_, inProcessSession_, nullptr, out, error);
}

namespace {

// The worker half of U9.1.  Everything it needs is passed in, and nothing it touches belongs
// to the page: a worker that outlives SgView (a detached shutdown of an uninterruptible
// runner) must not read a destroyed object.
sgjson RunTaskOnWorker(const sgjson& task, sigflow::graph_edit::CancellationToken* cancel,
                       const std::string& work_dir,
                       std::shared_ptr<std::atomic<int>> counter,
                       std::shared_ptr<SgView::InProcessSession> in_process) {
    if (cancel != nullptr && cancel->IsCancelled()) {
        return {{"ok", false},
                {"error", {{"code", "cancelled"}, {"message", "cancelled before it started"}}}};
    }
    if (!task.is_object() || !task.contains("script")) {
        return {{"ok", false},
                {"error", {{"code", "bad_task"}, {"message", "the task carries no script"}}}};
    }
    const std::string command = task.value("command", std::string());
    sigflow::graph_edit::perf::ScopedSpan span(
        sigflow::graph_edit::perf::GlobalTrace(), "ipc");
    span.Annotate("command", command);
    span.Annotate("thread", "worker");
    sigflow::graph_edit::perf::GlobalTrace().Counter("ipc_round_trips", 1);
    std::string error;
    sgjson out;
    if (!SgRunScriptNow(task["script"], command, work_dir, counter, in_process, cancel, &out, &error)) {
        return {{"ok", false}, {"error", {{"code", "cli_failed"}, {"message", error}}}};
    }
    return out;
}

sgjson SgStepFromEngineResult(const std::string& cmd,
                              const sigflow::graph_edit::OperationResult& result) {
    sgjson out = {{"cmd", cmd}, {"ok", result.ok}, {"operation_id", result.operation_id}};
    if (result.ok) {
        out["payload"] = result.payload;
        out["revision"] = {{"snapshot_id", result.revision.snapshot_id},
                           {"draft_revision", result.revision.draft_revision},
                           {"candidate_hash", result.revision.candidate_hash}};
    } else {
        out["error"] = {{"code", sigflow::graph_edit::ToString(result.error.code)},
                        {"message", result.error.message},
                        {"object_id", result.error.object_id},
                        {"details", result.error.details}};
    }
    return out;
}

}  // namespace

static bool SgRunScriptNow(const sgjson& script, const std::string& command,
                           const std::string& work_dir,
                           const std::shared_ptr<std::atomic<int>>& counter,
                           const std::shared_ptr<SgView::InProcessSession>& in_process,
                           sigflow::graph_edit::CancellationToken* cancel,
                           sgjson* out, std::string* error) {
    const auto normalize_last = [&](const sgjson& last) -> bool {
        if (!last.value("ok", false)) {
            if (error) {
                const sgjson failure = last.value("error", sgjson::object());
                *error = failure.value("message", std::string("the CLI refused the command"));
            }
            return false;
        }
        sgjson payload = last.value("payload", sgjson::object());
        if (command == "verify") {
            if (out) *out = {{"ok", true}, {"report", payload}};
            return true;
        }
        if (command == "candidate") {
            const sgjson cand = payload.is_object() && payload.contains("candidate")
                                    ? payload["candidate"]
                                    : payload;
            if (out) *out = {{"ok", true}, {"candidate", cand}, {"payload", payload}};
            return true;
        }
        if (command == "reference" || command == "reference-object") {
            if (out) *out = {{"ok", true}, {"reference", payload}};
            return true;
        }
        if (command == "extract-preview" || command == "extract-save") {
            if (out) *out = {{"ok", true}, {"payload", payload}};
            return true;
        }
        sgjson state = payload;
        if (payload.is_object() && payload.contains("state") &&
            payload["state"].is_object()) {
            state = payload["state"];
        }
        sgjson normalized = {{"ok", true}, {"state", state}};
        if (state.is_object() && state.contains("layout")) {
            normalized["layout"] = state["layout"];
        } else if (payload.is_object() && payload.contains("layout")) {
            normalized["layout"] = payload["layout"];
        }
        if (out) *out = normalized;
        return true;
    };

    // Phase 0 in-process execution path: run directly on the persistent in-memory
    // GraphEditEngine session unless SGRAPH_FORCE_CLI is explicitly requested.
    if (std::getenv("SGRAPH_FORCE_CLI") == nullptr && in_process && in_process->engine &&
        !in_process->handle.id.empty()) {
        std::lock_guard<std::mutex> lock(in_process->mutex);
        auto& engine = *in_process->engine;
        auto& session = in_process->handle;
        sgjson last = {{"ok", false}};
        for (const auto& step : script.value("steps", sgjson::array())) {
            const std::string cmd = step.value("cmd", "");
            if (cmd == "open") {
                if (command == "open" || !in_process->opened) {
                    const auto opened = engine.Open(session, cancel);
                    if (opened.ok) {
                        in_process->opened = true;
                        in_process->revision = opened.revision;
                    }
                    last = SgStepFromEngineResult(cmd, opened);
                } else {
                    last = {{"cmd", "open"}, {"ok", true}, {"payload", sgjson::object()}};
                }
            } else {
                sgjson analysis;
                const bool is_session_verify =
                    (cmd == "verify" && !step.contains("graph") && !step.contains("kind"));
                if (!is_session_verify && sigflow::graph_edit::RunAnalysisStep(step, &analysis)) {
                    last = analysis;
                } else {
                    const auto current_state = engine.State(session, false);
                    if (current_state.ok) in_process->revision = current_state.revision;
                    sigflow::graph_edit::OperationResult res;
                    if (cmd == "state") {
                        res = engine.State(session, step.value("view", false));
                    } else if (cmd == "move-layout") {
                        res = engine.MoveNode(session, step.value("def", ""),
                                              step.value("node", ""), step.value("x", 0.0),
                                              step.value("y", 0.0), in_process->revision);
                    } else if (cmd == "apply") {
                        res = engine.Apply(session, step.value("op", sgjson::object()),
                                           in_process->revision, cancel);
                    } else if (cmd == "undo") {
                        res = engine.Undo(session, in_process->revision);
                    } else if (cmd == "redo") {
                        res = engine.Redo(session, in_process->revision);
                    } else if (cmd == "discard") {
                        res = engine.Discard(session, in_process->revision);
                    } else if (cmd == "candidate") {
                        res = engine.BuildCandidate(session,
                                                    step.value("options", sgjson::object()),
                                                    in_process->revision, cancel);
                    } else if (cmd == "verify") {
                        res = engine.Verify(session, in_process->revision, cancel);
                    } else if (cmd == "verify-writeback") {
                        res = engine.VerifyWriteback(session, in_process->revision, cancel);
                    } else if (cmd == "commit") {
                        res = engine.Commit(session, step.value("selection", sgjson::object()),
                                            in_process->revision, cancel);
                    } else if (cmd == "revert") {
                        res = engine.RevertLastCommit(session, cancel);
                    } else if (cmd == "reload") {
                        res = engine.Reload(session, cancel);
                    } else if (cmd == "recover") {
                        res = engine.Recover(session);
                    } else if (cmd == "reference") {
                        res = engine.ReferenceInstance(session, step.value("instance", ""),
                                                       in_process->revision);
                    } else if (cmd == "query-use-sites") {
                        res = engine.QueryGraphUseSites(
                            session, step.value("query", sgjson::object()), in_process->revision);
                    } else if (cmd == "query-source-locations") {
                        res = engine.QuerySourceLocations(session,
                                                          step.value("definition_id", ""),
                                                          step.value("object_id", ""),
                                                          in_process->revision);
                    } else {
                        res.ok = false;
                        res.error.code = sigflow::graph_edit::ErrorCode::invalid_request;
                        res.error.message = "unknown script command: " + cmd;
                    }
                    if (res.ok) in_process->revision = res.revision;
                    last = SgStepFromEngineResult(cmd, res);
                }
            }
            if (!last.value("ok", false) && !script.value("keep_going", false)) break;
        }
        return normalize_last(last);
    }
    // No wx widget and no view state is touched here: this is what makes the function safe
    // on a worker thread, and it is the reason the async path and the synchronous path
    // cannot drift apart.
    const std::string cli = SgCppCliPath();
    if (cli.empty()) {
        if (error) *error = "graph-edit-cli.exe not found (set SGRAPH_CPP_CLI)";
        return false;
    }
    const std::string script_text = script.dump();
    if (script_text.empty()) {
        if (error) *error = "the command produced an empty script";
        return false;
    }
    sigflow::graph_edit::perf::GlobalTrace().Counter("ipc_script_bytes",
                                                     static_cast<double>(script_text.size()));
    sgfs::path dir = sgfs::path(work_dir) / "cli";
    std::error_code ec;
    sgfs::create_directories(dir, ec);
    // Unique per command, and atomic because a worker command and a UI command can be alive
    // at the same time (a save page while a refresh finishes).
    const std::string stem = "call-" + std::to_string(counter ? ++(*counter) : 0);
    const sgfs::path scriptPath = dir / (stem + ".script.json");
    const sgfs::path outPath = dir / (stem + ".json");
    if (!SgWriteFile(scriptPath, script_text)) {
        if (error) *error = "cannot write the CLI script";
        return false;
    }
    std::string captured;
    long code = -1;
    const std::string full_command = SgQuoteArg(cli) + " --script " +
                                     SgQuoteArg(scriptPath.string()) + " --out " +
                                     SgQuoteArg(outPath.string());
    if (!SgRunChildProcess(SgFromUtf8(full_command).ToStdWstring(), &captured, &code)) {
        if (error) *error = "cannot start graph-edit-cli";
        return false;
    }
    const std::string text_out = SgReadFile(outPath);
    if (text_out.empty()) {
        if (error) {
            *error = "graph-edit-cli produced no output (exit " + std::to_string(code) + ")";
            if (!captured.empty()) *error += "\n" + captured;
        }
        return false;
    }
    sigflow::graph_edit::perf::GlobalTrace().Counter(
        "ipc_response_bytes", static_cast<double>(text_out.size()));
    sgjson document = sgjson::parse(text_out, nullptr, false);
    if (document.is_discarded() || !document.is_object()) {
        if (error) *error = "cannot parse the CLI output";
        return false;
    }
    const sgjson results = document.value("results", sgjson::array());
    if (!results.is_array() || results.empty()) {
        if (error) *error = "the CLI returned no result";
        return false;
    }
    // The last step is the one the caller asked for; the `open` prefix only makes the
    // session exist.
    const sgjson& last = results.back();
    if (!last.value("ok", false)) {
        if (error) {
            const sgjson failure = last.value("error", sgjson::object());
            *error = failure.value("message", std::string("the CLI refused the command"));
        }
        return false;
    }
    sgjson payload = last.value("payload", sgjson::object());
    if (command == "verify") {
        if (out) *out = {{"ok", true}, {"report", payload}};
        return true;
    }
    if (command == "reference") {
        if (out) *out = {{"ok", true}, {"reference", payload}};
        return true;
    }
    if (command == "reference-object") {
        if (out) *out = {{"ok", true}, {"reference", payload}};
        return true;
    }
    // The engine answers with the state document, sometimes wrapped in `state`.  The
    // frame reads `state` and `layout` at the top level for every command, so the shape
    // is normalised once here instead of in each caller.
    sgjson state = payload;
    if (payload.is_object() && payload.contains("state") &&
        payload["state"].is_object()) {
        state = payload["state"];
    }
    sgjson normalized = {{"ok", true}, {"state", state}};
    if (state.is_object() && state.contains("layout")) {
        normalized["layout"] = state["layout"];
    } else if (payload.is_object() && payload.contains("layout")) {
        normalized["layout"] = payload["layout"];
    }
    if (out) *out = normalized;
    return true;
}

// --------------------------------------------------------------------------- //
// performance U9.1: the background pipeline
// --------------------------------------------------------------------------- //
std::string SgView::SessionEpoch() const {
    // Stable for one page: the project configuration plus the work directory.  A reopen of
    // the same project keeps the epoch and changes the draft revision, which is what the
    // publish gate compares second.
    return projectPath_ + "|" + workDir_;
}

std::string SgView::SnapshotDigest() const {
    const sgjson ir = state_.value("ir", sgjson::object());
    return ir.is_object() ? ir.value("config_digest", std::string()) : std::string();
}

void SgView::PublishIdentity() {
    if (!bridge_) return;
    bridge_->SetCurrent(projectPath_, {{"session_epoch", SessionEpoch()},
                                       {"snapshot_digest", SnapshotDigest()},
                                       {"draft_revision", draftRevision_},
                                       {"generation", requestGeneration_}});
}

void SgView::EnsureBridge() {
    if (bridge_) return;
    if (!alive_) alive_ = std::make_shared<std::atomic<bool>>(true);
    sigflow::graph_edit::perf::AsyncBridge::Config config;
    config.debounce_ms = sigflow::graph_edit::perf::DebounceMs();
    config.queue_cap = sigflow::graph_edit::perf::QueueCap();
    config.timeout_ms = sigflow::graph_edit::perf::TaskTimeoutMs();
    bridge_ = std::make_unique<sigflow::graph_edit::perf::AsyncBridge>(
        config,
        // The runner captures the strings and the shared counter it needs, never `this`: a
        // worker that outlives the page (a detached shutdown of an uninterruptible runner)
        // must not read a destroyed SgView.
        [work_dir = workDir_, counter = cliCounter_, in_process = inProcessSession_](
            const sgjson& task, sigflow::graph_edit::CancellationToken* cancel) {
            return RunTaskOnWorker(task, cancel, work_dir, counter, in_process);
        },
        // The only thread hop: CallAfter is safe from a worker and runs `work` on the UI
        // thread, which is where every widget and the canvas live.  Both the canvas pointer
        // and the lifetime flag are captured *by value*, so a worker that outlives the page
        // (a detached shutdown) cannot dereference a destroyed SgView.
        [canvas = canvas_, alive = alive_](std::function<void()> work) {
            if (canvas != nullptr && alive && alive->load()) {
                canvas->CallAfter(std::move(work));
            }
        });
    PublishIdentity();
}

sgjson SgView::RunScriptOffThread(const sgjson& task,
                                  sigflow::graph_edit::CancellationToken* cancel) {
    // Kept as a thin forwarding member for callers that already have the page; the worker
    // itself uses the free RunTaskOnWorker so it never dereferences SgView.
    return RunTaskOnWorker(task, cancel, workDir_, cliCounter_, inProcessSession_);
}

void SgView::SubmitAsync(const std::string& kind, const std::vector<std::string>& args,
                         const wxString& ok_status, const std::string& command) {
    SubmitWith(kind, args, command, [this, ok_status](const sgjson& decision) {
        OnJobDelivered(decision, ok_status);
    });
}

void SgView::SubmitWith(const std::string& kind, const std::vector<std::string>& args,
                        const std::string& command,
                        std::function<void(const sgjson&)> on_decision) {
    EnsureBridge();
    if (!bridge_ || !alive_ || !alive_->load()) return;
    std::string error;
    const sgjson script = SgScriptFor(args, projectPath_, workDir_, &error);
    if (!script.is_object() || script.empty()) {
        // Building the script is cheap and happens on the UI thread, so a malformed command
        // is reported before anything is queued.
        SetStatus(SgFromUtf8("cannot build the command: " + error));
        return;
    }
    busy_ = true;
    ++requestGeneration_;
    PublishIdentity();
    const sgjson identity = {{"session_epoch", SessionEpoch()},
                             {"snapshot_digest", SnapshotDigest()},
                             {"draft_revision", draftRevision_},
                             {"generation", requestGeneration_}};
    const sgjson payload = {{"script", script}, {"command", command}};
    std::shared_ptr<std::atomic<bool>> alive = alive_;
    const sgjson submitted = bridge_->Submit(
        kind, projectPath_, identity, payload,
        [alive, on_decision](const sgjson& decision) {
            // Runs on the UI thread.  After the window closed the flag is false and the
            // delivery is dropped instead of touching a half-destroyed page.
            if (!alive || !alive->load()) return;
            if (on_decision) on_decision(decision);
        });
    if (!submitted.value("accepted", false)) {
        busy_ = false;
        SetStatus(SgFromUtf8("cannot queue the command: " +
                             submitted.value("reason", std::string("unknown reason"))));
        DrainPending();
        return;
    }
    UpdateAsyncStatus();
}

void SgView::SubmitQueryAsync(const std::string& tag, const std::vector<std::string>& args,
                              const std::string& command, const std::string& label) {
    // A cosmetic query must never delay a real command: with one worker and a child process
    // that cannot be preempted, "queue it behind" means "delay the user's edit by a whole open".
    if (busy_) return;
    EnsureBridge();
    if (!bridge_ || !alive_ || !alive_->load()) return;
    std::string error;
    const sgjson script = SgScriptFor(args, projectPath_, workDir_, &error);
    if (!script.is_object() || script.empty()) return;
    // `prefetch` is the least important kind, so a hover can never delay an edit; the single
    // worker still serialises it against the interactive jobs, so no two child processes read
    // the same session at once.
    const sgjson identity = {{"session_epoch", SessionEpoch()},
                             {"snapshot_digest", SnapshotDigest()},
                             {"draft_revision", draftRevision_},
                             {"generation", requestGeneration_},
                             {"tag", tag}};
    referenceInFlight_.insert(tag);
    std::shared_ptr<std::atomic<bool>> alive = alive_;
    const sgjson submitted = bridge_->Submit(
        "prefetch", projectPath_, identity,
        {{"script", script}, {"command", command}},
        [this, alive, tag, label](const sgjson& decision) {
            // The lifetime flag is checked *first*: after the page is gone, touching `this` even
            // to erase a set entry would be a use-after-free.
            if (!alive || !alive->load()) return;
            referenceInFlight_.erase(tag);
            // A stale hover stays silent on purpose: the status line belongs to the user's
            // current action, not to a question about a pin they have already left.
            if (!decision.value("published", false)) return;
            const sgjson reference =
                decision["result"].value("reference", sgjson::object());
            if (!reference.is_object() || reference.empty()) return;
            if (referenceCache_.size() > 512) referenceCache_.clear();
            referenceCache_[tag] = reference;
            const std::string id = reference.value("object_id", std::string());
            const std::string short_id = id.size() > 12 ? id.substr(0, 12) : id;
            const int width = reference.value("bit_range", sgjson::object()).value("width", 0);
            const sgjson capability = reference.value("capability", sgjson::object());
            SetStatus(SgFromUtf8(label + "  ref " + short_id +
                                 (width > 0 ? "  " + std::to_string(width) + " bit" : "") +
                                 (capability.value("editable", false) ? "  editable"
                                                                     : "  read-only")));
        });
    if (!submitted.value("accepted", false)) referenceInFlight_.erase(tag);
}

void SgView::UpdateAsyncStatus() {
    if (!bridge_) return;
    const sgjson state = bridge_->State();
    if (!state.is_array() && state.contains("projects") && !state["projects"].empty()) {
        const sgjson& project = state["projects"][0];
        const std::string status = project.value("status", std::string("empty"));
        const int published = project.value("published_revision", -1);
        const int current = project.value("current_revision", -1);
        if (status == "updating" || status == "stale") {
            // The canvas keeps the older graph on purpose: it is marked, not blanked, and
            // it is never presented as the current revision.
            SetStatus(SgFromUtf8("graph is " + status + ": showing revision " +
                                 std::to_string(published) + ", draft is at " +
                                 std::to_string(current)));
            return;
        }
        if (status == "ready") return;  // the delivery sets the final message
        if (status == "error") {
            const sgjson failure = project.value("last_failure", sgjson::object());
            SetStatus(SgFromUtf8("the last command failed: " +
                                 failure.value("message", std::string("see the log"))));
            return;
        }
    }
    SetStatus("updating the graph in the background (the canvas stays usable)");
}

void SgView::OnJobDelivered(const sgjson& decision, const wxString& ok_status) {
    busy_ = false;
    // Adopting a result touches the canvas, the issues list and the status line, and any of
    // those can throw on a malformed document.  If that happened before the replay below, the
    // edit the user queued while this command ran would never be replayed and the page would
    // look idle while holding it - so the failure is reported and the replay still runs.
    try {
        if (decision.value("published", false) && decision.contains("result")) {
            const sgjson& result = decision["result"];
            if (result.is_object() && result.value("ok", false)) {
                ++jobsPublished_;
                AdoptResult(result);
                if (!ok_status.empty()) SetStatus(ok_status);
            } else {
                SetStatus(SgFromUtf8("command failed: " +
                                     result.value("error", sgjson::object())
                                         .value("message", std::string("unknown error"))));
            }
        } else {
            ++jobsDiscarded_;
            // The shown graph is older than the draft.  Say which revision is on screen; never
            // imply the older one is current.
            SetStatus(SgFromUtf8("result discarded (" +
                                 decision.value("reason", std::string("stale")) +
                                 "); the canvas shows revision " +
                                 std::to_string(draftRevision_)));
        }
    } catch (const std::exception& error) {
        SetStatus(SgFromUtf8(std::string("the result could not be applied: ") + error.what()));
    } catch (...) {
        SetStatus("the result could not be applied");
    }
    ReplayPendingWork();
}

void SgView::ReplayPendingWork() {
    if (busy_) return;
    // A queued edit goes first: it is the user's current intent, and it changes the model the
    // queued layout write refers to.
    if (hasPendingOp_) {
        const sgjson op = pendingOp_;
        hasPendingOp_ = false;
        pendingOp_ = sgjson::object();
        ApplyOp(op);
        return;
    }
    if (hasPendingMove_) {
        const sgjson move = pendingMove_;
        hasPendingMove_ = false;
        pendingMove_ = sgjson::object();
        MoveNode(move.value("node", std::string()), move.value("x", 0.0),
                 move.value("y", 0.0));
        return;
    }
    if (!pendingPlaceName_.empty()) {
        // The pasted instance exists in `state_` now; place it in free space.
        const std::string name = pendingPlaceName_;
        pendingPlaceName_.clear();
        PlaceNewInstance(name);
        return;
    }
    DrainPending();
}


void SgView::RefreshIssues() {
    std::map<std::string, std::string> perNode;
    std::map<std::string, std::string> connectionOwner;
    if (state_.contains("graph")) {
        for (const auto& conn : state_["graph"].value("connections", sgjson::array())) {
            connectionOwner[conn.value("id", std::string())] =
                conn.value("owner", std::string());
        }
    }
    problems_->DeleteAllItems();
    long row = 0;
    for (const auto& issue : state_.value("issues", sgjson::array())) {
        const std::string object = issue.value("obj", std::string());
        const std::string owner = connectionOwner.count(object) ?
            connectionOwner[object] : object;
        const std::string severity = issue.value("severity", std::string("warning"));
        if (!owner.empty()) {
            auto existing = perNode.find(owner);
            if (existing == perNode.end() || severity == "blocking")
                perNode[owner] = severity;
        }
        const long index = problems_->InsertItem(row++, severity);
        problems_->SetItem(index, 1, issue.value("code", std::string()));
        problems_->SetItem(index, 2, issue.value("message", std::string()));
    }
    canvas_->SetIssues(perNode);
    const int revision = state_.value("revision", 0);
    std::string blockers;
    for (const auto& reason : state_.value("submit_blockers", sgjson::array()))
        blockers += "\n  - " + reason.get<std::string>();
    revision_->SetLabel(SgFromUtf8(
        "draft revision " + std::to_string(revision) + ", " +
        std::to_string(state_.value("ops", sgjson::array()).size()) + " op(s), " +
        std::to_string(state_.value("issues", sgjson::array()).size()) + " issue(s)"));
    SetStatus(SgFromUtf8("draft revision " + std::to_string(revision) +
                         (blockers.empty() ? "   ready to save" : "   blockers:" + blockers)));
}

void SgView::RefreshAll() {
    if (!loaded_) return;
    if (busy_) {
        // Called from inside a running command (or re-entrantly from a key
        // pressed while the CLI child runs): run it after that command.
        ++pendingRefresh_;
        return;
    }
    // U9.1: the refresh runs on the worker thread.  The command already answers with the
    // state *and* the layout, so one round trip is enough and the UI stays live while it
    // happens; a second `layout` call would be the same `state` command twice.
    SubmitAsync("interactive", {"state"}, "graph refreshed from the draft", "state");
}

void SgView::AdoptResult(const sgjson& out) {
    // `out` is the CLI envelope ({ok, state, layout}); every reader below wants the state
    // document itself.  Assigning the envelope made `state_.revision` read 0 forever, which
    // is what produced "stale draft revision" on the second edit and left `state_.graph`
    // empty.
    state_ = out.value("state", out);
    // The canvas is only re-adopted when a layout actually arrived.  Re-adopting from the
    // previous layout_ after a state that no longer matches it would draw a node the apply
    // just deleted, and hit-test it.
    if (out.contains("layout")) {
        LoadLayoutFromJson(out["layout"]);
        if (layout_.definitions.find(currentDefinition_) == layout_.definitions.end())
            currentDefinition_ = layout_.top;
        AttachNames();
        canvas_->SetLayout(layout_, currentDefinition_);
        if (!pendingFocusQuery_.empty()) {
            const std::string focusQuery = std::move(pendingFocusQuery_);
            pendingFocusQuery_.clear();
            OpenBlockGroupForCellType(focusQuery);
        }
    }
    RefreshIssues();
    if (!searchQuery_.empty()) {
        // New layout: the match list must be recomputed against the new nodes (the search
        // itself is view state and survives the refresh).
        SearchChanged();
    }
    WriteProbe();
    // The state moved, so the identity every queued job is compared against moves too: any
    // job submitted before this point can no longer publish.
    draftRevision_ = state_.value("revision", draftRevision_);
    ++requestGeneration_;
    PublishIdentity();
}

void SgView::DrainPending() {
    if (busy_) return;
    if (hasPendingOp_) {
        // The newest edit goes first: it is the user's current intent.
        const sgjson op = pendingOp_;
        hasPendingOp_ = false;
        pendingOp_ = sgjson::object();
        ApplyOp(op);
        return;
    }
    if (hasPendingMove_) {
        const sgjson move = pendingMove_;
        hasPendingMove_ = false;
        pendingMove_ = sgjson::object();
        MoveNode(move.value("node", std::string()), move.value("x", 0.0),
                 move.value("y", 0.0));
        return;
    }
    if (pendingUndo_ > 0) { --pendingUndo_; Undo(); return; }
    if (pendingRedo_ > 0) { --pendingRedo_; Redo(); return; }
    if (pendingRefresh_ > 0) { --pendingRefresh_; RefreshAll(); return; }
    if (pendingSave_) { pendingSave_ = false; OpenSavePage(); }
}

void SgView::ApplyOp(const sgjson& op) {
    if (busy_) {
        // The canvas stays usable while a command runs, so an edit can arrive during one.
        // Coalescing into a single slot keeps the newest intent and bounds the queue: two
        // clicks do not become two CLI processes queued behind a third.
        pendingOp_ = op;
        hasPendingOp_ = true;
        SetStatus("queued: the graph is still updating");
        return;
    }
    sgjson payload = op;
    if (!payload.contains("parent") && !currentDefinition_.empty())
        payload["parent"] = currentDefinition_;
    if (!payload.contains("base_revision"))
        payload["base_revision"] = state_.value("revision", 0);
    const sgfs::path opPath = sgfs::path(workDir_) / "cli" / "last_op.json";
    SgWriteFile(opPath, payload.dump());
    // The apply answer already contains the post-edit state and layout, so an edit costs one
    // child process instead of three (apply + state + layout) - and that one runs off the UI
    // thread.
    SubmitAsync("interactive", {"apply", "--op", "@" + opPath.string()},
                SgFromUtf8(payload.value("kind", std::string("edit")) +
                           " applied to the draft (source files untouched)"),
                "apply");
}

bool SgView::CopyInstance(const std::vector<std::string>& nodeIds, bool forCut) {
    if (busy_ || !loaded_ || nodeIds.empty()) return false;
    const auto graph = state_.value("graph", sgjson::object());
    // Every id must be an instance of the current definition: a clipboard that mixed a
    // cell with an instance could not become a component.
    sgjson names = sgjson::array();
    std::string module;
    std::string copyFrom;
    sgjson copyExpect = sgjson::object();
    for (const auto& nodeId : nodeIds) {
        bool found = false;
        for (const auto& instance : graph.value("instances", sgjson::array())) {
            if (instance.value("id", std::string{}) != nodeId ||
                instance.value("parent", std::string{}) != currentDefinition_) continue;
            found = true;
            const auto params = instance.value("params", sgjson::object());
            if (!params.is_object()) { SetStatus("instance parameters are invalid"); return false; }
            const bool parameterized = !params.empty() ||
                !instance.value("specialization", std::string{}).empty();
            if (parameterized && forCut) {
                SetStatus("cut of a parameterized instance is not supported; copy it instead");
                return false;
            }
            if (module.empty()) module = instance.value("module_ref", std::string{});
            if (parameterized && copyFrom.empty()) copyFrom = nodeId;
            if (module.empty() || instance.value("module_ref", std::string{}) != module) {
                SetStatus("the selection mixes modules; copy them one module at a time");
                return false;
            }
            names.push_back(instance.value("name", std::string{}));
            if (copyExpect.empty()) {
                copyExpect = {{"name", instance.value("name", std::string{})},
                              {"module_ref", instance.value("module_ref", std::string{})},
                              {"params", params},
                              {"specialization", instance.value("specialization", std::string{})}};
            }
            break;
        }
        if (!found) { SetStatus("select only instances of this definition"); return false; }
    }
    instanceClipboard_ = {{"module", module},
                          {"copy_from", copyFrom},
                          {"source_definition", currentDefinition_},
                          {"selection", names},
                          {"copy_expect", copyExpect}};
    SetStatus(SgFromUtf8(std::to_string(names.size()) +
                         " instance(s) copied; paste creates new ones with no wiring"));
    return true;
}

bool SgView::CopyInstance(const std::string& nodeId, bool forCut) {
    if (busy_ || !loaded_) return false;
    for (const auto& instance : state_.value("graph", sgjson::object())
                                    .value("instances", sgjson::array())) {
        if (instance.value("id", std::string{}) != nodeId ||
            instance.value("parent", std::string{}) != currentDefinition_) continue;
        const auto params = instance.value("params", sgjson::object());
        if (!params.is_object()) {
            SetStatus("instance parameters are invalid");
            return false;
        }
        const bool parameterized = !params.empty() ||
            !instance.value("specialization", std::string{}).empty();
        if (parameterized && forCut) {
            SetStatus("cut of a parameterized instance is not supported; copy it instead");
            return false;
        }
        const std::string module = instance.value("module_ref", std::string{});
        if (module.empty()) { SetStatus("instance definition is unknown"); return false; }
        sgjson selection = sgjson::array();
        selection.push_back(instance.value("name", std::string{}));
        instanceClipboard_ = {{"module", module},
                              {"copy_from", parameterized ? nodeId : ""},
                              {"source_definition", currentDefinition_},
                              {"selection", selection},
                              {"copy_expect", {{"name", instance.value("name", std::string{})},
                                               {"module_ref", module}, {"params", params},
                                               {"specialization", instance.value("specialization", std::string{})}}}};
        SetStatus("instance copied; paste creates a new instance with no wiring");
        return true;
    }
    SetStatus("select a module instance to copy");
    return false;
}

void SgView::PasteInstance() {
    if (busy_ || !loaded_) return;
    // U5.10: a paste is the engine's `paste_selection`, so the copy gets new identities,
    // one shared internal net and open boundary pins - the same rules the engine tests.
    const sgjson selection = instanceClipboard_.value("selection", sgjson::array());
    if (!selection.empty()) {
        ApplyOp({{"kind", "paste_selection"},
                 {"parent", currentDefinition_},
                 {"selection", selection},
                 {"prefix", "p_"}});
        return;
    }
    const std::string module = instanceClipboard_.value("module", std::string{});
    if (module.empty()) { SetStatus("copy a module instance first"); return; }
    const std::string source = instanceClipboard_.value("copy_from", std::string{});
    if (!source.empty() && instanceClipboard_.value("source_definition", std::string{}) != currentDefinition_) {
        SetStatus("parameterized instances can only be copied within the same module");
        return;
    }
    PlaceModule(module, source);
}

void SgView::ChooseModule() {
    if (busy_ || !loaded_) return;
    std::set<std::string> modules;
    const auto graph = state_.value("graph", sgjson::object());
    for (const auto& definition : graph.value("defs", sgjson::array())) {
        const std::string name = definition.value("name", std::string{});
        if (!name.empty() && definition.value("kind", std::string("def")) == "def")
            modules.insert(name);
    }
    if (modules.empty()) { SetStatus("no editable project module is available"); return; }
    wxArrayString choices;
    std::vector<std::string> names;
    for (const auto& module : modules) { choices.Add(SgFromUtf8(module)); names.push_back(module); }
    wxSingleChoiceDialog dialog(this, "Choose a project module. Its ports start unconnected.",
                                "Place module", choices);
    if (dialog.ShowModal() != wxID_OK) return;
    const int choice = dialog.GetSelection();
    if (choice >= 0 && static_cast<std::size_t>(choice) < names.size()) PlaceModule(names[choice]);
}

void SgView::PlaceModule(const std::string& module, const std::string& copyFrom) {
    if (busy_ || !loaded_) return;
    const auto graph = state_.value("graph", sgjson::object());
    bool definitionExists = false;
    for (const auto& definition : graph.value("defs", sgjson::array()))
        if (definition.value("name", std::string{}) == module) definitionExists = true;
    if (!definitionExists) { SetStatus("copied module definition is no longer available"); return; }
    std::set<std::string> names;
    for (const char* table : {"instances", "cells", "nets"})
        for (const auto& object : graph.value(table, sgjson::array()))
            if (object.value("parent", std::string{}) == currentDefinition_)
                names.insert(object.value("name", std::string{}));
    for (const auto& definition : graph.value("defs", sgjson::array())) {
        if (definition.value("id", std::string{}) != currentDefinition_) continue;
        for (const auto& portId : definition.value("ports", sgjson::array()))
            for (const auto& port : graph.value("ports", sgjson::array()))
                if (port.value("id", sgjson()) == portId)
                    names.insert(port.value("name", std::string{}));
    }
    std::size_t index = 1;
    std::string name;
    do { name = "copy_inst_" + std::to_string(index++); } while (names.count(name));
    sgjson operation = {{"kind", "add_instance"}, {"parent", currentDefinition_},
                        {"module", module}, {"name", name}, {"copy_from", copyFrom}};
    if (!copyFrom.empty()) operation["copy_expect"] = instanceClipboard_.value("copy_expect", sgjson::object());
    ApplyOp(operation);
    PlaceNewInstance(name);
}

// A pasted instance lands at a default coordinate that often sits on top of an existing
// wire, which reads as "the copy is connected".  Move it into free space below the
// current content, so an unconnected copy also *looks* unconnected.
void SgView::PlaceNewInstance(const std::string& name) {
    if (!loaded_ || name.empty()) return;
    const auto graph = state_.value("graph", sgjson::object());
    std::string id;
    for (const auto& instance : graph.value("instances", sgjson::array())) {
        if (instance.value("name", std::string{}) == name &&
            instance.value("parent", std::string{}) == currentDefinition_) {
            id = instance.value("id", std::string{});
            break;
        }
    }
    if (id.empty()) {
        // The `add_instance` is still in flight, so the instance does not exist in `state_` yet.
        // Remembering the name (instead of returning) keeps the "move the copy into free space"
        // behaviour that an asynchronous apply would otherwise silently lose.
        if (busy_) pendingPlaceName_ = name;
        return;
    }
    const auto definition = layout_.definitions.find(currentDefinition_);
    if (definition == layout_.definitions.end()) return;
    double minX = 0.0, maxY = 0.0;
    bool first = true;
    for (const auto& node : definition->second.nodes) {
        if (node.first == id) continue;
        if (first) { minX = node.second.x; maxY = node.second.y + node.second.h; first = false; }
        minX = std::min(minX, node.second.x);
        maxY = std::max(maxY, node.second.y + node.second.h);
    }
    if (first) return;                      // nothing else on the canvas
    MoveNode(id, minX, maxY + 140.0);
}

void SgView::ShowPinReference(const std::string& nodeId, const std::string& pin) {
    if (!loaded_ || nodeId.empty() || pin.empty()) return;
    // A cosmetic query must never sit in the queue in front of a real command, and it must not
    // pile up behind one either: while a command is outstanding the status line is simply left
    // to that command.
    if (busy_) return;
    const auto graph = state_.value("graph", sgjson::object());
    std::string owner;
    for (const auto& instance : graph.value("instances", sgjson::array())) {
        if (instance.value("id", std::string{}) == nodeId)
            owner = instance.value("name", std::string{});
    }
    for (const auto& cell : graph.value("cells", sgjson::array())) {
        if (cell.value("id", std::string{}) == nodeId)
            owner = cell.value("name", std::string{});
    }
    for (const auto& port : graph.value("ports", sgjson::array())) {
        if (port.value("id", std::string{}) == nodeId)
            owner = port.value("name", std::string{});
    }
    if (owner.empty()) return;
    // U9.1: a hover used to write the whole graph to a file and run a full CLI open on the UI
    // thread - the single worst interaction-path stall in the page.  Now the answer is cached
    // per pin and a miss is a background query.
    const std::string key = currentDefinition_ + "|" + nodeId + "|" + pin;
    const auto cached = referenceCache_.find(key);
    if (cached != referenceCache_.end()) {
        const sgjson& reference = cached->second;
        const std::string id = reference.value("object_id", std::string());
        const std::string short_id = id.size() > 12 ? id.substr(0, 12) : id;
        const int width = reference.value("bit_range", sgjson::object()).value("width", 0);
        const sgjson capability = reference.value("capability", sgjson::object());
        SetStatus(SgFromUtf8("pin " + owner + "." + pin + "  ref " + short_id +
                             (width > 0 ? "  " + std::to_string(width) + " bit" : "") +
                             (capability.value("editable", false) ? "  editable"
                                                                  : "  read-only")));
        return;
    }
    if (referenceInFlight_.count(key) != 0) return;   // already asking
    const sgfs::path graphPath = sgfs::path(workDir_) / "cli" / "ref-graph.json";
    // Write the graph the query needs.  The old precondition also demanded that the file already
    // existed, which on a fresh work directory was never true, so the hover query never ran.
    if (!SgWriteFile(graphPath, graph.dump())) return;
    SubmitQueryAsync(key,
                     {"reference-object", "--graph", graphPath.string(), "--definition",
                      currentDefinition_, "--kind", "pin", "--name", owner + "." + pin},
                     "reference-object",
                     "pin " + owner + "." + pin);
}

void SgView::OnMenuBindPort(wxCommandEvent&) { BindSelectedPort(); }
void SgView::OnMenuReplaceSource(wxCommandEvent&) { ReplaceSelectedSource(); }

// U5.3: a port carries one signal.  The dialog asks for the signal name; the engine
// creates the net only when it does not exist and refuses an inout port by name.
void SgView::BindSelectedPort() {
    if (busy_ || !loaded_ || canvas_ == nullptr) return;
    const std::string node = canvas_->SelectedNode();
    if (node.empty()) { SetStatus("select a port first"); return; }
    const auto graph = state_.value("graph", sgjson::object());
    std::string port;
    for (const auto& item : graph.value("ports", sgjson::array())) {
        if (item.value("id", std::string{}) != node) continue;
        if (item.value("parent", std::string{}) != currentDefinition_) continue;
        port = item.value("name", std::string{});
    }
    if (port.empty()) { SetStatus("the selection is not a port of this definition"); return; }
    wxTextEntryDialog dialog(this, "Signal to bind to port " + SgFromUtf8(port),
                             "Bind port", "");
    if (dialog.ShowModal() != wxID_OK) return;
    const std::string signal = SgToUtf8(dialog.GetValue());
    if (signal.empty()) { SetStatus("a port bind needs a signal name"); return; }
    ApplyOp({{"kind", "bind_port"},
             {"module", currentDefinition_},
             {"port", port},
             {"signal", signal}});
}

// U5.3: ReplaceSource changes which signal one use site reads.  Both names are asked for,
// because the engine matches nets, not pins.
void SgView::ReplaceSelectedSource() {
    if (busy_ || !loaded_ || canvas_ == nullptr) return;
    const std::string node = canvas_->SelectedNode();
    if (node.empty()) { SetStatus("select a cell first"); return; }
    const auto graph = state_.value("graph", sgjson::object());
    bool isCell = false;
    for (const auto& item : graph.value("cells", sgjson::array())) {
        if (item.value("id", std::string{}) == node &&
            item.value("parent", std::string{}) == currentDefinition_) {
            isCell = true;
        }
    }
    if (!isCell) { SetStatus("replace-source works on a cell, not an instance"); return; }
    wxTextEntryDialog oldDialog(this, "Signal the use site reads now", "Replace source", "");
    if (oldDialog.ShowModal() != wxID_OK) return;
    const std::string old_signal = SgToUtf8(oldDialog.GetValue());
    wxTextEntryDialog newDialog(this, "Signal it should read instead", "Replace source", "");
    if (newDialog.ShowModal() != wxID_OK) return;
    const std::string new_signal = SgToUtf8(newDialog.GetValue());
    if (old_signal.empty() || new_signal.empty()) {
        SetStatus("replace-source needs both signal names");
        return;
    }
    ApplyOp({{"kind", "rewire_use_site"},
             {"cell", node},
             {"operand", old_signal},
             {"signal", new_signal}});
}

void SgView::OnMenuCrossPaste(wxCommandEvent&) { CrossPasteFromProject(); }

// U5.12: pick the other project's config, read its graph through the same CLI, plan the
// closure against this project, then apply it as one draft operation.
void SgView::CrossPasteFromProject() {
    if (busy_ || !loaded_) return;
    if (canvas_ == nullptr || canvas_->Selection().empty()) {
        SetStatus("select the instance(s) to bring over");
        return;
    }
    wxFileDialog dialog(this, "Choose the other project's design.json", "", "",
                        "Project config (*.json)|*.json", wxFD_OPEN | wxFD_FILE_MUST_EXIST);
    if (dialog.ShowModal() != wxID_OK) return;
    const std::string other = SgToUtf8(dialog.GetPath());
    // The source graph comes from the same engine, opened in a scratch work directory so
    // the current session is untouched.
    const sgfs::path scratch = sgfs::path(workDir_) / "cross" /
                               std::to_string(++crossCounter_);
    sgjson sourceState;
    std::string error;
    {
        const std::string cli = SgCppCliPath();
        if (cli.empty()) { SetStatus("graph-edit-cli.exe not found"); return; }
        std::error_code ec;
        sgfs::create_directories(scratch, ec);
        const sgjson script = {{"schema", "sigflow.sgraph-cpp-script/1"},
                               {"steps", sgjson::array({{{"cmd", "open"},
                                                         {"config", other},
                                                         {"work", scratch.string()}},
                                                        {{"cmd", "state"}}})}};
        const sgfs::path scriptPath = scratch / "source.script.json";
        const sgfs::path outPath = scratch / "source.json";
        if (!SgWriteFile(scriptPath, script.dump())) { SetStatus("cannot stage the query"); return; }
        std::string captured;
        long code = -1;
        wxLogNull silence;
        const std::string command = SgQuoteArg(cli) + " --script " +
                                    SgQuoteArg(scriptPath.string()) + " --out " +
                                    SgQuoteArg(outPath.string());
        if (!SgRunChildProcess(SgFromUtf8(command).ToStdWstring(), &captured, &code)) {
            SetStatus("cannot run graph-edit-cli");
            return;
        }
        const std::string text_out = SgReadFile(outPath);
        if (text_out.empty()) { SetStatus("the other project produced no state"); return; }
        sgjson document = sgjson::parse(text_out, nullptr, false);
        if (document.is_discarded() || !document.is_object()) {
            SetStatus("cannot parse the other project's state");
            return;
        }
        const sgjson results = document.value("results", sgjson::array());
        if (results.empty() || !results.back().value("ok", false)) {
            SetStatus(SgFromUtf8("the other project cannot be opened: " +
                                 results.back().value("error", sgjson::object())
                                     .value("message", std::string())));
            return;
        }
        sourceState = results.back().value("payload", sgjson::object());
    }
    const sgjson sourceGraph = sourceState.value("graph", sgjson::object());
    const std::string sourceTop = sourceState.value("top", std::string());
    if (sourceGraph.empty() || sourceTop.empty()) {
        SetStatus("the other project has no graph");
        return;
    }
    // Names of the selected instances, which is what the plan speaks.
    const auto graph = state_.value("graph", sgjson::object());
    sgjson selection = sgjson::array();
    for (const auto& node : canvas_->Selection()) {
        for (const auto& instance : graph.value("instances", sgjson::array())) {
            if (instance.value("id", std::string{}) == node)
                selection.push_back(instance.value("name", std::string{}));
        }
    }
    if (selection.empty()) { SetStatus("only instances can be brought over"); return; }
    ApplyOp({{"kind", "cross_paste"},
             {"args", {{"source_graph", sourceGraph},
                       {"source_definition", sourceTop},
                       {"selection", selection},
                       {"parent", currentDefinition_},
                       {"suffix", "_imported"}}}});
}

void SgView::OnMenuExtract(wxCommandEvent&) { ExtractSelection(); }

void SgView::ShowSelectionReference() {
    // U5.1: a selection is an object, and an object has a reference.  The reference is
    // issued by the engine, so the status line can never invent one.
    if (!loaded_ || !canvas_) return;
    // This is bound to LEFT_UP, so without this guard a click during a background command
    // would start a second child process beside the first.
    if (busy_) return;
    const std::string node = canvas_->SelectedNode();
    if (node.empty()) return;
    const auto graph = state_.value("graph", sgjson::object());
    std::string isInstance;
    for (const auto& instance : graph.value("instances", sgjson::array())) {
        if (instance.value("id", std::string{}) == node) isInstance = instance.value("name", std::string{});
    }
    if (isInstance.empty()) return;   // ports and nets have no instance reference yet
    // U9.1: off the UI thread like every other command.  The reference is only a status line, so
    // a discarded (stale) answer is dropped silently rather than fighting the status line.
    const std::string revision = std::to_string(state_.value("revision", 0));
    const std::string label = isInstance;
    SubmitWith("interactive", {"reference", "--instance", node, "--revision", revision},
               "reference", [this, label](const sgjson& decision) {
                   busy_ = false;
                   if (decision.value("published", false) && decision.contains("result")) {
                       const sgjson reference =
                           decision["result"].value("reference", sgjson::object());
                       const std::string id = reference.value("object_id", std::string());
                       const std::string short_id =
                           id.size() > 12 ? id.substr(0, 12) : id;
                       SetStatus(SgFromUtf8(
                           "selected " + label + "  ref " + short_id + "  rev " +
                           std::to_string(reference.value("draft_revision", 0))));
                   }
                   DrainPending();
               });
}



// U5.11: preview then save.  The preview is what the user reviews; nothing reaches the
// library until the preview says `preview` and the user agrees.
//
// U9.1: both halves are full project opens, so they run in the background and the review box
// appears when the preview arrives.  The library write itself stays on the UI thread: it is a
// small local file next to the project, not engine work.
void SgView::ExtractSelection() {
    if (busy_ || !loaded_) return;
    const std::vector<std::string> nodes = canvas_ ? canvas_->Selection()
                                                   : std::vector<std::string>{};
    if (nodes.empty()) { SetStatus("select an instance to extract"); return; }
    const auto graph = state_.value("graph", sgjson::object());
    // U5.11: the preview takes the whole selection; the model already accepts several
    // objects and derives the boundary between them.
    sgjson names = sgjson::array();
    for (const auto& node : nodes) {
        for (const auto& instance : graph.value("instances", sgjson::array())) {
            if (instance.value("id", std::string{}) == node &&
                instance.value("parent", std::string{}) == currentDefinition_) {
                names.push_back(instance.value("name", std::string{}));
            }
        }
    }
    if (names.empty()) {
        SetStatus("only module instances can be extracted");
        return;
    }
    const std::string name = names.size() == 1 ? names[0].get<std::string>()
                                               : std::to_string(names.size()) + "_objects";
    const sgfs::path dir = sgfs::path(workDir_) / "cli";
    std::error_code ec;
    sgfs::create_directories(dir, ec);
    const sgfs::path graphPath = dir / "extract-graph.json";
    const sgfs::path selectionPath = dir / "extract-selection.json";
    const sgjson selection = names;
    if (!SgWriteFile(graphPath, graph.dump()) || !SgWriteFile(selectionPath, selection.dump())) {
        SetStatus("cannot stage the extraction inputs");
        return;
    }
    SetStatus("preparing the component preview in the background");
    SubmitWith("interactive",
               {"extract-preview", "--graph", graphPath.string(), "--selection",
                selectionPath.string(), "--definition", currentDefinition_, "--mode",
                "frozen-config", "--name", name + "_fragment"},
               "extract-preview",
               [this](const sgjson& decision) {
                   busy_ = false;
                   if (!decision.value("published", false) || !decision.contains("result")) {
                       SetStatus(SgFromUtf8("extraction failed: " +
                                            decision.value("reason",
                                                           std::string("discarded"))));
                       DrainPending();
                       return;
                   }
                   const sgjson& result = decision["result"];
                   ShowExtractPreview(result.value("preview", result));
               });
}

void SgView::ShowExtractPreview(const sgjson& preview) {
    const sgjson payload = preview.is_object() ? preview : sgjson::object();
    if (payload.value("status", std::string{}) != "preview") {
        const sgjson refusal = payload.value("refusal", sgjson::object());
        SetStatus(SgFromUtf8("extraction refused: " +
                             refusal.value("message", std::string("unknown reason"))));
        DrainPending();
        return;
    }
    wxString message = SgFromUtf8("Component preview\n\n");
    message += SgFromUtf8("name: " + payload.value("name", std::string()) + "\n");
    message += SgFromUtf8("mode: " + payload["source"].value("mode", std::string()) + "\n");
    for (const auto& port : payload.value("ports", sgjson::array())) {
        message += SgFromUtf8("  port " + port.value("direction", std::string()) + " " +
                              port.value("name", std::string()) + " (" +
                              std::to_string(port.value("width", 1)) + " bit)\n");
    }
    for (const auto& net : payload.value("internal_nets", sgjson::array())) {
        message += SgFromUtf8("  internal net " + net.get<std::string>() + "\n");
    }
    for (const auto& item : payload.value("diagnostics", sgjson::array())) {
        message += SgFromUtf8("  [" + item.value("severity", std::string()) + "] " +
                              item.value("code", std::string()) + "\n");
    }
    message += SgFromUtf8("\nSave this as a library component?");
    if (wxMessageBox(message, "Extract selection", wxYES_NO | wxNO_DEFAULT, this) != wxYES) {
        SetStatus("extraction preview discarded");
        DrainPending();
        return;
    }
    const sgfs::path previewPath = sgfs::path(workDir_) / "cli" / "extract-preview.json";
    if (!SgWriteFile(previewPath, payload.dump())) {
        SetStatus("cannot stage the preview");
        DrainPending();
        return;
    }
    SetStatus("saving the component in the background");
    SubmitWith("interactive",
               {"extract-save", "--preview", previewPath.string(), "--name",
                payload.value("name", std::string("extracted"))},
               "extract-save",
               [this](const sgjson& decision) {
                   busy_ = false;
                   if (!decision.value("published", false) || !decision.contains("result")) {
                       SetStatus(SgFromUtf8("saving the component failed: " +
                                            decision.value("reason",
                                                           std::string("discarded"))));
                       DrainPending();
                       return;
                   }
                   FinishExtractSave(decision["result"]);
               });
}

void SgView::FinishExtractSave(const sgjson& saved) {
    // The library file sits beside the project, which is where the Library page looks.
    const sgjson entry = saved.value("entry", saved.value("component", sgjson::object()));
    const sgfs::path libraryPath =
        sgfs::path(projectPath_).parent_path() / "fragment-library.json";
    sgjson library = {{"schema", "sigflow.ir/component-template/1"},
                      {"name", "project"},
                      {"scope", "project"},
                      {"locked", true},
                      {"templates", sgjson::array()}};
    if (sgfs::exists(libraryPath)) {
        const std::string text_lib = SgReadFile(libraryPath);
        if (!text_lib.empty()) {
            sgjson parsed = sgjson::parse(text_lib, nullptr, false);
            if (!parsed.is_discarded() && parsed.is_object()) library = parsed;
        }
    }
    sgjson entries = library.value("templates", sgjson::array());
    entries.push_back(entry);
    library["templates"] = entries;
    if (!SgWriteFile(libraryPath, library.dump(2))) {
        SetStatus("cannot write the library file");
        DrainPending();
        return;
    }
    SetStatus(SgFromUtf8("component saved to " + libraryPath.filename().string()));
    RefreshAll();
}

void SgView::Undo() {
    if (busy_) { ++pendingUndo_; return; }
    // U9.1: off the UI thread.  The undo answer already contains the restored state and
    // layout, so nothing else has to be fetched afterwards.
    SubmitAsync("interactive", {"undo"}, "undo", "undo");
}

void SgView::Redo() {
    if (busy_) { ++pendingRedo_; return; }
    // U9.1: off the UI thread.  The undo answer already contains the restored state and
    // layout, so nothing else has to be fetched afterwards.
    SubmitAsync("interactive", {"redo"}, "redo", "redo");
}

void SgView::DeleteSelected(const std::string& nodeId) {
    if (nodeId.empty()) { SetStatus("select an instance first"); return; }
    ApplyOp({{"kind", "delete_instance"}, {"instance", nodeId}});
}

void SgView::MoveNode(const std::string& nodeId, double x, double y) {
    if (nodeId.empty()) return;
    if (busy_) {
        // The canvas has already moved the node locally.  Dropping the write made the node snap
        // back on the next refresh, so it is coalesced into one slot (the last drag wins) and
        // replayed when the in-flight command finishes.
        pendingMove_ = {{"node", nodeId}, {"x", x}, {"y", y}};
        hasPendingMove_ = true;
        return;
    }
    // The canvas already moved the node locally, so this is the layout write behind it.  It
    // used to block the UI for a whole project open on every drag release; now it is one
    // background round trip, and a newer drag supersedes it through the publish gate (the
    // on-disk layout therefore ends up matching the last position, which is what the user
    // sees).
    SubmitAsync("interactive",
                {"layout", "--move", currentDefinition_, nodeId, std::to_string(x),
                 std::to_string(y)},
                "node moved; layout saved", "move-layout");
}

void SgView::EnterDefinition(const std::string& nodeId) {
    if (!layout_.definitions.count(currentDefinition_)) return;
    const auto& nodes = layout_.definitions[currentDefinition_].nodes;
    auto found = nodes.find(nodeId);
    if (found == nodes.end()) return;
    const std::string module = found->second.module;
    for (const auto& definition : state_.value("definitions", sgjson::array())) {
        if (definition.value("name", std::string()) == module) {
            const std::string nextDef = definition.value("id", std::string());
            if (!currentDefinition_.empty() && currentDefinition_ != nextDef) {
                navStack_.push_back(currentDefinition_);
            }
            currentDefinition_ = nextDef;
            // U9.2: keep the camera across the switch; the user arranged that view on purpose.
            canvas_->SetLayoutKeepView(layout_, currentDefinition_);
            if (!searchQuery_.empty()) SearchChanged();
            SetStatus(SgFromUtf8("entered definition " + module));
            WriteProbe();
            return;
        }
    }
    SetStatus("this instance has no definition in the project (read-only IP)");
}

void SgView::OpenModuleByName(const std::string& moduleName) {
    for (const auto& pair : layout_.definitions) {
        if (pair.second.name == moduleName) {
            if (!currentDefinition_.empty() && currentDefinition_ != pair.first) {
                navStack_.push_back(currentDefinition_);
            }
            currentDefinition_ = pair.first;
            canvas_->SetLayout(layout_, currentDefinition_);
            canvas_->ResetView();
            SetStatus(SgFromUtf8("entered " + moduleName));
            WriteProbe();
            return;
        }
    }
}

void SgView::OpenBlockGroupForCellType(const std::string& cellType) {
    if (!canvas_) return;
    canvas_->ExitBlockGroup();
    const auto defIt = layout_.definitions.find(currentDefinition_);
    if (defIt == layout_.definitions.end() || defIt->second.nodes.empty()) {
        pendingFocusQuery_ = cellType;
        SetStatus("Loading editable schematic...");
        return;
    }

    // Parse "rawCellName\tcellType\tdisplayName" (or legacy plain cellType)
    std::string rawName, targetType = cellType, displayName;
    const size_t t1 = cellType.find('\t');
    if (t1 != std::string::npos) {
        rawName = cellType.substr(0, t1);
        const size_t t2 = cellType.find('\t', t1 + 1);
        if (t2 != std::string::npos) {
            targetType = cellType.substr(t1 + 1, t2 - (t1 + 1));
            displayName = cellType.substr(t2 + 1);
        } else {
            targetType = cellType.substr(t1 + 1);
        }
    }

    std::string bestId;
    int bestScore = 0;
    for (const auto& pair : defIt->second.nodes) {
        const SgNode& node = pair.second;
        int score = 0;
        if (!rawName.empty() && node.name == rawName) score = 100;
        else if (!displayName.empty() && node.name == displayName) score = 90;
        else if (!rawName.empty() && node.name.find(rawName) != std::string::npos) score = 70;
        else if (!targetType.empty() && node.cellType == targetType) score = 40;
        if (score > bestScore) {
            bestScore = score;
            bestId = pair.first;
            if (score == 100) break;
        }
    }

    if (!bestId.empty()) {
        canvas_->SelectNode(bestId);
        canvas_->CentreOnNode(bestId);
        const auto& hit = defIt->second.nodes.at(bestId);
        SetStatus(SgFromUtf8("Focused gate: " + (displayName.empty() ? hit.name : displayName) +
                             " (" + hit.cellType + ") — drag a wire to edit, Alt+Up returns"));
    } else {
        SetStatus("Single graph editor ready: click any gate to inspect, drag a wire to edit");
    }
}

void SgView::GoUp() {
    if (canvas_ && canvas_->ExitBlockGroup()) {
        SetStatus("back to module / block overview");
        WriteProbe();
        return;
    }
    while (!navStack_.empty()) {
        const std::string prev = navStack_.back();
        navStack_.pop_back();
        if (layout_.definitions.count(prev)) {
            currentDefinition_ = prev;
            canvas_->SetLayoutKeepView(layout_, currentDefinition_);
            if (!searchQuery_.empty()) SearchChanged();
            SetStatus(SgFromUtf8("back to " + layout_.definitions[prev].name));
            WriteProbe();
            return;
        }
    }
    std::string currentName;
    if (layout_.definitions.count(currentDefinition_))
        currentName = layout_.definitions[currentDefinition_].name;
    if (currentName.empty() || currentDefinition_ == layout_.top) {
        if (auto* book = dynamic_cast<wxNotebook*>(GetParent())) {
            if (book->GetPageCount() > 0 && book->GetSelection() != 0) {
                book->SetSelection(0);
                WriteProbe();
                return;
            }
        }
        currentDefinition_ = layout_.top;
        canvas_->SetLayout(layout_, currentDefinition_);
        if (!searchQuery_.empty()) SearchChanged();
        WriteProbe();
        return;
    }
    for (const auto& pair : layout_.definitions) {
        for (const auto& node : pair.second.nodes) {
            if (node.second.module == currentName) {
                currentDefinition_ = pair.first;
                // U9.2: going back up keeps the camera too, so enter/leave is not a jump-cut.
                canvas_->SetLayoutKeepView(layout_, currentDefinition_);
                if (!searchQuery_.empty()) SearchChanged();
                SetStatus(SgFromUtf8("back to " + pair.second.name));
                WriteProbe();
                return;
            }
        }
    }
    currentDefinition_ = layout_.top;
    canvas_->SetLayout(layout_, currentDefinition_);
    if (!searchQuery_.empty()) SearchChanged();
    WriteProbe();
}

void SgView::OpenSavePage() {
    if (busy_) {
        // Ctrl+S pressed while another command runs: queue it, never re-enter
        // the CLI bridge concurrently.
        pendingSave_ = true;
        return;
    }
    // U9.1: building the candidate and verifying it are two full project opens, and they used
    // to freeze the window before the review dialog appeared.  They now run in the background;
    // the dialog opens when the verified report arrives.  The commit below stays synchronous on
    // purpose: it is the irreversible stage, it happens with the dialog closed, and the plan
    // forbids tearing it down half-way.
    RequestSaveCandidate({});
}

void SgView::RequestSaveCandidate(const std::vector<std::string>& selection) {
    std::vector<std::string> args = {"candidate"};
    for (const auto& group : selection) {
        args.push_back("--select");
        args.push_back(group);
    }
    SetStatus("building the candidate in the background; the canvas stays usable");
    SubmitWith("interactive", args, "candidate",
               [this, selection](const sgjson& decision) {
                   busy_ = false;
                   if (!decision.value("published", false) ||
                       !decision.contains("result")) {
                       SetStatus(SgFromUtf8("cannot build the candidate: " +
                                            decision.value("reason",
                                                           std::string("discarded"))));
                       DrainPending();
                       return;
                   }
                   const sgjson& result = decision["result"];
                   if (!result.value("ok", false)) {
                       SetStatus(SgFromUtf8("cannot build the candidate: " +
                                            result.value("error", sgjson::object())
                                                .value("message", std::string("refused"))));
                       DrainPending();
                       return;
                   }
                   RequestSaveVerify(result.value("candidate", sgjson::object()), selection);
               });
}

void SgView::RequestSaveVerify(const sgjson& candidate,
                               const std::vector<std::string>& selection) {
    SetStatus("verifying the candidate in the background");
    SubmitWith("interactive", {"verify"}, "verify",
               [this, candidate, selection](const sgjson& decision) {
                   busy_ = false;
                   if (!decision.value("published", false) ||
                       !decision.contains("result")) {
                       SetStatus(SgFromUtf8("verification could not run: " +
                                            decision.value("reason",
                                                           std::string("discarded"))));
                       DrainPending();
                       return;
                   }
                   const sgjson& result = decision["result"];
                   ShowSaveDialog(candidate, result.value("report", sgjson::object()),
                                  selection);
               });
}

void SgView::DrainBridgeForCommit() {
    if (!bridge_) return;
    // Cancel everything queued for this revision (a hover query is the only thing that can be
    // in flight while `busy_` is false), then wait - bounded - for the single worker to become
    // idle.  Waiting here is deliberate: the commit is already synchronous, and letting a
    // query's `open` write the session while the commit writes it is exactly the race `busy_`
    // exists to prevent.
    bridge_->CancelGeneration(projectPath_, requestGeneration_);
    for (int waited = 0; waited < 3000 && bridge_->Busy(); waited += 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void SgView::ShowSaveDialog(const sgjson& candidate, const sgjson& report,
                            const std::vector<std::string>& selection) {
    DrainBridgeForCommit();
    const sgfs::path dialogProbe = sgfs::path(workDir_) / "dialog_probe.json";
    std::error_code removeError;
    sgfs::remove(dialogProbe, removeError);
    SgSaveDialog dialog(this, candidate, report, selection, dialogProbe.string());
    const int result = dialog.ShowModal();
    if (result == dialog.RegenerateId()) {
        // Regenerate is another candidate+verify round, so it goes back through the background
        // path instead of blocking the dialog's caller.
        RequestSaveCandidate(dialog.SelectedGroups());
        return;
    }
    if (result != wxID_OK) {
        SetStatus("candidate cancelled; the draft is kept");
        DrainPending();
        return;
    }
    const std::vector<std::string> chosen = dialog.SelectedGroups();
    if (chosen.empty()) {
        SetStatus("no change group selected");
        DrainPending();
        return;
    }
    std::vector<std::string> commitArgs = {"commit"};
    for (const auto& group : chosen) {
        commitArgs.push_back("--select");
        commitArgs.push_back(group);
    }
    busy_ = true;
    sgjson commitOut;
    std::string error;
    const bool ok = RunCli(commitArgs, &commitOut, &error);
    if (ok) {
        sgjson reopened;
        std::string reopenError;
        // Reopen the *persisted* session: the commit already re-synthesised
        // the baseline and replayed the unselected operations.  A --rebuild
        // here would throw that remaining draft away.
        RunCli({"open", "--config", projectPath_}, &reopened, &reopenError);
        // Adopted through the same path as every other result, so `draftRevision_`, the request
        // generation and the published identity move with it.  Assigning state_/layout by hand
        // left the gate comparing a new digest against an old revision.
        if (reopened.contains("state")) AdoptResult(reopened);
    }
    busy_ = false;
    if (!ok) {
        SetStatus(SgFromUtf8("commit refused: " + error));
        DrainPending();
        return;
    }
    RefreshAll();
    SetStatus("committed and re-synthesised; the same canvas shows the new netlist");
    WriteProbe();
}


wxString SgView::StatusText() const {
    if (bar_) return bar_->GetStatusText(0);
    return status_ ? status_->GetLabel() : wxString();
}

void SgView::SetStatus(const wxString& text) {
    const wxString second = SgFromUtf8(
        "def " + currentDefinition_.substr(0, 8) +
        " | rev " + std::to_string(state_.value("revision", 0)));
    if (bar_) {
        bar_->SetStatusText(text, 0);
        bar_->SetStatusText(second, 1);
    } else if (status_) {
        status_->SetLabel(text + "    " + second);
    }
    WriteProbe();
}

void SgView::RegisterPinDrag(const std::string& node, const std::string& pin,
                              bool isOutput) {
    SetStatus(SgFromUtf8(std::string("drag ") + node + "." + pin +
                         (isOutput ? " -> an input pin (replace)"
                                   : " (move this connection) -> input, blank to "
                                     "disconnect")));
}

// --------------------------------------------------------------------------- //
// T8.3 view-only commands (search / fan-in-out / collapse / bus bits)
//
// None of these call ApplyOp: they only change what the canvas draws and what
// the probe publishes, so the draft revision, the layout file and the source
// files stay exactly as they were.
// --------------------------------------------------------------------------- //
void SgView::SearchChanged() {
    searchQuery_ = search_ ? SgToUtf8(search_->GetValue()) : std::string();
    searchMatches_.clear();
    searchCurrent_ = -1;
    const std::string needle = SgLower(searchQuery_);
    const SgDefinitionLayout* definition = canvas_ ? canvas_->CurrentDefinition() : nullptr;
    if (!needle.empty() && definition) {
        for (const auto& item : definition->nodes) {
            const std::string haystack = SgLower(item.second.name + " " +
                                                 item.second.module + " " +
                                                 item.second.cellType);
            if (haystack.find(needle) == std::string::npos) continue;
            searchMatches_.push_back({item.first, item.second.name});
        }
        std::sort(searchMatches_.begin(), searchMatches_.end(),
                  [](const std::pair<std::string, std::string>& a,
                     const std::pair<std::string, std::string>& b) {
                      if (a.second != b.second) return a.second < b.second;
                      return a.first < b.first;
                  });
    }
    ApplySearchState(false);
}

void SgView::ApplySearchState(bool centre) {
    if (!canvas_) return;
    std::vector<std::string> ids;
    for (const auto& item : searchMatches_) ids.push_back(item.first);
    std::string current;
    if (searchCurrent_ >= 0 && searchCurrent_ < static_cast<int>(searchMatches_.size()))
        current = searchMatches_[searchCurrent_].first;
    canvas_->SetSearchMatches(ids, current);
    if (centre && !current.empty()) canvas_->CentreOnNode(current);
    if (searchInfo_) {
        std::string text;
        if (searchQuery_.empty()) {
            text = "I/O fan-in-fan-out - B bus bits - Ctrl+E collapse";
        } else if (searchMatches_.empty()) {
            text = "no node matches \"" + searchQuery_ + "\"";
        } else {
            text = std::to_string(searchMatches_.size()) + " match(es)";
            if (searchCurrent_ >= 0)
                text += ", " + std::to_string(searchCurrent_ + 1) + " at " +
                        searchMatches_[searchCurrent_].second;
            else
                text += " - press Enter to centre the first";
        }
        searchInfo_->SetLabel(SgFromUtf8(text));
    }
    canvas_->Refresh();
    WriteProbe();
}

void SgView::SearchNext() {
    if (search_ && searchQuery_ != SgToUtf8(search_->GetValue())) SearchChanged();
    if (searchMatches_.empty()) {
        SetStatus(searchQuery_.empty() ? "type a name in the search box first"
                                       : "no node matches the search");
        WriteProbe();
        return;
    }
    searchCurrent_ = (searchCurrent_ + 1) % static_cast<int>(searchMatches_.size());
    ApplySearchState(true);
    SetStatus(SgFromUtf8("search: " + searchMatches_[searchCurrent_].second + " (" +
                         std::to_string(searchCurrent_ + 1) + "/" +
                         std::to_string(searchMatches_.size()) + ")"));
}

void SgView::SearchClear() {
    searchQuery_.clear();
    searchMatches_.clear();
    searchCurrent_ = -1;
    if (search_ && !search_->GetValue().empty()) search_->ChangeValue(wxString());
    ApplySearchState(false);
}

void SgView::CollapseSelected() {
    if (canvas_) canvas_->CollapseSelected();
}

void SgView::ExpandSelected() {
    if (canvas_) canvas_->ExpandSelected();
}

void SgView::ToggleBusExpand() {
    if (canvas_) canvas_->ToggleBusExpand();
}

void SgView::ToggleHighlight(bool incoming) {
    if (canvas_) canvas_->ToggleHighlight(incoming);
}

void SgView::ClearHighlight() {
    if (!canvas_) return;
    canvas_->ClearHighlight();
    SetStatus("highlight cleared");
}

void SgView::OnSearchText(wxCommandEvent& event) {
    event.Skip();
    SearchChanged();
}

void SgView::OnSearchEnter(wxCommandEvent&) { SearchNext(); }

void SgView::OnSearchCancel(wxCommandEvent&) {
    SearchClear();
    SetStatus("search cleared");
}

void SgView::OnSearchKey(wxKeyEvent& event) {
    const int key = event.GetKeyCode();
    if (key == WXK_ESCAPE) {
        // Escape in the search box clears the query and the match highlight and
        // hands the keyboard back to the canvas, so I/O/B/Ctrl+E work again.
        SearchClear();
        if (canvas_) canvas_->SetFocus();
        SetStatus("search cleared");
        return;
    }
    if (key == WXK_DOWN) { SearchNext(); return; }
    event.Skip();
}

void SgView::OnMenuCollapse(wxCommandEvent&) { CollapseSelected(); }
void SgView::OnMenuExpand(wxCommandEvent&) { ExpandSelected(); }
void SgView::OnMenuBus(wxCommandEvent&) { ToggleBusExpand(); }
void SgView::OnMenuFanIn(wxCommandEvent&) { ToggleHighlight(true); }
void SgView::OnMenuFanOut(wxCommandEvent&) { ToggleHighlight(false); }

void SgView::OnMenuFind(wxCommandEvent&) {
    if (!search_) return;
    search_->SetFocus();
    search_->SelectAll();
}

void SgView::WriteProbe() {
    // Nothing is published before the project is loaded: a partially built page
    // must not present stale or empty state to the mouse harness.
    if (!loaded_ || probePath_.empty() || canvas_ == nullptr) return;
    if (!state_.is_object()) return;
    sgjson probe;
    probe["schema"] = "sigflow.sgraph-probe/1";
    // The harness moves and measures the top-level *frame*, while this view is a
    // child panel: reporting the panel rect made the probe's origin differ from the
    // frame by the border/caption and broke every window-anchored check.  Report the
    // top-level window; fall back to this panel only when there is none.
    const wxWindow* top = wxGetTopLevelParent(const_cast<SgView*>(this));
    const wxRect window = top != nullptr ? top->GetScreenRect() : GetScreenRect();
    probe["window"] = {{"x", window.x}, {"y", window.y},
                       {"w", window.width}, {"h", window.height}};
    probe["revision"] = state_.value("revision", 0);
    probe["ops"] = state_.value("ops", sgjson::array()).size();
    probe["draft_id"] = state_.value("draft_id", std::string());
    probe["can_submit"] = state_.value("can_submit", false);
    probe["busy"] = busy_;
    probe["status"] = SgToUtf8(StatusText());
    probe["definition"] = currentDefinition_;
    if (layout_.definitions.count(currentDefinition_))
        probe["definition_name"] = layout_.definitions[currentDefinition_].name;

    // The canvas draws a view copy of the layout (collapse + bus expansion), so
    // the probe publishes exactly that effective geometry: a collapsed node has
    // no pins, an expanded bus has one pin per bit.
    const SgDefinitionLayout* definition = canvas_->CurrentDefinition();
    const auto hovered = canvas_->HoveredPin();
    std::string hover_name;
    if (!hovered.first.empty() && definition) {
        auto found = definition->nodes.find(hovered.first);
        if (found != definition->nodes.end()) hover_name = found->second.name;
    }
    probe["hover"] = {{"node", hovered.first}, {"pin", hovered.second},
                      {"name", hover_name}};
    const wxPoint client_origin = canvas_->ClientToScreen(wxPoint(0, 0));
    const wxPoint mouse = wxGetMousePosition();
    probe["client_origin"] = {{"x", client_origin.x}, {"y", client_origin.y}};
    probe["mouse"] = {{"x", mouse.x}, {"y", mouse.y}};
    const wxSize canvas_size = canvas_->GetClientSize();
    probe["canvas"] = {{"x", client_origin.x}, {"y", client_origin.y},
                       {"w", canvas_size.x}, {"h", canvas_size.y}};
    probe["selected"] = canvas_->SelectedNode();
    // U5.2: the gesture machine reports its state, so a launch can be checked for
    // "nothing is running" without a mouse.
    probe["gesture"] = sigflow::viewer::SgGesture::Name(canvas_->CurrentGesture());
    probe["pins"] = sgjson::array();
    probe["nodes"] = sgjson::array();
    if (definition) {
        for (const auto& item : definition->nodes) {
            for (const auto& entry : item.second.pins) {
                const wxPoint point = canvas_->PinScreenPosition(item.first,
                                                                 entry.first);
                sgjson pin = {{"node", item.first},
                              {"node_name", item.second.name},
                              {"pin", entry.first},
                              {"direction", entry.second.side == "right"
                                                ? "output" : "input"},
                              {"width", entry.second.width},
                              {"x", point.x}, {"y", point.y}};
                if (entry.second.bit >= 0) {
                    pin["bit"] = entry.second.bit;
                    pin["bus_pin"] = entry.second.bitOf;
                }
                probe["pins"].push_back(pin);
            }
            const wxRect rect = canvas_->NodeScreenRect(item.second);
            probe["nodes"].push_back({{"id", item.first},
                                      {"name", item.second.name},
                                      {"kind", item.second.kind},
                                      {"module", item.second.module},
                                      {"collapsed", item.second.collapsed},
                                      {"bus_expanded", item.second.busExpanded},
                                      {"pin_count", item.second.pins.size()},
                                      {"x", rect.x}, {"y", rect.y},
                                      {"w", rect.width}, {"h", rect.height}});
        }
    }

    // --- T8.3 view state -------------------------------------------------- //
    sgjson search = {{"query", searchQuery_}, {"current", searchCurrent_},
                     {"matches", sgjson::array()},
                     {"match_ids", sgjson::array()},
                     {"match_names", sgjson::array()}};
    for (const auto& item : searchMatches_) {
        search["matches"].push_back({{"id", item.first}, {"name", item.second}});
        search["match_ids"].push_back(item.first);
        search["match_names"].push_back(item.second);
    }
    if (search_) {
        const wxRect box = search_->GetScreenRect();
        search["box"] = {{"x", box.x}, {"y", box.y},
                         {"w", box.width}, {"h", box.height},
                         {"cx", box.x + box.width / 2},
                         {"cy", box.y + box.height / 2}};
        search["focused"] = search_->HasFocus();
    }
    probe["search"] = search;

    sgjson highlight = {{"mode", canvas_->HighlightMode()},
                        {"nodes", canvas_->HighlightNodes()},
                        {"node_names", sgjson::array()},
                        {"edges", sgjson::array()},
                        {"edge_ids", canvas_->HighlightEdgeIds()}};
    for (const auto& nodeId : canvas_->HighlightNodes()) {
        std::string name = nodeId;
        if (definition) {
            auto found = definition->nodes.find(nodeId);
            if (found != definition->nodes.end()) name = found->second.name;
        }
        highlight["node_names"].push_back(name);
    }
    if (definition) {
        for (const auto& edge : definition->edges) {
            if (!canvas_->EdgeHighlighted(edge)) continue;
            highlight["edges"].push_back({{"id", edge.id},
                                          {"net", edge.net},
                                          {"width", edge.width},
                                          {"from", edge.fromOwner},
                                          {"from_pin", edge.fromPin},
                                          {"to", edge.toOwner},
                                          {"to_pin", edge.toPin}});
        }
    }
    probe["highlight"] = highlight;
    probe["collapsed"] = canvas_->CollapsedIds();
    std::string bus_name;
    if (definition && !canvas_->BusNode().empty()) {
        auto found = definition->nodes.find(canvas_->BusNode());
        if (found != definition->nodes.end()) bus_name = found->second.name;
    }
    probe["bus"] = {{"node", canvas_->BusNode()},
                    {"node_name", bus_name},
                    {"expanded", canvas_->BusExpanded()}};
    probe["view"] = {{"search_matches", canvas_->SearchMatchIds().size()},
                     {"search_current", canvas_->SearchCurrentId()}};
    SgWriteFile(sgfs::path(probePath_), probe.dump(1));
}

void SgView::OnSave(wxCommandEvent&) { OpenSavePage(); }
void SgView::OnUndo(wxCommandEvent&) { Undo(); }
void SgView::OnRedo(wxCommandEvent&) { Redo(); }
void SgView::OnRefresh(wxCommandEvent&) { RefreshAll(); }
void SgView::OnUp(wxCommandEvent&) { GoUp(); }

void SgView::OnDiscard(wxCommandEvent&) {
    if (busy_) {
        SetStatus("a command is still running; discard when it finishes");
        return;
    }
    // U9.1: the discard already answers with the new state and layout, so one background round
    // trip replaces "discard then refresh" (two opens) and the canvas stays live meanwhile.
    SubmitAsync("interactive", {"discard"}, "draft discarded", "discard");
}

void SgView::OnDelete(wxCommandEvent&) { DeleteSelected(canvas_->SelectedNode()); }
void SgView::OnExit(wxCommandEvent&) { Close(true); }

// --------------------------------------------------------------------------- //
// hosts: standalone frame (--single-graph) and embedded view (main RTL tab)
// --------------------------------------------------------------------------- //
SgFrame::SgFrame(const std::string& projectPath, const std::string& workDir,
                 const std::string& probePath)
    : wxFrame(nullptr, wxID_ANY, "RTL Viewer - single optimized graph",
              wxDefaultPosition, wxSize(1400, 900)) {
    view_ = new SgView(this, projectPath, workDir, probePath);
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(view_, 1, wxEXPAND);
    SetSizer(sizer);
    SetSize(1400, 900);
}

wxFrame* CreateSingleGraphFrame(const wxString& projectPath, const wxString& workDir,
                                const wxString& probePath) {
    return new SgFrame(SgToUtf8(projectPath), SgToUtf8(workDir),
                       SgToUtf8(probePath));
}

SgView* CreateSingleGraphView(wxWindow* parent, const wxString& projectPath,
                              const wxString& workDir, const wxString& probePath) {
    return new SgView(parent, SgToUtf8(projectPath), SgToUtf8(workDir),
                      SgToUtf8(probePath));
}

void SingleGraphOpenModule(wxWindow* view, const std::string& moduleName) {
    if (auto* sg = dynamic_cast<SgView*>(view)) sg->OpenModuleByName(moduleName);
}

void SingleGraphOpenClusterForCellType(wxWindow* view, const std::string& cellType) {
    if (auto* sg = dynamic_cast<SgView*>(view)) sg->OpenBlockGroupForCellType(cellType);
}

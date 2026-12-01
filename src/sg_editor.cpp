// sg_editor.cpp — the single-graph canvas: rendering and real mouse gestures.
//
// Gestures (real press/move/release, not test callbacks):
//   * press an output pin, drag, release on an input pin  -> connect / replace,
//   * press an already connected input pin, drag away, release on another input
//     -> the connection is moved (rewire semantics),
//   * press a connected input pin and release on blank space -> disconnect,
//   * click a node to select, Delete removes an instance (connections dangle,
//     nothing is silently bypassed),
//   * double click an instance rectangle enters its definition, Alt+Up returns,
//   * Ctrl+Z / Ctrl+Y undo and redo the draft, Ctrl+S opens the save page.
//
// T8.3 canvas operations (all view-only — no semantic object and no session
// state is touched, so Ctrl+S / commit are unaffected):
//   * I / O highlight the fan-in (drivers) or fan-out (loads) of the selected
//     node; clicking blank space or Escape clears it,
//   * B splits the selected node's multi-bit pins into one row per bit and B
//     again merges them back (the port keeps its width in the graph),
//   * search is typed into the page's search box (see sg_editor_frame.cpp); the
//     canvas marks the matches and centres the current one,
//   * Ctrl+E collapses the selected instance/cell to a compact rectangle with
//     no pins, Ctrl+Shift+E expands it again (per-session, per-object state).
//
// The canvas draws a *view copy* of the parsed layout (SgCanvas::view_): the
// collapse and bus-expansion flags are applied to that copy only, so the layout
// JSON, the draft revision and the source files never change.
#include "sg_editor.h"

#include <wx/dcbuffer.h>
#include <wx/graphics.h>

SgCanvas::SgCanvas(wxWindow* parent, SgView* frame)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
              wxBORDER_NONE | wxWANTS_CHARS),
      frame_(frame) {
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetBackgroundColour(SgBg());
    // The LOD thresholds are environment knobs, so a measurement run can change one without
    // rebuilding.  Without this the defaults would silently win and the knobs would do
    // nothing.
    lod_.text_min_scale = sigflow::graph_edit::perf::LodTextMinScale();
    lod_.detail_min_scale = sigflow::graph_edit::perf::LodDetailMinScale();
    Bind(wxEVT_PAINT, &SgCanvas::OnPaint, this);
    Bind(wxEVT_LEFT_DOWN, &SgCanvas::OnLeftDown, this);
    Bind(wxEVT_LEFT_UP, &SgCanvas::OnLeftUp, this);
    Bind(wxEVT_MOTION, &SgCanvas::OnMotion, this);
    Bind(wxEVT_MOUSEWHEEL, &SgCanvas::OnWheel, this);
    Bind(wxEVT_KEY_DOWN, &SgCanvas::OnKeyDown, this);
    Bind(wxEVT_LEFT_DCLICK, &SgCanvas::OnDoubleClick, this);
    Bind(wxEVT_RIGHT_UP, &SgCanvas::OnRightUp, this);
    Bind(wxEVT_MOUSE_CAPTURE_LOST, &SgCanvas::OnCaptureLost, this);
    Bind(wxEVT_KILL_FOCUS, &SgCanvas::OnFocusLost, this);
}

// --------------------------------------------------------------------------- //
// performance U9.2 / plan §4.6: what a layout swap costs
// --------------------------------------------------------------------------- //
namespace {

// FNV-1a over the geometry that decides what is drawn and hit-tested: definition ids and names,
// each node's id, box and pin positions, and each edge's endpoints.  Names and labels are included
// because a rename has to repaint, even though it changes no geometry.
std::uint64_t LayoutDigest(const SgLayout& layout) {
    std::uint64_t hash = 1469598103934665603ull;
    const auto mix = [&hash](const void* data, std::size_t size) {
        const unsigned char* bytes = static_cast<const unsigned char*>(data);
        for (std::size_t index = 0; index < size; ++index) {
            hash ^= static_cast<std::uint64_t>(bytes[index]);
            hash *= 1099511628211ull;
        }
    };
    const auto mixString = [&mix](const std::string& text) {
        mix(text.data(), text.size());
        const unsigned char separator = 0xff;
        mix(&separator, 1);
    };
    const auto mixDouble = [&mix](double value) { mix(&value, sizeof(value)); };
    for (const auto& definitionPair : layout.definitions) {
        mixString(definitionPair.first);
        mixString(definitionPair.second.name);
        for (const auto& nodePair : definitionPair.second.nodes) {
            const SgNode& node = nodePair.second;
            mixString(nodePair.first);
            mixString(node.name);
            mixString(node.cellType);
            mixString(node.module);
            mixDouble(node.x);
            mixDouble(node.y);
            mixDouble(node.w);
            mixDouble(node.h);
            const unsigned char kind = static_cast<unsigned char>(node.kind.size());
            mix(&kind, 1);
            for (const auto& pinPair : node.pins) {
                mixString(pinPair.first);
                mixString(pinPair.second.displayName);
                mixDouble(pinPair.second.x);
                mixDouble(pinPair.second.y);
            }
        }
        for (const auto& edge : definitionPair.second.edges) {
            mixString(edge.id);
            mixString(edge.net);
            mixDouble(edge.x1);
            mixDouble(edge.y1);
            mixDouble(edge.x2);
            mixDouble(edge.y2);
        }
    }
    return hash;
}

}  // namespace

std::string SgCanvas::LayoutTimingsJson() const {
    sigflow::graph_edit::perf::Json timings = {
        {"copy_ms", layoutTimings_.copy_ms},
        {"view_ms", layoutTimings_.view_ms},
        {"index_ms", layoutTimings_.index_ms},
        {"applies", layoutTimings_.applies},
        {"skips", layoutTimings_.skips},
        {"last_nodes", layoutTimings_.last_nodes},
        {"last_edges", layoutTimings_.last_edges}};
    return timings.dump();
}

std::string SgCanvas::MemoryJson() const {
    // Structural bytes plus owned characters.  Deliberately an estimate: a std::map node carries
    // its own overhead that differs between allocators, so the honest thing is to say what is
    // counted (and the numbers are used for comparisons between sizes, not as absolute truth).
    const auto definitionBytes = [](const SgDefinitionLayout& definition) {
        std::size_t bytes = 0;
        for (const auto& nodePair : definition.nodes) {
            const SgNode& node = nodePair.second;
            bytes += sizeof(SgNode) + nodePair.first.size() + node.name.size() +
                     node.cellType.size() + node.module.size() + node.definition.size();
            for (const auto& pinPair : node.pins) {
                bytes += sizeof(SgPin) + pinPair.first.size() + pinPair.second.name.size() +
                         pinPair.second.displayName.size() + pinPair.second.side.size();
            }
        }
        for (const auto& edge : definition.edges) {
            bytes += sizeof(SgEdge) + edge.id.size() + edge.net.size() + edge.fromOwner.size() +
                     edge.fromPin.size() + edge.toOwner.size() + edge.toPin.size();
        }
        return bytes;
    };
    std::size_t layoutBytes = 0;
    std::size_t definitions = 0;
    std::size_t layoutNodes = 0;
    std::size_t layoutEdges = 0;
    for (const auto& pair : layout_.definitions) {
        layoutBytes += definitionBytes(pair.second) + pair.first.size() + pair.second.name.size();
        ++definitions;
        layoutNodes += pair.second.nodes.size();
        layoutEdges += pair.second.edges.size();
    }
    const std::size_t viewBytes = definitionBytes(view_);
    std::size_t indexBytes = 0;
    const sgjson index = sgjson::parse(IndexStatsJson(), nullptr, false);
    if (index.is_object()) {
        // Cells plus one entry per node and per edge, as the index stores them.
        const long cells = index["last_query"].is_object()
                               ? index["last_query"].value("cells", 0L)
                               : 0L;
        indexBytes = static_cast<std::size_t>(cells) * (sizeof(void*) * 4) +
                     (view_.nodes.size() + view_.edges.size()) * (sizeof(void*) * 3);
    }
    const sigflow::graph_edit::perf::Json memory = {
        {"schema", "sigflow.ir/perf-memory/1"},
        {"definitions", definitions},
        {"layout_nodes", layoutNodes},
        {"layout_edges", layoutEdges},
        {"layout_bytes", layoutBytes},
        {"view_bytes", viewBytes},
        {"index_bytes", indexBytes},
        {"label_cache_entries", labelMetrics_.size()},
        {"total_bytes", layoutBytes + viewBytes + indexBytes},
        {"note", "estimate: structural bytes plus owned characters; std::map/table overhead is not "
                 "counted, so use it to compare sizes, not as absolute truth."}};
    return memory.dump();
}

void SgCanvas::SetLayout(const SgLayout& layout, const std::string& definitionId) {
    using Clock = std::chrono::steady_clock;
    const std::string target =
        (definitionId.empty() || layout.definitions.find(definitionId) ==
                                     layout.definitions.end())
            ? layout.top
            : definitionId;
    // performance U9.2 / plan §4.6: a refresh that carries the same document must not pay for a
    // second deep copy plus a full index rebuild.  The digest covers geometry *and* names, so a
    // rename still repaints; only a genuinely identical document is skipped.
    const bool checkUnchanged = sigflow::graph_edit::perf::SkipUnchangedLayout();
    std::uint64_t digest = 0;
    if (checkUnchanged) digest = LayoutDigest(layout);
    const bool unchanged = checkUnchanged && digest == layout_digest_ && target == definitionId_;
    if (unchanged) {
        ++layoutTimings_.skips;
        // The view, the index and the selection are already consistent with this document; only
        // the pixels may be stale.
        Refresh();
        return;
    }

    Clock::time_point start = Clock::now();
    if (target != definitionId_) activeGroupId_.clear();
    layout_ = layout;
    definitionId_ = target;
    layoutTimings_.copy_ms +=
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    start = Clock::now();
    gesture_.Cancel();
    dragging_ = false;
    panning_ = false;
    movingNode_ = false;
    RebuildView();
    layoutTimings_.view_ms +=
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    layout_digest_ = digest;
    ++layoutTimings_.applies;
    layoutTimings_.last_nodes = static_cast<long>(view_.nodes.size());
    layoutTimings_.last_edges = static_cast<long>(view_.edges.size());
    RecomputeHighlight();
    Refresh();
}

// performance U9.2: switching definition keeps the camera.  Entering a sub-definition used to
// call ResetView(), so a double-click threw away the pan and zoom the user had just arranged -
// the plan asks for the viewport to be kept across a hierarchy switch, and the only state that
// cannot survive is a selection whose id belongs to the definition being left behind.
//
// The selection is remembered per definition instead of being thrown away: a node id belongs to
// exactly one definition, so "select u, step into u's body, step back out" should end with u
// selected again.  That is what "preserved by reliable identity" means here - the identity is the
// id, not the position on screen.
void SgCanvas::SetLayoutKeepView(const SgLayout& layout, const std::string& definitionId) {
    const double scale = scale_;
    const double offsetX = offsetX_;
    const double offsetY = offsetY_;
    // Remember what was selected in the definition being left, so coming back restores it.
    if (!selected_.empty()) selectionByDefinition_[definitionId_] = selected_;
    SetLayout(layout, definitionId);
    scale_ = scale;
    offsetX_ = offsetX;
    offsetY_ = offsetY;
    const auto remembered = selectionByDefinition_.find(definitionId_);
    if (remembered != selectionByDefinition_.end() &&
        view_.nodes.find(remembered->second) != view_.nodes.end()) {
        selected_ = remembered->second;
        RecomputeHighlight();
    } else if (!selected_.empty() && view_.nodes.find(selected_) == view_.nodes.end()) {
        // A selection that is not in the new definition is no longer a selection.  Dropping it is
        // the honest outcome; keeping a dangling id would make the next edit act on nothing.
        selected_.clear();
        RecomputeHighlight();
    }
    Refresh();
}

const SgDefinitionLayout* SgCanvas::CurrentDefinition() const {
    return view_.id.empty() ? nullptr : &view_;
}

void SgCanvas::SetIssues(const std::map<std::string, std::string>& issues) {
    issues_ = issues;
    Refresh();
}

void SgCanvas::SelectNode(const std::string& nodeId) {
    selected_ = nodeId;
    RecomputeHighlight();
    Refresh();
}

void SgCanvas::ResetView() {
    scale_ = 1.0;
    offsetX_ = 20;
    offsetY_ = 20;
    Refresh();
}

// --------------------------------------------------------------------------- //
// performance U9.2: the frame benchmark's only hook into the camera.  It changes the same
// two numbers a drag/scroll changes, so the frames it produces are the frames a user would
// produce - there is no separate "benchmark drawing path" that could be faster than the real
// one and flatter it.
// --------------------------------------------------------------------------- //
void SgCanvas::BenchCamera(double dx, double dy, double scale) {
    offsetX_ += dx;
    offsetY_ += dy;
    if (scale > 0.0) {
        // Zoom about the viewport centre, the way the wheel handler does.
        const wxSize size = GetClientSize();
        const double cx = size.x / 2.0;
        const double cy = size.y / 2.0;
        const double next = std::clamp(scale, 0.05, 8.0);
        offsetX_ = cx - (cx - offsetX_) * (next / scale_);
        offsetY_ = cy - (cy - offsetY_) * (next / scale_);
        scale_ = next;
    }
}

int SgCanvas::NodeCount() const { return static_cast<int>(view_.nodes.size()); }
int SgCanvas::EdgeCount() const { return static_cast<int>(view_.edges.size()); }

// performance U9.2: the one place that turns the canvas's view state into backend-neutral
// geometry.  It mirrors the paint loop's decisions - same cull set, same LOD thresholds, same
// colours - and emits screen-space pixels, because the GL shader takes a viewport uniform and
// raw pixel coordinates.  Text is deliberately absent: the wx path draws strings inline, the GL
// prototype would need a glyph atlas, and mixing the two would make the timing comparison a
// comparison of text engines.  Rounded corners become square ones for the same reason (a
// rounded quad is a 9-vertex fan, which would move the cost rather than remove it).
void SgCanvas::MeasureLabel(const std::string& text, int px, bool bold, bool italic,
                            double* width, double* height) const {
    namespace perf = sigflow::graph_edit::perf;
    const std::string key = text + "|" + std::to_string(px) + (bold ? "b" : "") +
                            (italic ? "i" : "");
    const auto cached = labelMetrics_.find(key);
    if (cached != labelMetrics_.end()) {
        if (width != nullptr) *width = cached->second.first;
        if (height != nullptr) *height = cached->second.second;
        return;
    }
    int textWidth = 0;
    int textHeight = 0;
    {
        wxBitmap probe(1, 1);
        wxMemoryDC dc(probe);
        dc.SetFont(wxFont(px, wxFONTFAMILY_DEFAULT,
                          italic ? wxFONTSTYLE_ITALIC : wxFONTSTYLE_NORMAL,
                          bold ? wxFONTWEIGHT_BOLD : wxFONTWEIGHT_NORMAL));
        dc.GetTextExtent(wxString::FromUTF8(text.c_str()), &textWidth, &textHeight);
    }
    labelMetrics_[key] = {static_cast<double>(textWidth), static_cast<double>(textHeight)};
    if (width != nullptr) *width = textWidth;
    if (height != nullptr) *height = textHeight;
}

void SgCanvas::BuildTexts(std::vector<sigflow::graph_edit::perf::TextRequest>* texts) {
    namespace perf = sigflow::graph_edit::perf;
    if (texts == nullptr) return;
    texts->clear();
    const SgDefinitionLayout* definition = CurrentDefinition();
    if (definition == nullptr) return;
    // The same LOD decisions the wx path makes, so a low zoom drops the same labels in both.
    const int lodLevel = lod_.Level(scale_);
    const bool drawText = lod_.DrawText(scale_) && lodLevel < 2;
    const bool drawBodyDetail = lodLevel < 2;
    if (!drawText) return;

    const auto rgba = [](const wxColour& colour) {
        return perf::Rgba(colour.Red(), colour.Green(), colour.Blue());
    };
    const auto label = [&](double x, double y, const std::string& text, int px, bool bold,
                           bool italic, std::uint32_t colour) {
        perf::TextRequest request;
        request.x = x;
        request.y = y;
        request.text = text;
        request.px = px;
        request.bold = bold;
        request.italic = italic;
        request.rgba = colour;
        texts->push_back(request);
    };

    const bool culled = perf::VisibleOnly();
    std::vector<std::string> visibleNodes;
    std::vector<std::string> visibleEdges;
    if (culled) CollectVisible(&visibleNodes, &visibleEdges);

    // Net labels ride on the wire, so they are placed from the same elbow midpoint.
    std::vector<std::size_t> edgeOrder;
    if (!culled) {
        edgeOrder.resize(definition->edges.size());
        for (std::size_t index = 0; index < edgeOrder.size(); ++index) edgeOrder[index] = index;
    } else {
        for (const auto& key : visibleEdges) {
            if (key.size() < 3) continue;
            const unsigned long index = std::strtoul(key.c_str() + 2, nullptr, 10);
            if (index < definition->edges.size()) edgeOrder.push_back(index);
        }
        std::sort(edgeOrder.begin(), edgeOrder.end());
    }
    for (const std::size_t index : edgeOrder) {
        const SgEdge& edge = definition->edges[index];
        if (edge.width <= 1) continue;
        const wxPoint2DDouble a = ToScreen(edge.x1, edge.y1);
        const wxPoint2DDouble b = ToScreen(edge.x2, edge.y2);
        const double mid = (a.m_x + b.m_x) / 2;
        label(mid + 2, (a.m_y + b.m_y) / 2 - 12, edge.net, 7, false, false, rgba(SgWire()));
    }

    std::vector<std::string> nodeOrder;
    if (!culled) {
        for (const auto& item : definition->nodes) nodeOrder.push_back(item.first);
    } else {
        nodeOrder = visibleNodes;
        std::sort(nodeOrder.begin(), nodeOrder.end());
    }
    for (const auto& id : nodeOrder) {
        const auto found = definition->nodes.find(id);
        if (found == definition->nodes.end()) continue;
        const SgNode& node = found->second;
        const wxPoint2DDouble topLeft = ToScreen(node.x, node.y);
        const double w = node.w * scale_;
        const double h = node.h * scale_;
        std::string text = node.name;
        if (node.kind == "cell" && !node.cellType.empty()) text += "  " + node.cellType;
        if (node.collapsed) {
            const std::string type = !node.module.empty() ? node.module : node.cellType;
            text = "\u25b8 " + node.name + (type.empty() ? "" : "  (" + type + ")");
        }
        label(topLeft.m_x + 8, topLeft.m_y + 5, text, 9, true, false, rgba(SgText()));
        if (node.collapsed) {
            label(topLeft.m_x + 8, topLeft.m_y + h - 14, "collapsed (Ctrl+Shift+E expands)", 7,
                  false, true, perf::Rgba(110, 110, 120));
            continue;
        }
        if (drawBodyDetail) {
            for (const auto& entry : node.pins) {
                const SgPin& pin = entry.second;
                const wxPoint2DDouble at = ToScreen(pin.x, pin.y);
                std::string pinText = pin.displayName.empty() ? entry.first : pin.displayName;
                if (pin.width > 1) pinText += "[" + std::to_string(pin.width) + "]";
                double textWidth = 0;
                double textHeight = 0;
                MeasureLabel(pinText, 8, false, false, &textWidth, &textHeight);
                const double labelX = pin.side == "left" ? at.m_x + 7 : at.m_x - 7 - textWidth;
                const std::uint32_t colour =
                    node.busExpanded && pin.bit >= 0 ? perf::Rgba(60, 90, 140) : rgba(SgText());
                label(labelX, at.m_y - textHeight / 2, pinText, 8, false, false, colour);
            }
            if (node.busExpanded) {
                label(topLeft.m_x + 8, topLeft.m_y + h - 13, "bit rows (B merges)", 7, false, true,
                      perf::Rgba(60, 90, 140));
            }
        }
        if (!node.module.empty() && node.kind == "instance") {
            label(topLeft.m_x + 8, topLeft.m_y + h - 13, node.module, 7, false, true,
                  perf::Rgba(110, 110, 120));
        }
    }
}

std::size_t SgCanvas::BuildBatch(sigflow::graph_edit::perf::DrawBatch* batch) {
    namespace perf = sigflow::graph_edit::perf;
    if (batch == nullptr) return 0;
    batch->Reset();
    const SgDefinitionLayout* definition = CurrentDefinition();
    if (definition == nullptr) return 0;

    const auto rgba = [](const wxColour& colour, std::uint8_t alpha = 255) {
        return perf::Rgba(colour.Red(), colour.Green(), colour.Blue(), alpha);
    };

    const bool culled = perf::VisibleOnly();
    const int lodLevel = lod_.Level(scale_);
    const bool drawBodyDetail = lodLevel < 2;
    std::vector<std::string> visibleNodes;
    std::vector<std::string> visibleEdges;
    if (culled) CollectVisible(&visibleNodes, &visibleEdges);

    const auto addEdge = [&](const SgEdge& edge) {
        const bool highlighted = EdgeHighlighted(edge);
        const bool hot = !selected_.empty() &&
                         (edge.fromOwner == selected_ || edge.toOwner == selected_);
        std::uint32_t colour = rgba(SgWire());
        double width = 1.6;
        if (highlighted) {
            colour = rgba(SgHighlightEdge());
            width = 3.4;
        } else if (hot) {
            colour = rgba(SgWireHot());
            width = 2.4;
        }
        const wxPoint2DDouble a = ToScreen(edge.x1, edge.y1);
        const wxPoint2DDouble b = ToScreen(edge.x2, edge.y2);
        batch->AddElbow(a.m_x, a.m_y, b.m_x, b.m_y, colour, width);
    };
    if (!culled) {
        for (const auto& edge : definition->edges) addEdge(edge);
    } else {
        std::vector<std::size_t> order;
        order.reserve(visibleEdges.size());
        for (const auto& key : visibleEdges) {
            if (key.size() < 3) continue;
            const unsigned long index = std::strtoul(key.c_str() + 2, nullptr, 10);
            if (index < definition->edges.size()) order.push_back(index);
        }
        std::sort(order.begin(), order.end());
        for (const std::size_t index : order) addEdge(definition->edges[index]);
    }

    const auto addNode = [&](const std::string& id, const SgNode& node) {
        const wxPoint2DDouble topLeft = ToScreen(node.x, node.y);
        const double w = node.w * scale_;
        const double h = node.h * scale_;
        wxColour fill = SgNodeFill(), pen = SgNodeEdge();
        if (node.kind == "instance") { fill = SgInstFill(); pen = SgInstEdge(); }
        else if (node.kind == "cell") { fill = SgCellFill(); pen = SgCellEdge(); }
        else if (node.kind == "port") { fill = SgPortFill(); pen = SgPortEdge(); }
        const bool selected = IsSelected(id);
        const bool primary = id == selected_;
        const bool highlighted = NodeHighlighted(id);
        const bool match = searchMatches_.count(id) > 0;
        const bool current = !searchCurrent_.empty() && searchCurrent_ == id;
        double penWidth = 1.4;
        if (highlighted) penWidth = 2.8;
        if (match) { pen = SgMatch(); penWidth = 2.4; }
        if (current) { pen = SgMatchCurrent(); penWidth = 3.2; }
        if (selected) { pen = SgSel(); penWidth = primary ? 3.0 : 2.0; }
        batch->AddQuad(topLeft.m_x, topLeft.m_y, w, h, rgba(fill), penWidth, rgba(pen));
        if (node.collapsed || !drawBodyDetail) return;
        for (const auto& entry : node.pins) {
            const SgPin& pin = entry.second;
            const wxPoint2DDouble at = ToScreen(pin.x, pin.y);
            const bool hovered = (hoverPinNode_ == id && hoverPin_ == entry.first);
            batch->AddQuad(at.m_x - 3.0, at.m_y - 3.0, 6.0, 6.0,
                           rgba(hovered ? SgWireHot() : wxColour(120, 120, 130)));
        }
        const auto issue = issues_.find(id);
        if (issue != issues_.end()) {
            batch->AddEllipse(topLeft.m_x + w - 14, topLeft.m_y + 4, 8, 8,
                              rgba(issue->second == "blocking" ? SgIssue() : SgWarn()));
        }
    };
    if (!culled) {
        for (const auto& item : definition->nodes) addNode(item.first, item.second);
    } else {
        std::vector<std::string> order = visibleNodes;
        // The index reports ids; sorting them restores the container order the un-culled loop
        // walks, so both backends stack overlapping boxes the same way.
        std::sort(order.begin(), order.end());
        for (const auto& id : order) {
            const auto found = definition->nodes.find(id);
            if (found != definition->nodes.end()) addNode(found->first, found->second);
        }
    }
    return batch->Size();
}

// --------------------------------------------------------------------------- //
// performance U9.2: damaged-region repaint
//
// A drag used to call Refresh() on the whole window sixty times a second.  Only the dragged body
// and the wires attached to it move, so only that union needs repainting - provided the union is
// really sufficient, which the benchmark checks by comparing a partial repaint against a full one
// pixel by pixel (see SgView::RunDamageBench).
// --------------------------------------------------------------------------- //
void SgCanvas::DamageNode(const std::string& nodeId) {
    namespace perf = sigflow::graph_edit::perf;
    const auto node = view_.nodes.find(nodeId);
    if (node == view_.nodes.end()) return;
    // Pen widths are up to 3.4 px, and antialiasing reaches one more pixel: 4 px of slack.
    const double slack = 4.0;
    const wxPoint2DDouble topLeft = ToScreen(node->second.x, node->second.y);
    const double w = node->second.w * scale_;
    const double h = node->second.h * scale_;
    damage_.Add(perf::SceneRect::FromCorners(topLeft.m_x - slack, topLeft.m_y - slack,
                                             topLeft.m_x + w + slack,
                                             topLeft.m_y + h + slack));
    const auto attached = nodeEdges_.find(nodeId);
    if (attached == nodeEdges_.end()) return;
    for (const std::size_t index : attached->second) {
        if (index >= view_.edges.size()) continue;
        const SgEdge& edge = view_.edges[index];
        const wxPoint2DDouble a = ToScreen(edge.x1, edge.y1);
        const wxPoint2DDouble b = ToScreen(edge.x2, edge.y2);
        damage_.Add(perf::SceneRect::FromCorners(a.m_x - slack, a.m_y - slack,
                                                 b.m_x + slack, b.m_y + slack));
    }
}

double SgCanvas::FlushDamage() {
    if (damage_.Empty()) return 0.0;
    const std::vector<sigflow::graph_edit::perf::SceneRect> rects = damage_.Take();
    const wxSize size = GetClientSize();
    const double clientArea = static_cast<double>(std::max(1, size.x)) *
                              static_cast<double>(std::max(1, size.y));
    double area = 0.0;
    for (const auto& rect : rects) area += rect.w * rect.h;
    // Past roughly half the window the per-rect calls cost more than one full paint.
    if (area >= clientArea * 0.5) {
        Refresh();
        return 0.0;   // 0 means "repainted everything", which the caller reports as such
    }
    for (const auto& rect : rects) {
        const int left = static_cast<int>(std::floor(rect.x));
        const int top = static_cast<int>(std::floor(rect.y));
        const int right = static_cast<int>(std::ceil(rect.Right()));
        const int bottom = static_cast<int>(std::ceil(rect.Bottom()));
        RefreshRect(wxRect(left, top, std::max(1, right - left), std::max(1, bottom - top)));
    }
    return area;
}

double SgCanvas::MoveNodeTo(const std::string& nodeId, double x, double y) {
    const auto found = view_.nodes.find(nodeId);
    if (found == view_.nodes.end()) return 0.0;
    // Damage where the body and its wires are now, then where they will be.
    DamageNode(nodeId);
    const double dx = x - found->second.x;
    const double dy = y - found->second.y;
    found->second.x = x;
    found->second.y = y;
    for (auto& pin : found->second.pins) { pin.second.x += dx; pin.second.y += dy; }
    for (auto& edge : view_.edges) {
        if (edge.fromOwner == nodeId) { edge.x1 += dx; edge.y1 += dy; }
        if (edge.toOwner == nodeId) { edge.x2 += dx; edge.y2 += dy; }
    }
    // U9.2: only the dragged body and the wires attached to it move, so only they are
    // re-indexed; the rest of the sheet keeps its cells.
    ReindexNode(nodeId);
    DamageNode(nodeId);
    return FlushDamage();
}

double SgCanvas::BenchDragBy(const std::string& nodeId, double dx, double dy) {
    const auto found = view_.nodes.find(nodeId);
    if (found == view_.nodes.end()) return 0.0;
    return MoveNodeTo(nodeId, found->second.x + dx, found->second.y + dy);
}

void SgCanvas::CentreOnNode(const std::string& nodeId) {    auto node = view_.nodes.find(nodeId);
    if (node == view_.nodes.end()) return;
    const wxSize size = GetClientSize();
    offsetX_ = size.x / 2.0 - (node->second.x + node->second.w / 2.0) * scale_;
    offsetY_ = size.y / 2.0 - (node->second.y + node->second.h / 2.0) * scale_;
    Refresh();
}

// --------------------------------------------------------------------------- //
// T8.3 view-only state
// --------------------------------------------------------------------------- //
void SgCanvas::EnterBlockGroup(const std::string& groupId) {
    activeGroupId_ = groupId;
    RebuildView();
    ResetView();
    Refresh();
}

bool SgCanvas::ExitBlockGroup() {
    if (activeGroupId_.empty()) return false;
    activeGroupId_.clear();
    RebuildView();
    ResetView();
    Refresh();
    return true;
}

void SgCanvas::RebuildView() {
    view_ = SgDefinitionLayout();
    auto found = layout_.definitions.find(definitionId_);
    if (found == layout_.definitions.end()) {
        scene_.Clear();
        edgeKeys_.clear();
        nodeEdges_.clear();
        return;
    }
    view_ = found->second;          // names were attached by the frame

    // Drop view state for objects that no longer exist in any definition.  The membership set used
    // to be built unconditionally - one string per node in *every* definition on every swap - even
    // though it is only needed when there is something to prune.  A fresh view has nothing to
    // prune, so the build is skipped entirely (§3.15 measured it on the swap path).
    const bool somethingToPrune = !collapsed_.empty() || !busExpanded_.empty() ||
                                  !busNode_.empty() || !searchMatches_.empty() ||
                                  !searchCurrent_.empty();
    if (somethingToPrune || sigflow::graph_edit::perf::AlwaysBuildAliveSet()) {
        std::set<std::string> alive;
        for (const auto& pair : layout_.definitions)
            for (const auto& node : pair.second.nodes) alive.insert(node.first);
        for (auto it = collapsed_.begin(); it != collapsed_.end();) {
            if (alive.count(*it)) ++it; else it = collapsed_.erase(it);
        }
        for (auto it = busExpanded_.begin(); it != busExpanded_.end();) {
            if (alive.count(*it)) ++it; else it = busExpanded_.erase(it);
        }
        if (!busNode_.empty() && !alive.count(busNode_)) busNode_.clear();
        for (auto it = searchMatches_.begin(); it != searchMatches_.end();) {
            if (alive.count(*it)) ++it; else it = searchMatches_.erase(it);
        }
        if (!searchCurrent_.empty() && !alive.count(searchCurrent_)) searchCurrent_.clear();
    }

    for (auto& item : view_.nodes) {
        SgNode& node = item.second;
        node.collapsed = collapsed_.count(node.id) > 0;
        node.busExpanded = false;
        if (node.collapsed) {
            // Compact rectangle: the module name is the only content, the pins
            // are not drawn and are therefore not published to the probe.
            node.pins.clear();
            node.h = 40.0;
            node.w = std::min(node.w, 170.0);
            continue;
        }
        if (!busExpanded_.count(node.id)) continue;
        bool wide = false;
        for (const auto& pin : node.pins)
            if (pin.second.width > 1) wide = true;
        if (!wide) continue;
        std::map<std::string, SgPin> rebuilt;
        int row = 0;
        for (const auto& entry : node.pins) {
            const SgPin& pin = entry.second;
            const double pinX = pin.side == "left" ? node.x : node.x + node.w;
            if (pin.width > 1) {
                for (int bit = 0; bit < pin.width; ++bit) {
                    SgPin sub;
                    sub.name = pin.name + "[" + std::to_string(bit) + "]";
                    if (pin.hasDeclaredRange) {
                        const int declared = pin.declaredLeft + (pin.declaredAscending ? bit : -bit);
                        sub.displayName = pin.name + "[" + std::to_string(declared) + "]";
                    } else sub.displayName = pin.name + "[offset " + std::to_string(bit) + "]";
                    sub.side = pin.side;
                    sub.width = 1;
                    sub.bit = bit;
                    sub.bitOf = pin.name;
                    sub.x = pinX;
                    sub.y = node.y + 14.0 + row * 20.0;
                    rebuilt[sub.name] = sub;
                    ++row;
                }
            } else {
                SgPin copy = pin;
                copy.x = pinX;
                copy.y = node.y + 14.0 + row * 20.0;
                rebuilt[pin.name] = copy;
                ++row;
            }
        }
        node.pins = rebuilt;
        node.busExpanded = true;
        node.h = std::max(node.h, 20.0 * row + 20.0);
    }

    // Re-anchor the edge endpoints on the effective pins.  When an endpoint has
    // no visible pin (collapsed body, expanded bus), the wire ends on the node
    // border instead of a stale coordinate.
    view_.edges.clear();
    for (const auto& edge : found->second.edges) {
        SgEdge adjusted = edge;
        auto from = view_.nodes.find(edge.fromOwner);
        if (from != view_.nodes.end()) {
            auto pin = from->second.pins.find(edge.fromPin);
            if (pin != from->second.pins.end()) {
                adjusted.x1 = pin->second.x;
                adjusted.y1 = pin->second.y;
            } else {
                adjusted.x1 = from->second.x + from->second.w;
                adjusted.y1 = from->second.y + from->second.h / 2.0;
            }
        }
        auto to = view_.nodes.find(edge.toOwner);
        if (to != view_.nodes.end()) {
            auto pin = to->second.pins.find(edge.toPin);
            if (pin != to->second.pins.end()) {
                adjusted.x2 = pin->second.x;
                adjusted.y2 = pin->second.y;
            } else {
                adjusted.x2 = to->second.x;
                adjusted.y2 = to->second.y + to->second.h / 2.0;
            }
        }
        view_.edges.push_back(adjusted);
    }

    if (!selected_.empty() && !view_.nodes.count(selected_)) {
        selected_.clear();
        highlightMode_.clear();
    }
    // The index is rebuilt from the effective geometry (collapsed bodies, expanded bus
    // rows), so what is hit-tested is exactly what is drawn.
    const std::chrono::steady_clock::time_point indexStart = std::chrono::steady_clock::now();
    RebuildIndex();
    layoutTimings_.index_ms +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - indexStart)
            .count();
}

// --------------------------------------------------------------------------- //
// performance U9.2: the spatial index over the view copy
// --------------------------------------------------------------------------- //
void SgCanvas::RebuildIndex() {
    namespace perf = sigflow::graph_edit::perf;
    scene_.Configure(static_cast<double>(perf::GridCellPx()),
                     static_cast<std::size_t>(perf::OversizedCells()));
    edgeKeys_.clear();
    nodeEdges_.clear();
    for (const auto& item : view_.nodes) {
        const SgNode& node = item.second;
        scene_.Add(item.first, perf::SceneRect{node.x, node.y, node.w, node.h}, false);
    }
    edgeKeys_.reserve(view_.edges.size());
    for (std::size_t index = 0; index < view_.edges.size(); ++index) {
        const SgEdge& edge = view_.edges[index];
        // An edge id is not guaranteed to be unique or even present in every layout
        // document, so the index key is derived from the position instead of trusted.
        const std::string key = "e#" + std::to_string(index);
        edgeKeys_.push_back(key);
        scene_.Add(key,
                   perf::SceneRect::FromPoints(edge.x1, edge.y1, edge.x2, edge.y2)
                       .Inflated(edge.x2 <= edge.x1 + 12.0 ? 56.0 : 16.0),
                   true);
        nodeEdges_[edge.fromOwner].push_back(index);
        nodeEdges_[edge.toOwner].push_back(index);
    }
}

void SgCanvas::ReindexNode(const std::string& nodeId) {
    namespace perf = sigflow::graph_edit::perf;
    const auto node = view_.nodes.find(nodeId);
    if (node == view_.nodes.end()) return;
    scene_.Update(nodeId, perf::SceneRect{node->second.x, node->second.y,
                                         node->second.w, node->second.h});
    // Only the wires attached to the node moved, so only they are re-inserted.  This is the
    // difference between dragging one body and re-indexing the sheet.
    const auto attached = nodeEdges_.find(nodeId);
    if (attached == nodeEdges_.end()) return;
    for (const std::size_t index : attached->second) {
        if (index >= view_.edges.size()) continue;
        const SgEdge& edge = view_.edges[index];
        scene_.Update(edgeKeys_[index],
                      perf::SceneRect::FromPoints(edge.x1, edge.y1, edge.x2, edge.y2)
                          .Inflated(edge.x2 <= edge.x1 + 12.0 ? 56.0 : 16.0));
    }
}

sigflow::graph_edit::perf::SceneRect SgCanvas::ViewportRect(double margin) const {
    namespace perf = sigflow::graph_edit::perf;
    const wxSize size = GetClientSize();
    const wxPoint2DDouble topLeft = ToGraph(wxPoint(0, 0));
    const wxPoint2DDouble bottomRight = ToGraph(wxPoint(size.x, size.y));
    // The margin is given in pixels, so it is converted at the current zoom: 96 px of slack
    // means 96 px on screen whatever the scale.
    const double graphMargin = margin / std::max(0.2, scale_);
    return perf::SceneRect::FromCorners(topLeft.m_x, topLeft.m_y, bottomRight.m_x,
                                        bottomRight.m_y)
        .Inflated(graphMargin);
}

void SgCanvas::CollectVisible(std::vector<std::string>* nodes,
                              std::vector<std::string>* edges) {
    nodes->clear();
    edges->clear();
    const sigflow::graph_edit::perf::QueryStats stats =
        scene_.QueryRect(ViewportRect(sigflow::graph_edit::perf::CullMarginPx()), nodes,
                         edges);
    frameStats_.cull_candidates = stats.candidates;
}

std::string SgCanvas::ViewStateJson() const {
    // Everything the plan says must survive a hierarchy switch or a graph refresh, in the form the
    // benchmark can compare: camera, which definition is on screen, what is selected, and how many
    // nodes carry a collapse flag.
    int collapsed = 0;
    for (const auto& node : view_.nodes) {
        if (node.second.collapsed) ++collapsed;
    }
    sigflow::graph_edit::perf::Json state = {
        {"scale", scale_},   {"offset_x", offsetX_}, {"offset_y", offsetY_},
        {"definition", definitionId_},
        {"definition_name", view_.name},
        {"nodes", static_cast<int>(view_.nodes.size())},
        {"edges", static_cast<int>(view_.edges.size())},
        {"selected", selected_},
        {"collapsed", collapsed}};
    return state.dump();
}

std::string SgCanvas::HitTestProbeJson(const std::string& nodeId) const {
    // Ask the canvas where it thinks the node is, then hit-test that exact point.  A stale index
    // answers with a different node (or with nothing), which is the failure this exists to catch.
    sigflow::graph_edit::perf::Json probe = {{"node", nodeId},
                                             {"found", false},
                                             {"hit", std::string()}};
    const auto node = view_.nodes.find(nodeId);
    if (node == view_.nodes.end()) return probe.dump();
    const wxPoint2DDouble centre =
        ToScreen(node->second.x + node->second.w / 2.0, node->second.y + node->second.h / 2.0);
    const SgNode* hit = HitTestNode(wxPoint(static_cast<int>(std::lround(centre.m_x)),
                                            static_cast<int>(std::lround(centre.m_y))));
    probe["found"] = true;
    probe["hit"] = hit != nullptr ? hit->id : std::string();
    probe["correct"] = hit != nullptr && hit->id == nodeId;
    return probe.dump();
}

std::string SgCanvas::PaintCountersJson() const {
    sigflow::graph_edit::perf::Json counters = {
        {"set_font", paintCounters_.set_font},
        {"get_text_extent", paintCounters_.get_text_extent},
        {"draw_text", paintCounters_.draw_text},
        {"rounded_rect", paintCounters_.rounded_rect},
        {"create_path", paintCounters_.create_path},
        {"draw_path", paintCounters_.draw_path},
        {"stroke_path", paintCounters_.stroke_path},
        {"set_pen", paintCounters_.set_pen},
        {"set_brush", paintCounters_.set_brush},
        {"frames", paintCounters_.frames}};
    return counters.dump();
}

std::string SgCanvas::PaintSectionsJson() const {
    sigflow::graph_edit::perf::Json sections = {
        {"grid_s", paintSections_.grid},
        {"wires_s", paintSections_.wires},
        {"labels_s", paintSections_.labels},
        {"nodes_s", paintSections_.nodes},
        {"tail_s", paintSections_.tail},
        {"frames", paintSections_.frames}};
    return sections.dump();
}

std::string SgCanvas::BenchFirstNodeId() const {
    if (view_.nodes.empty()) return std::string();
    return view_.nodes.begin()->first;
}

std::string SgCanvas::IndexStatsJson() const {    sigflow::graph_edit::perf::Json stats = scene_.Stats();
    stats["visible_nodes"] = frameStats_.nodes_visible;
    stats["visible_edges"] = frameStats_.edges_visible;
    stats["hit_candidates"] = frameStats_.hit_candidates;
    stats["cull_candidates"] = frameStats_.cull_candidates;
    stats["drawn_items"] = frameStats_.drawn_items;
    stats["culled"] = frameStats_.culled;
    stats["detail_dropped"] = frameStats_.detail_dropped;
    stats["scale"] = scale_;
    return stats.dump();
}

bool SgCanvas::NodeHasWidePin(const std::string& nodeId) const {
    auto found = layout_.definitions.find(definitionId_);
    if (found == layout_.definitions.end()) return false;
    auto node = found->second.nodes.find(nodeId);
    if (node == found->second.nodes.end()) return false;
    for (const auto& pin : node->second.pins)
        if (pin.second.width > 1) return true;
    return false;
}

void SgCanvas::RecomputeHighlight() {
    highlightNodes_.clear();
    highlightEdges_.clear();
    if (selected_.empty() || !view_.nodes.count(selected_)) {
        highlightMode_.clear();
        return;
    }
    if (highlightMode_.empty()) return;
    const bool incoming = highlightMode_ == "in";
    std::set<std::string> nodes;
    std::set<std::string> edges;
    for (const auto& edge : view_.edges) {
        const bool hit = incoming ? edge.toOwner == selected_ : edge.fromOwner == selected_;
        if (!hit) continue;
        edges.insert(edge.id);
        nodes.insert(incoming ? edge.fromOwner : edge.toOwner);
    }
    highlightNodes_.assign(nodes.begin(), nodes.end());
    highlightEdges_.assign(edges.begin(), edges.end());
}

void SgCanvas::ToggleHighlight(bool incoming) {
    if (selected_.empty() || !view_.nodes.count(selected_)) {
        if (frame_) frame_->SetStatus("select a node first, then I (fan-in) or O (fan-out)");
        return;
    }
    const std::string mode = incoming ? "in" : "out";
    const std::string name = view_.nodes[selected_].name;
    if (highlightMode_ == mode) {
        highlightMode_.clear();
        RecomputeHighlight();
        Refresh();
        if (frame_) frame_->SetStatus(SgFromUtf8("highlight cleared for " + name));
        return;
    }
    highlightMode_ = mode;
    RecomputeHighlight();
    Refresh();
    if (frame_) {
        frame_->SetStatus(SgFromUtf8(
            std::string(incoming ? "fan-in" : "fan-out") + " of " + name + ": " +
            std::to_string(highlightNodes_.size()) + " node(s), " +
            std::to_string(highlightEdges_.size()) + " edge(s)"));
    }
}

void SgCanvas::ClearHighlight() {
    if (highlightMode_.empty() && highlightNodes_.empty() && highlightEdges_.empty()) return;
    highlightMode_.clear();
    highlightNodes_.clear();
    highlightEdges_.clear();
    Refresh();
}

bool SgCanvas::NodeHighlighted(const std::string& nodeId) const {
    return std::find(highlightNodes_.begin(), highlightNodes_.end(), nodeId) !=
           highlightNodes_.end();
}

bool SgCanvas::EdgeHighlighted(const SgEdge& edge) const {
    return std::find(highlightEdges_.begin(), highlightEdges_.end(), edge.id) !=
           highlightEdges_.end();
}

void SgCanvas::SetSearchMatches(const std::vector<std::string>& nodeIds,
                                const std::string& currentId) {
    searchMatches_ = std::set<std::string>(nodeIds.begin(), nodeIds.end());
    searchCurrent_ = currentId;
    Refresh();
}

std::vector<std::string> SgCanvas::SearchMatchIds() const {
    return std::vector<std::string>(searchMatches_.begin(), searchMatches_.end());
}

void SgCanvas::CollapseSelected() {
    if (selected_.empty() || !view_.nodes.count(selected_)) {
        if (frame_) frame_->SetStatus("select an instance or cell first, then Ctrl+E");
        return;
    }
    const SgNode& node = view_.nodes[selected_];
    if (node.kind == "port") {
        if (frame_) frame_->SetStatus("a port has no body to collapse");
        return;
    }
    if (!collapsed_.insert(selected_).second) {
        if (frame_) frame_->SetStatus(SgFromUtf8(node.name + " is already collapsed"));
        return;
    }
    busExpanded_.erase(selected_);
    const std::string name = node.name;
    RebuildView();
    RecomputeHighlight();
    Refresh();
    if (frame_) frame_->SetStatus(SgFromUtf8(
        "collapsed " + name + " (view only: pins hidden, the draft is untouched)"));
}

void SgCanvas::ExpandSelected() {
    if (selected_.empty() || !view_.nodes.count(selected_)) {
        if (frame_) frame_->SetStatus("select the collapsed object first, then Ctrl+Shift+E");
        return;
    }
    const std::string name = view_.nodes[selected_].name;
    if (!collapsed_.erase(selected_)) {
        if (frame_) frame_->SetStatus(SgFromUtf8(name + " is not collapsed"));
        return;
    }
    RebuildView();
    RecomputeHighlight();
    Refresh();
    if (frame_) frame_->SetStatus(SgFromUtf8("expanded " + name + " (pins are back)"));
}

bool SgCanvas::IsCollapsed(const std::string& nodeId) const {
    return collapsed_.count(nodeId) > 0;
}

std::vector<std::string> SgCanvas::CollapsedIds() const {
    return std::vector<std::string>(collapsed_.begin(), collapsed_.end());
}

void SgCanvas::ToggleBusExpand() {
    if (selected_.empty() || !view_.nodes.count(selected_)) {
        if (frame_) frame_->SetStatus("select a node with a multi-bit port first, then B");
        return;
    }
    const SgNode& node = view_.nodes[selected_];
    const std::string name = node.name;
    if (node.collapsed) {
        if (frame_) frame_->SetStatus("expand the object before splitting its bus bits");
        return;
    }
    busNode_ = selected_;
    if (busExpanded_.erase(selected_)) {
        RebuildView();
        RecomputeHighlight();
        Refresh();
        if (frame_) frame_->SetStatus(SgFromUtf8("bus bits merged back on " + name));
        return;
    }
    if (!NodeHasWidePin(selected_)) {
        if (frame_) frame_->SetStatus(SgFromUtf8(name + " has no port wider than one bit"));
        return;
    }
    busExpanded_.insert(selected_);
    RebuildView();
    RecomputeHighlight();
    Refresh();
    int bits = 0;
    if (view_.nodes.count(selected_))
        for (const auto& pin : view_.nodes[selected_].pins) ++bits;
    if (frame_) frame_->SetStatus(SgFromUtf8(
        "bus bits expanded on " + name + ": " + std::to_string(bits) +
        " row(s) (the port keeps its width in the graph)"));
}

bool SgCanvas::BusExpanded() const {
    return !busNode_.empty() && busExpanded_.count(busNode_) > 0;
}

// --------------------------------------------------------------------------- //
// hit testing and projection
// --------------------------------------------------------------------------- //
wxPoint2DDouble SgCanvas::ToScreen(double x, double y) const {
    return wxPoint2DDouble(x * scale_ + offsetX_, y * scale_ + offsetY_);
}

wxPoint2DDouble SgCanvas::ToGraph(const wxPoint& point) const {
    return wxPoint2DDouble((point.x - offsetX_) / scale_,
                           (point.y - offsetY_) / scale_);
}

SgNode* SgCanvas::HitTestNode(const wxPoint& point) const {
    const SgDefinitionLayout* definition = CurrentDefinition();
    if (!definition) return nullptr;
    const wxPoint2DDouble graph = ToGraph(point);
    // Only the items in the point's cell are candidates, so a hit test does not grow with
    // the design.  The exact containment test below is the same one the linear scan used.
    queryScratch_.clear();
    const sigflow::graph_edit::perf::QueryStats stats =
        scene_.QueryPoint(graph.m_x, graph.m_y, &queryScratch_);
    frameStats_.hit_candidates = stats.candidates;
    // The box drawn on top is the one with the greatest id, because painting walks the ids
    // in sorted order.  Choosing by id - not by the order the index happens to return -
    // keeps the hit test equal to what the user sees even after an in-place move has
    // re-attached a node at the tail of its cell.
    SgNode* best = nullptr;
    std::string best_id;
    for (const auto& id : queryScratch_) {
        if (best != nullptr && !(id > best_id)) continue;
        const auto found = definition->nodes.find(id);
        if (found == definition->nodes.end()) continue;
        best = const_cast<SgNode*>(&found->second);
        best_id = id;
    }
    return best;
}

bool SgCanvas::HitTestPin(const wxPoint& point, std::string* nodeId, std::string* pin,
                          bool* isOutput) const {
    const SgDefinitionLayout* definition = CurrentDefinition();
    if (!definition) return false;
    const wxPoint2DDouble graph = ToGraph(point);
    const double radius = std::max(9.0, 8.0 / std::max(0.25, scale_));
    // A pin sits on (or just outside) a body, so only bodies within the hit radius can own
    // a pin under the cursor.  Everything else is eliminated before a single pin is
    // examined.
    queryScratch_.clear();
    const sigflow::graph_edit::perf::QueryStats stats =
        scene_.QueryRect(sigflow::graph_edit::perf::SceneRect::FromCorners(
                             graph.m_x - radius, graph.m_y - radius,
                             graph.m_x + radius, graph.m_y + radius),
                         &queryScratch_, nullptr);
    frameStats_.hit_candidates = stats.candidates;
    // The old scan walked the node map, so the lowest id won a tie; sorting the candidates
    // keeps that tie-break instead of inheriting the index's cell order.
    std::sort(queryScratch_.begin(), queryScratch_.end());
    for (const auto& id : queryScratch_) {
        const auto item = definition->nodes.find(id);
        if (item == definition->nodes.end()) continue;
        for (const auto& entry : item->second.pins) {
            const double dx = graph.m_x - entry.second.x;
            const double dy = graph.m_y - entry.second.y;
            if (dx * dx + dy * dy <= radius * radius) {
                if (nodeId) *nodeId = item->first;
                if (pin) *pin = entry.first;
                if (isOutput) *isOutput = entry.second.side == "right";
                return true;
            }
        }
    }
    return false;
}

wxPoint SgCanvas::PinScreenPosition(const std::string& nodeId,
                                    const std::string& pin) const {
    const SgDefinitionLayout* definition = CurrentDefinition();
    wxPoint origin = ClientToScreen(wxPoint(0, 0));
    if (!definition) return origin;
    auto node = definition->nodes.find(nodeId);
    if (node == definition->nodes.end()) return origin;
    auto entry = node->second.pins.find(pin);
    if (entry == node->second.pins.end()) return origin;
    wxPoint2DDouble screen = ToScreen(entry->second.x, entry->second.y);
    return wxPoint(origin.x + static_cast<int>(std::lround(screen.m_x)),
                   origin.y + static_cast<int>(std::lround(screen.m_y)));
}

std::map<std::string, wxPoint> SgCanvas::PinScreenPositions() const {
    std::map<std::string, wxPoint> out;
    const SgDefinitionLayout* definition = CurrentDefinition();
    if (!definition) return out;
    for (const auto& item : definition->nodes) {
        for (const auto& entry : item.second.pins) {
            out[item.second.name + "." + entry.first] =
                PinScreenPosition(item.first, entry.first);
        }
    }
    return out;
}

wxRect SgCanvas::NodeScreenRect(const SgNode& node) const {
    wxPoint origin = ClientToScreen(wxPoint(0, 0));
    wxPoint2DDouble topLeft = ToScreen(node.x, node.y);
    return wxRect(origin.x + static_cast<int>(std::lround(topLeft.m_x)),
                  origin.y + static_cast<int>(std::lround(topLeft.m_y)),
                  static_cast<int>(node.w * scale_),
                  static_cast<int>(node.h * scale_));
}

// --------------------------------------------------------------------------- //
// painting
// --------------------------------------------------------------------------- //
void SgCanvas::OnPaint(wxPaintEvent&) {
    sigflow::graph_edit::perf::ScopedSpan paintSpan(
        sigflow::graph_edit::perf::GlobalTrace(), "paint");
    paintSpan.Annotate("scale", scale_);
    // performance U9.2: a damaged repaint only invalidates the rectangles that changed, and the
    // paint DC is clipped to them.  Without the filter below, the paint still walked and drew the
    // whole scene into the buffer, so RefreshRect measured the same as Refresh (10.4 ms vs 13 ms
    // in the benchmark) - the clip saved rasterisation but nothing else.  With it, only the items
    // that can land inside the damaged box are visited.
    const wxRect damageBox = GetUpdateRegion().GetBox();
    const wxSize clientSize = GetClientSize();
    const double clientArea = static_cast<double>(std::max(1, clientSize.x)) *
                              static_cast<double>(std::max(1, clientSize.y));
    const bool partialPaint = damageBox.GetWidth() > 0 && damageBox.GetHeight() > 0 &&
                              static_cast<double>(damageBox.GetWidth()) *
                                      static_cast<double>(damageBox.GetHeight()) <
                                  clientArea * 0.9;
    paintSpan.Annotate("partial", partialPaint ? 1.0 : 0.0);
    wxAutoBufferedPaintDC dc(this);
    dc.SetBackground(wxBrush(SgBg()));
    if (partialPaint) {
        dc.SetClippingRegion(damageBox);
        dc.Clear();
        dc.DestroyClippingRegion();
    } else {
        dc.Clear();
    }
    std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
    if (!gc) return;
    // performance U9.2: a bitmask that removes whole sections, for attributing a frame's cost to
    // one of them.  Diagnostic only - see SkipSections() in u9p_config.h for the bits.
    const int skipSections = sigflow::graph_edit::perf::SkipSections();
    const bool labelPass = sigflow::graph_edit::perf::LabelPass();
    ++paintCounters_.frames;
    ++paintSections_.frames;
    // Section timing: four clocks per frame is ~100 ns of overhead, and without it the only thing
    // known about §3.11's slowdown was that it was not the labels.
    using SectionClock = std::chrono::steady_clock;
    SectionClock::time_point sectionStart = SectionClock::now();
    const auto sectionDone = [&sectionStart](double* accumulator) {
        const SectionClock::time_point now = SectionClock::now();
        *accumulator += std::chrono::duration<double>(now - sectionStart).count();
        sectionStart = now;
    };
    gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
    const SgDefinitionLayout* definition = CurrentDefinition();
    if (!definition) {
        gc->SetFont(wxFont(11, wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
                           wxFONTWEIGHT_NORMAL), *wxBLACK);
        gc->DrawText("No graph loaded", 20, 20);
        return;
    }
    gc->SetPen(wxPen(SgGrid(), 1));
    ++paintCounters_.set_pen;
    double step = 40 * scale_;
    // performance U9.2: one path for the whole grid instead of one stroke per line.  The grid is
    // the largest per-frame fixed cost (1.0-1.8 ms in §3.4) and at 0.35 zoom it is ~140 lines, so
    // the per-call overhead looked worth removing.  Measured both ways (§3.14): a single path of
    // disjoint segments is *slower* on GDI+ than stroking the lines one by one, so the switch
    // exists and the default is the per-line loop.
    if (!(skipSections & 1) && sigflow::graph_edit::perf::DrawGrid() && step > 6) {
        const wxSize client = GetClientSize();
        if (sigflow::graph_edit::perf::GridPath()) {
            wxGraphicsPath gridPath = gc->CreatePath();
            for (double x = std::fmod(offsetX_, step); x < client.x; x += step) {
                gridPath.MoveToPoint(x, 0);
                gridPath.AddLineToPoint(x, client.y);
            }
            for (double y = std::fmod(offsetY_, step); y < client.y; y += step) {
                gridPath.MoveToPoint(0, y);
                gridPath.AddLineToPoint(client.x, y);
            }
            gc->StrokePath(gridPath);
            ++paintCounters_.create_path;
            ++paintCounters_.stroke_path;
        } else {
            for (double x = std::fmod(offsetX_, step); x < client.x; x += step)
                gc->StrokeLine(x, 0, x, client.y);
            for (double y = std::fmod(offsetY_, step); y < client.y; y += step)
                gc->StrokeLine(0, y, client.x, y);
        }
    }
    sectionDone(&paintSections_.grid);

    // ---- U9.2: draw what the viewport can show, in the original order ---------- //
    // The un-culled paths below are the baseline arm of the A/B measurement, not a second
    // implementation: they walk the same containers in the same order.
    const bool culled = sigflow::graph_edit::perf::VisibleOnly();
    const int lodLevel = lod_.Level(scale_);
    const bool drawText = lod_.DrawText(scale_) && lodLevel < 2;
    const bool drawBodyDetail = lodLevel < 2;
    // A damaged repaint can skip anything whose screen footprint cannot touch the damaged box.
    // The slack covers what is drawn outside a node's body: pin labels to either side, the
    // cell-type suffix, the issue dot and the collapsed hint.  160 px horizontally is wider than
    // the widest of those at these fonts, and 24 px covers the vertical overhang.
    const auto outsideDamage = [&](double left, double top, double right, double bottom) {
        if (!partialPaint) return false;
        constexpr double kSlackX = 160.0;
        constexpr double kSlackY = 68.0;
        return right + kSlackX < damageBox.GetLeft() || left - kSlackX > damageBox.GetRight() ||
               bottom + kSlackY < damageBox.GetTop() || top - kSlackY > damageBox.GetBottom();
    };
    frameStats_ = FrameStats{};
    frameStats_.culled = culled;
    frameStats_.detail_dropped = !drawText || !drawBodyDetail;
    std::vector<std::string> visibleNodes;
    std::vector<std::string> visibleEdges;
    if (culled) CollectVisible(&visibleNodes, &visibleEdges);

    // ---- wires, batched ------------------------------------------------------- //
    // GDI+ pays for a path object and a stroke setup on *every* StrokePath call, and one call per
    // wire was most of the per-item cost measured in §3.4/§3.5.  The common frame has exactly one
    // wire colour, so every plain wire goes into a single path and is stroked once; the same
    // segments in the same order rasterise identically, which the screenshot check confirms.
    // Highlighted / selected wires are kept separate and stroked after, so a highlight stays on
    // top of the wires it belongs to instead of depending on container order.
    std::vector<std::size_t> edgeOrder;
    if (!culled) {
        edgeOrder.resize(definition->edges.size());
        for (std::size_t index = 0; index < edgeOrder.size(); ++index) edgeOrder[index] = index;
        frameStats_.edges_visible = definition->edges.size();
    } else {
        // The index reports edges by position; sorting the indices restores the order the
        // un-culled loop would have used for overlapping wires.
        edgeOrder.reserve(visibleEdges.size());
        for (const auto& key : visibleEdges) {
            if (key.size() < 3) continue;
            const unsigned long index = std::strtoul(key.c_str() + 2, nullptr, 10);
            if (index < definition->edges.size()) edgeOrder.push_back(index);
        }
        std::sort(edgeOrder.begin(), edgeOrder.end());
        frameStats_.edges_visible = edgeOrder.size();
    }
    // Pre-assign channel track offsets per column gap & driver pin so distinct nets never stack
    // into one vertical line, while fan-outs of the same driver share one trunk + junction dots.
    struct ChannelSlot {
        std::vector<std::string> drivers;
    };
    std::map<long, ChannelSlot> channels;
    std::map<std::string, std::vector<double>> trunkYs;
    for (const std::size_t index : edgeOrder) {
        const SgEdge& edge = definition->edges[index];
        if (edge.x2 <= edge.x1 + 12.0) continue;
        const long bucket = std::lround(((edge.x1 + edge.x2) * 0.5) / 80.0);
        const std::string drvKey = std::to_string(bucket) + "|" + edge.fromOwner + ":" + edge.fromPin;
        auto& vec = channels[bucket].drivers;
        if (std::find(vec.begin(), vec.end(), drvKey) == vec.end()) vec.push_back(drvKey);
    }
    const auto computeForwardMidX = [&](const SgEdge& edge, const wxPoint2DDouble& a,
                                        const wxPoint2DDouble& b) -> double {
        const long bucket = std::lround(((edge.x1 + edge.x2) * 0.5) / 80.0);
        const std::string drvKey = std::to_string(bucket) + "|" + edge.fromOwner + ":" + edge.fromPin;
        const auto chIt = channels.find(bucket);
        double mid = (a.m_x + b.m_x) * 0.5;
        if (chIt != channels.end() && chIt->second.drivers.size() > 1) {
            const auto& vec = chIt->second.drivers;
            const auto pos = std::find(vec.begin(), vec.end(), drvKey);
            if (pos != vec.end()) {
                const double idx = static_cast<double>(pos - vec.begin());
                const double center = (static_cast<double>(vec.size()) - 1.0) * 0.5;
                const double spacing = std::min(8.0 * scale_,
                                                std::max(2.5, (b.m_x - a.m_x - 20.0 * scale_) /
                                                                  static_cast<double>(vec.size())));
                mid += (idx - center) * spacing;
            }
        }
        const double minX = a.m_x + std::min(10.0 * scale_, (b.m_x - a.m_x) * 0.25);
        const double maxX = b.m_x - std::min(10.0 * scale_, (b.m_x - a.m_x) * 0.25);
        return std::clamp(mid, minX, std::max(minX, maxX));
    };
    const auto appendWireRoute = [&](wxGraphicsPath& path, const SgEdge& edge,
                                     const wxPoint2DDouble& a, const wxPoint2DDouble& b,
                                     int fbIndex, double* outMidX) {
        if (b.m_x > a.m_x + 12.0 * scale_) {
            const double mid = computeForwardMidX(edge, a, b);
            if (outMidX) *outMidX = mid;
            path.MoveToPoint(a.m_x, a.m_y);
            path.AddLineToPoint(mid, a.m_y);
            path.AddLineToPoint(mid, b.m_y);
            path.AddLineToPoint(b.m_x, b.m_y);
        } else {
            // Feedback / backward edge: route a 5-segment loop above the gate row
            const double stub = 14.0 * scale_;
            const double sx = a.m_x + stub;
            const double dx = b.m_x - stub;
            const double detourY =
                std::min(a.m_y, b.m_y) - (30.0 + static_cast<double>(fbIndex % 5) * 7.0) * scale_;
            if (outMidX) *outMidX = (sx + dx) * 0.5;
            path.MoveToPoint(a.m_x, a.m_y);
            path.AddLineToPoint(sx, a.m_y);
            path.AddLineToPoint(sx, detourY);
            path.AddLineToPoint(dx, detourY);
            path.AddLineToPoint(dx, b.m_y);
            path.AddLineToPoint(b.m_x, b.m_y);
        }
    };

    struct HotWire {
        const SgEdge* edge = nullptr;
        wxColour colour;
        double width = 1.6;
        int fbIndex = 0;
    };
    std::vector<HotWire> hotWires;
    wxGraphicsPath wirePath = gc->CreatePath();
    wxGraphicsPath junctionPath = gc->CreatePath();
    bool hasPlainWire = false;
    bool hasJunctions = false;
    int feedbackCounter = 0;
    struct TrunkInfo {
        double midX = 0.0;
        double srcY = 0.0;
        std::vector<double> dstYs;
    };
    std::map<std::string, TrunkInfo> fanoutTrunks;

    for (const std::size_t index : edgeOrder) {
        const SgEdge& edge = definition->edges[index];
        const wxPoint2DDouble a = ToScreen(edge.x1, edge.y1);
        const wxPoint2DDouble b = ToScreen(edge.x2, edge.y2);
        if (outsideDamage(std::min(a.m_x, b.m_x), std::min(a.m_y, b.m_y),
                          std::max(a.m_x, b.m_x), std::max(a.m_y, b.m_y))) {
            continue;
        }
        const bool isFeedback = !(b.m_x > a.m_x + 12.0 * scale_);
        const int fbIdx = isFeedback ? feedbackCounter++ : 0;
        const bool highlighted = EdgeHighlighted(edge);
        const bool hot = !selected_.empty() &&
                         (edge.fromOwner == selected_ || edge.toOwner == selected_);
        if (highlighted || hot) {
            hotWires.push_back({&edge, highlighted ? SgHighlightEdge() : SgWireHot(),
                                highlighted ? 3.4 : 2.4, fbIdx});
            continue;
        }
        double midX = 0.0;
        appendWireRoute(wirePath, edge, a, b, fbIdx, &midX);
        if (!isFeedback) {
            const long bucket = std::lround(((edge.x1 + edge.x2) * 0.5) / 80.0);
            const std::string drvKey = std::to_string(bucket) + "|" + edge.fromOwner + ":" + edge.fromPin;
            auto& tr = fanoutTrunks[drvKey];
            tr.midX = midX;
            tr.srcY = a.m_y;
            tr.dstYs.push_back(b.m_y);
        }
        hasPlainWire = true;
        ++frameStats_.drawn_items;
    }
    if (hasPlainWire) {
        gc->SetPen(wxPen(SgWire(), 1.6));
        gc->StrokePath(wirePath);
        ++paintCounters_.set_pen;
        ++paintCounters_.stroke_path;
        if (drawBodyDetail) {
            const double jr = std::clamp(2.4 * scale_, 1.8, 3.2);
            for (const auto& kv : fanoutTrunks) {
                if (kv.second.dstYs.size() < 2) continue;
                junctionPath.AddEllipse(kv.second.midX - jr, kv.second.srcY - jr, jr * 2.0, jr * 2.0);
                hasJunctions = true;
            }
            if (hasJunctions) {
                gc->SetBrush(wxBrush(SgWire()));
                gc->SetPen(*wxTRANSPARENT_PEN);
                gc->FillPath(junctionPath);
            }
        }
    }
    for (const HotWire& hot : hotWires) {
        const wxPoint2DDouble a = ToScreen(hot.edge->x1, hot.edge->y1);
        const wxPoint2DDouble b = ToScreen(hot.edge->x2, hot.edge->y2);
        wxGraphicsPath path = gc->CreatePath();
        appendWireRoute(path, *hot.edge, a, b, hot.fbIndex, nullptr);
        gc->SetPen(wxPen(hot.colour, hot.width));
        gc->StrokePath(path);
        ++paintCounters_.create_path;
        ++paintCounters_.set_pen;
        ++paintCounters_.stroke_path;
        ++frameStats_.drawn_items;
    }
    sectionDone(&paintSections_.wires);
    // Net labels are annotations on top of the wires, so they come after all of them.
    if (drawText && !(skipSections & 16)) {
        gc->SetFont(wxFont(7, wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL),
                    SgWire());
        ++paintCounters_.set_font;
        for (const std::size_t index : edgeOrder) {
            const SgEdge& edge = definition->edges[index];
            if (edge.width <= 1) continue;
            const wxPoint2DDouble a = ToScreen(edge.x1, edge.y1);
            const wxPoint2DDouble b = ToScreen(edge.x2, edge.y2);
            const double mid = (a.m_x + b.m_x) / 2;
            gc->DrawText(SgFromUtf8(edge.net), mid + 2, (a.m_y + b.m_y) / 2 - 12);
            ++paintCounters_.draw_text;
        }
    }
    if (dragging_) {
        wxPoint2DDouble a = ToScreen(0, 0);
        auto node = definition->nodes.find(dragNode_);
        if (node != definition->nodes.end()) {
            auto pin = node->second.pins.find(dragPin_);
            if (pin != node->second.pins.end())
                a = ToScreen(pin->second.x, pin->second.y);
        }
        gc->SetPen(wxPen(SgWireHot(), 2, wxPENSTYLE_SHORT_DASH));
        gc->StrokeLine(a.m_x, a.m_y, dragCurrent_.x, dragCurrent_.y);
    }
    // U5.10: the marquee rectangle, so the gesture is visible while it runs.  This used to
    // sit inside `if (dragging_)`, but a marquee is not a pin drag, so it was never drawn:
    // the two flags are mutually exclusive (OnLeftDown sets `marquee_` for shift-drag on
    // blank space and `dragging_` only for a wire drag).
    if (marquee_) {
        const int left = std::min(marqueeStart_.x, marqueeEnd_.x);
        const int top = std::min(marqueeStart_.y, marqueeEnd_.y);
        const int width = std::abs(marqueeEnd_.x - marqueeStart_.x);
        const int height = std::abs(marqueeEnd_.y - marqueeStart_.y);
        gc->SetBrush(wxBrush(*wxTRANSPARENT_BRUSH));
        gc->SetPen(wxPen(SgSel(), 1, wxPENSTYLE_SHORT_DASH));
        gc->DrawRectangle(left, top, width, height);
    }
    sectionDone(&paintSections_.labels);
    // performance U9.2 / §3.11: the node draw order is built once and used by both passes, so the
    // geometry pass and the label pass cannot disagree about what is on screen or in which order.
    std::vector<std::string> nodeDrawOrder;
    if (!culled) {
        nodeDrawOrder.reserve(definition->nodes.size());
        for (const auto& item : definition->nodes) nodeDrawOrder.push_back(item.first);
        frameStats_.nodes_visible = definition->nodes.size();
    } else {
        // Sorting the ids reproduces the map's own draw order, so culling cannot change which box
        // ends up on top of an overlapping one.
        std::sort(visibleNodes.begin(), visibleNodes.end());
        nodeDrawOrder = visibleNodes;
        frameStats_.nodes_visible = visibleNodes.size();
    }
    const auto nodeBox = [&](const SgNode& node, wxPoint2DDouble* topLeft, double* w, double* h) {
        *topLeft = ToScreen(node.x, node.y);
        *w = node.w * scale_;
        *h = node.h * scale_;
        return !outsideDamage(topLeft->m_x, topLeft->m_y, topLeft->m_x + *w, topLeft->m_y + *h);
    };

    // --- labels, in groups --------------------------------------------------- //
    // Each lambda can set its own font (legacy path) or rely on the caller having set it (label
    // pass), which is what makes the second pass possible without a second copy of the text code.
    static const wxFont kNameFont(9, wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL, wxFONTWEIGHT_BOLD);
    static const wxFont kPinFont(8, wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL);
    static const wxFont kHintFont(7, wxFONTFAMILY_DEFAULT, wxFONTSTYLE_ITALIC, wxFONTWEIGHT_NORMAL);
    const auto setNameFont = [&]() {
        gc->SetFont(kNameFont, SgText());
        ++paintCounters_.set_font;
    };
    const auto setPinFont = [&]() {
        gc->SetFont(kPinFont, SgText());
        ++paintCounters_.set_font;
    };
    const auto setCollapsedFont = [&]() {
        gc->SetFont(kHintFont, wxColour(110, 110, 120));
        ++paintCounters_.set_font;
    };
    const auto setModuleFont = [&]() {
        gc->SetFont(kHintFont, wxColour(90, 110, 90));
        ++paintCounters_.set_font;
    };
    const auto setBusFont = [&]() {
        gc->SetFont(kHintFont, wxColour(60, 90, 140));
        ++paintCounters_.set_font;
    };

    const auto formatCellName = [](const std::string& rawName, const std::string& cellType) -> std::string {
        if (rawName.empty() || rawName[0] != '$') return rawName;
        if (cellType == "$and" || cellType == "$logic_and" || cellType == "$reduce_and") return "&";
        if (cellType == "$or" || cellType == "$logic_or" || cellType == "$reduce_or") return "|";
        if (cellType == "$xor" || cellType == "$reduce_xor") return "^";
        if (cellType == "$xnor") return "~^";
        if (cellType == "$not" || cellType == "$logic_not") return "~";
        if (cellType == "$mux" || cellType == "$pmux") return "MUX";
        if (cellType == "$demux") return "DEMUX";
        if (cellType.find("dff") != std::string::npos) return "DFF";
        if (cellType.find("latch") != std::string::npos) return "LATCH";
        if (cellType == "$add") return "+";
        if (cellType == "$sub") return "-";
        if (cellType == "$mul") return "\u00d7";
        if (cellType == "$div") return "/";
        if (cellType == "$eq") return "==";
        if (cellType == "$ne") return "!=";
        if (cellType == "$lt") return "<";
        if (cellType == "$le") return "<=";
        if (cellType == "$gt") return ">";
        if (cellType == "$ge") return ">=";
        if (cellType == "$shl" || cellType == "$sshl") return "<<";
        if (cellType == "$shr" || cellType == "$sshr") return ">>";
        std::string kind = cellType;
        if (!kind.empty() && kind[0] == '$') kind = kind.substr(1);
        return kind.empty() ? "CELL" : kind;
    };
    const auto drawNameLabel = [&](const SgNode& node, const wxPoint2DDouble& topLeft,
                                   double boxWidth, bool setFont) {
        if (setFont) setNameFont();
        const std::string displayName = node.kind == "cell"
            ? formatCellName(node.name, node.cellType)
            : node.name;
        std::string label = displayName;
        if (node.collapsed) {
            const std::string type = !node.module.empty() ? node.module : node.cellType;
            label = "\u25b8 " + displayName + (type.empty() ? "" : "  (" + type + ")");
        }
        if (skipSections & 16) return;
        wxString text = SgFromUtf8(label);
        const double maxW = std::max(16.0, boxWidth - 16.0);
        double tw = 0.0, th = 0.0;
        gc->GetTextExtent(text, &tw, &th);
        ++paintCounters_.get_text_extent;
        if (tw > maxW && text.length() > 3) {
            while (text.length() > 1) {
                text.RemoveLast();
                gc->GetTextExtent(text + "...", &tw, &th);
                ++paintCounters_.get_text_extent;
                if (tw <= maxW) {
                    text += "...";
                    break;
                }
            }
        }
        if (node.kind == "cell" && !node.collapsed && tw < boxWidth - 28.0) {
            // Center clean gate symbol inside the Logisim-style gate body
            const double boxHeight = node.h * scale_;
            const double cy = (boxHeight > th + 12.0) ? (topLeft.m_y + (boxHeight - th) * 0.5)
                                                      : (topLeft.m_y + 5.0);
            gc->DrawText(text, topLeft.m_x + (boxWidth - tw) * 0.5, cy);
        } else {
            gc->DrawText(text, topLeft.m_x + 8, topLeft.m_y + 5);
        }
        ++paintCounters_.draw_text;
    };
    const auto drawPinLabels = [&](const std::string& id, const SgNode& node, bool setFont) {
        if (!drawText || (skipSections & 16) || node.collapsed || !drawBodyDetail || scale_ < 0.65) return;
        if (setFont) setPinFont();
        for (const auto& entry : node.pins) {
            const SgPin& pin = entry.second;
            const wxPoint2DDouble at = ToScreen(pin.x, pin.y);
            std::string text = pin.displayName.empty() ? entry.first : pin.displayName;
            if (pin.width > 1) text += "[" + std::to_string(pin.width) + "]";
            double textWidth = 0, textHeight = 0, descent = 0, leading = 0;
            gc->GetTextExtent(SgFromUtf8(text), &textWidth, &textHeight, &descent, &leading);
            ++paintCounters_.get_text_extent;
            const double labelX = pin.side == "left" ? at.m_x + 7 : at.m_x - 7 - textWidth;
            const bool bitRow = node.busExpanded && pin.bit >= 0;
            if (bitRow) {
                gc->SetFont(wxFont(7, wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
                                   wxFONTWEIGHT_NORMAL), wxColour(60, 90, 140));
                ++paintCounters_.set_font;
            }
            gc->DrawText(SgFromUtf8(text), labelX, at.m_y - textHeight / 2);
            ++paintCounters_.draw_text;
            if (bitRow) setPinFont();
        }
    };
    const auto drawCollapsedHint = [&](const SgNode& node, const wxPoint2DDouble& topLeft,
                                       double h, bool setFont) {
        if (!node.collapsed || (skipSections & 32)) return;
        if (setFont) setCollapsedFont();
        gc->DrawText("collapsed (Ctrl+Shift+E expands)", topLeft.m_x + 8, topLeft.m_y + h - 14);
        ++paintCounters_.draw_text;
    };
    const auto drawBusHint = [&](const SgNode& node, const wxPoint2DDouble& topLeft, double h,
                                 bool setFont) {
        if (!node.busExpanded || node.collapsed || !drawBodyDetail || (skipSections & 32)) return;
        if (setFont) setBusFont();
        gc->DrawText("bit rows (B merges)", topLeft.m_x + 8, topLeft.m_y + h - 13);
        ++paintCounters_.draw_text;
    };
    const auto drawModuleHint = [&](const SgNode& node, const wxPoint2DDouble& topLeft, double h,
                                    bool setFont) {
        if (node.collapsed ||
            (node.kind != "instance" && node.kind != "block_group") ||
            node.module.empty() ||
            (skipSections & 32)) {
            return;
        }
        if (setFont) setModuleFont();
        gc->DrawText(SgFromUtf8(node.module), topLeft.m_x + 8, topLeft.m_y + h - 14);
        ++paintCounters_.draw_text;
    };

    // --- geometry ------------------------------------------------------------ //
    if ((panning_ || movingNode_) && nodeDrawOrder.size() > 50) {
        gc->SetAntialiasMode(wxANTIALIAS_NONE);
    }
    wxGraphicsPath plainGatePath = gc->CreatePath();
    bool hasPlainGates = false;
    wxGraphicsPath allPinsPath = gc->CreatePath();
    bool hasAnyPins = false;

    const auto drawNode = [&](const std::string& id, const SgNode& node) {
        wxPoint2DDouble topLeft;
        double w = 0.0;
        double h = 0.0;
        if (!nodeBox(node, &topLeft, &w, &h)) return;
        wxColour fill = SgNodeFill(), edge = SgNodeEdge();
        if (node.kind == "instance") { fill = SgInstFill(); edge = SgInstEdge(); }
        else if (node.kind == "block_group") { fill = wxColour(236, 243, 255); edge = wxColour(70, 120, 200); }
        else if (node.kind == "cell") { fill = SgCellFill(); edge = SgCellEdge(); }
        else if (node.kind == "port") { fill = SgPortFill(); edge = SgPortEdge(); }
        const bool selected = IsSelected(id);
        const bool primary = id == selected_;
        const bool highlighted = NodeHighlighted(id);
        const bool match = searchMatches_.count(id) > 0;
        const bool current = !searchCurrent_.empty() && searchCurrent_ == id;
        double penWidth = 1.4;
        wxColour pen = edge;
        if (highlighted) { pen = SgHighlight(); penWidth = 2.8; }
        if (match) { pen = SgMatch(); penWidth = 2.4; }
        if (current) { pen = SgMatchCurrent(); penWidth = 3.2; }
        if (selected) { pen = SgSel(); penWidth = primary ? 3.0 : 2.0; }
        const bool specialGate = selected || highlighted || match || current;
        if (node.kind == "cell" && !node.collapsed) {
            if (specialGate) {
                gc->SetBrush(selected || highlighted
                                 ? wxBrush(wxColour(110, 90, 190, 20))
                                 : *wxTRANSPARENT_BRUSH);
                wxPen gatePen(pen, penWidth);
                gatePen.SetJoin(wxJOIN_ROUND);
                gatePen.SetCap(wxCAP_ROUND);
                gc->SetPen(gatePen);
            }
        } else {
            gc->SetBrush(wxBrush(fill));
            gc->SetPen(wxPen(pen, penWidth));
        }
        if (node.kind == "cell" && !node.collapsed) {
            const double x = topLeft.m_x, y = topLeft.m_y;
            const std::string& ct = node.cellType;
            // Logisim / SigFlow CanvasElement style: natural ~1:1 gate aspect ratio centered in node box
            const double gh = std::max(h, 36.0 * scale_);
            const double gy = y + (h - gh) * 0.5;
            const bool isNotGate = (ct == "$not" || ct == "$logic_not");
            const bool isMuxGate = (ct == "$mux" || ct == "$pmux" || ct == "$demux");
            const double targetAspect = isNotGate ? 0.95 : (isMuxGate ? 0.85 : 1.12);
            const double maxGateW = std::max(24.0, w - 18.0);
            const double gw = std::clamp(gh * targetAspect, 24.0, maxGateW);
            const double gx = x + (w - gw) * 0.5;
            const double bubbleR = std::clamp(gh * 0.08, 3.0, 4.5);
            double inLeadExtend = 0.0;

            wxGraphicsPath localPath;
            wxGraphicsPath& targetPath = specialGate ? (localPath = gc->CreatePath()) : plainGatePath;
            if (!specialGate) hasPlainGates = true;

            if (ct == "$and" || ct == "$logic_and" || ct == "$reduce_and") {
                constexpr double k = 0.55228475;
                const double rx = gw * 0.5;
                const double ry = gh * 0.5;
                const double cx = gx + gw * 0.5;
                const double cy = gy + ry;
                targetPath.MoveToPoint(gx, gy);
                targetPath.AddLineToPoint(cx, gy);
                targetPath.AddCurveToPoint(cx + k * rx, gy, gx + gw, cy - k * ry, gx + gw, cy);
                targetPath.AddCurveToPoint(gx + gw, cy + k * ry, cx + k * rx, gy + gh, cx, gy + gh);
                targetPath.AddLineToPoint(gx, gy + gh);
                targetPath.CloseSubpath();
            } else if (ct == "$or" || ct == "$logic_or" || ct == "$reduce_or") {
                // Normalized from SigFlow main/canvas_elements.json ("or")
                targetPath.MoveToPoint(gx, gy);
                targetPath.AddCurveToPoint(gx + gw * 0.33375, gy,
                                           gx + gw * 0.7775, gy + gh * 0.25,
                                           gx + gw, gy + gh * 0.5);
                targetPath.AddCurveToPoint(gx + gw * 0.7775, gy + gh * 0.75,
                                           gx + gw * 0.33375, gy + gh,
                                           gx, gy + gh);
                targetPath.AddCurveToPoint(gx + gw * 0.16625, gy + gh * 0.75,
                                           gx + gw * 0.16625, gy + gh * 0.25,
                                           gx, gy);
                targetPath.CloseSubpath();
                inLeadExtend = gw * 0.08;
            } else if (ct == "$xor" || ct == "$xnor" || ct == "$reduce_xor") {
                // Normalized from SigFlow main/canvas_elements.json ("xor" / "xnor")
                const bool isXnor = (ct == "$xnor");
                const double bw = isXnor ? std::max(16.0, gw - bubbleR * 2.0) : gw;
                targetPath.MoveToPoint(gx + bw * 0.11, gy);
                targetPath.AddCurveToPoint(gx + bw * 0.40625, gy,
                                           gx + bw * 0.8025, gy + gh * 0.25,
                                           gx + bw, gy + gh * 0.5);
                targetPath.AddCurveToPoint(gx + bw * 0.8025, gy + gh * 0.75,
                                           gx + bw * 0.40625, gy + gh,
                                           gx + bw * 0.11, gy + gh);
                targetPath.AddCurveToPoint(gx + bw * 0.25875, gy + gh * 0.75,
                                           gx + bw * 0.25875, gy + gh * 0.25,
                                           gx + bw * 0.11, gy);
                targetPath.CloseSubpath();

                targetPath.MoveToPoint(gx, gy);
                targetPath.AddCurveToPoint(gx + bw * 0.14875, gy + gh * 0.25,
                                           gx + bw * 0.14875, gy + gh * 0.75,
                                           gx, gy + gh);
                if (isXnor) {
                    targetPath.AddEllipse(gx + bw, gy + gh * 0.5 - bubbleR, bubbleR * 2.0, bubbleR * 2.0);
                }
                inLeadExtend = bw * 0.06;
            } else if (ct == "$not" || ct == "$logic_not") {
                const double bw = std::max(14.0, gw - bubbleR * 2.0);
                const double topY = gy + gh * 0.12;
                const double botY = gy + gh * 0.88;
                targetPath.MoveToPoint(gx, topY);
                targetPath.AddLineToPoint(gx + bw, gy + gh * 0.5);
                targetPath.AddLineToPoint(gx, botY);
                targetPath.CloseSubpath();
                targetPath.AddEllipse(gx + bw, gy + gh * 0.5 - bubbleR, bubbleR * 2.0, bubbleR * 2.0);
            } else if (ct == "$mux" || ct == "$pmux" || ct == "$demux") {
                const double inset = std::min(14.0, gh * 0.18);
                targetPath.MoveToPoint(gx, gy);
                targetPath.AddLineToPoint(gx + gw, gy + inset);
                targetPath.AddLineToPoint(gx + gw, gy + gh - inset);
                targetPath.AddLineToPoint(gx, gy + gh);
                targetPath.CloseSubpath();
            } else if (ct == "$add" || ct == "$sub" || ct == "$mul" || ct == "$div" ||
                       ct == "$mod" || ct == "$eq" || ct == "$ne" || ct == "$lt" ||
                       ct == "$le" || ct == "$gt" || ct == "$ge" || ct == "$shl" ||
                       ct == "$shr" || ct == "$sshl" || ct == "$sshr" ||
                       ct == "$shift" || ct == "$shiftx") {
                const double cut = std::min(10.0, std::min(gw, gh) * 0.18);
                targetPath.MoveToPoint(gx + cut, gy);
                targetPath.AddLineToPoint(gx + gw - cut, gy);
                targetPath.AddLineToPoint(gx + gw, gy + cut);
                targetPath.AddLineToPoint(gx + gw, gy + gh - cut);
                targetPath.AddLineToPoint(gx + gw - cut, gy + gh);
                targetPath.AddLineToPoint(gx + cut, gy + gh);
                targetPath.AddLineToPoint(gx, gy + gh - cut);
                targetPath.AddLineToPoint(gx, gy + cut);
                targetPath.CloseSubpath();
            } else {
                targetPath.AddRectangle(gx, gy, gw, gh);
                if (ct.find("dff") != std::string::npos || ct.find("latch") != std::string::npos) {
                    for (const auto& entry : node.pins) {
                        if (entry.first == "CLK" || entry.first == "C") {
                            const wxPoint2DDouble at = ToScreen(entry.second.x, entry.second.y);
                            const double cy = std::clamp(at.m_y, gy + 5.0, gy + gh - 5.0);
                            targetPath.MoveToPoint(gx, cy - 5.0);
                            targetPath.AddLineToPoint(gx + 7.0, cy);
                            targetPath.AddLineToPoint(gx, cy + 5.0);
                            break;
                        }
                    }
                }
            }

            // Logisim-style horizontal pin lead stubs from node boundary pins to inset gate body
            if (drawBodyDetail) {
                for (const auto& entry : node.pins) {
                    const SgPin& pin = entry.second;
                    const wxPoint2DDouble at = ToScreen(pin.x, pin.y);
                    const bool isRight = (at.m_x >= x + w * 0.5);
                    const double targetX = isRight ? (gx + gw) : (gx + inLeadExtend);
                    if (std::abs(at.m_x - targetX) > 1.0) {
                        targetPath.MoveToPoint(at.m_x, at.m_y);
                        targetPath.AddLineToPoint(targetX, at.m_y);
                    }
                }
            }
            if (specialGate) {
                gc->DrawPath(localPath);
            }
        } else {
            gc->DrawRoundedRectangle(topLeft.m_x, topLeft.m_y, w, h, 6);
        }
        ++paintCounters_.set_brush;
        ++paintCounters_.set_pen;
        ++paintCounters_.rounded_rect;
        ++frameStats_.drawn_items;
        if (drawBodyDetail && !node.collapsed) {
            const SgPin* hoveredPin = nullptr;
            for (const auto& entry : node.pins) {
                if (hoverPinNode_ == id && hoverPin_ == entry.first) {
                    hoveredPin = &entry.second;
                    continue;
                }
                const wxPoint2DDouble at = ToScreen(entry.second.x, entry.second.y);
                allPinsPath.AddRectangle(at.m_x - 3.0, at.m_y - 3.0, 6, 6);
                hasAnyPins = true;
            }
            if (hoveredPin != nullptr) {
                const wxPoint2DDouble at = ToScreen(hoveredPin->x, hoveredPin->y);
                gc->SetBrush(wxBrush(SgWireHot()));
                gc->SetPen(wxPen(wxColour(60, 60, 70), 1));
                gc->DrawRectangle(at.m_x - 3.0, at.m_y - 3.0, 6, 6);
            }
        }
        const auto issue = issues_.find(id);
        if (issue != issues_.end()) {
            gc->SetBrush(wxBrush(issue->second == "blocking" ? SgIssue() : SgWarn()));
            gc->SetPen(wxPen(*wxTRANSPARENT_PEN));
            gc->DrawEllipse(topLeft.m_x + w - 14, topLeft.m_y + 4, 8, 8);
        }
        if (!labelPass) {
            // Legacy order: this node's labels immediately after its body.
            drawNameLabel(node, topLeft, w, true);
            drawCollapsedHint(node, topLeft, h, true);
            drawPinLabels(id, node, true);
            drawBusHint(node, topLeft, h, true);
            drawModuleHint(node, topLeft, h, true);
        }
    };

    for (const auto& id : nodeDrawOrder) {
        const auto found = definition->nodes.find(id);
        if (found == definition->nodes.end()) continue;
        drawNode(found->first, found->second);
    }
    if (hasPlainGates) {
        wxPen plainGatePen(wxColour(0x33, 0x33, 0x33), 1.8);
        plainGatePen.SetJoin(wxJOIN_ROUND);
        plainGatePen.SetCap(wxCAP_ROUND);
        gc->SetBrush(*wxTRANSPARENT_BRUSH);
        gc->SetPen(plainGatePen);
        gc->StrokePath(plainGatePath);
        ++paintCounters_.stroke_path;
    }
    if (hasAnyPins) {
        gc->SetBrush(wxBrush(wxColour(120, 120, 130)));
        gc->SetPen(wxPen(wxColour(60, 60, 70), 1));
        gc->DrawPath(allPinsPath);
        ++paintCounters_.draw_path;
    }

    if (labelPass) {
        // One font change per group instead of three per node: that is the hypothesis of §3.11.
        const auto eachNode = [&](const std::function<void(const SgNode&, const wxPoint2DDouble&,
                                                          double)>& body) {
            for (const auto& id : nodeDrawOrder) {
                const auto found = definition->nodes.find(id);
                if (found == definition->nodes.end()) continue;
                wxPoint2DDouble topLeft;
                double w = 0.0;
                double h = 0.0;
                if (!nodeBox(found->second, &topLeft, &w, &h)) continue;
                body(found->second, topLeft, h);
            }
        };
        setNameFont();
        eachNode([&](const SgNode& node, const wxPoint2DDouble& topLeft, double) {
            drawNameLabel(node, topLeft, node.w * scale_, false);
        });
        setPinFont();
        for (const auto& id : nodeDrawOrder) {
            const auto found = definition->nodes.find(id);
            if (found == definition->nodes.end()) continue;
            wxPoint2DDouble topLeft;
            double w = 0.0;
            double h = 0.0;
            if (!nodeBox(found->second, &topLeft, &w, &h)) continue;
            drawPinLabels(found->first, found->second, false);
        }
        setCollapsedFont();
        eachNode([&](const SgNode& node, const wxPoint2DDouble& topLeft, double h) {
            drawCollapsedHint(node, topLeft, h, false);
        });
        setBusFont();
        eachNode([&](const SgNode& node, const wxPoint2DDouble& topLeft, double h) {
            drawBusHint(node, topLeft, h, false);
        });
        setModuleFont();
        eachNode([&](const SgNode& node, const wxPoint2DDouble& topLeft, double h) {
            drawModuleHint(node, topLeft, h, false);
        });
    }
    sectionDone(&paintSections_.nodes);
    paintSpan.Annotate("nodes", static_cast<double>(frameStats_.nodes_visible));
    paintSpan.Annotate("edges", static_cast<double>(frameStats_.edges_visible));
    paintSpan.Annotate("drawn", static_cast<double>(frameStats_.drawn_items));
    sectionDone(&paintSections_.tail);
    paintSpan.Annotate("lod", lodLevel);
    gc->SetFont(wxFont(9, wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
                       wxFONTWEIGHT_NORMAL), wxColour(120, 120, 130));
    gc->DrawText(SgFromUtf8("definition: " + definition->name +
                            "   dbl-click enters | I/O fan-in·out | B bus bits | "
                            "Ctrl+E collapse | Ctrl+Shift+E expand | Esc clears"),
                 12, GetClientSize().y - 18);
}

// --------------------------------------------------------------------------- //
// mouse gestures
// --------------------------------------------------------------------------- //
void SgCanvas::OnLeftDown(wxMouseEvent& event) {
    SetFocus();
    wxPoint point = event.GetPosition();
    std::string node, pin;
    bool isOutput = false;
    if (HitTestPin(point, &node, &pin, &isOutput)) {
        gesture_.Begin(sigflow::viewer::SgGesture::Mode::drag);
        dragging_ = true;
        dragNode_ = node;
        dragPin_ = pin;
        dragIsOutput_ = isOutput;
        dragStart_ = point;
        dragCurrent_ = point;
        CaptureMouse();
        if (frame_) frame_->RegisterPinDrag(node, pin, isOutput);
        Refresh();
        return;
    }
    SgNode* hit = HitTestNode(point);
    if (hit) {
        const bool accumulate = wxGetKeyState(WXK_SHIFT) || wxGetKeyState(WXK_CONTROL);
        if (accumulate) {
            // U5.10: Ctrl/Shift toggles this node in the selection set.
            if (!selection_.insert(hit->id).second) {
                selection_.erase(hit->id);
                if (selected_ == hit->id) selected_.clear();
            }
            selected_ = hit->id;
        } else if (selected_ != hit->id || selection_.size() != 1) {
            selected_ = hit->id;
            selection_.clear();
            selection_.insert(hit->id);
        }
        RecomputeHighlight();
        gesture_.Begin(sigflow::viewer::SgGesture::Mode::move);
        movingNode_ = true;
        movingNodeId_ = hit->id;
        nodeDragStart_ = point;
        nodeStartX_ = hit->x;
        nodeStartY_ = hit->y;
        CaptureMouse();
        Refresh();
        if (frame_) {
            if (hit->kind == "cell") {
                auto describeCell = [](const std::string& ct) -> std::string {
                    if (ct == "$and" || ct == "$logic_and" || ct == "$reduce_and")
                        return "逻辑与门 (AND)：输入全为 1 时输出 1";
                    if (ct == "$or" || ct == "$logic_or" || ct == "$reduce_or")
                        return "逻辑或门 (OR)：任一输入为 1 时输出 1";
                    if (ct == "$xor" || ct == "$reduce_xor")
                        return "异或门 (XOR)：输入不相同时输出 1（常用于求和/校验）";
                    if (ct == "$xnor")
                        return "同或门 (XNOR)：输入相同时输出 1";
                    if (ct == "$not" || ct == "$logic_not")
                        return "非门 / 反相器 (NOT)：对输入信号取反";
                    if (ct == "$mux" || ct == "$pmux")
                        return "多路选择器 (MUX)：按选择信号 S 在多路输入间切换输出";
                    if (ct == "$demux")
                        return "解复用器 (DEMUX)：将输入路由到指定输出";
                    if (ct.find("dff") != std::string::npos)
                        return "D 触发器 (DFF)：在时钟 CLK 边沿锁存 D 端数据并输出到 Q";
                    if (ct.find("latch") != std::string::npos)
                        return "D 锁存器 (LATCH)：使能有效时透传数据，否则保持原值";
                    if (ct == "$add") return "加法器 (+)：计算两输入之和";
                    if (ct == "$sub") return "减法器 (-)：计算两输入之差";
                    if (ct == "$mul") return "乘法器 (×)：计算两输入之积";
                    if (ct == "$eq" || ct == "$ne") return "相等比较器：比较两输入是否相等";
                    if (ct == "$lt" || ct == "$le" || ct == "$gt" || ct == "$ge")
                        return "大小比较器：比较两输入数值大小";
                    if (ct == "$shl" || ct == "$sshl") return "左移器 (<<)：将输入按位左移";
                    if (ct == "$shr" || ct == "$sshr") return "右移器 (>>)：将输入按位右移";
                    return "逻辑单元 (" + ct + ")";
                };
                std::string outs;
                for (const auto& edge : view_.edges) {
                    if (edge.fromOwner == hit->id && !edge.net.empty()) {
                        if (!outs.empty()) outs += ", ";
                        outs += edge.net;
                    }
                }
                std::string msg = describeCell(hit->cellType);
                if (!outs.empty()) msg += "  |  驱动信号: " + outs;
                frame_->SetStatus(SgFromUtf8(msg));
            } else if (hit->kind == "block_group") {
                frame_->SetStatus(SgFromUtf8("语义块: " + hit->name + " — 双击进入内部查看/编辑门电路"));
            }
            frame_->WriteProbe();
        }
        return;
    }
    if (!highlightMode_.empty()) {
        // Clicking blank space drops the fan-in/fan-out highlight (T8.3).
        ClearHighlight();
    }
    if (!selected_.empty()) {
        selected_.clear();
        RecomputeHighlight();
    }
    if (wxGetKeyState(WXK_SHIFT)) {
        // U5.10: Shift on empty space draws a marquee; a plain drag still pans.
        gesture_.Begin(sigflow::viewer::SgGesture::Mode::drag);
        marquee_ = true;
        marqueeStart_ = point;
        marqueeEnd_ = point;
        CaptureMouse();
        Refresh();
        if (frame_) frame_->WriteProbe();
        return;
    }
    gesture_.Begin(sigflow::viewer::SgGesture::Mode::pan);
    panning_ = true;
    panStart_ = point;
    panOffsetX_ = offsetX_;
    panOffsetY_ = offsetY_;
    CaptureMouse();
    Refresh();
    if (frame_) frame_->WriteProbe();
}

void SgCanvas::OnMotion(wxMouseEvent& event) {
    dragCurrent_ = event.GetPosition();
    if (marquee_) {
        marqueeEnd_ = event.GetPosition();
        Refresh();
        return;
    }
    if (movingNode_) {
        auto found = view_.nodes.find(movingNodeId_);
        if (found != view_.nodes.end()) {
            const double x = nodeStartX_ + (event.GetPosition().x - nodeDragStart_.x) / scale_;
            const double y = nodeStartY_ + (event.GetPosition().y - nodeDragStart_.y) / scale_;
            // U9.2: the same function the benchmark drives - damage, move, re-index, repaint the
            // damaged union (or the window when it grew too large to be worth per-rect calls).
            MoveNodeTo(movingNodeId_, x, y);
        }
        return;
    }
    if (dragging_) {
        // While dragging, keep the hover hit-test live so the canvas shows the
        // drop target and the probe can confirm it.
        std::string node, pin;
        bool isOutput = false;
        if (HitTestPin(event.GetPosition(), &node, &pin, &isOutput)) {
            hoverPinNode_ = node;
            hoverPin_ = pin;
        } else {
            hoverPinNode_.clear();
            hoverPin_.clear();
        }
        Refresh();
        if (frame_) frame_->WriteProbe();
        return;
    }
    if (panning_) {
        offsetX_ = panOffsetX_ + (event.GetPosition().x - panStart_.x);
        offsetY_ = panOffsetY_ + (event.GetPosition().y - panStart_.y);
        Refresh();
        return;
    }
    std::string node, pin;
    bool isOutput = false;
    bool over = HitTestPin(event.GetPosition(), &node, &pin, &isOutput);
    if (over != !hoverPin_.empty() || (over && (pin != hoverPin_ || node != hoverPinNode_))) {
        hoverPinNode_ = over ? node : "";
        hoverPin_ = over ? pin : "";
        Refresh();
        // U5.1: the pin under the cursor names itself, with its bit range and the
        // capability the registry reports.
        if (over && frame_) frame_->ShowPinReference(node, pin);
        // Publish the new hit-test result so the real-mouse harness can verify
        // the cursor is over the intended pin before it presses (the probe is
        // only written when a probe path was requested).
        if (frame_) frame_->WriteProbe();
    }
}

void SgCanvas::FinishMarquee() {
    marquee_ = false;
    const int left = std::min(marqueeStart_.x, marqueeEnd_.x);
    const int right = std::max(marqueeStart_.x, marqueeEnd_.x);
    const int top = std::min(marqueeStart_.y, marqueeEnd_.y);
    const int bottom = std::max(marqueeStart_.y, marqueeEnd_.y);
    // A click without a drag clears the selection, which is what clicking empty space
    // means; a real rectangle adds every node it touches.
    if (right - left < 3 && bottom - top < 3) {
        selection_.clear();
        selected_.clear();
        RecomputeHighlight();
        Refresh();
        if (frame_) frame_->WriteProbe();
        return;
    }
    // The canvas already has one screen-to-graph conversion; use it rather than a second
    // convention that would drift.
    const wxPoint2DDouble topLeft = ToGraph(wxPoint(left, top));
    const wxPoint2DDouble bottomRight = ToGraph(wxPoint(right, bottom));
    selection_.clear();
    for (const auto& item : view_.nodes) {
        const SgNode& node = item.second;
        const bool inside = node.x + node.w >= topLeft.m_x &&
                            node.x <= bottomRight.m_x &&
                            node.y + node.h >= topLeft.m_y &&
                            node.y <= bottomRight.m_y;
        if (inside) selection_.insert(item.first);
    }
    selected_ = selection_.empty() ? std::string() : *selection_.begin();
    RecomputeHighlight();
    Refresh();
    if (frame_) frame_->WriteProbe();
}

void SgCanvas::OnLeftUp(wxMouseEvent& event) {
    if (marquee_) {
        marqueeEnd_ = event.GetPosition();
        if (HasCapture()) ReleaseMouse();
        gesture_.End();
        FinishMarquee();
        return;
    }
    if (movingNode_) {
        movingNode_ = false;
        gesture_.End();
        if (HasCapture()) ReleaseMouse();
        auto found = view_.nodes.find(movingNodeId_);
        if (found != view_.nodes.end() && frame_ &&
            (found->second.x != nodeStartX_ || found->second.y != nodeStartY_))
            frame_->MoveNode(movingNodeId_, found->second.x, found->second.y);
        return;
    }
    if (dragging_) {
        dragging_ = false;
        gesture_.End();
        if (HasCapture()) ReleaseMouse();
        const SgDefinitionLayout* definition = CurrentDefinition();
        std::string node, pin;
        bool isOutput = false;
        bool overPin = HitTestPin(event.GetPosition(), &node, &pin, &isOutput);
        std::string sourceNode = dragNode_;
        std::string sourcePin = dragPin_;
        bool sourceIsOutput = dragIsOutput_;
        const auto pinInfo = [&](const std::string& owner, const std::string& name) -> const SgPin* {
            if (!definition) return nullptr;
            const auto nodeIt = definition->nodes.find(owner);
            if (nodeIt == definition->nodes.end()) return nullptr;
            const auto pinIt = nodeIt->second.pins.find(name);
            return pinIt == nodeIt->second.pins.end() ? nullptr : &pinIt->second;
        };
        const SgPin* start = pinInfo(sourceNode, sourcePin);
        const SgPin* end = overPin ? pinInfo(node, pin) : nullptr;
        const bool startBit = start && start->bit >= 0;
        const bool endBit = end && end->bit >= 0;
        if (startBit || endBit) {
            if (frame_ && startBit && endBit && sourceIsOutput != isOutput) {
                const SgPin* input = sourceIsOutput ? end : start;
                const SgPin* output = sourceIsOutput ? start : end;
                frame_->ApplyOp({{"kind", "connect"},
                    {"owner", sourceIsOutput ? node : sourceNode}, {"pin", input->bitOf},
                    {"src_owner", sourceIsOutput ? sourceNode : node}, {"src_pin", output->bitOf},
                    {"dst_bits", std::to_string(input->bit)}, {"src_bits", std::to_string(output->bit)}});
            } else if (frame_) {
                frame_->SetStatus("connect one expanded output bit to one expanded input bit");
            }
            Refresh();
            return;
        }
        if (overPin && !isOutput) {
            if (sourceIsOutput) {
                if (frame_)
                    frame_->ApplyOp({{"kind", "connect"}, {"owner", node}, {"pin", pin},
                                     {"src_owner", sourceNode},
                                     {"src_pin", sourcePin}});
            } else {
                std::string driverNode, driverPin;
                if (definition) {
                    for (const auto& edge : definition->edges) {
                        if (edge.toOwner == sourceNode && edge.toPin == sourcePin) {
                            driverNode = edge.fromOwner;
                            driverPin = edge.fromPin;
                            break;
                        }
                    }
                }
                if (!driverNode.empty() && frame_)
                    frame_->ApplyOp({{"kind", "connect"}, {"owner", node}, {"pin", pin},
                                     {"src_owner", driverNode},
                                     {"src_pin", driverPin}});
                else if (definition && frame_) {
                    // A disconnected input can join the net of a connected
                    // input by dragging to it, just as in the other direction.
                    for (const auto& edge : definition->edges) {
                        if (edge.toOwner == node && edge.toPin == pin) {
                            driverNode = edge.fromOwner;
                            driverPin = edge.fromPin;
                            break;
                        }
                    }
                    if (!driverNode.empty())
                        frame_->ApplyOp({{"kind", "connect"}, {"owner", sourceNode},
                                         {"pin", sourcePin}, {"src_owner", driverNode},
                                         {"src_pin", driverPin}});
                    else
                        frame_->SetStatus("neither input has a driver to connect");
                }
            }
        } else if (overPin && isOutput && !sourceIsOutput && frame_) {
            // A dangling (or already connected) input can also start a wire:
            // dropping it on an output connects that output to the input.
            frame_->ApplyOp({{"kind", "connect"}, {"owner", sourceNode},
                             {"pin", sourcePin}, {"src_owner", node},
                             {"src_pin", pin}});
        } else if (!overPin && !sourceIsOutput && frame_) {
            frame_->ApplyOp({{"kind", "disconnect"}, {"owner", sourceNode},
                             {"pin", sourcePin}});
        }
        Refresh();
        return;
    }
    if (panning_) {
        panning_ = false;
        if (HasCapture()) ReleaseMouse();
    }
}

// Right-click a port: the only place the port inspector is reachable from, so it has to be a
// node hit test rather than a menu over the whole canvas.
void SgCanvas::OnRightUp(wxMouseEvent& event) {
    const SgNode* node = HitTestNode(event.GetPosition());
    if (node == nullptr || node->kind != "port" || frame_ == nullptr) {
        event.Skip();
        return;
    }
    wxMenu menu;
    const int open = wxWindow::NewControlId();
    menu.Append(open, "Port properties\u2026");
    int chosen = wxID_NONE;
    menu.Bind(wxEVT_MENU, [&chosen](wxCommandEvent& pressed) { chosen = pressed.GetId(); });
    PopupMenu(&menu, event.GetPosition());
    if (chosen == open) frame_->ShowPortInspector(node->id);
    event.Skip(false);
}

void SgCanvas::OnDoubleClick(wxMouseEvent& event) {
    SgNode* hit = HitTestNode(event.GetPosition());
    if (!hit) return;
    if (hit->kind == "block_group") {
        const std::string title = hit->name;
        activeGroupId_ = hit->id;
        RebuildView();
        ResetView();
        Refresh();
        if (frame_) {
            frame_->SetStatus(SgFromUtf8("entered " + title + " (Alt+Up or Up one level to return)"));
        }
        return;
    }
    if (hit->kind == "instance" && frame_) frame_->EnterDefinition(hit->id);
}

void SgCanvas::OnWheel(wxMouseEvent& event) {
    if (movingNode_ || dragging_ || panning_ || marquee_) CancelGesture(true);
    ZoomBy(event.GetWheelRotation() > 0 ? 1.12 : 1.0 / 1.12, event.GetPosition());
}

void SgCanvas::ZoomBy(double factor, const wxPoint& anchor) {
    double beforeX = (anchor.x - offsetX_) / scale_;
    double beforeY = (anchor.y - offsetY_) / scale_;
    scale_ = std::max(0.2, std::min(4.0, scale_ * factor));
    offsetX_ = anchor.x - beforeX * scale_;
    offsetY_ = anchor.y - beforeY * scale_;
    Refresh();
}

void SgCanvas::OnKeyDown(wxKeyEvent& event) {
    int key = event.GetKeyCode();
    if (key == WXK_ESCAPE) {
        bool changed = dragging_ || movingNode_ || panning_ || marquee_;
        if (changed) CancelGesture(true);
        if (!highlightMode_.empty()) {
            ClearHighlight();
            changed = true;
        }
        if (changed && frame_) frame_->WriteProbe();
        return;
    }
    if (key == WXK_DELETE || key == WXK_BACK) {
        if (!selected_.empty() && frame_) frame_->DeleteSelected(selected_);
        return;
    }
    if ((key == 'C' || key == 'c') && event.ControlDown() && !event.AltDown()) {
        if (frame_) frame_->CopyInstance(selected_);
        return;
    }
    if ((key == 'X' || key == 'x') && event.ControlDown() && !event.AltDown()) {
        if (frame_ && frame_->CopyInstance(selected_, true)) frame_->DeleteSelected(selected_);
        return;
    }
    if ((key == 'V' || key == 'v') && event.ControlDown() && !event.AltDown()) {
        if (frame_) frame_->PasteInstance();
        return;
    }
    if (key == 'Z' && event.ControlDown()) {
        if (frame_) event.ShiftDown() ? frame_->Redo() : frame_->Undo();
        return;
    }
    if (key == 'Y' && event.ControlDown()) {
        if (frame_) frame_->Redo();
        return;
    }
    if (!event.ControlDown() && !event.AltDown()) {
        // T8.3 view-only keyboard toggles.
        if (key == 'I' || key == 'i') { ToggleHighlight(true); return; }
        if (key == 'O' || key == 'o') { ToggleHighlight(false); return; }
        if (key == 'B' || key == 'b') { ToggleBusExpand(); return; }
    }
    event.Skip();
}

void SgCanvas::OnCaptureLost(wxMouseCaptureLostEvent&) {
    CancelGesture(false);
}

void SgCanvas::OnFocusLost(wxFocusEvent& event) {
    if (dragging_ || movingNode_ || panning_ || marquee_) CancelGesture(true);
    event.Skip();
}

void SgCanvas::CancelGesture(bool releaseCapture) {
    gesture_.Cancel();
    if (movingNode_) {
        auto found = view_.nodes.find(movingNodeId_);
        if (found != view_.nodes.end()) {
            const double dx = nodeStartX_ - found->second.x;
            const double dy = nodeStartY_ - found->second.y;
            found->second.x = nodeStartX_;
            found->second.y = nodeStartY_;
            for (auto& pin : found->second.pins) { pin.second.x += dx; pin.second.y += dy; }
            for (auto& edge : view_.edges) {
                if (edge.fromOwner == movingNodeId_) { edge.x1 += dx; edge.y1 += dy; }
                if (edge.toOwner == movingNodeId_) { edge.x2 += dx; edge.y2 += dy; }
            }
            // A cancelled drag must leave the index where it found it, or a later hit test
            // would succeed on a rectangle nobody can see any more.
            ReindexNode(movingNodeId_);
        }
    }
    if (panning_) { offsetX_ = panOffsetX_; offsetY_ = panOffsetY_; }
    dragging_ = false;
    panning_ = false;
    movingNode_ = false;
    // A marquee left set across a cancel would take over the next gesture: OnMotion and
    // OnLeftUp test `marquee_` first, so a click after a lost capture would finish a
    // rectangle nobody is dragging any more.
    marquee_ = false;
    movingNodeId_.clear();
    hoverPinNode_.clear();
    hoverPin_.clear();
    if (releaseCapture && HasCapture()) ReleaseMouse();
    Refresh();
}
